#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

namespace {
namespace raw_pcm_detail {

[[nodiscard]] u16 raw_sample_bits(SampleFormat st) noexcept {
    switch (st) {
        case SampleFormat::U8:
        case SampleFormat::I8:
            return 8u;
        case SampleFormat::I16:
            return 16u;
        case SampleFormat::I24:
            return 24u;
        case SampleFormat::I32:
        case SampleFormat::F32:
            return 32u;
        case SampleFormat::F64:
            return 64u;
    }
    return 0u;
}

[[nodiscard]] SampleFormat raw_decoded_native_type(SampleFormat st) noexcept {
    // Consistent with WAV/AIFF/CAF/FLAC: decoded 24-bit native samples unpack into sign-extended SampleFormat::I32
    if (st == SampleFormat::I24) return SampleFormat::I32;
    return st;
}

} // namespace raw_pcm_detail
} // namespace

Result<AudioDecodeInfo> decode_raw_pcm_into(const ByteReader& reader, const RawPcmFormat& fmt,
                                            const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                            Allocator* alloc) {
    const usize elem_bytes = sample_format_bytes(fmt.sample_type);
    if (elem_bytes == 0u || fmt.channels == 0u || fmt.channels > 0xFFFFu || !keel::is_finite(fmt.sample_rate) ||
        !(fmt.sample_rate > 0.0)) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }

    const usize frame_stride = as<usize>(fmt.channels) * elem_bytes;
    const u64 file_len = reader.size();
    const u64 available_frames = file_len / as<u64>(frame_stride);
    KEEL_TRY_ASSIGN(const audio_detail::FrameWindow win, audio_detail::compute_frame_window(available_frames, opts));

    const SampleFormat out_type =
        opts.native_sample_type ? raw_pcm_detail::raw_decoded_native_type(fmt.sample_type) : SampleFormat::F64;
    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    AudioDecodeInfo dec(dst_alloc);
    dec.sample_rate = fmt.sample_rate;
    dec.bits_per_sample = raw_pcm_detail::raw_sample_bits(fmt.sample_type);
    dec.channels = fmt.channels;
    dec.frames = win.count;
    dec.total_source_frames = available_frames;
    dec.sample_type = out_type;
    dec.layout = opts.layout;

    if (win.count == 0ULL) {
        return dec;
    }

    KEEL_TRY_ASSIGN(MutArrayRef<u8> out_bytes,
                    audio_detail::request_output_buffer(alloc_out, win.count, fmt.channels, out_type));

    const u64 start_byte = win.start * as<u64>(frame_stride);
    const u64 nframes = win.count;
    const u32 nch = fmt.channels;
    const ChannelLayout layout = opts.layout;
    const bool be = fmt.big_endian;

    ArenaTemp scratch = get_scratch(dst_alloc);
    ErrorCode stream_ec = ErrorCode::Ok;

    if (!opts.native_sample_type) {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, elem_bytes, layout,
                                                       dst, fn);
                });
        };
        switch (fmt.sample_type) {
            case SampleFormat::U8:
                run_f64([](const u8* s) noexcept { return (as<f64>(*s) - 128.0) * (1.0 / 128.0); });
                break;
            case SampleFormat::I8:
                run_f64([](const u8* s) noexcept { return as<f64>(as<i8>(*s)) * (1.0 / 128.0); });
                break;
            case SampleFormat::I16:
                if (be) run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_be(s)) * (1.0 / 32768.0); });
                else run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i16_le(s)) * (1.0 / 32768.0); });
                break;
            case SampleFormat::I24:
                if (be) run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_be(s)) * (1.0 / 8388608.0); });
                else run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i24_le(s)) * (1.0 / 8388608.0); });
                break;
            case SampleFormat::I32:
                if (be) run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i32_be(s)) * (1.0 / 2147483648.0); });
                else run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_i32_le(s)) * (1.0 / 2147483648.0); });
                break;
            case SampleFormat::F32:
                if (be) run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_be(s)); });
                else run_f64([](const u8* s) noexcept { return as<f64>(audio_detail::read_f32_le(s)); });
                break;
            case SampleFormat::F64:
                if (be) run_f64([](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
                else run_f64([](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
                break;
        }
    } else if (out_type == SampleFormat::U8) {
        u8* dst = out_bytes.data();
        stream_ec = audio_detail::stream_raw_frames(
            reader, start_byte, nframes, frame_stride, scratch.allocator(),
            [&](const u8* raw, u64 cf, u64 off) noexcept {
                audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, 1u, layout, dst,
                                                   [](const u8* s) noexcept { return *s; });
            });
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
        auto run_i16 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, 2u, layout, dst, fn);
                });
        };
        if (be) run_i16([](const u8* s) noexcept { return audio_detail::read_i16_be(s); });
        else run_i16([](const u8* s) noexcept { return audio_detail::read_i16_le(s); });
    } else if (out_type == SampleFormat::I32) {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        auto run_i32 = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, elem_bytes, layout,
                                                       dst, fn);
                });
        };
        if (fmt.sample_type == SampleFormat::I24) {
            if (be) run_i32([](const u8* s) noexcept { return audio_detail::read_i24_be(s); });
            else run_i32([](const u8* s) noexcept { return audio_detail::read_i24_le(s); });
        } else {
            if (be) run_i32([](const u8* s) noexcept { return audio_detail::read_i32_be(s); });
            else run_i32([](const u8* s) noexcept { return audio_detail::read_i32_le(s); });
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
        if (be) run_f32([](const u8* s) noexcept { return audio_detail::read_f32_be(s); });
        else run_f32([](const u8* s) noexcept { return audio_detail::read_f32_le(s); });
    } else {
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        auto run_f64_nat = [&](auto&& fn) {
            stream_ec = audio_detail::stream_raw_frames(
                reader, start_byte, nframes, frame_stride, scratch.allocator(),
                [&](const u8* raw, u64 cf, u64 off) noexcept {
                    audio_detail::decode_pcm_chunk_typed(raw, cf, off, nframes, nch, frame_stride, 8u, layout, dst, fn);
                });
        };
        if (be) run_f64_nat([](const u8* s) noexcept { return audio_detail::read_f64_be(s); });
        else run_f64_nat([](const u8* s) noexcept { return audio_detail::read_f64_le(s); });
    }

    if (stream_ec != ErrorCode::Ok) [[unlikely]] {
        return stream_ec;
    }
    return dec;
}

