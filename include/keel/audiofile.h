#pragma once

#include "keel/array.h"
#include "keel/function_ref.h"
#include "keel/io.h"
#include "keel/result.h"
#include "keel/string.h"

namespace keel::audiofile {

inline constexpr u64 kDefaultMaxAudioFrames = 512ULL * 1024 * 1024;

enum class AudioFormat : u8 {
    Unknown = 0,
    Wav,
    Flac,
    Mp3,
    Aiff,
    Au,
    Midi,
};

enum class SampleFormat : u8 {
    U8 = 0, // Unsigned 8-bit PCM (0..255, center 128)
    I8,     // Signed 8-bit PCM (-128..127)
    I16,    // Signed 16-bit PCM
    I24,    // Packed 3-byte signed 24-bit little-endian PCM
    I32,    // Signed 32-bit PCM
    F32,    // IEEE 754 32-bit float
    F64,    // IEEE 754 64-bit float
};

enum class ChannelLayout : u8 {
    Interleaved = 0, // [frame * channels + ch]
    Planar = 1,      // [ch * frames + frame]
};

enum class AiffEncoding : u8 {
    PcmBe = 0,
    PcmLe,
    PcmU8,
    Float32Be,
    Float64Be,
    MuLaw,
    ALaw,
    Unsupported,
};

[[nodiscard]] constexpr usize sample_format_bytes(SampleFormat fmt) noexcept {
    switch (fmt) {
        case SampleFormat::U8:
        case SampleFormat::I8:
            return 1;
        case SampleFormat::I16:
            return 2;
        case SampleFormat::I24:
            return 3;
        case SampleFormat::I32:
        case SampleFormat::F32:
            return 4;
        case SampleFormat::F64:
            return 8;
    }
    return 0;
}

[[nodiscard]] constexpr StringRef sample_format_name(SampleFormat fmt) noexcept {
    switch (fmt) {
        case SampleFormat::U8:
            return "u8";
        case SampleFormat::I8:
            return "i8";
        case SampleFormat::I16:
            return "i16";
        case SampleFormat::I24:
            return "i24";
        case SampleFormat::I32:
            return "i32";
        case SampleFormat::F32:
            return "f32";
        case SampleFormat::F64:
            return "f64";
    }
    return "unknown";
}

[[nodiscard]] constexpr StringRef audio_format_name(AudioFormat fmt) noexcept {
    switch (fmt) {
        case AudioFormat::Wav:
            return "wav";
        case AudioFormat::Flac:
            return "flac";
        case AudioFormat::Mp3:
            return "mp3";
        case AudioFormat::Aiff:
            return "aiff";
        case AudioFormat::Au:
            return "au";
        case AudioFormat::Midi:
            return "midi";
        case AudioFormat::Unknown:
            break;
    }
    return "unknown";
}

struct AudioMetadata {
    String title;
    String artist;
    String comment;

    AudioMetadata() noexcept = default;
    explicit AudioMetadata(Allocator* alloc) noexcept : title(alloc), artist(alloc), comment(alloc) {}
    AudioMetadata(String t, String a, String c) noexcept
        : title(keel::move(t)), artist(keel::move(a)), comment(keel::move(c)) {}

    [[nodiscard]] AudioMetadata clone(Allocator* alloc = nullptr) const;
};

struct AudioInfo {
    AudioFormat format = AudioFormat::Unknown;
    String compression_method;
    u32 channels = 0;
    f64 sample_rate = 0.0;
    u64 total_frames = 0;
    f64 duration_sec = 0.0;
    u16 bits_per_sample = 0;
    u32 bit_rate_kbps = 0;
    AudioMetadata metadata;

    AudioInfo() noexcept = default;
    explicit AudioInfo(Allocator* alloc) noexcept : compression_method(alloc), metadata(alloc) {}

    [[nodiscard]] AudioInfo clone(Allocator* alloc = nullptr) const;
};

struct AudioHeaderOptions {
    bool read_metadata = true; // false => skip optional metadata chunks (e.g. trailing LIST INFO, ID3v1, VORBIS_COMMENT)
};

struct WavHeader {
    AudioInfo info;
    u16 format_tag = 0;
    u16 block_align = 0;
    u32 frame_stride = 0;
    u64 data_offset = 0;
    u64 data_size = 0;
    SampleFormat native_sample_type = SampleFormat::F64;
    bool is_rf64 = false;
    bool has_data = false;

