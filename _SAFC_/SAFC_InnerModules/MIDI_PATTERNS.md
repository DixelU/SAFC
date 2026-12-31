# SAFC MIDI patterns, version 1

[Editor workflow](../imgui/README.md#patterns-and-playlist) · [Patterns and clips](midi_patterns.cpp) · [Codec](midi_pattern_codec.cpp) · [Event transfer](midi_pattern_events.cpp) · [Comparison](midi_pattern_comparison.cpp) · [Regression cases](../tests/midi_pattern_tests.cpp)

[Open issues and performance checks](MIDI_PATTERN_FOLLOWUPS.md)

**Save as...** writes one format-1 MIDI file. Ordinary MIDI events carry
the performance, including each clip's notes, controllers and tempo changes.
SAFC adds private records to reconstruct the editable sources, placements
and unresolved variants. **Export MIDI...** renders the same placements
without SAFC pattern records. It can flatten a song with overlapping clips.
No project or companion file is needed.

## Time and ownership

A pattern is a named source with a positive length in ticks. Its notes and
other events use source time. A clip has its own ID, a pattern, a song start
`S`, a source offset `O`, and a length. Zero length follows the source end.
Otherwise the length is a fixed duration. With effective duration `D`, the
clip reads `[O, O + D)` and plays at `[S, S + D)`. The whole window must fit
in the pattern. Intersect each note with the source window, drop empty
intersections and map each remaining endpoint `t` to `S + (t - O)`.
A held note crossing the left edge attacks at the clip start. A note crossing
the right edge releases at the clip end. Two adjacent clips can rearticulate
a held note.

For a four-step source with equal step lengths, these placements produce
`[1234][234][23][1][4]`. The table uses steps for readability. On disk all
positions and lengths use the file's PPQN ticks.

| Song start | Offset | Length field | Result |
| ---: | ---: | ---: | --- |
| 0 | 0 | 0 | 1234 |
| 4 | 1 | 0 | 234 |
| 7 | 1 | 2 | 23 |
| 9 | 0 | 1 | 1 |
| 10 | 3 | 0 | 4 |

A clip reserves its entire window on each MIDI track with **source notes**,
even for a silent slice. A track used only for controllers or other non-note
events needs no reservation. A clip's track map routes both notes and events
to song tracks. Unmapped tracks keep their numbers. Routing preserves MIDI
channels, so sustain and other channel messages can still affect notes on
different tracks.

Automatic resolution reserves existing routes first and then unmodified
placements. It assigns conflicts in start-time order to the earliest-ending
free interval that can hold the entire clip, allocating a new track if needed.
Touching windows can share a destination. A destination with a surviving
route can be reused after reload if it has no independent Backbone content
or directly placed source notes. A track with no remaining route has no
record of its former purpose and is left alone.

The permanent **Backbone** owns all remaining notes. It reserves only
their sounding intervals. Its placement is baked into the MIDI and has
no pattern records. On reopening, its surviving notes appear at their
rendered positions. Non-note events belonging to Backbone stay at absolute
song ticks, even when its note clip moves or shrinks. **Extract pattern**
moves only the selected notes.

## Non-note events

A pattern event at source tick `t` plays once per placement whose window
contains it, at `S + (t - O)`. The start tick is included and the end tick
is excluded. A crop skips earlier controller and tempo changes. SAFC does
not synthesize a replacement at the start or a reset at the end. A tempo
change affects the whole song. The editor's live playback uses the projected
tempo map and short channel messages. MIDI export also carries the other
meta events and SysEx.

**Transfer events...** moves or copies selected messages between Backbone
and a pattern, or between two patterns. Supported messages include CC,
program changes, pitch bend, polyphonic and channel pressure, SysEx, tempo,
markers, lyrics and other meta events. Track names, End of Track and SAFC
structural records are excluded. The transfer preserves track, channel,
message bytes and spacing. Each tick becomes
`source_tick - source_origin + target_origin`. A selection with any result
before zero or beyond the destination's last tick is rejected as a whole.

For example, a clip beginning at song tick 480 with offset 120 maps a
Backbone event at 510 to pattern tick 150. A second clip starting at 960
with the same offset also emits it at 990 if its duration exceeds 30 ticks.
Moving removes the original at 510. Copying keeps it, so the first placement
can send a duplicate message.

**Export pattern** writes the entire source as standalone MIDI, including
its non-note events and trailing silence. **Import MIDI** creates one source
from the rendered notes. Enable **Include events** to bring in eligible
messages too. Import rounds ticks to the destination PPQN, keeps notes at
least one tick long and extends the source through its last event.

## Private event layout

Each record is a sequencer-specific meta event. The bytes below are hex
except for quoted ASCII. The initial `7D` is a development identifier.
The exact prefix and version distinguish these events from text markers,
color messages and other sequencer data.

```text
FF 7F <payload-size> 7D "SAFCPAT" 01 <kind> <fields>
```

The size covers the entire payload from `7D` onward and uses the normal
MIDI variable-length encoding, with a maximum of `0x0FFFFFFF` bytes per
record payload. Kind is one ASCII byte. Each numeric field
inside the payload uses unsigned base-128, most significant group first,
bit 7 set on every byte except the last, without redundant leading groups.
Private numeric fields can span up to 64 bits. Pattern IDs and clip IDs
are positive, file-local and separate. IDs and tick endpoints are limited
to `INT64_MAX`. Track numbers and event indices are zero-based. Pattern
names occupy 1 to 4096 bytes with no embedded zero or terminator.

| Kind | Location | Fields in order |
| --- | --- | --- |
| `P` | Track 0, tick 0 | Pattern ID, source length, flag for complete note data, clip count, supplemental note count, count of tracks with notes, those track numbers, remaining bytes as UTF-8 name |
| `N` | Track 0, tick 0 | Pattern ID, followed by repeated groups of source track, source start, duration, channel, key, velocity |
| `E` | Track 0, tick 0 | Pattern ID, first source event index, total source event count, repeated groups of source track, source tick, byte count, event bytes |
| `M` | Track 0, tick 0 | Variant pattern ID, original pattern ID, original source offset, flag indicating whether the clip followed the source end |
| `C` | Track 0, tick 0 | Clip ID, pattern ID, song start, offset, length field, route count, pairs of source and destination track |
| `[` | Destination track at start | Clip ID, source track |
| `]` | Destination track at end | Clip ID, source track |
| `R` | Destination track at event tick | Clip ID, first source event index, run count |

A pattern with no notes gets one boundary pair per clip on track 0 with
source track 65535. This reserves no notes, even when the clip plays events.
For patterns with notes, every track declared in `P` gets its own boundary
pair at the routed destination.

### Source events and rendered runs

`E` stores every non-note event in the source, including duplicates,
unplaced material and events outside every clip. A source with no events
has no `E` record. Entries are ordered by source tick and then track, with
stable ordering for ties. Each entry contains a complete message with an
explicit status byte and no delta time. Meta events include their type and
encoded payload length. SysEx messages include their encoded length.
The writer starts a new packet after approximately 64 KiB and never divides
one event. Packets must agree on the total count and cover all indices
without gaps or overlaps.

`R` identifies the next `count` ordinary non-note messages on the same
logical track at the same tick. The count must be positive. The writer
groups consecutive entries of one clip with the same source track and tick.
Indices address the full `E` list, including entries omitted by the crop.
For example, if a clip skips entries 0 through 6 and plays two identical
CCs from indices 7 and 8, its `R` carries the clip ID, 7 and 2. Both CCs
follow as ordinary MIDI messages.

At a shared tick, the writer emits note releases, then non-note events,
then note attacks. Within a logical track, Backbone messages precede
pattern runs. Closing boundaries precede opening boundaries. Runs follow
playlist order and retain source order within a clip. A Backbone CC on
the same track and tick remains independent of the following run.

## Reconstruction and recovery

1. Validate the catalog, declared counts, clip windows, routes, boundary
   pairs, mismatch links and event runs before taking any notes or messages
   out of Backbone. Every projected `E` entry must have one corresponding
   message at the expected track, tick and position in the run order.
   Incomplete runs, invalid indices, interleaved Backbone messages or
   ambiguous note ownership leave the playable MIDI in Backbone with a
   warning. Unknown versions remain ordinary metadata.
2. For each source note, choose one placement that reveals both endpoints
   unambiguously. Use the furthest right edge among qualifying starts.
   Within a group with identical pattern ID, offset and length field, prefer
   the note performance shared by strictly more than half the placements.
   Otherwise keep the first witness. Compare on logical tracks in local
   time. Full stored sources and stored event bytes remain authoritative.
   Boundaries created by trimming cannot establish the original attack or
   release. With the flag in `P` set to 0, supplemental `N` records retain
   notes that no placement fully reveals, including unplaced material.
   If overlapping notes of the same key and channel on one track make FIFO
   pairing ambiguous, the writer sets the flag to 1 and stores every
   source note in `N`.
3. Map witnessed notes back into source time. Thus `[1234][3456]` gives
   one six-step source. The common steps are counted once and intentional
   duplicate notes retain their multiplicity. Zero-duration pairs remain
   in Backbone even when they coincide with a new clip's first attack.
4. Compare each placement's attacks and releases with its rendered notes,
   including attack velocities and multiplicity. Compare each message in
   a valid run byte for byte with the corresponding source entry. A changed
   message at the expected position or a difference in the notes creates
   a variant. An edit to the only surviving witness for a note can become
   part of the reconstructed source.

### Variants and pending comparisons

SAFC warns when it creates a variant. The new pattern holds the performed
slice in local ticks, including the actual non-note messages. Its length is
the clip's duration. The clip keeps its ID, song start and routing, switches
to the new source and resets offset and length fields to zero.
Copies of the same slice with identical logical notes and event changes
share one variant and one pending review. Different offsets, explicit
lengths and follow-to-end settings keep separate reviews so relinking
preserves the original crop behavior.

`M` keeps the comparison pending across saves. Its offset locates variant
tick zero in the original. Its final flag is 1 if the original clip followed
the source end and 0 for a fixed slice. A variant can itself have variants.
Links must reference existing patterns and cannot form a cycle.

**Compare...** aligns a pending pair at the stored offset. Other pairs
align at tick zero. **Merge selected** applies chosen note differences to
the original, updating all its clips. Merging a partial slice preserves
the parts of held notes outside it, which can retrigger a note at a cut.
Non-note events stay with their respective patterns.

- **Keep separate** dismisses the pending link and retains both patterns.
- A merge without **Relink variant clips** leaves the variant independent
  and any pending link in place.
- **Relink variant clips** requires the original slice and variant to have
  matching non-note events in the same order, including local tick, track
  and bytes. Resolve event differences first or keep the patterns separate.
  If the variant has pending variants of its own, review those first.
  Relinking moves the variant's clips to the original and removes the variant.
  A clip gets a fixed length if following the original's end would expose
  additional material or if the recovered clip originally had a fixed length.

An external tool that drops all private events leaves an ordinary MIDI.
Tools that change ticks, reorder tracks or merge several tagged files can
invalidate the relationships. Use a flat export for such workflows and
keep the tagged MIDI for further editing.

## Large tracks

The [MIDI writer](midi_editor_io.cpp) measures encoded bytes, including deltas
and End of Track, before writing a chunk. Above `0xFFFFFFFF` bytes it partitions complete note pairs
and whole raw events across additional physical tracks. The file can have
at most 65,535 physical tracks. An unrepresentable event or track count
fails the save. The editor installs the output only after the write succeeds.

Each part starts at tick zero with
`FF 7F 0D 7D "SAFCS" 01 <logical-track> <part> <count>`.
These three fields are unsigned big-endian 16-bit integers. Parts are
consecutive and numbered from zero. The reader validates all groups before
rejoining them and interpreting pattern boundaries or event runs. An `R`
record and its messages can span a split. Incomplete groups stay separate
with a warning. Saving a new playlist or exporting flat after recovery
discards obsolete split headers from the output. The writer adds fresh
headers if the new output needs splitting. Gaps beyond a four-byte MIDI delta use
`FF 7F 07 7D "SAFCG" 01` timing spacers.

The small-cap regression exercises the same splitting path without a
multi-gigabyte fixture. The writer still groups rendered notes in memory
and playback snapshots materialize placed notes. Very large arrangements
can require substantial RAM.
