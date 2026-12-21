# SAFC Porting Analysis: Linux (x64/arm64) and Android (arm64)

**Date**: 2026-11-27  
**Status**: Analysis complete — not yet implemented

---

## Current Architecture Summary

SAFC is a C++23 MIDI application with:
- **GUI**: Dear ImGui + GLFW + OpenGL 3.3 (compat profile)
- **Core**: Custom MIDI processing, SYNCore synthesizer (AVX2-optimized on x86_64)
- **Dependencies**: Boost, LibArchive, zstd, btree (custom), JSON (custom)
- **Build**: CMake 3.30+, MSBuild on Windows
- **Windows-specific code**: File dialogs (COM), Media Foundation video export, WinHTTP updates, registry, shell integration

---

## 1. Platform Abstraction Layer Needed

### File Dialogs (`platform_dialogs.h` + `main.cpp:114-207`)
- **Current**: Windows `OPENFILENAMEW` / `GetOpenFileNameW` / `GetSaveFileNameW`
- **Linux**: `zenity`/`kdialog` (GTK/Qt) or `xdg-desktop-portal` (sandboxed)
- **Android**: `ACTION_OPEN_DOCUMENT` / `ACTION_CREATE_DOCUMENT` intents via JNI
- **Strategy**: Abstract behind `native_dialogs` struct (already well-designed)

### Window Icon (`window_icon.h/cpp`)
- **Current**: `GLFW_EXPOSE_NATIVE_WIN32` + `glfwGetWin32Window()` + `LoadImageW`/`SendMessage`
- **Linux**: GLFW `GLFW_EXPOSE_NATIVE_X11` / `GLFW_EXPOSE_NATIVE_WAYLAND` + `XSetWMHints` / Wayland protocol
- **Android**: Not applicable

### Update Service (`update_service.cpp`)
- **Current**: WinHTTP (`WinHttpOpen`/`WinHttpConnect`/`WinHttpSendRequest`)
- **Linux**: `libcurl` (transitive via LibArchive) or `cpp-httplib`
- **Android**: `libcurl` or Java `HttpClient` via JNI

### Video Export (`simple_player_video_export.cpp` + `video_export_panel.cpp`) — **MAJOR EFFORT**
- **Current**: **Windows Media Foundation** (heavily Windows-specific)
  - `mfapi.h`, `mfidl.h`, `mfreadwrite.h`, `mftransform.h`, `codecapi.h`
  - Hardware encoder enumeration via MF
  - ASF (WMV) and MP4 container writing via MF
- **Linux**: **FFmpeg** (libavcodec/libavformat/libavutil) + VAAPI/NVENC/AMF for HW encoding
- **Android**: **MediaCodec** / **MediaMuxer** (Java/Kotlin, JNI bridge) or FFmpeg

### Audio Output (`SYNCore/SAFSYN/windows_synth.cpp`)
- **Current**: WASAPI + `winmm` fallback
- **Linux**: **PipeWire** (preferred) / **PulseAudio** / **ALSA**
- **Android**: **AAudio** / **Oboe** (C++ wrapper)

### MIDI I/O
- **Current**: WinMM `midiOutOpen` / `midiInOpen`
- **Linux**: **ALSA Sequencer** / **JACK** / **PipeWire** MIDI
- **Android**: **MidiManager** / `MidiDevice` (Java, JNI)

### Registry/Preferences Storage
- **Current**: Windows Registry (`WinRegWrappers.h` exists)
- **Linux**: `~/.config/SAFC/` (XDG Base Directory) — plain files
- **Android**: `SharedPreferences` or app-private files

### Shell Integration (`main.cpp:1027-1029`)
- **Current**: `ShellExecuteW` for URLs
- **Linux**: `xdg-open` / `gio open`
- **Android**: `Intent.ACTION_VIEW` via JNI

---

## 2. Build System Changes

### CMake (already cross-platform friendly)
- ✅ CMake 3.30+ with C++23
- ✅ `find_package` for Boost, LibArchive, zstd, imgui, glfw3, OpenGL
- ❌ `enable_language(RC)` for `.rc` resource compilation
- ❌ `WIN32` executable property
- ❌ Windows libraries: `comdlg32`, `shell32`, `ole32`, `winmm`, `mfplat`, `mfreadwrite`, `mfuuid`, `mf`, `propsys`, `winhttp`, `version`, `advapi32`, `oleaut32`, `comctl32`

**Needed**:
```cmake
if(WIN32)
  target_link_libraries(safc_imgui_core PRIVATE comdlg32 shell32 ole32 winmm mfplat mfreadwrite mfuuid mf propsys winhttp version advapi32 oleaut32)
elseif(UNIX AND NOT ANDROID)
  target_link_libraries(safc_imgui_core PRIVATE dl pthread m ${GLFW_LIBRARIES} ${OPENGL_LIBRARIES} curl pipewire-0.3 alsa ffmpeg_libs)
elseif(ANDROID)
  target_link_libraries(safc_imgui_core PRIVATE log android EGL GLESv3 curl mediandk oboe ffmpeg_libs)
endif()
```

### Resource Files
- Windows: `.rc` / `.ico` via `rc.exe`
- Linux: `.desktop` + `.png`/`.svg` in `hicolor`
- Android: `res/` + `AndroidManifest.xml`

---

## 3. SYNCore Porting Details

| Component | Windows | Linux | Android |
|-----------|---------|-------|---------|
| Core DSP | Portable ✅ | Portable ✅ | Portable ✅ |
| AVX2 mixer | `/arch:AVX2` | `-mavx2` (x64) | **NEON rewrite needed** |
| Audio output | WASAPI/WinMM | PipeWire/PulseAudio/ALSA | AAudio/Oboe |
| MIDI I/O | WinMM | ALSA Seq/JACK/PipeWire | MidiManager (JNI) |
| SoundFont loading | Portable (SF2/SFZ) | Same ✅ | Same ✅ |

