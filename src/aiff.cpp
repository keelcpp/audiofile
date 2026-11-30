#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_aiff(const ByteReader& reader) noexcept {
    u8 hdr[12]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 12u) return false;
    return mem_eq(hdr, "FORM", 4) && (mem_eq(hdr + 8, "AIFF", 4) || mem_eq(hdr + 8, "AIFC", 4));
}

namespace {
namespace aiff_detail {

struct IffChunk {
    u64 offset = 0;
    u64 size = 0;
    bool found = false;
};

struct AiffChunks {
    IffChunk comm{};
    IffChunk ssnd{};
    IffChunk name{};
    IffChunk auth{};
    IffChunk anno{};
    bool has_explicit_anno = false;
};

[[nodiscard]] f64 read_extended80_be(const u8* p) noexcept {
    u16 exp = audio_detail::read_u16_be(p);
    const u64 mant = audio_detail::read_u64_be(p + 2);
    if (exp == 0u && mant == 0ULL) {
        return 0.0;
    }
    const i32 sign = ((exp & 0x8000u) != 0u) ? -1 : 1;
    exp &= 0x7FFFu;
    if (exp == 0x7FFFu) {
        return 0.0;
    }
    const i32 unbiased_exp = as<i32>(exp) - 16383;
    return as<f64>(sign) * keel::ldexp(as<f64>(mant), unbiased_exp - 63);
}

template <typename ByteBuf> void write_extended80_be(ByteBuf& buf, f64 val) {
    if (!(val > 0.0) || !keel::is_finite(val)) {
        for (i32 i = 0; i < 10; ++i) {
            buf.push_back(0u);
        }
        return;
    }
    i32 exp = 0;
    const f64 mant = keel::frexp(val, &exp);
    const u16 biased_exp = as<u16>(exp + 16382);
    const u64 mant_int = as<u64>(keel::ldexp(mant, 64));
    audio_detail::write_u16_be(buf, biased_exp);
    audio_detail::write_u64_be(buf, mant_int);
}

[[nodiscard]] Result<AiffChunks> scan_aiff_chunks(const ByteReader& reader, bool read_metadata) noexcept {
    AiffChunks out{};
    const u64 file_len = reader.size();
    u64 pos = 12ULL;
    while (pos + 8ULL <= file_len) {
        u8 hdr[8]{};
        const Error herr = reader.read_exact(pos, MutArrayRef<u8>(hdr, sizeof(hdr)));
        if (herr.is_err()) [[unlikely]] {
            return herr;
        }
        const u64 csize = as<u64>(audio_detail::read_u32_be(hdr + 4));
        const u64 payload = pos + 8ULL;

        if (!out.comm.found && mem_eq(hdr, "COMM", 4)) {
            out.comm = {payload, csize, true};
        } else if (!out.ssnd.found && mem_eq(hdr, "SSND", 4)) {
            out.ssnd = {payload, csize, true};
        } else if (read_metadata) {
            if (!out.name.found && mem_eq(hdr, "NAME", 4)) {
                out.name = {payload, csize, true};
            } else if (!out.auth.found && mem_eq(hdr, "AUTH", 4)) {
                out.auth = {payload, csize, true};
            } else if (mem_eq(hdr, "ANNO", 4)) {
                if (!out.has_explicit_anno) {
                    out.anno = {payload, csize, true};
                    out.has_explicit_anno = true;
                }
            } else if (!out.anno.found && mem_eq(hdr, "(c) ", 4)) {
                out.anno = {payload, csize, true};
            }
        }

        if (!read_metadata && out.comm.found && out.ssnd.found) {
            break;
        }

        u64 advance = csize;
        if ((advance & 1ULL) != 0ULL) {
            if (advance == Limits<u64>::kMax) break;
            ++advance;
        }
        if (advance > file_len - payload) {
            break;
        }
        pos = payload + advance;
    }
    return out;
}

[[nodiscard]] String read_trimmed_chunk(const ByteReader& reader, const IffChunk& ch, Allocator* alloc) {
    const u64 file_len = reader.size();
    constexpr u64 kMaxMetaChunk = 1024ULL * 1024ULL;
    if (!ch.found || ch.size == 0ULL || ch.offset > file_len || ch.size > file_len - ch.offset ||
        ch.size > kMaxMetaChunk) {
        return String(alloc);
    }
    const usize sz = as<usize>(ch.size);
    const ArrayRef<u8> view = reader.contiguous_view();
    if (!view.empty()) {
        return audio_detail::make_trimmed_string(view.data() + as<usize>(ch.offset), sz, alloc);
    }
    ArenaTemp scratch = get_scratch(alloc);
    Array<u8> buf(sz, u8{0}, scratch.allocator());
    if (reader.read_exact(ch.offset, buf.as_mut_ref()).is_err()) {
        return String(alloc);
    }
    return audio_detail::make_trimmed_string(buf.data(), sz, alloc);
}

void parse_aiff_metadata(const ByteReader& reader, const AiffChunks& chunks, AudioMetadata& meta, Allocator* alloc) {
    if (chunks.name.found) {
        meta.title = read_trimmed_chunk(reader, chunks.name, alloc);
    }
    if (chunks.auth.found) {
        meta.artist = read_trimmed_chunk(reader, chunks.auth, alloc);
    }
    if (chunks.anno.found) {
        meta.comment = read_trimmed_chunk(reader, chunks.anno, alloc);
    }
}

struct ParsedComm {
    u16 channels = 0;
    u32 num_frames = 0;
    u16 bits_per_sample = 0;
    u32 bytes_per_sample = 0;
    f64 sample_rate = 0.0;
    AiffEncoding encoding = AiffEncoding::PcmBe;
    String compression_method;
};

[[nodiscard]] Result<ParsedComm> parse_comm_chunk(const ByteReader& reader, bool is_aifc, const IffChunk& comm,
                                                  Allocator* alloc) {
    const u64 file_len = reader.size();
    if (!comm.found || comm.size < 18ULL) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (comm.offset > file_len || comm.size > file_len - comm.offset) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    if (is_aifc && comm.size < 22ULL) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    const usize comm_read = is_aifc ? 22u : 18u;
    u8 c[22]{};
    const Error cerr = reader.read_exact(comm.offset, MutArrayRef<u8>(c, comm_read));
    if (cerr.is_err()) [[unlikely]] {
        return cerr;
    }

    ParsedComm out;
    out.channels = audio_detail::read_u16_be(c);
    out.num_frames = audio_detail::read_u32_be(c + 2);
    out.bits_per_sample = audio_detail::read_u16_be(c + 6);
    out.sample_rate = read_extended80_be(c + 8);

    if (out.channels == 0u || !keel::is_finite(out.sample_rate) || !(out.sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    if (!is_aifc) {
        out.encoding = AiffEncoding::PcmBe;
        out.bytes_per_sample = as<u32>((out.bits_per_sample + 7u) / 8u);
        out.compression_method = String("Uncompressed", alloc);
        return out;
    }

    const u8* fcc = c + 18;
    if (mem_eq(fcc, "NONE", 4) || mem_eq(fcc, "twos", 4)) {
        out.encoding = AiffEncoding::PcmBe;
        out.bytes_per_sample = as<u32>((out.bits_per_sample + 7u) / 8u);
        out.compression_method = String("Uncompressed", alloc);
    } else if (mem_eq(fcc, "sowt", 4)) {
        out.encoding = AiffEncoding::PcmLe;
        out.bytes_per_sample = as<u32>((out.bits_per_sample + 7u) / 8u);
        out.compression_method = String("Little-Endian PCM", alloc);
    } else if (mem_eq(fcc, "raw ", 4)) {
        out.encoding = AiffEncoding::PcmU8;
        out.bits_per_sample = 8;
        out.bytes_per_sample = 1;
        out.compression_method = String("Unsigned 8-bit PCM", alloc);
    } else if (mem_eq(fcc, "fl32", 4) || mem_eq(fcc, "FL32", 4)) {
        out.encoding = AiffEncoding::Float32Be;
        out.bits_per_sample = 32;
        out.bytes_per_sample = 4;
        out.compression_method = String("IEEE 32-bit Float", alloc);
    } else if (mem_eq(fcc, "fl64", 4) || mem_eq(fcc, "FL64", 4)) {
        out.encoding = AiffEncoding::Float64Be;
        out.bits_per_sample = 64;
        out.bytes_per_sample = 8;
        out.compression_method = String("IEEE 64-bit Float", alloc);
    } else if (mem_eq(fcc, "ulaw", 4) || mem_eq(fcc, "ULAW", 4)) {
        out.encoding = AiffEncoding::MuLaw;
        out.bits_per_sample = 8;
        out.bytes_per_sample = 1;
        out.compression_method = String("Mu-law", alloc);
    } else if (mem_eq(fcc, "alaw", 4) || mem_eq(fcc, "ALAW", 4)) {
        out.encoding = AiffEncoding::ALaw;
        out.bits_per_sample = 8;
        out.bytes_per_sample = 1;
        out.compression_method = String("A-law", alloc);
    } else {
        out.encoding = AiffEncoding::Unsupported;
        out.bytes_per_sample = as<u32>((out.bits_per_sample + 7u) / 8u);
        String label = String::with_capacity(9, alloc);
        label.append("AIFC ");
        label.append(StringRef(reinterpret_cast<const char*>(fcc), 4));
        out.compression_method = keel::move(label);
    }

    return out;
}

[[nodiscard]] bool is_valid_aiff_sample_depth(AiffEncoding enc, u16 bps) noexcept {
    switch (enc) {
        case AiffEncoding::PcmBe:
        case AiffEncoding::PcmLe:
            return bps == 8u || bps == 16u || bps == 24u || bps == 32u;
        case AiffEncoding::PcmU8:
        case AiffEncoding::MuLaw:
        case AiffEncoding::ALaw:
            return bps == 8u;
        case AiffEncoding::Float32Be:
            return bps == 32u;
        case AiffEncoding::Float64Be:
            return bps == 64u;
        case AiffEncoding::Unsupported:
            break;
    }
    return false;
}

[[nodiscard]] SampleFormat aiff_native_sample_type(AiffEncoding enc, u16 bps) noexcept {
    switch (enc) {
        case AiffEncoding::PcmU8:
            return SampleFormat::U8;
        case AiffEncoding::MuLaw:
        case AiffEncoding::ALaw:
            return SampleFormat::I16;
        case AiffEncoding::Float32Be:
            return SampleFormat::F32;
        case AiffEncoding::Float64Be:
            return SampleFormat::F64;
        case AiffEncoding::PcmBe:
        case AiffEncoding::PcmLe:
            if (bps == 8u) return SampleFormat::I8;
            if (bps == 16u) return SampleFormat::I16;
            return SampleFormat::I32;
        case AiffEncoding::Unsupported:
            break;
    }
    return SampleFormat::F64;
}

template <typename OutT, typename SampleDecodeFn>
inline void decode_chunk_typed(const u8* raw, u64 chunk_frames, u64 out_off, u64 total_frames, u16 num_channels,
                               usize frame_stride, usize bytes_per_sample, ChannelLayout layout, OutT* dst,
                               SampleDecodeFn&& decode_sample) noexcept {
    const usize n = as<usize>(chunk_frames);
    if (layout == ChannelLayout::Planar) {
        const usize stride_out = as<usize>(total_frames);
        const usize base_off = as<usize>(out_off);
        const u8* p = raw;
        for (usize t = 0; t < n; ++t, p += frame_stride) {
            const u8* s = p;
            const usize pos = base_off + t;
            for (u16 ch = 0; ch < num_channels; ++ch, s += bytes_per_sample) {
                dst[as<usize>(ch) * stride_out + pos] = decode_sample(s);
            }
        }
    } else {
        OutT* out_p = dst + as<usize>(out_off) * as<usize>(num_channels);
        const u8* p = raw;
        for (usize t = 0; t < n; ++t, p += frame_stride) {
            const u8* s = p;
            for (u16 ch = 0; ch < num_channels; ++ch, s += bytes_per_sample) {
                *out_p++ = decode_sample(s);
            }
        }
    }
}

} // namespace aiff_detail
} // namespace

Result<AiffHeader> read_aiff_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (file_len < 12ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    u8 form_hdr[12]{};
    const Error rerr = reader.read_exact(0ULL, MutArrayRef<u8>(form_hdr, sizeof(form_hdr)));
    if (rerr.is_err()) [[unlikely]] {
        return rerr;
    }
    const bool is_aifc = mem_eq(form_hdr + 8, "AIFC", 4);
    const bool is_aiff_tag = mem_eq(form_hdr + 8, "AIFF", 4);
    if (!mem_eq(form_hdr, "FORM", 4) || (!is_aiff_tag && !is_aifc)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    KEEL_TRY_ASSIGN(const aiff_detail::AiffChunks chunks, aiff_detail::scan_aiff_chunks(reader, opts.read_metadata));
    KEEL_TRY_ASSIGN(aiff_detail::ParsedComm comm,
                    aiff_detail::parse_comm_chunk(reader, is_aifc, chunks.comm, dst_alloc));

    AiffHeader out;
    out.encoding = comm.encoding;
    out.bytes_per_sample = comm.bytes_per_sample;
    out.frame_stride = as<u32>(comm.channels) * comm.bytes_per_sample;
    out.native_sample_type = aiff_detail::aiff_native_sample_type(comm.encoding, comm.bits_per_sample);
    out.is_aifc = is_aifc;

    out.info.format = AudioFormat::Aiff;
    out.info.compression_method = keel::move(comm.compression_method);
    out.info.channels = comm.channels;
    out.info.sample_rate = comm.sample_rate;
    out.info.bits_per_sample = comm.bits_per_sample;
    out.info.total_frames = comm.num_frames;
    out.info.duration_sec = as<f64>(comm.num_frames) / comm.sample_rate;
    if (out.info.duration_sec > 0.0 && file_len > 0ULL) {
        out.info.bit_rate_kbps =
            audio_detail::safe_f64_to_u32((as<f64>(file_len) * 8.0) / (out.info.duration_sec * 1000.0));
    }

    if (chunks.ssnd.found && chunks.ssnd.size >= 8ULL) {
        out.has_ssnd = true;
        if (chunks.ssnd.offset <= file_len && file_len - chunks.ssnd.offset >= 8ULL) {
            u8 ssnd_hdr[8]{};
            if (reader.read_exact(chunks.ssnd.offset, MutArrayRef<u8>(ssnd_hdr, sizeof(ssnd_hdr))).is_ok()) {
                const u64 ssnd_offset = as<u64>(audio_detail::read_u32_be(ssnd_hdr));
                if (ssnd_offset <= chunks.ssnd.size - 8ULL &&
                    ssnd_offset <= file_len - (chunks.ssnd.offset + 8ULL)) {
                    out.data_offset = chunks.ssnd.offset + 8ULL + ssnd_offset;
                    out.data_size = chunks.ssnd.size - (8ULL + ssnd_offset);
                } else {
                    out.data_offset = file_len + 1ULL; // Sentinel for truncated SSND offset
                    out.data_size = 0ULL;
                }
            }
        } else {
            out.data_offset = file_len + 1ULL;
            out.data_size = 0ULL;
        }
    }

    if (opts.read_metadata) {
        aiff_detail::parse_aiff_metadata(reader, chunks, out.info.metadata, dst_alloc);
    }
    return out;
}

Result<AudioDecodeInfo> decode_aiff_into(const ByteReader& reader, const AiffHeader& hdr,
                                         const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                         Allocator* alloc) {
    if (hdr.info.format != AudioFormat::Aiff || hdr.info.channels == 0u || hdr.info.channels > 0xFFFFu ||
        !(hdr.info.sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (hdr.encoding == AiffEncoding::Unsupported ||
        !aiff_detail::is_valid_aiff_sample_depth(hdr.encoding, hdr.info.bits_per_sample)) [[unlikely]] {
        return ErrorCode::NotSupported;
    }

    const u64 available_frames = hdr.info.total_frames;
    if (available_frames > 0ULL && !hdr.has_ssnd) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    KEEL_TRY_ASSIGN(const audio_detail::FrameWindow win, audio_detail::compute_frame_window(available_frames, opts));

    const u16 nch = as<u16>(hdr.info.channels);
    const u16 bps = hdr.info.bits_per_sample;
    const SampleFormat out_type =
        opts.native_sample_type ? aiff_detail::aiff_native_sample_type(hdr.encoding, bps) : SampleFormat::F64;

    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    AudioDecodeInfo dec(dst_alloc);
    dec.sample_rate = hdr.info.sample_rate;
    dec.bits_per_sample = bps;
    dec.channels = nch;
    dec.frames = win.count;
    dec.total_source_frames = available_frames;
    dec.sample_type = out_type;
    dec.layout = opts.layout;
    if (opts.read_metadata) {
        dec.metadata = hdr.info.metadata.clone(dst_alloc);
    }

    if (win.count == 0ULL) {
        return dec;
    }

    const u64 file_len = reader.size();
    if (hdr.data_offset > file_len) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    const usize bps_bytes = as<usize>(hdr.bytes_per_sample);
    const usize block_align = as<usize>(nch) * bps_bytes;
    const u64 max_data_bytes = keel::min(file_len - hdr.data_offset, hdr.data_size);
    const u64 end_frame = win.start + win.count;
    if (block_align == 0u || end_frame > max_data_bytes / as<u64>(block_align)) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    KEEL_TRY_ASSIGN(MutArrayRef<u8> out_bytes,
                    audio_detail::request_output_buffer(alloc_out, win.count, nch, out_type));

    const u64 start_byte = hdr.data_offset + win.start * as<u64>(block_align);
    const u64 nframes = win.count;
    const ChannelLayout layout = opts.layout;
    const AiffEncoding enc = hdr.encoding;

    ArenaTemp scratch = get_scratch(dst_alloc);
    ErrorCode stream_ec = ErrorCode::Ok;

    if (!opts.native_sample_type) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, bps_bytes, layout, dst,
                                                    fn);
                });
        };
        switch (enc) {
            case AiffEncoding::PcmBe:
                if (bps == 8u) {
                    run_f64([](const u8* s) noexcept { return as<f64>(as<i8>(*s)) * (1.0 / 128.0); });
                } else if (bps == 16u) {
                    run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_be(s)) * (1.0 / 32768.0); });
                } else if (bps == 24u) {
                    run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_be(s)) * (1.0 / 8388608.0); });
                } else {
                    run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i32_be(s)) * (1.0 / 2147483648.0); });
                }
                break;
            case AiffEncoding::PcmLe:
                if (bps == 8u) {
                    run_f64([](const u8* s) noexcept { return as<f64>(as<i8>(*s)) * (1.0 / 128.0); });
                } else if (bps == 16u) {
                    run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_le(s)) * (1.0 / 32768.0); });
                } else if (bps == 24u) {
                    run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_le(s)) * (1.0 / 8388608.0); });
                } else {
                    run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i32_le(s)) * (1.0 / 2147483648.0); });
                }
                break;
            case AiffEncoding::PcmU8:
                run_f64([](const u8* s) noexcept { return (as<f64>(*s) - 128.0) * (1.0 / 128.0); });
                break;
            case AiffEncoding::Float32Be:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_be(s)); });
                break;
            case AiffEncoding::Float64Be:
                run_f64([](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
                break;
            case AiffEncoding::MuLaw:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::decode_mu_law(*s)) * (1.0 / 32768.0); });
                break;
            case AiffEncoding::ALaw:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::decode_a_law(*s)) * (1.0 / 32768.0); });
                break;
            case AiffEncoding::Unsupported:
                return ErrorCode::NotSupported;
        }
    } else if (out_type == SampleFormat::U8) {
        u8* dst = out_bytes.data();
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, 1u, layout, dst,
                                                [](const u8* s) noexcept { return *s; });
            });
    } else if (out_type == SampleFormat::I8) {
        i8* dst = reinterpret_cast<i8*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, 1u, layout, dst,
                                                [](const u8* s) noexcept { return as<i8>(*s); });
            });
    } else if (out_type == SampleFormat::I16) {
        i16* dst = reinterpret_cast<i16*>(out_bytes.data());
        auto run_i16 = [&](usize elem_bytes, auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, elem_bytes, layout, dst,
                                                    fn);
                });
        };
        if (enc == AiffEncoding::MuLaw) {
            run_i16(1u, [](const u8* s) noexcept { return audio_detail::decode_mu_law(*s); });
        } else if (enc == AiffEncoding::ALaw) {
            run_i16(1u, [](const u8* s) noexcept { return audio_detail::decode_a_law(*s); });
        } else if (enc == AiffEncoding::PcmLe) {
            run_i16(2u, [](const u8* s) noexcept { return audio_detail::read_i16_le(s); });
        } else {
            run_i16(2u, [](const u8* s) noexcept { return audio_detail::read_i16_be(s); });
        }
    } else if (out_type == SampleFormat::I32) {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        auto run_i32 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, bps_bytes, layout, dst,
                                                    fn);
                });
        };
        if (enc == AiffEncoding::PcmLe) {
            if (bps == 24u) {
                run_i32([](const u8* s) noexcept { return audio_detail::read_i24_le(s); });
            } else {
                run_i32([](const u8* s) noexcept { return audio_detail::read_i32_le(s); });
            }
        } else {
            if (bps == 24u) {
                run_i32([](const u8* s) noexcept { return audio_detail::read_i24_be(s); });
            } else {
                run_i32([](const u8* s) noexcept { return audio_detail::read_i32_be(s); });
            }
        }
    } else if (out_type == SampleFormat::F32) {
        f32* dst = reinterpret_cast<f32*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, 4u, layout, dst,
                                                [](const u8* s) noexcept { return audio_detail::read_f32_be(s); });
            });
    } else {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                aiff_detail::decode_chunk_typed(raw, cf, off, nframes, nch, block_align, 8u, layout, dst,
                                                [](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
            });
    }

    if (stream_ec != ErrorCode::Ok) [[unlikely]] {
        return stream_ec;
    }
    return dec;
}

