#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_au(const ByteReader& reader) noexcept {
    u8 hdr[4]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 4u) return false;
    return mem_eq(hdr, ".snd", 4);
}

namespace {
namespace au_detail {

struct AuEncodingSpec {
    u16 bits_per_sample = 0;
    u32 bytes_per_sample = 0;
    SampleFormat native_type = SampleFormat::F64;
    StringRef label{};
    bool supported = false;
};

[[nodiscard]] AuEncodingSpec describe_au_encoding(u32 encoding) noexcept {
    switch (encoding) {
        case 1u:
            return {8u, 1u, SampleFormat::I16, "Mu-law", true};
        case 2u:
            return {8u, 1u, SampleFormat::I8, "Linear 8-bit PCM", true};
        case 3u:
            return {16u, 2u, SampleFormat::I16, "Linear 16-bit PCM", true};
        case 4u:
            return {24u, 3u, SampleFormat::I32, "Linear 24-bit PCM", true};
        case 5u:
            return {32u, 4u, SampleFormat::I32, "Linear 32-bit PCM", true};
        case 6u:
            return {32u, 4u, SampleFormat::F32, "IEEE 32-bit Float", true};
        case 7u:
            return {64u, 8u, SampleFormat::F64, "IEEE 64-bit Float", true};
        case 27u:
            return {8u, 1u, SampleFormat::I16, "A-law", true};
        default:
            break;
    }
    return {0u, 2u, SampleFormat::F64, {}, false};
}

[[nodiscard]] String parse_au_annotation(const ByteReader& reader, u32 data_offset, Allocator* alloc) {
    if (data_offset <= 24u) {
        return String(alloc);
    }
    constexpr u32 kMaxAnnotBytes = 1024u * 1024u;
    const usize annot_cap = as<usize>(keel::min<u32>(data_offset - 24u, kMaxAnnotBytes));
    const ArrayRef<u8> view = reader.contiguous_view();
    if (!view.empty()) {
        const u8* ptr = view.data() + 24u;
        usize annot_len = annot_cap;
        for (usize i = 0; i < annot_len; ++i) {
            if (ptr[i] == 0u) {
                annot_len = i;
                break;
            }
        }
        return audio_detail::make_trimmed_string(ptr, annot_len, alloc);
    }
    ArenaTemp scratch = get_scratch(alloc);
    Array<u8> buf(annot_cap, u8{0}, scratch.allocator());
    if (reader.read_exact(24ULL, buf.as_mut_ref()).is_err()) {
        return String(alloc);
    }
    usize annot_len = annot_cap;
    for (usize i = 0; i < annot_len; ++i) {
        if (buf[i] == 0u) {
            annot_len = i;
            break;
        }
    }
    return audio_detail::make_trimmed_string(buf.data(), annot_len, alloc);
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

} // namespace au_detail
} // namespace

Result<AuHeader> read_au_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (file_len < 4ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    u8 hdr[24]{};
    const auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err()) [[unlikely]] {
        return r.error();
    }
    if (r.value() < 4u) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    if (!mem_eq(hdr, ".snd", 4)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (r.value() < 24u) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    const u32 data_offset = audio_detail::read_u32_be(hdr + 4);
    const u32 data_size = audio_detail::read_u32_be(hdr + 8);
    const u32 encoding = audio_detail::read_u32_be(hdr + 12);
    const u32 sample_rate = audio_detail::read_u32_be(hdr + 16);
    const u32 num_channels = audio_detail::read_u32_be(hdr + 20);

    if (data_offset < 24u || num_channels == 0u || num_channels > 0xFFFFu || sample_rate == 0u) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (as<u64>(data_offset) > file_len) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    const au_detail::AuEncodingSpec spec = au_detail::describe_au_encoding(encoding);
    const u64 remaining = file_len - as<u64>(data_offset);
    const u64 declared_bytes = (data_size != 0xFFFFFFFFu) ? as<u64>(data_size) : remaining;
    const u32 frame_stride = num_channels * spec.bytes_per_sample;

    AuHeader out;
    out.encoding = encoding;
    out.bytes_per_sample = spec.bytes_per_sample;
    out.frame_stride = frame_stride;
    out.data_offset = as<u64>(data_offset);
    out.data_size = declared_bytes;
    out.native_sample_type = spec.native_type;
    out.encoding_supported = spec.supported;

    out.info.format = AudioFormat::Au;
    out.info.channels = num_channels;
    out.info.sample_rate = as<f64>(sample_rate);
    out.info.bits_per_sample = spec.bits_per_sample;
    if (spec.supported) {
        out.info.compression_method = String(spec.label, dst_alloc);
    } else {
        out.info.compression_method = audio_detail::format_label_u32("Encoding ", encoding, dst_alloc);
    }
    if (opts.read_metadata) {
        out.info.metadata.comment = au_detail::parse_au_annotation(reader, data_offset, dst_alloc);
    }

    if (frame_stride > 0u) {
        out.info.total_frames = declared_bytes / as<u64>(frame_stride);
        out.info.duration_sec = as<f64>(out.info.total_frames) / out.info.sample_rate;
        if (out.info.duration_sec > 0.0 && file_len > 0ULL) {
            out.info.bit_rate_kbps =
                audio_detail::safe_f64_to_u32((as<f64>(file_len) * 8.0) / (out.info.duration_sec * 1000.0));
        }
    }

    return out;
}

Result<AudioDecodeInfo> decode_au_into(const ByteReader& reader, const AuHeader& hdr,
                                       const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                       Allocator* alloc) {
    if (hdr.info.format != AudioFormat::Au || hdr.info.channels == 0u || hdr.info.channels > 0xFFFFu ||
        !(hdr.info.sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (!hdr.encoding_supported) [[unlikely]] {
        return ErrorCode::NotSupported;
    }

    const u16 num_channels = as<u16>(hdr.info.channels);
    const usize bps_bytes = as<usize>(hdr.bytes_per_sample);
    const usize block_align = as<usize>(num_channels) * bps_bytes;
    const u64 available_frames = (block_align > 0u) ? (hdr.data_size / as<u64>(block_align)) : 0ULL;

    KEEL_TRY_ASSIGN(const audio_detail::FrameWindow win, audio_detail::compute_frame_window(available_frames, opts));

    const SampleFormat out_type = opts.native_sample_type ? hdr.native_sample_type : SampleFormat::F64;
    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    AudioDecodeInfo dec(dst_alloc);
    dec.sample_rate = hdr.info.sample_rate;
    dec.bits_per_sample = hdr.info.bits_per_sample;
    dec.channels = num_channels;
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
    const u64 remaining = file_len - hdr.data_offset;
    const u64 end_frame = win.start + win.count;
    if (end_frame > remaining / as<u64>(block_align)) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    KEEL_TRY_ASSIGN(MutArrayRef<u8> out_bytes,
                    audio_detail::request_output_buffer(alloc_out, win.count, num_channels, out_type));

    const u64 start_byte = hdr.data_offset + win.start * as<u64>(block_align);
    const u64 nframes = win.count;
    const ChannelLayout layout = opts.layout;
    const u32 encoding = hdr.encoding;

    ArenaTemp scratch = get_scratch(dst_alloc);
    ErrorCode stream_ec = ErrorCode::Ok;

    if (!opts.native_sample_type) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, bps_bytes, layout,
                                                  dst, fn);
                });
        };
        switch (encoding) {
            case 1u:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::decode_mu_law(*s)) * (1.0 / 32768.0); });
                break;
            case 2u:
                run_f64([](const u8* s) noexcept { return as<f64>(as<i8>(*s)) * (1.0 / 128.0); });
                break;
            case 3u:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_be(s)) * (1.0 / 32768.0); });
                break;
            case 4u:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_be(s)) * (1.0 / 8388608.0); });
                break;
            case 5u:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i32_be(s)) * (1.0 / 2147483648.0); });
                break;
            case 6u:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_be(s)); });
                break;
            case 7u:
                run_f64([](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
                break;
            case 27u:
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::decode_a_law(*s)) * (1.0 / 32768.0); });
                break;
            default:
                return ErrorCode::NotSupported;
        }
    } else if (out_type == SampleFormat::I8) {
        i8* dst = reinterpret_cast<i8*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, 1u, layout, dst,
                                              [](const u8* s) noexcept { return as<i8>(*s); });
            });
    } else if (out_type == SampleFormat::I16) {
        i16* dst = reinterpret_cast<i16*>(out_bytes.data());
        auto run_i16 = [&](usize elem_bytes, auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, elem_bytes, layout,
                                                  dst, fn);
                });
        };
        if (encoding == 1u) {
            run_i16(1u, [](const u8* s) noexcept { return audio_detail::decode_mu_law(*s); });
        } else if (encoding == 27u) {
            run_i16(1u, [](const u8* s) noexcept { return audio_detail::decode_a_law(*s); });
        } else {
            run_i16(2u, [](const u8* s) noexcept { return audio_detail::read_i16_be(s); });
        }
    } else if (out_type == SampleFormat::I32) {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        if (encoding == 4u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, 3u, layout, dst,
                                                  [](const u8* s) noexcept { return audio_detail::read_i24_be(s); });
                });
        } else {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, block_align, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, 4u, layout, dst,
                                                  [](const u8* s) noexcept { return audio_detail::read_i32_be(s); });
                });
        }
    } else if (out_type == SampleFormat::F32) {
        f32* dst = reinterpret_cast<f32*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, 4u, layout, dst,
                                              [](const u8* s) noexcept { return audio_detail::read_f32_be(s); });
            });
    } else {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, block_align, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                au_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, block_align, 8u, layout, dst,
                                              [](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
            });
    }

    if (stream_ec != ErrorCode::Ok) [[unlikely]] {
        return stream_ec;
    }
    return dec;
}

