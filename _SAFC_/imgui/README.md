# SAFC with Dear ImGui

SAFC uses Dear ImGui for processing and merging, playback, MIDI editing, analysis, transform maps, SYNCore settings, and video export.
`SAFC.exe` is the primary executable. `SAFCImGui.exe` runs the same application at the preview-era executable path.

![The SAFC project workspace](workspace.png)

Folded headers, inset panels, partial outlines, and the three-spoke close symbol
remain part of the window design. Ordinary controls are Dear ImGui buttons,
inputs, sliders, tables, lists, checkboxes, and popups. Windows file pickers remain
native OS dialogs. Specialized editors and plots use ImDrawList canvases; the
existing falling-note player renderer is presented through an OpenGL framebuffer
texture.

## Workflows

Use the workspace navigation to open or hide panels. Hiding a panel leaves its
document and running job alive. Drag folded captions to move panels and corners
to resize them. The button beside the close symbol, or a double click on the
caption, maximizes a resizeable panel between the navigation row and the footer;
the same action restores its previous placement, which is also the one kept in
the saved layout. **Reset layout** restores the initial arrangement.

Launching on August 31 (local time) shows the SAFC birthday greeting, counting
years since the first release in 2018. The light birthday background lasts for
that session; closing the greeting dismisses it until the next launch.

- **Project:** add MIDI files with the picker or drag and drop, select several
  files with Ctrl, and edit per-file or global PPQN, tempo, offset, selection,
  processing groups, event filters, channel splitting, track collapse, running
  status, and related processor settings. Selected files can receive copied
  processing settings. The project retains stable file identities when other
  entries are removed. Merge progress and cancellation are part of the same
  workspace.
- **Transform maps:** edit cut/transpose, velocity, and 14-bit pitch-bend maps
  using native numeric controls and editable canvases. Copy/paste and map reset
  operate on the corresponding map type. Processing jobs receive their own map
  copies so later UI edits cannot change an in-flight merge.
  Cut/transpose shows the shifted output piano above the fixed input piano;
  vertically aligned keys show each source-to-output mapping. Drag the lower
  piano to set the input cut range.
- **Player:** use normal MIDI files or compressed/nested archive sources; choose
  a member when an archive contains several candidates. Select a MIDI device or
  embedded SYNCore, play, pause, stop, seek, adjust the logarithmic visible-time
  range, and choose simulated lag or the existing overlap modes. Space toggles
  play/pause while the player is focused. Opening another file while a session
  runs stops that session and opens the new file.
- **MIDI editor:** load/save/export MIDI, select tracks and draw channels, rename
  tracks, edit meta events, draw/erase/move/resize/stretch notes, edit velocity
  and controllers, copy/paste/duplicate, quantize, and undo/redo. Chopper, Flip, Claw, and LFO retain
  Preview/Accept/Cancel transactions. Editor playback streams a snapshot of
  unsaved edits into the shared player; its independent reader factory also
  supports MP4 export without an intermediate MIDI save.
- **Analysis** shows total **Note Ons** and **Complete note pairs** above the graphs.
  Every positive-velocity Note On counts as a start. A Note Off or zero-velocity
  Note On completes one open note on the same track, channel and key. Unmatched
  starts count only toward Note Ons. Inspect tempo, polyphony, and notes per
  second, zoom and pan in ticks or seconds, query exact values, and convert
  between tick and time.
  Collected timing can be applied to the corresponding project MIDI. Export
  combined CSV/ATRAW data, tempo CSV, or notes-per-second CSV. Dense graph display
  uses bounded envelopes while exact queries and exports retain source data.
- **Video render:** configure dimensions, frame rate, visible time, tail,
  H.264 video bitrate, AAC bitrate/rate, and SYNCore settings. Audio and video
  render on owned workers with progress, preview frames, and cancellation.
  Regular files, selected archive members, and editor snapshots use independent
  audio/video readers.
