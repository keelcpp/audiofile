#include "audio_internal.h"

#include "keel/arena.h"
#include "keel/exception.h"

namespace keel::audiofile {

namespace {
namespace flac_enc_detail {

inline constexpr u32 kFlacDefaultBlockSize = 4096u;
inline constexpr u32 kFlacMaxChannels = 8u;
inline constexpr u32 kFlacMaxLpcOrder = 12u;
inline constexpr u32 kFlacQlpPrecision = 12u;

// ============================================================================
// 1. RFC 1321 MD5 (for STREAMINFO 128-bit unencoded signed LE PCM signature)
// ============================================================================

inline constexpr u32 kMd5K[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};

inline constexpr i32 kMd5Shift[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

class Md5Hasher {
public:
    constexpr Md5Hasher() noexcept = default;

    void update(const u8* data, usize len) noexcept {
        if (len == 0u) return;
        usize offset = 0u;
        const usize buffered = as<usize>(m_total_bytes & 63ULL);
        m_total_bytes += as<u64>(len);

        if (buffered > 0u) {
            const usize need = 64u - buffered;
            if (len < need) {
                mem_copy(m_buf + buffered, data, len);
                return;
            }
            mem_copy(m_buf + buffered, data, need);
            process_block(m_buf);
            offset += need;
        }

        while (offset + 64u <= len) {
            process_block(data + offset);
            offset += 64u;
        }

        if (offset < len) {
            mem_copy(m_buf, data + offset, len - offset);
        }
    }

    void finalize(u8 digest[16]) noexcept {
        if (m_total_bytes == 0ULL) {
            mem_zero(digest, 16u);
            return;
        }
        const u64 bit_len = m_total_bytes * 8ULL;
        const usize rem = as<usize>(m_total_bytes & 63ULL);

        u8 pad[128]{};
        pad[0] = 0x80u;
        const usize pad_len = (rem < 56u) ? (56u - rem) : (120u - rem);
        audio_detail::put_u64_le(pad + pad_len, bit_len);
        update(pad, pad_len + 8u);

        audio_detail::put_u32_le(digest + 0u, m_state[0]);
        audio_detail::put_u32_le(digest + 4u, m_state[1]);
        audio_detail::put_u32_le(digest + 8u, m_state[2]);
        audio_detail::put_u32_le(digest + 12u, m_state[3]);
    }

private:
    void process_block(const u8 block[64]) noexcept {
        u32 m[16];
        for (usize i = 0u; i < 16u; ++i) {
            m[i] = audio_detail::read_u32_le(block + i * 4u);
        }

        u32 a = m_state[0];
        u32 b = m_state[1];
        u32 c = m_state[2];
        u32 d = m_state[3];

        for (u32 i = 0u; i < 64u; ++i) {
            u32 f = 0u;
            u32 g = 0u;
            if (i < 16u) {
                f = (b & c) | ((~b) & d);
                g = i;
            } else if (i < 32u) {
                f = (d & b) | ((~d) & c);
                g = (5u * i + 1u) & 15u;
            } else if (i < 48u) {
                f = b ^ c ^ d;
                g = (3u * i + 5u) & 15u;
            } else {
                f = c ^ (b | (~d));
                g = (7u * i) & 15u;
            }
            const u32 tmp = d;
            d = c;
            c = b;
            b = b + rotl(a + f + kMd5K[i] + m[g], kMd5Shift[i]);
            a = tmp;
        }

        m_state[0] += a;
        m_state[1] += b;
        m_state[2] += c;
        m_state[3] += d;
    }

    u32 m_state[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
    u64 m_total_bytes = 0ULL;
    u8 m_buf[64]{};
};

// ============================================================================
// 2. CRC-8 (0x07) & CRC-16 (0x8005) Lookup Tables & Bitstream Writers
// ============================================================================

[[nodiscard]] constexpr u8 flac_crc8_step(u8 crc, u8 byte) noexcept {
    crc = as<u8>(crc ^ byte);
    for (i32 b = 0; b < 8; ++b) {
        crc = ((crc & 0x80u) != 0u) ? as<u8>((crc << 1) ^ 0x07u) : as<u8>(crc << 1);
    }
    return crc;
}

[[nodiscard]] constexpr u16 flac_crc16_step(u16 crc, u8 byte) noexcept {
    crc = as<u16>(crc ^ (as<u16>(byte) << 8));
    for (i32 b = 0; b < 8; ++b) {
        crc = ((crc & 0x8000u) != 0u) ? as<u16>((crc << 1) ^ 0x8005u) : as<u16>(crc << 1);
    }
    return crc;
}

struct FlacEncCrcTables {
    u8 crc8[256]{};
    u16 crc16[256]{};

    constexpr FlacEncCrcTables() noexcept {
        for (u32 i = 0u; i < 256u; ++i) {
            crc8[i] = flac_crc8_step(0u, as<u8>(i));
            crc16[i] = flac_crc16_step(0u, as<u8>(i));
        }
    }
};

constexpr FlacEncCrcTables kEncCrcTables{};

[[nodiscard]] inline u8 compute_crc8(const u8* data, usize len) noexcept {
    u8 crc = 0u;
    for (usize i = 0u; i < len; ++i) {
        crc = kEncCrcTables.crc8[crc ^ data[i]];
    }
    return crc;
}

[[nodiscard]] inline u16 compute_crc16(const u8* data, usize len) noexcept {
    u16 crc = 0u;
    for (usize i = 0u; i < len; ++i) {
        crc = as<u16>((crc << 8) ^ kEncCrcTables.crc16[((crc >> 8) ^ data[i]) & 0xFFu]);
    }
    return crc;
}

// Non-byte-aligned MSB-first bit buffer for encoded subframes and frames
class BitBuffer {
public:
    explicit BitBuffer(Allocator* alloc = nullptr) noexcept : m_bytes(alloc) {}

    void clear() noexcept {
        m_bytes.clear();
        m_acc = 0ULL;
        m_acc_bits = 0u;
    }

    void reserve_bytes(usize cap) { m_bytes.reserve(cap); }

    void write_bits(u64 val, u32 n) {
        if (n == 0u) return;
        KEEL_ASSERT(n <= 56u);
        const u64 masked = val & low_bits_mask<u64>(n);
        m_acc = (m_acc << n) | masked;
        m_acc_bits += n;
        flush_bytes();
    }

    void write_signed_bits(i64 val, u32 n) {
        if (n == 0u) return;
        if (n > 56u) {
            const u32 hi_bits = n - 32u;
            const u64 u = as<u64>(val);
            write_bits(u >> 32, hi_bits);
            write_bits(u & 0xFFFFFFFFULL, 32u);
            return;
        }
        write_bits(as<u64>(val), n);
    }

    void write_unary_zeros_one(u64 zeros) {
        while (zeros >= 32ULL) {
            write_bits(0ULL, 32u);
            zeros -= 32ULL;
        }
        if (zeros > 0ULL) {
            write_bits(0ULL, as<u32>(zeros));
        }
        write_bits(1ULL, 1u);
    }

    void write_rice_folded(u64 uval, u32 k) {
        const u64 q = uval >> k;
        if (q + 1ULL + as<u64>(k) <= 56ULL) {
            const u64 code = (u64{1} << k) | (uval & low_bits_mask<u64>(k));
            write_bits(code, as<u32>(q) + 1u + k);
        } else {
            write_unary_zeros_one(q);
            if (k > 0u) {
                write_bits(uval & low_bits_mask<u64>(k), k);
            }
        }
    }

    void write_utf8_u64(u64 v) {
        if (v < 0x80ULL) {
            write_bits(v, 8u);
        } else if (v < 0x800ULL) {
            write_bits(0xC0ULL | (v >> 6), 8u);
            write_bits(0x80ULL | (v & 0x3FULL), 8u);
        } else if (v < 0x10000ULL) {
            write_bits(0xE0ULL | (v >> 12), 8u);
            write_bits(0x80ULL | ((v >> 6) & 0x3FULL), 8u);
            write_bits(0x80ULL | (v & 0x3FULL), 8u);
        } else if (v < 0x200000ULL) {
            write_bits(0xF0ULL | (v >> 18), 8u);
            write_bits(0x80ULL | ((v >> 12) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 6) & 0x3FULL), 8u);
            write_bits(0x80ULL | (v & 0x3FULL), 8u);
        } else if (v < 0x4000000ULL) {
            write_bits(0xF8ULL | (v >> 24), 8u);
            write_bits(0x80ULL | ((v >> 18) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 12) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 6) & 0x3FULL), 8u);
            write_bits(0x80ULL | (v & 0x3FULL), 8u);
        } else if (v < 0x80000000ULL) {
            write_bits(0xFCULL | (v >> 30), 8u);
            write_bits(0x80ULL | ((v >> 24) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 18) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 12) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 6) & 0x3FULL), 8u);
            write_bits(0x80ULL | (v & 0x3FULL), 8u);
        } else {
            write_bits(0xFEULL, 8u);
            write_bits(0x80ULL | ((v >> 30) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 24) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 18) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 12) & 0x3FULL), 8u);
            write_bits(0x80ULL | ((v >> 6) & 0x3FULL), 8u);
            write_bits(0x80ULL | (v & 0x3FULL), 8u);
        }
    }

    void append_bits(const BitBuffer& other) {
        const u8* src = other.m_bytes.data();
        const usize nbytes = other.m_bytes.size();
        if (m_acc_bits == 0u) {
            if (nbytes > 0u) {
                m_bytes.append(ArrayRef<u8>(src, nbytes));
            }
        } else {
            usize i = 0u;
            for (; i + 4u <= nbytes; i += 4u) {
                const u64 word = as<u64>(audio_detail::read_u32_be(src + i));
                write_bits(word, 32u);
            }
            for (; i < nbytes; ++i) {
                write_bits(src[i], 8u);
            }
        }
        if (other.m_acc_bits > 0u) {
            write_bits(other.m_acc, other.m_acc_bits);
        }
    }

    void align_to_byte() {
        if (m_acc_bits > 0u) {
            KEEL_ASSERT(m_acc_bits < 8u);
            write_bits(0ULL, 8u - m_acc_bits);
        }
    }

    [[nodiscard]] usize total_bits() const noexcept {
        return m_bytes.size() * 8u + as<usize>(m_acc_bits);
    }

    [[nodiscard]] ArrayRef<u8> bytes() const noexcept { return m_bytes.as_ref(); }