    WavHeader() noexcept = default;
    explicit WavHeader(Allocator* alloc) noexcept : info(alloc) {}
};

struct AiffHeader {
    AudioInfo info;
    AiffEncoding encoding = AiffEncoding::PcmBe;
    u32 bytes_per_sample = 0;
    u32 frame_stride = 0;
    u64 data_offset = 0;
    u64 data_size = 0;
    SampleFormat native_sample_type = SampleFormat::F64;
    bool is_aifc = false;
    bool has_ssnd = false;

    AiffHeader() noexcept = default;
    explicit AiffHeader(Allocator* alloc) noexcept : info(alloc) {}
};

struct AuHeader {
    AudioInfo info;
    u32 encoding = 0;
    u32 bytes_per_sample = 0;
    u32 frame_stride = 0;
    u64 data_offset = 0;
    u64 data_size = 0;
    SampleFormat native_sample_type = SampleFormat::F64;
    bool encoding_supported = false;

    AuHeader() noexcept = default;
    explicit AuHeader(Allocator* alloc) noexcept : info(alloc) {}
};

struct FlacSeekPoint {
    u64 sample_number = 0;
    u64 stream_offset = 0; // Byte offset relative to FlacHeader::audio_offset
    u16 frame_samples = 0;
};

struct FlacHeader {
    AudioInfo info;
    u32 min_block_size = 0;
    u32 max_block_size = 0;
    u32 min_frame_size = 0;
    u32 max_frame_size = 0;
    u64 audio_offset = 0;
    SampleFormat native_sample_type = SampleFormat::I16;
    Array<FlacSeekPoint> seek_points;

    FlacHeader() noexcept = default;
    explicit FlacHeader(Allocator* alloc) noexcept : info(alloc), seek_points(alloc) {}
};

struct Mp3Header {
    AudioInfo info;
    u64 audio_start = 0;
    u64 audio_end = 0;
    u64 first_frame_offset = 0;
    u16 first_frame_size = 0;
    u16 samples_per_frame = 0;
    u16 free_format_base = 0;
    u8 mpeg_version = 0;
    u8 layer = 0;
    bool is_vbr_tag_frame = false;
    bool has_vbr_frames = false;
    bool has_gapless = false;
    u32 vbr_total_frames = 0;
    u32 vbr_total_bytes = 0;
    u16 enc_delay = 0;
    u16 enc_padding = 0;

    Mp3Header() noexcept = default;
    explicit Mp3Header(Allocator* alloc) noexcept : info(alloc) {}
};

struct AudioHeader {
    AudioInfo info;
    SampleFormat native_sample_type = SampleFormat::F64;
    u64 data_offset = 0;
    u64 data_size = 0;
    u32 frame_stride = 0;
    bool is_seekable = false;

    AudioHeader() noexcept = default;
    explicit AudioHeader(Allocator* alloc) noexcept : info(alloc) {}
};

struct AudioDecodeOptions {
    u64 start_frame = 0;               // 0-based inclusive
    u64 end_frame = Limits<u64>::kMax; // 0-based exclusive, kMax = end of stream
    bool native_sample_type = false;   // false => normalized [-1, 1] F64; true => preserve native sample type
    bool read_metadata = true;         // false => skip optional metadata when decoding
    ChannelLayout layout = ChannelLayout::Interleaved;
    u64 max_frames = kDefaultMaxAudioFrames;
};

struct AudioDecodeInfo {
    f64 sample_rate = 0.0;
    u16 bits_per_sample = 16;
    u32 channels = 0;
    u64 frames = 0;
    u64 total_source_frames = 0;
    SampleFormat sample_type = SampleFormat::F64;
    ChannelLayout layout = ChannelLayout::Interleaved;
    AudioMetadata metadata;

    AudioDecodeInfo() noexcept = default;
    explicit AudioDecodeInfo(Allocator* alloc) noexcept : metadata(alloc) {}
};

// Allocates caller-owned output storage for `decode_*_into` once exact decoded dimensions are known.
// Invoked only when `frames > 0`. Must return a slice of at least `frames * channels * sample_format_bytes(type)` bytes.
using AudioOutputAllocFn = FunctionRef<Result<MutByteRef>(u64 frames, u32 channels, SampleFormat type)>;

struct AudioView {
    f64 sample_rate = 0.0;
    u32 channels = 0;
    u64 frames = 0;
    SampleFormat sample_type = SampleFormat::F64;
    ChannelLayout layout = ChannelLayout::Interleaved;
    ByteRef data{};

