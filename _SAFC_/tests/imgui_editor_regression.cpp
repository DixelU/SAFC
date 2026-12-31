#define NOMINMAX
#include <Windows.h>

#include "../imgui/editor_panel.h"
#include "../imgui/playback_session.h"
#include "../imgui/folded_theme.h"
#include "imgui_id_audit.h"
#include "../SAFC_InnerModules/midi_editor.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct context_guard
{
    ImGuiContext* context = ImGui::CreateContext();
    ~context_guard() { ImGui::DestroyContext(context); }
};

void check_meta_events(const std::filesystem::path& directory)
{
    using event = midi_editor::meta_event;
    midi_editor model;
    require(model.load_file((directory / L"editor-input.mid").wstring()), "Missing meta event fixture.");
    const auto original = model.get_meta_events(0);
    require(original.size() == 2 && original[0].type == 3 && original[1].type == 0x51,
        "Meta list must exclude channel events and end of track.");
    require(!model.edit_meta_event(0, 0, original[0]) &&
            !model.edit_meta_event(0, 0, event{0, 0x2F, {}}) &&
            !model.edit_meta_event(0, 1, event{0, 0x51, {0, 0, 0}}) &&
            !model.edit_meta_event(0, 1, event{0, 0x58, {4, 2}}) &&
            !model.edit_meta_event(0, 1, event{0, 0x59, {8, 1}}) &&
            !model.edit_meta_event(0, 99, std::nullopt) && !model.can_undo() && !model.is_modified(),
        "Invalid or unchanged meta edit modified the score.");

    require(model.edit_meta_event(0, 1, event{240, 0x51, {0x0F, 0x42, 0x40}}) &&
            std::abs(model.get_seconds_at_tick(480) - .75) < 1e-8, "Moving a tempo failed to update timing.");
    model.undo();
    require(model.get_meta_events(0) == original && model.get_seconds_at_tick(480) == .5,
        "Undo failed to restore the original tempo map.");
    model.redo();
    require(model.edit_meta_event(0, 1, std::nullopt) && model.get_tempo_points(0, 481).empty(),
        "Deleting tempo left a stale point in the lane.");
    model.undo();
    require(model.edit_meta_event(0, std::nullopt, event{240, 0x51, {7, 0xA1, 0x20}}) &&
            model.get_seconds_at_tick(480) == .5, "Same-tick tempos must follow file order.");
    model.undo();

    const event name{0, 3, std::vector<std::uint8_t>(300, 'A')};
    require(model.edit_meta_event(0, 0, name) && model.get_tracks().at(0).name.size() == 300,
        "A multi-byte length was included in the track name.");
    model.set_track_name(0, "Sidebar");
    model.undo();
    require(model.get_meta_events(0).front() == name, "Track rename did not participate in meta history.");
    require(model.edit_meta_event(0, 0, std::nullopt) && model.get_tracks().at(0).name.empty(),
        "Deleting a name left the track label stale.");
    model.undo();

    // Undoing a controller restores it at the end of its tick. The raw
    // position of the second marker changes, but its identity must survive.
    const event repeated{960, 6, {'X'}}, between{960, 6, {'Y'}};
    for (const auto& value : {repeated, between, repeated})
        model.edit_meta_event(256, std::nullopt, value);
    model.set_channel_control_point(256, 1, midi_editor::control_lane::pan, 960, 12);
    model.undo();
    model.undo();
    require(model.get_meta_events(256) == std::vector<event>{repeated, between},
        "Undo after a controller edit removed the wrong identical marker.");
    model.undo();
    model.undo();

    const event marker{480, 6, {'A'}}, lyric{120, 5, {'B'}}, binary{480, 0x7E, {0, 0xFF, 0x80}};
    require(model.edit_meta_event(256, std::nullopt, marker) && model.edit_meta_event(256, std::nullopt, marker) &&
            model.edit_meta_event(256, std::nullopt, binary) && model.edit_meta_event(256, 1, lyric),
        "Could not add or move metadata on track 256.");
    require(model.get_meta_events(256) == std::vector<event>{lyric, marker, binary},
        "Moving a duplicate changed the wrong event or broke tick order.");
    model.undo();
    require(model.get_meta_events(256) == std::vector<event>{marker, marker, binary},
        "Meta undo lost the order of events at the same tick.");
    model.redo();
    const auto output = directory / L"editor-meta.mid";
    require(model.export_current(output.wstring()) && model.is_modified(), "Meta export cleared dirty state.");
    midi_editor saved;
    require(saved.load_file(output.wstring()) && saved.get_track_count() == 257 &&
            saved.get_meta_events(0) == model.get_meta_events(0) &&
            saved.get_meta_events(256) == model.get_meta_events(256) && saved.get_note_count() == 3 &&
            saved.get_channel_control_points(256, 1, midi_editor::control_lane::pan, 0, 2000).size() == 1,
        "Meta export changed payloads, track positions, notes or controllers.");
}
}

