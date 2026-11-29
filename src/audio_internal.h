#pragma once

#include "keel/audiofile.h"
#include "keel/midi.h"
#include "keel/number.h"

#include "keel/math.h"

namespace keel::audiofile::audio_detail {

[[nodiscard]] inline u16 read_u16_le(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | (as<u16>(p[1]) << 8));
}

[[nodiscard]] inline u32 read_u32_le(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) |
           (as<u32>(p[3]) << 24);
}

[[nodiscard]] inline u64 read_u64_le(const u8* p) noexcept {
    return as<u64>(read_u32_le(p)) | (as<u64>(read_u32_le(p + 4)) << 32);
}

[[nodiscard]] inline i16 read_i16_le(const u8* p) noexcept { return as<i16>(read_u16_le(p)); }

[[nodiscard]] inline i32 read_i32_le(const u8* p) noexcept { return as<i32>(read_u32_le(p)); }

[[nodiscard]] inline i32 read_i24_le(const u8* p) noexcept {
    u32 val = as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16);
    if ((val & 0x00800000u) != 0u) {
        val |= 0xFF000000u;
    }
    return as<i32>(val);
}

[[nodiscard]] inline f32 read_f32_le(const u8* p) noexcept {
    const u32 u = read_u32_le(p);
    f32 f = 0.0f;
    mem_copy(&f, &u, sizeof(f32));
    return f;
}

[[nodiscard]] inline f64 read_f64_le(const u8* p) noexcept {
    const u64 u = read_u64_le(p);
    f64 d = 0.0;
    mem_copy(&d, &u, sizeof(f64));
    return d;
}

[[nodiscard]] inline u16 read_u16_be(const u8* p) noexcept {
    return as<u16>((as<u16>(p[0]) << 8) | as<u16>(p[1]));
}

[[nodiscard]] inline u32 read_u32_be(const u8* p) noexcept {
    return (as<u32>(p[0]) << 24) | (as<u32>(p[1]) << 16) | (as<u32>(p[2]) << 8) |
           as<u32>(p[3]);
}

[[nodiscard]] inline u64 read_u64_be(const u8* p) noexcept {
    return (as<u64>(read_u32_be(p)) << 32) | as<u64>(read_u32_be(p + 4));
}

[[nodiscard]] inline i16 read_i16_be(const u8* p) noexcept { return as<i16>(read_u16_be(p)); }

[[nodiscard]] inline i32 read_i32_be(const u8* p) noexcept { return as<i32>(read_u32_be(p)); }

[[nodiscard]] inline i32 read_i24_be(const u8* p) noexcept {
    u32 val = (as<u32>(p[0]) << 16) | (as<u32>(p[1]) << 8) | as<u32>(p[2]);
    if ((val & 0x00800000u) != 0u) {
        val |= 0xFF000000u;
    }
    return as<i32>(val);
}

[[nodiscard]] inline f32 read_f32_be(const u8* p) noexcept {
    const u32 u = read_u32_be(p);
    f32 f = 0.0f;
    mem_copy(&f, &u, sizeof(f32));
    return f;
}

[[nodiscard]] inline f64 read_f64_be(const u8* p) noexcept {
    const u64 u = read_u64_be(p);
    f64 d = 0.0;
    mem_copy(&d, &u, sizeof(f64));
    return d;
}

template <typename ByteBuf> inline void write_fourcc(ByteBuf& buf, const char (&id)[5]) {
    buf.append(ArrayRef<u8>(reinterpret_cast<const u8*>(id), 4));
}

template <typename ByteBuf> inline void write_u16_le(ByteBuf& buf, u16 v) {
    buf.push_back(as<u8>(v & 0xFFu));
    buf.push_back(as<u8>((v >> 8) & 0xFFu));
}

template <typename ByteBuf> inline void write_u32_le(ByteBuf& buf, u32 v) {
    buf.push_back(as<u8>(v & 0xFFu));
    buf.push_back(as<u8>((v >> 8) & 0xFFu));
    buf.push_back(as<u8>((v >> 16) & 0xFFu));
    buf.push_back(as<u8>((v >> 24) & 0xFFu));
}

template <typename ByteBuf> inline void write_u64_le(ByteBuf& buf, u64 v) {
    write_u32_le(buf, as<u32>(v & 0xFFFFFFFFu));
    write_u32_le(buf, as<u32>(v >> 32));
}

