#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_caf(const ByteReader& reader) noexcept {
    u8 hdr[8]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 8u) return false;
    return mem_eq(hdr, "caff", 4) && audio_detail::read_u16_be(hdr + 4) == 1u;
}

namespace {
namespace caf_detail {

inline constexpr u32 kFourCcLpcm = 0x6C70636Du; // 'lpcm'
inline constexpr u32 kFourCcUlaw = 0x756C6177u; // 'ulaw'
inline constexpr u32 kFourCcAlaw = 0x616C6177u; // 'alaw'

inline constexpr u32 kCafFlagIsFloat = 1u << 0;
inline constexpr u32 kCafFlagIsLittleEndian = 1u << 1;

struct CafChunk {
    u64 offset = 0;
    u64 size = 0;
    bool unknown_size = false;
    bool found = false;
};

struct CafChunks {
    CafChunk desc{};
    CafChunk data{};
    CafChunk info{};
};

[[nodiscard]] Result<CafChunks> scan_caf_chunks(const ByteReader& reader, bool read_metadata) noexcept {
    CafChunks out{};
    const u64 file_len = reader.size();
    u64 pos = 8ULL;

    while (pos + 12ULL <= file_len) {
        u8 chdr[12]{};
        const Error herr = reader.read_exact(pos, MutArrayRef<u8>(chdr, sizeof(chdr)));
        if (herr.is_err()) [[unlikely]] {
            return herr;
        }
        const i64 raw_size = as<i64>(audio_detail::read_u64_be(chdr + 4));
        const u64 payload = pos + 12ULL;

        if (raw_size == -1LL) {
            if (!mem_eq(chdr, "data", 4)) [[unlikely]] {
                return ErrorCode::InvalidData;
            }
            if (!out.data.found) {
                out.data = {payload, file_len - payload, true, true};
            }
            break; // mChunkSize == -1 signifies last chunk extending to EOF
        }
        if (raw_size < 0LL) [[unlikely]] {
            return ErrorCode::InvalidData;
        }

        const u64 csize = as<u64>(raw_size);
        if (!out.desc.found && mem_eq(chdr, "desc", 4)) {
            out.desc = {payload, csize, false, true};
        } else if (!out.data.found && mem_eq(chdr, "data", 4)) {
            out.data = {payload, csize, false, true};
        } else if (read_metadata && !out.info.found && mem_eq(chdr, "info", 4)) {
            out.info = {payload, csize, false, true};
        }

        if (!read_metadata && out.desc.found && out.data.found) {
            break;
        }
        if (csize > file_len - payload) {
            break;
        }
        pos = payload + csize;
    }
    return out;
}

void parse_caf_info_bytes(const u8* d, usize len, AudioMetadata& meta, Allocator* alloc) {
    if (len < 4u) return;
    const u32 num_entries = audio_detail::read_u32_be(d);
    usize pos = 4u;
    for (u32 i = 0u; i < num_entries && pos < len; ++i) {
        usize k_end = pos;
        while (k_end < len && d[k_end] != 0u) {
            ++k_end;
        }
        if (k_end >= len) break;
        const StringRef key(reinterpret_cast<const char*>(d + pos), k_end - pos);
        pos = k_end + 1u;

        usize v_end = pos;
        while (v_end < len && d[v_end] != 0u) {
            ++v_end;
        }
        if (v_end >= len) break;
        const StringRef val(reinterpret_cast<const char*>(d + pos), v_end - pos);
        pos = v_end + 1u;

        if (key.equals_ignore_ascii_case("title")) {
            meta.title = String(val, alloc);
        } else if (key.equals_ignore_ascii_case("artist")) {
            meta.artist = String(val, alloc);
        } else if (key.equals_ignore_ascii_case("comments") || key.equals_ignore_ascii_case("comment")) {
            if (meta.comment.empty() || key.equals_ignore_ascii_case("comments")) {
                meta.comment = String(val, alloc);
            }
        }
    }
}

void parse_caf_info(const ByteReader& reader, const CafChunk& info_chunk, AudioMetadata& meta, Allocator* alloc) {
    const u64 file_len = reader.size();
    constexpr u64 kMaxInfoBytes = 4ULL * 1024ULL * 1024ULL;
    if (!info_chunk.found || info_chunk.size < 4ULL || info_chunk.size > kMaxInfoBytes ||
        info_chunk.offset > file_len || info_chunk.size > file_len - info_chunk.offset) {
        return;
    }
    const usize sz = as<usize>(info_chunk.size);
    const ArrayRef<u8> view = reader.contiguous_view();
    if (!view.empty()) {
        parse_caf_info_bytes(view.data() + as<usize>(info_chunk.offset), sz, meta, alloc);
        return;
    }
    ArenaTemp scratch = get_scratch(alloc);
    Array<u8> buf(sz, u8{0}, scratch.allocator());
    if (reader.read_exact(info_chunk.offset, buf.as_mut_ref()).is_ok()) {
        parse_caf_info_bytes(buf.data(), sz, meta, alloc);
    }
}

[[nodiscard]] bool is_supported_caf_desc(u32 format_id, bool is_float, u16 bps, u32 frames_per_packet) noexcept {
    if (frames_per_packet != 1u) return false;
    if (format_id == kFourCcLpcm) {
        if (is_float) return bps == 32u || bps == 64u;
        return bps == 8u || bps == 16u || bps == 24u || bps == 32u;
    }
    if (format_id == kFourCcUlaw || format_id == kFourCcAlaw) {
        return bps == 8u;
    }
    return false;
}

[[nodiscard]] SampleFormat caf_native_sample_type(u32 format_id, bool is_float, u16 bps) noexcept {
    if (format_id == kFourCcUlaw || format_id == kFourCcAlaw) {
        return SampleFormat::I16;
    }
    if (is_float) {
        return (bps == 64u) ? SampleFormat::F64 : SampleFormat::F32;
    }
    if (bps == 8u) return SampleFormat::I8;
    if (bps == 16u) return SampleFormat::I16;
    return SampleFormat::I32;
}

} // namespace caf_detail
} // namespace

