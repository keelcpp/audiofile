#include "audio_internal.h"

#include "keel/arena.h"

namespace keel::audiofile {

bool is_flac(const ByteReader& reader) noexcept {
    u8 hdr[4]{};
    auto r = reader.read_at(0ULL, MutArrayRef<u8>(hdr, sizeof(hdr)));
    if (r.is_err() || r.value() < 4u) return false;
    return mem_eq(hdr, "fLaC", 4);
}

namespace {
namespace flac_detail {

[[nodiscard]] constexpr u8 crc8_step(u8 crc, u8 byte) noexcept {
    crc = as<u8>(crc ^ byte);
    for (i32 b = 0; b < 8; ++b) {
        crc = ((crc & 0x80u) != 0u) ? as<u8>((crc << 1) ^ 0x07u) : as<u8>(crc << 1);
    }
    return crc;
}

[[nodiscard]] constexpr u16 crc16_step(u16 crc, u8 byte) noexcept {
    crc = as<u16>(crc ^ (as<u16>(byte) << 8));
    for (i32 b = 0; b < 8; ++b) {
        crc = ((crc & 0x8000u) != 0u) ? as<u16>((crc << 1) ^ 0x8005u) : as<u16>(crc << 1);
    }
    return crc;
}

struct CrcTables {
    u8 crc8[256]{};
    u16 crc16[256]{};

    constexpr CrcTables() noexcept {
        for (u32 i = 0; i < 256u; ++i) {
            crc8[i] = crc8_step(0u, as<u8>(i));
            crc16[i] = crc16_step(0u, as<u8>(i));
        }
    }
};

constexpr CrcTables kCrcTables{};

class FlacBitReader {
public:
    FlacBitReader(const u8* data, usize len) noexcept : m_data(data), m_len(len), m_direct(true) {}

    FlacBitReader(const ByteReader& reader, u64 start_offset, Allocator* scratch_alloc)
        : m_reader(&reader),
          m_file_end(reader.size()),
          m_file_pos(start_offset),
          m_buf(scratch_alloc) {
        const ArrayRef<u8> view = reader.contiguous_view();
        if (!view.empty()) {
            m_direct = true;
            if (start_offset < as<u64>(view.size())) {
                m_data = view.data() + as<usize>(start_offset);
                m_len = view.size() - as<usize>(start_offset);
            }
        } else {
            constexpr usize kFlacStreamBufSize = 64u * 1024u;
            const u64 rem = (start_offset < m_file_end) ? (m_file_end - start_offset) : 0ULL;
            const usize cap = (rem < as<u64>(kFlacStreamBufSize)) ? as<usize>(rem) : kFlacStreamBufSize;
            if (cap > 0u) {
                m_buf.resize(cap);
            }
        }
    }

    [[nodiscard]] bool eof() const noexcept {
        if (m_bits_left > 0u) return false;
        if (m_pos < m_len) return false;
        return m_direct || (m_file_pos >= m_file_end);
    }
    [[nodiscard]] bool overrun() const noexcept { return m_overrun; }
    [[nodiscard]] bool io_error() const noexcept { return m_io_error; }

    void begin_frame_crc(u8 b0, u8 b1) noexcept {
        m_crc8 = 0u;
        m_crc16 = 0u;
        m_track_crc = true;
        fold_crc(b0);
        fold_crc(b1);
    }

    void end_frame_crc() noexcept { m_track_crc = false; }
    [[nodiscard]] u8 crc8() const noexcept { return m_crc8; }
    [[nodiscard]] u16 crc16() const noexcept { return m_crc16; }

    [[nodiscard]] u32 read_bits(u32 n) noexcept {
        if (n == 0u) return 0u;
        KEEL_ASSERT(n <= 32u);
        while (m_bits_left < n) {
            u8 byte = 0u;
            if (!fetch_byte(byte)) [[unlikely]] {
                m_overrun = true;
                if (m_bits_left == 0u) return 0u;
                const u32 res = as<u32>(m_bit_buf << (n - m_bits_left));
                m_bits_left = 0u;
                return res;
            }
            m_bit_buf = (m_bit_buf << 8) | as<u64>(byte);
            m_bits_left += 8u;
        }
        m_bits_left -= n;
        const u64 mask = (n == 32u) ? 0xFFFFFFFFULL : ((u64{1} << n) - 1ULL);
        return as<u32>((m_bit_buf >> m_bits_left) & mask);
    }

    [[nodiscard]] u64 read_bits64(u32 n) noexcept {
        if (n <= 32u) return read_bits(n);
        const u64 high = read_bits(n - 32u);
        const u64 low = read_bits(32u);
        return (high << 32) | low;
    }

