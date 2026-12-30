# Deep MIDI diagnostics and recovery plan

**Resume here.** The first inspector and a limited copy writer are working. The next step is to compare alternative interpretations of damaged events in the same track. Start with a regression where two plausible restarts disagree, then extend the read-only search. Keep the current export rules until the user can review ambiguous choices.

This handoff covers the first implementation on top of SAFC `5dbf79a`. In a fresh session check the working tree as well as the commit history. The implementation and tests were local changes when this note was written. See the [user guide](../imgui/README.md#deep-midi-diagnostics) for the current UI and CLI.

## Goal and boundaries

A single bad event can cost the rest of a very large Black MIDI track. The goal is to recover as many intact events as possible and show the evidence a person would look for in a hex editor. Report **file validity**, **event alignment** and **timing confidence** separately. Correct alignment after a dead sector can preserve later events and their relative timing even when the original absolute tick is unknowable.

The existing [full processor](single_midi_processor_2.h) already rebuilds track lengths and end markers during output, including cases with missing or misplaced end markers. The [streaming processor](single_midi_processor_lean.h) can flush a valid prefix before looking for the next track. Keep diagnostics independent of [merge dispatch](midi_collection_threaded_merger.h) and run them on original bytes before filtering, pairing or rewriting. Preserve current playback and merge behavior.

The reference project is `DeepMidiDiagnostics` in the separate GitHubNTFS checkout. Its `DeepMidiDiagnostics/SMRP2.h` supplied ideas for verbose checks. SAFC uses its own decoder and has no dependency on that checkout or its optional language model.

## Working today

| Area | Implementation and limits |
| --- | --- |
| Inspector | [API](midi_diagnostics.h) and [decoder](midi_diagnostics.cpp) in `safc::midi_diagnostics`. Read-only mapping with a buffered fallback, 64-bit offsets, cancellation, progress and up to 128 retained findings per issue. |
| Diagnostics | Header and division checks, chunk boundaries, variable-length quantities, channel data, running status, fixed-size metadata, tempo, long zero runs and note balance. Findings include suspected cause, downstream failure, possible resume point, tick confidence and marked hex. |
| Local recovery | `check_length` compares declared and expected sizes. `try_delta` can rewind through eight pending events. `try_legacy` tests status reuse across meta or SysEx. `restart` takes the first plausible explicit restart after a gap. No general ranking or multi-edit search yet. |
| Copy writer | `report::repairable` and `save_corrected_copy` permit only supported one-byte meta length replacements. All errors must qualify, with no skipped bytes or omitted findings. Recheck the source and findings, stream changes to a temporary sibling, rescan and publish only to a new destination. |
| Access | [Diagnostics panel](../imgui/diagnostics_panel.cpp), [Project action](../imgui/project_panel.cpp) and [CLI](../imgui/cli.cpp). Direct opening works even when Project rejects the file. Missing waits, inferred status and lost regions remain inspection-only. |

The current probe looks ahead up to 64 events or a 4 KiB horizon, with a budget of 65,536 speculative decodes per track. A probe accepts a corroborated end marker or at least four events with two explicit statuses. These are heuristics. A search limit does not establish which interpretation is correct.

## Reference case

This synthetic track body is covered by `tempo_length` in the [diagnostics tests](../tests/midi_diagnostics_tests.cpp).

```text
+00   00 FF 51 02 07 A1 20    Tempo declares two payload bytes
+07   00 B0 07 64             Controller change
+0B   00 FF 2F 00             End of track
```

The full processor consumes `07 A1`, reads `20` as a delta of 32 and then needs running status for `00`. The [player scanner](midi_track_scanner.h) assumes three tempo bytes and reaches the end intact. In the test file the inspector identifies byte 25 as the cause and byte 29 as the failure and resume point. The corrected copy changes only `02` to `03`. Keep a longer declared payload if it has a coherent continuation.

## Remaining work in order

### 1. Compare alternative decodes without writing anything

- [ ] Add fixtures with adjacent faults, a plausible false restart before the true suffix, two equally good alignments, and one-byte deletions with both stale and recalculated chunk lengths. Start from known-good event offsets and ticks. Extend `in_track_faults` and `sector_loss`.
- [ ] Replace the first-success decision with a bounded beam search near failures. Keep the unchanged path. Try a missing delta, a plausible explicit status, a corrected length or a skipped interval. Start with up to eight live candidates and measure whether the current eight-event history needs to grow.
- [ ] Track the input cursor, running status, tick or unknown time offset, active-note count changes and proposed edits separately for each candidate. Compare through a common downstream boundary. Share work only when decoding states agree and retain the different edit histories.
- [ ] Rank by verified boundaries, intact original events and fewest invented bytes. Use timing patterns, channel usage, note matches and chunk-size discrepancies as secondary evidence. Show ties and unresolved regions. Test that reaching a budget never promotes a guess to a safe fix.
- [ ] Keep ordinary scanning linear. Bound work per damaged region and file, check cancellation, skip intact payloads by span and keep large reports out of memory. Retain later verified tracks even if the damaged region consumes the search budget.

### 2. Preserve ambiguity and expose it for review

- [ ] Show competing decoded events alongside original hex, changed bytes, skipped ranges, lost notes and the first uncertain tick. Group downstream failures by suspected cause. Offer a machine-readable report for comparing runs.
- [ ] Check legal running status first. A deleted change of channel can leave a syntactically valid stream. Compare the legacy interpretation explicitly. [Analysis](single_midi_info_collector.h) and the merge processors currently clear running status on opposite values of the legacy flag. Add cross-reader fixtures before changing defaults.
- [ ] Treat text, unknown metadata and SysEx as opaque within valid bounds. Raw `MTrk` and `FF 2F 00` can occur inside payloads. Under a running `B0`, each `00 00 00` can be a legitimate zero-delta controller message. Neither sector alignment nor extreme density justifies deletion by itself.
- [ ] After a gap, keep surviving deltas relative. For synchronous tracks, other tracks may suggest a start time. Let the user supply an offset or omit the segment. Disclose any inserted note-offs and uncertain controller state. Never claim to reconstruct overwritten bytes.

### 3. Extend verified export

- [ ] Represent insertions, substitutions and skipped spans in original-file coordinates. Let the user accept, change or reject a proposal and recompute dependent proposals. Keep inferred edits separate from structural fixes.
- [ ] Preserve untouched spans verbatim, including non-note events. Recalculate affected lengths and counts when edit sizes change. Validate from byte zero with recovery disabled and check expected event order, ticks and unaffected bytes. Preserve the current cancellation, stale-review and no-overwrite guarantees.
- [ ] Require exact output on unambiguous fixtures and abstention on ambiguous ones. A copy opening in a player establishes only one part of correctness.

### 4. Validate against historical Black MIDIs

The first pass used synthetic files. When the original 2016–2017 examples become available, keep damaged originals and any hand-fixed versions together with notes about player behavior and known offsets. Reserve some examples for evaluation after tuning. Measure false edits on clean files, intact suffix events recovered, correct event identity and order, absolute versus relative ticks, peak memory, runtime and cancellation latency.

## Reproduce the baseline

Run from the repository root in a Visual Studio developer shell with CMake and the [project dependencies](../../README.md#visual-studio--msbuild). The existing local x64 Release build is in `build/diagnostics-vs`. For a fresh build, set `VCPKG_ROOT` to the installed vcpkg checkout. This machine used `C:/dev/vcpkg`. The explicit Release archive path avoids the Debug library selected during the first configuration.

```powershell
cmake -S . -B build/diagnostics-vs -G "Visual Studio 18 2026" -A x64 `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  "-DLibArchive_LIBRARY:FILEPATH=$env:VCPKG_ROOT/installed/x64-windows-static/lib/archive.lib" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static -DSAFC_BUILD_PROCESSOR_TESTS=ON
cmake --build build/diagnostics-vs --config Release --target SAFC `
  safc-midi-diagnostics-tests safc-midi-scanner-tests safc-midi-filter-tests `
  safc-midi-processor-tests safc-imgui-widget-ids-tests safc-imgui-cli-tests safc-imgui-analysis-tests
ctest --test-dir build/diagnostics-vs -C Release --output-on-failure `
  -R '^safc-(midi-(diagnostics|processor|filters|scanner)|imgui-(cli|analysis|widget-ids))$'
```

All seven targeted suites passed in the first x64 Release run after the ImGui compatibility adjustments. The [CLI tests](../imgui/cli_regression.cpp) and [headless panel tests](../imgui/analysis_mapping_regression.cpp) cover inspection and copy export. The standalone diagnostic suite creates a small failing file for manual checks.

```powershell
$exe = '.\build\diagnostics-vs\Release\SAFC.exe'
$bad = '.\build\diagnostics-vs\_SAFC_\tests\midi-diagnostics-test-data\tempo-length.mid'
& $exe --diagnose $bad
& $exe --diagnose $bad --save-copy .\build\diagnostics-vs\tempo-fixed.mid
```

Expect exit code 2 for the damaged input and 0 for a successful copy to a new path. A separate 32 MiB synthetic controller stream produced 8,388,609 events including the end marker, with zero warnings, errors or skipped bytes. Real-world recovery rates are still unknown.