private:
    void flush_bytes() {
        while (m_acc_bits >= 8u) {
            m_acc_bits -= 8u;
            m_bytes.push_back(as<u8>((m_acc >> m_acc_bits) & 0xFFULL));
        }
        if (m_acc_bits == 0u) {
            m_acc = 0ULL;
        } else {
            m_acc &= low_bits_mask<u64>(m_acc_bits);
        }
    }

    Array<u8> m_bytes;
    u64 m_acc = 0ULL;
    u32 m_acc_bits = 0u;
};

// ============================================================================
// 3. Rice Residual Partition Optimizer & LPC / Fixed Subframe Selection
// ============================================================================

[[nodiscard]] constexpr u64 fold_signed_residual(i64 r) noexcept {
    return (r >= 0) ? (as<u64>(r) << 1) : ((as<u64>(-(r + 1)) << 1) | 1ULL);
}

[[nodiscard]] constexpr u32 signed_bits_needed(i64 r) noexcept {
    if (r == 0) return 0u;
    const u64 mag = (r >= 0) ? as<u64>(r) : as<u64>(-(r + 1));
    return as<u32>(bit_width(mag)) + 1u;
}

struct RicePlan {
    u64 payload_bits = Limits<u64>::kMax;
    u32 coding_method = 0u;
    u32 partition_order = 0u;
    u8 params[16]{};     // Rice k, or 0xFF for escape
    u8 esc_widths[16]{}; // Signed bit width when params[p] == 0xFF
};