    [[nodiscard]] i64 read_signed_bits(u32 n) noexcept {
        if (n == 0u) return 0;
        const u64 u = read_bits64(n);
        if (n >= 64u) return as<i64>(u);
        const u64 sign_bit = u64{1} << (n - 1u);
        if ((u & sign_bit) != 0ULL) {
            return as<i64>(u | (~((u64{1} << n) - 1ULL)));
        }
        return as<i64>(u);
    }

    [[nodiscard]] u32 read_unary() noexcept {
        u32 count = 0u;
        while (true) {
            if (m_bits_left == 0u) {
                u8 byte = 0u;
                if (!fetch_byte(byte)) [[unlikely]] {
                    m_overrun = true;
                    return count;
                }
                m_bit_buf = (m_bit_buf << 8) | as<u64>(byte);
                m_bits_left += 8u;
            }
            --m_bits_left;
            if (((m_bit_buf >> m_bits_left) & 1ULL) != 0ULL) {
                break;
            }
            ++count;
        }
        return count;
    }

    [[nodiscard]] i64 read_rice_signed(u32 k) noexcept {
        const u64 msbs = read_unary();
        const u64 lsbs = (k > 0u) ? read_bits64(k) : 0ULL;
        const u64 uval = (msbs << k) | lsbs;
        if ((uval & 1ULL) != 0ULL) {
            return -as<i64>((uval >> 1) + 1ULL);
        }
        return as<i64>(uval >> 1);
    }

    [[nodiscard]] u64 read_utf8_coded() noexcept {
        const u32 v0 = read_bits(8u);
        if ((v0 & 0x80u) == 0u) return v0;
        i32 cont_bytes = 0;
        u64 val = 0ULL;
        if ((v0 & 0xE0u) == 0xC0u) {
            cont_bytes = 1;
            val = v0 & 0x1Fu;
        } else if ((v0 & 0xF0u) == 0xE0u) {
            cont_bytes = 2;
            val = v0 & 0x0Fu;
        } else if ((v0 & 0xF8u) == 0xF0u) {
            cont_bytes = 3;
            val = v0 & 0x07u;
        } else if ((v0 & 0xFCu) == 0xF8u) {
            cont_bytes = 4;
            val = v0 & 0x03u;
        } else if ((v0 & 0xFEu) == 0xFCu) {
            cont_bytes = 5;
            val = v0 & 0x01u;
        } else if (v0 == 0xFEu) {
            cont_bytes = 6;
            val = 0ULL;
        } else {
            return 0ULL;
        }
        for (i32 i = 0; i < cont_bytes; ++i) {
            val = (val << 6) | (read_bits(8u) & 0x3Fu);
        }
        return val;
    }

    void align_to_byte() noexcept { m_bits_left &= ~7u; }
    [[nodiscard]] u64 bits_consumed() const noexcept { return m_bytes_fetched * 8ULL - as<u64>(m_bits_left); }

private:
    void fold_crc(u8 byte) noexcept {
        m_crc8 = kCrcTables.crc8[m_crc8 ^ byte];
        m_crc16 = as<u16>((m_crc16 << 8) ^ kCrcTables.crc16[((m_crc16 >> 8) ^ byte) & 0xFFu]);
    }

    [[nodiscard]] bool fetch_byte(u8& out) noexcept {
        if (m_pos >= m_len) {
            if (m_direct || !refill()) [[unlikely]] {
                return false;
            }
        }
        out = m_data[m_pos++];
        ++m_bytes_fetched;
        if (m_track_crc) {
            fold_crc(out);
        }
        return true;
    }

    [[nodiscard]] bool refill() noexcept {
        if (!m_reader || m_file_pos >= m_file_end || m_buf.empty()) return false;
        const u64 rem = m_file_end - m_file_pos;
        const usize to_read = (rem < as<u64>(m_buf.size())) ? as<usize>(rem) : m_buf.size();
        auto r = m_reader->read_at(m_file_pos, MutArrayRef<u8>(m_buf.data(), to_read));
        if (r.is_err()) [[unlikely]] {
            m_io_error = true;
            return false;
        }
        if (r.value() == 0u) return false;
        m_data = m_buf.data();
        m_pos = 0u;
        m_len = r.value();
        m_file_pos += as<u64>(r.value());
        return true;
    }

