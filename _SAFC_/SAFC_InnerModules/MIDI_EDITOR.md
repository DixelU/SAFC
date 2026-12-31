# MIDI Piano Roll Editor

## Overview

A memory-efficient MIDI piano roll editor that reads directly from memory-mapped files and integrates with the existing `single_midi_processor_2.h` filter system.

## Architecture

### Source layout

Include [midi_editor.h](midi_editor.h) to use the editor's public API.
The implementation is compiled into `safc_imgui_core`. The editor source
files share private traversal templates through
[midi_editor_internal.h](midi_editor_internal.h).

| Implementation | Responsibility |
| --- | --- |
| [midi_editor.cpp](midi_editor.cpp) | Editor state, selection, viewport, track queries, undo and redo, sparse note indexes and filters |
| [midi_editor_notes.cpp](midi_editor_notes.cpp) | Note edits and their reversible commands |
| [midi_editor_events.cpp](midi_editor_events.cpp) | Tempo, controller events and conversions between ticks and elapsed time |
| [midi_editor_tools.cpp](midi_editor_tools.cpp) | Metadata editing, Chopper, Flip, Claw, Glue, LFO and reversible previews |
| [midi_editor_io.cpp](midi_editor_io.cpp) | Memory-mapped loading, note pairing, saving, track splitting and reassembly |
| [midi_editor_playback.cpp](midi_editor_playback.cpp) | Playback snapshots, event streaming and seeking |
| [midi_patterns.cpp](midi_patterns.cpp) | Pattern sources, playlist clips, routing and standalone pattern exchange |
| [midi_pattern_events.cpp](midi_pattern_events.cpp) | Non-note event ownership, timing and transfers |
| [midi_pattern_comparison.cpp](midi_pattern_comparison.cpp) | Note comparison, merging and relinking variants |
| [midi_pattern_codec.cpp](midi_pattern_codec.cpp) | Embedded MIDI pattern records, validation and reconstruction |

The [ImGui editor panel](../imgui/editor_panel.cpp) draws the piano roll and
handles input. The [playlist](../imgui/editor_playlist.h) arranges linked
clips. See [MIDI patterns](MIDI_PATTERNS.md) for the file format and recovery
rules. [midi_editor_integration.h](midi_editor_integration.h) provides the
optional filter adapters for `single_midi_processor_2.h`.

## Key Design Decisions

### Memory-mapped loading and sparse edits

The loader parses the mapped file directly. The editor builds a sorted note
vector, separate non-note event lists and indexes for range queries. It keeps
the input file mapped during editing. Choose a different output path when
saving from the UI.

Each `midi_editor::piano_note` has 64-bit start and end ticks, a stable
`note_id_type` (`std::size_t`), a 16-bit track index, key, velocity and
channel. The dense ID lookup table stores one `note_id_type` per index.
Changed or deleted base notes are suppressed by ID. Inserted and edited
notes live in a sparse overlay, so one edit can leave the sorted base intact.

Range queries use the base index, skip blocks whose notes have ended and
check the current edits. If a large overlay slows down queries, **Compact
history** folds the edits into a new sorted base and rebuilds the indexes.
This discards undo and redo history while retaining note IDs, selection and
the modified flag.

### Commands and playback

Undoable operations implement `midi_editor::edit_operation`. Each command
supplies `execute()`, `undo()` and `description()`. The default `redo()`
calls `execute()` again. The song and its playlist share a history. A pattern
draft has its own history until **Apply to song** commits the updated source
as one song edit.

`make_playback_source()` captures the current performance. Playback can
share the immutable base when the Backbone placement is unchanged. The
snapshot includes sparse edits, rendered clips, channel messages and the
tempo map. Subsequent edits leave an active snapshot unchanged.

## Usage Examples

### Basic Loading and Viewing

Include `midi_editor.h` and `<stdexcept>` in the caller. This example reads
the first four quarter notes across all tracks and includes the selection
state for drawing.

```cpp
midi_editor editor;
if (!editor.load_file(L"song.mid"))
    throw std::runtime_error("Could not load song.mid");

const auto beat = editor.get_ticks_per_beat();
editor.set_view_range(0, beat * 4);
editor.set_view_keys(36, 96);

std::vector<midi_editor::display_note> visible;
editor.get_display_notes(visible, 0, beat * 4, 36, 96);
for (const auto& row : visible) {
    const auto& note = row.note;
    // Draw the note using row.selected for its highlight.
}
```

