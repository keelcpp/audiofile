#include "keel/audiofile.h"
#include "keel/midi.h"

#include "keel/arena.h"
#include "keel/bits.h"
#include "keel/format.h"
#include "keel/fs.h"
#include "keel/math.h"
#include "keel/memory.h"
#include "keel/static_array.h"

using namespace keel;
using namespace keel::audiofile;

namespace {

i32 g_tests_passed = 0;
i32 g_tests_failed = 0;

#define TEST_CHECK(cond)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            keel::eprintln("FAIL: {} ({}:{})", #cond, __FILE__, __LINE__);                                             \
            ++g_tests_failed;                                                                                          \
        } else {                                                                                                       \
            ++g_tests_passed;                                                                                          \
        }                                                                                                              \
    } while (0)

[[nodiscard]] bool near_f64(f64 a, f64 b, f64 tol) noexcept { return keel::abs(a - b) <= tol; }
[[nodiscard]] bool near_f32(f32 a, f32 b, f32 tol) noexcept { return keel::abs(a - b) <= tol; }

// Non-contiguous streaming ByteReader that counts every byte and read call (guarantees no hidden full-file reads).
class CountingByteReader final : public ByteReader {
public:
    explicit CountingByteReader(ArrayRef<u8> bytes) noexcept : m_bytes(bytes) {}

    [[nodiscard]] u64 size() const noexcept override { return keel::as<u64>(m_bytes.size()); }

    [[nodiscard]] Result<usize> read_at(u64 offset, MutArrayRef<u8> buf) const noexcept override {
        ++m_read_calls;
        if (buf.empty() || offset >= keel::as<u64>(m_bytes.size())) return usize{0};
        const usize off = keel::as<usize>(offset);
        const usize avail = m_bytes.size() - off;
        const usize n = (buf.size() < avail) ? buf.size() : avail;
        keel::mem_copy(buf.data(), m_bytes.data() + off, n);
        m_bytes_read += keel::as<u64>(n);
        return n;
    }

    // Intentionally returns empty contiguous_view() to exercise real streaming paths.
    void reset_counts() noexcept {
        m_bytes_read = 0ULL;
        m_read_calls = 0ULL;
    }
    [[nodiscard]] u64 bytes_read() const noexcept { return m_bytes_read; }
    [[nodiscard]] u64 read_calls() const noexcept { return m_read_calls; }

private:
    ArrayRef<u8> m_bytes{};
    mutable u64 m_bytes_read = 0ULL;
    mutable u64 m_read_calls = 0ULL;
};

// Helper MSB-first bitstream writer for constructing valid synthetic FLAC frames
class FlacBitWriter {
public:
    void write_bits(u64 val, u32 n) {
        for (i32 i = keel::as<i32>(n) - 1; i >= 0; --i) {
            m_bit_buf = keel::as<u8>((m_bit_buf << 1) | keel::as<u8>((val >> i) & 1ULL));
            if (++m_bit_count == 8u) {
                m_data.push_back(m_bit_buf);
                m_bit_buf = 0;
                m_bit_count = 0;
            }
        }
    }

    void write_signed_bits(i64 val, u32 n) {
        const u64 mask = (n >= 64u) ? Limits<u64>::kMax : ((u64{1} << n) - 1ULL);
        write_bits(keel::as<u64>(val) & mask, n);
    }

    void write_unary(u32 zeros) {
        for (u32 i = 0; i < zeros; ++i) {
            write_bits(0, 1);
        }
        write_bits(1, 1);
    }

    void write_rice_signed(i64 val, u32 k) {
        const u64 uval =
            (val >= 0) ? (keel::as<u64>(val) << 1) : ((keel::as<u64>(-val - 1) << 1) | 1ULL);
        const u32 msbs = keel::as<u32>(uval >> k);
        write_unary(msbs);
        if (k > 0u) {
            write_bits(uval & ((u64{1} << k) - 1ULL), k);
        }
    }

    void write_utf8_u32(u32 val) {
        if (val < 0x80u) {
            write_bits(val, 8);
        } else if (val < 0x800u) {
            write_bits(0xC0u | (val >> 6), 8);
            write_bits(0x80u | (val & 0x3Fu), 8);
        } else {
            write_bits(0xE0u | (val >> 12), 8);
            write_bits(0x80u | ((val >> 6) & 0x3Fu), 8);
            write_bits(0x80u | (val & 0x3Fu), 8);
        }
    }

    void write_bytes(const void* ptr, usize len) {
        align_to_byte();
        m_data.append(ArrayRef<u8>(static_cast<const u8*>(ptr), len));
    }

    void write_u32_le_bytes(u32 v) {
        align_to_byte();
        m_data.push_back(keel::as<u8>(v & 0xFFu));
        m_data.push_back(keel::as<u8>((v >> 8) & 0xFFu));
        m_data.push_back(keel::as<u8>((v >> 16) & 0xFFu));
        m_data.push_back(keel::as<u8>((v >> 24) & 0xFFu));
    }

    void align_to_byte() {
        if (m_bit_count > 0u) {
            write_bits(0, 8u - m_bit_count);
        }
    }

    [[nodiscard]] usize byte_offset() const noexcept { return m_data.size(); }

    void write_crc8_from(usize start_byte) {
        align_to_byte();
        u8 crc = 0;
        for (usize i = start_byte; i < m_data.size(); ++i) {
            crc = keel::as<u8>(crc ^ m_data[i]);
            for (i32 b = 0; b < 8; ++b) {
                crc = ((crc & 0x80u) != 0u) ? keel::as<u8>((crc << 1) ^ 0x07u) : keel::as<u8>(crc << 1);
            }
        }
        write_bits(crc, 8);
    }

    void write_crc16_from(usize start_byte) {
        align_to_byte();
        u16 crc = 0;
        for (usize i = start_byte; i < m_data.size(); ++i) {
            crc = keel::as<u16>(crc ^ (keel::as<u16>(m_data[i]) << 8));
            for (i32 b = 0; b < 8; ++b) {
                crc = ((crc & 0x8000u) != 0u) ? keel::as<u16>((crc << 1) ^ 0x8005u) : keel::as<u16>(crc << 1);
            }
        }
        write_bits(crc, 16);
    }

    [[nodiscard]] Array<u8> finish() {
        align_to_byte();
        return keel::move(m_data);
    }

private:
    Array<u8> m_data;
    u8 m_bit_buf = 0;
    u32 m_bit_count = 0;
};

void write_flac_stream_header(FlacBitWriter& bw, u32 block_size, u32 sample_rate, u32 channels, u32 bps,
                              u64 total_frames, bool has_vorbis_comment = false) {
    bw.write_bytes("fLaC", 4);

    // STREAMINFO block (type 0, length 34)
    bw.write_bits(has_vorbis_comment ? 0x00u : 0x80u, 8);
    bw.write_bits(34u, 24);
    bw.write_bits(block_size, 16);
    bw.write_bits(block_size, 16);
    bw.write_bits(0, 24);
    bw.write_bits(0, 24);
    bw.write_bits(sample_rate, 20);
    bw.write_bits(channels - 1u, 3);
    bw.write_bits(bps - 1u, 5);
    bw.write_bits(total_frames, 36);
    for (i32 i = 0; i < 16; ++i) {
        bw.write_bits(0, 8);
    }

    if (has_vorbis_comment) {
        const char* vendor = "keel-test";
        const char* c0 = "TITLE=Lossless Track";
        const char* c1 = "ARTIST=Keel Audio";
        const char* c2 = "COMMENT=Synthetic FLAC";
        const u32 vlen = keel::as<u32>(StringRef(vendor).size());
        const u32 l0 = keel::as<u32>(StringRef(c0).size());
        const u32 l1 = keel::as<u32>(StringRef(c1).size());
        const u32 l2 = keel::as<u32>(StringRef(c2).size());
        const u32 payload_len = 4u + vlen + 4u + (4u + l0) + (4u + l1) + (4u + l2);

        bw.write_bits(0x84u, 8); // is_last = 1, block_type = 4 (VORBIS_COMMENT)
        bw.write_bits(payload_len, 24);
        bw.write_u32_le_bytes(vlen);
        bw.write_bytes(vendor, vlen);
        bw.write_u32_le_bytes(3u);
        bw.write_u32_le_bytes(l0);
        bw.write_bytes(c0, l0);
        bw.write_u32_le_bytes(l1);
        bw.write_bytes(c1, l1);
        bw.write_u32_le_bytes(l2);
        bw.write_bytes(c2, l2);
    }
}

usize write_flac_frame_header(FlacBitWriter& bw, u32 frame_idx, u32 block_size, u32 chan_assign) {
    bw.align_to_byte();
    const usize frame_start = bw.byte_offset();
    bw.write_bits(0x3FFEu, 14);
    bw.write_bits(0, 1);           // reserved
    bw.write_bits(0, 1);           // fixed block size
    bw.write_bits(7, 4);           // 16-bit block_size - 1 at end of frame header
    bw.write_bits(0, 4);           // sample rate from STREAMINFO
    bw.write_bits(chan_assign, 4); // channel assignment
    bw.write_bits(0, 3);           // sample size from STREAMINFO
    bw.write_bits(0, 1);           // reserved
    bw.write_utf8_u32(frame_idx);
    bw.write_bits(block_size - 1u, 16);
    bw.write_crc8_from(frame_start);
    return frame_start;
}

// ============================================================================
// 1. Format Sniffing & Basic Utilities
// ============================================================================
void test_sniffing_and_helpers() {
    TEST_CHECK(sample_format_bytes(SampleFormat::U8) == 1);
    TEST_CHECK(sample_format_bytes(SampleFormat::I8) == 1);
    TEST_CHECK(sample_format_bytes(SampleFormat::I16) == 2);
    TEST_CHECK(sample_format_bytes(SampleFormat::I32) == 4);
    TEST_CHECK(sample_format_bytes(SampleFormat::F32) == 4);
    TEST_CHECK(sample_format_bytes(SampleFormat::F64) == 8);

    TEST_CHECK(keel::as<u8>(AudioFormat::Unknown) == 0u);
    TEST_CHECK(keel::as<u8>(AudioFormat::Wav) == 1u);
    TEST_CHECK(keel::as<u8>(AudioFormat::Flac) == 2u);
    TEST_CHECK(keel::as<u8>(AudioFormat::Mp3) == 3u);
    TEST_CHECK(keel::as<u8>(AudioFormat::Aiff) == 4u);
    TEST_CHECK(keel::as<u8>(AudioFormat::Au) == 5u);
    TEST_CHECK(keel::as<u8>(AudioFormat::Midi) == 6u);

    TEST_CHECK(audio_format_name(AudioFormat::Wav) == "wav");
    TEST_CHECK(audio_format_name(AudioFormat::Flac) == "flac");
    TEST_CHECK(audio_format_name(AudioFormat::Mp3) == "mp3");
    TEST_CHECK(audio_format_name(AudioFormat::Aiff) == "aiff");
    TEST_CHECK(audio_format_name(AudioFormat::Au) == "au");
    TEST_CHECK(audio_format_name(AudioFormat::Midi) == "midi");
    TEST_CHECK(audio_format_name(AudioFormat::W64) == "w64");
    TEST_CHECK(audio_format_name(AudioFormat::Rf64) == "rf64");
    TEST_CHECK(audio_format_name(AudioFormat::Bw64) == "bw64");
    TEST_CHECK(audio_format_name(AudioFormat::Caf) == "caf");
    TEST_CHECK(audio_format_name(AudioFormat::RawPcm) == "raw_pcm");
    TEST_CHECK(audio_format_name(AudioFormat::Unknown) == "unknown");

    MemoryReader empty{};
    TEST_CHECK(!is_wav(empty));
    TEST_CHECK(!is_rf64(empty));
    TEST_CHECK(!is_bw64(empty));
    TEST_CHECK(!is_w64(empty));
    TEST_CHECK(!is_caf(empty));
    TEST_CHECK(!is_flac(empty));
    TEST_CHECK(!is_mp3(empty));
    TEST_CHECK(!is_aiff(empty));
    TEST_CHECK(!is_au(empty));
    TEST_CHECK(!is_midi(empty));
    TEST_CHECK(sniff_audio_format(empty) == AudioFormat::Unknown);

    const u8 wav_hdr[] = {'R', 'I', 'F', 'F', 0x24, 0, 0, 0, 'W', 'A', 'V', 'E'};
    const u8 rf64_hdr[] = {'R', 'F', '6', '4', 0xFF, 0xFF, 0xFF, 0xFF, 'W', 'A', 'V', 'E'};
    const u8 bw64_hdr[] = {'B', 'W', '6', '4', 0xFF, 0xFF, 0xFF, 0xFF, 'W', 'A', 'V', 'E'};
    const u8 w64_hdr[] = {'r', 'i', 'f', 'f', 0x2E, 0x91, 0xCF, 0x11, 0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00};
    const u8 caf_hdr[] = {'c', 'a', 'f', 'f', 0x00, 0x01, 0x00, 0x00};
    const u8 flac_hdr[] = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};
    const u8 mp3_id3[] = {'I', 'D', '3', 3, 0, 0, 0, 0, 0, 0};
    const u8 mp3_sync[] = {0xFF, 0xFB, 0x90, 0x00};
    const u8 aiff_hdr[] = {'F', 'O', 'R', 'M', 0, 0, 0, 4, 'A', 'I', 'F', 'F'};
    const u8 aifc_hdr[] = {'F', 'O', 'R', 'M', 0, 0, 0, 4, 'A', 'I', 'F', 'C'};
    const u8 au_hdr[] = {'.', 's', 'n', 'd', 0, 0, 0, 24};
    const u8 midi_hdr[] = {'M', 'T', 'h', 'd', 0, 0, 0, 6};

    TEST_CHECK(is_rf64(rf64_hdr) && !is_rf64(wav_hdr));
    TEST_CHECK(is_bw64(bw64_hdr) && !is_bw64(wav_hdr));
    TEST_CHECK(is_w64(w64_hdr) && !is_w64(wav_hdr));
    TEST_CHECK(is_caf(caf_hdr) && !is_caf(wav_hdr));

    TEST_CHECK(sniff_audio_format(MemoryReader(wav_hdr)) == AudioFormat::Wav);
    TEST_CHECK(sniff_audio_format(MemoryReader(rf64_hdr)) == AudioFormat::Rf64);
    TEST_CHECK(sniff_audio_format(MemoryReader(bw64_hdr)) == AudioFormat::Bw64);
    TEST_CHECK(sniff_audio_format(MemoryReader(w64_hdr)) == AudioFormat::W64);
    TEST_CHECK(sniff_audio_format(MemoryReader(caf_hdr)) == AudioFormat::Caf);
    TEST_CHECK(sniff_audio_format(MemoryReader(flac_hdr)) == AudioFormat::Flac);
    TEST_CHECK(sniff_audio_format(MemoryReader(mp3_id3)) == AudioFormat::Mp3);
    TEST_CHECK(sniff_audio_format(MemoryReader(mp3_sync)) == AudioFormat::Mp3);
    TEST_CHECK(sniff_audio_format(MemoryReader(aiff_hdr)) == AudioFormat::Aiff);
    TEST_CHECK(sniff_audio_format(MemoryReader(aifc_hdr)) == AudioFormat::Aiff);
    TEST_CHECK(sniff_audio_format(MemoryReader(au_hdr)) == AudioFormat::Au);
    TEST_CHECK(sniff_audio_format(MemoryReader(midi_hdr)) == AudioFormat::Midi);
}