    const ByteReader* m_reader = nullptr;
    u64 m_file_end = 0ULL;
    u64 m_file_pos = 0ULL;
    Array<u8> m_buf;
    const u8* m_data = nullptr;
    usize m_len = 0u;
    usize m_pos = 0u;
    u64 m_bytes_fetched = 0ULL;
    u64 m_bit_buf = 0ULL;
    u32 m_bits_left = 0u;
    u8 m_crc8 = 0u;
    u16 m_crc16 = 0u;
    bool m_track_crc = false;
    bool m_direct = false;
    bool m_overrun = false;
    bool m_io_error = false;
};

[[nodiscard]] ErrorCode decode_rice_residual(FlacBitReader& br, u32 predictor_order, u32 block_size,
                                             i64* samples) noexcept {
    const u32 coding_method = br.read_bits(2u);
    if (coding_method > 1u) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    const u32 partition_order = br.read_bits(4u);
    const usize num_partitions = usize{1} << partition_order;
    if ((as<usize>(block_size) % num_partitions) != 0u) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    const usize part_samples = as<usize>(block_size) / num_partitions;
    if (part_samples < as<usize>(predictor_order)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    const u32 rice_param_bits = (coding_method == 0u) ? 4u : 5u;
    const u32 rice_escape = (coding_method == 0u) ? 0x0Fu : 0x1Fu;

    for (usize p = 0; p < num_partitions; ++p) {
        const usize p_start = (p == 0u) ? as<usize>(predictor_order) : (p * part_samples);
        const usize p_end = (p + 1u) * part_samples;
        const u32 k = br.read_bits(rice_param_bits);
        if (br.overrun()) [[unlikely]] {
            return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
        }
        if (k == rice_escape) {
            const u32 escape_bits = br.read_bits(5u);
            for (usize i = p_start; i < p_end; ++i) {
                samples[i] = br.read_signed_bits(escape_bits);
            }
        } else {
            for (usize i = p_start; i < p_end; ++i) {
                samples[i] = br.read_rice_signed(k);
            }
        }
        if (br.overrun()) [[unlikely]] {
            return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
        }
    }
    return ErrorCode::Ok;
}

[[nodiscard]] SampleFormat flac_native_sample_type(u32 bps) noexcept {
    if (bps <= 8u) return SampleFormat::I8;
    if (bps <= 16u) return SampleFormat::I16;
    return SampleFormat::I32;
}

void parse_vorbis_comment_bytes(const u8* d, usize len, AudioMetadata& meta, Allocator* alloc) {
    if (len < 8u) return;
    usize cpos = 0u;
    const u32 vendor_len = audio_detail::read_u32_le(d + cpos);
    cpos += 4u;
    if (vendor_len > len - cpos) return;
    cpos += vendor_len;
    if (cpos + 4u > len) return;
    const u32 num_comments = audio_detail::read_u32_le(d + cpos);
    cpos += 4u;
    for (u32 i = 0; i < num_comments && cpos + 4u <= len; ++i) {
        const u32 clen = audio_detail::read_u32_le(d + cpos);
        cpos += 4u;
        if (clen > len - cpos) break;
        const StringRef entry(reinterpret_cast<const char*>(d + cpos), clen);
        cpos += clen;

        const StringSplit sp = entry.split_once('=');
        if (sp.found) {
            if (sp.first.equals_ignore_ascii_case("TITLE")) {
                meta.title = String(sp.second, alloc);
            } else if (sp.first.equals_ignore_ascii_case("ARTIST")) {
                meta.artist = String(sp.second, alloc);
            } else if (sp.first.equals_ignore_ascii_case("COMMENT") ||
                       sp.first.equals_ignore_ascii_case("DESCRIPTION")) {
                if (meta.comment.empty() || sp.first.equals_ignore_ascii_case("COMMENT")) {
                    meta.comment = String(sp.second, alloc);
                }
            }
        }
    }
}

void parse_seektable_bytes(const u8* d, usize len, Array<FlacSeekPoint>& out) {
    const usize count = len / 18u;
    out.reserve(out.size() + count);
    for (usize i = 0; i < count; ++i) {
        const u8* p = d + i * 18u;
        const u64 sample_no = audio_detail::read_u64_be(p);
        if (sample_no == 0xFFFFFFFFFFFFFFFFULL) {
            continue; // Placeholder seek point
        }
        const u64 stream_off = audio_detail::read_u64_be(p + 8u);
        const u16 frame_samples = audio_detail::read_u16_be(p + 16u);
        out.push_back(FlacSeekPoint{sample_no, stream_off, frame_samples});
    }
}

} // namespace flac_detail
} // namespace

Result<FlacHeader> read_flac_header(const ByteReader& reader, const AudioHeaderOptions& opts, Allocator* alloc) {
    const u64 file_len = reader.size();
    if (file_len < 4ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }
    u8 magic[4]{};
    const Error merr = reader.read_exact(0ULL, MutArrayRef<u8>(magic, sizeof(magic)));
    if (merr.is_err()) [[unlikely]] {
        return merr;
    }
    if (!mem_eq(magic, "fLaC", 4)) [[unlikely]] {
        return ErrorCode::InvalidData;
    }
    if (file_len < 42ULL) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);