Result<AudioBuffer> decode_au(const ByteReader& reader, const AuHeader& hdr, const AudioDecodeOptions& opts,
                              Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_au_into(reader, hdr, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> decode_au(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    ArenaTemp scratch = get_scratch(alloc);
    KEEL_TRY_ASSIGN(AuHeader hdr, read_au_header(reader, AudioHeaderOptions{opts.read_metadata}, scratch.allocator()));
    return decode_au(reader, hdr, opts, alloc);
}

Result<Array<u8>> encode_au(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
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

    const f64 sr_rounded = keel::round(view.sample_rate);
    if (!(sr_rounded >= 1.0 && sr_rounded <= as<f64>(0xFFFFFFFFu))) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const u32 sample_rate_u32 = as<u32>(sr_rounded);

    u32 encoding = 3u;
    usize bytes_per_sample = 2u;
    if (use_float) {
        if (bps == 32u) {
            encoding = 6u;
            bytes_per_sample = 4u;
        } else {
            encoding = 7u;
            bytes_per_sample = 8u;
        }
    } else if (bps == 8u) {
        encoding = 2u;
        bytes_per_sample = 1u;
    } else if (bps == 16u) {
        encoding = 3u;
        bytes_per_sample = 2u;
    } else if (bps == 24u) {
        encoding = 4u;
        bytes_per_sample = 3u;
    } else {
        encoding = 5u;
        bytes_per_sample = 4u;
    }

    if (opts.comment.size() > 0xFFFFFFD0u) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    usize header_size = 24u + opts.comment.size();
    if ((header_size & 7u) != 0u) {
        header_size += 8u - (header_size & 7u);
    }

    const u64 block_align = as<u64>(view.channels) * as<u64>(bytes_per_sample);
    if (view.frames > 0xFFFFFFFFULL / block_align) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const u64 data_size_u64 = view.frames * block_align;
    if (data_size_u64 > as<u64>(Limits<usize>::kMax) - as<u64>(header_size)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    Array<u8> out = Array<u8>::with_capacity(header_size + as<usize>(data_size_u64), dst_alloc);

    audio_detail::write_fourcc(out, ".snd");
    audio_detail::write_u32_be(out, as<u32>(header_size));
    audio_detail::write_u32_be(out, as<u32>(data_size_u64));
    audio_detail::write_u32_be(out, encoding);
    audio_detail::write_u32_be(out, sample_rate_u32);
    audio_detail::write_u32_be(out, view.channels);

    if (!opts.comment.empty()) {
        out.append(ArrayRef<u8>(reinterpret_cast<const u8*>(opts.comment.data()), opts.comment.size()));
    }
    while (out.size() < header_size) {
        out.push_back(0u);
    }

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

    return out;
}

} // namespace keel::audiofile
