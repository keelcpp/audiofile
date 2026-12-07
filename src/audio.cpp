#include "audio_internal.h"

#include "keel/arena.h"
#include "keel/fs.h"
#include "keel/static_array.h"

namespace keel::audiofile {

AudioMetadata AudioMetadata::clone(Allocator* alloc) const {
    AudioMetadata copy(alloc);
    copy.title = title.clone(alloc);
    copy.artist = artist.clone(alloc);
    copy.comment = comment.clone(alloc);
    return copy;
}

AudioInfo AudioInfo::clone(Allocator* alloc) const {
    AudioInfo copy(alloc);
    copy.format = format;
    copy.compression_method = compression_method.clone(alloc);
    copy.channels = channels;
    copy.sample_rate = sample_rate;
    copy.total_frames = total_frames;
    copy.duration_sec = duration_sec;
    copy.bits_per_sample = bits_per_sample;
    copy.bit_rate_kbps = bit_rate_kbps;
    copy.metadata = metadata.clone(alloc);
    return copy;
}

AudioBuffer AudioBuffer::clone(Allocator* alloc) const {
    Allocator* dst_alloc = alloc ? alloc : data.allocator();
    AudioBuffer copy(dst_alloc);
    copy.sample_rate = sample_rate;
    copy.bits_per_sample = bits_per_sample;
    copy.channels = channels;
    copy.frames = frames;
    copy.total_source_frames = total_source_frames;
    copy.sample_type = sample_type;
    copy.layout = layout;
    if (!data.empty()) {
        auto aligned_res = audio_detail::alloc_sample_buffer(frames, channels, sample_type, dst_alloc);
        if (aligned_res.is_ok() && aligned_res.value().size() >= data.size()) {
            copy.data = keel::move(aligned_res.value());
            mem_copy(copy.data.data(), data.data(), data.size());
        } else {
            copy.data = data.clone(dst_alloc);
        }
    }
    copy.metadata = metadata.clone(dst_alloc);
    return copy;
}

AudioFormat sniff_audio_format(const ByteReader& reader) noexcept {
    StaticArray<u8, 40> prefix{};
    auto r = reader.read_at(0ULL, prefix);
    if (r.is_err() || r.value() < 4u) return AudioFormat::Unknown;
    const MemoryReader mr(ByteRef(prefix.data(), r.value()));
    if (is_rf64(mr)) return AudioFormat::Rf64;
    if (is_bw64(mr)) return AudioFormat::Bw64;
    if (is_wav(mr)) return AudioFormat::Wav;
    if (is_w64(mr)) return AudioFormat::W64;
    if (is_caf(mr)) return AudioFormat::Caf;
    if (is_flac(mr)) return AudioFormat::Flac;
    if (is_aiff(mr)) return AudioFormat::Aiff;
    if (is_au(mr)) return AudioFormat::Au;
    if (is_midi(mr)) return AudioFormat::Midi;
    if (is_mp3(mr)) return AudioFormat::Mp3;
    return AudioFormat::Unknown;
}

Result<AudioHeader> read_audio_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    if (reader.size() < 4ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    switch (sniff_audio_format(reader)) {
        case AudioFormat::Wav:
        case AudioFormat::Rf64:
        case AudioFormat::Bw64: {
            KEEL_TRY_ASSIGN(WavHeader h, read_wav_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = h.native_sample_type;
            out.data_offset = h.data_offset;
            out.data_size = h.data_size;
            out.frame_stride = h.frame_stride;
            out.is_seekable = h.has_data && h.frame_stride > 0u;
            return out;
        }
        case AudioFormat::W64: {
            KEEL_TRY_ASSIGN(W64Header h, read_w64_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = h.native_sample_type;
            out.data_offset = h.data_offset;
            out.data_size = h.data_size;
            out.frame_stride = h.frame_stride;
            out.is_seekable = h.has_data && h.frame_stride > 0u;
            return out;
        }
        case AudioFormat::Caf: {
            KEEL_TRY_ASSIGN(CafHeader h, read_caf_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = h.native_sample_type;
            out.data_offset = h.data_offset;
            out.data_size = h.data_size;
            out.frame_stride = h.frame_stride;
            out.is_seekable = h.has_data && h.frame_stride > 0u;
            return out;
        }
        case AudioFormat::Aiff: {
            KEEL_TRY_ASSIGN(AiffHeader h, read_aiff_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = h.native_sample_type;
            out.data_offset = h.data_offset;
            out.data_size = h.data_size;
            out.frame_stride = h.frame_stride;
            out.is_seekable = h.has_ssnd && h.frame_stride > 0u;
            return out;
        }
        case AudioFormat::Au: {
            KEEL_TRY_ASSIGN(AuHeader h, read_au_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = h.native_sample_type;
            out.data_offset = h.data_offset;
            out.data_size = h.data_size;
            out.frame_stride = h.frame_stride;
            out.is_seekable = h.encoding_supported && h.frame_stride > 0u;
            return out;
        }
        case AudioFormat::Flac: {
            KEEL_TRY_ASSIGN(FlacHeader h, read_flac_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = h.native_sample_type;
            out.data_offset = h.audio_offset;
            out.data_size = (reader.size() > h.audio_offset) ? (reader.size() - h.audio_offset) : 0ULL;
            out.frame_stride = 0u;
            out.is_seekable = !h.seek_points.empty();
            return out;
        }
        case AudioFormat::Mp3: {
            KEEL_TRY_ASSIGN(Mp3Header h, read_mp3_header(reader, opts, alloc));
            AudioHeader out;
            out.info = keel::move(h.info);
            out.native_sample_type = SampleFormat::I16;
            out.data_offset = h.first_frame_offset;
            out.data_size = (h.audio_end > h.first_frame_offset) ? (h.audio_end - h.first_frame_offset) : 0ULL;
            out.frame_stride = 0u;
            out.is_seekable = false;
            return out;
        }
        case AudioFormat::Midi:
        case AudioFormat::RawPcm:
        case AudioFormat::Unknown:
            break;
    }
    return ErrorCode::NotSupported;
}

Result<AudioHeader> read_audio_header_file(StringRef path, const AudioHeaderOptions& opts, Allocator* alloc) {
    if (path.empty()) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    KEEL_TRY_ASSIGN(FileReader reader, FileReader::open(path));
    return read_audio_header(reader, opts, alloc);
}

Result<AudioDecodeInfo> decode_audio_into(const ByteReader& reader, const AudioDecodeOptions& opts,
                                          AudioOutputAllocFn alloc_out, Allocator* alloc) {
    if (reader.size() < 4ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    const AudioHeaderOptions hdr_opts{opts.read_metadata};
    ArenaTemp scratch = get_scratch(alloc);

    SampleFormat subword_src = SampleFormat::F64;
    MutByteRef caller_dst{};
    ArenaArray<u8> subword_buf(scratch.arena());
    auto wrapped_alloc = [&](u64 frames, u32 channels, SampleFormat type) -> Result<MutByteRef> {
        if (type == SampleFormat::I8 || type == SampleFormat::I24) {
            const usize total = as<usize>(frames) * as<usize>(channels);
            const SampleFormat target_type = (type == SampleFormat::I8) ? SampleFormat::I16 : SampleFormat::I32;
            const usize src_bytes = (type == SampleFormat::I8) ? 1u : 3u;
            const usize dst_bytes = (type == SampleFormat::I8) ? 2u : 4u;
            subword_src = type;
            KEEL_TRY_ASSIGN(caller_dst, alloc_out(frames, channels, target_type));
            if (caller_dst.size() < total * dst_bytes) [[unlikely]] {
                return ErrorCode::InvalidArgument;
            }
            subword_buf.resize(total * src_bytes);
            return MutByteRef(subword_buf.data(), subword_buf.size());
        }
        return alloc_out(frames, channels, type);
    };
    const AudioOutputAllocFn eff_alloc =
        (opts.native_sample_type && opts.widen_subword_pcm) ? AudioOutputAllocFn(wrapped_alloc) : alloc_out;

    Result<AudioDecodeInfo> res = ErrorCode::NotSupported;
    switch (sniff_audio_format(reader)) {
        case AudioFormat::Wav:
        case AudioFormat::Rf64:
        case AudioFormat::Bw64: {
            KEEL_TRY_ASSIGN(WavHeader h, read_wav_header(reader, hdr_opts, scratch.allocator()));
            res = decode_wav_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::W64: {
            KEEL_TRY_ASSIGN(W64Header h, read_w64_header(reader, hdr_opts, scratch.allocator()));
            res = decode_w64_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::Caf: {
            KEEL_TRY_ASSIGN(CafHeader h, read_caf_header(reader, hdr_opts, scratch.allocator()));
            res = decode_caf_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::Aiff: {
            KEEL_TRY_ASSIGN(AiffHeader h, read_aiff_header(reader, hdr_opts, scratch.allocator()));
            res = decode_aiff_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::Au: {
            KEEL_TRY_ASSIGN(AuHeader h, read_au_header(reader, hdr_opts, scratch.allocator()));
            res = decode_au_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::Flac: {
            KEEL_TRY_ASSIGN(FlacHeader h, read_flac_header(reader, hdr_opts, scratch.allocator()));
            res = decode_flac_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::Mp3: {
            KEEL_TRY_ASSIGN(Mp3Header h, read_mp3_header(reader, hdr_opts, scratch.allocator()));
            res = decode_mp3_into(reader, h, opts, eff_alloc, alloc);
            break;
        }
        case AudioFormat::Midi:
        case AudioFormat::RawPcm:
        case AudioFormat::Unknown:
            return ErrorCode::NotSupported;
    }

    if (!res) {
        return res;
    }
    AudioDecodeInfo info = keel::move(res.value());
    if (subword_src == SampleFormat::I8) {
        const usize total = as<usize>(info.frames) * as<usize>(info.channels);
        for (usize i = 0u; i < total; ++i) {
            const i16 v = as<i16>(as<i32>(as<i8>(subword_buf[i])) << 8);
            keel::mem_copy(caller_dst.data() + i * sizeof(i16), &v, sizeof(i16));
        }
        info.sample_type = SampleFormat::I16;
    } else if (subword_src == SampleFormat::I24) {
        const usize total = as<usize>(info.frames) * as<usize>(info.channels);
        for (usize i = 0u; i < total; ++i) {
            const u32 b0 = subword_buf[i * 3u + 0u];
            const u32 b1 = subword_buf[i * 3u + 1u];
            const u32 b2 = subword_buf[i * 3u + 2u];
            const i32 v = as<i32>((b0 << 8u) | (b1 << 16u) | (b2 << 24u));
            keel::mem_copy(caller_dst.data() + i * sizeof(i32), &v, sizeof(i32));
        }
        info.sample_type = SampleFormat::I32;
    }
    return info;
}

Result<AudioBuffer> decode_audio(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_audio_into(reader, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> read_audio(StringRef path, const AudioDecodeOptions& opts, Allocator* alloc) {
    if (path.empty()) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    KEEL_TRY_ASSIGN(FileReader reader, FileReader::open(path));
    if (sniff_audio_format(reader) == AudioFormat::Unknown) {
        const StringRef ext = path_extension(path);
        if (ext.equals_ignore_ascii_case(".raw") || ext.equals_ignore_ascii_case(".pcm")) {
            return decode_raw_pcm(reader, RawPcmFormat{}, opts, alloc);
        }
    }
    return decode_audio(reader, opts, alloc);
}

Result<Array<u8>> encode_audio(const AudioView& view, AudioFormat fmt, const AudioEncodeOptions& opts,
                               Allocator* alloc) {
    switch (fmt) {
        case AudioFormat::Wav:
            return encode_wav(view, opts, alloc);
        case AudioFormat::Rf64:
            return encode_rf64(view, opts, alloc);
        case AudioFormat::Bw64:
            return encode_bw64(view, opts, alloc);
        case AudioFormat::W64:
            return encode_w64(view, opts, alloc);
        case AudioFormat::Caf:
            return encode_caf(view, opts, alloc);
        case AudioFormat::Aiff:
            return encode_aiff(view, opts, alloc);
        case AudioFormat::Au:
            return encode_au(view, opts, alloc);
        case AudioFormat::Flac:
            return encode_flac(view, opts, alloc);
        case AudioFormat::RawPcm:
            return encode_raw_pcm(view, opts, alloc);
        case AudioFormat::Mp3:
        case AudioFormat::Midi:
            return ErrorCode::NotSupported;
        case AudioFormat::Unknown:
            break;
    }
    return ErrorCode::InvalidArgument;
}

Error write_audio(StringRef path, const AudioView& view, const AudioEncodeOptions& opts) {
    if (path.empty()) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const AudioFormat fmt = audio_detail::format_from_extension(path_extension(path));
    if (fmt == AudioFormat::Unknown) [[unlikely]] {
        return Error{ErrorCode::NotSupported, 0};
    }
    const ErrorCode v_ec = audio_detail::validate_encode_view(view);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return Error{v_ec, 0};
    }

    AudioEncodeOptions eff_opts = opts;
    if (fmt != AudioFormat::Flac && eff_opts.bits_per_sample == 32u && view.sample_type == SampleFormat::F32) {
        eff_opts.float_samples = true;
    }

    KEEL_TRY_ASSIGN(AudioStreamWriter sw,
                    AudioStreamWriter::open_file(path, fmt, view.channels, view.sample_rate, eff_opts));
    KEEL_TRY(sw.write_frames(view));
    return sw.close();
}

} // namespace keel::audiofile