    FlacHeader out(dst_alloc);

    u32 sample_rate = 0u;
    u32 channels = 0u;
    u32 bits_per_sample = 0u;
    u64 total_frames = 0ULL;
    bool has_streaminfo = false;
    bool is_last = false;
    u64 pos = 4ULL;

    while (!is_last) {
        if (pos + 4ULL > file_len) [[unlikely]] {
            return ErrorCode::EndOfFile;
        }
        u8 bhdr[4]{};
        const Error berr = reader.read_exact(pos, MutArrayRef<u8>(bhdr, sizeof(bhdr)));
        if (berr.is_err()) [[unlikely]] {
            return berr;
        }
        is_last = (bhdr[0] & 0x80u) != 0u;
        const u8 block_type = as<u8>(bhdr[0] & 0x7Fu);
        if (block_type == 127u) [[unlikely]] {
            return ErrorCode::InvalidData;
        }
        const u32 block_size =
            (as<u32>(bhdr[1]) << 16) | (as<u32>(bhdr[2]) << 8) | as<u32>(bhdr[3]);
        pos += 4ULL;
        if (as<u64>(block_size) > file_len - pos) [[unlikely]] {
            return ErrorCode::EndOfFile;
        }

        if (block_type == 0u) {
            if (block_size < 34u) [[unlikely]] {
                return ErrorCode::InvalidData;
            }
            u8 si[34]{};
            const Error serr = reader.read_exact(pos, MutArrayRef<u8>(si, sizeof(si)));
            if (serr.is_err()) [[unlikely]] {
                return serr;
            }
            flac_detail::FlacBitReader br(si, sizeof(si));
            out.min_block_size = br.read_bits(16u);
            out.max_block_size = br.read_bits(16u);
            out.min_frame_size = br.read_bits(24u);
            out.max_frame_size = br.read_bits(24u);
            sample_rate = br.read_bits(20u);
            channels = br.read_bits(3u) + 1u;
            bits_per_sample = br.read_bits(5u) + 1u;
            total_frames = br.read_bits64(36u);
            has_streaminfo = true;
        } else if (block_type == 3u && block_size >= 18u) {
            constexpr u32 kMaxSeekTableBytes = 4u * 1024u * 1024u;
            if (block_size <= kMaxSeekTableBytes) {
                const ArrayRef<u8> view = reader.contiguous_view();
                if (!view.empty()) {
                    flac_detail::parse_seektable_bytes(view.data() + as<usize>(pos), as<usize>(block_size),
                                                       out.seek_points);
                } else {
                    Array<u8> st_buf(as<usize>(block_size), u8{0}, scratch.allocator());
                    if (reader.read_exact(pos, st_buf.as_mut_ref()).is_ok()) {
                        flac_detail::parse_seektable_bytes(st_buf.data(), st_buf.size(), out.seek_points);
                    }
                }
            }
        } else if (opts.read_metadata && block_type == 4u && block_size >= 8u) {
            constexpr u32 kMaxVorbisCommentBytes = 4u * 1024u * 1024u;
            if (block_size <= kMaxVorbisCommentBytes) {
                const ArrayRef<u8> view = reader.contiguous_view();
                if (!view.empty()) {
                    flac_detail::parse_vorbis_comment_bytes(view.data() + as<usize>(pos), as<usize>(block_size),
                                                            out.info.metadata, dst_alloc);
                } else {
                    Array<u8> vc_buf(as<usize>(block_size), u8{0}, scratch.allocator());
                    if (reader.read_exact(pos, vc_buf.as_mut_ref()).is_ok()) {
                        flac_detail::parse_vorbis_comment_bytes(vc_buf.data(), vc_buf.size(), out.info.metadata,
                                                                dst_alloc);
                    }
                }
            }
        }

        pos += as<u64>(block_size);
    }

    if (!has_streaminfo || sample_rate == 0u || channels == 0u || channels > 8u || bits_per_sample < 4u ||
        bits_per_sample > 32u) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    out.audio_offset = pos;
    out.native_sample_type = flac_detail::flac_native_sample_type(bits_per_sample);