// ============================================================================
// 2. WAV Codec Tests
// ============================================================================
void test_wav_codec() {
    const u64 frames = 500;
    const f64 fs = 44100.0;

    // Planar stereo F64 input -> encode_wav -> read_audio_header -> decode_wav (Interleaved & Planar)
    Array<f64> planar_in(keel::as<usize>(frames * 2));
    for (u64 t = 0; t < frames; ++t) {
        planar_in[keel::as<usize>(0 * frames + t)] = 0.8 * keel::sin(2.0 * kPi * 440.0 * keel::as<f64>(t) / fs);
        planar_in[keel::as<usize>(1 * frames + t)] = -0.5 * keel::cos(2.0 * kPi * 880.0 * keel::as<f64>(t) / fs);
    }

    AudioView view_planar = AudioView::from_f64(planar_in, frames, 2, fs, ChannelLayout::Planar);
    auto wav16 = encode_wav(view_planar,
                            AudioEncodeOptions{
                                .bits_per_sample = 16,
                                .title = "Sine Wave",
                                .artist = "Keel DSP",
                                .comment = "LIST INFO Metadata",
                            });
    TEST_CHECK(wav16.is_ok());

    const MemoryReader wav16_r(*wav16);
    auto hdr = read_audio_header(wav16_r);
    TEST_CHECK(hdr.is_ok());
    TEST_CHECK(hdr->info.format == AudioFormat::Wav);
    TEST_CHECK(hdr->info.compression_method == "Uncompressed");
    TEST_CHECK(hdr->info.channels == 2);
    TEST_CHECK(hdr->info.sample_rate == 44100.0);
    TEST_CHECK(hdr->info.bits_per_sample == 16);
    TEST_CHECK(hdr->info.total_frames == frames);
    TEST_CHECK(near_f64(hdr->info.duration_sec, keel::as<f64>(frames) / fs, 1e-9));
    TEST_CHECK(hdr->info.metadata.title == "Sine Wave");
    TEST_CHECK(hdr->info.metadata.artist == "Keel DSP");
    TEST_CHECK(hdr->info.metadata.comment == "LIST INFO Metadata");
    TEST_CHECK(hdr->frame_stride == 4u && hdr->is_seekable);

    // Decode Interleaved normalized F64
    auto dec_inter = decode_wav(wav16_r, AudioDecodeOptions{.layout = ChannelLayout::Interleaved});
    TEST_CHECK(dec_inter.is_ok());
    TEST_CHECK(dec_inter->frames == frames && dec_inter->channels == 2);
    TEST_CHECK(dec_inter->sample_type == SampleFormat::F64);
    TEST_CHECK(dec_inter->metadata.title == "Sine Wave");
    ArrayRef<f64> s_inter = dec_inter->samples_f64();
    for (u64 t = 0; t < frames; ++t) {
        TEST_CHECK(near_f64(s_inter[keel::as<usize>(t * 2 + 0)], planar_in[keel::as<usize>(t)], 1e-4));
        TEST_CHECK(near_f64(s_inter[keel::as<usize>(t * 2 + 1)], planar_in[keel::as<usize>(frames + t)], 1e-4));
    }

    // Decode Planar normalized F64 + partial range [100, 200)
    auto dec_slice = decode_wav(wav16_r,
                                AudioDecodeOptions{
                                    .start_frame = 100,
                                    .end_frame = 200,
                                    .layout = ChannelLayout::Planar,
                                });
    TEST_CHECK(dec_slice.is_ok());
    TEST_CHECK(dec_slice->frames == 100 && dec_slice->total_source_frames == frames);
    ArrayRef<f64> s_slice = dec_slice->samples_f64();
    for (u64 t = 0; t < 100; ++t) {
        TEST_CHECK(near_f64(s_slice[keel::as<usize>(t)], planar_in[keel::as<usize>(100 + t)], 1e-4));
        TEST_CHECK(near_f64(s_slice[keel::as<usize>(100 + t)], planar_in[keel::as<usize>(frames + 100 + t)], 1e-4));
    }

    // All bit depths + native sample types (8-bit U8, 16-bit I16, 24-bit I32, 32-bit I32, 32-bit F32, 64-bit F64)
    const u64 n = 127; // odd frame count to test RIFF chunk word-alignment padding
    Array<f64> ramp(keel::as<usize>(n));
    for (u64 i = 0; i < n; ++i) {
        ramp[keel::as<usize>(i)] = -0.9 + 1.8 * (keel::as<f64>(i) / keel::as<f64>(n - 1));
    }
    AudioView mono_view = AudioView::from_f64(ramp, n, 1, 48000.0);

    // 8-bit PCM (native U8)
    auto b8 = encode_wav(mono_view, AudioEncodeOptions{.bits_per_sample = 8, .title = "OddPad"});
    TEST_CHECK(b8.is_ok());
    auto d8_nat = decode_wav(MemoryReader(*b8), AudioDecodeOptions{.native_sample_type = true});
    auto d8_f64 = decode_wav(MemoryReader(*b8));
    TEST_CHECK(d8_nat.is_ok() && d8_nat->sample_type == SampleFormat::U8 && d8_nat->metadata.title == "OddPad");
    TEST_CHECK(d8_f64.is_ok());
    for (usize i = 0; i < keel::as<usize>(n); ++i) {
        TEST_CHECK(near_f64(d8_f64->samples_f64()[i], ramp[i], 0.02));
    }
    auto b8_re = encode_wav(d8_nat->as_view(), AudioEncodeOptions{.bits_per_sample = 8});
    auto d8_re = decode_wav(MemoryReader(*b8_re), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d8_re.is_ok() && ArrayRef<u8>(d8_re->samples_u8()) == ArrayRef<u8>(d8_nat->samples_u8()));

    // 24-bit PCM (native I32)
    auto b24 = encode_wav(mono_view, AudioEncodeOptions{.bits_per_sample = 24, .artist = "Studio"});
    TEST_CHECK(b24.is_ok());
    auto d24_nat = decode_wav(MemoryReader(*b24), AudioDecodeOptions{.native_sample_type = true});
    auto d24_f64 = decode_wav(MemoryReader(*b24));
    TEST_CHECK(d24_nat.is_ok() && d24_nat->sample_type == SampleFormat::I32 && d24_nat->metadata.artist == "Studio");
    for (usize i = 0; i < keel::as<usize>(n); ++i) {
        TEST_CHECK(near_f64(d24_f64->samples_f64()[i], ramp[i], 1e-6));
    }

    // 32-bit integer PCM (native I32)
    auto b32i = encode_wav(mono_view, AudioEncodeOptions{.bits_per_sample = 32, .float_samples = false});
    TEST_CHECK(b32i.is_ok());
    auto d32i = decode_wav(MemoryReader(*b32i), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d32i.is_ok() && d32i->sample_type == SampleFormat::I32);
    auto b32i_re = encode_wav(d32i->as_view(), AudioEncodeOptions{.bits_per_sample = 32});
    auto d32i_re = decode_wav(MemoryReader(*b32i_re), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d32i_re.is_ok() && ArrayRef<i32>(d32i_re->samples_i32()) == ArrayRef<i32>(d32i->samples_i32()));

    // 32-bit IEEE float (both via F32 source view and via float_samples=true)
    Array<f32> ramp_f32(keel::as<usize>(n));
    for (usize i = 0; i < keel::as<usize>(n); ++i) {
        ramp_f32[i] = keel::as<f32>(ramp[i]);
    }
    auto b32f = encode_wav(AudioView::from_f32(ramp_f32, n, 1, 48000.0), AudioEncodeOptions{.bits_per_sample = 32});
    TEST_CHECK(b32f.is_ok());
    TEST_CHECK(read_wav_header(MemoryReader(*b32f))->info.compression_method == "IEEE Float");
    auto d32f = decode_wav(MemoryReader(*b32f), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d32f.is_ok() && d32f->sample_type == SampleFormat::F32);
    for (usize i = 0; i < keel::as<usize>(n); ++i) {
        TEST_CHECK(near_f32(d32f->samples_f32()[i], ramp_f32[i], 1e-7f));
    }

    // 64-bit IEEE float
    auto b64f = encode_wav(mono_view, AudioEncodeOptions{.bits_per_sample = 64, .float_samples = true});
    TEST_CHECK(b64f.is_ok());
    auto d64f = decode_wav(MemoryReader(*b64f), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d64f.is_ok() && d64f->sample_type == SampleFormat::F64);
    for (usize i = 0; i < keel::as<usize>(n); ++i) {
        TEST_CHECK(d64f->samples_f64()[i] == ramp[i]);
    }

    // Synthetic Mu-law (tag 7) & WAVE_FORMAT_EXTENSIBLE (0xFFFE -> PCM 16-bit)
    const u8 mulaw_wav[] = {
        'R',  'I',  'F',  'F',  40,   0,    0,    0,    'W',  'A',  'V',  'E',
        'f',  'm',  't',  ' ',  16,   0,    0,    0,    7,    0,    1,    0,
        0x40, 0x1F, 0,    0,    0x40, 0x1F, 0,    0,    1,    0,    8,    0,
        'd',  'a',  't',  'a',  4,    0,    0,    0,    0xFF, 0x7F, 0x80, 0x00,
    };
    auto d_mulaw = decode_wav(MemoryReader(mulaw_wav), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d_mulaw.is_ok() && d_mulaw->sample_type == SampleFormat::I16 && d_mulaw->frames == 4);
    TEST_CHECK(d_mulaw->samples_i16()[0] == 0 && d_mulaw->samples_i16()[1] == 0);
    TEST_CHECK(d_mulaw->samples_i16()[2] > 30000 && d_mulaw->samples_i16()[3] < -30000);

    const u8 ext_wav[] = {
        'R',  'I',  'F',  'F',  64,   0,    0,    0,    'W',  'A',  'V',  'E',
        'f',  'm',  't',  ' ',  40,   0,    0,    0,    0xFE, 0xFF, 1,    0,
        0x44, 0xAC, 0,    0,    0x88, 0x58, 1,    0,    2,    0,    16,   0,
        22,   0,    16,   0,    4,    0,    0,    0,    1,    0,    0,    0,
        0,    0,    0x10, 0,    0x80, 0,    0,    0xAA, 0,    0x38, 0x9B, 0x71,
        'd',  'a',  't',  'a',  4,    0,    0,    0,    0x00, 0x40, 0x00, 0xC0,
    };
    auto d_ext = decode_wav(MemoryReader(ext_wav), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d_ext.is_ok() && d_ext->frames == 2);
    TEST_CHECK(d_ext->samples_i16()[0] == 16384 && d_ext->samples_i16()[1] == -16384);
}

// ============================================================================
// 3. FLAC Codec Tests (Verbatim, Constant, Fixed LPC, Adaptive FIR LPC, Stereo, Metadata)
// ============================================================================
void test_flac_codec() {
    // (A) Verbatim + Vorbis Comments + Multi-frame + Frame Slicing
    {
        const u32 block_sz = 64;
        const u32 total = block_sz * 2;
        Array<i16> left(total), right(total);
        for (u32 i = 0; i < total; ++i) {
            left[i] = keel::as<i16>(keel::as<i32>(i) * 180 - 11000);
            right[i] = keel::as<i16>(9500 - keel::as<i32>(i) * 140);
        }

        FlacBitWriter bw;
        write_flac_stream_header(bw, block_sz, 44100, 2, 16, total, true);
        for (u32 f = 0; f < 2; ++f) {
            const usize fstart = write_flac_frame_header(bw, f, block_sz, 1u); // Independent L/R
            for (i32 ch = 0; ch < 2; ++ch) {
                bw.write_bits(0, 1);  // zero pad
                bw.write_bits(1u, 6); // Verbatim
                bw.write_bits(0, 1);  // no wasted bits
                const i16* src = (ch == 0) ? left.data() : right.data();
                for (u32 i = 0; i < block_sz; ++i) {
                    bw.write_signed_bits(src[f * block_sz + i], 16);
                }
            }
            bw.write_crc16_from(fstart);
        }
        Array<u8> flac_bytes = bw.finish();

        const MemoryReader flac_r(flac_bytes);
        auto hdr = read_audio_header(flac_r);
        TEST_CHECK(hdr.is_ok());
        TEST_CHECK(hdr->info.format == AudioFormat::Flac);
        TEST_CHECK(hdr->info.channels == 2 && hdr->info.sample_rate == 44100.0 && hdr->info.bits_per_sample == 16);
        TEST_CHECK(hdr->info.total_frames == total);
        TEST_CHECK(hdr->info.metadata.title == "Lossless Track");
        TEST_CHECK(hdr->info.metadata.artist == "Keel Audio");
        TEST_CHECK(hdr->info.metadata.comment == "Synthetic FLAC");

        auto dec = decode_flac(flac_r, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && dec->sample_type == SampleFormat::I16 && dec->frames == total);
        for (u32 i = 0; i < total; ++i) {
            TEST_CHECK(dec->samples_i16()[i * 2 + 0] == left[i]);
            TEST_CHECK(dec->samples_i16()[i * 2 + 1] == right[i]);
        }

        // Cross-frame partial slice [40, 90) in Planar normalized F64
        auto slice = decode_flac(flac_r,
                                 AudioDecodeOptions{
                                     .start_frame = 40,
                                     .end_frame = 90,
                                     .layout = ChannelLayout::Planar,
                                 });
        TEST_CHECK(slice.is_ok() && slice->frames == 50 && slice->total_source_frames == total);
        for (u32 i = 0; i < 50; ++i) {
            TEST_CHECK(near_f64(slice->samples_f64()[i], keel::as<f64>(left[40 + i]) / 32768.0, 1e-9));
            TEST_CHECK(near_f64(slice->samples_f64()[50 + i], keel::as<f64>(right[40 + i]) / 32768.0, 1e-9));
        }
    }

    // (B) Constant + Wasted Bits + Fixed LPC (order 2) + Mid-Side Stereo Decorrelation (chan_assign = 10)
    {
        const u32 n = 32;
        Array<i32> left(n), right(n);
        for (u32 i = 0; i < n; ++i) {
            // Smooth quadratic + small oscillation on Left, constant wasted-bits on Right -> encode via Mid-Side
            left[i] = keel::as<i32>(i * i * 4 - 200 + ((i & 1u) ? 3 : -3));
            right[i] = 512; // divisible by 2^9
        }

        FlacBitWriter bw;
        write_flac_stream_header(bw, n, 48000, 2, 16, n, false);
        const usize fstart = write_flac_frame_header(bw, 0, n, 10u); // Mid-Side stereo: ch0 = Mid (16-bit), ch1 = Side (17-bit)

        Array<i64> mid(n), side(n);
        for (u32 i = 0; i < n; ++i) {
            side[i] = keel::as<i64>(left[i]) - keel::as<i64>(right[i]);
            mid[i] = (keel::as<i64>(left[i]) + keel::as<i64>(right[i])) >> 1;
        }

        // Subframe 0 (Mid): Fixed LPC order 2 (subframe_type = 0x08 | 2 = 10) with Rice k=3
        bw.write_bits(0, 1);
        bw.write_bits(0x08u | 2u, 6);
        bw.write_bits(0, 1);
        bw.write_signed_bits(mid[0], 16);
        bw.write_signed_bits(mid[1], 16);
        bw.write_bits(0, 2); // coding_method = 0 (4-bit Rice param)
        bw.write_bits(0, 4); // partition_order = 0 (1 partition)
        bw.write_bits(3, 4); // Rice k = 3
        for (u32 i = 2; i < n; ++i) {
            const i64 pred = 2 * mid[i - 1] - mid[i - 2];
            bw.write_rice_signed(mid[i] - pred, 3u);
        }

        // Subframe 1 (Side, 17-bit): Verbatim or Fixed LPC order 1 with Rice escape partition
        bw.write_bits(0, 1);
        bw.write_bits(0x08u | 1u, 6); // Fixed LPC order 1
        bw.write_bits(0, 1);
        bw.write_signed_bits(side[0], 17);
        bw.write_bits(0, 2);    // coding_method = 0
        bw.write_bits(0, 4);    // partition_order = 0
        bw.write_bits(0x0Fu, 4); // Rice escape!
        bw.write_bits(12u, 5);   // raw 12-bit signed residuals
        for (u32 i = 1; i < n; ++i) {
            bw.write_signed_bits(side[i] - side[i - 1], 12u);
        }

        bw.write_crc16_from(fstart);
        Array<u8> flac_ms = bw.finish();

        auto dec = decode_flac(MemoryReader(flac_ms), AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && dec->frames == n);
        for (u32 i = 0; i < n; ++i) {
            TEST_CHECK(dec->samples_i16()[i * 2 + 0] == keel::as<i16>(left[i]));
            TEST_CHECK(dec->samples_i16()[i * 2 + 1] == keel::as<i16>(right[i]));
        }
    }

    // (C) Adaptive FIR LPC (order 2) + Constant subframe with wasted bits + 24-bit native I32
    {
        const u32 n = 32;
        Array<i32> sig(n);
        sig[0] = 10000;
        sig[1] = 14000;
        // QLP coeffs: c0 = 12, c1 = -4, shift = 3 => pred = (12 * s[i-1] - 4 * s[i-2]) >> 3
        for (u32 i = 2; i < n; ++i) {
            const i64 pred = (12LL * sig[i - 1] - 4LL * sig[i - 2]) >> 3;
            const i64 res = keel::as<i64>((i % 5u) - 2) * 16; // divisible by 16 (4 wasted bits if desired)
            sig[i] = keel::as<i32>(pred + res);
        }

        FlacBitWriter bw;
        write_flac_stream_header(bw, n, 96000, 2, 24, n, false);
        const usize fstart =
            write_flac_frame_header(bw, 0, n, 8u); // Left-Side stereo: ch0 = Left (24-bit), ch1 = Side = L - R (25-bit)

        // Left: Adaptive FIR LPC order 2 (subframe_type = 0x20 | 1)
        bw.write_bits(0, 1);
        bw.write_bits(0x20u | 1u, 6);
        bw.write_bits(0, 1); // wasted = 0
        bw.write_signed_bits(sig[0], 24);
        bw.write_signed_bits(sig[1], 24);
        bw.write_bits(5u, 4);        // qlp_precision = 5 + 1 = 6 bits
        bw.write_signed_bits(3, 5);  // qlp_shift = 3
        bw.write_signed_bits(12, 6); // coeff[0]
        bw.write_signed_bits(-4, 6); // coeff[1]
        bw.write_bits(0, 2);
        bw.write_bits(0, 4);
        bw.write_bits(5u, 4); // Rice k = 5
        for (u32 i = 2; i < n; ++i) {
            const i64 pred = (12LL * sig[i - 1] - 4LL * sig[i - 2]) >> 3;
            bw.write_rice_signed(keel::as<i64>(sig[i]) - pred, 5u);
        }

        // Side = 256 (constant across all samples, with 8 wasted bits => 1 << 8 = 256 -> value = 1!)
        bw.write_bits(0, 1);
        bw.write_bits(0u, 6); // Constant subframe
        bw.write_bits(1, 1);  // wasted_flag = 1
        bw.write_unary(7u);   // wasted_bits = 7 + 1 = 8
        bw.write_signed_bits(1, 25u - 8u);

        bw.write_crc16_from(fstart);
        Array<u8> flac_lpc = bw.finish();

        auto dec = decode_flac(MemoryReader(flac_lpc), AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && dec->sample_type == SampleFormat::I32 && dec->frames == n);
        for (u32 i = 0; i < n; ++i) {
            TEST_CHECK(dec->samples_i32()[i * 2 + 0] == sig[i]);
            TEST_CHECK(dec->samples_i32()[i * 2 + 1] == sig[i] - 256);
        }

        // (D) RFC 9639 CRC-8 & CRC-16 corruption detection: 1-bit flip in header or footer must be rejected!
        Array<u8> bad_crc8 = flac_lpc.clone();
        bad_crc8[fstart + 7u] ^= 0x01u; // flip bit in header CRC-8 byte
        TEST_CHECK(decode_flac(MemoryReader(bad_crc8)).is_err());

        Array<u8> bad_crc16 = flac_lpc.clone();
        bad_crc16[bad_crc16.size() - 1u] ^= 0x01u; // flip bit in frame CRC-16 footer
        TEST_CHECK(decode_flac(MemoryReader(bad_crc16)).is_err());
    }
}

// ============================================================================
// 4. MP3 Codec Tests (MPEG-1/2 Layer III, ID3v2/ID3v1, Xing/Info Header, Slicing)
// ============================================================================
void append_id3v23_frame(Array<u8>& buf, const char (&id)[5], ArrayRef<u8> payload) {
    buf.append(ArrayRef<u8>(reinterpret_cast<const u8*>(id), 4));
    const u32 sz = keel::as<u32>(payload.size());
    buf.push_back(keel::as<u8>((sz >> 24) & 0xFFu));
    buf.push_back(keel::as<u8>((sz >> 16) & 0xFFu));
    buf.push_back(keel::as<u8>((sz >> 8) & 0xFFu));
    buf.push_back(keel::as<u8>(sz & 0xFFu));
    buf.push_back(0u);
    buf.push_back(0u);
    buf.append(payload);
}