template <typename ByteBuf> inline void write_i24_le(ByteBuf& buf, i32 v) {
    const u32 u = as<u32>(v);
    buf.push_back(as<u8>(u & 0xFFu));
    buf.push_back(as<u8>((u >> 8) & 0xFFu));
    buf.push_back(as<u8>((u >> 16) & 0xFFu));
}

template <typename ByteBuf> inline void write_f32_le(ByteBuf& buf, f32 f) {
    u32 u = 0;
    mem_copy(&u, &f, sizeof(u32));
    write_u32_le(buf, u);
}

template <typename ByteBuf> inline void write_f64_le(ByteBuf& buf, f64 d) {
    u64 u = 0;
    mem_copy(&u, &d, sizeof(u64));
    write_u64_le(buf, u);
}

template <typename ByteBuf> inline void write_u16_be(ByteBuf& buf, u16 v) {
    buf.push_back(as<u8>((v >> 8) & 0xFFu));
    buf.push_back(as<u8>(v & 0xFFu));
}

template <typename ByteBuf> inline void write_u32_be(ByteBuf& buf, u32 v) {
    buf.push_back(as<u8>((v >> 24) & 0xFFu));
    buf.push_back(as<u8>((v >> 16) & 0xFFu));
    buf.push_back(as<u8>((v >> 8) & 0xFFu));
    buf.push_back(as<u8>(v & 0xFFu));
}

template <typename ByteBuf> inline void write_u64_be(ByteBuf& buf, u64 v) {
    write_u32_be(buf, as<u32>(v >> 32));
    write_u32_be(buf, as<u32>(v & 0xFFFFFFFFu));
}

template <typename ByteBuf> inline void write_i24_be(ByteBuf& buf, i32 v) {
    const u32 u = as<u32>(v);
    buf.push_back(as<u8>((u >> 16) & 0xFFu));
    buf.push_back(as<u8>((u >> 8) & 0xFFu));
    buf.push_back(as<u8>(u & 0xFFu));
}

template <typename ByteBuf> inline void write_f32_be(ByteBuf& buf, f32 f) {
    u32 u = 0;
    mem_copy(&u, &f, sizeof(u32));
    write_u32_be(buf, u);
}

template <typename ByteBuf> inline void write_f64_be(ByteBuf& buf, f64 d) {
    u64 u = 0;
    mem_copy(&u, &d, sizeof(u64));
    write_u64_be(buf, u);
}

// Safe bounded float-to-integer conversions (never trigger UB on Inf/NaN/out-of-range)
[[nodiscard]] inline u32 safe_f64_to_u32(f64 v) noexcept {
    if (!keel::is_finite(v) || !(v > 0.0)) return 0u;
    if (v >= 4294967295.0) return 0xFFFFFFFFu;
    return as<u32>(v);
}

[[nodiscard]] inline u64 safe_f64_to_u64(f64 v) noexcept {
    if (!keel::is_finite(v) || !(v > 0.0)) return 0ULL;
    if (v >= 18446744073709550592.0) return Limits<u64>::kMax;
    return as<u64>(v);
}

// ITU-T G.711 Mu-law and A-law decoders
[[nodiscard]] inline i16 decode_mu_law(u8 mu) noexcept {
    mu = as<u8>(~mu);
    const i32 sign = ((mu & 0x80u) != 0u) ? -1 : 1;
    const i32 exponent = as<i32>((mu >> 4) & 0x07u);
    const i32 mantissa = as<i32>(mu & 0x0Fu);
    const i32 sample = ((mantissa << 3) + 0x84) << exponent;
    return as<i16>(sign * (sample - 0x84));
}

[[nodiscard]] inline i16 decode_a_law(u8 a) noexcept {
    a ^= 0x55u;
    // Per ITU-T G.711 A-law: after XOR 0x55, bit 7 == 1 indicates positive, 0 indicates negative.
    const i32 sign = ((a & 0x80u) != 0u) ? 1 : -1;
    const i32 exponent = as<i32>((a >> 4) & 0x07u);
    const i32 mantissa = as<i32>(a & 0x0Fu);
    const i32 sample = (exponent == 0) ? ((mantissa << 4) + 8) : (((mantissa << 4) + 0x108) << (exponent - 1));
    return as<i16>(sign * sample);
}

[[nodiscard]] inline String make_trimmed_string(const u8* ptr, usize len, Allocator* alloc) {
    while (len > 0 && (ptr[len - 1] == 0u || ptr[len - 1] == as<u8>(' '))) {
        --len;
    }
    return String(StringRef(reinterpret_cast<const char*>(ptr), len), alloc);
}