    out.info.format = AudioFormat::Flac;
    out.info.compression_method = String("FLAC Lossless", dst_alloc);
    out.info.channels = channels;
    out.info.sample_rate = as<f64>(sample_rate);
    out.info.bits_per_sample = as<u16>(bits_per_sample);
    out.info.total_frames = total_frames;
    out.info.duration_sec = as<f64>(total_frames) / out.info.sample_rate;
    if (out.info.duration_sec > 0.0 && file_len > 0ULL) {
        out.info.bit_rate_kbps =
            audio_detail::safe_f64_to_u32((as<f64>(file_len) * 8.0) / (out.info.duration_sec * 1000.0));
    }
    return out;
}

Result<AudioDecodeInfo> decode_flac_into(const ByteReader& reader, const FlacHeader& hdr,
                                         const AudioDecodeOptions& opts, AudioOutputAllocFn alloc_out,
                                         Allocator* alloc) {
    if (opts.end_frame != Limits<u64>::kMax && opts.end_frame < opts.start_frame) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (hdr.info.format != AudioFormat::Flac || hdr.info.channels == 0u || hdr.info.channels > 8u ||
        !(hdr.info.sample_rate > 0.0) || hdr.info.bits_per_sample < 4u || hdr.info.bits_per_sample > 32u) [[unlikely]] {
        return ErrorCode::InvalidData;
    }

    const u16 num_channels = as<u16>(hdr.info.channels);
    const u32 bits_per_sample = hdr.info.bits_per_sample;
    const u64 total_expected = hdr.info.total_frames;
    const u64 file_len = reader.size();

    if (total_expected > 0ULL && hdr.audio_offset >= file_len) [[unlikely]] {
        return ErrorCode::EndOfFile;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    ArenaTemp scratch = get_scratch(dst_alloc);

    // Choose nearest SEEKTABLE point <= start_frame when seeking into the stream.
    u64 start_byte_off = hdr.audio_offset;
    u64 stream_cursor = 0ULL;
    if (opts.start_frame > 0ULL && !hdr.seek_points.empty()) {
        for (usize i = 0; i < hdr.seek_points.size(); ++i) {
            const FlacSeekPoint& sp = hdr.seek_points[i];
            if (sp.sample_number <= opts.start_frame && sp.stream_offset < file_len - hdr.audio_offset) {
                if (sp.sample_number >= stream_cursor) {
                    stream_cursor = sp.sample_number;
                    start_byte_off = hdr.audio_offset + sp.stream_offset;
                }
            }
        }
    }

    Array<i32> channel_buffers[8];
    ArenaArray<i64> subframe_buffers[8];
    const usize init_block = (hdr.max_block_size > 0u && hdr.max_block_size <= 65536u) ? hdr.max_block_size : 4096u;
    for (u16 ch = 0; ch < num_channels; ++ch) {
        channel_buffers[ch] = Array<i32>(scratch.allocator());
        subframe_buffers[ch] = ArenaArray<i64>(scratch.arena(), init_block);
    }

    flac_detail::FlacBitReader br(reader, start_byte_off, scratch.allocator());

    while (!br.eof()) {
        u32 sync = br.read_bits(14u);
        if (br.overrun()) {
            if (br.io_error()) [[unlikely]] return ErrorCode::IoError;
            if (stream_cursor == 0ULL && total_expected > 0ULL) [[unlikely]] {
                return ErrorCode::EndOfFile;
            }
            break;
        }
        if (sync != 0x3FFEu) {
            while (!br.eof() && sync != 0x3FFEu) {
                sync = ((sync << 1) | br.read_bits(1u)) & 0x3FFFu;
            }
            if (sync != 0x3FFEu) {
                if (br.io_error()) [[unlikely]] return ErrorCode::IoError;
                if (stream_cursor == 0ULL && total_expected > 0ULL) [[unlikely]] {
                    return ErrorCode::InvalidData;
                }
                break;
            }
        }

        const u64 sync_start_bits = br.bits_consumed() - 14ULL;
        if ((sync_start_bits & 7ULL) != 0ULL) [[unlikely]] {
            return ErrorCode::InvalidData;
        }

        const u32 reserved1 = br.read_bits(1u);
        const u32 blocking_strategy = br.read_bits(1u);
        if (br.overrun()) [[unlikely]] {
            return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
        }

        const u8 sync_b0 = as<u8>(sync >> 6);
        const u8 sync_b1 = as<u8>(((sync & 0x3Fu) << 2) | (reserved1 << 1) | blocking_strategy);
        br.begin_frame_crc(sync_b0, sync_b1);

        const u32 block_size_code = br.read_bits(4u);
        const u32 sample_rate_code = br.read_bits(4u);
        const u32 chan_assign = br.read_bits(4u);
        const u32 sample_size_code = br.read_bits(3u);
        const u32 reserved2 = br.read_bits(1u);

        if (br.overrun()) [[unlikely]] {
            return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
        }
        if (reserved1 != 0u || reserved2 != 0u || block_size_code == 0u || sample_rate_code == 15u ||
            sample_size_code == 3u || chan_assign > 10u) [[unlikely]] {
            return ErrorCode::InvalidData;
        }

        u32 frame_bps = bits_per_sample;
        switch (sample_size_code) {
            case 1u: frame_bps = 8u; break;
            case 2u: frame_bps = 12u; break;
            case 4u: frame_bps = 16u; break;
            case 5u: frame_bps = 20u; break;
            case 6u: frame_bps = 24u; break;
            case 7u: frame_bps = 32u; break;
            default: break;
        }

        const u32 frame_channels = (chan_assign <= 7u) ? (chan_assign + 1u) : 2u;
        if (frame_channels != hdr.info.channels) [[unlikely]] {
            return ErrorCode::InvalidData;
        }

        (void)br.read_utf8_coded();

        u32 block_size = 0u;
        if (block_size_code == 1u) {
            block_size = 192u;
        } else if (block_size_code >= 2u && block_size_code <= 5u) {
            block_size = 576u << (block_size_code - 2u);
        } else if (block_size_code == 6u) {
            block_size = br.read_bits(8u) + 1u;
        } else if (block_size_code == 7u) {
            block_size = br.read_bits(16u) + 1u;
        } else {
            block_size = 256u << (block_size_code - 8u);
        }

        if (sample_rate_code == 12u) {
            (void)br.read_bits(8u);
        } else if (sample_rate_code == 13u || sample_rate_code == 14u) {
            (void)br.read_bits(16u);
        }

        const u8 calc_crc8 = br.crc8();
        const u32 hdr_crc = br.read_bits(8u); // Header CRC-8 (RFC 9639 poly 0x07), folded into running CRC-16
        if (br.overrun()) [[unlikely]] {
            return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
        }
        if (as<u8>(hdr_crc) != calc_crc8) [[unlikely]] {
            return ErrorCode::InvalidData;
        }
        if (block_size == 0u || block_size > 65536u) [[unlikely]] {
            return ErrorCode::InvalidData;
        }

        for (u16 ch = 0; ch < num_channels; ++ch) {
            subframe_buffers[ch].resize(block_size);
            i64* samples = subframe_buffers[ch].data();
            mem_zero(samples, as<usize>(block_size) * sizeof(i64));

            const u32 zero_bit = br.read_bits(1u);
            const u32 subframe_type = br.read_bits(6u);
            const u32 wasted_flag = br.read_bits(1u);
            if (br.overrun()) [[unlikely]] {
                return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
            }
            if (zero_bit != 0u) [[unlikely]] {
                return ErrorCode::InvalidData;
            }

            u32 wasted_bits = 0u;
            if (wasted_flag != 0u) {
                wasted_bits = br.read_unary() + 1u;
                if (br.overrun()) [[unlikely]] {
                    return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
                }
            }

            u32 subframe_bps = frame_bps;
            if ((chan_assign == 8u && ch == 1u) || (chan_assign == 9u && ch == 0u) ||
                (chan_assign == 10u && ch == 1u)) {
                ++subframe_bps;
            }
            if (wasted_bits >= subframe_bps) [[unlikely]] {
                return ErrorCode::InvalidData;
            }
            subframe_bps -= wasted_bits;

            if (subframe_type == 0u) {
                const i64 val = br.read_signed_bits(subframe_bps);
                if (br.overrun()) [[unlikely]] {
                    return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
                }
                for (u32 i = 0; i < block_size; ++i) {
                    samples[i] = val;
                }
            } else if (subframe_type == 1u) {
                for (u32 i = 0; i < block_size; ++i) {
                    samples[i] = br.read_signed_bits(subframe_bps);
                }
                if (br.overrun()) [[unlikely]] {
                    return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
                }
            } else if ((subframe_type & 0x38u) == 0x08u) {
                const u32 order = subframe_type & 0x07u;
                if (order > 4u || order > block_size) [[unlikely]] {
                    return ErrorCode::InvalidData;
                }
                for (u32 i = 0; i < order; ++i) {
                    samples[i] = br.read_signed_bits(subframe_bps);
                }
                if (br.overrun()) [[unlikely]] {
                    return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
                }
                const ErrorCode res_ec = flac_detail::decode_rice_residual(br, order, block_size, samples);
                if (res_ec != ErrorCode::Ok) [[unlikely]] {
                    return res_ec;
                }
                for (u32 i = order; i < block_size; ++i) {
                    u64 pred = 0ULL;
                    if (order == 1u) {
                        pred = as<u64>(samples[i - 1]);
                    } else if (order == 2u) {
                        pred = 2ULL * as<u64>(samples[i - 1]) - as<u64>(samples[i - 2]);
                    } else if (order == 3u) {
                        pred = 3ULL * as<u64>(samples[i - 1]) - 3ULL * as<u64>(samples[i - 2]) +
                               as<u64>(samples[i - 3]);
                    } else if (order == 4u) {
                        pred = 4ULL * as<u64>(samples[i - 1]) - 6ULL * as<u64>(samples[i - 2]) +
                               4ULL * as<u64>(samples[i - 3]) - as<u64>(samples[i - 4]);
                    }
                    samples[i] = as<i64>(as<u64>(samples[i]) + pred);
                }
            } else if (subframe_type >= 0x20u) {
                const u32 order = (subframe_type & 0x1Fu) + 1u;
                if (order > block_size) [[unlikely]] {
                    return ErrorCode::InvalidData;
                }
                for (u32 i = 0; i < order; ++i) {
                    samples[i] = br.read_signed_bits(subframe_bps);
                }
                const u32 qlp_prec_raw = br.read_bits(4u);
                if (qlp_prec_raw == 0x0Fu) [[unlikely]] {
                    return ErrorCode::InvalidData;
                }
                const u32 qlp_precision = qlp_prec_raw + 1u;
                const i32 qlp_shift = as<i32>(br.read_signed_bits(5u));
                if (qlp_shift < 0) [[unlikely]] {
                    return ErrorCode::InvalidData;
                }
                i64 qlp_coeffs[32]{};
                for (u32 i = 0; i < order; ++i) {
                    qlp_coeffs[i] = br.read_signed_bits(qlp_precision);
                }
                if (br.overrun()) [[unlikely]] {
                    return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
                }
                const ErrorCode res_ec = flac_detail::decode_rice_residual(br, order, block_size, samples);
                if (res_ec != ErrorCode::Ok) [[unlikely]] {
                    return res_ec;
                }
                for (u32 i = order; i < block_size; ++i) {
                    u64 sum_u = 0ULL;
                    for (u32 j = 0; j < order; ++j) {
                        sum_u += as<u64>(qlp_coeffs[j]) * as<u64>(samples[i - 1u - j]);
                    }
                    const i64 shifted = as<i64>(sum_u) >> qlp_shift;
                    samples[i] = as<i64>(as<u64>(samples[i]) + as<u64>(shifted));
                }
            } else {
                return ErrorCode::InvalidData;
            }

            if (wasted_bits > 0u) {
                for (u32 i = 0; i < block_size; ++i) {
                    samples[i] = as<i64>(as<u64>(samples[i]) << wasted_bits);
                }
            }
        }

        br.align_to_byte();
        const u16 calc_crc16 = br.crc16();
        br.end_frame_crc();
        const u32 footer_crc = br.read_bits(16u); // Frame footer CRC-16 (RFC 9639 poly 0x8005)
        if (br.overrun()) [[unlikely]] {
            return br.io_error() ? ErrorCode::IoError : ErrorCode::EndOfFile;
        }
        if (as<u16>(footer_crc) != calc_crc16) [[unlikely]] {
            return ErrorCode::InvalidData;
        }

        if (num_channels == 2u) {
            i64* l = subframe_buffers[0].data();
            i64* r = subframe_buffers[1].data();
            if (chan_assign == 8u) {
                for (u32 i = 0; i < block_size; ++i) {
                    r[i] = as<i64>(as<u64>(l[i]) - as<u64>(r[i]));
                }
            } else if (chan_assign == 9u) {
                for (u32 i = 0; i < block_size; ++i) {
                    l[i] = as<i64>(as<u64>(r[i]) + as<u64>(l[i]));
                }
            } else if (chan_assign == 10u) {
                for (u32 i = 0; i < block_size; ++i) {
                    const i64 side = r[i];
                    const u64 mid_u = (as<u64>(l[i]) << 1) | as<u64>(side & 1LL);
                    l[i] = as<i64>(mid_u + as<u64>(side)) >> 1;
                    r[i] = as<i64>(mid_u - as<u64>(side)) >> 1;
                }
            }
        }

        u64 valid_in_block = block_size;
        if (total_expected > 0ULL && stream_cursor + valid_in_block > total_expected) {
            valid_in_block = total_expected - stream_cursor;
        }

        const u64 block_start = stream_cursor;
        const u64 block_end = stream_cursor + valid_in_block;
        const u64 win_lo = keel::max(block_start, opts.start_frame);
        const u64 win_hi = keel::min(block_end, opts.end_frame);
        if (win_hi > win_lo) {
            const u64 add_count = win_hi - win_lo;
            if (opts.max_frames > 0ULL &&
                as<u64>(channel_buffers[0].size()) + add_count > opts.max_frames) [[unlikely]] {
                return ErrorCode::OutOfRange;
            }
            const usize local_off = as<usize>(win_lo - block_start);
            const usize local_cnt = as<usize>(add_count);
            for (u16 ch = 0; ch < num_channels; ++ch) {
                const i64* src = subframe_buffers[ch].data() + local_off;
                channel_buffers[ch].reserve(channel_buffers[ch].size() + local_cnt);
                for (usize k = 0; k < local_cnt; ++k) {
                    channel_buffers[ch].push_back(as<i32>(src[k]));
                }
            }
        }

        stream_cursor = block_end;
        if (total_expected > 0ULL && stream_cursor >= total_expected) {
            break;
        }
        if (total_expected > 0ULL && opts.end_frame != Limits<u64>::kMax && stream_cursor >= opts.end_frame) {
            stream_cursor = total_expected;
            break;
        }
    }

    const u64 available_frames = stream_cursor;
    const u64 out_frames = as<u64>(channel_buffers[0].size());
    if (opts.max_frames > 0ULL && out_frames > opts.max_frames) [[unlikely]] {
        return ErrorCode::OutOfRange;
    }

    const SampleFormat out_type =
        opts.native_sample_type ? flac_detail::flac_native_sample_type(bits_per_sample) : SampleFormat::F64;

    AudioDecodeInfo dec(dst_alloc);
    dec.sample_rate = hdr.info.sample_rate;
    dec.bits_per_sample = as<u16>(bits_per_sample);
    dec.channels = num_channels;
    dec.frames = out_frames;
    dec.total_source_frames = available_frames;
    dec.sample_type = out_type;
    dec.layout = opts.layout;
    if (opts.read_metadata) {
        dec.metadata = hdr.info.metadata.clone(dst_alloc);
    }

    if (out_frames == 0ULL) {
        return dec;
    }

    KEEL_TRY_ASSIGN(MutArrayRef<u8> out_bytes,
                    audio_detail::request_output_buffer(alloc_out, out_frames, num_channels, out_type));

    const usize nf = as<usize>(out_frames);
    if (!opts.native_sample_type) {
        const f64 scale = 1.0 / as<f64>(u64{1} << (bits_per_sample - 1u));
        f64* dst = reinterpret_cast<f64*>(out_bytes.data());
        if (opts.layout == ChannelLayout::Planar) {
            for (u16 ch = 0; ch < num_channels; ++ch) {
                const i32* src = channel_buffers[ch].data();
                f64* d = dst + as<usize>(ch) * nf;
                for (usize t = 0; t < nf; ++t) {
                    d[t] = as<f64>(src[t]) * scale;
                }
            }
        } else {
            for (usize t = 0; t < nf; ++t) {
                for (u16 ch = 0; ch < num_channels; ++ch) {
                    dst[t * as<usize>(num_channels) + as<usize>(ch)] = as<f64>(channel_buffers[ch][t]) * scale;
                }
            }
        }
    } else if (out_type == SampleFormat::I8) {
        i8* dst = reinterpret_cast<i8*>(out_bytes.data());
        for (u16 ch = 0; ch < num_channels; ++ch) {
            const i32* src = channel_buffers[ch].data();
            for (u64 t = 0; t < out_frames; ++t) {
                dst[audio_detail::sample_index(t, ch, out_frames, num_channels, opts.layout)] =
                    as<i8>(src[as<usize>(t)]);
            }
        }
    } else if (out_type == SampleFormat::I16) {
        i16* dst = reinterpret_cast<i16*>(out_bytes.data());
        for (u16 ch = 0; ch < num_channels; ++ch) {
            const i32* src = channel_buffers[ch].data();
            for (u64 t = 0; t < out_frames; ++t) {
                dst[audio_detail::sample_index(t, ch, out_frames, num_channels, opts.layout)] =
                    as<i16>(src[as<usize>(t)]);
            }
        }
    } else {
        i32* dst = reinterpret_cast<i32*>(out_bytes.data());
        for (u16 ch = 0; ch < num_channels; ++ch) {
            const i32* src = channel_buffers[ch].data();
            for (u64 t = 0; t < out_frames; ++t) {
                dst[audio_detail::sample_index(t, ch, out_frames, num_channels, opts.layout)] =
                    src[as<usize>(t)];
            }
        }
    }

    return dec;
}

Result<AudioBuffer> decode_flac(const ByteReader& reader, const FlacHeader& hdr, const AudioDecodeOptions& opts,
                                Allocator* alloc) {
    return audio_detail::decode_to_buffer(alloc, [&](AudioOutputAllocFn alloc_out) {
        return decode_flac_into(reader, hdr, opts, alloc_out, alloc);
    });
}

Result<AudioBuffer> decode_flac(const ByteReader& reader, const AudioDecodeOptions& opts, Allocator* alloc) {
    ArenaTemp scratch = get_scratch(alloc);
    KEEL_TRY_ASSIGN(FlacHeader hdr, read_flac_header(reader, AudioHeaderOptions{opts.read_metadata}, scratch.allocator()));
    return decode_flac(reader, hdr, opts, alloc);
}

} // namespace keel::audiofile