- **Settings:** apply processing defaults (new MIDIs use edited defaults at once;
  applying them to existing MIDIs asks first), choose appearance and interface
  scale (fonts and controls are rebuilt at the chosen size),
  configure SYNCore, and explicitly save preferences. Automatic updates check
  published stable releases and download a newer version in the background.
  A prepared update installs when SAFC closes normally; **Restart to update**
  follows the normal unsaved-editor/running-job confirmation. **Check for updates**
  also works when automatic downloads are disabled. **Project / releases** opens
  the release notes and manual downloads.

![The native ImGui MIDI editor](editor.png)

### Editor input

Open **Meta events...** to see the active track's events in tick order. Choose a
track in the dialog to inspect it without changing the piano roll selection.
Select a row, edit the tick, type or value, then click **Apply changes**. Use
**New event** and **Add event** to insert one at an exact tick. The default tick
is the start of the current view. **Delete** removes only the selected event.
Each change uses the MIDI editor's undo history.

Enter text for names, lyrics, markers and cues, BPM for tempo, or the musical
values for time and key signatures. **Other (hex)** accepts a hexadecimal type
and the payload bytes. SAFC writes the event header, length and end-of-track
event automatically. Use **Save as...** or **Export MIDI...** to write the edits.

The default tool draws on empty space and moves existing notes. Drag a note's
right edge to resize; hold Ctrl on that edge to stretch the selection. Shift-drag
adds a selection rectangle, and Shift+Alt removes notes from the selection.
Right-click erases an active-track note; over empty space it clears the
selection, as do Esc, Ctrl+D, and **Deselect**. As in FL Studio, a double
right-click on a visible ghost note switches to its track.
Clicking a note picks its length and velocity for the next drawn note; the draw
channel changes only through its buttons. The separate Select and Erase tools
are also available. Snap offers straight 1/4 to 1/64 grids, 1/4 to 1/16
triplets, and Off.

Middle-drag pans time. The wheel zooms around the pointer; Shift+wheel scrolls
time. The wheel over the keyboard zooms pitch, and right-dragging the keyboard
scrolls pitch. Alt bypasses snap for supported note gestures, including the end
of a drawn note. The controller lane paints with left-drag and creates a ramp
with right-drag. Its targets are velocity, pitch bend, pan, channel volume, and
tempo; LFO targets the first four. Pitch bend, pan, and volume edit the draw
channel shown under the lane label. The tempo lane has an adjustable logarithmic
range, 20-400 BPM by default and widenable to MIDI's full tempo limits, plus
exact tick/BPM entry for inserting tempo points. A controller or tempo value set
before the visible range still applies, so its line enters at the lane's left
edge, and the lane tooltip names the point in effect under the pointer. A note
held from before the view keeps its velocity stem at that edge, capped by a
short flag instead of a dot.

| Shortcut | Action |
| --- | --- |
| Ctrl+Z / Ctrl+Y or Ctrl+Shift+Z | Undo / redo |
| Ctrl+C / X / V / B | Copy / cut / paste at the pointer / duplicate after the selection |
| Ctrl+A / Ctrl+D | Select the active track (all tracks with **Select across tracks**) / deselect |
| Shift+C / Alt+C | Select draw channel / assign it to selection |
| Arrow keys | Move by grid step or semitone, stopping at the score and key-range edges |
| Ctrl+Up / Ctrl+Down | Transpose by an octave when the whole selection fits |
| Delete / Q | Delete selection / quantize |
| Space | Play from the visible start, or stop current playback |
| Ctrl+O / Ctrl+S | Open / save as |
| Alt+U / Y / W / O | Chopper / Flip / Claw / LFO |
| Alt+V / Esc | Toggle ghost tracks / cancel a gesture, or deselect |

As in FL Studio's piano roll, Ctrl+V pastes the copied notes at the snapped tick
under the pointer (Alt skips snap), keeping their keys and relative timing; the
Paste button, or Ctrl+V with the pointer outside the notes, pastes at the first
grid line of the view. Pasted notes stay selected for dragging. The status line
reports each clipboard, delete, and quantize count. A completed tool preview becomes one undo entry only after
Accept; slider changes refresh the preview when released. Cancel restores
its original notes, selection, and modified state. Note and controller gestures
commit on release. Save writes to a temporary sibling and replaces the selected
output only after successful export; a failed replacement keeps the old output
and leaves the document marked modified. Export MIDI leaves the modified flag
unchanged. Choose an output different from the currently memory-mapped source.