[[nodiscard]] RicePlan find_best_rice_plan(const i64* residuals, u32 order, u32 block_size, u32 max_p_order,
                                           u64* scratch_folded) noexcept {
    RicePlan best{};
    if (block_size <= order) return best;

    u32 max_signed_bits = 0u;
    for (u32 i = order; i < block_size; ++i) {
        const i64 r = residuals[i];
        scratch_folded[i] = fold_signed_residual(r);
        const u32 sb = signed_bits_needed(r);
        if (sb > max_signed_bits) max_signed_bits = sb;
    }
    if (max_signed_bits > 31u) {
        return best; // Cannot use 5-bit escape fallback safely
    }

    for (u32 p_order = 0u; p_order <= max_p_order; ++p_order) {
        const u32 num_parts = 1u << p_order;
        if ((block_size & (num_parts - 1u)) != 0u) break;
        const u32 part_samples = block_size >> p_order;
        if (part_samples <= order) break;

        u8 cand_k4[16]{};
        u8 cand_esc4[16]{};
        u64 bits_m0 = 6ULL; // 2-bit coding_method + 4-bit partition_order

        u8 cand_k5[16]{};
        u8 cand_esc5[16]{};
        u64 bits_m1 = 6ULL;
        bool need_m1 = false;

        for (u32 p = 0u; p < num_parts; ++p) {
            const u32 p_start = (p == 0u) ? order : (p * part_samples);
            const u32 p_end = (p + 1u) * part_samples;
            const u32 p_len = p_end - p_start;

            u64 sum_u = 0ULL;
            u32 p_esc_bits = 0u;
            for (u32 i = p_start; i < p_end; ++i) {
                sum_u += scratch_folded[i];
                const u32 sb = signed_bits_needed(residuals[i]);
                if (sb > p_esc_bits) p_esc_bits = sb;
            }

            const u64 mean_u = sum_u / as<u64>(p_len);
            const u32 k_est = (mean_u > 0ULL) ? as<u32>(keel::max<i32>(0, bit_width(mean_u) - 1)) : 0u;
            const u32 k_lo = (k_est > 1u) ? (k_est - 1u) : 0u;
            const u32 k_hi = keel::min<u32>(30u, k_est + 2u);

            // Evaluate 4-bit RICE (k in 0..14, escape = 15)
            u64 best_p0 = 4ULL + 5ULL + as<u64>(p_len) * as<u64>(p_esc_bits);
            u8 best_k0 = 0xFFu;
            if (k_lo <= 14u) {
                const u32 hi0 = keel::min<u32>(14u, k_hi);
                for (u32 k = k_lo; k <= hi0; ++k) {
                    u64 q_sum = 0ULL;
                    bool ok = true;
                    for (u32 i = p_start; i < p_end; ++i) {
                        const u64 q = scratch_folded[i] >> k;
                        if (q > 16384ULL) {
                            ok = false;
                            break;
                        }
                        q_sum += q;
                    }
                    if (ok) {
                        const u64 cost = 4ULL + as<u64>(p_len) * as<u64>(1u + k) + q_sum;
                        if (cost < best_p0) {
                            best_p0 = cost;
                            best_k0 = as<u8>(k);
                        }
                    }
                }
            }
            cand_k4[p] = best_k0;
            cand_esc4[p] = as<u8>(p_esc_bits);
            bits_m0 += best_p0;

            // Evaluate 5-bit RICE2 (k in 0..30, escape = 31)
            u64 best_p1 = 5ULL + 5ULL + as<u64>(p_len) * as<u64>(p_esc_bits);
            u8 best_k1 = 0xFFu;
            for (u32 k = k_lo; k <= k_hi; ++k) {
                u64 q_sum = 0ULL;
                bool ok = true;
                for (u32 i = p_start; i < p_end; ++i) {
                    const u64 q = scratch_folded[i] >> k;
                    if (q > 16384ULL) {
                        ok = false;
                        break;
                    }
                    q_sum += q;
                }
                if (ok) {
                    const u64 cost = 5ULL + as<u64>(p_len) * as<u64>(1u + k) + q_sum;
                    if (cost < best_p1) {
                        best_p1 = cost;
                        best_k1 = as<u8>(k);
                    }
                }
            }
            if (best_k1 != 0xFFu && best_k1 >= 15u) {
                need_m1 = true;
            }
            cand_k5[p] = best_k1;
            cand_esc5[p] = as<u8>(p_esc_bits);
            bits_m1 += best_p1;
        }

        if (bits_m0 < best.payload_bits) {
            best.payload_bits = bits_m0;
            best.coding_method = 0u;
            best.partition_order = p_order;
            mem_copy(best.params, cand_k4, num_parts);
            mem_copy(best.esc_widths, cand_esc4, num_parts);
        }
        if (need_m1 && bits_m1 < best.payload_bits) {
            best.payload_bits = bits_m1;
            best.coding_method = 1u;
            best.partition_order = p_order;
            mem_copy(best.params, cand_k5, num_parts);
            mem_copy(best.esc_widths, cand_esc5, num_parts);
        }
    }

    return best;
}

void write_rice_residual(BitBuffer& out, const RicePlan& plan, const i64* residuals, u32 order, u32 block_size) {
    out.write_bits(plan.coding_method, 2u);
    out.write_bits(plan.partition_order, 4u);

    const u32 num_parts = 1u << plan.partition_order;
    const u32 part_samples = block_size >> plan.partition_order;
    const u32 param_bits = (plan.coding_method == 0u) ? 4u : 5u;
    const u32 esc_code = (plan.coding_method == 0u) ? 0x0Fu : 0x1Fu;

    for (u32 p = 0u; p < num_parts; ++p) {
        const u32 p_start = (p == 0u) ? order : (p * part_samples);
        const u32 p_end = (p + 1u) * part_samples;
        const u8 k = plan.params[p];
        if (k == 0xFFu) {
            const u32 ew = plan.esc_widths[p];
            out.write_bits(esc_code, param_bits);
            out.write_bits(ew, 5u);
            if (ew > 0u) {
                for (u32 i = p_start; i < p_end; ++i) {
                    out.write_signed_bits(residuals[i], ew);
                }
            }
        } else {
            out.write_bits(k, param_bits);
            for (u32 i = p_start; i < p_end; ++i) {
                out.write_rice_folded(fold_signed_residual(residuals[i]), k);
            }
        }
    }
}

struct LpcCandidate {
    u32 order = 0u;
    i32 qlp_shift = 0;
    i64 coeffs[kFlacMaxLpcOrder]{};
    bool valid = false;
};

