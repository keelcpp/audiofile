#pragma once

#include "keel/audiofile.h"
#include "keel/bits.h"
#include "keel/midi.h"
#include "keel/number.h"
#include "keel/static_array.h"

#include "keel/math.h"

namespace keel::audiofile::audio_detail {

#if defined(_M_IX86) || defined(_M_X64) || defined(_M_ARM64) || \
    (defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
inline constexpr bool kHostIsLittleEndian = true;
#else
inline constexpr bool kHostIsLittleEndian = false;
#endif

// Sony Wave64 16-byte GUIDs in little-endian file byte order
inline constexpr u8 kW64GuidRiff[16] = {
    'r', 'i', 'f', 'f', 0x2Eu, 0x91u, 0xCFu, 0x11u, 0xA5u, 0xD6u, 0x28u, 0xDBu, 0x04u, 0xC1u, 0x00u, 0x00u};
inline constexpr u8 kW64GuidWave[16] = {
    'w', 'a', 'v', 'e', 0xF3u, 0xACu, 0xD3u, 0x11u, 0x8Cu, 0xD1u, 0x00u, 0xC0u, 0x4Fu, 0x8Eu, 0xDBu, 0x8Au};
inline constexpr u8 kW64GuidFmt[16] = {
    'f', 'm', 't', ' ', 0xF3u, 0xACu, 0xD3u, 0x11u, 0x8Cu, 0xD1u, 0x00u, 0xC0u, 0x4Fu, 0x8Eu, 0xDBu, 0x8Au};
inline constexpr u8 kW64GuidData[16] = {
    'd', 'a', 't', 'a', 0xF3u, 0xACu, 0xD3u, 0x11u, 0x8Cu, 0xD1u, 0x00u, 0xC0u, 0x4Fu, 0x8Eu, 0xDBu, 0x8Au};
inline constexpr u8 kW64GuidList[16] = {
    'l', 'i', 's', 't', 0x2Fu, 0x91u, 0xCFu, 0x11u, 0xA5u, 0xD6u, 0x28u, 0xDBu, 0x04u, 0xC1u, 0x00u, 0x00u};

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

inline void put_u16_le(u8* p, u16 v) noexcept { write_le16(p, v); }
inline void put_u32_le(u8* p, u32 v) noexcept { write_le32(p, v); }
inline void put_u64_le(u8* p, u64 v) noexcept { write_le64(p, v); }
inline void put_i24_le(u8* p, i32 v) noexcept {
    const u32 u = as<u32>(v);
    p[0] = as<u8>(u & 0xFFu);
    p[1] = as<u8>((u >> 8) & 0xFFu);
    p[2] = as<u8>((u >> 16) & 0xFFu);
}
inline void put_f32_le(u8* p, f32 f) noexcept {
    u32 u = 0;
    mem_copy(&u, &f, sizeof(u32));
    write_le32(p, u);
}
inline void put_f64_le(u8* p, f64 d) noexcept {
    u64 u = 0;
    mem_copy(&u, &d, sizeof(u64));
    write_le64(p, u);
}

inline void put_u16_be(u8* p, u16 v) noexcept { write_be16(p, v); }
inline void put_u32_be(u8* p, u32 v) noexcept { write_be32(p, v); }
inline void put_u64_be(u8* p, u64 v) noexcept { write_be64(p, v); }
inline void put_i24_be(u8* p, i32 v) noexcept {
    const u32 u = as<u32>(v);
    p[0] = as<u8>((u >> 16) & 0xFFu);
    p[1] = as<u8>((u >> 8) & 0xFFu);
    p[2] = as<u8>(u & 0xFFu);
}
inline void put_f32_be(u8* p, f32 f) noexcept {
    u32 u = 0;
    mem_copy(&u, &f, sizeof(u32));
    write_be32(p, u);
}
inline void put_f64_be(u8* p, f64 d) noexcept {
    u64 u = 0;
    mem_copy(&u, &d, sizeof(u64));
    write_be64(p, u);
}

template <typename ByteBuf> inline void write_extended80_be(ByteBuf& buf, f64 val) {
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
    write_u16_be(buf, biased_exp);
    write_u64_be(buf, mant_int);
}

// Fast deterministic SplitMix64 + Xoshiro256++ PRNG for RPDF and TPDF audio dithering
class DitherRng {
public:
    constexpr explicit DitherRng(u64 seed = 0x9E3779B97F4A7C15ULL) noexcept {
        u64 z = seed;
        m_s[0] = splitmix64_next(z);
        m_s[1] = splitmix64_next(z);
        m_s[2] = splitmix64_next(z);
        m_s[3] = splitmix64_next(z);
    }

    [[nodiscard]] constexpr u64 next_u64() noexcept {
        const u64 result = rotl(m_s[0] + m_s[3], 23) + m_s[0];
        const u64 t = m_s[1] << 17;
        m_s[2] ^= m_s[0];
        m_s[3] ^= m_s[1];
        m_s[1] ^= m_s[2];
        m_s[0] ^= m_s[3];
        m_s[2] ^= t;
        m_s[3] = rotl(m_s[3], 45);
        return result;
    }

    // Zero-mean uniform RPDF in (-0.5, +0.5) LSB
    [[nodiscard]] constexpr f64 next_rpdf() noexcept {
        const u64 u53 = next_u64() >> 11;
        return (as<f64>(u53) + 0.5) * (1.0 / 9007199254740992.0) - 0.5;
    }

    // Zero-mean triangular TPDF in (-1.0, +1.0) LSB (sum of two independent uniform random variables)
    [[nodiscard]] constexpr f64 next_tpdf() noexcept {
        return next_rpdf() + next_rpdf();
    }

    [[nodiscard]] constexpr f64 next(DitherMode mode) noexcept {
        if (mode == DitherMode::TriangularTpdf) return next_tpdf();
        if (mode == DitherMode::Rectangular) return next_rpdf();
        return 0.0;
    }

private:
    [[nodiscard]] static constexpr u64 splitmix64_next(u64& state) noexcept {
        state += 0x9E3779B97F4A7C15ULL;
        u64 z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    u64 m_s[4]{};
};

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
    const usize num_len = format_u64(val, num_buf, sizeof(num_buf));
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

[[nodiscard]] inline Result<Array<u8>> alloc_sample_buffer(u64 frames, u32 channels, SampleFormat sample_type,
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
        {
            Array<u8> release_unaligned = keel::move(out);
            keel::unused(release_unaligned);
        }
        void* pad = dst_alloc->alloc_bytes(elem_size, elem_size);
        dst_alloc->free_bytes(pad, elem_size, elem_size);
        return Array<u8>(total_bytes, u8{0}, dst_alloc);
    }
    return out;
}

[[nodiscard]] constexpr usize sample_index(u64 frame, u32 ch, u64 total_frames, u32 total_channels,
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

[[nodiscard]] inline u8 quantize_u8_f64(f64 s, f64 dither = 0.0) noexcept {
    const f64 c = clamp_unit(s);
    const i64 q = keel::round_i64((c + 1.0) * 127.5 + dither);
    if (q <= 0) return 0u;
    if (q >= 255) return 255u;
    return as<u8>(q);
}

[[nodiscard]] inline i8 quantize_i8_f64(f64 s, f64 dither = 0.0) noexcept {
    const f64 c = clamp_unit(s);
    const i64 q = keel::round_i64(c * 127.0 + dither);
    if (q <= -128) return as<i8>(-128);
    if (q >= 127) return as<i8>(127);
    return as<i8>(q);
}

[[nodiscard]] inline i16 quantize_i16_f64(f64 s, f64 dither = 0.0) noexcept {
    const f64 c = clamp_unit(s);
    const i64 q = keel::round_i64(c * 32767.0 + dither);
    if (q <= -32768) return as<i16>(-32768);
    if (q >= 32767) return as<i16>(32767);
    return as<i16>(q);
}

[[nodiscard]] inline i32 quantize_i24_f64(f64 s, f64 dither = 0.0) noexcept {
    const f64 c = clamp_unit(s);
    const i64 q = keel::round_i64(c * 8388607.0 + dither);
    if (q <= -8388608) return -8388608;
    if (q >= 8388607) return 8388607;
    return as<i32>(q);
}

[[nodiscard]] inline i32 quantize_i32_f64(f64 s, f64 dither = 0.0) noexcept {
    const f64 c = clamp_unit(s);
    const i64 q = keel::round_i64(c * 2147483647.0 + dither);
    if (q <= -2147483648LL) return Limits<i32>::kMin;
    if (q >= 2147483647LL) return Limits<i32>::kMax;
    return as<i32>(q);
}

[[nodiscard]] inline u8 view_sample_u8_pcm(const AudioView& view, usize idx, f64 dither = 0.0) noexcept {
    if (view.sample_type == SampleFormat::U8) {
        return view.data[idx];
    }
    if (view.sample_type == SampleFormat::I8) {
        const i8 v = as<i8>(view.data[idx]);
        return as<u8>(as<i32>(v) + 128);
    }
    const bool is_flt = (view.sample_type == SampleFormat::F32 || view.sample_type == SampleFormat::F64);
    return quantize_u8_f64(view_sample_f64(view, idx), is_flt ? dither : 0.0);
}

[[nodiscard]] inline i8 view_sample_i8_pcm(const AudioView& view, usize idx, f64 dither = 0.0) noexcept {
    if (view.sample_type == SampleFormat::I8) {
        return as<i8>(view.data[idx]);
    }
    if (view.sample_type == SampleFormat::U8) {
        return as<i8>(as<i32>(view.data[idx]) - 128);
    }
    const bool is_flt = (view.sample_type == SampleFormat::F32 || view.sample_type == SampleFormat::F64);
    return quantize_i8_f64(view_sample_f64(view, idx), is_flt ? dither : 0.0);
}

[[nodiscard]] inline i16 view_sample_i16_pcm(const AudioView& view, usize idx, f64 dither = 0.0) noexcept {
    if (view.sample_type == SampleFormat::I16) {
        i16 v = 0;
        mem_copy(&v, view.data.data() + idx * sizeof(i16), sizeof(i16));
        return v;
    }
    const bool is_flt = (view.sample_type == SampleFormat::F32 || view.sample_type == SampleFormat::F64);
    return quantize_i16_f64(view_sample_f64(view, idx), is_flt ? dither : 0.0);
}

[[nodiscard]] inline i32 view_sample_i24_pcm(const AudioView& view, usize idx, f64 dither = 0.0) noexcept {
    if (view.sample_type == SampleFormat::I24) {
        return read_i24_le(view.data.data() + idx * 3u);
    }
    const bool is_flt = (view.sample_type == SampleFormat::F32 || view.sample_type == SampleFormat::F64);
    return quantize_i24_f64(view_sample_f64(view, idx), is_flt ? dither : 0.0);
}

[[nodiscard]] inline i32 view_sample_i32_pcm(const AudioView& view, usize idx, f64 dither = 0.0) noexcept {
    if (view.sample_type == SampleFormat::I32) {
        i32 v = 0;
        mem_copy(&v, view.data.data() + idx * sizeof(i32), sizeof(i32));
        return v;
    }
    if (view.sample_type == SampleFormat::I24) {
        return as<i32>(as<u32>(read_i24_le(view.data.data() + idx * 3u)) << 8);
    }
    const bool is_flt = (view.sample_type == SampleFormat::F32 || view.sample_type == SampleFormat::F64);
    return quantize_i32_f64(view_sample_f64(view, idx), is_flt ? dither : 0.0);
}

// High-speed 64 KiB chunked & 4x loop-unrolled bulk PCM conversion to ByteWriter
inline constexpr usize kEncodeChunkBytes = 65536u;

inline void store_pcm_sample(u8* dst, SampleFormat target_fmt, bool big_endian, const AudioView& view, usize idx,
                             f64 dither) noexcept {
    switch (target_fmt) {
        case SampleFormat::U8:
            *dst = view_sample_u8_pcm(view, idx, dither);
            break;
        case SampleFormat::I8:
            *dst = as<u8>(view_sample_i8_pcm(view, idx, dither));
            break;
        case SampleFormat::I16: {
            const u16 u = as<u16>(view_sample_i16_pcm(view, idx, dither));
            if (big_endian) put_u16_be(dst, u);
            else put_u16_le(dst, u);
            break;
        }
        case SampleFormat::I24: {
            const i32 v = view_sample_i24_pcm(view, idx, dither);
            if (big_endian) put_i24_be(dst, v);
            else put_i24_le(dst, v);
            break;
        }
        case SampleFormat::I32: {
            const u32 u = as<u32>(view_sample_i32_pcm(view, idx, dither));
            if (big_endian) put_u32_be(dst, u);
            else put_u32_le(dst, u);
            break;
        }
        case SampleFormat::F32: {
            const f32 f = view_sample_f32(view, idx);
            if (big_endian) put_f32_be(dst, f);
            else put_f32_le(dst, f);
            break;
        }
        case SampleFormat::F64: {
            const f64 d = view_sample_f64(view, idx);
            if (big_endian) put_f64_be(dst, d);
            else put_f64_le(dst, d);
            break;
        }
    }
}

[[nodiscard]] inline Error write_pcm_frames_to_writer(ByteWriter& writer, const AudioView& view,
                                                      SampleFormat target_fmt, bool big_endian, DitherMode dither_mode,
                                                      DitherRng& rng) {
    if (view.frames == 0ULL || view.channels == 0u) return Error::ok();
    const usize dst_elem = sample_format_bytes(target_fmt);
    if (dst_elem == 0u) [[unlikely]] return Error{ErrorCode::InvalidArgument, 0};

    const bool src_is_float = (view.sample_type == SampleFormat::F32 || view.sample_type == SampleFormat::F64);
    const bool dst_is_int = (target_fmt != SampleFormat::F32 && target_fmt != SampleFormat::F64);
    const DitherMode eff_dither = (src_is_float && dst_is_int) ? dither_mode : DitherMode::None;

    // Zero-conversion fast path for interleaved native little-endian buffers
    if constexpr (kHostIsLittleEndian) {
        if (view.layout == ChannelLayout::Interleaved && !big_endian && view.sample_type == target_fmt &&
            eff_dither == DitherMode::None) {
            const usize total_bytes = as<usize>(view.frames) * as<usize>(view.channels) * dst_elem;
            return writer.write(ByteRef(view.data.data(), total_bytes));
        }
    } else {
        if (view.layout == ChannelLayout::Interleaved && big_endian && view.sample_type == target_fmt &&
            eff_dither == DitherMode::None) {
            const usize total_bytes = as<usize>(view.frames) * as<usize>(view.channels) * dst_elem;
            return writer.write(ByteRef(view.data.data(), total_bytes));
        }
    }

    alignas(64) u8 chunk_buf[kEncodeChunkBytes];

    // Fast path for contiguous Interleaved input (4x unrolled inner loops)
    if (view.layout == ChannelLayout::Interleaved) {
        const usize total_samples = as<usize>(view.frames) * as<usize>(view.channels);
        const usize chunk_samples_cap = kEncodeChunkBytes / dst_elem;
        usize pos = 0u;

        while (pos < total_samples) {
            const usize rem = total_samples - pos;
            const usize n = (rem < chunk_samples_cap) ? rem : chunk_samples_cap;

            if (view.sample_type == SampleFormat::F64 && target_fmt == SampleFormat::I16 &&
                eff_dither == DitherMode::None && !big_endian) {
                const f64* src = reinterpret_cast<const f64*>(view.data.data()) + pos;
                u8* out = chunk_buf;
                usize i = 0u;
                for (; i + 4u <= n; i += 4u, out += 8u) {
                    put_u16_le(out + 0u, as<u16>(quantize_i16_f64(src[i + 0u])));
                    put_u16_le(out + 2u, as<u16>(quantize_i16_f64(src[i + 1u])));
                    put_u16_le(out + 4u, as<u16>(quantize_i16_f64(src[i + 2u])));
                    put_u16_le(out + 6u, as<u16>(quantize_i16_f64(src[i + 3u])));
                }
                for (; i < n; ++i, out += 2u) {
                    put_u16_le(out, as<u16>(quantize_i16_f64(src[i])));
                }
            } else if (view.sample_type == SampleFormat::F32 && target_fmt == SampleFormat::I16 &&
                       eff_dither == DitherMode::None && !big_endian) {
                const f32* src = reinterpret_cast<const f32*>(view.data.data()) + pos;
                u8* out = chunk_buf;
                usize i = 0u;
                for (; i + 4u <= n; i += 4u, out += 8u) {
                    put_u16_le(out + 0u, as<u16>(quantize_i16_f64(as<f64>(src[i + 0u]))));
                    put_u16_le(out + 2u, as<u16>(quantize_i16_f64(as<f64>(src[i + 1u]))));
                    put_u16_le(out + 4u, as<u16>(quantize_i16_f64(as<f64>(src[i + 2u]))));
                    put_u16_le(out + 6u, as<u16>(quantize_i16_f64(as<f64>(src[i + 3u]))));
                }
                for (; i < n; ++i, out += 2u) {
                    put_u16_le(out, as<u16>(quantize_i16_f64(as<f64>(src[i]))));
                }
            } else if (view.sample_type == SampleFormat::F64 && target_fmt == SampleFormat::I24 &&
                       eff_dither == DitherMode::None && !big_endian) {
                const f64* src = reinterpret_cast<const f64*>(view.data.data()) + pos;
                u8* out = chunk_buf;
                usize i = 0u;
                for (; i + 4u <= n; i += 4u, out += 12u) {
                    put_i24_le(out + 0u, quantize_i24_f64(src[i + 0u]));
                    put_i24_le(out + 3u, quantize_i24_f64(src[i + 1u]));
                    put_i24_le(out + 6u, quantize_i24_f64(src[i + 2u]));
                    put_i24_le(out + 9u, quantize_i24_f64(src[i + 3u]));
                }
                for (; i < n; ++i, out += 3u) {
                    put_i24_le(out, quantize_i24_f64(src[i]));
                }
            } else if (view.sample_type == SampleFormat::F64 && target_fmt == SampleFormat::F32 && !big_endian) {
                const f64* src = reinterpret_cast<const f64*>(view.data.data()) + pos;
                const usize n_f32 = keel::min<usize>(n, kEncodeChunkBytes / sizeof(f32));
                if constexpr (kHostIsLittleEndian) {
                    f32* dst_f32 = reinterpret_cast<f32*>(chunk_buf);
                    for (usize i = 0u; i < n_f32; ++i) {
                        dst_f32[i] = as<f32>(src[i]);
                    }
                } else {
                    u8* out = chunk_buf;
                    for (usize i = 0u; i < n_f32; ++i, out += 4u) {
                        put_f32_le(out, as<f32>(src[i]));
                    }
                }
            } else if (view.sample_type == SampleFormat::F32 && target_fmt == SampleFormat::F64 && !big_endian) {
                const f32* src = reinterpret_cast<const f32*>(view.data.data()) + pos;
                const usize n_f64 = keel::min<usize>(n, kEncodeChunkBytes / sizeof(f64));
                if constexpr (kHostIsLittleEndian) {
                    f64* dst_f64 = reinterpret_cast<f64*>(chunk_buf);
                    for (usize i = 0u; i < n_f64; ++i) {
                        dst_f64[i] = as<f64>(src[i]);
                    }
                } else {
                    u8* out = chunk_buf;
                    for (usize i = 0u; i < n_f64; ++i, out += 8u) {
                        put_f64_le(out, as<f64>(src[i]));
                    }
                }
            } else {
                u8* out = chunk_buf;
                for (usize i = 0u; i < n; ++i, out += dst_elem) {
                    const f64 d = (eff_dither != DitherMode::None) ? rng.next(eff_dither) : 0.0;
                    store_pcm_sample(out, target_fmt, big_endian, view, pos + i, d);
                }
            }

            KEEL_TRY(writer.write(ByteRef(chunk_buf, n * dst_elem)));
            pos += n;
        }
        return Error::ok();
    }

    // Planar input -> Interleaved wire output in 64 KiB chunks
    const usize frame_bytes = as<usize>(view.channels) * dst_elem;
    const usize chunk_frames_cap = keel::max<usize>(usize{1}, kEncodeChunkBytes / frame_bytes);
    if (frame_bytes > kEncodeChunkBytes) {
        // Very high channel count (> 8192 ch): write frame-by-frame via small per-sample chunks
        for (u64 t = 0ULL; t < view.frames; ++t) {
            usize buffered = 0u;
            for (u32 ch = 0u; ch < view.channels; ++ch) {
                if (buffered + dst_elem > kEncodeChunkBytes) {
                    KEEL_TRY(writer.write(ByteRef(chunk_buf, buffered)));
                    buffered = 0u;
                }
                const usize idx = as<usize>(ch) * as<usize>(view.frames) + as<usize>(t);
                const f64 d = (eff_dither != DitherMode::None) ? rng.next(eff_dither) : 0.0;
                store_pcm_sample(chunk_buf + buffered, target_fmt, big_endian, view, idx, d);
                buffered += dst_elem;
            }
            if (buffered > 0u) {
                KEEL_TRY(writer.write(ByteRef(chunk_buf, buffered)));
            }
        }
        return Error::ok();
    }

    u64 frame_pos = 0ULL;
    const usize total_f = as<usize>(view.frames);
    while (frame_pos < view.frames) {
        const u64 rem = view.frames - frame_pos;
        const usize nf = (rem < as<u64>(chunk_frames_cap)) ? as<usize>(rem) : chunk_frames_cap;
        const usize f0 = as<usize>(frame_pos);
        u8* out = chunk_buf;

        if (view.channels == 2u && view.sample_type == SampleFormat::F64 && target_fmt == SampleFormat::I16 &&
            eff_dither == DitherMode::None && !big_endian) {
            const f64* ch0 = reinterpret_cast<const f64*>(view.data.data()) + f0;
            const f64* ch1 = ch0 + total_f;
            for (usize t = 0u; t < nf; ++t, out += 4u) {
                put_u16_le(out + 0u, as<u16>(quantize_i16_f64(ch0[t])));
                put_u16_le(out + 2u, as<u16>(quantize_i16_f64(ch1[t])));
            }
        } else {
            for (usize t = 0u; t < nf; ++t) {
                for (u32 ch = 0u; ch < view.channels; ++ch, out += dst_elem) {
                    const usize idx = as<usize>(ch) * total_f + (f0 + t);
                    const f64 d = (eff_dither != DitherMode::None) ? rng.next(eff_dither) : 0.0;
                    store_pcm_sample(out, target_fmt, big_endian, view, idx, d);
                }
            }
        }

        KEEL_TRY(writer.write(ByteRef(chunk_buf, nf * frame_bytes)));
        frame_pos += as<u64>(nf);
    }
    return Error::ok();
}

// Shared RIFF LIST INFO metadata helpers (WAV / RF64 / BW64 / W64)
template <typename ByteBuf>
[[nodiscard]] inline ErrorCode build_riff_list_info_payload(const AudioEncodeOptions& opts, ByteBuf& list_info) {
    if (opts.title.empty() && opts.artist.empty() && opts.comment.empty()) {
        return ErrorCode::Ok;
    }
    auto append_subchunk = [&](const char (&id)[5], StringRef text) -> ErrorCode {
        if (text.empty()) return ErrorCode::Ok;
        if (text.size() >= 0xFFFFFFFFu) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
        write_fourcc(list_info, id);
        const u32 sz = as<u32>(text.size() + 1u);
        write_u32_le(list_info, sz);
        list_info.append(ArrayRef<u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
        list_info.push_back(0u);
        if ((sz & 1u) != 0u) {
            list_info.push_back(0u);
        }
        return ErrorCode::Ok;
    };

    write_fourcc(list_info, "INFO");
    if (append_subchunk("INAM", opts.title) != ErrorCode::Ok ||
        append_subchunk("IART", opts.artist) != ErrorCode::Ok ||
        append_subchunk("ICMT", opts.comment) != ErrorCode::Ok) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    return ErrorCode::Ok;
}

inline void parse_riff_list_info_bytes(const u8* data, usize len, AudioMetadata& meta, Allocator* alloc) {
    if (len < 4u || !mem_eq(data, "INFO", 4)) {
        return;
    }
    usize pos = 4u;
    while (pos + 8u <= len) {
        const u8* tag = data + pos;
        const u32 sub_size = read_u32_le(data + pos + 4u);
        pos += 8u;
        if (sub_size > len - pos) {
            break;
        }
        if (mem_eq(tag, "INAM", 4)) {
            meta.title = make_trimmed_string(data + pos, sub_size, alloc);
        } else if (mem_eq(tag, "IART", 4)) {
            meta.artist = make_trimmed_string(data + pos, sub_size, alloc);
        } else if (mem_eq(tag, "ICMT", 4) || mem_eq(tag, "ICRD", 4)) {
            if (meta.comment.empty() || mem_eq(tag, "ICMT", 4)) {
                meta.comment = make_trimmed_string(data + pos, sub_size, alloc);
            }
        }
        usize step = as<usize>(sub_size);
        if ((step & 1u) != 0u && step < len - pos) {
            ++step;
        }
        pos += step;
    }
}

[[nodiscard]] inline AudioFormat format_from_extension(StringRef ext) noexcept {
    if (ext.empty() || ext.equals_ignore_ascii_case(".wav") || ext.equals_ignore_ascii_case(".wave")) {
        return AudioFormat::Wav;
    }
    if (ext.equals_ignore_ascii_case(".rf64")) {
        return AudioFormat::Rf64;
    }
    if (ext.equals_ignore_ascii_case(".bw64")) {
        return AudioFormat::Bw64;
    }
    if (ext.equals_ignore_ascii_case(".w64")) {
        return AudioFormat::W64;
    }
    if (ext.equals_ignore_ascii_case(".caf")) {
        return AudioFormat::Caf;
    }
    if (ext.equals_ignore_ascii_case(".flac")) {
        return AudioFormat::Flac;
    }
    if (ext.equals_ignore_ascii_case(".aiff") || ext.equals_ignore_ascii_case(".aif") ||
        ext.equals_ignore_ascii_case(".aifc")) {
        return AudioFormat::Aiff;
    }
    if (ext.equals_ignore_ascii_case(".au") || ext.equals_ignore_ascii_case(".snd")) {
        return AudioFormat::Au;
    }
    if (ext.equals_ignore_ascii_case(".raw") || ext.equals_ignore_ascii_case(".pcm")) {
        return AudioFormat::RawPcm;
    }
    return AudioFormat::Unknown;
}

// Opaque streaming FLAC encoder hooks implemented in src/flac_enc.cpp
struct FlacStreamEncoder;
[[nodiscard]] Result<FlacStreamEncoder*> flac_stream_open(ByteWriter& writer, u32 channels, f64 sample_rate,
                                                          const AudioEncodeOptions& opts, Allocator* alloc);
[[nodiscard]] Error flac_stream_write(FlacStreamEncoder* enc, const AudioView& chunk);
[[nodiscard]] Error flac_stream_finish(FlacStreamEncoder* enc) noexcept;
void flac_stream_destroy(FlacStreamEncoder* enc, Allocator* alloc) noexcept;

inline constexpr usize kStreamDecodeChunkBytes = 1024u * 1024u; // 1 MiB scratch window

[[nodiscard]] inline Result<usize> read_header_prefix(const ByteReader& reader, MutArrayRef<u8> buf) noexcept {
    return reader.read_at(0ULL, buf);
}

[[nodiscard]] inline Result<MutArrayRef<u8>> request_output_buffer(AudioOutputAllocFn alloc_out,
                                                                   u64 frames, u32 channels,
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
[[nodiscard]] inline Result<AudioBuffer> decode_to_buffer(Allocator* alloc, DecodeIntoFn&& fn) {
    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    Array<u8> storage(dst_alloc);
    auto alloc_cb = [&](u64 frames, u32 channels, SampleFormat sample_type) -> Result<MutArrayRef<u8>> {
        KEEL_TRY_ASSIGN(storage, alloc_sample_buffer(frames, channels, sample_type, dst_alloc));
        return storage.as_mut_ref();
    };
    KEEL_TRY_ASSIGN(AudioDecodeInfo dec_info, fn(AudioOutputAllocFn(alloc_cb)));
    AudioBuffer buf(dst_alloc);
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

template <typename OutT, typename SampleDecodeFn>
inline void decode_pcm_chunk_typed(const u8* raw, u64 chunk_frames, u64 out_off, u64 total_frames, u32 num_channels,
                                   usize frame_stride, usize bytes_per_sample, ChannelLayout layout, OutT* dst,
                                   SampleDecodeFn&& decode_sample) noexcept {
    const usize n = as<usize>(chunk_frames);
    if (layout == ChannelLayout::Planar) {
        const usize stride_out = as<usize>(total_frames);
        const usize base_off = as<usize>(out_off);
        if (num_channels == 1u) {
            OutT* d0 = dst + base_off;
            const u8* p = raw;
            for (usize t = 0u; t < n; ++t, p += frame_stride) {
                d0[t] = decode_sample(p);
            }
        } else if (num_channels == 2u) {
            OutT* d0 = dst + base_off;
            OutT* d1 = dst + stride_out + base_off;
            const u8* p = raw;
            for (usize t = 0u; t < n; ++t, p += frame_stride) {
                d0[t] = decode_sample(p);
                d1[t] = decode_sample(p + bytes_per_sample);
            }
        } else if (num_channels == 3u) {
            OutT* d0 = dst + base_off;
            OutT* d1 = dst + stride_out + base_off;
            OutT* d2 = dst + 2u * stride_out + base_off;
            const u8* p = raw;
            const usize off1 = bytes_per_sample;
            const usize off2 = 2u * bytes_per_sample;
            for (usize t = 0u; t < n; ++t, p += frame_stride) {
                d0[t] = decode_sample(p);
                d1[t] = decode_sample(p + off1);
                d2[t] = decode_sample(p + off2);
            }
        } else if (num_channels <= 8u) {
            OutT* ch_dst[8]{};
            for (u32 ch = 0u; ch < num_channels; ++ch) {
                ch_dst[ch] = dst + as<usize>(ch) * stride_out + base_off;
            }
            const u8* p = raw;
            for (usize t = 0u; t < n; ++t, p += frame_stride) {
                const u8* s = p;
                for (u32 ch = 0u; ch < num_channels; ++ch, s += bytes_per_sample) {
                    ch_dst[ch][t] = decode_sample(s);
                }
            }
        } else {
            const u8* p = raw;
            for (usize t = 0u; t < n; ++t, p += frame_stride) {
                const u8* s = p;
                const usize pos = base_off + t;
                for (u32 ch = 0u; ch < num_channels; ++ch, s += bytes_per_sample) {
                    dst[as<usize>(ch) * stride_out + pos] = decode_sample(s);
                }
            }
        }
    } else {
        OutT* out_p = dst + as<usize>(out_off) * as<usize>(num_channels);
        if (frame_stride == as<usize>(num_channels) * bytes_per_sample) {
            const usize total_samples = n * as<usize>(num_channels);
            const u8* s = raw;
            usize i = 0u;
            const usize step4 = 4u * bytes_per_sample;
            for (; i + 4u <= total_samples; i += 4u, s += step4) {
                out_p[i + 0u] = decode_sample(s);
                out_p[i + 1u] = decode_sample(s + bytes_per_sample);
                out_p[i + 2u] = decode_sample(s + 2u * bytes_per_sample);
                out_p[i + 3u] = decode_sample(s + 3u * bytes_per_sample);
            }
            for (; i < total_samples; ++i, s += bytes_per_sample) {
                out_p[i] = decode_sample(s);
            }
        } else {
            const u8* p = raw;
            for (usize t = 0u; t < n; ++t, p += frame_stride) {
                const u8* s = p;
                for (u32 ch = 0u; ch < num_channels; ++ch, s += bytes_per_sample) {
                    *out_p++ = decode_sample(s);
                }
            }
        }
    }
}

} // namespace keel::audiofile::audio_detail