Result<AudioBuffer> decode_raw_pcm(const ByteReader& reader, const RawPcmFormat& fmt, const AudioDecodeOptions& opts,
                                   Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_raw_pcm_into(reader, fmt, opts, alloc_out, alloc);
    });
}

Result<Array<u8>> encode_raw_pcm(const AudioView& view, const RawPcmFormat& fmt, DitherMode dither, u64 dither_seed,
                                 Allocator* alloc) {
    const ErrorCode v_ec = audio_detail::validate_encode_view(view);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return v_ec;
    }
    const usize elem_bytes = sample_format_bytes(fmt.sample_type);
    if (elem_bytes == 0u) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const u64 max_usize = as<u64>(Limits<usize>::kMax);
    const u64 block_align = as<u64>(view.channels) * as<u64>(elem_bytes);
    if (view.frames > max_usize / block_align) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }
    const usize total_bytes = as<usize>(view.frames * block_align);

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    Array<u8> out = Array<u8>::with_capacity(total_bytes, dst_alloc);
    MemoryWriter mw(out);
    audio_detail::DitherRng rng(dither_seed);
    const Error werr = audio_detail::write_pcm_frames_to_writer(mw, view, fmt.sample_type, fmt.big_endian, dither, rng);
    if (werr.is_err()) [[unlikely]] {
        return werr.code;
    }
    return out;
}

Result<Array<u8>> encode_raw_pcm(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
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

    const SampleFormat target_fmt =
        use_float ? ((bps == 32u) ? SampleFormat::F32 : SampleFormat::F64)
                  : ((bps == 8u) ? ((view.sample_type == SampleFormat::U8) ? SampleFormat::U8 : SampleFormat::I8)
                                 : ((bps == 16u) ? SampleFormat::I16
                                                 : ((bps == 24u) ? SampleFormat::I24 : SampleFormat::I32)));

    RawPcmFormat fmt;
    fmt.sample_rate = view.sample_rate;
    fmt.channels = view.channels;
    fmt.sample_type = target_fmt;
    fmt.big_endian = opts.big_endian;
    return encode_raw_pcm(view, fmt, opts.dither, opts.dither_seed, alloc);
}

} // namespace keel::audiofile