### Patterns and playlist

Open a MIDI and enable **Playlist**. The **Backbone** roll holds notes outside
patterns. Each pattern can contain notes and other events across multiple MIDI
tracks. Each clip plays a slice of that source in the song.

The playlist and **Compare patterns** roll share these controls.

| Gesture | Action |
| --- | --- |
| Wheel | Scroll through pattern rows or pitches |
| Ctrl+wheel | Zoom time around the pointer, or zoom pitch over the comparison keyboard |
| Shift+wheel or horizontal wheel | Scroll along the timeline |
| Middle-drag | Pan both axes |
| Right-drag on the comparison keyboard | Scroll pitches |

**Fit** restores the time range and, in the comparison roll, fits the visible
track's pitches. Navigation also works while previewing a merge.

1. Enable **Select across tracks**, box-select notes in the roll and click
   **Extract pattern**. The first clip keeps their original timing. Alternatively,
   **New pattern** creates an empty source. **Import MIDI** scales notes to the
   song's PPQN. Check **Include events** before importing to bring in controllers
   and other events too. Click an empty spot on the source's row and choose
   **Place** to insert a clip there.
2. **Duplicate** appends a linked copy. Drag a clip to move it or drag either
   edge to trim it. Hold Alt to bypass snap. For precise edits, enter the song
   **Start**, source **Offset** and **Length** in ticks, then click **Apply**.
   A length of zero plays to the source end.
3. Double-click a clip to edit and audition its source. **Apply to song** updates
   every linked clip. Choose **Make unique** before editing just one occurrence.
   **Properties** changes the source name and length.

Turning off **Select across tracks** or hiding **Playlist** keeps only the
active track's notes selected. This also applies when returning from a
pattern draft or restoring a selection with Undo.

Clips reserve their full time range on every track with source notes, including
rests. If another clip or a Backbone note overlaps, move or trim a clip, select
notes and use **Move to this track** with cross-track selection enabled, or
choose **Route to new tracks**. SAFC reuses free time on dedicated routing
tracks before adding another track. MIDI channels stay unchanged.

**Save as...** stores the playlist in a playable MIDI once track overlaps are resolved.
**Export MIDI...** writes a flat song. **Export pattern** writes the full source
as a standalone MIDI. Both song outputs bake in Backbone placement and discard
trimmed Backbone notes. Backbone events stay at their song ticks. See the
[MIDI pattern format](../SAFC_InnerModules/MIDI_PATTERNS.md)
for storage and recovery details.

#### Transfer events

**Extract pattern** moves only notes. Use **Transfer events...** to move or copy
controllers, tempo changes, markers and other events between Backbone and
patterns or between two patterns. **Align clips** matches song time using the
chosen clips. **Align variant** maps a pending pair to the original slice,
as in the comparison roll. **Same ticks** keeps the numeric tick positions. Filter by type,
track or tick range, then select individual rows or **Select filtered**.
Check the **Plays** count before **Move selected** or **Copy selected**. Each
destination clip repeats events inside its slice. Tempo changes affect the
whole song. Track names stay with their MIDI tracks.

#### Compare patterns

When linked copies disagree on load, SAFC groups identical changes to the
same slice into one variant. Each clip keeps its placement and routing.
For example, changing one of twelve identical repeats creates one pending
review, even if the first repeat was edited. Pending reviews survive
**Save as...**. Open **Compare...** and
choose a pending pair or any two patterns. For a cropped repeat, the roll
shows only the corresponding slice of the original.

Grey notes match. Amber shows the original and teal shows the variant.
Taking a teal-only note adds it. Taking an amber-only note removes it.
Notes with the same start, track, channel and pitch can change length or
velocity in one step. Hover for details. Click a change to toggle it or
choose among stacked notes. Drag to take changes or Alt-drag to keep originals.
**Take visible** respects the track, key and tick filters. Check **Preview result**
before **Merge selected** updates all clips linked to the original.