    [[nodiscard]] static AudioView from_u8(ArrayRef<u8> samples, u64 frames, u32 channels, f64 sample_rate,
                                           ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::U8, layout, samples};
    }

    [[nodiscard]] static AudioView from_i8(ArrayRef<i8> samples, u64 frames, u32 channels, f64 sample_rate,
                                           ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::I8, layout,
                         ByteRef(reinterpret_cast<const u8*>(samples.data()), samples.size())};
    }

    [[nodiscard]] static AudioView from_i16(ArrayRef<i16> samples, u64 frames, u32 channels, f64 sample_rate,
                                            ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::I16, layout,
                         ByteRef(reinterpret_cast<const u8*>(samples.data()), samples.size() * sizeof(i16))};
    }

    [[nodiscard]] static AudioView from_i24(ByteRef packed_le_bytes, u64 frames, u32 channels, f64 sample_rate,
                                            ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::I24, layout, packed_le_bytes};
    }

    [[nodiscard]] static AudioView from_i32(ArrayRef<i32> samples, u64 frames, u32 channels, f64 sample_rate,
                                            ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::I32, layout,
                         ByteRef(reinterpret_cast<const u8*>(samples.data()), samples.size() * sizeof(i32))};
    }

    [[nodiscard]] static AudioView from_f32(ArrayRef<f32> samples, u64 frames, u32 channels, f64 sample_rate,
                                            ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::F32, layout,
                         ByteRef(reinterpret_cast<const u8*>(samples.data()), samples.size() * sizeof(f32))};
    }

    [[nodiscard]] static AudioView from_f64(ArrayRef<f64> samples, u64 frames, u32 channels, f64 sample_rate,
                                            ChannelLayout layout = ChannelLayout::Interleaved) noexcept {
        return AudioView{sample_rate, channels, frames, SampleFormat::F64, layout,
                         ByteRef(reinterpret_cast<const u8*>(samples.data()), samples.size() * sizeof(f64))};
    }
};

struct AudioBuffer {
    f64 sample_rate = 0.0;
    u16 bits_per_sample = 16;
    u32 channels = 0;
    u64 frames = 0;
    u64 total_source_frames = 0;
    SampleFormat sample_type = SampleFormat::F64;
    ChannelLayout layout = ChannelLayout::Interleaved;
    Array<u8> data;
    AudioMetadata metadata;

    AudioBuffer() noexcept = default;
    explicit AudioBuffer(Allocator* alloc) noexcept : data(alloc), metadata(alloc) {}

    [[nodiscard]] usize sample_count() const noexcept {
        return as<usize>(frames) * as<usize>(channels);
    }

    [[nodiscard]] ArrayRef<u8> samples_u8() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::U8);
        return ArrayRef<u8>(data.data(), sample_count());
    }
    [[nodiscard]] MutArrayRef<u8> samples_u8() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::U8);
        return MutArrayRef<u8>(data.data(), sample_count());
    }

    [[nodiscard]] ArrayRef<i8> samples_i8() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I8);
        return ArrayRef<i8>(reinterpret_cast<const i8*>(data.data()), sample_count());
    }
    [[nodiscard]] MutArrayRef<i8> samples_i8() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I8);
        return MutArrayRef<i8>(reinterpret_cast<i8*>(data.data()), sample_count());
    }

    [[nodiscard]] ArrayRef<i16> samples_i16() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I16);
        return ArrayRef<i16>(reinterpret_cast<const i16*>(data.data()), sample_count());
    }
    [[nodiscard]] MutArrayRef<i16> samples_i16() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I16);
        return MutArrayRef<i16>(reinterpret_cast<i16*>(data.data()), sample_count());
    }

    [[nodiscard]] ByteRef samples_i24_bytes() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I24);
        return ByteRef(data.data(), sample_count() * 3u);
    }
    [[nodiscard]] MutByteRef samples_i24_bytes() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I24);
        return MutByteRef(data.data(), sample_count() * 3u);
    }

    [[nodiscard]] ArrayRef<i32> samples_i32() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I32);
        return ArrayRef<i32>(reinterpret_cast<const i32*>(data.data()), sample_count());
    }
    [[nodiscard]] MutArrayRef<i32> samples_i32() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::I32);
        return MutArrayRef<i32>(reinterpret_cast<i32*>(data.data()), sample_count());
    }

    [[nodiscard]] ArrayRef<f32> samples_f32() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::F32);
        return ArrayRef<f32>(reinterpret_cast<const f32*>(data.data()), sample_count());
    }
    [[nodiscard]] MutArrayRef<f32> samples_f32() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::F32);
        return MutArrayRef<f32>(reinterpret_cast<f32*>(data.data()), sample_count());
    }

    [[nodiscard]] ArrayRef<f64> samples_f64() const noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::F64);
        return ArrayRef<f64>(reinterpret_cast<const f64*>(data.data()), sample_count());
    }
    [[nodiscard]] MutArrayRef<f64> samples_f64() noexcept KEEL_LIFETIMEBOUND {
        KEEL_ASSERT(sample_type == SampleFormat::F64);
        return MutArrayRef<f64>(reinterpret_cast<f64*>(data.data()), sample_count());
    }

    [[nodiscard]] AudioView as_view() const noexcept KEEL_LIFETIMEBOUND {
        return AudioView{sample_rate, channels, frames, sample_type, layout, data.as_ref()};
    }

    [[nodiscard]] AudioBuffer clone(Allocator* alloc = nullptr) const;
};

