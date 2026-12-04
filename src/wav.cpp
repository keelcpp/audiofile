#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_rf64(const ByteReader& reader) noexcept {
    u8 hdr[12]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 12u) return false;
    return mem_eq(hdr, "RF64", 4) && mem_eq(hdr + 8, "WAVE", 4);
}

bool is_bw64(const ByteReader& reader) noexcept {
    u8 hdr[12]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 12u) return false;
    return mem_eq(hdr, "BW64", 4) && mem_eq(hdr + 8, "WAVE", 4);
}

bool is_wav(const ByteReader& reader) noexcept {
    u8 hdr[12]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 12u) return false;
    const bool is_riff = mem_eq(hdr, "RIFF", 4) || mem_eq(hdr, "RF64", 4) || mem_eq(hdr, "BW64", 4);
    return is_riff && mem_eq(hdr + 8, "WAVE", 4);
}

namespace {
namespace wav_detail {

struct RiffChunk {
    u64 offset = 0;
    u64 size = 0;
    bool found = false;
};

struct WavChunks {
    RiffChunk fmt{};
    RiffChunk data{};
    RiffChunk list_info{};
};

Result<WavChunks> scan_wav_chunks(const ByteReader& reader, bool is_rf64, bool read_metadata) noexcept {
    WavChunks out{};
    const u64 file_len = reader.size();
    u64 ds64_data_size = 0ULL;
    bool has_ds64 = false;

    u64 pos = 12ULL;
    while (pos + 8ULL <= file_len) {
        u8 hdr[8]{};
        const Error herr = reader.read_exact(pos, MutArrayRef<u8>(hdr, sizeof(hdr)));
        if (herr.is_err()) [[unlikely]] {
            return herr;
        }
        const u32 csize32 = audio_detail::read_u32_le(hdr + 4);
        const u64 payload = pos + 8ULL;
        u64 csize = as<u64>(csize32);

        if (is_rf64 && !has_ds64 && mem_eq(hdr, "ds64", 4)) {
            if (csize >= 28ULL && csize <= file_len - payload) {
                u8 ds64_buf[28]{};
                const Error derr = reader.read_exact(payload, MutArrayRef<u8>(ds64_buf, sizeof(ds64_buf)));
                if (derr.is_err()) [[unlikely]] {
                    return derr;
                }
                ds64_data_size = audio_detail::read_u64_le(ds64_buf + 8);
                has_ds64 = true;
            }
        } else if (!out.fmt.found && mem_eq(hdr, "fmt ", 4)) {
            out.fmt = {payload, csize, true};
        } else if (!out.data.found && mem_eq(hdr, "data", 4)) {
            if (is_rf64 && has_ds64 && csize32 == 0xFFFFFFFFu) {
                csize = ds64_data_size;
            }
            out.data = {payload, csize, true};
        } else if (read_metadata && !out.list_info.found && mem_eq(hdr, "LIST", 4)) {
            if (csize >= 4ULL && csize <= file_len - payload) {
                u8 tag4[4]{};
                const Error lerr = reader.read_exact(payload, MutArrayRef<u8>(tag4, sizeof(tag4)));
                if (lerr.is_err()) [[unlikely]] {
                    return lerr;
                }
                if (mem_eq(tag4, "INFO", 4)) {
                    out.list_info = {payload, csize, true};
                }
            }
        }

        if (!read_metadata && out.fmt.found && out.data.found) {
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

void parse_list_info(const ByteReader& reader, const RiffChunk& list_chunk, AudioMetadata& meta, Allocator* alloc) {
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

[[nodiscard]] bool is_supported_wav_encoding(u16 format_tag, u16 bps) noexcept {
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

[[nodiscard]] SampleFormat wav_native_sample_type(u16 format_tag, u16 bps) noexcept {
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

} // namespace wav_detail
} // namespace

Result<WavHeader> read_wav_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (file_len < 12ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    u8 riff_hdr[12]{};
    const Error rerr = reader.read_exact(0ULL, MutArrayRef<u8>(riff_hdr, sizeof(riff_hdr)));
    if (rerr.is_err()) [[unlikely]] {
        return rerr;
    }
    const bool is_rf64_tag = mem_eq(riff_hdr, "RF64", 4);
    const bool is_bw64_tag = mem_eq(riff_hdr, "BW64", 4);
    const bool is_riff_tag = mem_eq(riff_hdr, "RIFF", 4);
    if ((!is_riff_tag && !is_rf64_tag && !is_bw64_tag) || !mem_eq(riff_hdr + 8, "WAVE", 4)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    KEEL_TRY_ASSIGN(const wav_detail::WavChunks chunks,
                    wav_detail::scan_wav_chunks(reader, is_rf64_tag || is_bw64_tag, opts.read_metadata));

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

    WavHeader out;
    out.format_tag = format_tag;
    out.block_align = block_align;
    out.is_rf64 = is_rf64_tag;
    out.is_bw64 = is_bw64_tag;
    out.has_data = chunks.data.found;
    out.native_sample_type = wav_detail::wav_native_sample_type(format_tag, bits_per_sample);

    out.info.format = is_rf64_tag ? AudioFormat::Rf64 : (is_bw64_tag ? AudioFormat::Bw64 : AudioFormat::Wav);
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
        wav_detail::parse_list_info(reader, chunks.list_info, out.info.metadata, dst_alloc);
    }
    return out;
}

Result<AudioDecodeInfo> decode_wav_into(const ByteReader& reader, const WavHeader& hdr,
                                        const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                        Allocator* alloc) {
    const bool valid_fmt = (hdr.info.format == AudioFormat::Wav || hdr.info.format == AudioFormat::Rf64 ||
                            hdr.info.format == AudioFormat::Bw64);
    if (!valid_fmt || hdr.info.channels == 0u || hdr.info.channels > 0xFFFFu ||
        !(hdr.info.sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (!hdr.has_data) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (!wav_detail::is_supported_wav_encoding(hdr.format_tag, hdr.info.bits_per_sample)) [[unlikely]] {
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
        opts.native_sample_type ? wav_detail::wav_native_sample_type(hdr.format_tag, bps) : SampleFormat::F64;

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
        if (format_tag == 1u && bps == 16u) {
            constexpr f64 kScale = 1.0 / 32768.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 2u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_i16_le(s)) * kScale;
                                                 });
                });
        } else if (format_tag == 1u && bps == 24u) {
            constexpr f64 kScale = 1.0 / 8388608.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 3u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_i24_le(s)) * kScale;
                                                 });
                });
        } else if (format_tag == 1u && bps == 32u) {
            constexpr f64 kScale = 1.0 / 2147483648.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_i32_le(s)) * kScale;
                                                 });
                });
        } else if (format_tag == 1u && bps == 8u) {
            constexpr f64 kScale = 1.0 / 128.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return (as<f64>(*s) - 128.0) * kScale;
                                                 });
                });
        } else if (format_tag == 3u && bps == 32u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_f32_le(s));
                                                 });
                });
        } else if (format_tag == 3u && bps == 64u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 8u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return audio_detail::read_f64_le(s);
                                                 });
                });
        } else if (format_tag == 6u) {
            constexpr f64 kScale = 1.0 / 32768.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::decode_a_law(*s)) * kScale;
                                                 });
                });
        } else {
            constexpr f64 kScale = 1.0 / 32768.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::decode_mu_law(*s)) * kScale;
                                                 });
                });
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