void test_mp3_codec() {
    // Build ID3v2.3 header + Xing header frame + 2 MPEG-1 Layer III stereo frames + ID3v1 footer
    Array<u8> id3_frames;
    const u8 tit2_payload[] = {0, 'M', 'P', '3', ' ', 'T', 'i', 't', 'l', 'e', 0};
    const u8 comm_payload[] = {0, 'e', 'n', 'g', 0, 'V', 'B', 'R', ' ', 'T', 'a', 'g'};
    append_id3v23_frame(id3_frames, "TIT2", tit2_payload);
    append_id3v23_frame(id3_frames, "COMM", comm_payload);

    Array<u8> stream;
    stream.append(ArrayRef<u8>(reinterpret_cast<const u8*>("ID3"), 3));
    stream.push_back(3u); // v2.3
    stream.push_back(0u);
    stream.push_back(0u);
    const u32 tag_sz = keel::as<u32>(id3_frames.size());
    stream.push_back(keel::as<u8>((tag_sz >> 21) & 0x7Fu));
    stream.push_back(keel::as<u8>((tag_sz >> 14) & 0x7Fu));
    stream.push_back(keel::as<u8>((tag_sz >> 7) & 0x7Fu));
    stream.push_back(keel::as<u8>(tag_sz & 0x7Fu));
    stream.append(id3_frames);

    // MPEG-1 Layer III, 128 kbps, 44100 Hz, Joint Stereo => frame_size = 417 bytes, 1152 samples/frame
    const usize frame_size = 417;

    // Frame 0: Xing VBR metadata frame (side_info = 32 => Xing offset = 36)
    Array<u8> xing_frame(frame_size, u8{0});
    xing_frame[0] = 0xFFu;
    xing_frame[1] = 0xFBu;
    xing_frame[2] = 0x90u;
    xing_frame[3] = 0x40u;
    keel::mem_copy(xing_frame.data() + 36, "Xing", 4);
    xing_frame[40] = 0;
    xing_frame[41] = 0;
    xing_frame[42] = 0;
    xing_frame[43] = 0x03u; // frames + bytes present
    xing_frame[44] = 0;
    xing_frame[45] = 0;
    xing_frame[46] = 0;
    xing_frame[47] = 2u; // 2 audio frames => 2304 total samples
    const u32 total_vbr_bytes = keel::as<u32>(frame_size * 3);
    xing_frame[48] = keel::as<u8>((total_vbr_bytes >> 24) & 0xFFu);
    xing_frame[49] = keel::as<u8>((total_vbr_bytes >> 16) & 0xFFu);
    xing_frame[50] = keel::as<u8>((total_vbr_bytes >> 8) & 0xFFu);
    xing_frame[51] = keel::as<u8>(total_vbr_bytes & 0xFFu);
    stream.append(xing_frame);

    // Frames 1 & 2: Valid MPEG-1 Layer III 128 kbps 44100 Hz Joint-Stereo frames
    // Side info (32 bytes): main_data_begin=0, scfsi=0, gr0/gr1 ch0/ch1 have part2_3_length=64,
    // big_values=0, global_gain=200, count1_table=1 (Table B -> non-zero quadruples in main data).
    for (i32 f = 0; f < 2; ++f) {
        Array<u8> af(frame_size, u8{0});
        af[0] = 0xFFu;
        af[1] = 0xFBu;
        af[2] = 0x90u;
        af[3] = 0x40u;
        // Pack 32-byte MPEG-1 stereo side info MSB-first using FlacBitWriter
        FlacBitWriter sbw;
        sbw.write_bits(0, 9); // main_data_begin = 0
        sbw.write_bits(0, 3); // private_bits
        sbw.write_bits(0, 8); // scfsi[2][4]
        for (i32 gr_ch = 0; gr_ch < 4; ++gr_ch) {
            sbw.write_bits(64, 12);  // part2_3_length = 64 bits
            sbw.write_bits(0, 9);    // big_values = 0
            sbw.write_bits(160, 8);  // global_gain = 160 (moderate amplitude within [-1, 1])
            sbw.write_bits(0, 4);    // scalefac_compress = 0 (0 bits of scalefactors)
            sbw.write_bits(0, 1);    // window_switching_flag = 0
            sbw.write_bits(0, 15);   // table_select[0..2]
            sbw.write_bits(0, 4);    // region0_count
            sbw.write_bits(0, 3);    // region1_count
            sbw.write_bits(0, 1);    // preflag
            sbw.write_bits(0, 1);    // scalefac_scale
            sbw.write_bits(1, 1);    // count1table_select = 1 (Table B)
        }
        Array<u8> side = sbw.finish();
        keel::mem_copy(af.data() + 4, side.data(), side.size());
        // Main data starts at byte 36: Table B code 0x0 (4 ones) + alternating signs -> strong non-zero signal
        for (usize b = 36; b < 36 + 32; ++b) {
            af[b] = keel::as<u8>((b & 1u) ? 0x05u : 0x0Au);
        }
        stream.append(af);
    }

    // Trailing 128-byte ID3v1 tag (supplies fallback artist while preserving ID3v2 title/comment!)
    Array<u8> id3v1(128, u8{0});
    keel::mem_copy(id3v1.data(), "TAG", 3);
    keel::mem_copy(id3v1.data() + 3, "Ignored V1 Title", 16);
    keel::mem_copy(id3v1.data() + 33, "Fallback V1 Artist", 18);
    stream.append(id3v1);

    const MemoryReader mp3_r(stream);
    auto hdr = read_audio_header(mp3_r);
    TEST_CHECK(hdr.is_ok());
    TEST_CHECK(hdr->info.format == AudioFormat::Mp3);
    TEST_CHECK(hdr->info.channels == 2);
    TEST_CHECK(hdr->info.sample_rate == 44100.0);
    TEST_CHECK(hdr->info.total_frames == 2304);
    TEST_CHECK(hdr->info.metadata.title == "MP3 Title");
    TEST_CHECK(hdr->info.metadata.artist == "Fallback V1 Artist");
    TEST_CHECK(hdr->info.metadata.comment == "VBR Tag");

    auto dec_full = decode_mp3(mp3_r);
    TEST_CHECK(dec_full.is_ok());
    TEST_CHECK(dec_full->frames == 2304 && dec_full->total_source_frames == 2304);
    TEST_CHECK(dec_full->channels == 2 && dec_full->sample_type == SampleFormat::F64);
    bool has_nonzero = false;
    for (usize i = 0; i < dec_full->sample_count(); ++i) {
        const f64 v = dec_full->samples_f64()[i];
        TEST_CHECK(v >= -1.0 && v <= 1.0);
        if (keel::abs(v) > 1e-4) has_nonzero = true;
    }
    TEST_CHECK(has_nonzero);

    // Frame slicing across frame boundary [1000, 1300) + native I16
    auto dec_slice = decode_mp3(mp3_r,
                                AudioDecodeOptions{
                                    .start_frame = 1000,
                                    .end_frame = 1300,
                                    .native_sample_type = true,
                                    .layout = ChannelLayout::Planar,
                                });
    TEST_CHECK(dec_slice.is_ok());
    TEST_CHECK(dec_slice->frames == 300 && dec_slice->total_source_frames == 2304);
    TEST_CHECK(dec_slice->sample_type == SampleFormat::I16);

    // MPEG-2 Layer III Mono (22050 Hz, 64 kbps => frame_size = 72000 * 64 / 22050 = 208 bytes, 576 samples)
    Array<u8> mpeg2(208, u8{0});
    mpeg2[0] = 0xFFu;
    mpeg2[1] = 0xF3u; // MPEG-2 (version=2), Layer III (layer=1), no CRC
    mpeg2[2] = 0x80u; // bitrate_idx=8 (64 kbps in MPEG-2 L3), sr_idx=0 (22050 Hz), no pad
    mpeg2[3] = 0xC0u; // Mono (channel_mode=3)
    const MemoryReader m2_r(mpeg2);
    auto m2_hdr = read_mp3_header(m2_r);
    TEST_CHECK(m2_hdr.is_ok() && m2_hdr->info.channels == 1 && m2_hdr->info.sample_rate == 22050.0 &&
               m2_hdr->info.bit_rate_kbps == 64);
    auto m2_dec = decode_mp3(m2_r);
    TEST_CHECK(m2_dec.is_ok() && m2_dec->frames == 576 && m2_dec->channels == 1);
}

// ============================================================================
// 5. AIFF / AIFC Codec Tests (8/16/24/32 PCM, Float32/64 AIFC, ulaw/alaw/sowt, Metadata)
// ============================================================================
void test_aiff_codec() {
    const u64 frames = 255; // odd frame count to test SSND & metadata word-alignment
    const f64 fs = 48000.0;
    Array<f64> stereo(keel::as<usize>(frames * 2));
    for (u64 t = 0; t < frames; ++t) {
        stereo[keel::as<usize>(t * 2 + 0)] = 0.7 * keel::sin(2.0 * kPi * 300.0 * keel::as<f64>(t) / fs);
        stereo[keel::as<usize>(t * 2 + 1)] = -0.4 * keel::sin(2.0 * kPi * 600.0 * keel::as<f64>(t) / fs);
    }
    AudioView view = AudioView::from_f64(stereo, frames, 2, fs, ChannelLayout::Interleaved);

    for (u16 bps : {u16{8}, u16{16}, u16{24}, u16{32}}) {
        auto enc = encode_aiff(view,
                               AudioEncodeOptions{
                                   .bits_per_sample = bps,
                                   .title = "Apple AIFF",
                                   .artist = "Cupertino",
                                   .comment = "Big Endian",
                               });
        TEST_CHECK(enc.is_ok() && is_aiff(MemoryReader(*enc)));

        const MemoryReader enc_r(*enc);
        auto hdr = read_aiff_header(enc_r);
        TEST_CHECK(hdr.is_ok());
        TEST_CHECK(hdr->info.format == AudioFormat::Aiff && hdr->info.channels == 2);
        TEST_CHECK(near_f64(hdr->info.sample_rate, fs, 1e-6));
        TEST_CHECK(hdr->info.bits_per_sample == bps && hdr->info.total_frames == frames);
        TEST_CHECK(hdr->info.metadata.title == "Apple AIFF");
        TEST_CHECK(hdr->info.metadata.artist == "Cupertino");
        TEST_CHECK(hdr->info.metadata.comment == "Big Endian");

        auto dec = decode_aiff(enc_r);
        TEST_CHECK(dec.is_ok() && dec->frames == frames);
        const f64 tol = (bps == 8) ? 0.02 : 1e-4;
        for (usize i = 0; i < stereo.size(); ++i) {
            TEST_CHECK(near_f64(dec->samples_f64()[i], stereo[i], tol));
        }

        auto dec_nat = decode_aiff(enc_r, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec_nat.is_ok());
        if (bps == 8) TEST_CHECK(dec_nat->sample_type == SampleFormat::I8);
        if (bps == 16) TEST_CHECK(dec_nat->sample_type == SampleFormat::I16);
        if (bps >= 24) TEST_CHECK(dec_nat->sample_type == SampleFormat::I32);
    }

    // Float32 & Float64 AIFC round-trip
    for (u16 fbps : {u16{32}, u16{64}}) {
        auto enc_f = encode_aiff(view, AudioEncodeOptions{.bits_per_sample = fbps, .float_samples = true});
        TEST_CHECK(enc_f.is_ok() && is_aiff(MemoryReader(*enc_f)));
        const MemoryReader enc_fr(*enc_f);
        auto hdr_f = read_aiff_header(enc_fr);
        TEST_CHECK(hdr_f.is_ok() && hdr_f->info.bits_per_sample == fbps);
        auto dec_f = decode_aiff(enc_fr, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec_f.is_ok());
        if (fbps == 32) {
            TEST_CHECK(dec_f->sample_type == SampleFormat::F32);
            for (usize i = 0; i < stereo.size(); ++i) {
                TEST_CHECK(near_f32(dec_f->samples_f32()[i], keel::as<f32>(stereo[i]), 1e-6f));
            }
        } else {
            TEST_CHECK(dec_f->sample_type == SampleFormat::F64);
            for (usize i = 0; i < stereo.size(); ++i) {
                TEST_CHECK(dec_f->samples_f64()[i] == stereo[i]);
            }
        }
    }

    // Synthetic AIFC with 'ulaw', 'alaw', and 'sowt'
    const u8 aifc_ulaw[] = {
        'F',  'O',  'R',  'M',  0,    0,    0,    50,   'A',  'I',  'F',  'C',
        'C',  'O',  'M',  'M',  0,    0,    0,    22,   0,    1,    0,    0,
        0,    4,    0,    8,    0x40, 0x0B, 0xFA, 0x00, 0,    0,    0,    0,
        0,    0,    'u',  'l',  'a',  'w',  'S',  'S',  'N',  'D',  0,    0,
        0,    12,   0,    0,    0,    0,    0,    0,    0,    0,    0xFF, 0x80,
        0x00, 0x7F,
    };
    auto d_ulaw = decode_aiff(MemoryReader(aifc_ulaw), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d_ulaw.is_ok() && d_ulaw->sample_type == SampleFormat::I16 && d_ulaw->frames == 4);
    TEST_CHECK(d_ulaw->samples_i16()[0] == 0 && d_ulaw->samples_i16()[1] > 30000 &&
               d_ulaw->samples_i16()[2] < -30000);

    Array<u8> aifc_alaw = Array<u8>::from(aifc_ulaw);
    keel::mem_copy(aifc_alaw.data() + 38, "alaw", 4);
    aifc_alaw[58] = 0xD5u; // A-law near-zero positive (+8)
    aifc_alaw[59] = 0x55u; // A-law near-zero negative (-8)
    aifc_alaw[60] = 0xAAu; // A-law loud positive (> +30000)
    aifc_alaw[61] = 0x2Au; // A-law loud negative (< -30000)
    auto d_alaw = decode_aiff(MemoryReader(aifc_alaw), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d_alaw.is_ok() && d_alaw->sample_type == SampleFormat::I16);
    TEST_CHECK(d_alaw->samples_i16()[0] == 8 && d_alaw->samples_i16()[1] == -8);
    TEST_CHECK(d_alaw->samples_i16()[2] > 30000 && d_alaw->samples_i16()[3] < -30000);
}