struct AudioEncodeOptions {
    u16 bits_per_sample = 16;
    bool float_samples = false; // Encode IEEE float when bits_per_sample == 32/64 (also implied when source is F32 & 32-bit, or 64-bit)
    StringRef title{};
    StringRef artist{};
    StringRef comment{};
};

// Format sniffing (reads at most 16 bytes from `reader` or `bytes`)
[[nodiscard]] bool is_wav(const ByteReader& reader) noexcept;
[[nodiscard]] bool is_flac(const ByteReader& reader) noexcept;
[[nodiscard]] bool is_mp3(const ByteReader& reader) noexcept;
[[nodiscard]] bool is_aiff(const ByteReader& reader) noexcept;
[[nodiscard]] bool is_au(const ByteReader& reader) noexcept;
[[nodiscard]] AudioFormat sniff_audio_format(const ByteReader& reader) noexcept;

[[nodiscard]] inline bool is_wav(ByteRef bytes) noexcept { return is_wav(MemoryReader(bytes)); }
[[nodiscard]] inline bool is_flac(ByteRef bytes) noexcept { return is_flac(MemoryReader(bytes)); }
[[nodiscard]] inline bool is_mp3(ByteRef bytes) noexcept { return is_mp3(MemoryReader(bytes)); }
[[nodiscard]] inline bool is_aiff(ByteRef bytes) noexcept { return is_aiff(MemoryReader(bytes)); }
[[nodiscard]] inline bool is_au(ByteRef bytes) noexcept { return is_au(MemoryReader(bytes)); }
[[nodiscard]] inline AudioFormat sniff_audio_format(ByteRef bytes) noexcept {
    return sniff_audio_format(MemoryReader(bytes));
}

// Header reading (reads only container headers / metadata — never full audio payloads)
[[nodiscard]] Result<WavHeader> read_wav_header(const ByteReader& reader, const AudioHeaderOptions& opts = {},
                                                Allocator* alloc = nullptr);
[[nodiscard]] Result<AiffHeader> read_aiff_header(const ByteReader& reader, const AudioHeaderOptions& opts = {},
                                                  Allocator* alloc = nullptr);
[[nodiscard]] Result<AuHeader> read_au_header(const ByteReader& reader, const AudioHeaderOptions& opts = {},
                                              Allocator* alloc = nullptr);
[[nodiscard]] Result<FlacHeader> read_flac_header(const ByteReader& reader, const AudioHeaderOptions& opts = {},
                                                  Allocator* alloc = nullptr);
