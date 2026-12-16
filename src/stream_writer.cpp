#include "audio_internal.h"

#include "keel/arena.h"
#include "keel/atomic.h"
#include "keel/exception.h"
#include "keel/fs.h"
#include "keel/os_random.h"

namespace keel::audiofile {

namespace {
namespace stream_writer_detail {

[[nodiscard]] ErrorCode validate_stream_open_common(AudioFormat fmt, u32 channels, f64 sample_rate,
                                                    const AudioEncodeOptions& opts, u16& out_bps,
                                                    bool& out_float) noexcept {
    if (channels == 0u) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (!keel::is_finite(sample_rate) || !(sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }

    const u16 bps = opts.bits_per_sample;
    if (bps != 8u && bps != 16u && bps != 24u && bps != 32u && bps != 64u) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (opts.float_samples && bps != 32u && bps != 64u) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }

    if (fmt == AudioFormat::Flac) {
        if (channels > 8u || opts.float_samples || (bps != 8u && bps != 16u && bps != 24u)) [[unlikely]] {
            return ErrorCode::InvalidArgument;
        }
        const f64 sr_round = keel::round(sample_rate);
        if (!(sr_round >= 1.0 && sr_round <= 655350.0)) [[unlikely]] {
            return ErrorCode::InvalidArgument;
        }
    } else if (fmt == AudioFormat::Wav || fmt == AudioFormat::Rf64 || fmt == AudioFormat::Bw64 ||
               fmt == AudioFormat::W64 || fmt == AudioFormat::Au) {
        const f64 sr_round = keel::round(sample_rate);
        if (!(sr_round >= 1.0 && sr_round <= as<f64>(0xFFFFFFFFu))) [[unlikely]] {
            return ErrorCode::InvalidArgument;
        }
        if (fmt != AudioFormat::Au && channels > 0xFFFFu) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
        if (fmt != AudioFormat::Au && (channels * as<u32>(bps / 8u)) > 0xFFFFu) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
    } else if (fmt == AudioFormat::Aiff || fmt == AudioFormat::Caf) {
        if (channels > 0xFFFFu) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
    } else if (fmt != AudioFormat::RawPcm) {
        return ErrorCode::NotSupported;
    }

    out_bps = bps;
    out_float = (bps == 64u) || opts.float_samples;
    return ErrorCode::Ok;
}

[[nodiscard]] SampleFormat container_target_sample_format(AudioFormat fmt, u16 bps, bool use_float) noexcept {
    if (use_float) {
        return (bps == 32u) ? SampleFormat::F32 : SampleFormat::F64;
    }
    if (bps == 8u) {
        if (fmt == AudioFormat::Wav || fmt == AudioFormat::Rf64 || fmt == AudioFormat::Bw64 ||
            fmt == AudioFormat::W64) {
            return SampleFormat::U8;
        }
        return SampleFormat::I8;
    }
    if (bps == 16u) return SampleFormat::I16;
    if (bps == 24u) return SampleFormat::I24;
    return SampleFormat::I32;
}

[[nodiscard]] bool container_is_big_endian(AudioFormat fmt, const AudioEncodeOptions& opts) noexcept {
    if (fmt == AudioFormat::Aiff || fmt == AudioFormat::Au) return true;
    if (fmt == AudioFormat::Caf || fmt == AudioFormat::RawPcm) return opts.big_endian;
    return false;
}

[[nodiscard]] Result<String> make_atomic_temp_path(StringRef target_path, Allocator* alloc) {
    const StringRef dir = path_dirname(target_path);
    const StringRef base = path_basename(target_path);
    if (base.empty()) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    static Atomic<u64> s_seq{1ULL};
    const u64 seq = s_seq.fetch_add(1ULL, MemoryOrder::Relaxed);
    u64 rand_tok = seq * 0x9E3779B97F4A7C15ULL;
    if (auto r = os_random_u64(); r.is_ok()) {
        rand_tok ^= r.value();
    }

    char hex_buf[32]{};
    const usize nlen = format_u64(rand_tok, hex_buf, sizeof(hex_buf));

    String tmp_name(alloc);
    tmp_name.reserve(base.size() + 16u + nlen);
    tmp_name.push_back('.');
    tmp_name.append(base);
    tmp_name.append(".audio_tmp_");
    tmp_name.append(StringRef(hex_buf, nlen));
    if (dir.empty()) {
        return tmp_name;
    }
    return path_join(dir, tmp_name.as_ref(), alloc);
}

} // namespace stream_writer_detail
} // namespace

struct AudioStreamWriter::Impl {
    Allocator* alloc = nullptr;
    BufferedFileWriter owned_file{};
    SmallPtr<ByteWriter> owned_writer{};
    ByteWriter* writer = nullptr;
    bool owns_file = false;
    bool atomic_write = false;
    bool write_failed = false;
    bool closed = false;
    String final_path;
    String temp_path;