Result<AudioBuffer> decode_aiff(const ByteReader& reader, const AiffHeader& hdr, const AudioDecodeOptions& opts,
                                Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_aiff_into(reader, hdr, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> decode_aiff(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    ArenaTemp scratch = get_scratch(alloc);
    KEEL_TRY_ASSIGN(AiffHeader hdr, read_aiff_header(reader, AudioHeaderOptions{opts.read_metadata}, scratch.allocator()));
    return decode_aiff(reader, hdr, opts, alloc);
}

Result<Array<u8>> encode_aiff(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
    const ErrorCode v_ec = audio_detail::validate_encode_view(view);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return v_ec;
    }

    u16 bps = 16;
    bool use_float = false;
    const ErrorCode f_ec = audio_detail::resolve_encode_format(view, opts, bps, use_float);
    if (f_ec != ErrorCode::Ok) [[unlikely]] {
        return f_ec;
    }
    if (view.channels > 0xFFFFu || view.frames > 0xFFFFFFFFULL) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    const usize bytes_per_sample = as<usize>(bps / 8u);
    const u64 block_align = as<u64>(view.channels) * as<u64>(bytes_per_sample);
    if (view.frames > (0xFFFFFFFFULL - 8ULL) / block_align) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    const u64 data_size_u64 = view.frames * block_align;
    const u32 ssnd_size = as<u32>(8ULL + data_size_u64);
    const u64 ssnd_padded = as<u64>(ssnd_size) + (as<u64>(ssnd_size) & 1ULL);

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);
    ArenaArray<u8> meta(scratch.arena());

    auto append_meta_chunk = [&](const char (&id)[5], StringRef text) -> ErrorCode {
        if (text.empty()) return ErrorCode::Ok;
        if (text.size() > 0xFFFFFFFFu) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
        audio_detail::write_fourcc(meta, id);
        audio_detail::write_u32_be(meta, as<u32>(text.size()));
        meta.append(ArrayRef<u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
        if ((text.size() & 1u) != 0u) {
            meta.push_back(0u);
        }
        return ErrorCode::Ok;
    };

    if (append_meta_chunk("NAME", opts.title) != ErrorCode::Ok ||
        append_meta_chunk("AUTH", opts.artist) != ErrorCode::Ok ||
        append_meta_chunk("ANNO", opts.comment) != ErrorCode::Ok) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    const u32 comm_size = use_float ? 24u : 18u;
    const u64 fver_total = use_float ? 12ULL : 0ULL;
    const u64 form_size_u64 = 4ULL + fver_total + (8ULL + as<u64>(comm_size)) + (8ULL + ssnd_padded) +
                              as<u64>(meta.size());
    if (form_size_u64 > 0xFFFFFFFFULL) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    Array<u8> out = Array<u8>::with_capacity(as<usize>(form_size_u64 + 8ULL), dst_alloc);

    audio_detail::write_fourcc(out, "FORM");
    audio_detail::write_u32_be(out, as<u32>(form_size_u64));
    if (use_float) {
        audio_detail::write_fourcc(out, "AIFC");
        audio_detail::write_fourcc(out, "FVER");
        audio_detail::write_u32_be(out, 4u);
        audio_detail::write_u32_be(out, 0xA2805140u);
    } else {
        audio_detail::write_fourcc(out, "AIFF");
    }

    audio_detail::write_fourcc(out, "COMM");
    audio_detail::write_u32_be(out, comm_size);
    audio_detail::write_u16_be(out, as<u16>(view.channels));
    audio_detail::write_u32_be(out, as<u32>(view.frames));
    audio_detail::write_u16_be(out, bps);
    aiff_detail::write_extended80_be(out, view.sample_rate);
    if (use_float) {
        if (bps == 32u) {
            audio_detail::write_fourcc(out, "fl32");
        } else {
            audio_detail::write_fourcc(out, "fl64");
        }
        out.push_back(0u); // empty Pascal compression name
        out.push_back(0u); // even-alignment pad byte
    }

    audio_detail::write_fourcc(out, "SSND");
    audio_detail::write_u32_be(out, ssnd_size);
    audio_detail::write_u32_be(out, 0u); // offset
    audio_detail::write_u32_be(out, 0u); // blockSize

    for (u64 t = 0; t < view.frames; ++t) {
        for (u32 ch = 0; ch < view.channels; ++ch) {
            const usize idx = audio_detail::sample_index(t, ch, view.frames, view.channels, view.layout);
            if (use_float) {
                if (bps == 32u) {
                    audio_detail::write_f32_be(out, audio_detail::view_sample_f32(view, idx));
                } else {
                    audio_detail::write_f64_be(out, audio_detail::view_sample_f64(view, idx));
                }
            } else if (bps == 8u) {
                out.push_back(as<u8>(audio_detail::view_sample_i8_pcm(view, idx)));
            } else if (bps == 16u) {
                audio_detail::write_u16_be(out, as<u16>(audio_detail::view_sample_i16_pcm(view, idx)));
            } else if (bps == 24u) {
                audio_detail::write_i24_be(out, audio_detail::view_sample_i24_pcm(view, idx));
            } else {
                audio_detail::write_u32_be(out, as<u32>(audio_detail::view_sample_i32_pcm(view, idx)));
            }
        }
    }
    if ((ssnd_size & 1u) != 0u) {
        out.push_back(0u);
    }

    if (!meta.empty()) {
        out.append(ArrayRef<u8>(meta.data(), meta.size()));
    }

    return out;
}

} // namespace keel::audiofile