[[nodiscard]] Result<Mp3Header> read_mp3_header(const ByteReader& reader, const AudioHeaderOptions& opts = {},
                                                Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioHeader> read_audio_header(const ByteReader& reader, const AudioHeaderOptions& opts = {},
                                                    Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioHeader> read_audio_header_file(StringRef path, const AudioHeaderOptions& opts = {},
                                                         Allocator* alloc = nullptr);

[[nodiscard]] inline Result<WavHeader> read_wav_header(ByteRef bytes, const AudioHeaderOptions& opts = {},
                                                       Allocator* alloc = nullptr) {
    return read_wav_header(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AiffHeader> read_aiff_header(ByteRef bytes, const AudioHeaderOptions& opts = {},
                                                         Allocator* alloc = nullptr) {
    return read_aiff_header(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AuHeader> read_au_header(ByteRef bytes, const AudioHeaderOptions& opts = {},
                                                     Allocator* alloc = nullptr) {
    return read_au_header(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<FlacHeader> read_flac_header(ByteRef bytes, const AudioHeaderOptions& opts = {},
                                                         Allocator* alloc = nullptr) {
    return read_flac_header(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<Mp3Header> read_mp3_header(ByteRef bytes, const AudioHeaderOptions& opts = {},
                                                       Allocator* alloc = nullptr) {
    return read_mp3_header(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AudioHeader> read_audio_header(ByteRef bytes, const AudioHeaderOptions& opts = {},
                                                           Allocator* alloc = nullptr) {
    return read_audio_header(MemoryReader(bytes), opts, alloc);
}

// Zero-copy streaming decoding directly into caller-allocated sample storage
[[nodiscard]] Result<AudioDecodeInfo> decode_wav_into(const ByteReader& reader, const WavHeader& hdr,
                                                      const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                                      Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioDecodeInfo> decode_aiff_into(const ByteReader& reader, const AiffHeader& hdr,
                                                       const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                                       Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioDecodeInfo> decode_au_into(const ByteReader& reader, const AuHeader& hdr,
                                                     const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                                     Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioDecodeInfo> decode_flac_into(const ByteReader& reader, const FlacHeader& hdr,
                                                       const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                                       Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioDecodeInfo> decode_mp3_into(const ByteReader& reader, const Mp3Header& hdr,
                                                      const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                                      Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioDecodeInfo> decode_audio_into(const ByteReader& reader, const AudioDecodeOptions& opts,
                                                        AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr);

[[nodiscard]] inline Result<AudioDecodeInfo> decode_wav_into(const ByteReader& reader, const WavHeader& hdr,
                                                             AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr) {
    return decode_wav_into(reader, hdr, AudioDecodeOptions{}, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_aiff_into(const ByteReader& reader, const AiffHeader& hdr,
                                                              AudioOutputAllocFn alloc_out,
                                                              Allocator* alloc = nullptr) {
    return decode_aiff_into(reader, hdr, AudioDecodeOptions{}, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_au_into(const ByteReader& reader, const AuHeader& hdr,
                                                            AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr) {
    return decode_au_into(reader, hdr, AudioDecodeOptions{}, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_flac_into(const ByteReader& reader, const FlacHeader& hdr,
                                                              AudioOutputAllocFn alloc_out,
                                                              Allocator* alloc = nullptr) {
    return decode_flac_into(reader, hdr, AudioDecodeOptions{}, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_mp3_into(const ByteReader& reader, const Mp3Header& hdr,
                                                             AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr) {
    return decode_mp3_into(reader, hdr, AudioDecodeOptions{}, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_audio_into(const ByteReader& reader, AudioOutputAllocFn alloc_out,
                                                               Allocator* alloc = nullptr) {
    return decode_audio_into(reader, AudioDecodeOptions{}, alloc_out, alloc);
}

[[nodiscard]] inline Result<AudioDecodeInfo> decode_wav_into(ByteRef bytes, const WavHeader& hdr,
                                                             const AudioDecodeOptions& opts,
                                                             AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr) {
    return decode_wav_into(MemoryReader(bytes), hdr, opts, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_aiff_into(ByteRef bytes, const AiffHeader& hdr,
                                                              const AudioDecodeOptions& opts,
                                                              AudioOutputAllocFn alloc_out,
                                                              Allocator* alloc = nullptr) {
    return decode_aiff_into(MemoryReader(bytes), hdr, opts, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_au_into(ByteRef bytes, const AuHeader& hdr,
                                                            const AudioDecodeOptions& opts,
                                                            AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr) {
    return decode_au_into(MemoryReader(bytes), hdr, opts, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_flac_into(ByteRef bytes, const FlacHeader& hdr,
                                                              const AudioDecodeOptions& opts,
                                                              AudioOutputAllocFn alloc_out,
                                                              Allocator* alloc = nullptr) {
    return decode_flac_into(MemoryReader(bytes), hdr, opts, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_mp3_into(ByteRef bytes, const Mp3Header& hdr,
                                                             const AudioDecodeOptions& opts,
                                                             AudioOutputAllocFn alloc_out, Allocator* alloc = nullptr) {
    return decode_mp3_into(MemoryReader(bytes), hdr, opts, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_audio_into(ByteRef bytes, const AudioDecodeOptions& opts,
                                                               AudioOutputAllocFn alloc_out,
                                                               Allocator* alloc = nullptr) {
    return decode_audio_into(MemoryReader(bytes), opts, alloc_out, alloc);
}
[[nodiscard]] inline Result<AudioDecodeInfo> decode_audio_into(ByteRef bytes, AudioOutputAllocFn alloc_out,
                                                               Allocator* alloc = nullptr) {
    return decode_audio_into(MemoryReader(bytes), AudioDecodeOptions{}, alloc_out, alloc);
}

// Decoding into an owning AudioBuffer
[[nodiscard]] Result<AudioBuffer> decode_wav(const ByteReader& reader, const AudioDecodeOptions& opts = {},
                                             Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_wav(const ByteReader& reader, const WavHeader& hdr,
                                             const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_aiff(const ByteReader& reader, const AudioDecodeOptions& opts = {},
                                              Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_aiff(const ByteReader& reader, const AiffHeader& hdr,
                                              const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_au(const ByteReader& reader, const AudioDecodeOptions& opts = {},
                                            Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_au(const ByteReader& reader, const AuHeader& hdr,
                                            const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_flac(const ByteReader& reader, const AudioDecodeOptions& opts = {},
                                              Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_flac(const ByteReader& reader, const FlacHeader& hdr,
                                              const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_mp3(const ByteReader& reader, const AudioDecodeOptions& opts = {},
                                             Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_mp3(const ByteReader& reader, const Mp3Header& hdr,
                                             const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> decode_audio(const ByteReader& reader, const AudioDecodeOptions& opts = {},
                                               Allocator* alloc = nullptr);
[[nodiscard]] Result<AudioBuffer> read_audio(StringRef path, const AudioDecodeOptions& opts = {},
                                             Allocator* alloc = nullptr);

[[nodiscard]] inline Result<AudioBuffer> decode_wav(ByteRef bytes, const AudioDecodeOptions& opts = {},
                                                    Allocator* alloc = nullptr) {
    return decode_wav(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_wav(ByteRef bytes, const WavHeader& hdr,
                                                    const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr) {
    return decode_wav(MemoryReader(bytes), hdr, opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_aiff(ByteRef bytes, const AudioDecodeOptions& opts = {},
                                                     Allocator* alloc = nullptr) {
    return decode_aiff(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_aiff(ByteRef bytes, const AiffHeader& hdr,
                                                     const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr) {
    return decode_aiff(MemoryReader(bytes), hdr, opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_au(ByteRef bytes, const AudioDecodeOptions& opts = {},
                                                   Allocator* alloc = nullptr) {
    return decode_au(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_au(ByteRef bytes, const AuHeader& hdr,
                                                   const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr) {
    return decode_au(MemoryReader(bytes), hdr, opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_flac(ByteRef bytes, const AudioDecodeOptions& opts = {},
                                                     Allocator* alloc = nullptr) {
    return decode_flac(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_flac(ByteRef bytes, const FlacHeader& hdr,
                                                     const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr) {
    return decode_flac(MemoryReader(bytes), hdr, opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_mp3(ByteRef bytes, const AudioDecodeOptions& opts = {},
                                                    Allocator* alloc = nullptr) {
    return decode_mp3(MemoryReader(bytes), opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_mp3(ByteRef bytes, const Mp3Header& hdr,
                                                    const AudioDecodeOptions& opts = {}, Allocator* alloc = nullptr) {
    return decode_mp3(MemoryReader(bytes), hdr, opts, alloc);
}
[[nodiscard]] inline Result<AudioBuffer> decode_audio(ByteRef bytes, const AudioDecodeOptions& opts = {},
                                                      Allocator* alloc = nullptr) {
    return decode_audio(MemoryReader(bytes), opts, alloc);
}

// Audio encoding
[[nodiscard]] Result<Array<u8>> encode_audio(const AudioView& view, AudioFormat fmt,
                                             const AudioEncodeOptions& opts = {}, Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<u8>> encode_wav(const AudioView& view, const AudioEncodeOptions& opts = {},
                                           Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<u8>> encode_aiff(const AudioView& view, const AudioEncodeOptions& opts = {},
                                            Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<u8>> encode_au(const AudioView& view, const AudioEncodeOptions& opts = {},
                                          Allocator* alloc = nullptr);
[[nodiscard]] Error write_audio(StringRef path, const AudioView& view, const AudioEncodeOptions& opts = {});

} // namespace keel::audiofile
