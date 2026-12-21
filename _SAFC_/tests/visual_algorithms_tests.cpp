#define NOMINMAX
#include <Windows.h>
#include "../SAFC_InnerModules/simple_player.h"
#include "../SAFC_InnerModules/midi_editor.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

namespace
{
void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

struct fragment
{
    float begin, end;
    std::uint32_t color;
    bool operator==(const fragment&) const = default;
};

// The original general interval-union algorithm is intentionally kept as an
// independent reference for the ordered stack optimization.
std::vector<fragment> reference_overlaps(const std::vector<simple_player::draw_data::note_span>& notes)
{
    std::vector<std::pair<float, float>> covered;
    std::vector<fragment> result;
    for (auto note = notes.rbegin(); note != notes.rend(); ++note)
    {
        float cursor = note->begin_y;
        for (const auto& [begin, end] : covered)
        {
            if (end <= cursor) continue;
            if (begin >= note->end_y) break;
            if (begin > cursor) result.push_back({cursor, std::min(begin, note->end_y), note->color});
            cursor = std::max(cursor, end);
            if (cursor >= note->end_y) break;
        }
        if (cursor < note->end_y) result.push_back({cursor, note->end_y, note->color});
        if (note->begin_y >= note->end_y) continue;
        auto first = covered.begin();
        while (first != covered.end() && first->second < note->begin_y) ++first;
        float begin = note->begin_y, end = note->end_y;
        while (first != covered.end() && first->first <= end)
        {
            begin = std::min(begin, first->first);
            end = std::max(end, first->second);
            first = covered.erase(first);
        }
        covered.insert(first, {begin, end});
    }
    return result;
}

void overlap_checks()
{
    auto player = std::make_unique<simple_player>();
    auto data = std::make_unique<simple_player::draw_data>();
    std::mt19937 random(20261015);
    for (unsigned scenario = 0; scenario < 500; ++scenario)
    {
        auto& spans = data->key_note_spans;
        spans.clear();
        for (unsigned i = 0, count = random() % 1000; i < count; ++i)
        {
            const float begin = float(random() % 1024) / 1024.f;
            const float length = float(random() % (scenario % 2 ? 16 : 1024)) / 1024.f;
            spans.push_back({begin, std::min(1.f, begin + length), i, i, false});
        }
        std::stable_sort(spans.begin(), spans.end(),
            [](const auto& a, const auto& b) { return a.begin_y < b.begin_y; });
        const auto expected = reference_overlaps(spans);
        std::vector<fragment> actual;
        player->overlaps_removal_v0(*data,
            [&](float begin, float end, std::uint32_t color) { actual.push_back({begin, end, color}); });
        require(actual == expected, "Overlap fragments or drawing order changed");
    }
    data->key_note_spans.clear();
    for (unsigned i = 0; i < 50000; ++i)
        data->key_note_spans.push_back({float(i * 2), float(i * 2 + 1), i, i, false});
    std::size_t emitted = 0;
    player->overlaps_removal_v0(*data, [&](float, float, std::uint32_t) { ++emitted; });
    require(emitted == 50000, "Disjoint notes must all remain visible");
}

void compare_display_snapshot(midi_editor& editor)
{
    std::vector<midi_editor::display_note> displayed;
    for (const auto start : {0ULL, 240ULL, 480ULL, 2000ULL, 15000ULL, 40000ULL})
        for (const auto low : {0, 60, 100})
            for (const auto track : {midi_editor::all_tracks, std::uint16_t(0), std::uint16_t(2)})
            {
                auto expected = editor.get_notes_in_range(start, start + 480, low, 127);
                std::erase_if(expected, [&](const auto& value)
                { return track != midi_editor::all_tracks && value.track_index != track; });
                editor.get_display_notes(displayed, start, start + 480, low, 127, track);
                require(displayed.size() == expected.size(), "Display snapshot range/track filtering changed");
                for (std::size_t i = 0; i < expected.size(); ++i)
                {
                    require(displayed[i].note == expected[i], "Display snapshot note order or content changed");
                    require(displayed[i].selected == editor.is_note_selected(expected[i].id),
                        "Display snapshot selection is stale");
                }
            }
}

void editor_snapshot_checks()
{
    const auto path = std::filesystem::current_path() /
        ("visual-query-test-" + std::to_string(GetCurrentProcessId()) + ".mid");
    auto notes_path = path;
    notes_path += ".notes.mid";
    struct cleanup
    {
        std::filesystem::path path, notes_path;
        ~cleanup()
        {
            std::error_code error;
            std::filesystem::remove(path, error);
            std::filesystem::remove(notes_path, error);
        }
    } file_lifetime{path, notes_path};
    {
        const unsigned char empty[] = {'M','T','h','d',0,0,0,6,0,0,0,1,1,224,
            'M','T','r','k',0,0,0,4,0,0xff,0x2f,0};
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(empty), sizeof(empty));
    }
    auto fixture = std::make_unique<midi_editor>();
    require(fixture->load_file(path.wstring()), "Load empty MIDI fixture");
    for (unsigned i = 0; i < 500; ++i)
        fixture->insert_note(i * 10, i * 10 + 30, i % 128, 90, i % 16, i % 4);
    fixture->insert_note(0, 30000, 64, 80, 0, 0);
    require(fixture->save_file(notes_path.wstring()), "Save loaded-note fixture");
    auto editor = std::make_unique<midi_editor>();
    require(editor->load_file(notes_path.wstring()), "Reload sorted base notes");
    compare_display_snapshot(*editor);
    editor->select_rect(0, 5000, 0, 127);
    compare_display_snapshot(*editor);
    editor->move_selected_notes(137, 2);
    compare_display_snapshot(*editor);
    editor->change_velocity_selected(70);
    compare_display_snapshot(*editor);
    const auto inserted = editor->insert_note(100, 20000, 70, 120, 2, 2);
    editor->select_note(inserted);
    compare_display_snapshot(*editor);
    editor->erase_notes({inserted});
    compare_display_snapshot(*editor);
    for (int i = 0; i < 4; ++i)
    {
        editor->undo();
        compare_display_snapshot(*editor);
    }
    for (int i = 0; i < 4; ++i)
    {
        editor->redo();
        compare_display_snapshot(*editor);
    }
    editor->clear_selection();
    compare_display_snapshot(*editor);

