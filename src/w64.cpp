#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_w64(const ByteReader& reader) noexcept {
    u8 hdr[40]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 16u) return false;
    if (!mem_eq(hdr, audio_detail::kW64GuidRiff, 16)) return false;
    if (r.value() >= 40u && !mem_eq(hdr + 24, audio_detail::kW64GuidWave, 16)) return false;
    return true;
}

namespace {
namespace w64_detail {

struct W64Chunk {
    u64 offset = 0;
    u64 size = 0;
    bool found = false;
};

struct W64Chunks {
    W64Chunk fmt{};
    W64Chunk data{};
    W64Chunk list_info{};
};

[[nodiscard]] Result<W64Chunks> scan_w64_chunks(const ByteReader& reader, bool read_metadata) noexcept {
    W64Chunks out{};
    const u64 file_len = reader.size();
    u64 pos = 40ULL;

    while (pos + 24ULL <= file_len) {
        u8 chdr[24]{};
        const Error herr = reader.read_exact(pos, MutArrayRef<u8>(chdr, sizeof(chdr)));
        if (herr.is_err()) [[unlikely]] {
            return herr;
        }
        const u64 chunk_total = audio_detail::read_u64_le(chdr + 16);
        if (chunk_total < 24ULL) [[unlikely]] {
            return ErrorCode::InvalidData;
        }
        const u64 payload = pos + 24ULL;
        const u64 payload_size = chunk_total - 24ULL;

        if (!out.fmt.found && mem_eq(chdr, audio_detail::kW64GuidFmt, 16)) {
            out.fmt = {payload, payload_size, true};
        } else if (!out.data.found && mem_eq(chdr, audio_detail::kW64GuidData, 16)) {
            out.data = {payload, payload_size, true};
        } else if (read_metadata && !out.list_info.found && mem_eq(chdr, audio_detail::kW64GuidList, 16)) {
            if (payload_size >= 4ULL && payload_size <= file_len - payload) {
                u8 tag4[4]{};
                if (reader.read_exact(payload, MutArrayRef<u8>(tag4, sizeof(tag4))).is_ok() &&
                    mem_eq(tag4, "INFO", 4)) {
                    out.list_info = {payload, payload_size, true};
                }
            }
        }

        if (!read_metadata && out.fmt.found && out.data.found) {
            break;
        }

        const u64 pad = (8ULL - (chunk_total & 7ULL)) & 7ULL;
        if (chunk_total > Limits<u64>::kMax - pad) {
            break;
        }
        const u64 advance = chunk_total + pad;
        if (advance > file_len - pos) {
            break;
        }
        pos += advance;
    }
    return out;
}

void parse_w64_list_info(const ByteReader& reader, const W64Chunk& list_chunk, AudioMetadata& meta, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (!list_chunk.found || list_chunk.size < 4ULL || list_chunk.offset > file_len ||
        list_chunk.size > file_len - list_chunk.offset) {
        return;
    }
    constexpr u64 kMaxListInfoBytes = 4ULL * 1024ULL * 1024ULL;
    if (list_chunk.size > kMaxListInfoBytes) {
        return;
    }
    const usize sz = as<usize>(list_chunk.size);
    const ArrayRef<u8> view = reader.contiguous_view();
    if (!view.empty()) {
        audio_detail::parse_riff_list_info_bytes(view.data() + as<usize>(list_chunk.offset), sz, meta, alloc);
        return;
    }
    ArenaTemp scratch = get_scratch(alloc);
    Array<u8> buf(sz, u8{0}, scratch.allocator());
    if (reader.read_exact(list_chunk.offset, buf.as_mut_ref()).is_ok()) {
        audio_detail::parse_riff_list_info_bytes(buf.data(), sz, meta, alloc);
    }
}

[[nodiscard]] bool is_supported_w64_encoding(u16 format_tag, u16 bps) noexcept {
    if (format_tag == 1u) {
        return bps == 8u || bps == 16u || bps == 24u || bps == 32u;
    }
    if (format_tag == 3u) {
        return bps == 32u || bps == 64u;
    }
    if (format_tag == 6u || format_tag == 7u) {
        return bps == 8u;
    }
    return false;
}

[[nodiscard]] SampleFormat w64_native_sample_type(u16 format_tag, u16 bps) noexcept {
    if (format_tag == 3u) {
        return (bps == 64u) ? SampleFormat::F64 : SampleFormat::F32;
    }
    if (format_tag == 6u || format_tag == 7u) {
        return SampleFormat::I16;
    }
    if (bps == 8u) return SampleFormat::U8;
    if (bps == 16u) return SampleFormat::I16;
    return SampleFormat::I32;
}

} // namespace w64_detail
} // namespace