// ============================================================================
// 6. AU / SND Codec Tests (8/16/24/32 PCM, Float32/64, Mu-law, A-law, Comment)
// ============================================================================
void test_au_codec() {
    const u64 frames = 200;
    const f64 fs = 16000.0;
    Array<f64> samples(keel::as<usize>(frames * 2));
    for (u64 t = 0; t < frames; ++t) {
        samples[keel::as<usize>(0 * frames + t)] = 0.6 * keel::sin(2.0 * kPi * 500.0 * keel::as<f64>(t) / fs);
        samples[keel::as<usize>(1 * frames + t)] = -0.3 * keel::cos(2.0 * kPi * 900.0 * keel::as<f64>(t) / fs);
    }
    AudioView view_planar = AudioView::from_f64(samples, frames, 2, fs, ChannelLayout::Planar);

    for (u16 bps : {u16{8}, u16{16}, u16{24}, u16{32}}) {
        auto enc = encode_au(view_planar, AudioEncodeOptions{.bits_per_sample = bps, .comment = "Sun NeXT Audio"});
        TEST_CHECK(enc.is_ok() && is_au(MemoryReader(*enc)));

        const MemoryReader enc_r(*enc);
        auto hdr = read_au_header(enc_r);
        TEST_CHECK(hdr.is_ok() && hdr->info.format == AudioFormat::Au);
        TEST_CHECK(hdr->info.channels == 2 && hdr->info.sample_rate == fs && hdr->info.bits_per_sample == bps);
        TEST_CHECK(hdr->info.total_frames == frames && hdr->info.metadata.comment == "Sun NeXT Audio");

        auto dec = decode_au(enc_r, AudioDecodeOptions{.layout = ChannelLayout::Planar});
        TEST_CHECK(dec.is_ok() && dec->frames == frames);
        const f64 tol = (bps == 8) ? 0.02 : 1e-4;
        for (usize i = 0; i < samples.size(); ++i) {
            TEST_CHECK(near_f64(dec->samples_f64()[i], samples[i], tol));
        }

        auto dec_nat = decode_au(enc_r, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec_nat.is_ok());
        if (bps == 8) TEST_CHECK(dec_nat->sample_type == SampleFormat::I8);
        if (bps == 16) TEST_CHECK(dec_nat->sample_type == SampleFormat::I16);
        if (bps >= 24) TEST_CHECK(dec_nat->sample_type == SampleFormat::I32);
    }

    // Float32 & Float64 AU round-trip
    for (u16 fbps : {u16{32}, u16{64}}) {
        auto enc_f = encode_au(view_planar, AudioEncodeOptions{.bits_per_sample = fbps, .float_samples = true});
        TEST_CHECK(enc_f.is_ok());
        auto dec_f = decode_au(MemoryReader(*enc_f),
                               AudioDecodeOptions{
                                   .native_sample_type = true,
                                   .layout = ChannelLayout::Planar,
                               });
        TEST_CHECK(dec_f.is_ok());
        if (fbps == 32) {
            TEST_CHECK(dec_f->sample_type == SampleFormat::F32);
            for (usize i = 0; i < samples.size(); ++i) {
                TEST_CHECK(near_f32(dec_f->samples_f32()[i], keel::as<f32>(samples[i]), 1e-6f));
            }
        } else {
            TEST_CHECK(dec_f->sample_type == SampleFormat::F64);
            for (usize i = 0; i < samples.size(); ++i) {
                TEST_CHECK(dec_f->samples_f64()[i] == samples[i]);
            }
        }
    }

    // Synthetic AU Mu-law (encoding=1) & A-law (encoding=27) with unknown streaming data_size (0xFFFFFFFF)
    const u8 au_mulaw[] = {
        '.',  's',  'n',  'd',  0,    0,    0,    24,   0xFF, 0xFF, 0xFF, 0xFF, 0,    0,
        0,    1,    0,    0,    0x1F, 0x40, 0,    0,    0,    1,    0xFF, 0x80, 0x00, 0x7F,
    };
    auto d_mu = decode_au(MemoryReader(au_mulaw), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d_mu.is_ok() && d_mu->sample_type == SampleFormat::I16 && d_mu->frames == 4);
    TEST_CHECK(d_mu->samples_i16()[0] == 0 && d_mu->samples_i16()[1] > 30000 && d_mu->samples_i16()[2] < -30000);

    Array<u8> au_alaw = Array<u8>::from(au_mulaw);
    au_alaw[15] = 27u;
    au_alaw[24] = 0xD5u;
    auto d_al = decode_au(MemoryReader(au_alaw), AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(d_al.is_ok() && keel::abs(d_al->samples_i16()[0]) <= 16);
}

// ============================================================================
// 7. MIDI Codec Tests (SMF 0 & 1, Tempo Changes, Running Status, Round-Trip)
// ============================================================================
void test_midi_codec() {
    // (A) SMF Format 0 round-trip
    const MidiNote notes_in[] = {
        MidiNote{
            .track = 0, .channel = 0, .note_number = 60, .velocity = 80, .start_time_sec = 0.0, .end_time_sec = 0.5},
        MidiNote{
            .track = 0, .channel = 1, .note_number = 64, .velocity = 90, .start_time_sec = 0.5, .duration_sec = 0.5},
        MidiNote{
            .track = 0, .channel = 2, .note_number = 67, .velocity = 100, .start_time_sec = 1.0, .end_time_sec = 1.5},
    };

    auto encoded = encode_midi(notes_in, MidiEncodeOptions{.ticks_per_quarter_note = 480, .tempo_bpm = 120.0});
    TEST_CHECK(encoded.is_ok() && is_midi(MemoryReader(*encoded)));
    TEST_CHECK(sniff_audio_format(MemoryReader(*encoded)) == AudioFormat::Midi);

    const MemoryReader enc_r(*encoded);
    auto mhdr = read_midi_header(enc_r);
    TEST_CHECK(mhdr.is_ok() && mhdr->format == 0 && mhdr->num_tracks == 1 && mhdr->ticks_per_quarter_note == 480 &&
               mhdr->tracks_offset == 14ULL);

    auto info = read_midi_info(enc_r);
    TEST_CHECK(info.is_ok());
    TEST_CHECK(info->format == 0 && info->num_tracks == 1 && info->ticks_per_quarter_note == 480);
    TEST_CHECK(near_f64(info->initial_tempo_bpm, 120.0, 1e-6));
    TEST_CHECK(info->total_notes == 3 && near_f64(info->duration_sec, 1.5, 1e-4));

    auto decoded = decode_midi(enc_r);
    TEST_CHECK(decoded.is_ok() && decoded->size() == 3);
    for (usize i = 0; i < 3; ++i) {
        const MidiNote& got = (*decoded)[i];
        TEST_CHECK(got.channel == notes_in[i].channel);
        TEST_CHECK(got.note_number == notes_in[i].note_number);
        TEST_CHECK(got.velocity == notes_in[i].velocity);
        TEST_CHECK(near_f64(got.start_time_sec, 0.5 * keel::as<f64>(i), 1e-4));
        TEST_CHECK(near_f64(got.end_time_sec, 0.5 * keel::as<f64>(i + 1), 1e-4));
        TEST_CHECK(near_f64(got.duration_sec, 0.5, 1e-4));
    }

    // (B) SMF Format 1 with Track 0 conductor (Track Name + Tempo change at tick 480: 120 BPM -> 240 BPM)
    // and Track 1 melody using Running Status (0x90) + Note-On vel=0 Note-Off!
    // Delta 480 in VLQ: 480 = (3 << 7) | 96 -> 0x83, 0x60
    const u8 smf1[] = {
        // MThd: len=6, format=1, num_tracks=2, tpqn=480 (0x01E0)
        'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 2, 0x01, 0xE0,
        // Track 0 (conductor): Track Name "Lead", Tempo 500000 us (120 BPM) at tick 0,
        // Tempo 250000 us (240 BPM = 0x03D090) at tick 480, End of Track
        'M', 'T', 'r', 'k', 0, 0, 0, 27,
        0x00, 0xFF, 0x03, 0x04, 'L', 'e', 'a', 'd',
        0x00, 0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20,
        0x83, 0x60, 0xFF, 0x51, 0x03, 0x03, 0xD0, 0x90,
        0x00, 0xFF, 0x2F, 0x00,
        // Track 1 (notes on ch 3 = status 0x93, using Running Status for all subsequent events!):
        // tick 0:    0x93, 60, 100 (Note 60 ON)
        // +480:      60, 0         (Running status 0x93 vel=0 => Note 60 OFF at 0.50s)
        // +0:        72, 110       (Running status 0x93 => Note 72 ON at 0.50s)
        // +480:      72, 0         (Running status 0x93 vel=0 => Note 72 OFF at 0.50 + 0.25 = 0.75s!)
        // +0:        EOT
        'M', 'T', 'r', 'k', 0, 0, 0, 19,
        0x00, 0x93, 60, 100,
        0x83, 0x60, 60, 0,
        0x00, 72, 110,
        0x83, 0x60, 72, 0,
        0x00, 0xFF, 0x2F, 0x00,
    };

    const MemoryReader smf1_r(smf1);
    auto info1 = read_midi_info(smf1_r);
    TEST_CHECK(info1.is_ok());
    TEST_CHECK(info1->format == 1 && info1->num_tracks == 2);
    TEST_CHECK(info1->track_name == "Lead");
    TEST_CHECK(near_f64(info1->initial_tempo_bpm, 120.0, 1e-6));
    TEST_CHECK(info1->total_notes == 2);
    TEST_CHECK(near_f64(info1->duration_sec, 0.75, 1e-6));

    auto notes1 = decode_midi(smf1_r);
    TEST_CHECK(notes1.is_ok() && notes1->size() == 2);
    TEST_CHECK((*notes1)[0].track == 1 && (*notes1)[0].channel == 3 && (*notes1)[0].note_number == 60);
    TEST_CHECK(near_f64((*notes1)[0].start_time_sec, 0.0, 1e-6));
    TEST_CHECK(near_f64((*notes1)[0].end_time_sec, 0.5, 1e-6));
    TEST_CHECK((*notes1)[1].track == 1 && (*notes1)[1].channel == 3 && (*notes1)[1].note_number == 72);
    TEST_CHECK(near_f64((*notes1)[1].start_time_sec, 0.5, 1e-6));
    TEST_CHECK(near_f64((*notes1)[1].end_time_sec, 0.75, 1e-6));
    TEST_CHECK(near_f64((*notes1)[1].duration_sec, 0.25, 1e-6));
}

// ============================================================================
// 8. File I/O, Robustness, Safety Caps, Multi-Channel & Custom Arena Tests
// ============================================================================
void test_file_io_and_robustness() {
    // File I/O round-trip (.wav, .aiff, .au, .mid)
    const f64 pcm_vals[] = {0.25, -0.25, 0.5, -0.5, 0.75, -0.75};
    AudioView v = AudioView::from_f64(pcm_vals, 3, 2, 44100.0);

    auto tmp_dir_res = fs_temp_dir();
    TEST_CHECK(tmp_dir_res.is_ok());
    const StringRef tmp_dir = tmp_dir_res.is_ok() ? StringRef(*tmp_dir_res) : StringRef(".");
    const String wav_path = path_join(tmp_dir, "keel_audiofile_test_io.wav");
    const String aiff_path = path_join(tmp_dir, "keel_audiofile_test_io.aiff");
    const String au_path = path_join(tmp_dir, "keel_audiofile_test_io.au");
    const String mid_path = path_join(tmp_dir, "keel_audiofile_test_io.mid");

    TEST_CHECK(write_audio(wav_path, v, AudioEncodeOptions{.bits_per_sample = 24, .title = "FileWav"}).is_ok());
    TEST_CHECK(write_audio(aiff_path, v, AudioEncodeOptions{.bits_per_sample = 24, .title = "FileAiff"}).is_ok());
    TEST_CHECK(write_audio(au_path, v, AudioEncodeOptions{.bits_per_sample = 24, .comment = "FileAu"}).is_ok());

    auto wf_hdr = read_audio_header_file(wav_path);
    auto wf_buf = read_audio(wav_path);
    TEST_CHECK(wf_hdr.is_ok() && wf_hdr->info.format == AudioFormat::Wav && wf_hdr->info.metadata.title == "FileWav");
    TEST_CHECK(wf_buf.is_ok() && wf_buf->frames == 3 && wf_buf->channels == 2);

    auto af_buf = read_audio(aiff_path);
    auto auf_buf = read_audio(au_path);
    TEST_CHECK(af_buf.is_ok() && af_buf->frames == 3 && af_buf->metadata.title == "FileAiff");
    TEST_CHECK(auf_buf.is_ok() && auf_buf->frames == 3 && auf_buf->metadata.comment == "FileAu");

    const MidiNote mnote{.note_number = 69, .velocity = 100, .start_time_sec = 0.0, .end_time_sec = 0.25};
    TEST_CHECK(write_midi(mid_path, ArrayRef<MidiNote>(&mnote, 1)).is_ok());
    auto mf_hdr = read_midi_header_file(mid_path);
    auto mf_info = read_midi_info_file(mid_path);
    auto mf_notes = read_midi(mid_path);
    TEST_CHECK(mf_hdr.is_ok() && mf_hdr->num_tracks == 1);
    TEST_CHECK(mf_info.is_ok() && mf_info->total_notes == 1);
    TEST_CHECK(mf_notes.is_ok() && mf_notes->size() == 1 && (*mf_notes)[0].note_number == 69);

    keel::discard(fs_remove(wav_path));
    keel::discard(fs_remove(aiff_path));
    keel::discard(fs_remove(au_path));
    keel::discard(fs_remove(mid_path));

    // Empty & tiny buffer errors
    const MemoryReader empty_r{};
    const u8 tiny[] = {'R', 'I', 'F'};
    const MemoryReader tiny_r(tiny);
    TEST_CHECK(read_audio_header(empty_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_audio(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_wav_header(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_wav(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_flac_header(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_flac(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_mp3_header(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_mp3(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_aiff_header(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_aiff(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_au_header(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_au(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_midi_header(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(read_midi_info(tiny_r).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_midi(tiny_r).error().code == ErrorCode::EndOfFile);

    // Unknown magic -> NotSupported on generic dispatcher, InvalidData on format-specific decoders
    const u8 unknown_magic[] = {'N', 'O', 'P', 'E', 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const MemoryReader unk_r(unknown_magic);
    TEST_CHECK(read_audio_header(unk_r).error().code == ErrorCode::NotSupported);
    TEST_CHECK(decode_audio(unk_r).error().code == ErrorCode::NotSupported);
    TEST_CHECK(decode_wav(unk_r).error().code == ErrorCode::InvalidData);
    TEST_CHECK(decode_flac(unk_r).error().code == ErrorCode::InvalidData);
    TEST_CHECK(decode_mp3(unk_r).error().code == ErrorCode::InvalidData);
    TEST_CHECK(decode_aiff(unk_r).error().code == ErrorCode::InvalidData);
    TEST_CHECK(decode_au(unk_r).error().code == ErrorCode::InvalidData);
    TEST_CHECK(decode_midi(unk_r).error().code == ErrorCode::InvalidData);

    // Truncated payloads & max_frames cap (OutOfRange)
    Array<f64> sig100(100, 0.25);
    AudioView v100 = AudioView::from_f64(sig100, 100, 1, 44100.0);

    auto valid_wav = encode_wav(v100);
    auto valid_aiff = encode_aiff(v100);
    auto valid_au = encode_au(v100);
    auto valid_mid = encode_midi(ArrayRef<MidiNote>(&mnote, 1));

    TEST_CHECK(decode_wav(MemoryReader(valid_wav->slice(0, valid_wav->size() - 50))).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_aiff(MemoryReader(valid_aiff->slice(0, valid_aiff->size() - 50))).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_au(MemoryReader(valid_au->slice(0, valid_au->size() - 50))).error().code == ErrorCode::EndOfFile);
    TEST_CHECK(decode_midi(MemoryReader(valid_mid->slice(0, valid_mid->size() - 5))).error().code == ErrorCode::EndOfFile);

    TEST_CHECK(decode_wav(MemoryReader(*valid_wav), AudioDecodeOptions{.max_frames = 50}).error().code == ErrorCode::OutOfRange);
    TEST_CHECK(decode_aiff(MemoryReader(*valid_aiff), AudioDecodeOptions{.max_frames = 50}).error().code == ErrorCode::OutOfRange);
    TEST_CHECK(decode_au(MemoryReader(*valid_au), AudioDecodeOptions{.max_frames = 50}).error().code == ErrorCode::OutOfRange);

    // Invalid encode options & unsupported encoders
    TEST_CHECK(encode_audio(v100, AudioFormat::Flac).is_ok());
    TEST_CHECK(encode_audio(v100, AudioFormat::Mp3).error().code == ErrorCode::NotSupported);
    TEST_CHECK(encode_wav(v100, AudioEncodeOptions{.bits_per_sample = 12}).error().code == ErrorCode::InvalidArgument);
    TEST_CHECK(encode_wav(v100, AudioEncodeOptions{.bits_per_sample = 16, .float_samples = true}).error().code ==
               ErrorCode::InvalidArgument);
    TEST_CHECK(encode_wav(AudioView{.sample_rate = 44100.0, .channels = 0, .frames = 10}).error().code ==
               ErrorCode::InvalidArgument);

    // 6-channel 5.1 surround @ 192 kHz round-trip
    Array<f64> surround(100 * 6);
    for (usize ch = 0; ch < 6; ++ch) {
        for (usize t = 0; t < 100; ++t) {
            surround[ch * 100 + t] = 0.1 * keel::as<f64>(ch + 1);
        }
    }
    AudioView sur_view = AudioView::from_f64(surround, 100, 6, 192000.0, ChannelLayout::Planar);
    auto sur_wav = encode_wav(sur_view, AudioEncodeOptions{.bits_per_sample = 24});
    auto sur_dec = decode_wav(MemoryReader(*sur_wav), AudioDecodeOptions{.layout = ChannelLayout::Planar});
    TEST_CHECK(sur_dec.is_ok() && sur_dec->channels == 6 && sur_dec->sample_rate == 192000.0);
    for (usize i = 0; i < surround.size(); ++i) {
        TEST_CHECK(near_f64(sur_dec->samples_f64()[i], surround[i], 1e-5));
    }

    // Custom keel::Arena allocator routing + intentionally misaligned Arena cursor check!
    Arena custom_arena(2 * 1024 * 1024);
    keel::discard(custom_arena.alloc(3, 1)); // Leave arena bump offset at odd alignment (offset == 3)
    TEST_CHECK((custom_arena.used() & 7u) != 0u);
    const usize used_before = custom_arena.used();

    auto arena_wav = encode_wav(v100, AudioEncodeOptions{.title = "ArenaMeta"}, custom_arena.allocator());
    TEST_CHECK(arena_wav.is_ok() && arena_wav->allocator() == custom_arena.allocator());

    keel::discard(custom_arena.alloc(1, 1)); // Force odd offset again right before decoding F64 samples
    auto arena_dec = decode_wav(MemoryReader(*arena_wav), AudioDecodeOptions{}, custom_arena.allocator());
    TEST_CHECK(arena_dec.is_ok());
    TEST_CHECK(arena_dec->data.allocator() == custom_arena.allocator());
    TEST_CHECK((reinterpret_cast<usize>(arena_dec->samples_f64().data()) & (alignof(f64) - 1u)) == 0u);
    TEST_CHECK(arena_dec->metadata.title == "ArenaMeta");
    TEST_CHECK(custom_arena.used() > used_before);

    Arena clone_arena(512 * 1024);
    keel::discard(clone_arena.alloc(5, 1));
    AudioBuffer cloned = arena_dec->clone(clone_arena.allocator());
    TEST_CHECK((reinterpret_cast<usize>(cloned.samples_f64().data()) & (alignof(f64) - 1u)) == 0u);
    TEST_CHECK(ArrayRef<f64>(cloned.samples_f64()) == ArrayRef<f64>(arena_dec->samples_f64()));
    TEST_CHECK(cloned.metadata.title == "ArenaMeta");

    // Hardening regressions:
    // 1. AIFF non-finite extended80 sample rate (exp = 0x7FFE -> +Inf) must be rejected.
    {
        const u8 inf_aiff[] = {
            'F', 'O', 'R', 'M', 0, 0, 0, 30, 'A', 'I', 'F', 'F',
            'C', 'O', 'M', 'M', 0, 0, 0, 18, 0, 1, 0, 0, 0, 0, 0, 16,
            0x7F, 0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0,
        };
        const MemoryReader inf_r(inf_aiff);
        TEST_CHECK(read_aiff_header(inf_r).error().code == ErrorCode::InvalidData);
        TEST_CHECK(decode_aiff(inf_r).error().code == ErrorCode::InvalidData);
    }

    // 2. MIDI huge timestamp must fail with OutOfRange instead of UB cast.
    {
        const MidiNote huge{.note_number = 60, .velocity = 80, .start_time_sec = 1e18, .end_time_sec = 1e18 + 1.0};
        TEST_CHECK(encode_midi(ArrayRef<MidiNote>(&huge, 1)).error().code == ErrorCode::OutOfRange);
    }
}

// ============================================================================
// CLI Mode Helpers for Reference & Adversarial Differential Testing
// ============================================================================

const char* sample_type_str(SampleFormat st) noexcept {
    switch (st) {
        case SampleFormat::U8: return "u8";
        case SampleFormat::I8: return "i8";
        case SampleFormat::I16: return "i16";
        case SampleFormat::I24: return "i24";
        case SampleFormat::I32: return "i32";
        case SampleFormat::F32: return "f32";
        case SampleFormat::F64: return "f64";
    }
    return "unknown";
}

bool parse_u64_arg(StringRef s, u64& out) noexcept {
    if (s.empty()) return false;
    u64 v = 0;
    for (usize i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c < '0' || c > '9') return false;
        v = v * 10ULL + keel::as<u64>(c - '0');
    }
    out = v;
    return true;
}

bool parse_stype_arg(StringRef s, SampleFormat& out) noexcept {
    if (s == "u8") { out = SampleFormat::U8; return true; }
    if (s == "i8") { out = SampleFormat::I8; return true; }
    if (s == "i16") { out = SampleFormat::I16; return true; }
    if (s == "i24") { out = SampleFormat::I24; return true; }
    if (s == "i32") { out = SampleFormat::I32; return true; }
    if (s == "f32") { out = SampleFormat::F32; return true; }
    if (s == "f64") { out = SampleFormat::F64; return true; }
    return false;
}

i32 cli_decode(StringRef in_path, StringRef out_raw_path, bool native, u64 start_frame, u64 end_frame) {
    auto reader_res = FileReader::open(in_path);
    if (!reader_res) {
        keel::eprintln("read error");
        return 2;
    }
    const AudioFormat fmt = sniff_audio_format(*reader_res);
    AudioDecodeOptions opts;
    opts.native_sample_type = native;
    opts.start_frame = start_frame;
    opts.end_frame = end_frame;
    opts.max_frames = 10000000ULL;

    auto dec = decode_audio(*reader_res, opts);
    if (!dec) {
        keel::eprintln("decode error: {}", keel::as<i32>(dec.error().code));
        return 3;
    }
    if (fs_write_file(out_raw_path, dec->data).is_err()) {
        keel::eprintln("write error");
        return 4;
    }
    keel::println(
        "{{\"format\":\"{}\",\"channels\":{},\"sample_rate\":{},\"frames\":{},\"total_source_frames\":{},\"bits_per_sample\":{},\"sample_type\":\"{}\",\"title\":\"{}\",\"artist\":\"{}\",\"comment\":\"{}\"}}",
        audio_format_name(fmt), dec->channels, dec->sample_rate, dec->frames, dec->total_source_frames,
        dec->bits_per_sample, sample_type_str(dec->sample_type), dec->metadata.title, dec->metadata.artist,
        dec->metadata.comment);
    return 0;
}

i32 cli_encode(StringRef fmt_str, u64 sr, u64 ch, u64 frames, SampleFormat st, u64 bps, bool flt,
               StringRef in_raw, StringRef out_path, StringRef title, StringRef artist, StringRef comment) {
    auto raw_res = fs_read_file(in_raw);
    if (!raw_res) {
        keel::eprintln("read raw error");
        return 2;
    }
    AudioFormat fmt = AudioFormat::Unknown;
    if (fmt_str == "wav") fmt = AudioFormat::Wav;
    else if (fmt_str == "aiff") fmt = AudioFormat::Aiff;
    else if (fmt_str == "au") fmt = AudioFormat::Au;
    else return 2;

    AudioView view{
        .sample_rate = keel::as<f64>(sr),
        .channels = keel::as<u32>(ch),
        .frames = frames,
        .sample_type = st,
        .layout = ChannelLayout::Interleaved,
        .data = *raw_res,
    };
    AudioEncodeOptions opts;
    opts.bits_per_sample = keel::as<u16>(bps);
    opts.float_samples = flt;
    opts.title = title;
    opts.artist = artist;
    opts.comment = comment;

    auto enc = encode_audio(view, fmt, opts);
    if (!enc) {
        keel::eprintln("encode error: {}", keel::as<i32>(enc.error().code));
        return 3;
    }
    if (fs_write_file(out_path, *enc).is_err()) {
        keel::eprintln("write error");
        return 4;
    }
    return 0;
}

i32 cli_decode_midi(StringRef in_path) {
    auto reader_res = FileReader::open(in_path);
    if (!reader_res) return 2;
    auto info = read_midi_info(*reader_res);
    auto notes = decode_midi(*reader_res);
    if (!info || !notes) return 3;
    keel::print(
        "{{\"format\":{},\"num_tracks\":{},\"tpqn\":{},\"initial_tempo_bpm\":{},\"duration_sec\":{},\"total_notes\":{},\"track_name\":\"{}\",\"notes\":[",
        info->format, info->num_tracks, info->ticks_per_quarter_note, info->initial_tempo_bpm, info->duration_sec,
        info->total_notes, info->track_name);
    for (usize i = 0; i < notes->size(); ++i) {
        const MidiNote& n = (*notes)[i];
        if (i > 0) keel::print(",");
        keel::print(
            "{{\"track\":{},\"channel\":{},\"note\":{},\"vel\":{},\"start\":{},\"end\":{},\"dur\":{}}}",
            n.track, n.channel, n.note_number, n.velocity, n.start_time_sec, n.end_time_sec, n.duration_sec);
    }
    keel::println("]}");
    return 0;
}

void test_spec_completeness() {
    // 1. MIDI SMPTE timecode division (25fps x 40 ticks/frame = 1000 ticks/sec, and 29.97fps x 100) + EOT dangling Note-On
    {
        // 25 fps => high byte = -25 (0xE7), sub_ticks = 40 (0x28) => 1000 ticks/sec
        const u8 smpte25_mid[] = {
            'M',  'T',  'h',  'd',  0,    0,    0,    6,    0,    0,    0,    1,    0xE7u, 0x28u,
            'M',  'T',  'r',  'k',  0,    0,    0,    18,
            0x00u, 0x90u, 60u, 100u,             // tick 0 (0.0s): Note 60 ON
            0x83u, 0x74u, 0x80u, 60u, 0u,        // +500 ticks (VLQ 500 = 0x83 0x74) -> 0.5s: Note 60 OFF
            0x00u, 0x90u, 64u, 90u,              // tick 500 (0.5s): Note 64 ON (intentionally unclosed!)
            0x87u, 0x68u, 0xFFu, 0x2Fu, 0x00u,   // +1000 ticks (VLQ 1000 = 0x87 0x68) -> 1.5s: End of Track!
        };
        const MemoryReader smpte25_r(smpte25_mid);
        auto info = read_midi_info(smpte25_r);
        TEST_CHECK(info.is_ok() && near_f64(info->duration_sec, 1.5, 1e-9) && info->total_notes == 2u);

        auto notes = decode_midi(smpte25_r);
        TEST_CHECK(notes.is_ok() && notes->size() == 2u);
        if (notes && notes->size() == 2u) {
            TEST_CHECK((*notes)[0].note_number == 60u && near_f64((*notes)[0].start_time_sec, 0.0, 1e-9) &&
                       near_f64((*notes)[0].end_time_sec, 0.5, 1e-9));
            TEST_CHECK((*notes)[1].note_number == 64u && near_f64((*notes)[1].start_time_sec, 0.5, 1e-9) &&
                       near_f64((*notes)[1].end_time_sec, 1.5, 1e-9) && near_f64((*notes)[1].duration_sec, 1.0, 1e-9));
        }

        // 29.97 fps => high byte = -29 (0xE3), sub_ticks = 100 (0x64) => 2997 ticks/sec
        const u8 smpte2997_mid[] = {
            'M',  'T',  'h',  'd',  0,    0,    0,    6,    0,    0,    0,    1,    0xE3u, 0x64u,
            'M',  'T',  'r',  'k',  0,    0,    0,    9,
            0x00u, 0x90u, 69u, 80u,
            0x97u, 0x35u, 0xFFu, 0x2Fu, 0x00u, // VLQ(2997) = 0x97 0x35 => exactly 1.0 second!
        };
        auto info29 = read_midi_info(MemoryReader(smpte2997_mid));
        TEST_CHECK(info29.is_ok() && near_f64(info29->duration_sec, 1.0, 1e-9));

        // Invalid SMPTE fps (-20 = 0xEC) must be rejected
        const u8 bad_smpte[] = {
            'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 0xECu, 0x28u,
            'M', 'T', 'r', 'k', 0, 0, 0, 4, 0, 0xFFu, 0x2Fu, 0x00u,
        };
        TEST_CHECK(decode_midi(MemoryReader(bad_smpte)).is_err());
    }

    // 2. MP3 free-format bitrate (bitrate_idx == 0) frame detection & decoding
    {
        // Construct 3 consecutive MPEG-1 Layer III free-format frames (bitrate_idx=0, 44100 Hz, mono, frame_size=200 bytes)
        const usize fsz = 200u;
        Array<u8> free_mp3(fsz * 3u, u8{0});
        for (usize f = 0; f < 3u; ++f) {
            u8* fp = free_mp3.data() + f * fsz;
            fp[0] = 0xFFu;
            fp[1] = 0xFBu; // MPEG-1, Layer III, no CRC
            fp[2] = 0x00u; // bitrate_idx = 0 (free-format!), sr_idx = 0 (44100 Hz), padding = 0
            fp[3] = 0xC0u; // Mono
        }
        const MemoryReader free_r(free_mp3);
        TEST_CHECK(is_mp3(free_r));
        auto hdr = read_mp3_header(free_r);
        TEST_CHECK(hdr.is_ok() && hdr->info.channels == 1u && hdr->info.sample_rate == 44100.0);
        auto dec = decode_mp3(free_r);
        TEST_CHECK(dec.is_ok() && dec->frames == 3u * 1152u && dec->channels == 1u);
    }

    // 3. MPEG-1 Layer I frame sniffing & decoding (384 samples/frame)
    {
        // MPEG-1 Layer I (layer=3 -> 0xFF 0xFF), 128 kbps (bitrate_idx=4), 48000 Hz (sr_idx=1), mono:
        // frame_size = ((384 * 128 * 125) / 48000) & ~3 = 128 bytes
        const usize fsz = 128u;
        Array<u8> mp1(fsz * 2u, u8{0});
        for (usize f = 0; f < 2u; ++f) {
            u8* fp = mp1.data() + f * fsz;
            fp[0] = 0xFFu;
            fp[1] = 0xFFu; // MPEG-1, Layer I, no CRC
            fp[2] = 0x44u; // bitrate_idx = 4 (128 kbps), sr_idx = 1 (48000 Hz), pad = 0
            fp[3] = 0xC0u; // Mono
        }
        const MemoryReader mp1_r(mp1);
        TEST_CHECK(is_mp3(mp1_r));
        auto hdr = read_mp3_header(mp1_r);
        TEST_CHECK(hdr.is_ok() && hdr->info.compression_method == "MPEG Layer I" && hdr->info.sample_rate == 48000.0);
        auto dec = decode_mp3(mp1_r);
        TEST_CHECK(dec.is_ok() && dec->frames == 2u * 384u && dec->channels == 1u);
    }
}

// ============================================================================
// 9. Streaming ByteReader, Header API, Zero-Copy decode_*_into, RF64, SEEKTABLE
// ============================================================================
void test_streaming_and_headers() {
    // (A) WAV: 100k-frame stereo 16-bit (~400 KB) — header + middle slice + zero-copy decode_wav_into
    {
        const u64 N = 100000ULL;
        Array<f64> sig(keel::as<usize>(N * 3ULL)); // 3-channel Planar (tests 3-ch fast path too!)
        for (u64 t = 0; t < N; ++t) {
            sig[keel::as<usize>(0ULL * N + t)] = 0.5 * keel::sin(2.0 * kPi * 1000.0 * keel::as<f64>(t) / 48000.0);
            sig[keel::as<usize>(1ULL * N + t)] = -0.25 * keel::cos(2.0 * kPi * 500.0 * keel::as<f64>(t) / 48000.0);
            sig[keel::as<usize>(2ULL * N + t)] = 0.125;
        }
        auto wav = encode_wav(AudioView::from_f64(sig, N, 3, 48000.0, ChannelLayout::Planar),
                              AudioEncodeOptions{.bits_per_sample = 16, .title = "TriMic", .artist = "Array"});
        TEST_CHECK(wav.is_ok() && wav->size() > 600000u);

        CountingByteReader cr(*wav);
        auto hdr_fast = read_wav_header(cr, AudioHeaderOptions{.read_metadata = false});
        TEST_CHECK(hdr_fast.is_ok() && hdr_fast->info.total_frames == N && hdr_fast->frame_stride == 6u);
        TEST_CHECK(hdr_fast->info.metadata.title.empty());
        TEST_CHECK(cr.bytes_read() < 128ULL); // Never scans 600 KB payload!

        cr.reset_counts();
        auto hdr_meta = read_wav_header(cr, AudioHeaderOptions{.read_metadata = true});
        TEST_CHECK(hdr_meta.is_ok() && hdr_meta->info.metadata.title == "TriMic" &&
                   hdr_meta->info.metadata.artist == "Array");
        TEST_CHECK(cr.bytes_read() < 512ULL); // Jumps straight over 600 KB data chunk to LIST INFO!

        // Decode 200 frames in the middle via streaming CountingByteReader and verify exact byte budget + parity
        cr.reset_counts();
        const AudioDecodeOptions slice_opts{
            .start_frame = 50000ULL,
            .end_frame = 50200ULL,
            .read_metadata = false,
            .layout = ChannelLayout::Planar,
        };
        auto dec_stream = decode_wav(cr, *hdr_fast, slice_opts);
        TEST_CHECK(dec_stream.is_ok() && dec_stream->frames == 200ULL && dec_stream->channels == 3u);
        TEST_CHECK(cr.bytes_read() == 200ULL * 6ULL); // Literally ONLY the 1200 raw bytes of the slice!

        auto dec_mem = decode_wav(MemoryReader(*wav), slice_opts);
        TEST_CHECK(dec_mem.is_ok());
        TEST_CHECK(ArrayRef<u8>(dec_stream->data) == ArrayRef<u8>(dec_mem->data));

        // Zero-copy decode_wav_into directly into caller Array<f64>
        Array<f64> direct_out;
        auto alloc_fn = [&](u64 frames, u32 ch, SampleFormat st) -> Result<MutArrayRef<u8>> {
            TEST_CHECK(frames == 200ULL && ch == 3u && st == SampleFormat::F64);
            direct_out.resize(keel::as<usize>(frames * ch));
            return MutArrayRef<u8>(reinterpret_cast<u8*>(direct_out.data()), direct_out.size() * sizeof(f64));
        };
        cr.reset_counts();
        auto dec_info = decode_wav_into(cr, *hdr_fast, slice_opts, AudioOutputAllocFn(alloc_fn));
        TEST_CHECK(dec_info.is_ok() && dec_info->frames == 200ULL && cr.bytes_read() == 1200ULL);
        TEST_CHECK(ArrayRef<f64>(direct_out) == ArrayRef<f64>(dec_mem->samples_f64()));
    }

    // (B) RF64 WAV container (64-bit ds64 sizes + 0xFFFFFFFF sentinels)
    {
        Array<u8> rf64;
        auto push_u16 = [&](u16 v) {
            rf64.push_back(keel::as<u8>(v & 0xFFu));
            rf64.push_back(keel::as<u8>((v >> 8) & 0xFFu));
        };
        auto push_u32 = [&](u32 v) {
            rf64.push_back(keel::as<u8>(v & 0xFFu));
            rf64.push_back(keel::as<u8>((v >> 8) & 0xFFu));
            rf64.push_back(keel::as<u8>((v >> 16) & 0xFFu));
            rf64.push_back(keel::as<u8>((v >> 24) & 0xFFu));
        };
        auto push_u64 = [&](u64 v) {
            push_u32(keel::as<u32>(v & 0xFFFFFFFFULL));
            push_u32(keel::as<u32>(v >> 32));
        };
        auto push_fcc = [&](const char (&s)[5]) {
            rf64.append(ArrayRef<u8>(reinterpret_cast<const u8*>(s), 4));
        };
        push_fcc("RF64");
        push_u32(0xFFFFFFFFu);
        push_fcc("WAVE");
        push_fcc("ds64");
        push_u32(28u);
        push_u64(84ULL); // riff_size64
        push_u64(8ULL);  // data_size64 = 4 samples * 2 bytes
        push_u64(4ULL);  // sample_count64
        push_u32(0u);    // table_len
        push_fcc("fmt ");
        push_u32(16u);
        push_u16(1u);     // PCM
        push_u16(1u);     // Mono
        push_u32(48000u); // Fs
        push_u32(96000u); // byteRate
        push_u16(2u);     // blockAlign
        push_u16(16u);    // bps
        push_fcc("data");
        push_u32(0xFFFFFFFFu); // sentinel resolved via ds64!
        push_u16(keel::as<u16>(i16{8192}));
        push_u16(keel::as<u16>(i16{-8192}));
        push_u16(keel::as<u16>(i16{16384}));
        push_u16(keel::as<u16>(i16{-16384}));

        CountingByteReader cr(rf64);
        TEST_CHECK(is_wav(cr));
        auto hdr = read_wav_header(cr);
        TEST_CHECK(hdr.is_ok() && hdr->is_rf64 && hdr->data_size == 8ULL && hdr->info.total_frames == 4ULL);
        auto dec = decode_wav(cr, *hdr, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && dec->frames == 4ULL && dec->samples_i16()[0] == 8192 &&
                   dec->samples_i16()[3] == -16384);
    }

    // (C) AIFF & AU streaming: verify header + middle slice read only the slice bytes
    {
        const u64 N = 30000ULL;
        Array<f64> sig(keel::as<usize>(N * 2ULL), 0.35);
        for (u64 t = 0; t < N; ++t) {
            sig[keel::as<usize>(t * 2ULL + 0ULL)] = 0.5 * keel::sin(2.0 * kPi * 440.0 * keel::as<f64>(t) / 48000.0);
        }
        const AudioView v = AudioView::from_f64(sig, N, 2, 48000.0, ChannelLayout::Interleaved);

        auto aiff = encode_aiff(v, AudioEncodeOptions{.bits_per_sample = 16, .title = "StreamAiff"});
        TEST_CHECK(aiff.is_ok() && aiff->size() > 120000u);
        CountingByteReader cra(*aiff);
        auto ahdr = read_aiff_header(cra, AudioHeaderOptions{.read_metadata = false});
        TEST_CHECK(ahdr.is_ok() && ahdr->info.total_frames == N && cra.bytes_read() < 128ULL);
        cra.reset_counts();
        const AudioDecodeOptions opts{.start_frame = 15000ULL, .end_frame = 15100ULL, .read_metadata = false};
        auto a_str = decode_aiff(cra, *ahdr, opts);
        auto a_mem = decode_aiff(MemoryReader(*aiff), opts);
        TEST_CHECK(a_str.is_ok() && a_mem.is_ok() && cra.bytes_read() == 100ULL * 4ULL);
        TEST_CHECK(ArrayRef<u8>(a_str->data) == ArrayRef<u8>(a_mem->data));

        auto au = encode_au(v, AudioEncodeOptions{.bits_per_sample = 16, .comment = "StreamAu"});
        TEST_CHECK(au.is_ok() && au->size() > 120000u);
        CountingByteReader cru(*au);
        auto uhdr = read_au_header(cru, AudioHeaderOptions{.read_metadata = false});
        TEST_CHECK(uhdr.is_ok() && uhdr->info.total_frames == N && cru.bytes_read() == 24ULL);
        cru.reset_counts();
        auto u_str = decode_au(cru, *uhdr, opts);
        auto u_mem = decode_au(MemoryReader(*au), opts);
        TEST_CHECK(u_str.is_ok() && u_mem.is_ok() && cru.bytes_read() == 100ULL * 4ULL);
        TEST_CHECK(ArrayRef<u8>(u_str->data) == ArrayRef<u8>(u_mem->data));
    }

    // (D) FLAC streaming + SEEKTABLE (type 3): seeking to frame 3 skips frames 0..2 completely!
    {
        const u32 block_sz = 64u;
        const u32 num_frames_cnt = 4u;
        const u32 total = block_sz * num_frames_cnt;

        // First encode 4 frames into a temporary buffer to measure exact relative frame offsets
        FlacBitWriter frames_bw;
        u64 rel_offsets[4]{};
        for (u32 f = 0; f < num_frames_cnt; ++f) {
            rel_offsets[f] = keel::as<u64>(frames_bw.byte_offset());
            const usize fstart = write_flac_frame_header(frames_bw, f, block_sz, 0u); // Mono
            frames_bw.write_bits(0, 1);
            frames_bw.write_bits(1u, 6); // Verbatim
            frames_bw.write_bits(0, 1);
            for (u32 i = 0; i < block_sz; ++i) {
                const i16 val = keel::as<i16>(keel::as<i32>(f * block_sz + i) * 100 - 12000);
                frames_bw.write_signed_bits(val, 16);
            }
            frames_bw.write_crc16_from(fstart);
        }
        Array<u8> audio_frames = frames_bw.finish();

        // Build complete FLAC with STREAMINFO (not last) + SEEKTABLE (last, type 3, 4 * 18 = 72 bytes)
        FlacBitWriter full_bw;
        full_bw.write_bytes("fLaC", 4);
        full_bw.write_bits(0x00u, 8); // not last, STREAMINFO
        full_bw.write_bits(34u, 24);
        full_bw.write_bits(block_sz, 16);
        full_bw.write_bits(block_sz, 16);
        full_bw.write_bits(0, 24);
        full_bw.write_bits(0, 24);
        full_bw.write_bits(44100u, 20);
        full_bw.write_bits(0u, 3);  // 1 channel
        full_bw.write_bits(15u, 5); // 16 bps
        full_bw.write_bits(total, 36);
        for (i32 i = 0; i < 16; ++i) full_bw.write_bits(0, 8);

        full_bw.write_bits(0x83u, 8); // is_last = 1, block_type = 3 (SEEKTABLE)
        full_bw.write_bits(num_frames_cnt * 18u, 24);
        for (u32 f = 0; f < num_frames_cnt; ++f) {
            full_bw.write_bits(keel::as<u64>(f) * keel::as<u64>(block_sz), 64);
            full_bw.write_bits(rel_offsets[f], 64);
            full_bw.write_bits(block_sz, 16);
        }
        full_bw.write_bytes(audio_frames.data(), audio_frames.size());
        Array<u8> flac_st = full_bw.finish();

        CountingByteReader crf(flac_st);
        auto fhdr = read_flac_header(crf);
        TEST_CHECK(fhdr.is_ok() && fhdr->seek_points.size() == 4u);
        TEST_CHECK(crf.bytes_read() == fhdr->audio_offset); // Read ONLY headers, 0 audio bytes!

        crf.reset_counts();
        const AudioDecodeOptions opts{.start_frame = 192ULL, .end_frame = 256ULL, .native_sample_type = true};
        auto f_str = decode_flac(crf, *fhdr, opts);
        auto f_mem = decode_flac(MemoryReader(flac_st), opts);
        TEST_CHECK(f_str.is_ok() && f_mem.is_ok() && f_str->frames == 64ULL);
        TEST_CHECK(ArrayRef<u8>(f_str->data) == ArrayRef<u8>(f_mem->data));
        // Must have jumped directly to frame 3 via SEEKTABLE (reading only ~1/4 of audio payload!)
        TEST_CHECK(crf.bytes_read() <= audio_frames.size() - rel_offsets[3]);
    }

    // (E) MP3 streaming: skips 64 KB APIC cover-art frame in ID3v2 and stops early with Xing VBR!
    {
        Array<u8> id3_frames;
        const u8 tit2[] = {0, 'S', 't', 'r', 'e', 'a', 'm', 'M', 'P', '3'};
        Array<u8> big_apic(65536u, u8{0xABu});
        append_id3v23_frame(id3_frames, "TIT2", tit2);
        append_id3v23_frame(id3_frames, "APIC", big_apic);

        Array<u8> mp3;
        mp3.append(ArrayRef<u8>(reinterpret_cast<const u8*>("ID3"), 3));
        mp3.push_back(3u);
        mp3.push_back(0u);
        mp3.push_back(0u);
        const u32 tag_sz = keel::as<u32>(id3_frames.size());
        mp3.push_back(keel::as<u8>((tag_sz >> 21) & 0x7Fu));
        mp3.push_back(keel::as<u8>((tag_sz >> 14) & 0x7Fu));
        mp3.push_back(keel::as<u8>((tag_sz >> 7) & 0x7Fu));
        mp3.push_back(keel::as<u8>(tag_sz & 0x7Fu));
        mp3.append(id3_frames);

        const usize frame_size = 417u;
        const u32 audio_frame_count = 300u; // ~125 KB of MP3 frames
        Array<u8> xing(frame_size, u8{0});
        xing[0] = 0xFFu;
        xing[1] = 0xFBu;
        xing[2] = 0x90u;
        xing[3] = 0x40u;
        keel::mem_copy(xing.data() + 36, "Xing", 4);
        xing[43] = 0x01u; // frames flag
        xing[46] = keel::as<u8>((audio_frame_count >> 8) & 0xFFu);
        xing[47] = keel::as<u8>(audio_frame_count & 0xFFu);
        mp3.append(xing);

        Array<u8> one_frame(frame_size, u8{0});
        one_frame[0] = 0xFFu;
        one_frame[1] = 0xFBu;
        one_frame[2] = 0x90u;
        one_frame[3] = 0x40u;
        for (u32 f = 0; f < audio_frame_count; ++f) {
            mp3.append(one_frame);
        }

        CountingByteReader crm(mp3);
        auto mhdr = read_mp3_header(crm, AudioHeaderOptions{.read_metadata = true});
        TEST_CHECK(mhdr.is_ok() && mhdr->info.metadata.title == "StreamMP3" && mhdr->has_vbr_frames &&
                   mhdr->vbr_total_frames == audio_frame_count);
        // Skipped 64 KB APIC + skipped 125 KB audio frames!
        TEST_CHECK(crm.bytes_read() < 20000ULL);

        crm.reset_counts();
        const AudioDecodeOptions opts{.start_frame = 0ULL, .end_frame = 1152ULL, .read_metadata = false};
        auto m_str = decode_mp3(crm, *mhdr, opts);
        auto m_mem = decode_mp3(MemoryReader(mp3), opts);
        TEST_CHECK(m_str.is_ok() && m_mem.is_ok() && m_str->frames == 1152ULL);
        TEST_CHECK(ArrayRef<u8>(m_str->data) == ArrayRef<u8>(m_mem->data));
        // Stopped early after 1st frame instead of reading all 125 KB of frames!
        TEST_CHECK(crm.bytes_read() <= 64ULL * 1024ULL);
    }

    // (F) MIDI: read_midi_header reads <= 14 bytes; streaming read_midi_info/decode_midi match MemoryReader
    {
        const MidiNote notes[] = {
            MidiNote{.track = 0, .channel = 0, .note_number = 60, .velocity = 100, .start_time_sec = 0.0, .end_time_sec = 0.5},
            MidiNote{.track = 0, .channel = 1, .note_number = 67, .velocity = 95, .start_time_sec = 0.5, .end_time_sec = 1.0},
        };
        auto mid = encode_midi(notes);
        TEST_CHECK(mid.is_ok());

        CountingByteReader crmid(*mid);
        auto mhdr = read_midi_header(crmid);
        TEST_CHECK(mhdr.is_ok() && mhdr->num_tracks == 1u && crmid.bytes_read() <= 14ULL);

        auto mi_str = read_midi_info(crmid);
        auto mi_mem = read_midi_info(MemoryReader(*mid));
        TEST_CHECK(mi_str.is_ok() && mi_mem.is_ok() && mi_str->total_notes == mi_mem->total_notes);

        auto mn_str = decode_midi(crmid);
        auto mn_mem = decode_midi(MemoryReader(*mid));
        TEST_CHECK(mn_str.is_ok() && mn_mem.is_ok() && mn_str->size() == mn_mem->size());
    }

    // (G) Direct ByteRef overloads & SampleFormat::I24 round-trip
    {
        TEST_CHECK(sample_format_bytes(SampleFormat::I24) == 3u);
        TEST_CHECK(sample_format_name(SampleFormat::I24) == "i24");

        // Packed 24-bit LE stereo frame: +4194304 (+0.5) and -4194304 (-0.5)
        const StaticArray<u8, 6> packed_i24 = {0x00u, 0x00u, 0x40u, 0x00u, 0x00u, 0xC0u};
        const AudioView v_i24 = AudioView::from_i24(packed_i24, 1ULL, 2u, 48000.0);
        auto wav24 = encode_wav(v_i24, AudioEncodeOptions{.bits_per_sample = 24u});
        TEST_CHECK(wav24.is_ok());
        TEST_CHECK(is_wav(*wav24));
        TEST_CHECK(sniff_audio_format(*wav24) == AudioFormat::Wav);
        auto hdr24 = read_audio_header(*wav24);
        TEST_CHECK(hdr24.is_ok() && hdr24->info.bits_per_sample == 24u);
        auto dec24 = decode_audio(*wav24);
        TEST_CHECK(dec24.is_ok() && dec24->frames == 1ULL && dec24->channels == 2u);
        TEST_CHECK(near_f64(dec24->samples_f64()[0], 0.5, 1e-6));
        TEST_CHECK(near_f64(dec24->samples_f64()[1], -0.5, 1e-6));

        const MidiNote mnote{.track = 0u, .channel = 0u, .note_number = 60u, .velocity = 100u,
                             .start_time_sec = 0.0, .end_time_sec = 0.5};
        auto mid_bytes = encode_midi(ArrayRef<MidiNote>(&mnote, 1u));
        TEST_CHECK(mid_bytes.is_ok() && is_midi(*mid_bytes));
        TEST_CHECK(read_midi_header(*mid_bytes).is_ok());
        auto mid_dec = decode_midi(*mid_bytes);
        TEST_CHECK(mid_dec.is_ok() && mid_dec->size() == 1u);
    }
}

// ============================================================================
// 10. Broadcast & Apple Containers: RF64, BW64, Wave64, CAF (LE/BE/-1), RawPCM
// ============================================================================
void test_broadcast_and_apple_containers() {
    const u64 frames = 257ULL; // Odd frame count to exercise 2-byte and 8-byte alignment padding
    const f64 fs = 48000.0;
    Array<f64> stereo_in(keel::as<usize>(frames * 2ULL));
    for (u64 t = 0ULL; t < frames; ++t) {
        stereo_in[keel::as<usize>(t * 2ULL + 0ULL)] = 0.75 * keel::sin(kTau * 440.0 * keel::as<f64>(t) / fs);
        stereo_in[keel::as<usize>(t * 2ULL + 1ULL)] = -0.60 * keel::cos(kTau * 1000.0 * keel::as<f64>(t) / fs);
    }
    const AudioView view = AudioView::from_f64(stereo_in, frames, 2u, fs, ChannelLayout::Interleaved);

    // (A) RF64 & EBU BW64 round-trip + metadata + streaming slice
    for (AudioFormat bfmt : {AudioFormat::Rf64, AudioFormat::Bw64}) {
        auto enc24 = encode_audio(view, bfmt,
                                  AudioEncodeOptions{
                                      .bits_per_sample = 24u,
                                      .title = "Broadcast Master",
                                      .artist = "EBU Tech",
                                      .comment = "ITU-R BS.2088",
                                  });
        TEST_CHECK(enc24.is_ok());
        TEST_CHECK(sniff_audio_format(*enc24) == bfmt);
        TEST_CHECK(is_wav(*enc24));
        if (bfmt == AudioFormat::Rf64) {
            TEST_CHECK(is_rf64(*enc24) && !is_bw64(*enc24));
        } else {
            TEST_CHECK(is_bw64(*enc24) && !is_rf64(*enc24));
        }

        CountingByteReader cr(*enc24);
        auto whdr = read_wav_header(cr);
        TEST_CHECK(whdr.is_ok() && whdr->info.format == bfmt);
        TEST_CHECK((bfmt == AudioFormat::Rf64) ? whdr->is_rf64 : whdr->is_bw64);
        TEST_CHECK(whdr->info.total_frames == frames && whdr->info.bits_per_sample == 24u);
        TEST_CHECK(whdr->info.metadata.title == "Broadcast Master" && whdr->info.metadata.artist == "EBU Tech" &&
                   whdr->info.metadata.comment == "ITU-R BS.2088");

        auto ghdr = read_audio_header(cr);
        TEST_CHECK(ghdr.is_ok() && ghdr->info.format == bfmt && ghdr->is_seekable);

        auto dec = decode_audio(cr);
        TEST_CHECK(dec.is_ok() && dec->frames == frames && dec->channels == 2u);
        for (usize i = 0u; i < stereo_in.size(); ++i) {
            TEST_CHECK(near_f64(dec->samples_f64()[i], stereo_in[i], 1e-6));
        }
    }

    // (B) Sony Wave64 (.w64) across 8/16/24/32-int and 32/64-float + 8-byte chunk alignment + metadata
    const u16 w64_depths[] = {8u, 16u, 24u, 32u, 32u, 64u};
    const bool w64_floats[] = {false, false, false, false, true, true};
    for (usize idx = 0u; idx < 6u; ++idx) {
        const u16 bps = w64_depths[idx];
        const bool flt = w64_floats[idx];
        auto w64_bytes = encode_w64(view,
                                    AudioEncodeOptions{
                                        .bits_per_sample = bps,
                                        .float_samples = flt,
                                        .title = "Sony Wave64",
                                        .artist = "Sonic Foundry",
                                        .comment = "64-bit GUID container",
                                    });
        TEST_CHECK(w64_bytes.is_ok() && (w64_bytes->size() & 7u) == 0u);
        TEST_CHECK(is_w64(*w64_bytes) && sniff_audio_format(*w64_bytes) == AudioFormat::W64);

        auto wh = read_w64_header(*w64_bytes);
        TEST_CHECK(wh.is_ok() && wh->info.format == AudioFormat::W64 && wh->info.total_frames == frames);
        TEST_CHECK(wh->info.metadata.title == "Sony Wave64" && wh->info.metadata.artist == "Sonic Foundry");

        auto ah = read_audio_header(*w64_bytes);
        TEST_CHECK(ah.is_ok() && ah->info.format == AudioFormat::W64 && ah->is_seekable);

        auto dec = decode_audio(*w64_bytes, AudioDecodeOptions{.layout = ChannelLayout::Planar});
        TEST_CHECK(dec.is_ok() && dec->frames == frames && dec->channels == 2u);
        const f64 tol = (bps == 8u) ? 0.02 : ((bps == 16u) ? 1e-4 : 1e-6);
        for (u64 t = 0ULL; t < frames; ++t) {
            TEST_CHECK(near_f64(dec->samples_f64()[keel::as<usize>(t)], stereo_in[keel::as<usize>(t * 2ULL)], tol));
            TEST_CHECK(near_f64(dec->samples_f64()[keel::as<usize>(frames + t)],
                                stereo_in[keel::as<usize>(t * 2ULL + 1ULL)], tol));
        }

        auto dec_nat = decode_w64(*w64_bytes, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec_nat.is_ok() && dec_nat->frames == frames);
    }

    // (C) Apple CAF (.caf): both LE and BE across 8/16/24/32-int and 32/64-float + 'info' metadata + mChunkSize == -1
    for (bool be : {false, true}) {
        const u16 caf_depths[] = {8u, 16u, 24u, 32u, 32u, 64u};
        const bool caf_floats[] = {false, false, false, false, true, true};
        for (usize idx = 0u; idx < 6u; ++idx) {
            const u16 bps = caf_depths[idx];
            const bool flt = caf_floats[idx];
            auto caf_bytes = encode_caf(view,
                                        AudioEncodeOptions{
                                            .bits_per_sample = bps,
                                            .float_samples = flt,
                                            .title = "CoreAudio Track",
                                            .artist = "Apple CAF",
                                            .comment = "Endian Test",
                                            .big_endian = be,
                                        });
            TEST_CHECK(caf_bytes.is_ok());
            TEST_CHECK(is_caf(*caf_bytes) && sniff_audio_format(*caf_bytes) == AudioFormat::Caf);

            auto chdr = read_caf_header(*caf_bytes);
            TEST_CHECK(chdr.is_ok() && chdr->info.format == AudioFormat::Caf && chdr->info.total_frames == frames);
            TEST_CHECK(chdr->is_float == flt && chdr->is_little_endian == (!be) && !chdr->unknown_data_size);
            TEST_CHECK(chdr->info.metadata.title == "CoreAudio Track" && chdr->info.metadata.artist == "Apple CAF" &&
                       chdr->info.metadata.comment == "Endian Test");

            auto dec_f64 = decode_audio(*caf_bytes);
            TEST_CHECK(dec_f64.is_ok() && dec_f64->frames == frames);
            const f64 tol = (bps == 8u) ? 0.02 : ((bps == 16u) ? 1e-4 : 1e-6);
            for (usize i = 0u; i < stereo_in.size(); ++i) {
                TEST_CHECK(near_f64(dec_f64->samples_f64()[i], stereo_in[i], tol));
            }

            auto dec_nat = decode_caf(*caf_bytes, AudioDecodeOptions{.native_sample_type = true});
            TEST_CHECK(dec_nat.is_ok() && dec_nat->frames == frames);
        }
    }

    // CAF unknown-size 'data' chunk (mChunkSize == -1 until EOF)
    {
        auto caf_unk = encode_caf(view, AudioEncodeOptions{.bits_per_sample = 24u, .big_endian = true});
        TEST_CHECK(caf_unk.is_ok());
        // Locate 'data' chunk header and overwrite its 8-byte mChunkSize with -1 (0xFFFFFFFFFFFFFFFF)
        bool patched = false;
        for (usize pos = 8u; pos + 16u <= caf_unk->size();) {
            const u8* p = caf_unk->data() + pos;
            const u64 csz = (keel::as<u64>(p[4]) << 56) | (keel::as<u64>(p[5]) << 48) | (keel::as<u64>(p[6]) << 40) |
                            (keel::as<u64>(p[7]) << 32) | (keel::as<u64>(p[8]) << 24) | (keel::as<u64>(p[9]) << 16) |
                            (keel::as<u64>(p[10]) << 8) | keel::as<u64>(p[11]);
            if (mem_eq(p, "data", 4)) {
                for (usize k = 4u; k < 12u; ++k) {
                    (*caf_unk)[pos + k] = 0xFFu;
                }
                patched = true;
                break;
            }
            pos += 12u + keel::as<usize>(csz);
        }
        TEST_CHECK(patched);
        auto chdr = read_caf_header(*caf_unk);
        TEST_CHECK(chdr.is_ok() && chdr->unknown_data_size && chdr->info.total_frames == frames);
        auto dec = decode_audio(*caf_unk);
        TEST_CHECK(dec.is_ok() && dec->frames == frames);
        for (usize i = 0u; i < stereo_in.size(); ++i) {
            TEST_CHECK(near_f64(dec->samples_f64()[i], stereo_in[i], 1e-6));
        }
    }

    // (D) Headerless RawPCM across all SampleFormats + LE & BE
    const SampleFormat raw_types[] = {SampleFormat::U8,  SampleFormat::I8,  SampleFormat::I16, SampleFormat::I24,
                                      SampleFormat::I32, SampleFormat::F32, SampleFormat::F64};
    for (SampleFormat st : raw_types) {
        for (bool be : {false, true}) {
            const RawPcmFormat rfmt{.sample_rate = 96000.0, .channels = 2u, .sample_type = st, .big_endian = be};
            auto raw_bytes = encode_raw_pcm(view, rfmt);
            TEST_CHECK(raw_bytes.is_ok() &&
                       raw_bytes->size() == keel::as<usize>(frames) * 2u * sample_format_bytes(st));

            auto dec_f64 = decode_raw_pcm(*raw_bytes, rfmt);
            TEST_CHECK(dec_f64.is_ok() && dec_f64->frames == frames && dec_f64->sample_rate == 96000.0);
            const f64 tol = (st == SampleFormat::U8 || st == SampleFormat::I8)
                                ? 0.02
                                : ((st == SampleFormat::I16) ? 1e-4 : 1e-6);
            for (usize i = 0u; i < stereo_in.size(); ++i) {
                TEST_CHECK(near_f64(dec_f64->samples_f64()[i], stereo_in[i], tol));
            }

            auto dec_nat = decode_raw_pcm(*raw_bytes, rfmt,
                                          AudioDecodeOptions{.start_frame = 10ULL, .end_frame = 50ULL,
                                                             .native_sample_type = true});
            TEST_CHECK(dec_nat.is_ok() && dec_nat->frames == 40ULL);
        }
    }
}

// ============================================================================
// 11. Dithering (None vs Rectangular vs TriangularTpdf) Noise Floor & Spur Test
// ============================================================================
void test_dithering_quantization() {
    // Coherent -80 dBFS sine wave (amplitude 1e-4 -> ~3.28 LSB in 16-bit PCM) over N = 16384 samples
    constexpr usize kN = 16384u;
    constexpr usize kFundBin = 37u; // Odd prime -> coprime with 16384, harmonics 3..29 stay well below Nyquist
    constexpr f64 kAmp = 1e-4;      // -80 dBFS

    Array<f64> low_sine(kN);
    for (usize n = 0u; n < kN; ++n) {
        low_sine[n] = kAmp * keel::sin(kTau * keel::as<f64>((kFundBin * n) & (kN - 1u)) / keel::as<f64>(kN));
    }
    const AudioView view = AudioView::from_f64(low_sine, kN, 1u, 48000.0);

    auto wav_none = encode_wav(view, AudioEncodeOptions{.bits_per_sample = 16u, .dither = DitherMode::None});
    auto wav_rpdf = encode_wav(
        view, AudioEncodeOptions{.bits_per_sample = 16u, .dither = DitherMode::Rectangular, .dither_seed = 12345ULL});
    auto wav_tpdf = encode_wav(view, AudioEncodeOptions{.bits_per_sample = 16u,
                                                        .dither = DitherMode::TriangularTpdf,
                                                        .dither_seed = 12345ULL});
    auto wav_tpdf_same = encode_wav(view, AudioEncodeOptions{.bits_per_sample = 16u,
                                                             .dither = DitherMode::TriangularTpdf,
                                                             .dither_seed = 12345ULL});
    auto wav_tpdf_diff = encode_wav(view, AudioEncodeOptions{.bits_per_sample = 16u,
                                                             .dither = DitherMode::TriangularTpdf,
                                                             .dither_seed = 99999ULL});
    TEST_CHECK(wav_none.is_ok() && wav_rpdf.is_ok() && wav_tpdf.is_ok());
    // Deterministic seed check
    TEST_CHECK(wav_tpdf->as_ref() == wav_tpdf_same->as_ref());
    TEST_CHECK(wav_tpdf->as_ref() != wav_tpdf_diff->as_ref());

    auto dec_none = decode_wav(*wav_none, AudioDecodeOptions{.native_sample_type = true});
    auto dec_rpdf = decode_wav(*wav_rpdf, AudioDecodeOptions{.native_sample_type = true});
    auto dec_tpdf = decode_wav(*wav_tpdf, AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(dec_none.is_ok() && dec_rpdf.is_ok() && dec_tpdf.is_ok());

    auto measure_dft_bin_power = [&](ArrayRef<i16> q, usize bin) -> f64 {
        f64 re = 0.0;
        f64 im = 0.0;
        const f64 scale = 1.0 / 32767.0;
        for (usize n = 0u; n < kN; ++n) {
            const f64 x = keel::as<f64>(q[n]) * scale;
            const f64 ang = kTau * keel::as<f64>((bin * n) & (kN - 1u)) / keel::as<f64>(kN);
            re += x * keel::cos(ang);
            im -= x * keel::sin(ang);
        }
        const f64 mag = (2.0 / keel::as<f64>(kN)) * keel::hypot(re, im);
        return mag * mag;
    };

    // Fundamental at kFundBin must remain accurately at -80 dBFS
    const f64 fund_tpdf_db = 10.0 * keel::log10(measure_dft_bin_power(dec_tpdf->samples_i16(), kFundBin) + 1e-30);
    TEST_CHECK(near_f64(fund_tpdf_db, -80.0, 0.5));

    // Measure odd-harmonic distortion spurs (3rd..29th harmonics)
    f64 max_spur_none_db = -200.0;
    f64 max_spur_tpdf_db = -200.0;
    f64 harmonic_power_none = 0.0;
    f64 harmonic_power_tpdf = 0.0;
    for (usize h = 3u; h <= 29u; h += 2u) {
        const usize hbin = h * kFundBin;
        const f64 p_none = measure_dft_bin_power(dec_none->samples_i16(), hbin);
        const f64 p_tpdf = measure_dft_bin_power(dec_tpdf->samples_i16(), hbin);
        harmonic_power_none += p_none;
        harmonic_power_tpdf += p_tpdf;
        const f64 db_none = 10.0 * keel::log10(p_none + 1e-30);
        const f64 db_tpdf = 10.0 * keel::log10(p_tpdf + 1e-30);
        if (db_none > max_spur_none_db) max_spur_none_db = db_none;
        if (db_tpdf > max_spur_tpdf_db) max_spur_tpdf_db = db_tpdf;
    }
    const f64 thd_none_db = 10.0 * keel::log10(harmonic_power_none + 1e-30);
    const f64 thd_tpdf_db = 10.0 * keel::log10(harmonic_power_tpdf + 1e-30);

    // Undithered staircase concentrates quantization distortion into odd harmonic spurs;
    // TPDF eliminates harmonic spurs into flat white noise (> 12 dB peak spur drop and > 15 dB harmonic power drop!)
    TEST_CHECK(max_spur_none_db > -112.0);
    TEST_CHECK(max_spur_tpdf_db < max_spur_none_db - 10.0);
    TEST_CHECK(thd_tpdf_db < thd_none_db - 15.0);

    // Verify theoretical total quantization error variance in LSB^2:
    // RPDF: E[e^2] = 1/12 + 1/12 = 1/6 (~0.1667 LSB^2)
    // TPDF: E[e^2] = 1/12 + 1/6  = 1/4 (0.2500 LSB^2)
    f64 var_rpdf = 0.0;
    f64 var_tpdf = 0.0;
    for (usize n = 0u; n < kN; ++n) {
        const f64 ideal_lsb = low_sine[n] * 32767.0;
        const f64 e_r = keel::as<f64>(dec_rpdf->samples_i16()[n]) - ideal_lsb;
        const f64 e_t = keel::as<f64>(dec_tpdf->samples_i16()[n]) - ideal_lsb;
        var_rpdf += e_r * e_r;
        var_tpdf += e_t * e_t;
    }
    var_rpdf /= keel::as<f64>(kN);
    var_tpdf /= keel::as<f64>(kN);
    TEST_CHECK(near_f64(var_rpdf, 1.0 / 6.0, 0.025));
    TEST_CHECK(near_f64(var_tpdf, 0.25, 0.03));

    // Verify integer-to-integer encoding never injects dither noise (remains 100% bit-exact)
    auto re_int = encode_wav(dec_tpdf->as_view(),
                             AudioEncodeOptions{.bits_per_sample = 16u, .dither = DitherMode::TriangularTpdf});
    auto dec_re_int = decode_wav(*re_int, AudioDecodeOptions{.native_sample_type = true});
    TEST_CHECK(dec_re_int.is_ok() && dec_re_int->samples_i16() == dec_tpdf->samples_i16());
}

// ============================================================================
// 12. Native Lossless FLAC Encoder (Constant, Fixed, LPC, Mid-Side, 8/16/24b, MD5)
// ============================================================================
void test_native_flac_encoder() {
    // Independent RFC 1321 MD5 verifier for checking STREAMINFO bytes [26..42)
    auto verify_md5_16le = [](ArrayRef<i16> pcm, ByteRef flac_stream) -> bool {
        if (flac_stream.size() < 42u) return false;
        static constexpr u32 kK[64] = {
            0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
            0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
            0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
            0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
            0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
            0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
            0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
            0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
        };
        static constexpr i32 kS[64] = {
            7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
            5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
        };
        Array<u8> msg;
        msg.reserve(pcm.size() * 2u + 72u);
        for (usize i = 0u; i < pcm.size(); ++i) {
            const u16 u = keel::as<u16>(pcm[i]);
            msg.push_back(keel::as<u8>(u & 0xFFu));
            msg.push_back(keel::as<u8>((u >> 8) & 0xFFu));
        }
        const u64 bit_len = keel::as<u64>(msg.size()) * 8ULL;
        msg.push_back(0x80u);
        while ((msg.size() & 63u) != 56u) {
            msg.push_back(0u);
        }
        for (u32 b = 0u; b < 8u; ++b) {
            msg.push_back(keel::as<u8>((bit_len >> (b * 8u)) & 0xFFULL));
        }

        u32 st[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
        for (usize off = 0u; off < msg.size(); off += 64u) {
            u32 m[16];
            for (usize i = 0u; i < 16u; ++i) {
                m[i] = read_le32(msg.data() + off + i * 4u);
            }
            u32 a = st[0], b = st[1], c = st[2], d = st[3];
            for (u32 i = 0u; i < 64u; ++i) {
                u32 f = 0u, g = 0u;
                if (i < 16u) { f = (b & c) | ((~b) & d); g = i; }
                else if (i < 32u) { f = (d & b) | ((~d) & c); g = (5u * i + 1u) & 15u; }
                else if (i < 48u) { f = b ^ c ^ d; g = (3u * i + 5u) & 15u; }
                else { f = c ^ (b | (~d)); g = (7u * i) & 15u; }
                const u32 tmp = d;
                d = c;
                c = b;
                b = b + rotl(a + f + kK[i] + m[g], kS[i]);
                a = tmp;
            }
            st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        }
        u8 expected[16];
        write_le32(expected + 0u, st[0]);
        write_le32(expected + 4u, st[1]);
        write_le32(expected + 8u, st[2]);
        write_le32(expected + 12u, st[3]);
        return mem_eq(expected, flac_stream.data() + 26u, 16u);
    };

    // (A) Silence / Constant subframe: extreme compression + bit-exact
    {
        Array<i16> silence(9000u, i16{42});
        auto enc = encode_flac(AudioView::from_i16(silence, 9000ULL, 1u, 44100.0),
                               AudioEncodeOptions{.bits_per_sample = 16u});
        TEST_CHECK(enc.is_ok() && enc->size() < 120u); // 18 KB PCM -> < 120 bytes!
        TEST_CHECK(verify_md5_16le(silence, *enc));
        auto dec = decode_flac(*enc, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && ArrayRef<i16>(dec->samples_i16()) == silence.as_ref());
    }

    // (B) White noise: clean Verbatim fallback + bit-exact across odd/even stereo values
    {
        constexpr usize kFrames = 5000u;
        Array<i16> noise(kFrames * 2u);
        u64 rng = 0x123456789ABCDEF0ULL;
        for (usize i = 0u; i < noise.size(); ++i) {
            rng ^= rng >> 12;
            rng ^= rng << 25;
            rng ^= rng >> 27;
            noise[i] = keel::as<i16>((rng * 0x2545F4914F6CDD1DULL) >> 48);
        }
        auto enc = encode_flac(AudioView::from_i16(noise, kFrames, 2u, 48000.0),
                               AudioEncodeOptions{.bits_per_sample = 16u});
        TEST_CHECK(enc.is_ok());
        TEST_CHECK(verify_md5_16le(noise, *enc));
        auto dec = decode_flac(*enc, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && ArrayRef<i16>(dec->samples_i16()) == noise.as_ref());
    }

    // (C) Correlated stereo speech/formant AR(4) + chirp signal (triggers Mid-Side + LPC + VORBIS_COMMENT)
    {
        constexpr usize kFrames = 10000u;
        Array<i16> stereo(kFrames * 2u);
        f64 y1 = 0.0, y2 = 0.0, y3 = 0.0, y4 = 0.0;
        u64 rng = 0xCAFEBABEULL;
        for (usize t = 0u; t < kFrames; ++t) {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            const f64 exc = ((keel::as<f64>(rng >> 40) / 16777216.0) - 0.5) * 400.0;
            // Resonant 4-pole vocal-tract-like AR filter + swept chirp
            const f64 chirp = 8000.0 * keel::sin(kTau * (200.0 + 0.08 * keel::as<f64>(t)) * keel::as<f64>(t) / 48000.0);
            const f64 y = exc + 1.35 * y1 - 0.92 * y2 + 0.42 * y3 - 0.15 * y4;
            y4 = y3; y3 = y2; y2 = y1; y1 = y;
            const i32 mid_s = keel::round_i32(keel::fmax(-28000.0, keel::fmin(28000.0, y + chirp)));
            const i32 side_s = keel::round_i32(120.0 * keel::sin(kTau * 330.0 * keel::as<f64>(t) / 48000.0));
            stereo[t * 2u + 0u] = keel::as<i16>(mid_s + side_s);
            stereo[t * 2u + 1u] = keel::as<i16>(mid_s - side_s);
        }

        const AudioView sv = AudioView::from_i16(stereo, kFrames, 2u, 48000.0);
        auto enc_l0 = encode_flac(sv, AudioEncodeOptions{.bits_per_sample = 16u, .flac_compression_level = 0u});
        auto enc_l8 = encode_flac(sv, AudioEncodeOptions{
                                          .bits_per_sample = 16u,
                                          .title = "LPC Lossless",
                                          .artist = "Keel FLAC",
                                          .comment = "RFC 9639 Encoder",
                                          .flac_compression_level = 8u,
                                      });
        TEST_CHECK(enc_l0.is_ok() && enc_l8.is_ok());
        // Raw PCM is 40,000 bytes; Mid-Side + LPC compresses below 50% and LPC beats Fixed-only level 0!
        TEST_CHECK(enc_l8->size() < 20000u && enc_l8->size() < enc_l0->size());
        TEST_CHECK(verify_md5_16le(stereo, *enc_l8));

        auto fhdr = read_flac_header(*enc_l8);
        TEST_CHECK(fhdr.is_ok() && fhdr->info.total_frames == kFrames && fhdr->min_frame_size > 0u &&
                   fhdr->max_frame_size >= fhdr->min_frame_size);
        TEST_CHECK(fhdr->info.metadata.title == "LPC Lossless" && fhdr->info.metadata.artist == "Keel FLAC" &&
                   fhdr->info.metadata.comment == "RFC 9639 Encoder");

        auto dec_l0 = decode_flac(*enc_l0, AudioDecodeOptions{.native_sample_type = true});
        auto dec_l8 = decode_flac(*enc_l8, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec_l0.is_ok() && ArrayRef<i16>(dec_l0->samples_i16()) == stereo.as_ref());
        TEST_CHECK(dec_l8.is_ok() && ArrayRef<i16>(dec_l8->samples_i16()) == stereo.as_ref());
    }

    // (D) 8-bit, 24-bit (including wasted LSBs), and 5.1 (6-channel) lossless round-trips
    {
        Array<i8> pcm8(1024u);
        for (usize i = 0u; i < pcm8.size(); ++i) {
            pcm8[i] = keel::as<i8>(keel::round_i32(100.0 * keel::sin(kTau * keel::as<f64>(i) / 64.0)));
        }
        auto enc8 = encode_flac(AudioView::from_i8(pcm8, 1024ULL, 1u, 22050.0),
                                AudioEncodeOptions{.bits_per_sample = 8u});
        TEST_CHECK(enc8.is_ok());
        auto dec8 = decode_flac(*enc8, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec8.is_ok() && ArrayRef<i8>(dec8->samples_i8()) == pcm8.as_ref());

        // 24-bit packed LE with 4 wasted LSBs on 6-channel 5.1 surround
        constexpr usize kF51 = 600u;
        Array<i32> expected24(kF51 * 6u);
        Array<u8> packed24(kF51 * 6u * 3u);
        for (usize f = 0u; f < kF51; ++f) {
            for (usize ch = 0u; ch < 6u; ++ch) {
                const i32 v = keel::round_i32(300000.0 * keel::sin(kTau * keel::as<f64>((ch + 1u) * f) / 120.0)) * 16;
                expected24[f * 6u + ch] = v;
                const u32 u = keel::as<u32>(v);
                const usize p = (f * 6u + ch) * 3u;
                packed24[p + 0u] = keel::as<u8>(u & 0xFFu);
                packed24[p + 1u] = keel::as<u8>((u >> 8) & 0xFFu);
                packed24[p + 2u] = keel::as<u8>((u >> 16) & 0xFFu);
            }
        }
        auto enc24 = encode_flac(AudioView::from_i24(packed24, kF51, 6u, 96000.0),
                                 AudioEncodeOptions{.bits_per_sample = 24u});
        TEST_CHECK(enc24.is_ok() && enc24->size() < packed24.size());
        auto dec24 = decode_flac(*enc24, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec24.is_ok() && dec24->channels == 6u && ArrayRef<i32>(dec24->samples_i32()) == expected24.as_ref());
    }
}

// ============================================================================
// 13. AudioStreamWriter (MemoryWriter, Disk I/O, Multi-Format, >4 GiB RF64 Upgrade)
// ============================================================================
class SparseHeaderCaptureWriter final : public ByteWriter {
public:
    [[nodiscard]] u64 position() const noexcept override { return m_pos; }

    [[nodiscard]] Error write(ByteRef data) override {
        if (m_pos < sizeof(m_hdr)) {
            const usize space = sizeof(m_hdr) - keel::as<usize>(m_pos);
            const usize n = (data.size() < space) ? data.size() : space;
            mem_copy(m_hdr + keel::as<usize>(m_pos), data.data(), n);
        }
        m_pos += keel::as<u64>(data.size());
        return Error::ok();
    }

    [[nodiscard]] bool supports_write_at() const noexcept override { return true; }

    [[nodiscard]] Error write_at(u64 offset, ByteRef data) override {
        if (offset > m_pos || keel::as<u64>(data.size()) > m_pos - offset) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        if (offset < sizeof(m_hdr)) {
            const usize space = sizeof(m_hdr) - keel::as<usize>(offset);
            const usize n = (data.size() < space) ? data.size() : space;
            mem_copy(m_hdr + keel::as<usize>(offset), data.data(), n);
        }
        return Error::ok();
    }

    [[nodiscard]] ByteRef header_bytes() const noexcept { return ByteRef(m_hdr, sizeof(m_hdr)); }

private:
    u8 m_hdr[128]{};
    u64 m_pos = 0ULL;
};

void test_audio_stream_writer() {
    // Build 5000 stereo frames in I16, then stream in 4 uneven chunks mixing sample types & layouts!
    constexpr usize kTotal = 5000u;
    Array<i16> full_i16(kTotal * 2u);
    for (usize t = 0u; t < kTotal; ++t) {
        full_i16[t * 2u + 0u] = keel::as<i16>(keel::round_i32(20000.0 * keel::sin(kTau * keel::as<f64>(t) / 100.0)));
        full_i16[t * 2u + 1u] = keel::as<i16>(keel::round_i32(15000.0 * keel::cos(kTau * keel::as<f64>(t) / 80.0)));
    }

    // Chunk 0: 333 frames I16 Interleaved
    const AudioView c0 = AudioView::from_i16(ArrayRef<i16>(full_i16.data(), 333u * 2u), 333ULL, 2u, 48000.0);
    // Chunk 1: 4100 frames I16 Planar (crosses 4096-frame FLAC block boundary!)
    Array<i16> c1_planar(4100u * 2u);
    for (usize t = 0u; t < 4100u; ++t) {
        c1_planar[t] = full_i16[(333u + t) * 2u + 0u];
        c1_planar[4100u + t] = full_i16[(333u + t) * 2u + 1u];
    }
    const AudioView c1 = AudioView::from_i16(c1_planar, 4100ULL, 2u, 48000.0, ChannelLayout::Planar);
    // Chunk 2: 0 frames (no-op safety)
    const AudioView c2 = AudioView::from_i16(ArrayRef<i16>{}, 0ULL, 2u, 48000.0);
    // Chunk 3: remaining 567 frames as F64 Interleaved
    Array<f64> c3_f64(567u * 2u);
    for (usize i = 0u; i < 567u * 2u; ++i) {
        c3_f64[i] = keel::as<f64>(full_i16[(4433u * 2u) + i]) / 32767.0;
    }
    const AudioView c3 = AudioView::from_f64(c3_f64, 567ULL, 2u, 48000.0);

    // (A) Stream into MemoryWriter across WAV, RF64, BW64, W64, CAF, AIFF, AU, RawPCM, and FLAC
    const AudioFormat stream_fmts[] = {AudioFormat::Wav,  AudioFormat::Rf64, AudioFormat::Bw64,
                                       AudioFormat::W64,  AudioFormat::Caf,  AudioFormat::Aiff,
                                       AudioFormat::Au,   AudioFormat::Flac, AudioFormat::RawPcm};
    for (AudioFormat fmt : stream_fmts) {
        Array<u8> mem_out;
        MemoryWriter mw(mem_out);
        auto sw_res = AudioStreamWriter::open_writer(mw, fmt, 2u, 48000.0,
                                                     AudioEncodeOptions{
                                                         .bits_per_sample = 16u,
                                                         .title = "StreamTitle",
                                                         .artist = "StreamArtist",
                                                         .comment = "StreamComment",
                                                     });
        TEST_CHECK(sw_res.is_ok());
        AudioStreamWriter sw = keel::move(*sw_res);
        TEST_CHECK(sw.write_frames(c0).is_ok());
        TEST_CHECK(sw.write_frames(c1).is_ok());
        TEST_CHECK(sw.write_frames(c2).is_ok());
        TEST_CHECK(sw.write_frames(c3).is_ok());
        TEST_CHECK(sw.frames_written() == kTotal);
        TEST_CHECK(sw.close().is_ok());

        if (fmt == AudioFormat::RawPcm) {
            auto dec = decode_raw_pcm(mem_out, RawPcmFormat{.sample_rate = 48000.0, .channels = 2u,
                                                            .sample_type = SampleFormat::I16},
                                      AudioDecodeOptions{.native_sample_type = true});
            TEST_CHECK(dec.is_ok() && ArrayRef<i16>(dec->samples_i16()) == full_i16.as_ref());
        } else {
            TEST_CHECK(sniff_audio_format(mem_out) == fmt);
            auto dec = decode_audio(mem_out, AudioDecodeOptions{.native_sample_type = true});
            TEST_CHECK(dec.is_ok() && dec->frames == kTotal && ArrayRef<i16>(dec->samples_i16()) == full_i16.as_ref());
            if (fmt != AudioFormat::Au) {
                TEST_CHECK(dec->metadata.title == "StreamTitle" && dec->metadata.artist == "StreamArtist");
            }
            TEST_CHECK(dec->metadata.comment == "StreamComment");
        }
    }

    // (B) Stream to disk files via open_file + write_audio (both fast non-atomic and atomic_write = true)
    auto tmp_dir_res = fs_temp_dir();
    TEST_CHECK(tmp_dir_res.is_ok());
    const StringRef exts[] = {".wav", ".rf64", ".bw64", ".w64", ".caf", ".aiff", ".au", ".flac", ".raw"};
    for (StringRef ext : exts) {
        String fname("keel_stream_test");
        fname.append(ext);
        const String fpath = path_join(*tmp_dir_res, fname.as_ref());

        for (bool atomic : {false, true}) {
            auto sw_res = AudioStreamWriter::open_file(
                fpath, AudioFormat::Unknown, 2u, 48000.0,
                AudioEncodeOptions{.bits_per_sample = 16u, .comment = "DiskStream", .atomic_write = atomic});
            TEST_CHECK(sw_res.is_ok());
            TEST_CHECK(sw_res->write_frames(c0).is_ok());
            TEST_CHECK(sw_res->write_frames(c1).is_ok());
            TEST_CHECK(sw_res->write_frames(c3).is_ok());
            TEST_CHECK(sw_res->close().is_ok());

            if (ext == ".raw") {
                auto raw_file = FileReader::open(fpath);
                TEST_CHECK(raw_file.is_ok());
                auto dec = decode_raw_pcm(*raw_file, RawPcmFormat{.sample_rate = 48000.0, .channels = 2u,
                                                                  .sample_type = SampleFormat::I16},
                                          AudioDecodeOptions{.native_sample_type = true});
                TEST_CHECK(dec.is_ok() && ArrayRef<i16>(dec->samples_i16()) == full_i16.as_ref());
            } else {
                auto dec = read_audio(fpath, AudioDecodeOptions{.native_sample_type = true});
                TEST_CHECK(dec.is_ok() && dec->frames == kTotal &&
                           ArrayRef<i16>(dec->samples_i16()) == full_i16.as_ref());
            }
        }
        keel::discard(fs_remove(fpath));
    }

    // (C) Automatic > 4 GiB WAV -> RF64 (RIFF->RF64 & JUNK->ds64) streaming header upgrade without payload rewrite!
    {
        SparseHeaderCaptureWriter sparse_w;
        auto sw_res = AudioStreamWriter::open_writer(sparse_w, AudioFormat::Wav, 2u, 48000.0,
                                                     AudioEncodeOptions{.bits_per_sample = 16u});
        TEST_CHECK(sw_res.is_ok());
        // Before >4 GiB close: header starts with "RIFF" and "JUNK"
        TEST_CHECK(mem_eq(sparse_w.header_bytes().data(), "RIFF", 4) &&
                   mem_eq(sparse_w.header_bytes().data() + 12u, "JUNK", 4));

        // Stream 4400 x 262,144 stereo I16 frames = 1,153,433,600 frames = 4,613,734,400 bytes (> 4 GiB!)
        constexpr usize kChunkFrames = 262144u; // 1 MiB chunk
        Array<i16> big_chunk(kChunkFrames * 2u, i16{0});
        const AudioView big_view = AudioView::from_i16(big_chunk, kChunkFrames, 2u, 48000.0);
        for (usize iter = 0u; iter < 4400u; ++iter) {
            TEST_CHECK(sw_res->write_frames(big_view).is_ok());
        }
        const u64 expected_frames = sw_res->frames_written();
        const u64 expected_data_bytes = expected_frames * 4ULL;
        TEST_CHECK(expected_data_bytes > 0xFFFFFFFFULL);
        TEST_CHECK(sw_res->close().is_ok());

        const ByteRef hdr = sparse_w.header_bytes();
        TEST_CHECK(mem_eq(hdr.data() + 0u, "RF64", 4));
        TEST_CHECK(read_le32(hdr.data() + 4u) == 0xFFFFFFFFu);
        TEST_CHECK(mem_eq(hdr.data() + 8u, "WAVE", 4));
        TEST_CHECK(mem_eq(hdr.data() + 12u, "ds64", 4));
        TEST_CHECK(read_le32(hdr.data() + 16u) == 28u);
        TEST_CHECK(read_le64(hdr.data() + 28u) == expected_data_bytes);
        TEST_CHECK(read_le64(hdr.data() + 36u) == expected_frames);
        TEST_CHECK(mem_eq(hdr.data() + 72u, "data", 4));
        TEST_CHECK(read_le32(hdr.data() + 76u) == 0xFFFFFFFFu);
    }

    // (D) Owned inline SmallPtr<ByteWriter> (and FixedPtr<MemoryWriter> conversion) via open_owned_writer
    {
        Array<u8> owned_wav_out;
        auto inline_mw = SmallPtr<ByteWriter>::make<MemoryWriter>(owned_wav_out);
        TEST_CHECK(inline_mw.is_inline());
        auto sw_owned = AudioStreamWriter::open_owned_writer(keel::move(inline_mw), AudioFormat::Wav, 2u, 48000.0,
                                                             AudioEncodeOptions{.bits_per_sample = 16u});
        TEST_CHECK(sw_owned.is_ok());
        TEST_CHECK(sw_owned->write_frames(c0).is_ok());
        TEST_CHECK(sw_owned->write_frames(c1).is_ok());
        TEST_CHECK(sw_owned->write_frames(c2).is_ok());
        TEST_CHECK(sw_owned->write_frames(c3).is_ok());
        TEST_CHECK(sw_owned->close().is_ok());

        auto dec = decode_audio(owned_wav_out, AudioDecodeOptions{.native_sample_type = true});
        TEST_CHECK(dec.is_ok() && dec->frames == kTotal && ArrayRef<i16>(dec->samples_i16()) == full_i16.as_ref());

        // Owned BufferedFileWriter: close() must release the OS file handle immediately before destructor runs
        const String owned_fpath = path_join(*tmp_dir_res, "stream_owned_bfw.wav");
        auto bfw_res = BufferedFileWriter::open(owned_fpath);
        TEST_CHECK(bfw_res.is_ok());
        if (bfw_res.is_ok()) {
            auto sw_file = AudioStreamWriter::open_owned_writer(
                SmallPtr<ByteWriter>::make<BufferedFileWriter>(keel::move(*bfw_res)), AudioFormat::Wav, 2u, 48000.0,
                AudioEncodeOptions{.bits_per_sample = 16u});
            TEST_CHECK(sw_file.is_ok());
            TEST_CHECK(sw_file->write_frames(c0).is_ok());
            TEST_CHECK(sw_file->write_frames(c1).is_ok());
            TEST_CHECK(sw_file->write_frames(c2).is_ok());
            TEST_CHECK(sw_file->write_frames(c3).is_ok());
            TEST_CHECK(sw_file->close().is_ok());

            // Verify file can be read AND deleted while `sw_file` is still in scope
            auto fdec = read_audio(owned_fpath, AudioDecodeOptions{.native_sample_type = true});
            TEST_CHECK(fdec.is_ok() && fdec->frames == kTotal &&
                       ArrayRef<i16>(fdec->samples_i16()) == full_i16.as_ref());
            TEST_CHECK(fs_remove(owned_fpath).is_ok());
        }

        // Null SmallPtr rejected cleanly
        auto sw_null = AudioStreamWriter::open_owned_writer(nullptr, AudioFormat::Wav, 2u, 48000.0);
        TEST_CHECK(sw_null.is_err() && sw_null.error().code == ErrorCode::InvalidArgument);
    }
}

i32 cli_encode_midi(StringRef out_path) {
    const MidiNote notes[] = {
        MidiNote{.track = 0, .channel = 0, .note_number = 60, .velocity = 100, .start_time_sec = 0.0, .end_time_sec = 0.5},
        MidiNote{.track = 0, .channel = 0, .note_number = 64, .velocity = 90, .start_time_sec = 0.25, .end_time_sec = 0.75},
        MidiNote{.track = 0, .channel = 2, .note_number = 67, .velocity = 110, .start_time_sec = 0.5, .end_time_sec = 1.25},
        MidiNote{.track = 0, .channel = 9, .note_number = 36, .velocity = 127, .start_time_sec = 1.0, .end_time_sec = 1.5},
    };
    auto enc = encode_midi(notes, MidiEncodeOptions{.ticks_per_quarter_note = 480, .tempo_bpm = 120.0});
    if (!enc) return 3;
    if (fs_write_file(out_path, *enc).is_err()) return 4;
    return 0;
}

i32 cli_fuzz_dir(StringRef dir_path) {
    usize total = 0;
    usize ok_count = 0;
    usize err_count = 0;
    AudioDecodeOptions opts;
    opts.max_frames = 250000ULL;

    Error err = fs_read_dir(dir_path, [&](const DirEntry& ent) -> bool {
        if (!ent.is_file) return true;
        auto reader_res = FileReader::open(ent.full_path);
        if (!reader_res) return true;
        ++total;
        const AudioFormat fmt = sniff_audio_format(*reader_res);
        if (fmt == AudioFormat::Midi) {
            keel::discard(read_midi_info(*reader_res));
            auto m = decode_midi(*reader_res);
            if (m.is_ok()) ++ok_count;
            else ++err_count;
        } else {
            keel::discard(read_audio_header(*reader_res));
            auto d = decode_audio(*reader_res, opts);
            if (d.is_ok()) ++ok_count;
            else ++err_count;
        }
        return true;
    });
    if (err.is_err()) {
        keel::eprintln("read_dir error");
        return 2;
    }
    keel::println("Fuzzed {} audio/midi files (ok={}, rejected={}, crashes=0)", total, ok_count, err_count);
    return 0;
}

void test_midi_matrix_and_subword_widen() {
    // 1. 6-column MIDI table roundtrip (1-based tracks and channels)
    f64 tbl_buf[12]{
        1.0, 2.0,   // Track (1-based)
        1.0, 3.0,   // Channel (1-based)
        60.0, 67.0, // Note
        90.0, 100.0,// Velocity
        0.0, 0.25,  // Start
        0.5, 0.75   // End
    };
    MatRef<f64> tbl(ArrayRef<f64>(tbl_buf, 12u), 2u, 6u);
    MidiEncodeOptions mopts{};
    mopts.ticks_per_quarter_note = 480u;
    mopts.tempo_bpm = 120.0;
    auto enc_midi = encode_midi_matrix(tbl, mopts, 1u);
    TEST_CHECK(enc_midi.is_ok());
    if (enc_midi.is_ok()) {
        auto dec_notes = decode_midi(enc_midi.value().as_ref());
        TEST_CHECK(dec_notes.is_ok() && dec_notes.value().size() == 2u);
        if (dec_notes.is_ok() && dec_notes.value().size() == 2u) {
            f64 out_buf[12]{};
            MutMatRef<f64> out_mat(MutArrayRef<f64>(out_buf, 12u), 2u, 6u);
            TEST_CHECK(midi_notes_to_matrix(dec_notes.value().as_ref(), out_mat, 1u) == ErrorCode::Ok);
            TEST_CHECK(out_buf[2] == 1.0 && out_buf[3] == 3.0);
            TEST_CHECK(out_buf[4] == 60.0 && out_buf[5] == 67.0);
            TEST_CHECK(near_f64(out_buf[10], 0.5, 1e-3));
            TEST_CHECK(near_f64(out_buf[11], 0.75, 1e-3));
        }
    }

    // 2. 5-column MIDI table (default duration 0.5s) and NaN rejection
    f64 tbl5_buf[5]{1.0, 1.0, 64.0, 80.0, 0.0};
    MatRef<f64> tbl5(ArrayRef<f64>(tbl5_buf, 5u), 1u, 5u);
    auto enc5 = encode_midi_matrix(tbl5, mopts, 1u);
    TEST_CHECK(enc5.is_ok());
    if (enc5.is_ok()) {
        auto dec5 = decode_midi(enc5.value().as_ref());
        TEST_CHECK(dec5.is_ok() && dec5.value().size() == 1u);
        if (dec5.is_ok() && dec5.value().size() == 1u) {
            TEST_CHECK(near_f64(dec5.value()[0].end_time_sec, 0.5, 1e-3));
        }
    }
    tbl5_buf[2] = Limits<f64>::quiet_nan();
    TEST_CHECK(midi_notes_from_matrix(tbl5, 1u).is_err());

    // 3. Subword PCM MSB widening: I8 (AU) -> I16 and I24 (WAV) -> I32
    f64 pcm_f64[2]{0.5, -0.5};
    AudioView view8{16000.0, 1u, 2u, SampleFormat::F64, ChannelLayout::Planar,
                    ByteRef(reinterpret_cast<const u8*>(pcm_f64), sizeof(pcm_f64))};
    AudioEncodeOptions au_opts{};
    au_opts.bits_per_sample = 8u;
    auto au_bytes = encode_au(view8, au_opts);
    TEST_CHECK(au_bytes.is_ok());
    if (au_bytes.is_ok()) {
        AudioDecodeOptions dec_opts{};
        dec_opts.native_sample_type = true;
        dec_opts.widen_subword_pcm = true;
        i16 out_i16[2]{};
        SampleFormat got_fmt = SampleFormat::F64;
        auto di = decode_audio_into(au_bytes.value().as_ref(), dec_opts,
            AudioOutputAllocFn([&](u64 frames, u32 ch, SampleFormat st) -> Result<MutByteRef> {
                got_fmt = st;
                TEST_CHECK(frames == 2u && ch == 1u && st == SampleFormat::I16);
                return MutByteRef(reinterpret_cast<u8*>(out_i16), sizeof(out_i16));
            }));
        TEST_CHECK(di.is_ok());
        if (di.is_ok()) {
            TEST_CHECK(di.value().sample_type == SampleFormat::I16);
            TEST_CHECK(got_fmt == SampleFormat::I16);
            TEST_CHECK((out_i16[0] & 0xFF) == 0 && (out_i16[1] & 0xFF) == 0);
            TEST_CHECK(out_i16[0] > 0 && out_i16[1] < 0);
        }
    }

    AudioEncodeOptions wav24_opts{};
    wav24_opts.bits_per_sample = 24u;
    auto wav24_bytes = encode_wav(view8, wav24_opts);
    TEST_CHECK(wav24_bytes.is_ok());
    if (wav24_bytes.is_ok()) {
        AudioDecodeOptions dec_opts{};
        dec_opts.native_sample_type = true;
        dec_opts.widen_subword_pcm = true;
        i32 out_i32[2]{};
        SampleFormat got_fmt = SampleFormat::F64;
        auto di = decode_audio_into(wav24_bytes.value().as_ref(), dec_opts,
            AudioOutputAllocFn([&](u64 frames, u32 ch, SampleFormat st) -> Result<MutByteRef> {
                got_fmt = st;
                TEST_CHECK(frames == 2u && ch == 1u && st == SampleFormat::I32);
                return MutByteRef(reinterpret_cast<u8*>(out_i32), sizeof(out_i32));
            }));
        TEST_CHECK(di.is_ok());
        if (di.is_ok()) {
            TEST_CHECK(di.value().sample_type == SampleFormat::I32);
            TEST_CHECK(got_fmt == SampleFormat::I32);
            TEST_CHECK((out_i32[0] & 0xFF) == 0 && (out_i32[1] & 0xFF) == 0);
            TEST_CHECK(out_i32[0] > 0 && out_i32[1] < 0);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && StringRef(argv[1]) == "--decode") {
        bool native = (argc >= 5 && StringRef(argv[4]) == "1");
        u64 sf = 0;
        u64 ef = Limits<u64>::kMax;
        if (argc >= 6) keel::discard(parse_u64_arg(StringRef(argv[5]), sf));
        if (argc >= 7 && StringRef(argv[6]) != "end") keel::discard(parse_u64_arg(StringRef(argv[6]), ef));
        return cli_decode(StringRef(argv[2]), StringRef(argv[3]), native, sf, ef);
    }
    if (argc >= 11 && StringRef(argv[1]) == "--encode") {
        u64 sr = 0, ch = 0, frames = 0, bps = 16;
        SampleFormat st = SampleFormat::F64;
        if (!parse_u64_arg(StringRef(argv[3]), sr) || !parse_u64_arg(StringRef(argv[4]), ch) ||
            !parse_u64_arg(StringRef(argv[5]), frames) || !parse_stype_arg(StringRef(argv[6]), st) ||
            !parse_u64_arg(StringRef(argv[7]), bps)) {
            return 2;
        }
        const bool flt = (StringRef(argv[8]) == "1");
        StringRef title = (argc >= 12) ? StringRef(argv[11]) : StringRef{};
        StringRef artist = (argc >= 13) ? StringRef(argv[12]) : StringRef{};
        StringRef comment = (argc >= 14) ? StringRef(argv[13]) : StringRef{};
        return cli_encode(StringRef(argv[2]), sr, ch, frames, st, bps, flt, StringRef(argv[9]), StringRef(argv[10]),
                          title, artist, comment);
    }
    if (argc == 3 && StringRef(argv[1]) == "--decode-midi") {
        return cli_decode_midi(StringRef(argv[2]));
    }
    if (argc == 3 && StringRef(argv[1]) == "--encode-midi") {
        return cli_encode_midi(StringRef(argv[2]));
    }
    if (argc == 3 && StringRef(argv[1]) == "--fuzz") {
        return cli_fuzz_dir(StringRef(argv[2]));
    }

    test_sniffing_and_helpers();
    test_wav_codec();
    test_flac_codec();
    test_mp3_codec();
    test_aiff_codec();
    test_au_codec();
    test_midi_codec();
    test_file_io_and_robustness();
    test_spec_completeness();
    test_streaming_and_headers();
    test_broadcast_and_apple_containers();
    test_dithering_quantization();
    test_native_flac_encoder();
    test_audio_stream_writer();
    test_midi_matrix_and_subword_widen();

    if (g_tests_failed != 0) {
        keel::eprintln("{} test check(s) FAILED ({} passed)", g_tests_failed, g_tests_passed);
        return 1;
    }
    keel::println("All {} keel::audiofile test checks passed.", g_tests_passed);
    return 0;
}