[[nodiscard]] usize compute_lpc_candidates(const i64* s, u32 n, u32 max_order, u8 comp_level, f64* windowed,
                                           LpcCandidate out_cands[2]) noexcept {
    if (max_order == 0u || n <= max_order + 4u) return 0u;

    // Hann window + autocorrelation R[0..max_order]
    const f64 inv_nm1 = 1.0 / as<f64>(n - 1u);
    for (u32 i = 0u; i < n; ++i) {
        const f64 w = 0.5 - 0.5 * keel::cos(kTau * as<f64>(i) * inv_nm1);
        windowed[i] = as<f64>(s[i]) * w;
    }

    f64 autocorr[kFlacMaxLpcOrder + 1u]{};
    for (u32 lag = 0u; lag <= max_order; ++lag) {
        f64 sum = 0.0;
        const usize count = as<usize>(n - lag);
        const f64* a = windowed + lag;
        const f64* b = windowed;
        usize i = 0u;
        for (; i + 4u <= count; i += 4u) {
            sum += a[i + 0u] * b[i + 0u] + a[i + 1u] * b[i + 1u] + a[i + 2u] * b[i + 2u] + a[i + 3u] * b[i + 3u];
        }
        for (; i < count; ++i) {
            sum += a[i] * b[i];
        }
        autocorr[lag] = sum;
    }

    if (!(autocorr[0] > 1e-6)) {
        return 0u;
    }

    // Levinson-Durbin recursion for orders 1..max_order
    f64 lpc_mat[kFlacMaxLpcOrder + 1u][kFlacMaxLpcOrder]{};
    f64 lpc_err[kFlacMaxLpcOrder + 1u]{};
    lpc_err[0] = autocorr[0];
    u32 highest_valid = 0u;

    for (u32 m = 1u; m <= max_order; ++m) {
        f64 num = autocorr[m];
        for (u32 j = 1u; j < m; ++j) {
            num -= lpc_mat[m - 1u][j - 1u] * autocorr[m - j];
        }
        const f64 k_m = num / lpc_err[m - 1u];
        if (!keel::is_finite(k_m) || keel::abs(k_m) >= 0.999999) {
            break;
        }
        lpc_mat[m][m - 1u] = k_m;
        for (u32 j = 1u; j < m; ++j) {
            lpc_mat[m][j - 1u] = lpc_mat[m - 1u][j - 1u] - k_m * lpc_mat[m - 1u][m - 1u - j];
        }
        const f64 next_err = lpc_err[m - 1u] * (1.0 - k_m * k_m);
        if (!(next_err > 1e-12)) {
            break;
        }
        lpc_err[m] = next_err;
        highest_valid = m;
    }

    if (highest_valid == 0u) return 0u;

    // Pick best order via minimum MDL-penalized error (plus highest_valid when comp_level >= 6)
    u32 best_order = highest_valid;
    f64 best_score = Limits<f64>::infinity();
    for (u32 m = 1u; m <= highest_valid; ++m) {
        const f64 mdl_bits = 0.5 * as<f64>(n) * keel::log2(lpc_err[m] / autocorr[0] + 1e-18) +
                             as<f64>(m) * as<f64>(kFlacQlpPrecision + 16u);
        if (mdl_bits < best_score) {
            best_score = mdl_bits;
            best_order = m;
        }
    }

    auto quantize_order = [&](u32 ord, LpcCandidate& cand) {
        cand = LpcCandidate{};
        f64 max_abs = 0.0;
        for (u32 j = 0u; j < ord; ++j) {
            const f64 a = keel::abs(lpc_mat[ord][j]);
            if (a > max_abs) max_abs = a;
        }
        if (!(max_abs > 1e-6) || max_abs > 2047.0) return;

        // Choose largest non-negative 5-bit signed shift (0..15) without 12-bit signed saturation
        i32 shift = 15;
        while (shift > 0 && max_abs * as<f64>(u32{1} << as<u32>(shift)) > 2047.0) {
            --shift;
        }

        const f64 scale = as<f64>(u32{1} << as<u32>(shift));
        f64 err = 0.0;
        bool non_zero = false;
        for (u32 j = 0u; j < ord; ++j) {
            err += lpc_mat[ord][j] * scale;
            i64 q = keel::round_i64(err);
            if (q < -2048) q = -2048;
            if (q > 2047) q = 2047;
            err -= as<f64>(q);
            cand.coeffs[j] = q;
            if (q != 0) non_zero = true;
        }
        if (!non_zero) return;

        cand.order = ord;
        cand.qlp_shift = shift;
        cand.valid = true;
    };

    usize count = 0u;
    quantize_order(best_order, out_cands[0]);
    if (out_cands[0].valid) {
        ++count;
    }
    if (comp_level >= 6u && highest_valid != best_order) {
        quantize_order(highest_valid, out_cands[count]);
        if (out_cands[count].valid) {
            ++count;
        }
    }
    return count;
}

struct SubframeScratch {
    i64 shifted[kFlacDefaultBlockSize]{};
    i64 fixed_res[5][kFlacDefaultBlockSize]{};
    i64 lpc_res[2][kFlacDefaultBlockSize]{};
    u64 folded[kFlacDefaultBlockSize]{};
    f64 windowed[kFlacDefaultBlockSize]{};
};

