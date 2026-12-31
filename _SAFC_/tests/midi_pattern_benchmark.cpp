#define NOMINMAX
#include <Windows.h>
#include "../SAFC_InnerModules/midi_editor.h"
#include "../imgui/editor_playlist.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using bytes = std::vector<unsigned char>;

void require(bool ok, const char* error)
{
    if (!ok) throw std::runtime_error(error);
}

// Discard one warm-up. Verification and teardown run outside the timed region.
template<class Measure, class Check>
double median_ms(Measure measure, Check check)
{
    using clock = std::chrono::steady_clock;
    std::array<double, 5> times{};
    for (int pass = -1; pass < int(times.size()); ++pass)
    {
        const auto start = clock::now();
        measure();
        const auto elapsed = std::chrono::duration<double, std::milli>(clock::now() - start);
        check();
        if (pass >= 0) times[pass] = elapsed.count();
    }
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}

void fixture(const fs::path& path, unsigned count)
{
    // Uniform single-tick pulses. No playback device or MIDI installation required.
    const unsigned size = count * 8 + 4;
    bytes data{'M','T','h','d',0,0,0,6,0,1,0,1,1,224,'M','T','r','k'};
    for (int shift : {24, 16, 8, 0}) data.push_back(static_cast<unsigned char>(size >> shift));
    for (unsigned i = 0; i < count; ++i)
        data.insert(data.end(), {0,0x90,60,100,1,0x80,60,64});
    data.insert(data.end(), {0,0xFF,0x2F,0});
    std::ofstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.write(reinterpret_cast<const char*>(data.data()), data.size());
}

void repeat_case(const fs::path& dir, unsigned notes, unsigned played, unsigned copies)
{
    const auto path = dir / "repeats.mid";
    fixture(dir / "source.mid", notes);
    midi_editor editor;
    require(editor.load_file((dir / "empty.mid").wstring()), "Load failed");
    const auto id = editor.import_pattern((dir / "source.mid").wstring(), "Pulses");
    for (unsigned i = 0; i < copies; ++i)
    {
        const auto clip = editor.place_pattern(id, i * played);
        if (played < notes) editor.update_clip(clip, i * played, notes - played, 0);
        editor.clear_undo_history();
    }

    const auto write = median_ms([&] { require(editor.export_current(path.wstring()), "Save failed"); }, [] {});
    std::unique_ptr<playback_event_source> snapshot;
    const auto prepare = median_ms([&] { snapshot = editor.make_playback_source(); }, [&]
    {
        require(snapshot && snapshot->total_duration_us(), "Empty playback snapshot");
        snapshot.reset();
    });
    auto load = [&](bool changed)
    {
        midi_editor reader;
        const auto ms = median_ms([&] { require(reader.load_file(path.wstring()), "Reload failed"); }, [&]
        {
            require(reader.playlist().clips.size() == copies + 1 && reader.playlist().patterns.contains(id) &&
                reader.playlist().patterns.at(id).notes->size() == notes &&
                reader.playlist().mismatches.empty() != changed, "Unexpected reconstructed playlist");
        });
        std::cout << (changed ? "first_edited" : "clean") << ',' << notes << ',' << played << ',' << copies << ',';
        if (changed) std::cout << ',';
        else std::cout << write << ',' << prepare;
        std::cout << ',' << ms << ',' << reader.playlist().mismatches.size() << '\n';
    };
    load(false);
    if (played == notes)
    {
        std::ifstream input(path, std::ios::binary);
        bytes data(std::istreambuf_iterator<char>(input), {});
        input.close();
        const bytes attack{0x90,60,100};
        auto it = std::search(data.begin(), data.end(), attack.begin(), attack.end());
        require(it != data.end(), "Missing attack");
        it[2] = 99;
        std::ofstream out(path, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.write(reinterpret_cast<const char*>(data.data()), data.size());
        out.close();
        load(true);
    }
}

void routing_case(const fs::path& dir)
{
    midi_editor editor;
    require(editor.load_file((dir / "empty.mid").wstring()), "Load failed");
    const auto id = editor.create_pattern("Pulse", 8);
    auto draft = editor.edit_pattern(id);
    draft->insert_note(0, 1, 60, 100);
    editor.apply_pattern(id, *draft);
    constexpr unsigned pairs = 1024;
    for (unsigned i = 0; i < pairs; ++i)
    {
        editor.place_pattern(id, 8 * i);
        editor.place_pattern(id, 8 * i);
        editor.clear_undo_history();
    }
    unsigned tracks = 0;
    const auto ms = median_ms([&] { editor.resolve_playlist_conflicts(); }, [&]
    {
        require(editor.playlist_conflict().empty(), "Unresolved collisions");
        tracks = editor.get_track_count();
        editor.undo();
        require(!editor.playlist_conflict().empty(), "Undo did not restore collisions");
    });
    std::cout << "pairs,resolve_ms,tracks\n" << pairs << ',' << ms << ',' << tracks << '\n';
}

void playlist_case(const fs::path& dir)
{
    midi_editor editor;
    require(editor.load_file((dir / "empty.mid").wstring()), "Load failed");
    constexpr unsigned sources = 128, repeats = 16;
    for (unsigned i = 0; i < sources; ++i)
    {
        const auto id = editor.create_pattern("Pattern " + std::to_string(i), 480);
        auto draft = editor.edit_pattern(id);
        draft->insert_note(0, 1, 60, 100);
        editor.apply_pattern(id, *draft);
        for (unsigned j = 0; j < repeats; ++j)
        {
            editor.place_pattern(id, (j * sources + i) * 480);
            editor.clear_undo_history();
        }
    }

    // Measure ImGui layout and draw-list generation with no GPU or audio device.
    struct context_guard
    {
        ImGuiContext* context = ImGui::CreateContext();
        ~context_guard() { ImGui::DestroyContext(context); }
    } context;
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1400, 1000};
    unsigned char* pixels;
    int width, height;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    safc::imgui_ui::apply_theme();
    safc::imgui_ui::playlist_view view;
    std::string status;
    constexpr int frames = 50;
    const auto ms = median_ms([&]
    {
        for (int i = 0; i < frames; ++i)
        {
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({1300, 320});
            ImGui::Begin("Playlist");
            view.draw(editor, status, 120);
            ImGui::End();
            ImGui::Render();
        }
    }, [&] { require(status.empty() && ImGui::GetDrawData()->TotalVtxCount > 0, "Empty playlist frame"); });
    std::cout << "sources,clips,playlist_cpu_ms_per_frame\n" << sources << ',' << sources * repeats
        << ',' << ms / frames << '\n';
}
}

int main()
try
{
    const auto dir = fs::temp_directory_path() / ("safc-pattern-bench-" + std::to_string(GetCurrentProcessId()));
    require(fs::create_directory(dir), "Temporary directory already exists");
    struct cleanup
    {
        fs::path path;
        ~cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } temporary{dir};
    fixture(dir / "empty.mid", 0);
    std::cout << std::fixed << std::setprecision(3)
        << "case,source_notes,notes_per_clip,clips,save_ms,snapshot_ms,load_ms,pending\n";
    repeat_case(dir, 1024, 1024, 512);
    repeat_case(dir, 65536, 32, 1024);
    routing_case(dir);
    playlist_case(dir);
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
