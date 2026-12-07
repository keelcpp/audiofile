#pragma once

#include "keel/array.h"
#include "keel/io.h"
#include "keel/md_ref.h"
#include "keel/result.h"
#include "keel/string.h"

namespace keel::audiofile {

struct MidiNote {
    u16 track = 0;
    u8 channel = 0;
    u8 note_number = 60;
    u8 velocity = 64;
    f64 start_time_sec = 0.0;
    f64 end_time_sec = 0.0;
    f64 duration_sec = 0.0;
};

struct MidiHeader {
    u16 format = 0;
    u16 num_tracks = 0;
    u16 ticks_per_quarter_note = 480;
    bool is_smpte = false;
    f64 smpte_sec_per_tick = 0.0;
    u64 tracks_offset = 14;
};

struct MidiInfo {
    u16 format = 0;
    u16 num_tracks = 0;
    u16 ticks_per_quarter_note = 480;
    f64 initial_tempo_bpm = 120.0;
    f64 duration_sec = 0.0;
    u64 total_notes = 0;
    String track_name;

    MidiInfo() noexcept = default;
    explicit MidiInfo(Allocator* alloc) noexcept : track_name(alloc) {}

    [[nodiscard]] MidiInfo clone(Allocator* alloc = nullptr) const;
};

struct MidiEncodeOptions {
    u16 ticks_per_quarter_note = 480;
    f64 tempo_bpm = 120.0;
};

[[nodiscard]] bool is_midi(const ByteReader& reader) noexcept;
[[nodiscard]] Result<MidiHeader> read_midi_header(const ByteReader& reader) noexcept;
[[nodiscard]] Result<MidiInfo> read_midi_info(const ByteReader& reader, Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<MidiNote>> decode_midi(const ByteReader& reader, Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<u8>> encode_midi(ArrayRef<MidiNote> notes, const MidiEncodeOptions& opts = {},
                                            Allocator* alloc = nullptr);

// Column-major N x 6 table [track, channel, note, velocity, start_sec, end_sec] marshalling.
[[nodiscard]] ErrorCode midi_notes_to_matrix(ArrayRef<MidiNote> notes, MutMatRef<f64> out,
                                             u16 index_base = 1u) noexcept;
[[nodiscard]] Result<Array<MidiNote>> midi_notes_from_matrix(MatRef<f64> table, u16 index_base = 1u,
                                                             Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<u8>> encode_midi_matrix(MatRef<f64> table, const MidiEncodeOptions& opts = {},
                                                   u16 index_base = 1u, Allocator* alloc = nullptr);

[[nodiscard]] inline bool is_midi(ByteRef bytes) noexcept { return is_midi(MemoryReader(bytes)); }
[[nodiscard]] inline Result<MidiHeader> read_midi_header(ByteRef bytes) noexcept {
    return read_midi_header(MemoryReader(bytes));
}
[[nodiscard]] inline Result<MidiInfo> read_midi_info(ByteRef bytes, Allocator* alloc = nullptr) {
    return read_midi_info(MemoryReader(bytes), alloc);
}
[[nodiscard]] inline Result<Array<MidiNote>> decode_midi(ByteRef bytes, Allocator* alloc = nullptr) {
    return decode_midi(MemoryReader(bytes), alloc);
}

[[nodiscard]] Result<MidiHeader> read_midi_header_file(StringRef path) noexcept;
[[nodiscard]] Result<MidiInfo> read_midi_info_file(StringRef path, Allocator* alloc = nullptr);
[[nodiscard]] Result<Array<MidiNote>> read_midi(StringRef path, Allocator* alloc = nullptr);
[[nodiscard]] Error write_midi(StringRef path, ArrayRef<MidiNote> notes, const MidiEncodeOptions& opts = {});

} // namespace keel::audiofile