    // Compact history folds overlay edits/deletions/inserts into a fresh sorted
    // base, releases undo/redo, and keeps notes, ids, selection and modified flag.
    editor->select_rect(0, 20000, 0, 127);
    editor->move_selected_notes(23, 1);
    editor->change_velocity_selected(77);
    editor->insert_note(1234, 4321, 70, 110, 3, 2);
    editor->select_rect(0, 1000, 0, 127);
    const auto selected_for_erase = editor->get_selected_ids();
    editor->erase_notes(std::vector<midi_editor::note_id_type>(selected_for_erase.begin(), selected_for_erase.end()));
    editor->select_rect(2000, 4000, 0, 127);
    editor->undo(); // leave an entry on both undo and redo stacks
    editor->mark_saved();
    const auto before_compact = editor->get_all_notes();
    const auto selected_before_compact = editor->get_selected_ids();
    const auto stats_before_compact = editor->get_history_stats();
    require(stats_before_compact.edited_notes > 0 && stats_before_compact.suppressed_notes > 0 &&
        stats_before_compact.undo_steps > 0 && stats_before_compact.redo_steps > 0,
        "Compaction fixture did not create overlay edits and undo/redo history");
    auto expected_max_end = midi_editor::tick_type(0);
    for (const auto& note : before_compact)
        expected_max_end = std::max(expected_max_end, note.end_tick);

    const auto compacted = editor->compact_history();
    require(compacted.merged_notes == stats_before_compact.edited_notes,
        "Compaction did not report the folded overlay notes");
    require(compacted.discarded_undo_steps == stats_before_compact.undo_steps &&
        compacted.discarded_redo_steps == stats_before_compact.redo_steps,
        "Compaction did not report the discarded history steps");
    const auto stats_after_compact = editor->get_history_stats();
    require(stats_after_compact.edited_notes == 0 && stats_after_compact.suppressed_notes == 0 &&
        stats_after_compact.undo_steps == 0 && stats_after_compact.redo_steps == 0,
        "Compaction left overlay or history state behind");
    require(!editor->is_modified(), "Compaction changed the modified flag");
    require(editor->get_note_count() == before_compact.size(), "Compaction changed the note count");
    require(editor->get_all_notes() == before_compact, "Compaction changed note content or order");
    require(editor->get_selected_ids() == selected_before_compact, "Compaction changed the selection");
    require(editor->get_total_ticks() == expected_max_end, "Compaction changed the total length");
    compare_display_snapshot(*editor);

    editor->undo();
    editor->redo();
    require(editor->get_all_notes() == before_compact, "Compaction did not clear undo/redo history");

    // The rebuilt base and id table must keep working for later edits/undo.
    const auto target = before_compact.front();
    editor->select_note(target.id);
    editor->move_selected_notes(10, 0);
    require(editor->get_all_notes() != before_compact, "Move after compaction had no effect");
    editor->undo();
    require(editor->get_all_notes() == before_compact, "Undo after compaction did not restore the note");
    editor->insert_note(50, 100, 61, 100, 0, 0);
    editor->undo();
    require(editor->get_all_notes() == before_compact, "Insert undo after compaction did not restore the score");
    require(editor->get_note_count() == before_compact.size(), "Post-compaction edits changed the note count");
}
}

int main()
{
    try
    {
        overlap_checks();
        editor_snapshot_checks();
        std::cout << "Player overlap and editor display snapshot checks passed\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