Result<AudioBuffer> decode_wav(const ByteReader& reader, const WavHeader& hdr, const AudioDecodeOptions& opts,
                               Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_wav_into(reader, hdr, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> decode_wav(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    ArenaTemp scratch = get_scratch(alloc);
    KEEL_TRY_ASSIGN(WavHeader hdr, read_wav_header(reader, AudioHeaderOptions{opts.read_metadata}, scratch.allocator()));
    return decode_wav(reader, hdr, opts, alloc);
}

namespace {
namespace wav_detail {

[[nodiscard]] Result<Array<u8>> encode_wav_container(const AudioView& view, const AudioEncodeOptions& opts,
                                                     AudioFormat container_fmt, Allocator* alloc) {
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

    const u16 format_tag = use_float ? u16{3} : u16{1};
    const usize bytes_per_sample = as<usize>(bps / 8u);
    if (view.channels > 0xFFFFu) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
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

    if (view.frames > (Limits<u64>::kMax - 128ULL) / as<u64>(block_align)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const u64 data_size_u64 = view.frames * as<u64>(block_align);
    const u64 data_padded = data_size_u64 + (data_size_u64 & 1ULL);

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);
    ArenaArray<u8> list_info(scratch.arena());
    const ErrorCode m_ec = audio_detail::build_riff_list_info_payload(opts, list_info);
    if (m_ec != ErrorCode::Ok) [[unlikely]] {
        return m_ec;
    }

    const u64 list_total = list_info.empty() ? 0ULL : (8ULL + as<u64>(list_info.size()));
    const u64 std_riff_size = 4ULL + (8ULL + 16ULL) + (8ULL + data_padded) + list_total;

    AudioFormat eff_fmt = container_fmt;
    if (eff_fmt == AudioFormat::Wav && (data_size_u64 >= 0xFFFFFFFFULL || std_riff_size >= 0xFFFFFFFFULL)) {
        eff_fmt = AudioFormat::Rf64;
    }

    const bool use_64bit = (eff_fmt == AudioFormat::Rf64 || eff_fmt == AudioFormat::Bw64);
    const u64 ds64_total = use_64bit ? (8ULL + 28ULL) : 0ULL;
    const u64 riff_size_u64 = 4ULL + ds64_total + (8ULL + 16ULL) + (8ULL + data_padded) + list_total;
    const u64 total_file_bytes = riff_size_u64 + 8ULL;
    if (total_file_bytes > as<u64>(Limits<usize>::kMax)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    Array<u8> out = Array<u8>::with_capacity(as<usize>(total_file_bytes), dst_alloc);

    if (eff_fmt == AudioFormat::Rf64) {
        audio_detail::write_fourcc(out, "RF64");
        audio_detail::write_u32_le(out, 0xFFFFFFFFu);
    } else if (eff_fmt == AudioFormat::Bw64) {
        audio_detail::write_fourcc(out, "BW64");
        audio_detail::write_u32_le(out, 0xFFFFFFFFu);
    } else {
        audio_detail::write_fourcc(out, "RIFF");
        audio_detail::write_u32_le(out, as<u32>(riff_size_u64));
    }
    audio_detail::write_fourcc(out, "WAVE");

    if (use_64bit) {
        audio_detail::write_fourcc(out, "ds64");
        audio_detail::write_u32_le(out, 28u);
        audio_detail::write_u64_le(out, riff_size_u64);
        audio_detail::write_u64_le(out, data_size_u64);
        audio_detail::write_u64_le(out, view.frames);
        audio_detail::write_u32_le(out, 0u);
    }

    audio_detail::write_fourcc(out, "fmt ");
    audio_detail::write_u32_le(out, 16u);
    audio_detail::write_u16_le(out, format_tag);
    audio_detail::write_u16_le(out, as<u16>(view.channels));
    audio_detail::write_u32_le(out, sample_rate_u32);
    audio_detail::write_u32_le(out, byte_rate);
    audio_detail::write_u16_le(out, as<u16>(block_align));
    audio_detail::write_u16_le(out, bps);

    audio_detail::write_fourcc(out, "data");
    audio_detail::write_u32_le(out, use_64bit ? 0xFFFFFFFFu : as<u32>(data_size_u64));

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

    if ((data_size_u64 & 1ULL) != 0ULL) {
        out.push_back(0u);
    }

    if (!list_info.empty()) {
        audio_detail::write_fourcc(out, "LIST");
        audio_detail::write_u32_le(out, as<u32>(list_info.size()));
        out.append(ArrayRef<u8>(list_info.data(), list_info.size()));
    }

    return out;
}

} // namespace wav_detail
} // namespace

Result<Array<u8>> encode_wav(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
    return wav_detail::encode_wav_container(view, opts, AudioFormat::Wav, alloc);
}

Result<Array<u8>> encode_rf64(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
    return wav_detail::encode_wav_container(view, opts, AudioFormat::Rf64, alloc);
}

Result<Array<u8>> encode_bw64(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
    return wav_detail::encode_wav_container(view, opts, AudioFormat::Bw64, alloc);
}

} // namespace keel::audiofile