Use `get_notes_in_range()` if you only need notes. Both range queries include
the edit overlay. The older `begin_notes()` and `end_notes()` iterators walk
the loaded base within the time view. In a song the roll queries cover
Backbone. Call `edit_pattern(id)` to get a roll in that pattern's local time.

### Selection and edits

`select_rect()` replaces the selection by default. It includes notes that
intersect the half-open tick range and the inclusive key range. Omitting
the track argument selects across tracks. Pass a track number to restrict
the operation, or pass `midi_editor::all_tracks` explicitly when specifying
`select_mode::add` or `select_mode::remove`.

```cpp
const auto id = editor.insert_note(0, beat, 60, 100);
editor.select_rect(0, beat * 4, 60, 72);
editor.move_selected_notes(120, 2); // 120 ticks later and two semitones up
editor.quantize_selected(120);      // A sixteenth note at 480 PPQN

editor.select_note(id);            // Select only the inserted note
editor.delete_selected_notes();
editor.undo();
editor.redo();
```

In the UI, enable **Playlist** and **Select across tracks** to box-select
notes on multiple tracks. Choose **Move to this track** to reassign them,
or **Extract pattern** to create a linked source across the selected tracks.
See [Patterns and playlist](../imgui/README.md#patterns-and-playlist) for
clip placement and event transfers.

### Score tools

The editor includes five undoable score tools. Note tools use the selection,
or the active track when nothing is selected.

- **Chopper (Alt+U)** splits notes using a beat subdivision, time multiplier,
  optional gap, and relative or absolute grid alignment.
- **Flip (Alt+Y)** mirrors notes horizontally and/or vertically, with an option
  to preserve note lengths while reversing start positions.
- **Claw machine (Alt+W)** slices and removes periodic regions, warps their
  timing, optionally removes very short results, and can stretch the result
  back to its original duration.
- **Glue (Ctrl+G, toolbar)** joins notes of one track, channel and key that
  overlap or touch into a single note spanning the chain, under the earliest
  note's identity and velocity. Glue applies immediately in one undo step
  and keeps the surviving notes selected when acting on a selection.
- **LFO (Alt+O)** writes sine, triangle, or square modulation to the selected
  bottom lane. Velocity applies to target notes. Pitch bend, pan CC10 and
  channel volume CC7 are written as MIDI events over the selected or visible
  time range.

Chopper, Flip, Claw and LFO open a settings window with a reversible live
preview. **Accept** commits one undo entry. **Cancel** restores the notes,
controller events, selection and modified state from before the dialog.

The tempo lane edits Backbone tempo points in the song or local tempo points
in a pattern draft. The logarithmic scale can span the complete MIDI Set
Tempo range (about 3.576 to 60,000,000 BPM).
Ctrl+wheel zooms the BPM scale around the cursor, Shift+wheel pans it, and
Ctrl+Shift+wheel restores the full range. Space toggles playback from the visible
start tick. Ctrl+S opens the edited-MIDI save workflow.

### Direct roll gestures

Right-drag erasing tests every note rectangle against the complete cursor segment
between input frames, so quick movements do not skip notes at low frame rates. A
whole erase drag is committed as one undo entry.

The ImGui **Split** tool (shortcut **C**) draws a vertical or diagonal cut line.
Active-track notes are split where that line intersects each note's horizontal
middle. The shorter piece from every cut is added to the selection (the left piece
wins an exact tie), and the complete cut gesture is one undo entry. **P**, **E**,
and **D** switch back to Draw, Select, and Erase respectively.

The **Playback** tool (shortcut **Y**) sounds notes without editing them.
A click sounds the visible notes under the pointer. During a drag, a note
sounds once when the pointer crosses its start tick and stops when the
pointer leaves its span or the button is released. Ghost tracks take part
while they are shown.

Middle-drag over the notes to pan time and keys together. Middle-drag over
the controller lane to pan time only. Right-drag the keyboard to scroll keys.

The ruler uses clock time (m:ss.t, following the tempo map) by default.
The **Time ruler** checkbox switches to bar.beat labels. Hovering the ruler shows
bar, time and tick together, and the footer repeats them for the pointer position.

The track list marks tracks that have notes inside the visible time and key range
with a dot and counts them. **In view** hides other tracks except the active
one. The marks are recomputed only when the view or the notes change.

Editor playback starts with a short lead-in. While the playback snapshot is
being prepared, the roll stays editable and the footer reports progress.

### Integration with Processor

For batch processing, `midi_editor_integration.h` provides a filter adapter.
The example uses explicit tick ranges, keys and zero-based MIDI channels.

```cpp
midi_editor_processor_integration::bulk_edit_filter filter;
filter.add_velocity_change(0, 480, 60, 0, 100);
filter.add_deletion(480, 960, 62, 0);
```

## Performance Characteristics

| Operation | Time Complexity | Memory |
|-----------|----------------|--------|
| Load file | O(n log n) | O(n) |
| Insert note | O(1) average | O(1) |
| Delete note | O(1) average | O(1) |
| Move notes | O(k) average | O(k) |
| Query range | Binary search plus block checks, matching base notes and an overlay scan | O(v) |
| Undo/Redo | O(k) | O(k) |
| Save file | O(n log n) | O(n) |

These estimates cover note processing. `n` counts loaded or rendered notes,
`k` counts affected notes and `v` counts visible notes. Repeated clips
increase the rendered count. Memory estimates exclude the mapped input.

## Memory Layout

```
Memory Map:
┌─────────────────────────────────────────┐
│  mmap_file (memory_mapped_file_reader)  │
│  ┌───────────────────────────────────┐  │
│  │  Raw MIDI bytes                   │  │
│  │  - MThd header                    │  │
│  │  - MTrk chunks                    │  │
│  │  - Encoded MIDI events            │  │
│  └───────────────────────────────────┘  │
└─────────────────────────────────────────┘

Editor State:
┌─────────────────────────────────────────┐
│  notes (std::vector<piano_note>)        │
│  ┌───────────────────────────────────┐  │
│  │  [note0] [note1] [note2] ...      │  │
│  │  start  start  start              │  │
│  │  end    end    end                │  │
│  │  key    key    key                │  │
│  │  vel    vel    vel                │  │
│  └───────────────────────────────────┘  │
│                                         │
│  undo_stack / redo_stack                │
│  raw_track_events / arrangement         │
│  edited_notes / suppressed base ids     │
│  compact selection bitset + dense ids   │
└─────────────────────────────────────────┘
```

## Thread Safety

The editor locks edits, loading, saving and snapshot queries with a
recursive mutex. Read references such as `playlist()` and `get_tracks()`
on the owning thread between worker jobs. Keep iterators and references
out of concurrent mutations. Use `get_display_notes()` for a copy that
can be drawn after the lock is released. Playback consumes its own snapshot
on a separate thread.

## Limitations and Future Work

### Current Limitations

- Loading and saving songs preserves SysEx. For pattern imports, enable
  **Include events** to retain it. **Transfer events...** can move or copy
  SysEx between patterns and Backbone. Live editor playback sends short
  channel messages and uses the tempo map. It skips SysEx output.
- The writer emits explicit status bytes for channel events. It does not
  compress consecutive messages with running status.
- The editor uses PPQN timing. It falls back to 480 PPQN when a file uses
  SMPTE division or specifies a division of zero.

### Potential Enhancements

1. Incremental loading of visible regions in large files
2. Note grouping by chord or voice
3. Additional interpolation options for controller curves
4. Arpeggiator and chord generator tools
5. Collaborative editing using CRDT-based synchronization

## Integration Checklist

- [ ] Include [midi_editor.h](midi_editor.h) in the consuming source file.
- [ ] Link `safc_imgui_core` from [CMake](../imgui/CMakeLists.txt), or compile
      the editor and pattern sources listed above as individual translation
      units. The [Visual Studio project](../imgui/SAFC2.vcxproj) already
      includes these files.
- [ ] Create a `midi_editor` instance and call `load_file()` with the MIDI path.
- [ ] Query the visible notes and use the editor's edit operations.
- [ ] Use `make_playback_source()` to audition the current arrangement.
- [ ] Call `save_file()` to persist edits or `export_current()` to write a
      copy without clearing the modified flag.

## Dependencies

The CMake frontend and its editor library use C++23 on Windows. Follow the
[build instructions](../imgui/README.md#build-and-run) for submodules,
vcpkg dependencies and the CMake or Visual Studio workflow. Both entry
points use the shared utility headers, including
`utility/include/memory_mapped_file_reader.h`.

## License

Same as the parent SAFC project.