void encode_subframe_optimal(const i64* raw_samples, u32 n, u32 subframe_bps, u8 comp_level, SubframeScratch& sc,
                             BitBuffer& out) {
    out.clear();

    // 1. Check Constant subframe & wasted LSBs
    const i64 s0 = raw_samples[0];
    bool all_equal = true;
    u64 or_all = as<u64>(s0);
    for (u32 i = 1u; i < n; ++i) {
        if (raw_samples[i] != s0) {
            all_equal = false;
        }
        or_all |= as<u64>(raw_samples[i]);
    }

    if (all_equal) {
        out.write_bits(0ULL, 1u); // zero pad bit
        out.write_bits(0ULL, 6u); // Constant subframe (000000)
        out.write_bits(0ULL, 1u); // no wasted bits
        out.write_signed_bits(s0, subframe_bps);
        return;
    }

    u32 wasted = 0u;
    if (or_all != 0ULL && (or_all & 1ULL) == 0ULL && subframe_bps > 2u) {
        const u32 tz = as<u32>(countr_zero(or_all));
        wasted = keel::min<u32>(tz, subframe_bps - 2u);
    }

    const u32 eff_bps = subframe_bps - wasted;
    const i64* s = raw_samples;
    if (wasted > 0u) {
        for (u32 i = 0u; i < n; ++i) {
            sc.shifted[i] = raw_samples[i] >> wasted;
        }
        s = sc.shifted;
    }

    const u32 header_bits = 8u + ((wasted > 0u) ? wasted : 0u);
    const u64 verbatim_total_bits = as<u64>(header_bits) + as<u64>(n) * as<u64>(eff_bps);

    const u32 max_fixed = (comp_level == 0u) ? 2u : 4u;
    const u32 max_p_order = (comp_level == 0u) ? 2u : ((comp_level <= 4u) ? 3u : 4u);
    const u32 max_lpc = (comp_level <= 2u) ? 0u : ((comp_level <= 4u) ? 6u : ((comp_level == 5u) ? 8u : 12u));

    enum class BestKind : u8 { Verbatim = 0, Fixed, Lpc };
    BestKind best_kind = BestKind::Verbatim;
    u64 best_bits = verbatim_total_bits;
    u32 best_fixed_order = 0u;
    usize best_lpc_idx = 0u;
    RicePlan best_rice{};

    // 2. Evaluate Fixed predictors (orders 0..max_fixed)
    const u32 eff_max_fixed = (n > 1u) ? keel::min<u32>(max_fixed, n - 1u) : 0u;
    if (n > 1u) {
        for (u32 i = 0u; i < n; ++i) {
            sc.fixed_res[0][i] = s[i];
        }
        for (u32 ord = 1u; ord <= eff_max_fixed; ++ord) {
            const i64* prev = sc.fixed_res[ord - 1u];
            i64* cur = sc.fixed_res[ord];
            for (u32 i = ord; i < n; ++i) {
                cur[i] = prev[i] - prev[i - 1u];
            }
        }
        for (u32 ord = 0u; ord <= eff_max_fixed; ++ord) {
            const RicePlan rp = find_best_rice_plan(sc.fixed_res[ord], ord, n, max_p_order, sc.folded);
            if (rp.payload_bits < Limits<u64>::kMax) {
                const u64 cand_bits =
                    as<u64>(header_bits) + as<u64>(ord) * as<u64>(eff_bps) + rp.payload_bits;
                if (cand_bits < best_bits) {
                    best_bits = cand_bits;
                    best_kind = BestKind::Fixed;
                    best_fixed_order = ord;
                    best_rice = rp;
                }
            }
        }
    }

    // 3. Evaluate Fixed-Point LPC predictors via Autocorrelation + Levinson-Durbin
    LpcCandidate lpc_cands[2]{};
    const usize num_lpc = compute_lpc_candidates(s, n, max_lpc, comp_level, sc.windowed, lpc_cands);
    for (usize c = 0u; c < num_lpc; ++c) {
        const LpcCandidate& lc = lpc_cands[c];
        const u32 ord = lc.order;
        i64* r_out = sc.lpc_res[c];
        bool overflow = false;
        for (u32 i = ord; i < n; ++i) {
            i64 acc = 0;
            for (u32 j = 0u; j < ord; ++j) {
                acc += lc.coeffs[j] * s[i - 1u - j];
            }
            const i64 pred = acc >> lc.qlp_shift;
            const i64 r = s[i] - pred;
            if (r < -1073741824LL || r > 1073741823LL) {
                overflow = true;
                break;
            }
            r_out[i] = r;
        }
        if (overflow) continue;

        const RicePlan rp = find_best_rice_plan(r_out, ord, n, max_p_order, sc.folded);
        if (rp.payload_bits < Limits<u64>::kMax) {
            const u64 lpc_hdr = 4ULL + 5ULL + as<u64>(ord) * as<u64>(kFlacQlpPrecision);
            const u64 cand_bits =
                as<u64>(header_bits) + as<u64>(ord) * as<u64>(eff_bps) + lpc_hdr + rp.payload_bits;
            if (cand_bits < best_bits) {
                best_bits = cand_bits;
                best_kind = BestKind::Lpc;
                best_lpc_idx = c;
                best_rice = rp;
            }
        }
    }

    // 4. Emit winning subframe representation
    auto write_subframe_hdr = [&](u32 sf_type) {
        out.write_bits(0ULL, 1u);
        out.write_bits(sf_type, 6u);
        if (wasted > 0u) {
            out.write_bits(1ULL, 1u);
            out.write_unary_zeros_one(wasted - 1u);
        } else {
            out.write_bits(0ULL, 1u);
        }
    };

    if (best_kind == BestKind::Fixed) {
        write_subframe_hdr(0x08u | best_fixed_order);
        for (u32 i = 0u; i < best_fixed_order; ++i) {
            out.write_signed_bits(s[i], eff_bps);
        }
        write_rice_residual(out, best_rice, sc.fixed_res[best_fixed_order], best_fixed_order, n);
    } else if (best_kind == BestKind::Lpc) {
        const LpcCandidate& lc = lpc_cands[best_lpc_idx];
        write_subframe_hdr(0x20u | (lc.order - 1u));
        for (u32 i = 0u; i < lc.order; ++i) {
            out.write_signed_bits(s[i], eff_bps);
        }
        out.write_bits(kFlacQlpPrecision - 1u, 4u);
        out.write_signed_bits(lc.qlp_shift, 5u);
        for (u32 j = 0u; j < lc.order; ++j) {
            out.write_signed_bits(lc.coeffs[j], kFlacQlpPrecision);
        }
        write_rice_residual(out, best_rice, sc.lpc_res[best_lpc_idx], lc.order, n);
    } else {
        // Verbatim fallback (if wasted bits made it slightly larger than unshifted Verbatim, emit unshifted Verbatim)
        const u64 raw_verbatim_bits = 8ULL + as<u64>(n) * as<u64>(subframe_bps);
        if (wasted > 0u && raw_verbatim_bits <= verbatim_total_bits) {
            out.write_bits(0ULL, 1u);
            out.write_bits(1ULL, 6u);
            out.write_bits(0ULL, 1u);
            for (u32 i = 0u; i < n; ++i) {
                out.write_signed_bits(raw_samples[i], subframe_bps);
            }
        } else {
            write_subframe_hdr(1u);
            for (u32 i = 0u; i < n; ++i) {
                out.write_signed_bits(s[i], eff_bps);
            }
        }
    }
}

[[nodiscard]] u32 encode_block_size_code(u32 bs) noexcept {
    if (bs == 192u) return 1u;
    if (bs == 576u) return 2u;
    if (bs == 1152u) return 3u;
    if (bs == 2304u) return 4u;
    if (bs == 4608u) return 5u;
    if (bs == 256u) return 8u;
    if (bs == 512u) return 9u;
    if (bs == 1024u) return 10u;
    if (bs == 2048u) return 11u;
    if (bs == 4096u) return 12u;
    if (bs == 8192u) return 13u;
    if (bs == 16384u) return 14u;
    if (bs == 32768u) return 15u;
    return (bs <= 256u) ? 6u : 7u;
}

[[nodiscard]] u32 encode_sample_rate_code(u32 sr) noexcept {
    switch (sr) {
        case 88200u: return 1u;
        case 176400u: return 2u;
        case 192000u: return 3u;
        case 8000u: return 4u;
        case 16000u: return 5u;
        case 22050u: return 6u;
        case 24000u: return 7u;
        case 32000u: return 8u;
        case 44100u: return 9u;
        case 48000u: return 10u;
        case 96000u: return 11u;
        default: return 0u; // Read from STREAMINFO
    }
}