Result<CafHeader> read_caf_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (file_len < 4ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    u8 fhdr[8]{};
    const auto r = reader.read_at(0ULL, MutArrayRef<u8>(fhdr, sizeof(fhdr)));
    if (r.is_err()) [[unlikely]] {
        return r.error();
    }
    if (r.value() < 4u) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    if (!mem_eq(fhdr, "caff", 4)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (r.value() < 8u) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    if (audio_detail::read_u16_be(fhdr + 4) != 1u) [[unlikely]] {
        return ErrorCode::NotSupported;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    KEEL_TRY_ASSIGN(const caf_detail::CafChunks chunks, caf_detail::scan_caf_chunks(reader, opts.read_metadata));

    if (!chunks.desc.found || chunks.desc.size < 32ULL) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (chunks.desc.offset > file_len || chunks.desc.size > file_len - chunks.desc.offset) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    u8 d[32]{};
    const Error derr = reader.read_exact(chunks.desc.offset, MutArrayRef<u8>(d, sizeof(d)));
    if (derr.is_err()) [[unlikely]] {
        return derr;
    }

    const f64 sample_rate = audio_detail::read_f64_be(d);
    const u32 format_id = audio_detail::read_u32_be(d + 8);
    const u32 format_flags = audio_detail::read_u32_be(d + 12);
    const u32 bytes_per_packet = audio_detail::read_u32_be(d + 16);
    const u32 frames_per_packet = audio_detail::read_u32_be(d + 20);
    const u32 channels_per_frame = audio_detail::read_u32_be(d + 24);
    const u32 bits_per_channel = audio_detail::read_u32_be(d + 28);

    if (!keel::is_finite(sample_rate) || !(sample_rate > 0.0) || channels_per_frame == 0u ||
        channels_per_frame > 0xFFFFu || bits_per_channel > 0xFFFFu) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    u16 bps = as<u16>(bits_per_channel);
    if ((format_id == caf_detail::kFourCcUlaw || format_id == caf_detail::kFourCcAlaw) && bps == 0u) {
        bps = 8u;
    }
    const bool is_float = (format_id == caf_detail::kFourCcLpcm) && ((format_flags & caf_detail::kCafFlagIsFloat) != 0u);
    const bool is_le =
        (format_id == caf_detail::kFourCcLpcm) && ((format_flags & caf_detail::kCafFlagIsLittleEndian) != 0u);

    const u32 bytes_per_sample = (bps > 0u) ? as<u32>((bps + 7u) / 8u) : 0u;
    const u32 min_stride = channels_per_frame * bytes_per_sample;
    const u32 eff_stride = (frames_per_packet == 1u && bytes_per_packet >= min_stride && bytes_per_packet > 0u)
                               ? bytes_per_packet
                               : min_stride;

    CafHeader out;
    out.format_id = format_id;
    out.format_flags = format_flags;
    out.bytes_per_packet = bytes_per_packet;
    out.frames_per_packet = frames_per_packet;
    out.frame_stride = eff_stride;
    out.native_sample_type = caf_detail::caf_native_sample_type(format_id, is_float, bps);
    out.is_float = is_float;
    out.is_little_endian = is_le;
    out.unknown_data_size = chunks.data.unknown_size;

    out.info.format = AudioFormat::Caf;
    out.info.channels = channels_per_frame;
    out.info.sample_rate = sample_rate;
    out.info.bits_per_sample = bps;

    if (format_id == caf_detail::kFourCcLpcm) {
        if (is_float) {
            out.info.compression_method = String(is_le ? "IEEE Float LE" : "IEEE Float BE", dst_alloc);
        } else {
            out.info.compression_method = String(is_le ? "Linear PCM LE" : "Linear PCM BE", dst_alloc);
        }
    } else if (format_id == caf_detail::kFourCcUlaw) {
        out.info.compression_method = String("Mu-law", dst_alloc);
    } else if (format_id == caf_detail::kFourCcAlaw) {
        out.info.compression_method = String("A-law", dst_alloc);
    } else {
        String label = String::with_capacity(8, dst_alloc);
        label.append("CAF ");
        label.append(StringRef(reinterpret_cast<const char*>(d + 8), 4));
        out.info.compression_method = keel::move(label);
    }

    if (chunks.data.found) {
        if (chunks.data.size < 4ULL || chunks.data.offset > file_len || file_len - chunks.data.offset < 4ULL) [[unlikely]] {
            return ErrorCode::EndOfFile;
        }
        u8 edit_buf[4]{};
        const Error eerr = reader.read_exact(chunks.data.offset, MutArrayRef<u8>(edit_buf, sizeof(edit_buf)));
        if (eerr.is_err()) [[unlikely]] {
            return eerr;
        }
        out.edit_count = audio_detail::read_u32_be(edit_buf);
        out.data_offset = chunks.data.offset + 4ULL;
        out.data_size = chunks.data.size - 4ULL;
        out.has_data = true;

        if (eff_stride > 0u) {
            out.info.total_frames = out.data_size / as<u64>(eff_stride);
            out.info.duration_sec = as<f64>(out.info.total_frames) / out.info.sample_rate;
            if (out.info.duration_sec > 0.0) {
                out.info.bit_rate_kbps =
                    audio_detail::safe_f64_to_u32((as<f64>(file_len) * 8.0) / (out.info.duration_sec * 1000.0));
            }
        }
    }

    if (opts.read_metadata) {
        caf_detail::parse_caf_info(reader, chunks.info, out.info.metadata, dst_alloc);
    }
    return out;
}

Result<AudioDecodeInfo> decode_caf_into(const ByteReader& reader, const CafHeader& hdr,
                                        const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                        Allocator* alloc) {
    if (hdr.info.format != AudioFormat::Caf || hdr.info.channels == 0u || hdr.info.channels > 0xFFFFu ||
        !(hdr.info.sample_rate > 0.0) || !hdr.has_data) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (!caf_detail::is_supported_caf_desc(hdr.format_id, hdr.is_float, hdr.info.bits_per_sample,
                                           hdr.frames_per_packet)) [[unlikely]] {
        return ErrorCode::NotSupported;
    }

    const u32 nch = hdr.info.channels;
    const u16 bps = hdr.info.bits_per_sample;
    const usize bps_bytes = as<usize>((bps + 7u) / 8u);
    const usize min_stride = as<usize>(nch) * bps_bytes;
    const usize frame_stride = (as<usize>(hdr.frame_stride) >= min_stride) ? as<usize>(hdr.frame_stride) : min_stride;

    const u64 available_frames = hdr.data_size / as<u64>(frame_stride);
    KEEL_TRY_ASSIGN(const audio_detail::FrameWindow win, audio_detail::compute_frame_window(available_frames, opts));

    const SampleFormat out_type =
        opts.native_sample_type ? caf_detail::caf_native_sample_type(hdr.format_id, hdr.is_float, bps) : SampleFormat::F64;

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
    const u64 end_frame = win.start + win.count;
    if (end_frame > (file_len - hdr.data_offset) / as<u64>(frame_stride)) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    KEEL_TRY_ASSIGN(MutArrayRef<u8> out_bytes,
                    audio_detail::request_output_buffer(alloc_out, win.count, nch, out_type));

    const u64 start_byte = hdr.data_offset + win.start * as<u64>(frame_stride);
    const u64 nframes = win.count;
    const ChannelLayout layout = opts.layout;
    const bool is_le = hdr.is_little_endian;

    ArenaTemp scratch = get_scratch(dst_alloc);
    ErrorCode stream_ec = ErrorCode::Ok;

    if (!opts.native_sample_type) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, bps_bytes, layout, dst, fn);
                });
        };
        if (hdr.format_id == caf_detail::kFourCcUlaw) {
            run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::decode_mu_law(*s)) * (1.0 / 32768.0); });
        } else if (hdr.format_id == caf_detail::kFourCcAlaw) {
            run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::decode_a_law(*s)) * (1.0 / 32768.0); });
        } else if (hdr.is_float) {
            if (bps == 32u) {
                if (is_le) run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_le(s)); });
                else run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_be(s)); });
            } else {
                if (is_le) run_f64([](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
                else run_f64([](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
            }
        } else if (bps == 8u) {
            run_f64([](const u8* s) noexcept { return as<f64>(as<i8>(*s)) * (1.0 / 128.0); });
        } else if (bps == 16u) {
            if (is_le) {
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_le(s)) * (1.0 / 32768.0); });
            } else {
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_be(s)) * (1.0 / 32768.0); });
            }
        } else if (bps == 24u) {
            if (is_le) {
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_le(s)) * (1.0 / 8388608.0); });
            } else {
                run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_be(s)) * (1.0 / 8388608.0); });
            }
        } else {
            if (is_le) {
                run_f64([](const u8* s) noexcept {
                    return as<f64>(audio_detail::read_i32_le(s)) * (1.0 / 2147483648.0);
                });
            } else {
                run_f64([](const u8* s) noexcept {
                    return as<f64>(audio_detail::read_i32_be(s)) * (1.0 / 2147483648.0);
                });
            }
        }
    } else if (out_type == SampleFormat::I8) {
        i8* dst = reinterpret_cast<i8*>(out_bytes.data());
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, 1u, layout, dst,
                                               [](const u8* s) noexcept { return as<i8>(*s); });
            });
    } else if (out_type == SampleFormat::I16) {
        i16* dst = reinterpret_cast<i16*>(out_bytes.data());
        auto run_i16 = [&](usize elem_b, auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, elem_b, layout, dst, fn);
                });
        };
        if (hdr.format_id == caf_detail::kFourCcUlaw) {
            run_i16(1u, [](const u8* s) noexcept { return audio_detail::decode_mu_law(*s); });
        } else if (hdr.format_id == caf_detail::kFourCcAlaw) {
            run_i16(1u, [](const u8* s) noexcept { return audio_detail::decode_a_law(*s); });
        } else if (is_le) {
            run_i16(2u, [](const u8* s) noexcept { return audio_detail::read_i16_le(s); });
        } else {
            run_i16(2u, [](const u8* s) noexcept { return audio_detail::read_i16_be(s); });
        }
    } else if (out_type == SampleFormat::I32) {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        auto run_i32 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, bps_bytes, layout, dst, fn);
                });
        };
        if (bps == 24u) {
            if (is_le) run_i32([](const u8* s) noexcept { return audio_detail::read_i24_le(s); });
            else run_i32([](const u8* s) noexcept { return audio_detail::read_i24_be(s); });
        } else {
            if (is_le) run_i32([](const u8* s) noexcept { return audio_detail::read_i32_le(s); });
            else run_i32([](const u8* s) noexcept { return audio_detail::read_i32_be(s); });
        }
    } else if (out_type == SampleFormat::F32) {
        f32* dst = reinterpret_cast<f32*>(out_bytes.data());
        auto run_f32 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, 4u, layout, dst, fn);
                });
        };
        if (is_le) run_f32([](const u8* s) noexcept { return audio_detail::read_f32_le(s); });
        else run_f32([](const u8* s) noexcept { return audio_detail::read_f32_be(s); });
    } else {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64_nat = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, 8u, layout, dst, fn);
                });
        };
        if (is_le) run_f64_nat([](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
        else run_f64_nat([](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
    }

    if (stream_ec != ErrorCode::Ok) [[unlikely]] {
        return stream_ec;
    }
    return dec;
}

Result<AudioBuffer> decode_caf(const ByteReader& reader, const CafHeader& hdr, const AudioDecodeOptions& opts,
                               Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_caf_into(reader, hdr, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> decode_caf(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    ArenaTemp scratch = get_scratch(alloc);
    KEEL_TRY_ASSIGN(CafHeader hdr, read_caf_header(reader, AudioHeaderOptions{opts.read_metadata}, scratch.allocator()));
    return decode_caf(reader, hdr, opts, alloc);
}

Result<Array<u8>> encode_caf(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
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

    const u32 bytes_per_sample = as<u32>(bps / 8u);
    const u32 bytes_per_packet = view.channels * bytes_per_sample;
    if (view.frames > (as<u64>(Limits<i64>::kMax) - 256ULL) / as<u64>(bytes_per_packet)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const u64 data_bytes = view.frames * as<u64>(bytes_per_packet);

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);
    ArenaArray<u8> info_payload(scratch.arena());

    u32 num_info_entries = 0u;
    if (!opts.title.empty()) ++num_info_entries;
    if (!opts.artist.empty()) ++num_info_entries;
    if (!opts.comment.empty()) ++num_info_entries;

    if (num_info_entries > 0u) {
        audio_detail::write_u32_be(info_payload, num_info_entries);
        auto append_kv = [&](StringRef key, StringRef val) {
            if (val.empty()) return;
            info_payload.append(ArrayRef<u8>(reinterpret_cast<const u8*>(key.data()), key.size()));
            info_payload.push_back(0u);
            info_payload.append(ArrayRef<u8>(reinterpret_cast<const u8*>(val.data()), val.size()));
            info_payload.push_back(0u);
        };
        append_kv("title", opts.title);
        append_kv("artist", opts.artist);
        append_kv("comments", opts.comment);
    }

    const u64 info_total = info_payload.empty() ? 0ULL : (12ULL + as<u64>(info_payload.size()));
    const u64 total_file_bytes = 8ULL + (12ULL + 32ULL) + info_total + (12ULL + 4ULL + data_bytes);
    if (total_file_bytes > as<u64>(Limits<usize>::kMax)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    Array<u8> out = Array<u8>::with_capacity(as<usize>(total_file_bytes), dst_alloc);

    // CAF file header
    audio_detail::write_fourcc(out, "caff");
    audio_detail::write_u16_be(out, 1u);
    audio_detail::write_u16_be(out, 0u);

    // 'desc' chunk
    const u32 format_flags =
        (use_float ? caf_detail::kCafFlagIsFloat : 0u) | (opts.big_endian ? 0u : caf_detail::kCafFlagIsLittleEndian);
    audio_detail::write_fourcc(out, "desc");
    audio_detail::write_u64_be(out, 32ULL);
    audio_detail::write_f64_be(out, view.sample_rate);
    audio_detail::write_fourcc(out, "lpcm");
    audio_detail::write_u32_be(out, format_flags);
    audio_detail::write_u32_be(out, bytes_per_packet);
    audio_detail::write_u32_be(out, 1u); // mFramesPerPacket
    audio_detail::write_u32_be(out, view.channels);
    audio_detail::write_u32_be(out, bps);

    // Optional 'info' chunk
    if (!info_payload.empty()) {
        audio_detail::write_fourcc(out, "info");
        audio_detail::write_u64_be(out, as<u64>(info_payload.size()));
        out.append(ArrayRef<u8>(info_payload.data(), info_payload.size()));
    }

    // 'data' chunk (mEditCount + sample payload)
    audio_detail::write_fourcc(out, "data");
    audio_detail::write_u64_be(out, 4ULL + data_bytes);
    audio_detail::write_u32_be(out, 0u); // mEditCount

    const SampleFormat target_fmt =
        use_float ? ((bps == 32u) ? SampleFormat::F32 : SampleFormat::F64)
                  : ((bps == 8u) ? SampleFormat::I8
                                 : ((bps == 16u) ? SampleFormat::I16
                                                 : ((bps == 24u) ? SampleFormat::I24 : SampleFormat::I32)));
    MemoryWriter mw(out);
    audio_detail::DitherRng rng(opts.dither_seed);
    const Error werr = audio_detail::write_pcm_frames_to_writer(mw, view, target_fmt, opts.big_endian, opts.dither, rng);
    if (werr.is_err()) [[unlikely]] {
        return werr.code;
    }

    return out;
}

} // namespace keel::audiofile