The variant stays independent unless you check **Relink variant clips**, which
redirects its clips to the original and removes the variant. Non-note events
must match before relinking. **Keep separate** dismisses a pending comparison
without changing either pattern. Merging without relinking keeps a pending
review open until you choose **Keep separate** or relink. Song Undo reverses
a merge, a decision to keep both versions, or an event transfer.

![MIDI analysis in folded ImGui panels](analysis.png)

## Build and run

The frontend's `.clang-format` follows the existing tab indentation and Allman
braces. Keep control flow and widget calls on separate lines. Split panel drawing
at UI sections and keep canvas geometry separate from input handling; each
function should make its ImGui Begin/End and Push/Pop pairs easy to follow. Use
enums for modes and names for domain limits, hit tolerances, and shared layout
dimensions. Preserve model IDs and the order of controls when refactoring.

The frontend currently requires Windows, a C++23-capable MSVC toolchain, and an
OpenGL 3.3 compatibility context. Initialize the submodules and use the static CRT
vcpkg triplet. The additional frontend dependencies are `glfw3` and `imgui` with
`glfw-binding` and `opengl3-binding`; the complete dependency list remains in the
repository's `dependencies.txt`. The implementation uses the installed standard
Dear ImGui 1.91.9 and GLFW 3.4 APIs, without a docking fork.

From an x64 Visual Studio developer shell:

```powershell
git submodule update --init --recursive
cmake -S . -B build/imgui -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static `
  -DSAFC_BUILD_IMGUI=ON -DBUILD_TESTING=ON
