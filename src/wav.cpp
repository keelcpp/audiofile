#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_wav(const ByteReader& reader) noexcept {
    u8 hdr[12]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 12u) return false;
    const bool is_riff = mem_eq(hdr, "RIFF", 4) || mem_eq(hdr, "RF64", 4);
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

void parse_list_info_bytes(const u8* data, usize len, AudioMetadata& meta, Allocator* alloc) {
    if (len < 4u || !mem_eq(data, "INFO", 4)) {
        return;
    }
    usize pos = 4u;
    while (pos + 8u <= len) {
        const u8* tag = data + pos;
        const u32 sub_size = audio_detail::read_u32_le(data + pos + 4u);
        pos += 8u;
        if (sub_size > len - pos) {
            break;
        }

        if (mem_eq(tag, "INAM", 4)) {
            meta.title = audio_detail::make_trimmed_string(data + pos, sub_size, alloc);
        } else if (mem_eq(tag, "IART", 4)) {
            meta.artist = audio_detail::make_trimmed_string(data + pos, sub_size, alloc);
        } else if (mem_eq(tag, "ICMT", 4) || mem_eq(tag, "ICRD", 4)) {
            if (meta.comment.empty() || mem_eq(tag, "ICMT", 4)) {
                meta.comment = audio_detail::make_trimmed_string(data + pos, sub_size, alloc);
            }
        }

        usize step = as<usize>(sub_size);
        if ((step & 1u) != 0u && step < len - pos) {
            ++step;
        }
        pos += step;
    }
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
        parse_list_info_bytes(view.data() + as<usize>(list_chunk.offset), sz, meta, alloc);
        return;
    }
    ArenaTemp scratch = get_scratch(alloc);
    Array<u8> buf(sz, u8{0}, scratch.allocator());
    if (reader.read_exact(list_chunk.offset, buf.as_mut_ref()).is_ok()) {
        parse_list_info_bytes(buf.data(), sz, meta, alloc);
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

template <typename SampleDecodeFn>
inline void decode_chunk_f64(const u8* raw, u64 chunk_frames, u64 out_off, u64 total_frames, u16 num_channels,
                             usize frame_stride, usize bytes_per_sample, ChannelLayout layout, f64* dst,
                             SampleDecodeFn&& decode_sample) noexcept {
    const usize n = as<usize>(chunk_frames);
    if (layout == ChannelLayout::Planar) {
        const usize stride_out = as<usize>(total_frames);
        const usize base_off = as<usize>(out_off);
        if (num_channels == 1u) {
            f64* d0 = dst + base_off;
            const u8* p = raw;
            for (usize t = 0; t < n; ++t, p += frame_stride) {
                d0[t] = decode_sample(p);
            }
        } else if (num_channels == 2u) {
            f64* d0 = dst + base_off;
            f64* d1 = dst + stride_out + base_off;
            const u8* p = raw;
            for (usize t = 0; t < n; ++t, p += frame_stride) {
                d0[t] = decode_sample(p);
                d1[t] = decode_sample(p + bytes_per_sample);
            }
        } else if (num_channels == 3u) {
            f64* d0 = dst + base_off;
            f64* d1 = dst + stride_out + base_off;
            f64* d2 = dst + 2u * stride_out + base_off;
            const u8* p = raw;
            const usize off1 = bytes_per_sample;
            const usize off2 = 2u * bytes_per_sample;
            for (usize t = 0; t < n; ++t, p += frame_stride) {
                d0[t] = decode_sample(p);
                d1[t] = decode_sample(p + off1);
                d2[t] = decode_sample(p + off2);
            }
        } else if (num_channels <= 8u) {
            f64* ch_dst[8]{};
            for (u16 ch = 0; ch < num_channels; ++ch) {
                ch_dst[ch] = dst + as<usize>(ch) * stride_out + base_off;
            }
            const u8* p = raw;
            for (usize t = 0; t < n; ++t, p += frame_stride) {
                const u8* s = p;
                for (u16 ch = 0; ch < num_channels; ++ch, s += bytes_per_sample) {
                    ch_dst[ch][t] = decode_sample(s);
                }
            }
        } else {
            const u8* p = raw;
            for (usize t = 0; t < n; ++t, p += frame_stride) {
                const u8* s = p;
                const usize pos = base_off + t;
                for (u16 ch = 0; ch < num_channels; ++ch, s += bytes_per_sample) {
                    dst[as<usize>(ch) * stride_out + pos] = decode_sample(s);
                }
            }
        }
    } else {
        f64* out_p = dst + as<usize>(out_off) * as<usize>(num_channels);
        const u8* p = raw;
        for (usize t = 0; t < n; ++t, p += frame_stride) {
            const u8* s = p;
            for (u16 ch = 0; ch < num_channels; ++ch, s += bytes_per_sample) {
                *out_p++ = decode_sample(s);
            }
        }
    }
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
    const bool is_rf64 = mem_eq(riff_hdr, "RF64", 4);
    const bool is_riff = mem_eq(riff_hdr, "RIFF", 4);
    if ((!is_riff && !is_rf64) || !mem_eq(riff_hdr + 8, "WAVE", 4)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    KEEL_TRY_ASSIGN(const wav_detail::WavChunks chunks,
                    wav_detail::scan_wav_chunks(reader, is_rf64, opts.read_metadata));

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
    out.is_rf64 = is_rf64;
    out.has_data = chunks.data.found;
    out.native_sample_type = wav_detail::wav_native_sample_type(format_tag, bits_per_sample);

    out.info.format = AudioFormat::Wav;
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
    if (hdr.info.format != AudioFormat::Wav || hdr.info.channels == 0u || hdr.info.channels > 0xFFFFu ||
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
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 2u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_i16_le(s)) * kScale;
                                                 });
                });
        } else if (format_tag == 1u && bps == 24u) {
            constexpr f64 kScale = 1.0 / 8388608.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 3u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_i24_le(s)) * kScale;
                                                 });
                });
        } else if (format_tag == 1u && bps == 32u) {
            constexpr f64 kScale = 1.0 / 2147483648.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_i32_le(s)) * kScale;
                                                 });
                });
        } else if (format_tag == 1u && bps == 8u) {
            constexpr f64 kScale = 1.0 / 128.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return (as<f64>(*s) - 128.0) * kScale;
                                                 });
                });
        } else if (format_tag == 3u && bps == 32u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::read_f32_le(s));
                                                 });
                });
        } else if (format_tag == 3u && bps == 64u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 8u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return audio_detail::read_f64_le(s);
                                                 });
                });
        } else if (format_tag == 6u) {
            constexpr f64 kScale = 1.0 / 32768.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                 [](const u8* s) noexcept {
                                                     return as<f64>(audio_detail::decode_a_law(*s)) * kScale;
                                                 });
                });
        } else {
            constexpr f64 kScale = 1.0 / 32768.0;
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_f64(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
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
                wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
                                               [](const u8* s) noexcept { return audio_detail::read_f32_le(s); });
            });
    } else if (out_type == SampleFormat::F64) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 8u, layout, dst,
                                               [](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
            });
    } else if (out_type == SampleFormat::U8) {
        u8* dst = out_bytes.data();
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                               [](const u8* s) noexcept { return *s; });
            });
    } else if (out_type == SampleFormat::I16) {
        i16* dst = reinterpret_cast<i16*>(out_bytes.data());
        if (format_tag == 6u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::decode_a_law(*s); });
                });
        } else if (format_tag == 7u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_typed(
                        raw, cf, off, nframes, num_channels, frame_stride, 1u, layout, dst,
                        [](const u8* s) noexcept { return audio_detail::decode_mu_law(*s); });
                });
        } else {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 2u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::read_i16_le(s); });
                });
        }
    } else {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        if (bps == 24u) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 3u, layout, dst,
                                                   [](const u8* s) noexcept { return audio_detail::read_i24_le(s); });
                });
        } else {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    wav_detail::decode_chunk_typed(raw, cf, off, nframes, num_channels, frame_stride, 4u, layout, dst,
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

Result<Array<u8>> encode_wav(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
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

    if (view.frames > 0xFFFFFFFFULL / as<u64>(block_align)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const u64 data_size_u64 = view.frames * as<u64>(block_align);
    const u64 data_padded = data_size_u64 + (data_size_u64 & 1ULL);

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);
    ArenaArray<u8> list_info(scratch.arena());

    if (!opts.title.empty() || !opts.artist.empty() || !opts.comment.empty()) {
        auto append_subchunk = [&](const char (&id)[5], StringRef text) -> ErrorCode {
            if (text.empty()) return ErrorCode::Ok;
            if (text.size() >= 0xFFFFFFFFu) [[unlikely]] {
                return ErrorCode::OutOfRange;
            }
            audio_detail::write_fourcc(list_info, id);
            const u32 sz = as<u32>(text.size() + 1u);
            audio_detail::write_u32_le(list_info, sz);
            list_info.append(ArrayRef<u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
            list_info.push_back(0u);
            if ((sz & 1u) != 0u) {
                list_info.push_back(0u);
            }
            return ErrorCode::Ok;
        };

        audio_detail::write_fourcc(list_info, "INFO");
        if (append_subchunk("INAM", opts.title) != ErrorCode::Ok ||
            append_subchunk("IART", opts.artist) != ErrorCode::Ok ||
            append_subchunk("ICMT", opts.comment) != ErrorCode::Ok) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
    }

    const u64 list_total = list_info.empty() ? 0ULL : (8ULL + as<u64>(list_info.size()));
    const u64 riff_size_u64 = 4ULL + (8ULL + 16ULL) + (8ULL + data_padded) + list_total;
    if (riff_size_u64 > 0xFFFFFFFFULL) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    Array<u8> out = Array<u8>::with_capacity(as<usize>(riff_size_u64 + 8ULL), dst_alloc);

    audio_detail::write_fourcc(out, "RIFF");
    audio_detail::write_u32_le(out, as<u32>(riff_size_u64));
    audio_detail::write_fourcc(out, "WAVE");

    audio_detail::write_fourcc(out, "fmt ");
    audio_detail::write_u32_le(out, 16u);
    audio_detail::write_u16_le(out, format_tag);
    audio_detail::write_u16_le(out, as<u16>(view.channels));
    audio_detail::write_u32_le(out, sample_rate_u32);
    audio_detail::write_u32_le(out, byte_rate);
    audio_detail::write_u16_le(out, as<u16>(block_align));
    audio_detail::write_u16_le(out, bps);

    audio_detail::write_fourcc(out, "data");
    audio_detail::write_u32_le(out, as<u32>(data_size_u64));

    for (u64 t = 0; t < view.frames; ++t) {
        for (u32 ch = 0; ch < view.channels; ++ch) {
            const usize idx = audio_detail::sample_index(t, ch, view.frames, view.channels, view.layout);
            if (use_float) {
                if (bps == 32u) {
                    audio_detail::write_f32_le(out, audio_detail::view_sample_f32(view, idx));
                } else {
                    audio_detail::write_f64_le(out, audio_detail::view_sample_f64(view, idx));
                }
            } else if (bps == 8u) {
                out.push_back(audio_detail::view_sample_u8_pcm(view, idx));
            } else if (bps == 16u) {
                audio_detail::write_u16_le(out, as<u16>(audio_detail::view_sample_i16_pcm(view, idx)));
            } else if (bps == 24u) {
                audio_detail::write_i24_le(out, audio_detail::view_sample_i24_pcm(view, idx));
            } else {
                audio_detail::write_u32_le(out, as<u32>(audio_detail::view_sample_i32_pcm(view, idx)));
            }
        }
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

} // namespace keel::audiofile