    AudioFormat fmt = AudioFormat::Unknown;
    u32 channels = 0u;
    f64 sample_rate = 0.0;
    u16 bps = 16u;
    bool use_float = false;
    bool big_endian = false;
    SampleFormat target_sample_fmt = SampleFormat::I16;
    u32 block_align = 0u;
    DitherMode dither = DitherMode::None;
    audio_detail::DitherRng dither_rng{};

    String title;
    String artist;
    String comment;

    u64 base_pos = 0ULL;
    u64 patch_pos_primary = 0ULL;
    u64 patch_pos_secondary = 0ULL;
    u8 initial_hdr[112]{};
    usize initial_hdr_len = 0u;
    u64 frames_count = 0ULL;

    audio_detail::FlacStreamEncoder* flac_enc = nullptr;

    explicit Impl(Allocator* a) noexcept
        : alloc(a), owned_writer(a), final_path(a), temp_path(a), title(a), artist(a), comment(a) {}

    ~Impl() noexcept {
        if (flac_enc) {
            audio_detail::flac_stream_destroy(flac_enc, alloc);
            flac_enc = nullptr;
        }
    }

    [[nodiscard]] Error init_header(const AudioEncodeOptions& opts);
    [[nodiscard]] Error finalize();
    [[nodiscard]] Error setup_and_write_header(AudioFormat fmt_in, u32 ch_in, f64 sr_in, u16 bps_in, bool float_in,
                                               const AudioEncodeOptions& opts);
};

AudioStreamWriter::~AudioStreamWriter() noexcept {
    if (m_impl) {
        keel::discard(close());
        Allocator* a = m_alloc ? m_alloc : default_allocator();
        m_impl->~Impl();
        a->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
        m_impl = nullptr;
        m_alloc = nullptr;
    }
}

AudioStreamWriter::AudioStreamWriter(AudioStreamWriter&& other) noexcept
    : m_impl(other.m_impl), m_alloc(other.m_alloc) {
    other.m_impl = nullptr;
    other.m_alloc = nullptr;
}

AudioStreamWriter& AudioStreamWriter::operator=(AudioStreamWriter&& other) noexcept {
    if (this != &other) {
        if (m_impl) {
            keel::discard(close());
            Allocator* a = m_alloc ? m_alloc : default_allocator();
            m_impl->~Impl();
            a->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
        }
        m_impl = other.m_impl;
        m_alloc = other.m_alloc;
        other.m_impl = nullptr;
        other.m_alloc = nullptr;
    }
    return *this;
}

u64 AudioStreamWriter::frames_written() const noexcept {
    return m_impl ? m_impl->frames_count : 0ULL;
}

Error AudioStreamWriter::Impl::init_header(const AudioEncodeOptions& opts) {
    AudioStreamWriter::Impl& st = *this;
    ByteWriter& w = *st.writer;
    st.base_pos = w.position();

    if (st.fmt == AudioFormat::Flac) {
        KEEL_TRY_ASSIGN(st.flac_enc, audio_detail::flac_stream_open(w, st.channels, st.sample_rate, opts, st.alloc));
        return Error::ok();
    }

    if (st.fmt == AudioFormat::RawPcm) {
        return Error::ok();
    }

    if (st.fmt != AudioFormat::Caf && !w.supports_write_at()) [[unlikely]] {
        return Error{ErrorCode::NotSupported, 0};
    }

    if (st.fmt == AudioFormat::Wav || st.fmt == AudioFormat::Rf64 || st.fmt == AudioFormat::Bw64) {
        // 80-byte unified header:
        // [0..12):  "RIFF"/"RF64"/"BW64" + u32_le size + "WAVE"
        // [12..48): "JUNK" (for Wav) or "ds64" (for Rf64/Bw64) + u32_le(28) + 28-byte payload
        // [48..72): "fmt " + u32_le(16) + 16-byte WAVEFORMATEX
        // [72..80): "data" + u32_le size
        const u32 sr_u32 = as<u32>(keel::round(st.sample_rate));
        const u64 br_u64 = as<u64>(sr_u32) * as<u64>(st.block_align);
        const u32 byte_rate = (br_u64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : as<u32>(br_u64);
        const u16 format_tag = st.use_float ? u16{3} : u16{1};
        const bool is_64 = (st.fmt != AudioFormat::Wav);

        u8* h = st.initial_hdr;
        mem_zero(h, 80u);
        mem_copy(h + 0u, (st.fmt == AudioFormat::Rf64) ? "RF64" : ((st.fmt == AudioFormat::Bw64) ? "BW64" : "RIFF"), 4u);
        audio_detail::put_u32_le(h + 4u, is_64 ? 0xFFFFFFFFu : 72u);
        mem_copy(h + 8u, "WAVE", 4u);

        mem_copy(h + 12u, is_64 ? "ds64" : "JUNK", 4u);
        audio_detail::put_u32_le(h + 16u, 28u);

        mem_copy(h + 48u, "fmt ", 4u);
        audio_detail::put_u32_le(h + 52u, 16u);
        audio_detail::put_u16_le(h + 56u, format_tag);
        audio_detail::put_u16_le(h + 58u, as<u16>(st.channels));
        audio_detail::put_u32_le(h + 60u, sr_u32);
        audio_detail::put_u32_le(h + 64u, byte_rate);
        audio_detail::put_u16_le(h + 68u, as<u16>(st.block_align));
        audio_detail::put_u16_le(h + 70u, st.bps);

        mem_copy(h + 72u, "data", 4u);
        audio_detail::put_u32_le(h + 76u, is_64 ? 0xFFFFFFFFu : 0u);
        st.initial_hdr_len = 80u;
        return w.write(ByteRef(h, 80u));
    }

    if (st.fmt == AudioFormat::W64) {
        // 104-byte header: 40B riff/wave + 40B fmt + 24B data header
        const u32 sr_u32 = as<u32>(keel::round(st.sample_rate));
        const u64 br_u64 = as<u64>(sr_u32) * as<u64>(st.block_align);
        const u32 byte_rate = (br_u64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : as<u32>(br_u64);
        const u16 format_tag = st.use_float ? u16{3} : u16{1};

        u8* h = st.initial_hdr;
        mem_zero(h, 104u);
        mem_copy(h + 0u, audio_detail::kW64GuidRiff, 16u);
        audio_detail::put_u64_le(h + 16u, 104ULL);
        mem_copy(h + 24u, audio_detail::kW64GuidWave, 16u);

        mem_copy(h + 40u, audio_detail::kW64GuidFmt, 16u);
        audio_detail::put_u64_le(h + 56u, 40ULL);
        audio_detail::put_u16_le(h + 64u, format_tag);
        audio_detail::put_u16_le(h + 66u, as<u16>(st.channels));
        audio_detail::put_u32_le(h + 68u, sr_u32);
        audio_detail::put_u32_le(h + 72u, byte_rate);
        audio_detail::put_u16_le(h + 76u, as<u16>(st.block_align));
        audio_detail::put_u16_le(h + 78u, st.bps);

        mem_copy(h + 80u, audio_detail::kW64GuidData, 16u);
        audio_detail::put_u64_le(h + 96u, 24ULL);
        st.initial_hdr_len = 104u;
        return w.write(ByteRef(h, 104u));
    }

    if (st.fmt == AudioFormat::Caf) {
        ArenaTemp scratch = get_scratch(st.alloc);
        ArenaArray<u8> hdr_buf(scratch.arena());
        hdr_buf.reserve(128u);

        audio_detail::write_fourcc(hdr_buf, "caff");
        audio_detail::write_u16_be(hdr_buf, 1u);
        audio_detail::write_u16_be(hdr_buf, 0u);

        const u32 format_flags = (st.use_float ? 1u : 0u) | (st.big_endian ? 0u : 2u);
        audio_detail::write_fourcc(hdr_buf, "desc");
        audio_detail::write_u64_be(hdr_buf, 32ULL);
        audio_detail::write_f64_be(hdr_buf, st.sample_rate);
        audio_detail::write_fourcc(hdr_buf, "lpcm");
        audio_detail::write_u32_be(hdr_buf, format_flags);
        audio_detail::write_u32_be(hdr_buf, st.block_align);
        audio_detail::write_u32_be(hdr_buf, 1u);
        audio_detail::write_u32_be(hdr_buf, st.channels);
        audio_detail::write_u32_be(hdr_buf, st.bps);

        u32 num_info = 0u;
        if (!st.title.empty()) ++num_info;
        if (!st.artist.empty()) ++num_info;
        if (!st.comment.empty()) ++num_info;
        if (num_info > 0u) {
            ArenaArray<u8> info_p(scratch.arena());
            audio_detail::write_u32_be(info_p, num_info);
            auto add_kv = [&](StringRef k, StringRef v) {
                if (v.empty()) return;
                info_p.append(ArrayRef<u8>(reinterpret_cast<const u8*>(k.data()), k.size()));
                info_p.push_back(0u);
                info_p.append(ArrayRef<u8>(reinterpret_cast<const u8*>(v.data()), v.size()));
                info_p.push_back(0u);
            };
            add_kv("title", st.title.as_ref());
            add_kv("artist", st.artist.as_ref());
            add_kv("comments", st.comment.as_ref());

            audio_detail::write_fourcc(hdr_buf, "info");
            audio_detail::write_u64_be(hdr_buf, as<u64>(info_p.size()));
            hdr_buf.append(ArrayRef<u8>(info_p.data(), info_p.size()));
        }

        audio_detail::write_fourcc(hdr_buf, "data");
        st.patch_pos_primary = st.base_pos + as<u64>(hdr_buf.size()); // offset of 8-byte mChunkSize
        audio_detail::write_u64_be(hdr_buf, Limits<u64>::kMax);       // -1 unknown length until close()
        audio_detail::write_u32_be(hdr_buf, 0u);                      // mEditCount = 0
        return w.write(ByteRef(hdr_buf.data(), hdr_buf.size()));
    }

    if (st.fmt == AudioFormat::Aiff) {
        ArenaTemp scratch = get_scratch(st.alloc);
        ArenaArray<u8> hdr_buf(scratch.arena());
        hdr_buf.reserve(80u);

        audio_detail::write_fourcc(hdr_buf, "FORM");
        audio_detail::write_u32_be(hdr_buf, 0u);
        if (st.use_float) {
            audio_detail::write_fourcc(hdr_buf, "AIFC");
            audio_detail::write_fourcc(hdr_buf, "FVER");
            audio_detail::write_u32_be(hdr_buf, 4u);
            audio_detail::write_u32_be(hdr_buf, 0xA2805140u);
        } else {
            audio_detail::write_fourcc(hdr_buf, "AIFF");
        }

        const u32 comm_size = st.use_float ? 24u : 18u;
        audio_detail::write_fourcc(hdr_buf, "COMM");
        audio_detail::write_u32_be(hdr_buf, comm_size);
        audio_detail::write_u16_be(hdr_buf, as<u16>(st.channels));
        st.patch_pos_primary = as<u64>(hdr_buf.size()); // relative offset of numSampleFrames inside initial_hdr
        audio_detail::write_u32_be(hdr_buf, 0u);
        audio_detail::write_u16_be(hdr_buf, st.bps);
        audio_detail::write_extended80_be(hdr_buf, st.sample_rate);
        if (st.use_float) {
            if (st.bps == 32u) audio_detail::write_fourcc(hdr_buf, "fl32");
            else audio_detail::write_fourcc(hdr_buf, "fl64");
            hdr_buf.push_back(0u);
            hdr_buf.push_back(0u);
        }

        audio_detail::write_fourcc(hdr_buf, "SSND");
        st.patch_pos_secondary = as<u64>(hdr_buf.size()); // relative offset of SSND size inside initial_hdr
        audio_detail::write_u32_be(hdr_buf, 8u);
        audio_detail::write_u32_be(hdr_buf, 0u);
        audio_detail::write_u32_be(hdr_buf, 0u);

        st.initial_hdr_len = hdr_buf.size();
        mem_copy(st.initial_hdr, hdr_buf.data(), st.initial_hdr_len);
        return w.write(ByteRef(st.initial_hdr, st.initial_hdr_len));
    }

    if (st.fmt == AudioFormat::Au) {
        if (st.comment.size() > 0xFFFFFFD0u) [[unlikely]] {
            return Error{ErrorCode::OutOfRange, 0};
        }
        usize hdr_size = 24u + st.comment.size();
        if ((hdr_size & 7u) != 0u) {
            hdr_size += 8u - (hdr_size & 7u);
        }
        const u32 encoding = st.use_float
                                 ? ((st.bps == 32u) ? 6u : 7u)
                                 : ((st.bps == 8u) ? 2u : ((st.bps == 16u) ? 3u : ((st.bps == 24u) ? 4u : 5u)));

        const u32 sr_u32 = as<u32>(keel::round(st.sample_rate));

        ArenaTemp scratch = get_scratch(st.alloc);
        ArenaArray<u8> hdr_buf(scratch.arena());
        hdr_buf.reserve(hdr_size);
        audio_detail::write_fourcc(hdr_buf, ".snd");
        audio_detail::write_u32_be(hdr_buf, as<u32>(hdr_size));
        audio_detail::write_u32_be(hdr_buf, 0xFFFFFFFFu); // unknown size until close()
        audio_detail::write_u32_be(hdr_buf, encoding);
        audio_detail::write_u32_be(hdr_buf, sr_u32);
        audio_detail::write_u32_be(hdr_buf, st.channels);
        if (!st.comment.empty()) {
            hdr_buf.append(ArrayRef<u8>(reinterpret_cast<const u8*>(st.comment.data()), st.comment.size()));
        }
        while (hdr_buf.size() < hdr_size) {
            hdr_buf.push_back(0u);
        }
        st.patch_pos_primary = st.base_pos + 8ULL;
        return w.write(ByteRef(hdr_buf.data(), hdr_buf.size()));
    }

    return Error{ErrorCode::NotSupported, 0};
}

Error AudioStreamWriter::Impl::setup_and_write_header(AudioFormat fmt_in, u32 ch_in, f64 sr_in, u16 bps_in,
                                                      bool float_in, const AudioEncodeOptions& opts) {
    fmt = fmt_in;
    channels = ch_in;
    sample_rate = sr_in;
    bps = bps_in;
    use_float = float_in;
    big_endian = stream_writer_detail::container_is_big_endian(fmt_in, opts);
    target_sample_fmt = stream_writer_detail::container_target_sample_format(fmt_in, bps_in, float_in);
    block_align = ch_in * as<u32>(sample_format_bytes(target_sample_fmt));
    dither = opts.dither;
    dither_rng = audio_detail::DitherRng(opts.dither_seed);
    title = String(opts.title, alloc);
    artist = String(opts.artist, alloc);
    comment = String(opts.comment, alloc);
    return init_header(opts);
}

Result<AudioStreamWriter> AudioStreamWriter::open_writer(ByteWriter& writer, AudioFormat fmt, u32 channels,
                                                         f64 sample_rate, const AudioEncodeOptions& opts,
                                                         Allocator* alloc) {
    u16 bps = 16u;
    bool use_float = false;
    const ErrorCode v_ec = stream_writer_detail::validate_stream_open_common(fmt, channels, sample_rate, opts, bps,
                                                                             use_float);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return v_ec;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    void* mem = dst_alloc->alloc_bytes(sizeof(Impl), alignof(Impl));
    auto* impl = ::new (mem) Impl(dst_alloc);

    impl->writer = &writer;
    impl->owns_file = false;

    const Error herr = impl->setup_and_write_header(fmt, channels, sample_rate, bps, use_float, opts);
    if (herr.is_err()) [[unlikely]] {
        impl->~Impl();
        dst_alloc->free_bytes(impl, sizeof(Impl), alignof(Impl));
        return herr;
    }

    return AudioStreamWriter(impl, dst_alloc);
}

Result<AudioStreamWriter> AudioStreamWriter::open_owned_writer(SmallPtr<ByteWriter> writer, AudioFormat fmt,
                                                               u32 channels, f64 sample_rate,
                                                               const AudioEncodeOptions& opts, Allocator* alloc) {
    if (!writer) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }

    u16 bps = 16u;
    bool use_float = false;
    const ErrorCode v_ec = stream_writer_detail::validate_stream_open_common(fmt, channels, sample_rate, opts, bps,
                                                                             use_float);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return v_ec;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    void* mem = dst_alloc->alloc_bytes(sizeof(Impl), alignof(Impl));
    auto* impl = ::new (mem) Impl(dst_alloc);

    impl->owned_writer = keel::move(writer);
    impl->writer = impl->owned_writer.get();
    impl->owns_file = false;

    const Error herr = impl->setup_and_write_header(fmt, channels, sample_rate, bps, use_float, opts);
    if (herr.is_err()) [[unlikely]] {
        impl->~Impl();
        dst_alloc->free_bytes(impl, sizeof(Impl), alignof(Impl));
        return herr;
    }

    return AudioStreamWriter(impl, dst_alloc);
}

Result<AudioStreamWriter> AudioStreamWriter::open_file(StringRef path, AudioFormat fmt, u32 channels, f64 sample_rate,
                                                       const AudioEncodeOptions& opts, Allocator* alloc) {
    if (path.empty()) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    AudioFormat eff_fmt = fmt;
    if (eff_fmt == AudioFormat::Unknown) {
        eff_fmt = audio_detail::format_from_extension(path_extension(path));
        if (eff_fmt == AudioFormat::Unknown) [[unlikely]] {
            return ErrorCode::NotSupported;
        }
    }

    u16 bps = 16u;
    bool use_float = false;
    const ErrorCode v_ec = stream_writer_detail::validate_stream_open_common(eff_fmt, channels, sample_rate, opts, bps,
                                                                             use_float);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return v_ec;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    String tmp_path(dst_alloc);
    String open_target(path, dst_alloc);
    if (opts.atomic_write) {
        KEEL_TRY_ASSIGN(tmp_path, stream_writer_detail::make_atomic_temp_path(path, dst_alloc));
        open_target = tmp_path.clone(dst_alloc);
    }

    constexpr usize kAudioStreamBufferBytes = 512u * 1024u;
    KEEL_TRY_ASSIGN(BufferedFileWriter bfw,
                    BufferedFileWriter::open(open_target.as_ref(), kAudioStreamBufferBytes, dst_alloc));

    void* mem = dst_alloc->alloc_bytes(sizeof(Impl), alignof(Impl));
    auto* impl = ::new (mem) Impl(dst_alloc);

    impl->owned_file = keel::move(bfw);
    impl->writer = &impl->owned_file;
    impl->owns_file = true;
    impl->atomic_write = opts.atomic_write;
    impl->final_path = String(path, dst_alloc);
    impl->temp_path = keel::move(tmp_path);

    impl->fmt = eff_fmt;
    impl->channels = channels;
    impl->sample_rate = sample_rate;
    impl->bps = bps;
    impl->use_float = use_float;
    impl->big_endian = stream_writer_detail::container_is_big_endian(eff_fmt, opts);
    impl->target_sample_fmt = stream_writer_detail::container_target_sample_format(eff_fmt, bps, use_float);
    impl->block_align = channels * as<u32>(sample_format_bytes(impl->target_sample_fmt));
    impl->dither = opts.dither;
    impl->dither_rng = audio_detail::DitherRng(opts.dither_seed);
    impl->title = String(opts.title, dst_alloc);
    impl->artist = String(opts.artist, dst_alloc);
    impl->comment = String(opts.comment, dst_alloc);

    const Error herr = impl->init_header(opts);
    if (herr.is_err()) [[unlikely]] {
        keel::discard(impl->owned_file.close());
        if (impl->atomic_write && !impl->temp_path.empty()) {
            keel::discard(fs_remove(impl->temp_path.as_ref()));
        }
        impl->~Impl();
        dst_alloc->free_bytes(impl, sizeof(Impl), alignof(Impl));
        return herr;
    }

    return AudioStreamWriter(impl, dst_alloc);
}

Error AudioStreamWriter::write_frames(const AudioView& chunk) {
    if (!m_impl || m_impl->closed) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (chunk.frames == 0ULL) {
        return Error::ok();
    }
    if (chunk.channels != m_impl->channels) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const usize elem_size = sample_format_bytes(chunk.sample_type);
    if (elem_size == 0u) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 max_usize = as<u64>(Limits<usize>::kMax);
    if (chunk.frames > max_usize / as<u64>(chunk.channels)) [[unlikely]] {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const usize total_samples = as<usize>(chunk.frames) * as<usize>(chunk.channels);
    if (total_samples > Limits<usize>::kMax / elem_size || chunk.data.size() < total_samples * elem_size) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    if (m_impl->fmt == AudioFormat::Flac) {
        const Error ferr = audio_detail::flac_stream_write(m_impl->flac_enc, chunk);
        if (ferr.is_err()) [[unlikely]] {
            m_impl->write_failed = true;
            return ferr;
        }
        m_impl->frames_count += chunk.frames;
        return Error::ok();
    }

    const Error werr = audio_detail::write_pcm_frames_to_writer(
        *m_impl->writer, chunk, m_impl->target_sample_fmt, m_impl->big_endian, m_impl->dither, m_impl->dither_rng);
    if (werr.is_err()) [[unlikely]] {
        m_impl->write_failed = true;
        return werr;
    }
    m_impl->frames_count += chunk.frames;
    return Error::ok();
}

Error AudioStreamWriter::Impl::finalize() {
    AudioStreamWriter::Impl& st = *this;
    ByteWriter& w = *st.writer;
    const u64 data_bytes = st.frames_count * as<u64>(st.block_align);

    if (st.fmt == AudioFormat::Flac) {
        return audio_detail::flac_stream_finish(st.flac_enc);
    }

    if (st.fmt == AudioFormat::RawPcm) {
        return Error::ok();
    }

    if (st.fmt == AudioFormat::Wav || st.fmt == AudioFormat::Rf64 || st.fmt == AudioFormat::Bw64) {
        if ((data_bytes & 1ULL) != 0ULL) {
            const u8 zero = 0u;
            KEEL_TRY(w.write(ByteRef(&zero, 1u)));
        }

        if (!st.title.empty() || !st.artist.empty() || !st.comment.empty()) {
            AudioEncodeOptions mopts;
            mopts.title = st.title.as_ref();
            mopts.artist = st.artist.as_ref();
            mopts.comment = st.comment.as_ref();
            ArenaTemp scratch = get_scratch(st.alloc);
            ArenaArray<u8> list_info(scratch.arena());
            const ErrorCode mec = audio_detail::build_riff_list_info_payload(mopts, list_info);
            if (mec != ErrorCode::Ok) [[unlikely]] {
                return Error{mec, 0};
            }
            if (!list_info.empty()) {
                u8 lhdr[8];
                mem_copy(lhdr, "LIST", 4u);
                audio_detail::put_u32_le(lhdr + 4u, as<u32>(list_info.size()));
                KEEL_TRY(w.write(ByteRef(lhdr, sizeof(lhdr))));
                KEEL_TRY(w.write(ByteRef(list_info.data(), list_info.size())));
            }
        }

        const u64 total_written = w.position() - st.base_pos;
        const u64 riff_size = (total_written >= 8ULL) ? (total_written - 8ULL) : 0ULL;
        const bool upgrade_rf64 =
            (st.fmt != AudioFormat::Wav) || (riff_size >= 0xFFFFFFFFULL) || (data_bytes >= 0xFFFFFFFFULL);

        u8* h = st.initial_hdr;
        if (upgrade_rf64) {
            mem_copy(h + 0u, (st.fmt == AudioFormat::Bw64) ? "BW64" : "RF64", 4u);
            audio_detail::put_u32_le(h + 4u, 0xFFFFFFFFu);
            mem_copy(h + 12u, "ds64", 4u);
            audio_detail::put_u32_le(h + 16u, 28u);
            audio_detail::put_u64_le(h + 20u, riff_size);
            audio_detail::put_u64_le(h + 28u, data_bytes);
            audio_detail::put_u64_le(h + 36u, st.frames_count);
            audio_detail::put_u32_le(h + 44u, 0u);
            audio_detail::put_u32_le(h + 76u, 0xFFFFFFFFu);
        } else {
            audio_detail::put_u32_le(h + 4u, as<u32>(riff_size));
            audio_detail::put_u32_le(h + 76u, as<u32>(data_bytes));
        }
        return w.write_at(st.base_pos, ByteRef(h, 80u));
    }

    if (st.fmt == AudioFormat::W64) {
        const u64 data_chunk_size = 24ULL + data_bytes;
        const u64 data_pad = (8ULL - (data_chunk_size & 7ULL)) & 7ULL;
        if (data_pad > 0ULL) {
            const u8 zeros[8]{};
            KEEL_TRY(w.write(ByteRef(zeros, as<usize>(data_pad))));
        }

        if (!st.title.empty() || !st.artist.empty() || !st.comment.empty()) {
            AudioEncodeOptions mopts;
            mopts.title = st.title.as_ref();
            mopts.artist = st.artist.as_ref();
            mopts.comment = st.comment.as_ref();
            ArenaTemp scratch = get_scratch(st.alloc);
            ArenaArray<u8> list_info(scratch.arena());
            const ErrorCode mec = audio_detail::build_riff_list_info_payload(mopts, list_info);
            if (mec != ErrorCode::Ok) [[unlikely]] {
                return Error{mec, 0};
            }
            if (!list_info.empty()) {
                const u64 lchunk_sz = 24ULL + as<u64>(list_info.size());
                const u64 lpad = (8ULL - (lchunk_sz & 7ULL)) & 7ULL;
                u8 lhdr[24];
                mem_copy(lhdr, audio_detail::kW64GuidList, 16u);
                audio_detail::put_u64_le(lhdr + 16u, lchunk_sz);
                KEEL_TRY(w.write(ByteRef(lhdr, sizeof(lhdr))));
                KEEL_TRY(w.write(ByteRef(list_info.data(), list_info.size())));
                if (lpad > 0ULL) {
                    const u8 zeros[8]{};
                    KEEL_TRY(w.write(ByteRef(zeros, as<usize>(lpad))));
                }
            }
        }

        const u64 total_file_bytes = w.position() - st.base_pos;
        audio_detail::put_u64_le(st.initial_hdr + 16u, total_file_bytes);
        audio_detail::put_u64_le(st.initial_hdr + 96u, data_chunk_size);
        return w.write_at(st.base_pos, ByteRef(st.initial_hdr, 104u));
    }

    if (st.fmt == AudioFormat::Caf) {
        if (w.supports_write_at()) {
            u8 sz_be[8];
            audio_detail::put_u64_be(sz_be, 4ULL + data_bytes);
            return w.write_at(st.patch_pos_primary, ByteRef(sz_be, sizeof(sz_be)));
        }
        return Error::ok();
    }

    if (st.fmt == AudioFormat::Aiff) {
        if (st.frames_count > 0xFFFFFFFFULL || data_bytes > 0xFFFFFFFFULL - 8ULL) [[unlikely]] {
            return Error{ErrorCode::OutOfRange, 0};
        }
        const u32 ssnd_size = as<u32>(8ULL + data_bytes);
        if ((ssnd_size & 1u) != 0u) {
            const u8 zero = 0u;
            KEEL_TRY(w.write(ByteRef(&zero, 1u)));
        }

        auto write_aiff_meta = [&](const char (&id)[5], StringRef text) -> Error {
            if (text.empty()) return Error::ok();
            if (text.size() > 0xFFFFFFFFu) return Error{ErrorCode::OutOfRange, 0};
            u8 mhdr[8];
            mem_copy(mhdr, id, 4u);
            audio_detail::put_u32_be(mhdr + 4u, as<u32>(text.size()));
            KEEL_TRY(w.write(ByteRef(mhdr, sizeof(mhdr))));
            KEEL_TRY(w.write(ByteRef(reinterpret_cast<const u8*>(text.data()), text.size())));
            if ((text.size() & 1u) != 0u) {
                const u8 zero = 0u;
                KEEL_TRY(w.write(ByteRef(&zero, 1u)));
            }
            return Error::ok();
        };
        KEEL_TRY(write_aiff_meta("NAME", st.title.as_ref()));
        KEEL_TRY(write_aiff_meta("AUTH", st.artist.as_ref()));
        KEEL_TRY(write_aiff_meta("ANNO", st.comment.as_ref()));

        const u64 form_size = (w.position() - st.base_pos) - 8ULL;
        if (form_size > 0xFFFFFFFFULL) [[unlikely]] {
            return Error{ErrorCode::OutOfRange, 0};
        }

        audio_detail::put_u32_be(st.initial_hdr + 4u, as<u32>(form_size));
        audio_detail::put_u32_be(st.initial_hdr + as<usize>(st.patch_pos_primary), as<u32>(st.frames_count));
        audio_detail::put_u32_be(st.initial_hdr + as<usize>(st.patch_pos_secondary), ssnd_size);
        return w.write_at(st.base_pos, ByteRef(st.initial_hdr, st.initial_hdr_len));
    }

    if (st.fmt == AudioFormat::Au) {
        if (data_bytes < 0xFFFFFFFFULL) {
            u8 sz_be[4];
            audio_detail::put_u32_be(sz_be, as<u32>(data_bytes));
            return w.write_at(st.patch_pos_primary, ByteRef(sz_be, sizeof(sz_be)));
        }
        return Error::ok();
    }

    return Error{ErrorCode::NotSupported, 0};
}

Error AudioStreamWriter::close() noexcept {
    if (!m_impl || m_impl->closed) {
        return Error::ok();
    }
    m_impl->closed = true;

    Error fin_err = m_impl->write_failed ? Error{ErrorCode::IoError, 0} : Error::ok();
    if (fin_err.is_ok()) {
#if KEEL_HAS_EXCEPTIONS
        try {
#endif
            fin_err = m_impl->finalize();
#if KEEL_HAS_EXCEPTIONS
        } catch (const Exception& ex) {
            fin_err = ex.error();
        } catch (...) {
            fin_err = Error{ErrorCode::IoError, 0};
        }
#endif
    }

    if (m_impl->owns_file) {
        if (m_impl->atomic_write) {
            Error flush_err = Error::ok();
            if (fin_err.is_ok()) {
                flush_err = m_impl->owned_file.flush();
            }
            const Error close_err = m_impl->owned_file.close();
            Error first_err = fin_err.is_err() ? fin_err : (flush_err.is_err() ? flush_err : close_err);
            if (first_err.is_ok()) {
                first_err = fs_rename(m_impl->temp_path.as_ref(), m_impl->final_path.as_ref());
            }
            if (first_err.is_err()) {
                keel::discard(fs_remove(m_impl->temp_path.as_ref()));
            }
            return first_err;
        }
        const Error close_err = m_impl->owned_file.close();
        return fin_err.is_err() ? fin_err : close_err;
    }

    const Error flush_err = m_impl->writer ? m_impl->writer->flush() : Error::ok();
    if (m_impl->owned_writer) {
        m_impl->writer = nullptr;
        m_impl->owned_writer.reset();
    }
    return fin_err.is_err() ? fin_err : flush_err;
}

} // namespace keel::audiofile