cmake --build build/imgui --target SAFC SAFCImGui
& ./build/imgui/SAFC.exe
```

`SAFC_BUILD_IMGUI` defaults to `ON`. `SAFC_BUILD_IMGUI_PREVIEW=ON` remains an
accepted enabling alias for old build scripts. The `_SAFC_` CMake entry point
supports the same options. `SAFC_ENABLE_SYNCORE=OFF` builds with external MIDI
output and disables functionality that requires embedded synthesis.

Alternatively, open the repository's `SAFC2.sln` in Visual Studio 2026, or build
it directly with MSBuild after enabling vcpkg integration (`vcpkg integrate install`):

```powershell
MSBuild.exe SAFC2.sln /m /p:Configuration=Release /p:Platform=x64
```

The native `SAFC2` project builds the same sources as CMake. The Release executable is `build/msbuild/x64/Release/SAFC2/SAFC.exe`.
Debug/Release and x64/x86 are available. x86 maps to the `Win32` output directory.
The project uses the v145 toolset and the latest installed Windows SDK.
Both build systems embed the same icon and version resource.

### Deep MIDI diagnostics

Choose **Diagnostics** > **Open MIDI...** to inspect a raw file, including one
that Project rejects. For a file already in Project, select it and choose
**Diagnose**. Both inspect the original bytes without applying project edits.
Normal playback and merge behavior are unchanged.

Select a finding to see the suspected byte in brackets, its absolute offset
in hexadecimal and decimal, and the downstream failure and resume positions
when known. Tracks are numbered from 1. **Errors only** filters out warnings
when both are present. **Copy details** copies the selected explanation and
byte context. The inspector retains up to 128 examples per issue and includes
all occurrences in the totals.

The inspector checks headers, timing division, chunk boundaries, end markers,
variable-length quantities, event data, known meta lengths, running status
and note pairing. After a decoding error it can test recent event boundaries
for a missing delta, check whether a writer carried running status across a
meta or SysEx event, or look for several consistent events in the same track.
An isolated long run of zeros can be valid and only warrants a warning.

**Relative tick** (shown with a plus sign) means the original absolute time
is unknown after a gap or missing delta. Counts include events decoded under
the proposed interpretation, including meta events, SysEx and end markers.
These are clues for manual recovery. A valid parse cannot prove that the
original event identities and timing survived.

**Save corrected copy...** appears only when all errors can be addressed by
one-byte length substitutions on known meta events, with no skipped bytes or
omitted findings. For example, a tempo event may declare two bytes where
reading three restores alignment with the following events. SAFC checks the
reviewed findings again, changes only those length bytes and rescans a
temporary copy before publishing it under a new name. Existing files are
never replaced. Guessed statuses, missing waits and gaps cannot be exported.
The usual merge processor already rebuilds track sizes and writes end markers.

The same inspector is available from a terminal.

```powershell
SAFC.exe --diagnose input.mid
SAFC.exe --diagnose input.mid --save-copy corrected.mid
```

The first command prints a read-only report. The second requests all supported
corrections. Exit code 0 means inspection found no errors (warnings are allowed)
or a requested copy was saved. Code 2 means the inspection found errors or the
requested corrections were unavailable. Code 1 indicates an argument, I/O or
verification failure.

### SAFOR export

Select a MIDI in **Project**, click **SAFOR...** under **Selected MIDI**, choose
a mode and click **Export MIDI...**. The export reads the original file without
applying project edits. You can cancel it from the project status area.
The destination is replaced only when the export finishes.

The built-in processor is adapted from [SAFOR 1.6.0](https://github.com/DixelU/SAFOR/tree/088bbfdddbc894b21b63bdd3b89367355e99371f).
It accepts standard format 0 and 1 MIDIs and writes a format 1 MIDI with one
track per surviving source track and channel pair. **Only notes and tempo
changes are exported.** Controllers, instruments, text, pitch bends and SysEx
are discarded. Playback and video overlap settings are independent.

| Mode | Effect |
| --- | --- |
| Remove overlaps | Resolve notes that start on the same tick and key across tracks and channels. A replacement inherits the loudest velocity it covers. |
| Remove overlaps and sustains | Also trim covered portions of held notes. A covered note can resume at velocity 1 when it becomes visible again. |
| Filter by velocity only | Keep notes at or above the chosen velocity, including overlaps. |

Run the same export from the command line with a separate output path.

```text
SAFC.exe --safor input.mid output.mid
SAFC.exe --safor input.mid output.mid --sustains
SAFC.exe --safor input.mid output.mid --velocity 40
```

### JSON command line

Passing a JSON configuration runs the processing workflow without creating the
GUI. The same applies through either executable name:

```powershell
& ./build/imgui/SAFC.exe ./merge.json
& ./build/imgui/SAFC.exe --help
```

```json
{
  "global_ppq_override": 960,
  "save_to": "C:\\MIDIs\\merged.mid",
  "files": [
    {
      "filename": "C:\\MIDIs\\input.mid",
      "offset": 0,
      "selection_start": 0,
      "selection_length": -1,
      "piano_only": true
    }
  ]
}
```

Relative paths resolve from the current working directory. `--help` describes
all supported settings and ranges. Inputs and overrides are validated before a
merge starts, unknown or misspelled keys are rejected (keys beginning with `$` or
`_` are ignored for schemas and comments), signed 64-bit per-file tick values retain their integer precision,
and output cannot replace an input MIDI. Normal CLI runs read saved defaults and
do not write preferences. A MIDI filename argument opens the interactive
workspace; the normal picker and drop path add MIDIs to the project.

## State, workers, and persistence

The frontend composition root in `main.cpp` owns sessions and passes focused
references into panels. UI state is typed data, rather than being recovered from
a global window-handler map. `platform_dialogs.h` carries callbacks bound to the
native owner window, keeping platform handles out of panel models.

| Owner | State and responsibilities |
| --- | --- |
| `project_session` | File identities, processing options, defaults, immutable merge snapshots, load/merge jobs |
| `playback_session` | MIDI player, selected output/source, synthesis settings, playback/cancellation workers |
| `editor_panel::impl` | MIDI document and history, canvas gestures, tool transactions, serialized load/save/preview jobs |
| `analysis_panel::impl` | Analysis and export jobs, published result, plots and exact queries |
| `video_export_panel::impl` | Offline renderer, captured settings, progress, cancellation, UI-context preview texture |
| `mapping_panel` | Typed map editors, gestures, clipboard values |
| `preferences_store` | Import and explicit persistence of application defaults |
| `update_service` | Version/release checks, cancellable download, validated staging and replacement on normal exit |

Workers receive owned requests, publish data or synchronized snapshots, and never
call ImGui or look up GUI objects. Completion is consumed on the UI thread,
including while an editor panel is hidden. Shutdown cancels and joins workers,
stops playback and the synth in their required order, and releases preview/GL
resources before destroying the graphics context.

`app/project_model.*` defines the project data shared by the workspace and the CLI. `SAFC_InnerModules/core_support.h` declares common helpers and diagnostics for the MIDI core.

Common application and SYNCore preferences are imported from
`HKCU\Software\SAFC`. **Phase decorrelation** uses `SYNCORE_PHASE_STRENGTH_PERCENT`
and defaults to 100% regardless of the previous `SYNCORE_PHASE_MODE` value.
A saved 0% selects direct sampling and skips phase preparation.
Preferences are written through explicit **Apply and save**
or **Save preferences** actions. **Download updates automatically** is saved
immediately to the existing `AUTOUPDATECHECK` value, preserving legacy opt-outs.
Window positions and sizes use Dear ImGui's
separate `%LOCALAPPDATA%\SAFC\imgui.ini` file. Smoke and regression modes do not
change registry preferences or the user's saved workspace layout.

Merges use an owned settings snapshot and a unique sibling work directory. Only
a completed output replaces the chosen destination; cancellation, input errors,
and write failures preserve the previous destination. When **Remove intermediate
files** is disabled, the processed files are retained in a reported
`<output>.parts-<id>` directory. Their names include the input index, original
filename, and editable intermediate suffix. Other runs clean up their work files.
The saved preferences also import the existing player render settings.

The executable embeds its icon and version resources, and applies the embedded
icon to the native window/taskbar. The updater compares the embedded product
version with the latest published stable release and selects the matching
`SAFC64.7z` or `SAFC32.7z` asset. See [RELEASING.md](RELEASING.md) for packaging
and the compatibility requirements for delivering 2.0 to existing installations.

## Validation and current boundaries

Build the default test targets, then run:

```powershell
cmake --build build/imgui
ctest --test-dir build/imgui -R '^safc-(imgui-|midi-patterns|visual-algorithms)' --output-on-failure
```

| CTest name | Coverage |
| --- | --- |
| `safc-imgui-smoke` | Hidden OpenGL workspace, transport/input and screenshot capture |
| `safc-imgui-workflows` | Project/editor/analysis workflow integration and workspace capture |
| `safc-imgui-editor` | Owned load, note/controller gestures, tools, save/reload, destination preservation, real ImGui input, selective pattern merges, event transfers, stable track IDs, expanded tool/combo ID checks and silent playback |
| `safc-midi-patterns` | Cross-track extraction, linked slices, comparison, event ownership, save and reload, Backbone trims and oversized track splitting |
| `safc-imgui-analysis` | Tempo integration, graph peaks, exact CSV/ATRAW exports, native map rendering, graph/checkbox ID isolation and clicks, cancellation and invalid input |
| `safc-imgui-widget-ids` | Conflict-detector negative control, duplicate names, literal `##`/`###` labels, multiline rows, native selection, folded window maximize/restore and per-file property IDs |
| `safc-imgui-mapping-ids` | All map windows, extended keyboard banks, numeric step buttons, expanded points, segment mode and disabled branches |
| `safc-imgui-mapping-layout` | Fixed canvas bounds through native segment start, completion, cancellation and restart for velocity and pitch maps |
| `safc-imgui-key-map` | Shifted output piano, octave alignment, fixed source keys, cut highlighting, extreme transpositions and native bank-aware cut dragging |
| `safc-imgui-playback` | External sources, nested/archive member selection, cancellation, replay and actual short sine-based MP4 rendering |
| `safc-imgui-piano-render` | Real OpenGL pixels in all overlap modes; catches the x86 diagonal-border regression |
| `safc-visual-algorithms` | Exact overlap fragments/order against the original algorithm and editor display snapshots through filtering, selection, edits, undo and redo |
| `safc-imgui-cli` | JSON validation, integer precision, input identity, processing output and diagnostics CLI |
| `safc-midi-diagnostics` | Synthetic corruption, conservative corrections, byte preservation, cancellation and bounded reporting. Enable `SAFC_BUILD_PROCESSOR_TESTS` to build it. |
| `safc-imgui-update` | Stable release/architecture selection, bounded extraction, offline staging, cancellation, replacement of a running local fixture, rollback and backup retention |
| `safc-imgui-update-preferences` | Legacy update opt-out import and persistence in an isolated temporary registry subtree |
| `safc-imgui-window-icon` | Embedded resources in both executables and matching native large/small icon pixels |