[[nodiscard]] inline String format_label_u32(StringRef prefix, u32 val, Allocator* alloc) {
    char num_buf[16];
    const usize num_len = format_u64(num_buf, sizeof(num_buf), val);
    String res = String::with_capacity(prefix.size() + num_len, alloc);
    res.append(prefix);
    res.append(StringRef(num_buf, num_len));
    return res;
}

struct FrameWindow {
    u64 start = 0;
    u64 count = 0;
};

[[nodiscard]] inline Result<FrameWindow> compute_frame_window(u64 available_frames,
                                                              const AudioDecodeOptions& opts) noexcept {
    if (opts.end_frame != Limits<u64>::kMax && opts.end_frame < opts.start_frame) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const u64 s0 = keel::min(opts.start_frame, available_frames);
    const u64 s1 = (opts.end_frame == Limits<u64>::kMax) ? available_frames : keel::min(opts.end_frame, available_frames);
    const u64 count = (s1 > s0) ? (s1 - s0) : 0;
    if (opts.max_frames > 0 && count > opts.max_frames) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    return FrameWindow{s0, count};
}

[[nodiscard]] inline Result<Array<u8>> alloc_sample_buffer(u64 frames, u16 channels, SampleFormat sample_type,
                                                           Allocator* alloc) {
    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    const usize elem_size = sample_format_bytes(sample_type);
    if (elem_size == 0) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (frames == 0 || channels == 0) {
        return Array<u8>(dst_alloc);
    }

    const u64 max_usize = as<u64>(Limits<usize>::kMax);
    if (frames > max_usize / as<u64>(channels)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize sample_count = as<usize>(frames) * as<usize>(channels);
    if (sample_count > Limits<usize>::kMax / elem_size) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize total_bytes = sample_count * elem_size;

    Array<u8> out(total_bytes, u8{0}, dst_alloc);
    if (elem_size > 1 && (elem_size & (elem_size - 1u)) == 0u &&
        (reinterpret_cast<usize>(out.data()) & (elem_size - 1u)) != 0u) {
        // Align bump allocators (such as Arena at an unaligned offset) before allocating typed sample storage
        out = Array<u8>(dst_alloc);
        void* pad = dst_alloc->alloc_bytes(elem_size, elem_size);
        dst_alloc->free_bytes(pad, elem_size, elem_size);
        out = Array<u8>(total_bytes, u8{0}, dst_alloc);
    }
    return out;
}

[[nodiscard]] constexpr usize sample_index(u64 frame, u16 ch, u64 total_frames, u16 total_channels,
                                           ChannelLayout layout) noexcept {
    if (layout == ChannelLayout::Planar) {
        return as<usize>(ch) * as<usize>(total_frames) + as<usize>(frame);
    }
    return as<usize>(frame) * as<usize>(total_channels) + as<usize>(ch);
}

[[nodiscard]] inline ErrorCode validate_encode_view(const AudioView& view) noexcept {
    if (view.channels == 0 || view.frames == 0) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (!keel::is_finite(view.sample_rate) || !(view.sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const usize elem_size = sample_format_bytes(view.sample_type);
    if (elem_size == 0) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const u64 max_usize = as<u64>(Limits<usize>::kMax);
    if (view.frames > max_usize / as<u64>(view.channels)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize total_samples = as<usize>(view.frames) * as<usize>(view.channels);
    if (total_samples > Limits<usize>::kMax / elem_size) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize needed_bytes = total_samples * elem_size;
    if (view.data.size() < needed_bytes) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    return ErrorCode::Ok;
}

[[nodiscard]] inline ErrorCode resolve_encode_format(const AudioView& view, const AudioEncodeOptions& opts,
                                                     u16& out_bps, bool& out_float) noexcept {
    const u16 bps = opts.bits_per_sample;
    if (bps != 8 && bps != 16 && bps != 24 && bps != 32 && bps != 64) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (opts.float_samples && bps != 32 && bps != 64) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    out_bps = bps;
    out_float = (bps == 64) || opts.float_samples || (bps == 32 && view.sample_type == SampleFormat::F32);
    return ErrorCode::Ok;
}

[[nodiscard]] inline f64 view_sample_f64(const AudioView& view, usize idx) noexcept {
    const u8* base = view.data.data();
    switch (view.sample_type) {
        case SampleFormat::U8:
            return (as<f64>(base[idx]) - 128.0) / 128.0;
        case SampleFormat::I8: {
            const i8 v = as<i8>(base[idx]);
            return as<f64>(v) / 128.0;
        }
        case SampleFormat::I16: {
            i16 v = 0;
            mem_copy(&v, base + idx * sizeof(i16), sizeof(i16));
            return as<f64>(v) / 32768.0;
        }
        case SampleFormat::I24: {
            const i32 v = read_i24_le(base + idx * 3u);
            return as<f64>(v) / 8388608.0;
        }
        case SampleFormat::I32: {
            i32 v = 0;
            mem_copy(&v, base + idx * sizeof(i32), sizeof(i32));
            return as<f64>(v) / 2147483648.0;
        }
        case SampleFormat::F32: {
            f32 v = 0.0f;
            mem_copy(&v, base + idx * sizeof(f32), sizeof(f32));
            return as<f64>(v);
        }
        case SampleFormat::F64: {
            f64 v = 0.0;
            mem_copy(&v, base + idx * sizeof(f64), sizeof(f64));
            return v;
        }
    }
    return 0.0;
}

[[nodiscard]] inline f32 view_sample_f32(const AudioView& view, usize idx) noexcept {
    if (view.sample_type == SampleFormat::F32) {
        f32 v = 0.0f;
        mem_copy(&v, view.data.data() + idx * sizeof(f32), sizeof(f32));
        return v;
    }
    return as<f32>(view_sample_f64(view, idx));
}

[[nodiscard]] inline f64 clamp_unit(f64 s) noexcept {
    if (!(s >= -1.0)) {
        return keel::is_nan(s) ? 0.0 : -1.0;
    }
    return (s > 1.0) ? 1.0 : s;
}

[[nodiscard]] inline u8 view_sample_u8_pcm(const AudioView& view, usize idx) noexcept {
    if (view.sample_type == SampleFormat::U8) {
        return view.data[idx];
    }
    if (view.sample_type == SampleFormat::I8) {
        const i8 v = as<i8>(view.data[idx]);
        return as<u8>(as<i32>(v) + 128);
    }
    const f64 s = clamp_unit(view_sample_f64(view, idx));
    return as<u8>(keel::round_i64((s + 1.0) * 127.5));
}

[[nodiscard]] inline i8 view_sample_i8_pcm(const AudioView& view, usize idx) noexcept {
    if (view.sample_type == SampleFormat::I8) {
        return as<i8>(view.data[idx]);
    }
    if (view.sample_type == SampleFormat::U8) {
        return as<i8>(as<i32>(view.data[idx]) - 128);
    }
    const f64 s = clamp_unit(view_sample_f64(view, idx));
    return as<i8>(keel::round_i64(s * 127.0));
}

[[nodiscard]] inline i16 view_sample_i16_pcm(const AudioView& view, usize idx) noexcept {
    if (view.sample_type == SampleFormat::I16) {
        i16 v = 0;
        mem_copy(&v, view.data.data() + idx * sizeof(i16), sizeof(i16));
        return v;
    }
    const f64 s = clamp_unit(view_sample_f64(view, idx));
    return as<i16>(keel::round_i64(s * 32767.0));
}

[[nodiscard]] inline i32 view_sample_i24_pcm(const AudioView& view, usize idx) noexcept {
    if (view.sample_type == SampleFormat::I24) {
        return read_i24_le(view.data.data() + idx * 3u);
    }
    const f64 s = clamp_unit(view_sample_f64(view, idx));
    return as<i32>(keel::round_i64(s * 8388607.0));
}

[[nodiscard]] inline i32 view_sample_i32_pcm(const AudioView& view, usize idx) noexcept {
    if (view.sample_type == SampleFormat::I32) {
        i32 v = 0;
        mem_copy(&v, view.data.data() + idx * sizeof(i32), sizeof(i32));
        return v;
    }
    const f64 s = clamp_unit(view_sample_f64(view, idx));
    return as<i32>(keel::round_i64(s * 2147483647.0));
}

inline constexpr usize kStreamDecodeChunkBytes = 1024u * 1024u; // 1 MiB scratch window

[[nodiscard]] inline Result<usize> read_header_prefix(const ByteReader& reader, MutArrayRef<u8> buf) noexcept {
    return reader.read_at(0ULL, buf);
}

[[nodiscard]] inline Result<MutArrayRef<u8>> request_output_buffer(AudioOutputAllocFn alloc_out,
                                                                   u64 frames, u16 channels,
                                                                   SampleFormat sample_type) {
    if (alloc_out.empty()) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const usize elem_size = sample_format_bytes(sample_type);
    if (elem_size == 0 || channels == 0) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const u64 max_usize = as<u64>(Limits<usize>::kMax);
    if (frames > max_usize / as<u64>(channels)) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize sample_count = as<usize>(frames) * as<usize>(channels);
    if (sample_count > Limits<usize>::kMax / elem_size) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize needed_bytes = sample_count * elem_size;
    KEEL_TRY_ASSIGN(MutArrayRef<u8> out, alloc_out(frames, channels, sample_type));
    if (out.size() < needed_bytes) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    return out;
}

template <typename DecodeIntoFn>
[[nodiscard]] inline Result<AudioBuffer> decode_to_buffer(const AudioDecodeOptions& opts, DecodeIntoFn&& fn) {
    Allocator* dst_alloc = opts.allocator ? opts.allocator : default_allocator();
    Array<u8> storage(dst_alloc);
    auto alloc_cb = [&](u64 frames, u16 channels, SampleFormat sample_type) -> Result<MutArrayRef<u8>> {
        KEEL_TRY_ASSIGN(storage, alloc_sample_buffer(frames, channels, sample_type, dst_alloc));
        return storage.as_mut_ref();
    };
    KEEL_TRY_ASSIGN(AudioDecodeInfo dec_info, fn(AudioOutputAllocFn(alloc_cb)));
    AudioBuffer buf;
    buf.sample_rate = dec_info.sample_rate;
    buf.bits_per_sample = dec_info.bits_per_sample;
    buf.channels = dec_info.channels;
    buf.frames = dec_info.frames;
    buf.total_source_frames = dec_info.total_source_frames;
    buf.sample_type = dec_info.sample_type;
    buf.layout = dec_info.layout;
    buf.data = keel::move(storage);
    buf.metadata = keel::move(dec_info.metadata);
    return buf;
}

// Streams `total_frames` raw fixed-stride frames starting at `start_byte` from `reader`.
// Zero-copy when `reader.contiguous_view()` is non-empty; otherwise reads in <= 1 MiB blocks.
template <typename ProcessFn>
[[nodiscard]] inline ErrorCode stream_raw_frames(const ByteReader& reader, u64 start_byte, u64 total_frames,
                                                 usize frame_stride, Allocator* scratch_alloc,
                                                 ProcessFn&& process_chunk) {
    if (total_frames == 0ULL) return ErrorCode::Ok;
    if (frame_stride == 0u) [[unlikely]] return ErrorCode::InvalidData;
    const u64 max_u64 = Limits<u64>::kMax;
    if (total_frames > max_u64 / as<u64>(frame_stride)) [[unlikely]] return ErrorCode::OutOfRange;
    const u64 total_bytes = total_frames * as<u64>(frame_stride);
    const u64 reader_len = reader.size();
    if (start_byte > reader_len || total_bytes > reader_len - start_byte) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    const ArrayRef<u8> view = reader.contiguous_view();
    if (!view.empty()) {
        if (start_byte > as<u64>(view.size()) || total_bytes > as<u64>(view.size()) - start_byte) [[unlikely]] {
            return ErrorCode::EndOfFile;
        }
        process_chunk(view.data() + as<usize>(start_byte), total_frames, 0ULL);
        return ErrorCode::Ok;
    }

    const usize chunk_frames_cap = keel::max<usize>(usize{1}, kStreamDecodeChunkBytes / frame_stride);
    const usize buf_frames =
        (total_frames < as<u64>(chunk_frames_cap)) ? as<usize>(total_frames) : chunk_frames_cap;
    const usize buf_bytes = buf_frames * frame_stride;

    Array<u8> buf(buf_bytes, u8{0}, scratch_alloc ? scratch_alloc : default_allocator());
    u64 frame_pos = 0ULL;
    while (frame_pos < total_frames) {
        const u64 rem = total_frames - frame_pos;
        const u64 n = (rem < as<u64>(buf_frames)) ? rem : as<u64>(buf_frames);
        const usize nbytes = as<usize>(n) * frame_stride;
        const u64 file_off = start_byte + frame_pos * as<u64>(frame_stride);
        const Error err = reader.read_exact(file_off, MutArrayRef<u8>(buf.data(), nbytes));
        if (err.is_err()) [[unlikely]] {
            return err.code;
        }
        process_chunk(buf.data(), n, frame_pos);
        frame_pos += n;
    }
    return ErrorCode::Ok;
}

} // namespace keel::audiofile::audio_detail