Result<W64Header> read_w64_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (file_len < 16ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    u8 root_hdr[40]{};
    const auto r = reader.read_at(0ULL, MutArrayRef<u8>(root_hdr, sizeof(root_hdr)));
    if (r.is_err()) [[unlikely]] {
        return r.error();
    }
    if (r.value() < 16u) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    if (!mem_eq(root_hdr, audio_detail::kW64GuidRiff, 16)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (r.value() < 40u) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    if (!mem_eq(root_hdr + 24, audio_detail::kW64GuidWave, 16)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    KEEL_TRY_ASSIGN(const w64_detail::W64Chunks chunks, w64_detail::scan_w64_chunks(reader, opts.read_metadata));

    if (!chunks.fmt.found || chunks.fmt.size < 16ULL) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (chunks.fmt.offset > file_len || chunks.fmt.size > file_len - chunks.fmt.offset) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    const usize fmt_read = (chunks.fmt.size >= 40ULL) ? 40u : 16u;
    u8 f[40]{};
    const Error ferr = reader.read_exact(chunks.fmt.offset, MutArrayRef<u8>(f, fmt_read));
    if (ferr.is_err()) [[unlikely]] {
        return ferr;
    }

    u16 format_tag = audio_detail::read_u16_le(f);
    const u16 num_channels = audio_detail::read_u16_le(f + 2);
    const u32 sample_rate = audio_detail::read_u32_le(f + 4);
    const u32 byte_rate = audio_detail::read_u32_le(f + 8);
    const u16 block_align = audio_detail::read_u16_le(f + 12);
    const u16 bits_per_sample = audio_detail::read_u16_le(f + 14);

    if (format_tag == 0xFFFEu && fmt_read >= 40u) {
        format_tag = audio_detail::read_u16_le(f + 24);
    }
    if (num_channels == 0u || sample_rate == 0u) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    W64Header out;
    out.format_tag = format_tag;
    out.block_align = block_align;
    out.has_data = chunks.data.found;
    out.native_sample_type = w64_detail::w64_native_sample_type(format_tag, bits_per_sample);

    out.info.format = AudioFormat::W64;
    out.info.channels = num_channels;
    out.info.sample_rate = as<f64>(sample_rate);
    out.info.bits_per_sample = bits_per_sample;
    out.info.bit_rate_kbps = as<u32>((as<u64>(byte_rate) * 8ULL) / 1000ULL);

    switch (format_tag) {
        case 1u:
            out.info.compression_method = String("Uncompressed", dst_alloc);
            break;
        case 3u:
            out.info.compression_method = String("IEEE Float", dst_alloc);
            break;
        case 6u:
            out.info.compression_method = String("A-law", dst_alloc);
            break;
        case 7u:
            out.info.compression_method = String("Mu-law", dst_alloc);
            break;
        default:
            out.info.compression_method = audio_detail::format_label_u32("Format ", format_tag, dst_alloc);
            break;
    }

    const u32 bytes_per_sample = as<u32>((bits_per_sample + 7u) / 8u);
    const u32 min_block_align = as<u32>(num_channels) * bytes_per_sample;
    const u32 eff_stride = (as<u32>(block_align) >= min_block_align && block_align > 0u)
                               ? as<u32>(block_align)
                               : min_block_align;
    out.frame_stride = eff_stride;

    if (chunks.data.found) {
        out.data_offset = chunks.data.offset;
        out.data_size = chunks.data.size;
        if (eff_stride > 0u) {
            out.info.total_frames = chunks.data.size / as<u64>(eff_stride);
            out.info.duration_sec = as<f64>(out.info.total_frames) / out.info.sample_rate;
            if (out.info.bit_rate_kbps == 0u && out.info.duration_sec > 0.0) {
                out.info.bit_rate_kbps =
                    audio_detail::safe_f64_to_u32((as<f64>(file_len) * 8.0) / (out.info.duration_sec * 1000.0));
            }
        }
    }

    if (opts.read_metadata) {
        w64_detail::parse_w64_list_info(reader, chunks.list_info, out.info.metadata, dst_alloc);
    }
    return out;
}

Result<AudioDecodeInfo> decode_w64_into(const ByteReader& reader, const W64Header& hdr,
                                        const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                        Allocator* alloc) {
    if (hdr.info.format != AudioFormat::W64 || hdr.info.channels == 0u || hdr.info.channels > 0xFFFFu ||
        !(hdr.info.sample_rate > 0.0) || !hdr.has_data) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (!w64_detail::is_supported_w64_encoding(hdr.format_tag, hdr.info.bits_per_sample)) [[unlikely]] {
        return ErrorCode::NotSupported;
    }

    const u16 num_channels = as<u16>(hdr.info.channels);
    const u16 bps = hdr.info.bits_per_sample;
    const usize bytes_per_sample = as<usize>((bps + 7u) / 8u);
    const usize min_block_align = as<usize>(num_channels) * bytes_per_sample;
    const usize frame_stride =
        (as<usize>(hdr.frame_stride) >= min_block_align) ? as<usize>(hdr.frame_stride) : min_block_align;

    const u64 available_frames = hdr.data_size / as<u64>(frame_stride);
    KEEL_TRY_ASSIGN(const audio_detail::FrameWindow win, audio_detail::compute_frame_window(available_frames, opts));

    const SampleFormat out_type =
        opts.native_sample_type ? w64_detail::w64_native_sample_type(hdr.format_tag, bps) : SampleFormat::F64;

    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    AudioDecodeInfo dec(dst_alloc);
    dec.sample_rate = hdr.info.sample_rate;
    dec.bits_per_sample = bps;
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
    const u64 end_frame = win.start + win.count;
    if (end_frame > (file_len - hdr.data_offset) / as<u64>(frame_stride)) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    KEEL_TRY_ASSIGN(MutArrayRef<u8> out_bytes,
                    audio_detail::request_output_buffer(alloc_out, win.count, num_channels, out_type));

    const u64 start_byte = hdr.data_offset + win.start * as<u64>(frame_stride);
    const u64 nframes = win.count;
    const ChannelLayout layout = opts.layout;
    const u16 format_tag = hdr.format_tag;

    ArenaTemp scratch = get_scratch(dst_alloc);
    ErrorCode stream_ec = ErrorCode::Ok;

    if (!opts.native_sample_type) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64 = [&](usize elem_b, auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, elem_b, layout,
                                                   dst, fn);
                });
        };
        if (format_tag == 1u && bps == 16u) {
            run_f64(2u, [](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_le(s)) * (1.0 / 32768.0); });
        } else if (format_tag == 1u && bps == 24u) {
            run_f64(3u, [](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_le(s)) * (1.0 / 8388608.0); });
        } else if (format_tag == 1u && bps == 32u) {
            run_f64(4u, [](const u8* s) noexcept {
                return as<f64>(audio_detail::read_i32_le(s)) * (1.0 / 2147483648.0);
            });
        } else if (format_tag == 1u && bps == 8u) {
            run_f64(1u, [](const u8* s) noexcept { return (as<f64>(*s) - 128.0) * (1.0 / 128.0); });
        } else if (format_tag == 3u && bps == 32u) {
            run_f64(4u, [](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_le(s)); });
        } else if (format_tag == 3u && bps == 64u) {
            run_f64(8u, [](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
        } else if (format_tag == 6u) {
            run_f64(1u, [](const u8* s) noexcept { return as<f64>(audio_detail::decode_a_law(*s)) * (1.0 / 32768.0); });
        } else {
            run_f64(1u, [](const u8* s) noexcept { return as<f64>(audio_detail::decode_mu_law(*s)) * (1.0 / 32768.0); });
        }
    } else if (out_type == SampleFormat::F32) {
        f32* dst = reinterpret_cast<f32*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                               [](const u8* s) noexcept { return audio_detail::read_f32_le(s); });
            });
    } else if (out_type == SampleFormat::F64) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 8u, layout, dst,
                                               [](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
            });
    } else if (out_type == SampleFormat::U8) {
        u8* dst = out_bytes.data();
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                               [](const u8* s) noexcept { return *s; });
            });
    } else if (out_type == SampleFormat::I16) {
        i16* dst = reinterpret_cast<i16*>(out_bytes.data());
        if (format_tag == 6u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::decode_a_law(*s); });
                });
        } else if (format_tag == 7u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(
                        raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                        [](const u8* s) noexcept { return audio_detail::decode_mu_law(*s); });
                });
        } else {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 2u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::read_i16_le(s); });
                });
        }
    } else {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        if (bps == 24u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 3u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::read_i24_le(s); });
                });
        } else {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::read_i32_le(s); });
                });
        }
    }

    if (stream_ec != ErrorCode::Ok) [[unlikely]] {
        return stream_ec;
    }
    return dec;
}