ID regressions use the same counter as Dear ImGui's runtime conflict warning;
rendering geometry alone does not detect these conflicts. Keep diagnostic
highlighting enabled. Scope repeated controls with stable model IDs, and use
`widgets.h` for selectable user text so names are not parsed as ImGui labels.
Canvases use explicit hidden IDs independent of their visible captions.

The hidden capture modes are `--smoke <capture.bmp>` and
`--workflow-smoke <capture.bmp>`. Fixtures and generated outputs stay beside the
test captures or in the test output directories. Transport tests explicitly use
a silent output; MP4 regressions synthesize their own short sine audio offline.
These checks do not establish audible quality on physical MIDI devices, every
SF2/SFZ bank, or sustained performance on the user's dense MIDI collections.
Updater regressions use local executable copies and an injected transport; they
never install a downloaded release. `safc-imgui-update-tests --check-live` exercises
the production HTTPS metadata request without downloading or running an asset.
The preference regression redirects HKCU only inside its test process and cleans
up its private volatile subtree, leaving the real SAFC preferences untouched.

The editor writes format-1 MIDI with up to 65,535 physical tracks. Extra tracks
created by conflict resolution or oversized track splitting count toward this
limit. Captured non-note events are retained, but original
binary event layout/running-status formatting is not preserved. SMPTE division
is not represented as native SMPTE editor timing. Loading, tool transforms,
playback snapshot creation, and saving can still require substantial memory for
large scores; the UI's viewport queries avoid copying the entire score every
frame, but are not a guarantee for arbitrary black-MIDI density. MIDI source
replacement during editor Save is deliberately rejected while that source is
memory mapped. MP4 export remains dependent on Windows Media Foundation and an
available OpenGL compatibility renderer.