**AVX2 → NEON**: `cohort_mixer_avx2.cpp` uses explicit AVX2 intrinsics. Need `cohort_mixer_neon.cpp` for arm64.

---

## 4. Android-Specific Considerations

### Application Model
- No `WinMain` — uses `android_main` (via `android_native_app_glue`)
- Event loop: `ALooper_pollAll` + `APP_CMD_*`
- Single fullscreen surface, touch/keyboard/gamepad input

### OpenGL → OpenGL ES
- Current: OpenGL 3.3 **compatibility profile**
- Android: **OpenGL ES 3.0+** (no compat profile)
- ImGui backend supports `#version 300 es`
- Shaders: `#version 330` → `#version 300 es`, `texture2D` → `texture`

### GLFW on Android
- GLFW 3.4+ has experimental Android support
- Alternative: **SDL3** (better Android support) or native `ANativeWindow` + EGL

### JNI Bridges Needed
- File picker, MIDI, Audio (Oboe), Video (MediaCodec), HTTP (libcurl works natively), Preferences

### Build System
- CMake + Android NDK (`android.toolchain.cmake`)
- `build.gradle` for APK/AAB packaging

---

## 5. Effort Estimate

| Component | Linux x64 | Linux arm64 | Android arm64 |
|-----------|-----------|-------------|---------------|
| CMake/Build | 1-2 weeks | +1 week | +2 weeks |
| File Dialogs | 1 week | Same | 1-2 weeks |
| Window/Icon | 1 week | Same | N/A |
| Update Service | 1 week | Same | 1 week |
| Audio Output | 2-3 weeks | Same | 2-3 weeks |
| MIDI I/O | 2 weeks | Same | 2-3 weeks |
| **Video Export** | **4-6 weeks** | Same | **6-8 weeks** |
| **AVX2→NEON** | N/A | **3-4 weeks** | **3-4 weeks** |
| OpenGL→GLES | N/A | N/A | 1-2 weeks |
| Android Lifecycle | N/A | N/A | 2-3 weeks |
| Testing/CI | 1-2 weeks | +1 week | +2 weeks |
| **Total** | **~3-4 months** | **+1-2 months** | **+3-4 months** |

---

## 6. Recommended Migration Strategy

### Phase 1: Linux Desktop (x64 first, then arm64)
1. Create `platform/` abstraction layer:
   - `file_dialogs.h/cpp` (zenity/kdialog/portal / Android JNI)
   - `http_client.h/cpp` (libcurl)
   - `audio_backend.h/cpp` (PipeWire → PulseAudio → ALSA / Oboe)
   - `midi_backend.h/cpp` (ALSA Seq / MidiManager JNI)
   - `video_export.h/cpp` (FFmpeg / MediaCodec JNI)
   - `preferences.h/cpp` (XDG files / SharedPreferences JNI)
   - `shell.h/cpp` (xdg-open / Intent JNI)
   - `window_icon.h/cpp` (X11/Wayland / N/A)
2. CMake: Platform conditionals
3. SYNCore: `linux_synth.cpp` (PipeWire), `cohort_mixer_neon.cpp` (arm64)
4. CI: GitHub Actions (ubuntu-latest x64 + arm64)

### Phase 2: Android
1. Replace GLFW with SDL3 or native `ANativeWindow` + EGL
2. OpenGL → OpenGL ES 3.0 shaders
3. JNI layer for all platform services
4. Gradle + CMake NDK toolchain
5. APK packaging, permissions

### Phase 3: Shared Polish
- Unified CI (Linux x64/arm64 + Android)
- Automated releases (GitHub Actions → Google Play / Flathub / AppImage)

---

## 7. Key Files to Modify/Create

```
platform/
├── CMakeLists.txt
├── file_dialogs.h/cpp
├── http_client.h/cpp
├── audio_backend.h/cpp
├── midi_backend.h/cpp
├── video_export.h/cpp
├── preferences.h/cpp
├── shell.h/cpp
├── window_icon.h/cpp
│
SYNCore/SAFSYN/
├── linux_synth.cpp          # PipeWire output (new)
├── android_synth.cpp        # Oboe output (new)
├── cohort_mixer_neon.cpp    # NEON for arm64 (new)
│
_SAFC_/imgui/
├── main.cpp                 # Platform abstraction entry
├── video_export_panel.cpp   # Use platform::video_export
├── update_service.cpp       # Use platform::http_client
│
CMakeLists.txt               # Platform conditionals
_SAFC_/CMakeLists.txt
_SAFC_/imgui/CMakeLists.txt
SYNCore/CMakeLists.txt
```

---

## 8. New Dependencies

| Platform | Dependencies |
|----------|--------------|
| **Linux** | `libcurl`, `pipewire-0.3`, `libpulse`, `alsa-lib`, `ffmpeg` (libavcodec, libavformat, libavutil, libswscale, libswresample), `xdg-desktop-portal`, `zenity`/`kdialog` (runtime) |
| **Android** | `libcurl` (NDK), `oboe`, `ffmpeg` (NDK), Android NDK r26+, Gradle 8+, AGP 8+ |

---

## Summary

- **Linux x64**: ~3-4 months — platform abstraction + FFmpeg + PipeWire
- **Linux arm64**: +1-2 months — NEON port of AVX2 mixer
- **Android arm64**: +3-4 months — JNI bridges, OpenGL ES, Android lifecycle, Gradle, MediaCodec

**Biggest component**: Video export (Media Foundation → FFmpeg/MediaCodec) — 4-8 weeks alone.

**Recommendation**: Start with Linux desktop (x64), validate abstraction layer, then extend incrementally.