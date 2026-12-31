# MIDI pattern follow-ups

The December 2026 audit used synthetic MIDI files. The [format reference](MIDI_PATTERNS.md)
describes current behavior. The [model tests](../tests/midi_pattern_tests.cpp)
and [native editor tests](../tests/imgui_editor_regression.cpp) cover the
first round of fixes.

## Reproduced issues

- [ ] **Pattern tempo after Undo.** In a 60 BPM song, open a source with no
  tempo of its own. Set 180 BPM at tick zero in the draft, then undo. A quarter
  note now takes 0.5 seconds instead of one second. Restore the inherited
  audition tempo after edits without writing inherited events into the source.
  Decide how a placed slice should inherit song-time tempo changes.
- [ ] **Pitch range on import.** With the song roll showing keys 8–32, import
  a pattern on key 89. Opening the draft and pressing Fit both leave the note
  outside the view. Check the early return in `reset_view_to_content` and fit
  the draft without disturbing the song roll.
- [ ] **Nested notes in standalone MIDI.** Same-key notes spanning 0–90 and
  10–20 reimport as 0–20 and 10–90 under FIFO pairing. Tagged song saves
  retain the original pairs. Consider an optional tagged single-pattern export
  or a warning when exact pairing needs supplemental data.
- [ ] **Make unique at the name limit.** A valid 4,096-byte source name no
  longer fits after adding the copy suffix. Generate a short fallback name
  and check the UTF-8 boundary.

## Editing and playback

- [ ] Play from the playlist cursor and audition a cropped placement. Check
  **From view** against the song tick after moving or offsetting Backbone.
  Distinguish current-roll scrubbing from arrangement playback.
- [ ] Include deliberate trailing rests in playback and video duration.
  Compare a sixteen-beat source with a single early note against its standalone
  export. Check silent sources and event-only tails.
- [ ] Compare non-note events side by side and allow selective replacement.
  Test two overlapping controller runs with one changed value, duplicate events
  and relinking after resolving the difference. Move and copy are available today.
- [ ] Extract a new pattern from an existing source draft. Define whether the
  new source follows every linked placement or only a chosen clip.
- [ ] Highlight all conflicts on the timeline and allow jumping to each one.
  The current warning identifies the first conflict.

## Scale and recovery checks

- [ ] Exercise a real track over 4 GiB and measure peak memory during save,
  reload and snapshot creation. Tests currently force small chunk limits.
  The writer still groups rendered notes in memory. Check the space required
  for a multi-byte End of Track delta on a nearly full first part.
- [ ] Check files with more than 65,535 physical chunks. The reader can stop
  at that limit. Warn or reject before a partial import can be saved.
- [ ] Test failed writes through the direct model API with a pre-existing
  destination. The editor UI already installs completed files transactionally.
- [ ] Evaluate a versioned event count in the source declaration. If an external
  tool drops all source event packets for an unplaced or entirely cropped event
  list, there may be no rendered event runs left to prove it existed.
- [ ] Profile comparison-roll frame time and peak memory on dense variants,
  including stacked notes and large filtered selections. The benchmark below
  measures only the playlist's ImGui CPU work, excluding GPU rendering and
  physical audio output.

## Repeatable benchmark

Enable `SAFC_BUILD_VISUAL_BENCHMARKS=ON` in the ImGui CMake build and run
the [safc-midi-pattern-benchmark](../tests/midi_pattern_benchmark.cpp) Release
target. It generates temporary MIDI files and reports the median of five
timed runs after one warm-up. Fixture setup and verification are outside each
timed region. The save measurement includes writing the tagged MIDI file.

| Case | Work measured |
| --- | --- |
| Full clips | 512 placements of a 1,024-note source, then the same file with one velocity changed in the first placement |
| Tail clips | 1,024 placements of the last 32 notes in a 65,536-note source |
| Routing | 1,024 adjacent slots, each containing a pair of simultaneous clips on one source track |
| Playlist | 128 sources and 2,048 clips in a 1,300 × 320 ImGui window, 50 frames per timed sample |

Playback preparation builds a snapshot from the arrangement. Complete clips
reserve space up front. Cropped clips use per-block end ticks to skip finished
notes without dropping held notes that cross the start of a slice. A source
with many sustained notes can still require a scan of earlier blocks.

### Local Release results, 31 December 2026

Each range covers the two run medians on the same Windows x64 machine.
The order was baseline, updated, updated, baseline. The same benchmark
source ran against the Release library from `670f226` and the updated library.
Times are in milliseconds and depend on hardware, file caching and workload.

| Measurement | Baseline | Updated |
| --- | ---: | ---: |
| Full clips, save | 164–170 | 165–166 |
| Full clips, prepare playback | 46.3–48.5 | 9.4–10.1 |
| Full clips, load | 291–297 | 226–234 |
| First repeat edited, load | 294–324 | 225–227 |
| Tail clips, save | 326–337 | 23.6–25.3 |
| Tail clips, prepare playback | 298–322 | 5.1–7.3 |
| Tail clips, load | 37.0–37.3 | 27.8–28.5 |
| Resolve 1,024 collisions | 0.97–1.01 | 0.65–0.67 |
| Playlist CPU per frame | 0.246–0.298 | 0.244–0.260 |

The first-repeat edit produced one pending review, down from 511. Resolving
the 1,024 collisions used two tracks in total, down from 1,025. The
playlist timings cover steady-state layout and draw-list generation with
cached collision checks. They do not include dragging clips or opening
the comparison modal.