## Player and editor performance

The default player overlap pass uses the existing start-time ordering to merge
covered intervals with a stack. It runs in linear time instead of shifting a
growing interval vector for every note. Fragment colors and drawing order stay
the same; this also applies when the shared player draws video-export frames.

The ImGui editor takes one reusable visible-note snapshot per frame, including
selection flags. The roll and velocity lane share it, avoiding duplicate range
queries, a temporary selection tree, and a mutex acquisition for each velocity
stem. Notes outside the pitch view still appear in the velocity lane. Hidden
ghost tracks are filtered before copying. The snapshot is refreshed each frame,
so edits and selection changes need no cache-invalidation machinery.

Enable the optional CPU benchmark in an existing CMake build:

```powershell
cmake -S . -B build/imgui -DSAFC_BUILD_VISUAL_BENCHMARKS=ON
cmake --build build/imgui --target safc-visual-benchmark
```

Run `safc-visual-benchmark` from a writable output directory. With no argument it
writes a 65,536-note synthetic MIDI there; an optional MIDI path measures that
file's opening editor view. Each case reports the median of 15 warmed samples.
The player cases time overlap removal alone; editor cases time CPU frame
generation, excluding loading and GPU submission.

Measured on 2026-10-15 with MSVC 19.51, x64 Release, pinned to logical CPU 0:

| Case | Before (ms) | After (ms) |
| --- | ---: | ---: |
| Player overlap, 1,000 disjoint spans on one key | 0.0455 | 0.0016 |
| Player overlap, 10,000 spans | 6.6292 | 0.0158 |
| Player overlap, 50,000 spans | 185.9320 | 0.0826 |
| Dense editor frame, 572,296 vertices | 8.3807 | 5.5001 |
| Hypernova opening editor view, 5,988 vertices | 0.0533 | 0.0474 |

Synthetic figures are the medians of three alternating before/after runs;
Hypernova used one pair. Baseline was `d58f013`. Editor vertex/index counts and
overlap checksums matched. The large player gain is an intentionally extreme
overlap-stage case, not a whole-player frame-rate claim. Hypernova's opening
view is sparse and does not establish performance across the full song.