[[nodiscard]] u32 encode_bps_code(u16 bps) noexcept {
    if (bps == 8u) return 1u;
    if (bps == 16u) return 4u;
    if (bps == 24u) return 6u;
    return 0u;
}

void format_streaminfo_block(u8 out[34], u32 min_bs, u32 max_bs, u32 min_fs, u32 max_fs, u32 sr, u32 channels,
                             u16 bps, u64 total_frames, const u8 md5[16]) noexcept {
    audio_detail::put_u16_be(out + 0u, as<u16>(min_bs));
    audio_detail::put_u16_be(out + 2u, as<u16>(max_bs));

    out[4] = as<u8>((min_fs >> 16) & 0xFFu);
    out[5] = as<u8>((min_fs >> 8) & 0xFFu);
    out[6] = as<u8>(min_fs & 0xFFu);

    out[7] = as<u8>((max_fs >> 16) & 0xFFu);
    out[8] = as<u8>((max_fs >> 8) & 0xFFu);
    out[9] = as<u8>(max_fs & 0xFFu);

    const u64 clamped_frames = (total_frames > 0xFFFFFFFFFULL) ? 0ULL : total_frames;
    const u64 packed = (as<u64>(sr & 0xFFFFFu) << 44) | (as<u64>((channels - 1u) & 0x07u) << 41) |
                       (as<u64>((as<u32>(bps) - 1u) & 0x1Fu) << 36) | clamped_frames;
    audio_detail::put_u64_be(out + 10u, packed);
    mem_copy(out + 18u, md5, 16u);
}

} // namespace flac_enc_detail
} // namespace

namespace audio_detail {

struct FlacStreamEncoder {
    ByteWriter* writer = nullptr;
    Allocator* alloc = nullptr;
    u64 streaminfo_pos = 0ULL;
    u32 channels = 0u;
    u32 sample_rate = 0u;
    u16 bps = 16u;
    u8 comp_level = 5u;
    DitherMode dither = DitherMode::None;
    DitherRng dither_rng{};
    flac_enc_detail::Md5Hasher md5{};

    u64 total_frames = 0ULL;
    u64 frame_index = 0ULL;
    u32 min_frame_size = Limits<u32>::kMax;
    u32 max_frame_size = 0u;
    u32 staged_frames = 0u;
    bool finished = false;

    i64 ch_stage[flac_enc_detail::kFlacMaxChannels][flac_enc_detail::kFlacDefaultBlockSize]{};
    i64 stereo_mid[flac_enc_detail::kFlacDefaultBlockSize]{};
    i64 stereo_side[flac_enc_detail::kFlacDefaultBlockSize]{};
    flac_enc_detail::SubframeScratch sf_scratch{};
    flac_enc_detail::BitBuffer frame_buf;
    flac_enc_detail::BitBuffer sf_bufs[flac_enc_detail::kFlacMaxChannels];

    explicit FlacStreamEncoder(Allocator* a) noexcept : alloc(a), frame_buf(a) {
        for (u32 i = 0u; i < flac_enc_detail::kFlacMaxChannels; ++i) {
            sf_bufs[i] = flac_enc_detail::BitBuffer(a);
        }
    }

