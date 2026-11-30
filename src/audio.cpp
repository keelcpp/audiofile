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
    StaticArray<u8, 16> prefix{};
    auto r = reader.read_at(0ULL, prefix);
    if (r.is_err() || r.value() < 4u) return AudioFormat::Unknown;
    const MemoryReader mr(ByteRef(prefix.data(), r.value()));
    if (is_wav(mr)) return AudioFormat::Wav;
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
        case AudioFormat::Wav: {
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
    switch (sniff_audio_format(reader)) {
        case AudioFormat::Wav: {
            KEEL_TRY_ASSIGN(WavHeader h, read_wav_header(reader, hdr_opts, scratch.allocator()));
            return decode_wav_into(reader, h, opts, alloc_out, alloc);
        }
        case AudioFormat::Aiff: {
            KEEL_TRY_ASSIGN(AiffHeader h, read_aiff_header(reader, hdr_opts, scratch.allocator()));
            return decode_aiff_into(reader, h, opts, alloc_out, alloc);
        }
        case AudioFormat::Au: {
            KEEL_TRY_ASSIGN(AuHeader h, read_au_header(reader, hdr_opts, scratch.allocator()));
            return decode_au_into(reader, h, opts, alloc_out, alloc);
        }
        case AudioFormat::Flac: {
            KEEL_TRY_ASSIGN(FlacHeader h, read_flac_header(reader, hdr_opts, scratch.allocator()));
            return decode_flac_into(reader, h, opts, alloc_out, alloc);
        }
        case AudioFormat::Mp3: {
            KEEL_TRY_ASSIGN(Mp3Header h, read_mp3_header(reader, hdr_opts, scratch.allocator()));
            return decode_mp3_into(reader, h, opts, alloc_out, alloc);
        }
        case AudioFormat::Midi:
        case AudioFormat::Unknown:
            break;
    }
    return ErrorCode::NotSupported;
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
    return decode_audio(reader, opts, alloc);
}

Result<Array<u8>> encode_audio(const AudioView& view, AudioFormat fmt, const AudioEncodeOptions& opts,
                               Allocator* alloc) {
    switch (fmt) {
        case AudioFormat::Wav:
            return encode_wav(view, opts, alloc);
        case AudioFormat::Aiff:
            return encode_aiff(view, opts, alloc);
        case AudioFormat::Au:
            return encode_au(view, opts, alloc);
        case AudioFormat::Flac:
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
        return ErrorCode::InvalidArgument;
    }
    const StringRef ext = path_extension(path);
    AudioFormat fmt = AudioFormat::Unknown;
    if (ext.empty() || ext.equals_ignore_ascii_case(".wav") || ext.equals_ignore_ascii_case(".wave")) {
        fmt = AudioFormat::Wav;
    } else if (ext.equals_ignore_ascii_case(".aiff") || ext.equals_ignore_ascii_case(".aif") ||
               ext.equals_ignore_ascii_case(".aifc")) {
        fmt = AudioFormat::Aiff;
    } else if (ext.equals_ignore_ascii_case(".au") || ext.equals_ignore_ascii_case(".snd")) {
        fmt = AudioFormat::Au;
    } else {
        return ErrorCode::NotSupported;
    }

    ArenaTemp scratch = get_scratch();
    KEEL_TRY_ASSIGN(Array<u8> encoded, encode_audio(view, fmt, opts, scratch.allocator()));
    return fs_write_file(path, encoded);
}

} // namespace keel::audiofile