Result<AudioBuffer> decode_w64(const ByteReader& reader, const W64Header& hdr, const AudioDecodeOptions& opts,
                               Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_w64_into(reader, hdr, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> decode_w64(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    ArenaTemp scratch = get_scratch(alloc);
    KEEL_TRY_ASSIGN(W64Header hdr, read_w64_header(reader, AudioHeaderOptions{opts.read_metadata}, scratch.allocator()));
    return decode_w64(reader, hdr, opts, alloc);
}

Result<Array<u8>> encode_w64(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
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

    if (view.channels > 0xFFFFu) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize bytes_per_sample = as<usize>(bps / 8u);
    const usize block_align = as<usize>(view.channels) * bytes_per_sample;
    if (block_align > 0xFFFFu) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    const f64 sr_rounded = keel::round(view.sample_rate);
    if (!(sr_rounded >= 1.0 && sr_rounded <= as<f64>(0xFFFFFFFFu))) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const u32 sample_rate_u32 = as<u32>(sr_rounded);
    const u64 byte_rate_u64 = as<u64>(sample_rate_u32) * as<u64>(block_align);
    const u32 byte_rate = (byte_rate_u64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : as<u32>(byte_rate_u64);

    if (view.frames > (Limits<u64>::kMax - 256ULL) / as<u64>(block_align)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const u64 data_size_u64 = view.frames * as<u64>(block_align);
    const u64 data_chunk_size = 24ULL + data_size_u64;
    const u64 data_pad = (8ULL - (data_chunk_size & 7ULL)) & 7ULL;

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);
    ArenaArray<u8> list_info(scratch.arena());
    const ErrorCode m_ec = audio_detail::build_riff_list_info_payload(opts, list_info);
    if (m_ec != ErrorCode::Ok) [[unlikely]] {
        return m_ec;
    }

    const u64 list_chunk_size = list_info.empty() ? 0ULL : (24ULL + as<u64>(list_info.size()));
    const u64 list_pad = list_info.empty() ? 0ULL : ((8ULL - (list_chunk_size & 7ULL)) & 7ULL);
    const u64 total_file_bytes = 40ULL + 40ULL + (data_chunk_size + data_pad) + (list_chunk_size + list_pad);
    if (total_file_bytes > as<u64>(Limits<usize>::kMax)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    Array<u8> out = Array<u8>::with_capacity(as<usize>(total_file_bytes), dst_alloc);
    out.append(ArrayRef<u8>(audio_detail::kW64GuidRiff, 16));
    audio_detail::write_u64_le(out, total_file_bytes);
    out.append(ArrayRef<u8>(audio_detail::kW64GuidWave, 16));

    const u16 format_tag = use_float ? u16{3} : u16{1};
    out.append(ArrayRef<u8>(audio_detail::kW64GuidFmt, 16));
    audio_detail::write_u64_le(out, 40ULL);
    audio_detail::write_u16_le(out, format_tag);
    audio_detail::write_u16_le(out, as<u16>(view.channels));
    audio_detail::write_u32_le(out, sample_rate_u32);
    audio_detail::write_u32_le(out, byte_rate);
    audio_detail::write_u16_le(out, as<u16>(block_align));
    audio_detail::write_u16_le(out, bps);

    out.append(ArrayRef<u8>(audio_detail::kW64GuidData, 16));
    audio_detail::write_u64_le(out, data_chunk_size);

    const SampleFormat target_fmt =
        use_float ? ((bps == 32u) ? SampleFormat::F32 : SampleFormat::F64)
                  : ((bps == 8u) ? SampleFormat::U8
                                 : ((bps == 16u) ? SampleFormat::I16
                                                 : ((bps == 24u) ? SampleFormat::I24 : SampleFormat::I32)));
    MemoryWriter mw(out);
    audio_detail::DitherRng rng(opts.dither_seed);
    const Error werr = audio_detail::write_pcm_frames_to_writer(mw, view, target_fmt, false, opts.dither, rng);
    if (werr.is_err()) [[unlikely]] {
        return werr.code;
    }
    for (u64 i = 0ULL; i < data_pad; ++i) {
        out.push_back(0u);
    }

    if (!list_info.empty()) {
        out.append(ArrayRef<u8>(audio_detail::kW64GuidList, 16));
        audio_detail::write_u64_le(out, list_chunk_size);
        out.append(ArrayRef<u8>(list_info.data(), list_info.size()));
        for (u64 i = 0ULL; i < list_pad; ++i) {
            out.push_back(0u);
        }
    }

    return out;
}

} // namespace keel::audiofile