    [[nodiscard]] Error flush_block(u32 n) {
        if (n == 0u) return Error::ok();

        u32 chan_assign = channels - 1u;
        if (channels == 2u) {
            const i64* left = ch_stage[0];
            const i64* right = ch_stage[1];
            for (u32 i = 0u; i < n; ++i) {
                stereo_mid[i] = (left[i] + right[i]) >> 1;
                stereo_side[i] = left[i] - right[i];
            }

            // Encode the 4 distinct stereo candidate subframes: 0=Left, 1=Right, 2=Mid, 3=Side
            flac_enc_detail::encode_subframe_optimal(left, n, bps, comp_level, sf_scratch, sf_bufs[0]);
            flac_enc_detail::encode_subframe_optimal(right, n, bps, comp_level, sf_scratch, sf_bufs[1]);
            flac_enc_detail::encode_subframe_optimal(stereo_mid, n, bps, comp_level, sf_scratch, sf_bufs[2]);
            flac_enc_detail::encode_subframe_optimal(stereo_side, n, as<u32>(bps) + 1u, comp_level, sf_scratch,
                                                     sf_bufs[3]);

            const usize bits_indep = sf_bufs[0].total_bits() + sf_bufs[1].total_bits();
            const usize bits_ls = sf_bufs[0].total_bits() + sf_bufs[3].total_bits();
            const usize bits_sr = sf_bufs[3].total_bits() + sf_bufs[1].total_bits();
            const usize bits_ms = sf_bufs[2].total_bits() + sf_bufs[3].total_bits();

            usize best_stereo = bits_indep;
            chan_assign = 1u; // Independent (L, R)
            if (bits_ls < best_stereo) {
                best_stereo = bits_ls;
                chan_assign = 8u; // Left-Side (L, S)
            }
            if (bits_sr < best_stereo) {
                best_stereo = bits_sr;
                chan_assign = 9u; // Side-Right (S, R)
            }
            if (bits_ms <= best_stereo && bits_ms < bits_indep) {
                chan_assign = 10u; // Mid-Side (M, S)
            }
        } else {
            for (u32 ch = 0u; ch < channels; ++ch) {
                flac_enc_detail::encode_subframe_optimal(ch_stage[ch], n, bps, comp_level, sf_scratch, sf_bufs[ch]);
            }
        }

        // Assemble complete FLAC frame: header + CRC-8 + subframes + byte-align + CRC-16
        frame_buf.clear();
        const u32 bs_code = flac_enc_detail::encode_block_size_code(n);
        const u32 sr_code = flac_enc_detail::encode_sample_rate_code(sample_rate);
        const u32 bps_code = flac_enc_detail::encode_bps_code(bps);

        frame_buf.write_bits(0x3FFEu, 14u); // Sync code
        frame_buf.write_bits(0ULL, 1u);     // Reserved
        frame_buf.write_bits(0ULL, 1u);     // Fixed-blocksize strategy
        frame_buf.write_bits(bs_code, 4u);
        frame_buf.write_bits(sr_code, 4u);
        frame_buf.write_bits(chan_assign, 4u);
        frame_buf.write_bits(bps_code, 3u);
        frame_buf.write_bits(0ULL, 1u);     // Reserved
        frame_buf.write_utf8_u64(frame_index);

        if (bs_code == 6u) {
            frame_buf.write_bits(n - 1u, 8u);
        } else if (bs_code == 7u) {
            frame_buf.write_bits(n - 1u, 16u);
        }

        const u8 hdr_crc8 = flac_enc_detail::compute_crc8(frame_buf.bytes().data(), frame_buf.bytes().size());
        frame_buf.write_bits(hdr_crc8, 8u);

        if (channels == 2u) {
            if (chan_assign == 1u) {
                frame_buf.append_bits(sf_bufs[0]);
                frame_buf.append_bits(sf_bufs[1]);
            } else if (chan_assign == 8u) {
                frame_buf.append_bits(sf_bufs[0]);
                frame_buf.append_bits(sf_bufs[3]);
            } else if (chan_assign == 9u) {
                frame_buf.append_bits(sf_bufs[3]);
                frame_buf.append_bits(sf_bufs[1]);
            } else {
                frame_buf.append_bits(sf_bufs[2]);
                frame_buf.append_bits(sf_bufs[3]);
            }
        } else {
            for (u32 ch = 0u; ch < channels; ++ch) {
                frame_buf.append_bits(sf_bufs[ch]);
            }
        }

        frame_buf.align_to_byte();
        const u16 footer_crc16 = flac_enc_detail::compute_crc16(frame_buf.bytes().data(), frame_buf.bytes().size());
        frame_buf.write_bits(footer_crc16, 16u);

        const ArrayRef<u8> encoded_frame = frame_buf.bytes();
        const u32 fsize = (encoded_frame.size() > 0xFFFFFFu) ? 0xFFFFFFu : as<u32>(encoded_frame.size());
        if (fsize < min_frame_size) min_frame_size = fsize;
        if (fsize > max_frame_size) max_frame_size = fsize;

        ++frame_index;
        return writer->write(encoded_frame);
    }
};

Result<FlacStreamEncoder*> flac_stream_open(ByteWriter& writer, u32 channels, f64 sample_rate,
                                            const AudioEncodeOptions& opts, Allocator* alloc) {
    if (channels == 0u || channels > flac_enc_detail::kFlacMaxChannels) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (!keel::is_finite(sample_rate) || !(sample_rate >= 1.0)) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    const f64 sr_rounded = keel::round(sample_rate);
    if (!(sr_rounded >= 1.0 && sr_rounded <= 655350.0)) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (opts.float_samples || (opts.bits_per_sample != 8u && opts.bits_per_sample != 16u &&
                               opts.bits_per_sample != 24u)) [[unlikely]] {
        return ErrorCode::InvalidArgument;
    }
    if (!writer.supports_write_at()) [[unlikely]] {
        return ErrorCode::NotSupported;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();

    // Build optional VORBIS_COMMENT block upfront
    ArenaTemp scratch = get_scratch(dst_alloc);
    ArenaArray<u8> vc(scratch.arena());
    u32 num_comments = 0u;
    if (!opts.title.empty()) ++num_comments;
    if (!opts.artist.empty()) ++num_comments;
    if (!opts.comment.empty()) ++num_comments;

    if (num_comments > 0u) {
        const StringRef vendor = "keel::audiofile";
        write_u32_le(vc, as<u32>(vendor.size()));
        vc.append(ArrayRef<u8>(reinterpret_cast<const u8*>(vendor.data()), vendor.size()));
        write_u32_le(vc, num_comments);

        auto append_tag = [&](StringRef prefix, StringRef val) -> ErrorCode {
            if (val.empty()) return ErrorCode::Ok;
            const usize total_len = prefix.size() + val.size();
            if (total_len > 0xFFFFFFu) return ErrorCode::OutOfRange;
            write_u32_le(vc, as<u32>(total_len));
            vc.append(ArrayRef<u8>(reinterpret_cast<const u8*>(prefix.data()), prefix.size()));
            vc.append(ArrayRef<u8>(reinterpret_cast<const u8*>(val.data()), val.size()));
            return ErrorCode::Ok;
        };
        if (append_tag("TITLE=", opts.title) != ErrorCode::Ok ||
            append_tag("ARTIST=", opts.artist) != ErrorCode::Ok ||
            append_tag("COMMENT=", opts.comment) != ErrorCode::Ok || vc.size() > 0xFFFFFFu) [[unlikely]] {
            return ErrorCode::OutOfRange;
        }
    }

    // Write "fLaC" + STREAMINFO placeholder + optional VORBIS_COMMENT
    const u8 magic_and_si_hdr[8] = {
        'f', 'L', 'a', 'C',
        vc.empty() ? u8{0x80u} : u8{0x00u},
        0x00u, 0x00u, 34u,
    };
    KEEL_TRY(writer.write(ByteRef(magic_and_si_hdr, sizeof(magic_and_si_hdr))));

    const u64 si_pos = writer.position();
    u8 si_buf[34]{};
    u8 zero_md5[16]{};
    flac_enc_detail::format_streaminfo_block(si_buf, flac_enc_detail::kFlacDefaultBlockSize,
                                             flac_enc_detail::kFlacDefaultBlockSize, 0u, 0u, as<u32>(sr_rounded),
                                             channels, opts.bits_per_sample, 0ULL, zero_md5);
    KEEL_TRY(writer.write(ByteRef(si_buf, sizeof(si_buf))));

    if (!vc.empty()) {
        const usize vlen = vc.size();
        const u8 vc_hdr[4] = {
            0x84u,
            as<u8>((vlen >> 16) & 0xFFu),
            as<u8>((vlen >> 8) & 0xFFu),
            as<u8>(vlen & 0xFFu),
        };
        KEEL_TRY(writer.write(ByteRef(vc_hdr, sizeof(vc_hdr))));
        KEEL_TRY(writer.write(ByteRef(vc.data(), vlen)));
    }

    void* mem = dst_alloc->alloc_bytes(sizeof(FlacStreamEncoder), alignof(FlacStreamEncoder));
    auto* enc = ::new (mem) FlacStreamEncoder(dst_alloc);
    enc->writer = &writer;
    enc->streaminfo_pos = si_pos;
    enc->channels = channels;
    enc->sample_rate = as<u32>(sr_rounded);
    enc->bps = opts.bits_per_sample;
    enc->comp_level = (opts.flac_compression_level > 8u) ? 8u : opts.flac_compression_level;
    enc->dither = opts.dither;
    enc->dither_rng = DitherRng(opts.dither_seed);
    enc->frame_buf.reserve_bytes(flac_enc_detail::kFlacDefaultBlockSize * channels * 4u + 64u);
    return enc;
}

Error flac_stream_write(FlacStreamEncoder* enc, const AudioView& chunk) {
    if (!enc || enc->finished) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (chunk.frames == 0ULL) {
        return Error::ok();
    }
    if (chunk.channels != enc->channels) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize elem_size = sample_format_bytes(chunk.sample_type);
    if (elem_size == 0u) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 max_usize = as<u64>(Limits<usize>::kMax);
    if (chunk.frames > max_usize / as<u64>(chunk.channels)) [[unlikely]] {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const usize total_samples = as<usize>(chunk.frames) * as<usize>(chunk.channels);
    if (total_samples > Limits<usize>::kMax / elem_size || chunk.data.size() < total_samples * elem_size) [[unlikely]] {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const bool src_is_float = (chunk.sample_type == SampleFormat::F32 || chunk.sample_type == SampleFormat::F64);
    const DitherMode eff_dither = src_is_float ? enc->dither : DitherMode::None;
    const u16 bps = enc->bps;
    const u32 nch = enc->channels;
    const usize bytes_per_sample = as<usize>(bps / 8u);

    u8 md5_chunk[16384];
    usize md5_pos = 0u;

    u64 f_cursor = 0ULL;
    while (f_cursor < chunk.frames) {
        const u32 space = flac_enc_detail::kFlacDefaultBlockSize - enc->staged_frames;
        const u64 rem = chunk.frames - f_cursor;
        const u32 take = (rem < as<u64>(space)) ? as<u32>(rem) : space;
        const u32 dst_base = enc->staged_frames;

        for (u32 t = 0u; t < take; ++t) {
            const u64 src_frame = f_cursor + as<u64>(t);
            for (u32 ch = 0u; ch < nch; ++ch) {
                const usize idx = sample_index(src_frame, ch, chunk.frames, nch, chunk.layout);
                const f64 d = (eff_dither != DitherMode::None) ? enc->dither_rng.next(eff_dither) : 0.0;
                i32 val = 0;
                if (bps == 8u) {
                    val = as<i32>(view_sample_i8_pcm(chunk, idx, d));
                    md5_chunk[md5_pos++] = as<u8>(val & 0xFF);
                } else if (bps == 16u) {
                    val = as<i32>(view_sample_i16_pcm(chunk, idx, d));
                    put_u16_le(md5_chunk + md5_pos, as<u16>(val));
                    md5_pos += 2u;
                } else {
                    val = view_sample_i24_pcm(chunk, idx, d);
                    put_i24_le(md5_chunk + md5_pos, val);
                    md5_pos += 3u;
                }
                enc->ch_stage[ch][dst_base + t] = as<i64>(val);

                if (md5_pos + bytes_per_sample > sizeof(md5_chunk)) {
                    enc->md5.update(md5_chunk, md5_pos);
                    md5_pos = 0u;
                }
            }
        }

        if (md5_pos > 0u) {
            enc->md5.update(md5_chunk, md5_pos);
            md5_pos = 0u;
        }

        enc->staged_frames += take;
        enc->total_frames += as<u64>(take);
        f_cursor += as<u64>(take);

        if (enc->staged_frames == flac_enc_detail::kFlacDefaultBlockSize) {
            KEEL_TRY(enc->flush_block(flac_enc_detail::kFlacDefaultBlockSize));
            enc->staged_frames = 0u;
        }
    }

    return Error::ok();
}

Error flac_stream_finish(FlacStreamEncoder* enc) noexcept {
    if (!enc || enc->finished) {
        return Error::ok();
    }
    enc->finished = true;

#if KEEL_HAS_EXCEPTIONS
    try {
#endif
        if (enc->staged_frames > 0u) {
            KEEL_TRY(enc->flush_block(enc->staged_frames));
            enc->staged_frames = 0u;
        }

        u8 md5_digest[16]{};
        enc->md5.finalize(md5_digest);

        const u32 min_fs = (enc->frame_index > 0ULL) ? enc->min_frame_size : 0u;
        const u32 max_fs = (enc->frame_index > 0ULL) ? enc->max_frame_size : 0u;

        u8 si_buf[34]{};
        flac_enc_detail::format_streaminfo_block(si_buf, flac_enc_detail::kFlacDefaultBlockSize,
                                                 flac_enc_detail::kFlacDefaultBlockSize, min_fs, max_fs,
                                                 enc->sample_rate, enc->channels, enc->bps, enc->total_frames,
                                                 md5_digest);
        return enc->writer->write_at(enc->streaminfo_pos, ByteRef(si_buf, sizeof(si_buf)));
#if KEEL_HAS_EXCEPTIONS
    } catch (const Exception& ex) {
        return ex.error();
    } catch (...) {
        return Error{ErrorCode::IoError, 0};
    }
#endif
}

void flac_stream_destroy(FlacStreamEncoder* enc, Allocator* alloc) noexcept {
    if (!enc) return;
    Allocator* a = alloc ? alloc : enc->alloc;
    enc->~FlacStreamEncoder();
    a->free_bytes(enc, sizeof(FlacStreamEncoder), alignof(FlacStreamEncoder));
}

} // namespace audio_detail

Result<Array<u8>> encode_flac(const AudioView& view, const AudioEncodeOptions& opts, Allocator* alloc) {
    const ErrorCode v_ec = audio_detail::validate_encode_view(view);
    if (v_ec != ErrorCode::Ok) [[unlikely]] {
        return v_ec;
    }

    Allocator* dst_alloc = alloc ? alloc : default_allocator();
    const usize approx_cap =
        as<usize>(keel::min<u64>(view.frames * as<u64>(view.channels) * 2ULL + 256ULL, 16ULL * 1024ULL * 1024ULL));
    Array<u8> out = Array<u8>::with_capacity(approx_cap, dst_alloc);
    MemoryWriter mw(out);

    ArenaTemp scratch = get_scratch(dst_alloc);
    KEEL_TRY_ASSIGN(audio_detail::FlacStreamEncoder * enc,
                    audio_detail::flac_stream_open(mw, view.channels, view.sample_rate, opts, scratch.allocator()));

    const Error werr = audio_detail::flac_stream_write(enc, view);
    if (werr.is_err()) [[unlikely]] {
        audio_detail::flac_stream_destroy(enc, scratch.allocator());
        return werr;
    }
    const Error ferr = audio_detail::flac_stream_finish(enc);
    audio_detail::flac_stream_destroy(enc, scratch.allocator());
    if (ferr.is_err()) [[unlikely]] {
        return ferr;
    }
    return out;
}

} // namespace keel::audiofile