// This is a native ImGui input regression. It uses the production transport
// explicitly configured with its silent output; no physical MIDI or audio sink
// is opened. Geometry is taken from the generated ImGui child window rather
// than screen captures or fixed desktop coordinates.
int main()
{
    try
    {
        const auto directory = std::filesystem::current_path() /
            (L"imgui-editor-regression-" + std::to_wstring(GetCurrentProcessId()));
        std::filesystem::create_directories(directory);
        const auto output = directory / L"editor-native-input.mid";
        safc::imgui_ui::playback_session playback;
        safc::imgui_ui::native_dialogs dialogs;
        dialogs.save_midi = [output](const std::wstring&) { return output.wstring(); };
        safc::imgui_ui::editor_panel editor(playback, std::move(dialogs));
        std::string report;
        const bool smoke_passed = editor.run_smoke(directory.wstring(), report);
        require(smoke_passed, report.c_str());
        std::cout << report << '\n';
        check_meta_events(directory);

        require(playback.open((directory / L"editor-input.mid").wstring(), true, true), "Silent output did not start.");
        const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!playback.snapshot().playing && std::chrono::steady_clock::now() < ready_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        require(playback.snapshot().playing && playback.snapshot().error.empty(), "Silent playback output did not become ready.");

        context_guard context;
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {1400, 1000};
        io.DeltaTime = 1.f / 60.f;
        unsigned char* pixels;
        int font_width, font_height;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &font_width, &font_height);
        safc::imgui_ui::apply_theme();
        bool visible = true;
        auto frame = [&]
        {
            ImGui::NewFrame();
            editor.draw(&visible);
            ImGui::Render();
        };
        frame(); frame(); frame();
        require(ImGui::GetDrawData()->TotalVtxCount > 1000, "Editor did not render its native widgets and piano roll.");

        ImGuiWindow* roll = nullptr;
        for (auto* window : ImGui::GetCurrentContext()->Windows)
            if (std::strstr(window->Name, "Roll panel")) roll = window;
        require(roll != nullptr, "Editor roll child window is absent.");
        // Canvas chrome follows the font size; the lane keeps its unscaled 110 px default.
        using safc::imgui_ui::scaled;
        const auto origin = roll->DC.CursorStartPos;
        const float size_x = roll->WorkRect.Max.x - origin.x;
        const float size_y = roll->WorkRect.Max.y - origin.y - scaled(34.f);
        auto baseline = std::make_unique<midi_editor>();
        require(baseline->load_file((directory / L"editor-output.mid").wstring()), "Editor baseline could not be reloaded.");
        const auto initial_count = baseline->get_note_count();
        const int low = baseline->get_view_key_low(), high = baseline->get_view_key_high();
        const float key_height = (size_y - scaled(24.f) - 110.f - scaled(6.f)) / (high - low + 1);
        const auto duration = baseline->get_view_duration_ticks();
        const float note_width = size_x - scaled(47.f);
        auto position = [&](double tick, int key)
        {
            return ImVec2(origin.x + scaled(47.f) + float(tick / double(duration)) * note_width,
                origin.y + scaled(24.f) + (high - key + .5f) * key_height);
        };
        auto drag_button = [&](ImVec2 from, ImVec2 to, int button)
        {
            io.AddMousePosEvent(from.x, from.y); frame();
            io.AddMouseButtonEvent(button, true); frame();
            io.AddMousePosEvent(to.x, to.y); frame();
            io.AddMouseButtonEvent(button, false); frame(); frame();
        };
        auto drag = [&](ImVec2 from, ImVec2 to) { drag_button(from, to, 0); };
        auto key = [&](ImGuiKey value, bool ctrl)
        {
            if (ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, true);
            io.AddKeyEvent(value, true); frame();
            io.AddKeyEvent(value, false);
            if (ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, false);
            frame();
        };
        auto save = [&]
        {
            key(ImGuiKey_S, true);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (editor.busy() && std::chrono::steady_clock::now() < deadline)
            { std::this_thread::sleep_for(std::chrono::milliseconds(2)); frame(); }
            frame();
            require(!editor.busy() && !editor.has_unsaved_changes(), "Native Ctrl+S did not finish saving the document.");
            auto model = std::make_unique<midi_editor>();
            require(model->load_file(output.wstring()), "Native Ctrl+S did not save a readable MIDI.");
            return model;
        };

        // One input update jumps directly across both active-track notes. The
        // complete segment, rather than only its frame endpoints, must erase them.
        drag_button(position(240., 60), position(720., 64), 1);
        auto saved = save();
        require(saved->get_note_count() == initial_count - 2,
            "Native right-drag erase missed notes between input frames.");
        saved.reset();
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->get_note_count() == initial_count, "Native swept erase was not one undo step.");
        saved.reset();

        // FL-style ghost switch: only a double right-click on a ghost note makes
        // its track active. A switch is observed through the next right-click,
        // which erases the note once it belongs to the active track. The fixture
        // keeps its ghost on track 256, so the switch must carry the full 16-bit
        // track id: folded to 8 bits it lands on track 0 and erases nothing.
        const auto fixture_notes = baseline->get_all_notes();
        const auto ghost = std::find_if(fixture_notes.begin(), fixture_notes.end(),
            [](const auto& value) { return value.track_index != 0; });
        require(ghost != fixture_notes.end(), "Editor fixture has no ghost-track note.");
        const auto ghost_at = position(double(ghost->start_tick) + double(ghost->length()) * .5, ghost->key);
        const auto right_click = [&](ImVec2 at) { drag_button(at, at, 1); };
        // Outlast ImGui's double-click window so the next press starts a new click.
        const auto settle = [&] { for (int i = 0; i < 30; ++i) frame(); };
        // Three slow clicks: were any of them to switch, a later one would erase.
        for (int click = 0; click < 3; ++click)
        {
            settle();
            right_click(ghost_at);
        }
        saved = save();
        require(saved->get_note_count() == initial_count,
            "A single right-click on a ghost note switched to its track.");
        saved.reset();
        settle();
        right_click(ghost_at);
        right_click(ghost_at);
        settle();
        right_click(ghost_at);
        saved = save();
        require(saved->get_note_count() == initial_count - 1,
            "A double right-click on a ghost note did not switch to its track.");
        saved.reset();
        key(ImGuiKey_Z, true);
        // Return to the first track the same way; the gestures below edit it.
        const auto first_track_at = position(240., 60);
        settle();
        right_click(first_track_at);
        right_click(first_track_at);
        settle();
        right_click(ghost_at);
        saved = save();
        require(saved->get_note_count() == initial_count,
            "A double right-click did not switch back from the ghost track.");
        saved.reset();

        // FL-style Split uses the dragged line's intersection with each note's
        // horizontal middle. A cut near tick 120 leaves the shorter left piece selected.
        key(ImGuiKey_C, false);
        drag(position(120., 66), position(120., 58));
        saved = save();
        require(saved->get_note_count() == initial_count + 1, "Native split line did not divide its note.");
        midi_editor::piano_note short_piece, long_piece;
        require(saved->find_note_at(60, 60, short_piece) && saved->find_note_at(240, 60, long_piece) &&
            short_piece.start_tick == 0 && short_piece.end_tick == long_piece.start_tick &&
            long_piece.end_tick == 480 && short_piece.length() < long_piece.length(),
            "Native split line used the wrong note-middle intersection.");
        saved.reset();
        key(ImGuiKey_Delete, false);
        saved = save();
        require(saved->get_note_count() == initial_count && !saved->find_note_at(60, 60, short_piece) &&
            saved->find_note_at(240, 60, long_piece),
            "Native split did not select only the shorter half.");
        saved.reset();
        key(ImGuiKey_Z, true);
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->get_note_count() == initial_count && saved->find_note_at(0, 60, short_piece) &&
            short_piece.length() == 480, "Native split/delete undo did not restore the original note.");
        saved.reset();
        key(ImGuiKey_P, false);

        const auto draw_at = position(double(duration) * .5, 76);
        drag(draw_at, {draw_at.x + 35.f, draw_at.y});
        saved = save();
        require(saved->get_note_count() == initial_count + 1, "Native canvas draw did not insert one note.");
        midi_editor::piano_note drawn;
        require(saved->find_note_at(duration / 2, 76, drawn), "Native canvas draw used the wrong time or pitch.");
        saved.reset(); // Release the mapped output before the next atomic save.

        auto move_from = position(double(drawn.start_tick) + double(drawn.length()) * .25, 76);
        drag(move_from, {move_from.x + 30.f, move_from.y - key_height * 2.f});
        saved = save();
        const auto after_move = saved->get_all_notes();
        const auto moved = std::find_if(after_move.begin(), after_move.end(), [](const auto& value) { return value.key == 78; });
        require(moved != after_move.end() && moved->start_tick > drawn.start_tick, "Native canvas drag did not move time and pitch.");
        saved.reset();
        key(ImGuiKey_Z, true);
        saved = save();
        midi_editor::piano_note restored;
        require(saved->find_note_at(drawn.start_tick, drawn.key, restored) && restored.length() == drawn.length(), "Native Ctrl+Z did not restore the moved note.");
        saved.reset();
        key(ImGuiKey_Y, true);
        saved = save();
        require(saved->get_note_count() == initial_count + 1, "Native Ctrl+Y changed note count.");
        saved.reset();
        key(ImGuiKey_Delete, false);
        saved = save();
        require(saved->get_note_count() == initial_count, "Native Delete did not erase the selected note.");
        saved.reset();
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->get_note_count() == initial_count + 1, "Native delete undo did not restore the note.");
        saved.reset();

        // Esc and a right-click on empty space only deselect: a following Delete
        // has nothing to remove. A plain click first proves the note gets selected.
        const auto note_at = position(double(moved->start_tick) + double(moved->length()) * .25, moved->key);
        const auto empty_at = position(double(duration) * .9, 100);
        drag(note_at, note_at);
        key(ImGuiKey_Delete, false);
        saved = save();
        require(saved->get_note_count() == initial_count, "Native click did not select the note under it.");
        saved.reset();
        key(ImGuiKey_Z, true);
        drag(note_at, note_at);
        key(ImGuiKey_Escape, false);
        key(ImGuiKey_Delete, false);
        saved = save();
        require(saved->get_note_count() == initial_count + 1, "Native Esc did not clear the selection.");
        saved.reset();
        drag(note_at, note_at);
        drag_button(empty_at, empty_at, 1);
        key(ImGuiKey_Delete, false);
        saved = save();
        require(saved->get_note_count() == initial_count + 1,
            "Native right-click on empty space did not clear the selection.");
        saved.reset();

        // Glue: Ctrl+B places a duplicate touching the selected note's end on the
        // same key, so Ctrl+G joins the pair into one note spanning both. Only
        // the pair is selected (click, then Ctrl+click): the saved smoke fixture
        // holds other stacked notes which a whole-track glue would also join.
        const auto glue_at = position(240., 60);
        drag(glue_at, glue_at);
        key(ImGuiKey_B, true);
        saved = save();
        midi_editor::piano_note duplicate;
        require(saved->get_note_count() == initial_count + 2 && saved->find_note_at(600, 60, duplicate) &&
            duplicate.start_tick == 480, "Native Ctrl+B did not place a touching duplicate.");
        saved.reset();
        drag(glue_at, glue_at);
        io.AddKeyEvent(ImGuiMod_Ctrl, true); frame();
        drag(position(720., 60), position(720., 60));
        io.AddKeyEvent(ImGuiMod_Ctrl, false); frame();
        key(ImGuiKey_G, true);
        saved = save();
        midi_editor::piano_note glued;
        require(saved->get_note_count() == initial_count + 1 && saved->find_note_at(240, 60, glued) &&
            glued.start_tick == 0 && glued.end_tick == 960, "Native Ctrl+G did not glue the touching pair.");
        saved.reset();
        key(ImGuiKey_Z, true);
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->get_note_count() == initial_count + 1 && saved->find_note_at(240, 60, glued) &&
            glued.end_tick == 480, "Native glue and duplicate did not undo as two edits.");
        saved.reset();

        // Middle-drag pans both axes. The default view shows every key, where a
        // vertical pan has nowhere to go, so first zoom the keyboard in with the
        // wheel over the keys at key 76 (128 rows become 51, keys 46..96). After
        // the roll is dragged down by three rows, the screen position that held
        // key 76 shows key 79, so a note drawn there lands three semitones higher.
        // Dragging back restores it.
        const auto keys_at = ImVec2(origin.x + scaled(47.f) * .5f, position(0., 76).y);
        io.AddMousePosEvent(keys_at.x, keys_at.y); frame();
        io.AddMouseWheelEvent(0.f, 5.f); frame(); frame();
        const int zoom_rows = int(std::lround(128. / std::pow(1.2, 5.)));
        const int zoom_high = std::clamp(76 + int(zoom_rows * ((127. - 76.) / 128.)), zoom_rows - 1, 127);
        const float zoom_key_height = (size_y - scaled(24.f) - 110.f - scaled(6.f)) / float(zoom_rows);
        auto zoomed = [&](double tick, int key)
        {
            return ImVec2(origin.x + scaled(47.f) + float(tick / double(duration)) * note_width,
                origin.y + scaled(24.f) + (zoom_high - key + .5f) * zoom_key_height);
        };
        const auto pan_at = zoomed(double(duration) * .7, 70);
        drag_button(pan_at, {pan_at.x, pan_at.y + zoom_key_height * 3.f}, 2);
        const auto panned_draw_at = zoomed(double(duration) * .3, 76);
        drag(panned_draw_at, {panned_draw_at.x + 35.f, panned_draw_at.y});
        saved = save();
        midi_editor::piano_note panned;
        require(saved->get_note_count() == initial_count + 2 &&
            saved->find_note_at(midi_editor::tick_type(duration * .3), 79, panned),
            "Native middle-drag did not pan the keys with the pointer.");
        saved.reset();
        key(ImGuiKey_Z, true);
        drag_button(pan_at, {pan_at.x, pan_at.y - zoom_key_height * 3.f}, 2);
        drag(panned_draw_at, {panned_draw_at.x + 35.f, panned_draw_at.y});
        saved = save();
        require(saved->get_note_count() == initial_count + 2 &&
            saved->find_note_at(midi_editor::tick_type(duration * .3), 76, panned),
            "Native middle-drag back did not restore the key range.");
        saved.reset();
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->get_note_count() == initial_count + 1, "Pan fixture draw did not undo.");

        // Track metadata is user data, including literal ImGui label delimiters.
        // Renaming a track must not alter its selectable ID or alias another row.
        const auto named_fixture = directory / L"editor-named-tracks.mid";
        const auto renamed_fixture = directory / L"editor-renamed-tracks.mid";
        saved->set_track_name(0, "A##B###same");
        saved->set_track_name(1, "C##D###same");
        require(saved->save_file(named_fixture.wstring()), "Could not write track-label fixture.");
        saved->set_track_name(0, "Renamed##A###other");
        saved->set_track_name(1, "Renamed##B###other");
        require(saved->save_file(renamed_fixture.wstring()), "Could not write renamed track-label fixture.");
        saved.reset();
        auto load_fixture = [&](const std::filesystem::path& path)
        {
            editor.open_file(path.wstring());
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (editor.busy() && std::chrono::steady_clock::now() < deadline)
            { std::this_thread::sleep_for(std::chrono::milliseconds(2)); frame(); }
            frame(); frame();
            require(!editor.busy(), "Track-label fixture load timed out.");
        };
        auto hover_track = [&](int track_id)
        {
            ImGuiWindow* list = nullptr;
            for (auto* window : ImGui::GetCurrentContext()->Windows)
                if (std::strstr(window->Name, "Track list")) list = window;
            require(list != nullptr, "Editor track list child window is absent.");
            const auto at = list->DC.CursorStartPos;
            io.AddMousePosEvent(at.x + 20.f,
                at.y + ImGui::GetTextLineHeightWithSpacing() * track_id + ImGui::GetTextLineHeight() * .5f);
            frame(); frame();
            const auto row_seed = ImHashData(&track_id, sizeof(track_id), list->ID);
            const auto expected = ImHashStr("##track", 0, row_seed);
            require(ImGui::GetHoveredID() == expected, "Track name leaked into its selectable ID.");
            require(ImGui::GetCurrentContext()->HoveredIdPreviousFrameItemCount == 1,
                "Track rows submitted conflicting ImGui IDs.");
            return expected;
        };
        load_fixture(named_fixture);
        const auto first_track = hover_track(0), second_track = hover_track(1);
        require(first_track != second_track, "Track names with matching ### suffixes aliased each other.");
        io.AddMouseButtonEvent(0, true); frame();
        io.AddMouseButtonEvent(0, false); frame();
        require(ImGui::GetCurrentContext()->NavId == second_track, "Native track-row selection targeted the wrong item.");
        load_fixture(renamed_fixture);
        require(hover_track(0) == first_track && hover_track(1) == second_track,
            "Track-row IDs changed when MIDI track names changed.");

        auto content_window = [](const char* title)
        {
            const auto* parent = ImGui::FindWindowByName(title);
            for (auto* window : ImGui::GetCurrentContext()->Windows)
                if (window->ParentWindow == parent && std::strstr(window->Name, "##folded-content")) return window;
            throw std::runtime_error(std::string("Missing folded content: ") + title);
        };
        auto probe = [&](ImGuiID id, const char* label)
        {
            require(safc::imgui_test::probe_item_id(id, [&] { editor.draw(&visible); }) == 1,
                (std::string("Editor widget ID was missing or conflicted: ") + label).c_str());
        };
        auto audit_combo = [&](ImGuiWindow* content, const char* label, const std::vector<const char*>& options, int choice)
        {
            probe(content->GetID(label), label);
            ImGui::ActivateItemByID(content->GetID(label));
            frame(); frame();
            require(!ImGui::GetCurrentContext()->OpenPopupStack.empty(), "Native editor combo did not open.");
            auto* popup = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
            require(popup != nullptr, "Native editor combo has no popup window.");
            ImGuiID selected = 0;
            for (int i = 0; i < int(options.size()); ++i)
            {
                const auto id = ImHashStr(options[i], 0, popup->GetID(i));
                probe(id, options[i]);
                if (i == choice) selected = id;
            }
            ImGui::ActivateItemByID(selected);
            frame(); frame();
            require(ImGui::GetCurrentContext()->OpenPopupStack.empty(), "Native combo selection did not close its popup.");
        };
        struct tool_case { ImGuiKey shortcut; const char* title; std::vector<const char*> controls; };
        const std::vector<tool_case> tools = {
            {ImGuiKey_U, "Chopper", {"Slices / beat", "Time multiplier", "Gap (%)", "Align pattern to score grid"}},
            {ImGuiKey_Y, "Flip score", {"Horizontal", "Preserve start-time pattern", "Vertical"}},
            {ImGuiKey_W, "Claw machine", {"Period (beats)", "Remove every", "Time distortion", "Remove short notes", "Stretch to original length"}},
            {ImGuiKey_O, "LFO", {"Center", "Range", "Cycles", "Phase (degrees)", "Shape"}}
        };
        for (const auto& tool : tools)
        {
            hover_track(0);
            io.AddMouseButtonEvent(0, true); frame();
            io.AddMouseButtonEvent(0, false); frame();
            io.AddKeyEvent(ImGuiMod_Alt, true);
            key(tool.shortcut, false);
            io.AddKeyEvent(ImGuiMod_Alt, false); frame();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (editor.busy() && std::chrono::steady_clock::now() < deadline)
            { std::this_thread::sleep_for(std::chrono::milliseconds(2)); frame(); }
            frame();
            require(!editor.busy(), "Editor tool preview timed out.");
            ImGui::SetWindowSize(tool.title, ImVec2(560, 650));
            frame(); frame();
            auto* content = content_window(tool.title);
            for (const char* label : tool.controls) probe(content->GetID(label), label);
            probe(content->GetID("Accept"), "Accept");
            probe(content->GetID("Cancel"), "Cancel");
            if (tool.shortcut == ImGuiKey_O)
                audit_combo(content, "Shape", {"Sine", "Triangle", "Square"}, 0);
            ImGui::ActivateItemByID(content->GetID("Cancel"));
            frame(); frame();
        }
        // Keyboard-only reapply: Esc cancels, and Enter accepts even when pressed
        // before the preview job has finished.
        {
            auto tool_visible = [](const char* title)
            {
                const auto* window = ImGui::FindWindowByName(title);
                return window != nullptr && window->WasActive;
            };
            auto wait_idle = [&]
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (editor.busy() && std::chrono::steady_clock::now() < deadline)
                { std::this_thread::sleep_for(std::chrono::milliseconds(2)); frame(); }
                frame(); frame();
                require(!editor.busy(), "Editor tool preview timed out.");
            };
            auto open_flip = [&]
            {
                io.AddKeyEvent(ImGuiMod_Alt, true);
                key(ImGuiKey_Y, false);
                io.AddKeyEvent(ImGuiMod_Alt, false); frame();
            };
            require(!editor.has_unsaved_changes(), "Fixture unexpectedly had unsaved edits before Enter test.");
            open_flip();
            wait_idle();
            require(tool_visible("Flip score"), "Alt+Y did not open Flip.");
            key(ImGuiKey_Escape, false); frame();
            require(!tool_visible("Flip score") && !editor.has_unsaved_changes(), "Esc did not cancel the Flip preview.");
            open_flip();
            key(ImGuiKey_Enter, false);
            wait_idle();
            require(!tool_visible("Flip score"), "Enter did not accept and close Flip.");
            require(editor.has_unsaved_changes(), "Enter closed Flip without committing its edit.");
        }
        auto* editor_content = content_window("MIDI editor");
        audit_combo(editor_content, "Tool", {"Draw / move", "Select", "Erase", "Split"}, 0);
        audit_combo(editor_content, "Snap",
            {"1/4", "1/8", "1/16", "1/32", "1/64", "1/4 triplet", "1/8 triplet", "1/16 triplet", "Off"}, 2);
        audit_combo(editor_content, "Lane", {"Velocity", "Pitch bend", "Pan", "Volume", "Tempo"}, 4);
        for (const char* label : {"BPM min", "BPM max", "20-400 BPM", "At tick", "BPM", "Insert tempo"})
            probe(editor_content->GetID(label), label);

        // Drive the modal through actual ImGui input and reload the result.
        auto activate = [&](ImGuiID id) { ImGui::ActivateItemByID(id); frame(); frame(); };
        activate(editor_content->GetID("Meta events..."));
        auto* meta = ImGui::FindWindowByName("Meta events");
        require(meta && meta->WasActive, "Meta events dialog did not open.");
        for (const char* label : {"New event", "Delete", "Tick", "Type", "Apply changes", "Close"})
            probe(meta->GetID(label), label);
        activate(meta->GetID("New event"));
        activate(meta->GetID("##payload"));
        io.AddInputCharactersUTF8("Intro##A");
        frame(); frame();
        activate(meta->GetID("Add event"));
        activate(meta->GetID("Delete"));
        activate(meta->GetID("Undo"));
        auto choose_type = [&](const char* name)
        {
            activate(meta->GetID("Type"));
            auto& stack = ImGui::GetCurrentContext()->OpenPopupStack;
            require(stack.Size == 2 && stack.back().Window, "Meta type list did not open.");
            activate(stack.back().Window->GetID(name));
            require(stack.Size == 1 && meta->Active, "Choosing a type closed the wrong popup.");
        };
        auto enter = [&](const char* label, const char* value)
        {
            activate(meta->GetID(label));
            key(ImGuiKey_A, true);
            io.AddInputCharactersUTF8(value);
            frame(); frame();
            // Commit the scalar before activating another widget by ID.
            // Enter inside the multiline payload would insert a newline.
            if (std::strcmp(label, "##payload") != 0)
                key(ImGuiKey_Enter, false);
        };
        activate(meta->GetID("New event"));
        choose_type("Time signature");
        enter("Tick", "123");
        enter("Numerator", "7");
        enter("Denominator", "3");
        activate(meta->GetID("Add event"));
        probe(meta->GetID("Add event"), "invalid meter must keep the draft");
        enter("Denominator", "8");
        activate(meta->GetID("Add event"));
        enter("Tick", "240");
        activate(meta->GetID("Apply changes"));
        activate(meta->GetID("New event"));
        choose_type("Key signature");
        activate(meta->GetID("Add event"));
        activate(meta->GetID("New event"));
        choose_type("Other (hex)");
        enter("Hex type", "7E");
        enter("##payload", "00 80 FF");
        activate(meta->GetID("Add event"));
        activate(meta->GetID("Close"));
        require(!meta->Active, "Meta events dialog did not close.");
        saved = save();
        const auto events = saved->get_meta_events(0);
        require(std::count_if(events.begin(), events.end(), [](const auto& e)
            { return e.type == 6 && std::string(e.data.begin(), e.data.end()) == "Intro##A"; }) == 1,
            "Adding and restoring a marker did not survive Ctrl+S.");
        using event = midi_editor::meta_event;
        require(std::count(events.begin(), events.end(), event{240, 0x58, {7, 3, 24, 8}}) == 1,
            "Native 7/8 time signature or tick edit was not saved.");
        require(std::count(events.begin(), events.end(), event{0, 0x59, {0, 0}}) == 1,
            "Native key signature was not saved.");
        require(std::count(events.begin(), events.end(), event{0, 0x7E, {0, 0x80, 0xFF}}) == 1,
            "Native hex type or binary payload was not saved.");
        const auto original_notes = saved->get_note_count();
        saved.reset();

        // Leaving cross-track selection must preserve the active selection
        // without letting Delete reach the other tracks, even after Undo.
        auto delete_active_only = [&](const char* message)
        {
            key(ImGuiKey_Delete, false);
            auto output_model = save();
            const auto left = output_model->get_all_notes();
            require(left.size() == 1 && left.front().track_index == ghost->track_index &&
                left.front().key == ghost->key, message);
            output_model.reset();
            key(ImGuiKey_Z, true);
        };
        activate(editor_content->GetID("Playlist"));
        activate(editor_content->GetID("Select across tracks"));
        key(ImGuiKey_A, true);
        activate(editor_content->GetID("Select across tracks"));
        io.AddKeyEvent(ImGuiMod_Alt, true);
        key(ImGuiKey_V, false);
        io.AddKeyEvent(ImGuiMod_Alt, false); frame();
        delete_active_only("Disabling cross-track selection and ghosts let Delete remove hidden notes.");
        activate(editor_content->GetID("Select across tracks"));
        key(ImGuiKey_A, true);
        activate(editor_content->GetID("Playlist"));
        delete_active_only("Hiding the playlist left a multi-track selection active.");
        activate(editor_content->GetID("Playlist"));
        activate(editor_content->GetID("Select across tracks"));
        key(ImGuiKey_A, true);
        activate(editor_content->GetID("Extract pattern"));
        activate(editor_content->GetID("Select across tracks"));
        key(ImGuiKey_Z, true);
        delete_active_only("Undo of extraction restored a selection outside the active track.");

        // Exercise actual playlist widgets, including the change of document
        // while a shared source is being edited and the return to the song.
        activate(editor_content->GetID("Select across tracks"));
        key(ImGuiKey_A, true);
        activate(editor_content->GetID("Extract pattern"));
        ImGuiWindow* playlist = nullptr;
        for (auto* window : ImGui::GetCurrentContext()->Windows)
            if (window->Active && std::strstr(window->Name, "Pattern playlist") &&
                window->ParentWindow == editor_content)
                playlist = window;
        require(playlist, "Extract did not open the playlist.");
        const auto playlist_id = [&](const char* label)
        {
            return ImHashStr(label, 0, playlist->GetID("Playlist"));
        };
        for (const char* label : {"New pattern", "Place", "Edit notes", "Duplicate", "Make unique", "Properties"})
            probe(playlist_id(label), label);
        activate(playlist_id("Duplicate"));
        activate(playlist_id("Edit notes"));
        probe(editor_content->GetID("Apply to song"), "Apply to song");
        key(ImGuiKey_A, true);
        key(ImGuiKey_UpArrow, false);
        activate(editor_content->GetID("Apply to song"));
        saved = save();
        require(saved->playlist_warning().empty() && saved->playlist().patterns.size() == 1 &&
            saved->playlist().clips.size() == 3 && saved->get_note_count() == 0,
            "Native playlist did not save one linked phrase across tracks.");
        const auto& phrase = *saved->playlist().patterns.begin()->second.notes;
        require(phrase.size() == original_notes &&
            std::any_of(phrase.begin(), phrase.end(), [&](const auto& n)
            { return n.track_index == ghost->track_index && n.key == ghost->key + 1; }),
            "Linked pattern edit lost a ghost-track note or its transposition.");
        const auto second_start = saved->playlist().clips.back().start;
        saved.reset();

        // Pan-free initial playlist view covers sixteen quarter notes. Drag
        // the second clip and trim its left edge on the same snap grid.
        ImGuiWindow* lanes = nullptr;
        for (auto* window : ImGui::GetCurrentContext()->Windows)
            if (window->Active && window->ParentWindow == playlist && std::strstr(window->Name, "Lanes"))
                lanes = window;
        require(lanes, "Missing playlist timeline.");
        const auto left = lanes->DC.CursorStartPos.x + scaled(155.f);
        const float row = lanes->DC.CursorStartPos.y + 1.5f * (ImGui::GetTextLineHeight() + scaled(13.f));
        const float per_tick = (lanes->WorkRect.Max.x - left) / (16.f * 480);
        const auto move_x = left + (second_start + 240) * per_tick;
        drag({move_x, row}, {move_x + 480 * per_tick, row});
        saved = save();
        const auto moved_start = saved->playlist().clips.back().start;
        require(moved_start > second_start && saved->playlist().clips.back().offset == 0,
            "Native playlist drag failed to move the linked clip.");
        saved.reset();
        settle();
        const auto trim_x = left + moved_start * per_tick + 2;
        drag({trim_x, row}, {trim_x + 240 * per_tick, row});
        saved = save();
        const auto& trimmed = saved->playlist().clips.back();
        require(trimmed.offset > 0 && trimmed.start == moved_start + trimmed.offset &&
            saved->playlist().patterns.size() == 1, "Left trim lost its source offset or broke the link.");

        auto wheel = [&](ImVec2 at, float delta, ImGuiKey modifier = ImGuiKey_None, float horizontal = 0.f)
        {
            io.AddMousePosEvent(at.x, at.y);
            if (modifier != ImGuiKey_None) io.AddKeyEvent(modifier, true);
            frame(); // Hover the canvas before dispatching the wheel.
            io.AddMouseWheelEvent(horizontal, delta); frame();
            if (modifier != ImGuiKey_None) io.AddKeyEvent(modifier, false);
            frame(); frame();
        };

        // Empty lanes give us a known 16-beat view, independent of the
        // earlier clip lengths. Scroll a page, then pull it up one more row.
        const auto scroll_fixture = directory / L"editor-scroll.mid";
        saved->remove_pattern(trimmed.pattern);
        for (int i = 1; i <= 12; ++i)
            saved->create_pattern("Row " + std::to_string(i), 480);
        require(saved->save_file(scroll_fixture.wstring()), "Cannot write playlist scroll fixture.");
        saved.reset();
        load_fixture(scroll_fixture);
        const float lane_height = ImGui::GetTextLineHeight() + scaled(13.f);
        const float grid_width = lanes->WorkRect.Max.x - left;
        const ImVec2 cursor(left + .6f * grid_width, lanes->DC.CursorStartPos.y + .5f * lane_height);
        require(lanes->Scroll.y == 0, "Opening a new playlist kept the previous vertical scroll.");
        const int page = std::clamp(int(lanes->Size.y / lane_height), 1, 3);
        wheel(cursor, -1.f);
        require(std::abs(lanes->Scroll.y - page * lane_height) < 1.5f, "Playlist wheel scrolled the wrong number of rows.");
        wheel(cursor, 1.f, ImGuiMod_Ctrl);
        wheel(cursor, -1.f, ImGuiMod_Shift);
        drag_button(cursor, {cursor.x - grid_width / 8, cursor.y - lane_height}, ImGuiMouseButton_Middle);
        require(!editor.has_unsaved_changes(), "Playlist navigation edited a clip.");
        drag(cursor, cursor);
        activate(playlist_id("Place"));
        saved = save();
        // Zoom keeps tick 4608 under the mouse. Shift and drag add 10% and
        // 12.5% of the new 6144-tick span. Tick 5990 snaps to 6000.
        const auto& placed = saved->playlist().clips.back();
        require(saved->playlist().patterns.at(placed.pattern).name == "Row " + std::to_string(page + 1) &&
            placed.start == 6000,
            "Playlist scrolling, pointer zoom or middle-drag placed a clip on the wrong row or tick.");
        saved.reset();

        // Two independent sources with one velocity change in view and one
        // above the filter. Their names also exercise literal ImGui delimiters.
        const auto comparison_fixture = directory / L"editor-compare.mid";
        auto fixture = std::make_unique<midi_editor>();
        require(fixture->load_file((directory / L"editor-input.mid").wstring()), "Missing comparison fixture.");
        const auto original = fixture->create_pattern("Original##A###same", 1920);
        const auto variant = fixture->create_pattern("Variant##B###same", 1920);
        for (auto id : {original, variant})
        {
            auto draft = fixture->edit_pattern(id);
            draft->insert_note(120, 300, 60, id == original ? 80 : 105, 0, 0);
            draft->insert_note(720, 960, 76, id == original ? 75 : 95, 1, 256);
            fixture->apply_pattern(id, *draft);
            fixture->place_pattern(id, id == original ? 1920 : 3840);
        }
        const auto song_events = fixture->pattern_events(0);
        require(!song_events.empty() && fixture->save_file(comparison_fixture.wstring()),
            "Could not write comparison and transfer fixture.");
        // Simulate an external editor changing the velocity of only the
        // cropped repeat. It contains one note, centred in the slice.
        const auto mismatch_fixture = directory / L"editor-mismatch.mid";
        fixture->remove_pattern(variant);
        fixture->update_clip(fixture->place_pattern(original, 3840), 3840, 60, 360);
        require(fixture->export_current(mismatch_fixture.wstring()), "Could not write a cropped repeat.");
        {
            std::fstream file(mismatch_fixture, std::ios::binary | std::ios::in | std::ios::out);
            const std::vector<unsigned char> data(std::istreambuf_iterator<char>(file), {});
            const std::vector<unsigned char> attack{0x90,60,80};
            const auto it = std::find_end(data.begin(), data.end(), attack.begin(), attack.end());
            require(it != data.end(), "Missing cropped note.");
            file.seekp(it - data.begin() + 2);
            file.put(97);
            require(file.good(), "Could not change the cropped repeat.");
        }
        fixture.reset();
        load_fixture(comparison_fixture);

        // The song retains its own selection while editing a source. Changing
        // scope in that source must also restrict the selection on return.
        activate(editor_content->GetID("Select across tracks"));
        key(ImGuiKey_A, true);
        const ImVec2 source_label(lanes->DC.CursorStartPos.x + scaled(20.f),
            lanes->DC.CursorStartPos.y + 1.5f * lane_height);
        drag(source_label, source_label);
        activate(playlist_id("Edit notes"));
        probe(editor_content->GetID("Cancel pattern edits"), "Cancel pattern edits");
        activate(editor_content->GetID("Select across tracks"));
        activate(editor_content->GetID("Cancel pattern edits"));
        delete_active_only("Returning from a draft reactivated hidden song notes.");
        saved = save();
        require(saved->get_note_count() == 3, "Undo after leaving a draft did not restore all Backbone notes.");
        saved.reset();

        activate(editor_content->GetID("Compare..."));
        auto* compare = ImGui::FindWindowByName("Compare patterns");
        require(compare && compare->WasActive, "Pattern comparison did not open.");
        for (const char* label : {"Take visible", "Keep visible", "Reset choices", "Preview result"})
            probe(compare->GetID(label), label);
        auto filter_value = [&](const char* label)
        {
            const auto id = compare->GetID(label);
            activate(id);
            auto* state = ImGui::GetInputTextState(id);
            require(state && *state->GetText(), "Cannot read the comparison roll filter.");
            const int value = std::stoi(state->GetText());
            key(ImGuiKey_Enter, false);
            return value;
        };
        const float keyboard = scaled(50.f);
        const float roll_left = compare->WorkRect.Min.x + keyboard;
        const float roll_width = compare->WorkRect.Max.x - roll_left;
        const float roll_y = compare->Pos.y + compare->Size.y * .55f;
        wheel({roll_left - keyboard * .5f, roll_y}, 3.f, ImGuiMod_Ctrl);
        const int zoom_low = filter_value("##Low");
        require(filter_value("##High") - zoom_low + 1 == 11, "Ctrl+wheel over keys did not zoom pitch.");
        activate(compare->GetID("Fit"));
        activate(compare->GetID("##High"));
        key(ImGuiKey_A, true);
        io.AddInputCharactersUTF8("78");
        frame(); frame();
        key(ImGuiKey_Enter, false);
        // Zoom around tick 1440 at 75% width, pan earlier by a tenth of
        // the zoomed span and drag right by another quarter. Allow for
        // pixel rounding. A plain wheel step then hides key 76 but keeps 60.
        const ImVec2 pivot(roll_left + roll_width * .75f, roll_y);
        wheel(pivot, 2.f, ImGuiMod_Ctrl);
        wheel(pivot, 1.f, ImGuiMod_Shift);
        drag_button({pivot.x - roll_width * .25f, roll_y}, pivot, ImGuiMouseButton_Middle);
        wheel(pivot, -1.f);
        require(std::abs(filter_value("##First") - 89) <= 5 && std::abs(filter_value("##Last") - 1317) <= 5 &&
            filter_value("##High") == 75, "Comparison roll navigation did not update the visible time and key ranges.");
        activate(compare->GetID("Take visible"));
        activate(compare->GetID("Preview result"));
        const int before_scroll = filter_value("##First");
        wheel(pivot, 0.f, ImGuiKey_None, -1.f);
        require(filter_value("##First") == before_scroll + 123 && filter_value("##High") == 75 &&
            !editor.has_unsaved_changes(), "Horizontal wheel in preview changed pitch, edited notes or failed to scroll.");
        activate(compare->GetID("Merge selected"));
        require(!compare->Active && editor.has_unsaved_changes(), "Selective pattern merge did not commit.");
        saved = save();
        const auto& merged = *saved->playlist().patterns.at(original).notes;
        const auto& separate = *saved->playlist().patterns.at(variant).notes;
        require(merged.size() == 2 && merged[0].velocity == 105 && merged[1].velocity == 75 &&
            separate.size() == 2 && separate[0].velocity == 105 && separate[1].velocity == 95 &&
            saved->playlist().clips.back().pattern == variant,
            "Take visible changed a filtered-out key or relinked the independent variant.");
        saved.reset();

        // Transfer defaults to Backbone -> first pattern. Map the original
        // song ticks directly, including the pan message on track 256.
        activate(editor_content->GetID("Transfer events..."));
        auto* transfer = ImGui::FindWindowByName("Transfer events");
        require(transfer && transfer->WasActive, "Pattern event transfer did not open.");
        activate(transfer->GetID("Same ticks"));
        activate(transfer->GetID("Select filtered"));
        activate(transfer->GetID("Copy"));
        activate(transfer->GetID("Copy selected"));
        require(!transfer->Active && editor.has_unsaved_changes(), "Copy selected events did not commit.");
        saved = save();
        require(saved->pattern_events(0) == song_events && saved->pattern_events(original) == song_events &&
            saved->pattern_events(variant).empty(), "Native event copy changed the source, timing or destination.");
        saved.reset();
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->pattern_events(original).empty() && saved->pattern_events(0) == song_events &&
            saved->playlist().patterns.at(original).notes->front().velocity == 105,
            "Undo of the event transfer did not preserve the selective merge.");
        saved.reset();
        key(ImGuiKey_Z, true);
        saved = save();
        require(saved->playlist().patterns.at(original).notes->front().velocity == 80,
            "The comparison merge was not one song undo step.");
        saved.reset();

        load_fixture(mismatch_fixture);
        activate(editor_content->GetID("Compare..."));
        activate(compare->GetID("Keep separate"));
        saved = save();
        require(saved->playlist().mismatches.empty() && saved->playlist().patterns.size() == 2 &&
            saved->playlist().clips.back().pattern != original,
            "Keep separate did not dismiss a pending review.");
        saved.reset();
        key(ImGuiKey_Z, true);
        activate(editor_content->GetID("Compare..."));
        probe(compare->GetID("##Difference roll"), "Difference roll");
        // Box-select the middle of the fitted roll, including the only change.
        const auto point = [&](float x, float y)
        {
            return ImVec2(compare->Pos.x + compare->Size.x * x, compare->Pos.y + compare->Size.y * y);
        };
        drag(point(.4f, .45f), point(.6f, .75f));
        activate(compare->GetID("Relink variant clips"));
        activate(compare->GetID("Merge selected"));
        saved = save();
        const auto& relinked = saved->playlist().clips.back();
        require(saved->playlist().patterns.size() == 1 && saved->playlist().mismatches.empty() &&
            relinked.pattern == original && relinked.offset == 60 && relinked.length == 360 &&
            saved->playlist().patterns.at(original).notes->front().velocity == 97,
            "Drag selection or relink failed to merge a cropped mismatch.");
        saved.reset();

        editor.shutdown();
        playback.shutdown();
        std::cout << "Native ImGui swept erase, ghost double right-click, split, draw, move, keyboard undo/redo/delete, Esc and right-click deselect, atomic Save, meta events, linked patterns, pattern comparison, event transfer, stable track IDs, four tool ID audits and silent transport passed.\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Editor regression failed: " << error.what() << '\n';
        return 1;
    }
}
