#define NOMINMAX
#include <Windows.h>
#include "../SAFC_InnerModules/midi_editor.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using bytes = std::vector<std::uint8_t>;
using note = midi_editor::piano_note;
using notes = std::vector<note>;

void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

void write_file(const fs::path& path, const bytes& data)
{
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

bytes read_file(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    check(input.good(), "Missing exported MIDI.");
    return bytes(std::istreambuf_iterator<char>(input), {});
}

// A six-step phrase and a held note on separate tracks. Track zero has a
// simultaneous Backbone note. Ordinary markers and unrelated FF 7F events
// must survive both tagged and flat saves.
void fixture(const fs::path& path)
{
    bytes file{'M','T','h','d', 0,0,0,6, 0,1, 0,3, 1,224};
    auto track = [&](bytes events)
    {
        events.insert(events.end(), {0,0xFF,0x2F,0});
        check(events.size() < 256, "Fixture track too long.");
        file.insert(file.end(), {'M','T','r','k', 0,0,0,std::uint8_t(events.size())});
        file.insert(file.end(), events.begin(), events.end());
    };
    track({0,0xFF,0x51,3,7,0xA1,0x20, 0,0xFF,0x7F,7,0x7D,'S','A','F','C','U',1,
        24,0x90,44,87, 36,0x80,44,64});
    bytes melody;
    for (int i = 0; i < 6; ++i)
    {
        const auto key = std::uint8_t(60 + i);
        melody.insert(melody.end(), {std::uint8_t(i ? 0 : 12),0x91,key,std::uint8_t(90+i), 12,0x81,key,64});
        if (i == 0)
            melody.insert(melody.end(), {0,0xFF,6,5,'P','A','T','[',0});
    }
    track(melody);
    track({12,0x92,72,77, 72,0x82,72,64});
    write_file(path, file);
}

bool same_notes(notes a, notes b)
{
    // Editor IDs are local to the load session.
    for (auto* group : {&a, &b})
    {
        for (auto& n : *group) n.id = 0;
        std::sort(group->begin(), group->end());
    }
    return a == b;
}

auto playback(const midi_editor& editor)
{
    auto source = editor.make_playback_source();
    std::vector<std::tuple<std::uint64_t, std::uint16_t, std::uint32_t>> events;
    generated_event event;
    while (source->next(event))
        events.emplace_back(event.time_us, event.track_index, event.short_msg);
    // Simultaneous independent voices can be traversed in either track order.
    std::sort(events.begin(), events.end());
    return events;
}

std::uint64_t extract(midi_editor& editor)
{
    check(editor.select_rect(0, 96, 60, 72) == 7, "Expected cross-track selection.");
    const auto id = editor.extract_pattern("Phrase");
    check(id && editor.get_note_count() == 1 && editor.pattern_length(id) == 72 &&
        editor.playlist().clips.size() == 2 && editor.playlist().clips.back().start == 12,
        "Extraction changed the phrase bounds or consumed the Backbone.");
    return id;
}

void check_shard_sizes(const fs::path& path, std::uint32_t cap)
{
    auto data = read_file(path);
    check(data.size() >= 14, "Missing SMF header.");
    const auto count = data[10] * 256 + data[11];
    check(count > 3, "Small chunk limit did not force a split.");
    std::size_t pos = 14;
    for (int i = 0; i < count; ++i)
    {
        check(pos + 8 <= data.size() && !std::memcmp(data.data() + pos, "MTrk", 4), "Invalid MTrk header.");
        pos += 4;
        std::uint32_t size = 0;
        for (int j = 0; j < 4; ++j) size = (size << 8) | data[pos++];
        check(size >= 4 && size <= cap && pos + size <= data.size(), "Invalid shard size.");
        pos += size;
        check(!std::memcmp(data.data() + pos - 4, "\0\xFF\x2F\0", 4), "Missing shard end marker.");
    }
    check(pos == data.size(), "SMF track count did not match physical tracks.");
}

void partial_clips(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Could not load fixture.");
    const auto initial = editor.get_all_notes();
    const auto pattern = extract(editor);
    editor.undo();
    check(editor.playlist().patterns.empty() && editor.get_all_notes() == initial, "Extraction undo lost notes.");
    editor.redo();
    const auto source = *editor.playlist().patterns.at(pattern).notes;
    const auto first = editor.playlist().clips.back().id;
    editor.update_clip(first, 12, 0, 48);
    const auto second = editor.place_pattern(pattern, 60);
    editor.update_clip(second, 60, 24, 0);
    check(editor.playlist_conflict().empty(), "Adjacent clips cannot collide.");

    // [1234][3456] must reproduce all six steps exactly once in the source.
    // The sustained note is released at the seam and attacked again.
    notes rendered{{24,60,44,87}, {12,60,72,77,2,2}, {60,108,72,77,2,2}};
    for (std::uint8_t i = 0; i < 8; ++i)
    {
        const auto step = i < 4 ? i : i - 2;
        rendered.emplace_back(12 + i*12, 24 + i*12, std::uint8_t(60+step), std::uint8_t(90+step), 1, 1);
    }
    const auto flat = dir / "flat.mid";
    check(editor.export_current(flat.wstring(), false) && editor.is_modified(), "Flat export cleared dirty state.");
    midi_editor player;
    check(player.load_file(flat.wstring()) && player.playlist().patterns.empty() &&
        same_notes(player.get_all_notes(), rendered), "Flat rendering changed clip boundaries or note counts.");
    check(playback(editor) == playback(player), "Arranged playback disagrees with flat export.");
    for (std::uint16_t track = 0; track < 3; ++track)
        check(player.get_meta_events(track) == editor.get_meta_events(track), "Flat export changed other metadata.");

    const auto tagged = dir / "tagged.mid";
    const auto split = dir / "split.mid";
    check(editor.export_current(split.wstring(), true, 64) && editor.is_modified(), "Sharded export failed.");
    check_shard_sizes(split, 64);
    check(editor.save_file(tagged.wstring()) && !editor.is_modified(), "Tagged save did not clear dirty state.");
    for (const auto& path : {tagged, split})
    {
        midi_editor loaded;
        check(loaded.load_file(path.wstring()) && loaded.playlist_warning().empty() &&
            loaded.get_track_count() == 3 && loaded.playlist().patterns.size() == 1 &&
            loaded.playlist().clips.size() == 3, "Tagged reload lost placements or logical tracks.");
        const auto& clips = loaded.playlist().clips;
        check(clips[1].id == first && clips[1].length == 48 && clips[2].id == second &&
            clips[2].offset == 24 && !clips[2].length && loaded.clip_duration(clips[2]) == 48 &&
            same_notes(*loaded.playlist().patterns.at(pattern).notes, source) &&
            same_notes(loaded.get_all_notes(), {{24,60,44,87}}), "Incorrect reconstruction of overlapping source windows.");
        check(playback(loaded) == playback(player), "Reload altered arranged playback.");
        for (std::uint16_t track = 0; track < 3; ++track)
            check(loaded.get_meta_events(track) == editor.get_meta_events(track), "Leaked tags or missing metadata.");
    }

    // Change step 3 only in the second placement, as an external editor
    // unaware of the tags might do. Neither version may overwrite the other.
    auto altered = read_file(tagged);
    const bytes step3{0x91,62,92};
    auto attack = std::find_end(altered.begin(), altered.end(), step3.begin(), step3.end());
    check(attack != altered.end(), "Expected a repeated note in the tagged file.");
    attack[2] = 50;
    write_file(dir / "mismatch.mid", altered);
    midi_editor variants;
    check(variants.load_file((dir / "mismatch.mid").wstring()) && !variants.playlist_warning().empty() &&
        variants.playlist().patterns.size() == 2 && variants.playlist().clips.size() == 3 &&
        variants.playlist().clips[1].pattern != variants.playlist().clips[2].pattern &&
        variants.export_current((dir / "variants.mid").wstring(), false), "Conflicting copies were not separated.");
    auto expected = rendered;
    for (auto& n : expected)
        if (n.key == 62 && n.start_tick == 60) n.velocity = 50;
    check(player.load_file((dir / "variants.mid").wstring()) && same_notes(player.get_all_notes(), expected),
        "Recovering mismatched copies altered the music.");

    const auto variant = variants.playlist().clips[2].pattern;
    const auto pending = dir / "pending.mid";
    midi_editor review;
    check(variants.save_file(pending.wstring()) && review.load_file(pending.wstring()) &&
        review.playlist().mismatches.size() == 1 && review.playlist().mismatches.at(variant).follows_end &&
        playback(review) == playback(variants), "Unreviewed mismatch did not survive a save.");
    auto diff = review.compare_patterns(pattern, variant);
    check(diff.offset == 24 && diff.length == 48 && diff.rows.size() == 5 && diff.events_match &&
        std::count_if(diff.rows.begin(), diff.rows.end(), [](const auto& r) { return !r.shared; }) == 1,
        "A cropped copy made unchanged notes look different.");
    const auto row = std::find_if(diff.rows.begin(), diff.rows.end(), [](const auto& r) { return !r.shared; });
    const auto choice = std::size_t(row - diff.rows.begin());
    check(row->original && row->variant && row->original->start_tick == 24 &&
        row->variant->start_tick == 24 && row->original->velocity == 92 && row->variant->velocity == 50,
        "Velocity change did not align with its source.");
    review.keep_patterns_separate(variant);
    const auto separate = dir / "separate.mid";
    check(review.save_file(separate.wstring()) && player.load_file(separate.wstring()) &&
        player.playlist().mismatches.empty() && player.playlist().patterns.size() == 2 &&
        playback(player) == playback(variants), "Keeping both patterns changed playback or left a pending review.");
    review.undo();
    check(review.playlist().mismatches.contains(variant), "Undo did not reopen the mismatch.");
    bool stale = false;
    try { review.merge_patterns(diff, {choice}, true); }
    catch (const std::runtime_error&) { stale = true; }
    check(stale, "Changes were accepted from a stale comparison.");

    auto merged = source;
    for (auto& n : merged)
        if (n.key == 62) n.velocity = 50;
    review.merge_patterns(review.compare_patterns(pattern, variant), {choice}, false);
    check(review.playlist().mismatches.contains(variant) && review.playlist().patterns.size() == 2 &&
        same_notes(*review.playlist().patterns.at(pattern).notes, merged),
        "Merging without relinking discarded the independent version or split an unchanged held note.");
    review.undo();
    check(playback(review) == playback(variants), "Merge undo did not restore the original notes.");
    review.redo();
    review.merge_patterns(review.compare_patterns(pattern, variant), {}, true);
    const auto& linked = review.playlist().clips[2];
    const auto relinked = dir / "relinked.mid";
    check(linked.pattern == pattern && linked.offset == 24 && !linked.length &&
        review.playlist().mismatches.empty() && review.playlist().patterns.size() == 1 &&
        review.save_file(relinked.wstring()) && player.load_file(relinked.wstring()) &&
        player.playlist().mismatches.empty() && player.playlist().patterns.size() == 1 &&
        same_notes(*player.playlist().patterns.at(pattern).notes, merged) && playback(player) == playback(review),
        "Relink lost the source offset, open end or merged notes.");
    review.undo();
    check(review.playlist().mismatches.contains(variant) && review.playlist().clips[2].pattern == variant,
        "Undo did not restore the variant and its placement.");

    auto damaged = read_file(tagged);
    const bytes closing{0x7D,'S','A','F','C','P','A','T',1,']'};
    auto it = std::search(damaged.begin(), damaged.end(), closing.begin(), closing.end());
    check(it != damaged.end(), "Tagged MIDI missing clip boundaries.");
    *it = 0x7E; // external tool dropped this one closing tag from the SAFC namespace
    write_file(dir / "damaged.mid", damaged);
    midi_editor recovery;
    check(recovery.load_file((dir / "damaged.mid").wstring()) && !recovery.playlist_warning().empty() &&
        same_notes(recovery.get_all_notes(), rendered), "Damaged metadata silently lost playable music.");

    auto shards = read_file(split);
    const bytes shard{0x7D,'S','A','F','C','S',1};
    auto tag = std::search(shards.begin(), shards.end(), shard.begin(), shard.end());
    check(shards.end() - tag >= 13, "Missing split-track metadata.");
    tag[11] = tag[12] = 0; // corrupt the declared number of parts
    write_file(dir / "bad-split.mid", shards);
    check(recovery.load_file((dir / "bad-split.mid").wstring()) && !recovery.playlist_warning().empty() &&
        recovery.get_track_count() > 3 && recovery.get_note_count() == rendered.size(),
        "Partial shard recovery merged unrelated physical tracks.");

    // Retain the recovered physical tracks, but never write stale split
    // headers in front of a newly authored catalog or into a flat export.
    const auto fresh = recovery.create_pattern("After recovery", 48);
    auto draft = recovery.edit_pattern(fresh);
    draft->insert_note(0, 24, 81, 92);
    recovery.apply_pattern(fresh, *draft);
    recovery.place_pattern(fresh, 240);
    for (bool tagged_output : {true, false})
    {
        const auto output = dir / (tagged_output ? "recovered.mid" : "recovered-flat.mid");
        midi_editor rebuilt;
        check(recovery.export_current(output.wstring(), tagged_output) && rebuilt.load_file(output.wstring()) &&
            rebuilt.playlist_warning().empty() && rebuilt.get_track_count() == recovery.get_track_count() &&
            playback(rebuilt) == playback(recovery), "Old split headers invalidated the recovered MIDI.");
        check(tagged_output ? rebuilt.playlist().patterns.contains(fresh) && rebuilt.playlist().clips.size() == 2 :
            rebuilt.playlist().patterns.empty(), "Recovery did not honor the requested export format.");
    }

    editor.update_clip(second, 59, 24, 0);
    check(!editor.playlist_conflict().empty() && !editor.export_current((dir / "blocked.mid").wstring()),
        "A one-tick overlap on shared tracks allowed an ambiguous tagged save.");
    editor.resolve_playlist_conflicts();
    check(editor.playlist_conflict().empty(), "Automatic conflict resolution failed.");
    editor.undo();
    check(!editor.playlist_conflict().empty(), "Track remapping was not undoable.");
    editor.redo();
    const auto resolved = dir / "resolved.mid";
    check(editor.export_current(resolved.wstring()), "Resolved clips could not be saved.");
    midi_editor routed;
    check(routed.load_file(resolved.wstring()) && routed.playlist_warning().empty() &&
        routed.get_track_count() > 3 && routed.playlist().clips.size() == 3 &&
        routed.playlist_conflict().empty() && same_notes(*routed.playlist().patterns.at(pattern).notes, source),
        "Resolved placements lost their routes or changed the shared source.");
}

void zero_tick_boundary(const fs::path& dir)
{
    // Two instantaneous Backbone pairs at a clip start. One shares even
    // its pitch and channel with the following positive-duration attack.
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = extract(editor);
    editor.insert_note(12,12,45,91,1,1);
    editor.insert_note(12,12,60,88,1,1);
    editor.insert_note(84,84,60,89,1,1);
    editor.place_pattern(id, 84);
    const auto file = dir / "zero-boundary.mid";
    midi_editor reopened;
    check(editor.playlist_conflict().empty() && editor.save_file(file.wstring()) &&
        reopened.load_file(file.wstring()) && reopened.playlist_warning().empty() &&
        reopened.playlist().patterns.size() == 1 && reopened.playlist().clips.size() == 3 &&
        same_notes(reopened.get_all_notes(), editor.get_all_notes()) &&
        same_notes(*reopened.playlist().patterns.at(id).notes, *editor.playlist().patterns.at(id).notes),
        "A zero-tick Backbone pair invalidated the catalog or changed note ownership.");
}

void route_reuse(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = extract(editor);
    // Pairs of simultaneous copies occupy two tracks each. Leave a gap
    // and insert in reverse time order to exercise the allocation sweep.
    for (int i = 11; i > 0; --i)
        editor.place_pattern(id, 12 + 72 * i);
    for (int i = 11; i >= 0; --i)
        if (i != 3) editor.place_pattern(id, 12 + 72 * i);
    editor.resolve_playlist_conflicts();
    check(editor.get_track_count() == 5 && editor.playlist_conflict().empty(),
        "Disjoint collisions consumed a fresh track per clip.");
    const auto routes = editor.playlist().clips.back().routes;
    check(routes.size() == 2 && routes.at(1) != routes.at(2), "Simultaneous voices shared a destination.");
    const auto file = dir / "reuse.mid";
    midi_editor song;
    check(editor.save_file(file.wstring()) && song.load_file(file.wstring()) &&
        song.playlist_warning().empty() && playback(editor) == playback(song), "Reused routes failed to round-trip.");

    song.place_pattern(id, 12 + 72 * 3);
    song.resolve_playlist_conflicts();
    check(song.get_track_count() == 5 && song.playlist().clips.back().routes == routes &&
        song.playlist_conflict().empty(), "Could not reuse the gap between existing routes after reload.");
    song.undo();
    check(song.get_track_count() == 5 && !song.playlist_conflict().empty() &&
        song.playlist().clips.back().routes.empty(), "A route-only edit failed to undo.");
    song.redo();
    check(song.playlist_conflict().empty(), "A route-only edit failed to redo.");
    song.place_pattern(id, 12 + 72 * 3 + 1);
    song.resolve_playlist_conflicts();
    check(song.playlist_conflict().empty() && song.get_track_count() == 7,
        "Overlapping clips displaced existing routed windows.");
    song.undo();
    check(song.get_track_count() == 5 && !song.playlist_conflict().empty(), "New tracks survived routing undo.");
}

void repeated_mismatches(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = extract(editor);
    for (unsigned i = 1; i < 12; ++i) editor.place_pattern(id, 12 + 72 * i);
    // Route only track 1 of the last placement. Track 2 then appears
    // before the routed track in file order, unlike the other repetitions.
    editor.insert_note(805,810,45,87,1,1);
    editor.resolve_playlist_conflicts();
    const auto route = editor.playlist().clips.back().routes;
    check(route.size() == 1 && route.at(1) == 3, "Expected one rerouted track.");
    const auto file = dir / "repeats.mid";
    check(editor.save_file(file.wstring()), "Cannot save repeated phrase.");
    auto data = read_file(file);
    const bytes attack{0x91,62,92};
    auto first = std::search(data.begin(), data.end(), attack.begin(), attack.end());
    auto last = std::find_end(data.begin(), data.end(), attack.begin(), attack.end());
    check(first < last && last != data.end(), "Missing repeated attacks.");
    first[2] = 51;
    for (bool change_last : {false, true})
    {
        if (change_last) last[2] = 51;
        const auto edited = dir / "edited-repeats.mid";
        write_file(edited, data);
        midi_editor loaded;
        check(loaded.load_file(edited.wstring()) && loaded.playlist().patterns.size() == 2 &&
            loaded.playlist().mismatches.size() == 1, "One changed performance should require one review.");
        const auto& list = loaded.playlist();
        const auto variant = list.clips[1].pattern;
        check(variant != id && list.mismatches.at(variant).original == id &&
            same_notes(*list.patterns.at(id).notes, *editor.playlist().patterns.at(id).notes) &&
            list.clips.back().routes == route && list.clips.back().pattern == (change_last ? variant : id),
            "The edited first copy displaced the majority or routing changed the grouping.");
        for (std::size_t i = 2; i < 12; ++i)
            check(list.clips[i].pattern == id, "Unchanged repeats lost their source.");
        auto diff = loaded.compare_patterns(id, variant);
        const auto row = std::find_if(diff.rows.begin(), diff.rows.end(), [](const auto& r) { return !r.shared; });
        check(row != diff.rows.end() && row->variant && row->variant->velocity == 51,
            "A grouped variant did not retain the velocity change.");
        midi_editor reloaded;
        const auto pending = dir / "pending-repeats.mid";
        check(loaded.save_file(pending.wstring()) && reloaded.load_file(pending.wstring()) &&
            reloaded.playlist().mismatches.size() == 1 && playback(loaded) == playback(reloaded),
            "Saving a grouped review lost a pending change.");
        loaded.merge_patterns(diff, {}, true);
        check(loaded.playlist().patterns.size() == 1 && playback(loaded) == playback(editor),
            "Relinking a grouped variant failed to restore all placements.");
    }
}

void repeated_event_edits(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = editor.create_pattern("Events", 32);
    auto draft = editor.edit_pattern(id);
    draft->set_channel_control_point(0, 0, midi_editor::control_lane::channel_volume, 12, 101);
    editor.apply_pattern(id, *draft);
    for (unsigned i = 0; i < 5; ++i) editor.place_pattern(id, 32 * i);
    // The last copy has the same audible window but a fixed length.
    editor.update_clip(editor.playlist().clips.back().id, 128, 0, 32);
    const auto path = dir / "event-repeats.mid";
    check(editor.export_current(path.wstring()), "Could not save repeated automation.");
    auto data = read_file(path);
    const bytes cc{0xB0,7,101};
    auto it = std::search(data.begin(), data.end(), cc.begin(), cc.end());
    check(it != data.end(), "Missing stored automation.");
    // Leave the E packet intact, alter four of its five R projections.
    for (auto value : {75,101,75,76,75})
    {
        it = std::search(it + 3, data.end(), cc.begin(), cc.end());
        check(it != data.end(), "Missing automation repeat.");
        it[2] = std::uint8_t(value);
    }
    write_file(path, data);
    midi_editor result;
    check(result.load_file(path.wstring()), "Cannot reload automation.");
    const auto& list = result.playlist();
    check(list.clips.size() == 6 && list.mismatches.size() == 3 && list.clips[2].pattern == id &&
        list.clips[1].pattern == list.clips[3].pattern &&
        list.clips[1].pattern != list.clips[4].pattern && list.clips[1].pattern != list.clips[5].pattern &&
        list.mismatches.at(list.clips[1].pattern).follows_end && !list.mismatches.at(list.clips[5].pattern).follows_end &&
        result.pattern_events(list.clips[4].pattern).at(0).bytes.back() == 76,
        "Grouping ignored event content or merged fixed and open-ended reviews.");
}

void cropped_blocks(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = editor.create_pattern("Long source", 4096);
    auto draft = editor.edit_pattern(id);
    draft->insert_note(0,4000,78,99);
    for (unsigned i = 0; i < 3072; ++i)
        draft->insert_note(i,i+1,60,80);
    editor.apply_pattern(id, *draft);
    notes expected = editor.get_all_notes();
    std::uint64_t start = 120;
    for (unsigned offset : {3072, 2047, 3050, 3999, 4000, 1023})
    {
        editor.update_clip(editor.place_pattern(id, start), start, offset, 24);
        if (offset < 4000)
            expected.emplace_back(start, start + std::min(24u, 4000 - offset), 78, 99);
        for (auto i = offset; i < std::min(offset + 24, 3072u); ++i)
            expected.emplace_back(start + i - offset, start + i - offset + 1, 60, 80);
        start += 24;
    }
    const auto path = dir / "long-tail.mid";
    midi_editor flat;
    check(editor.export_current(path.wstring(), false) && flat.load_file(path.wstring()) &&
        same_notes(flat.get_all_notes(), expected) && playback(editor) == playback(flat),
        "Skipping cropped source blocks lost a sustained note or included a finished one.");
}

void selective_merge(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto a = editor.create_pattern("First", 96);
    const auto b = editor.create_pattern("Second", 96);
    auto left = editor.edit_pattern(a), right = editor.edit_pattern(b);
    for (auto draft : {left, right})
    {
        draft->insert_note(0,10,60,90,1,1);
        draft->insert_note(0,10,60,90,1,1);
    }
    left->insert_note(0,10,60,90,1,1);
    left->insert_note(12,20,62,80,1,1);
    right->insert_note(12,18,62,70,1,1);
    right->insert_note(30,36,72,77,2,2);
    editor.apply_pattern(a, *left);
    editor.apply_pattern(b, *right);
    auto diff = editor.compare_patterns(a, b);
    check(diff.rows.size() == 5 && diff.rows[0].shared && diff.rows[1].shared &&
        !diff.rows[2].variant && diff.rows[3].original && diff.rows[3].variant && !diff.rows[4].original,
        "Duplicate, replaced or added notes were matched incorrectly.");
    editor.merge_patterns(diff, {2,4,4}, false);
    check(same_notes(*editor.playlist().patterns.at(a).notes,
        {{0,10,60,90,1,1}, {0,10,60,90,1,1}, {12,20,62,80,1,1}, {30,36,72,77,2,2}}) &&
        same_notes(*editor.playlist().patterns.at(b).notes, right->get_all_notes()),
        "Partial merge changed unselected notes, duplicates or the variant.");
}

void merge_routed_slice(const fs::path& dir)
{
    midi_editor song;
    check(song.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = extract(song);
    // A bounded repeat collides on both tracks. Resolve onto fresh tracks
    // and change its sustained note, leaving both ends of the source hidden.
    const auto clip = song.place_pattern(id, 36);
    song.update_clip(clip, 36, 24, 12);
    song.resolve_playlist_conflicts();
    const auto path = dir / "routed-slice.mid";
    check(song.export_current(path.wstring()), "Failed to save a routed repeat.");
    auto data = read_file(path);
    const bytes attack{0x92,72,77};
    auto it = std::find_end(data.begin(), data.end(), attack.begin(), attack.end());
    check(it != data.end(), "Missing sustained note in routed repeat.");
    it[2] = 88;
    write_file(path, data);
    midi_editor loaded;
    check(loaded.load_file(path.wstring()) && loaded.playlist().mismatches.size() == 1,
        "A change to the routed repeat did not produce a pending mismatch.");
    const auto& repeat = loaded.playlist().clips.back();
    const auto routes = repeat.routes;
    const auto diff = loaded.compare_patterns(id, repeat.pattern);
    const auto row = std::find_if(diff.rows.begin(), diff.rows.end(), [](const auto& r) { return !r.shared; });
    check(row != diff.rows.end() && row->original && row->variant && row->variant->track_index == 2 &&
        row->original->start_tick == 24 && row->original->end_tick == 36 && routes.at(2) != 2,
        "A routed mismatch compared the wrong track or time range.");
    loaded.merge_patterns(diff, {std::size_t(row - diff.rows.begin())}, true);
    const auto& linked = loaded.playlist().clips.back();
    notes held;
    for (const auto& n : *loaded.playlist().patterns.at(id).notes)
        if (n.key == 72) held.push_back(n);
    check(linked.pattern == id && linked.routes == routes && linked.offset == 24 && linked.length == 12 &&
        same_notes(held, {{0,24,72,77,2,2}, {24,36,72,88,2,2}, {36,72,72,77,2,2}}),
        "Merging a cropped change lost a held section, route or fixed duration.");
}

void hidden_notes(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    const auto id = extract(editor);
    const auto clip = editor.playlist().clips.back().id;
    const auto source = *editor.playlist().patterns.at(id).notes;
    editor.update_clip(clip, 12, 24, 12);
    const auto copy = editor.duplicate_clip(clip);
    const auto unique = editor.make_unique(copy);
    auto draft = editor.edit_pattern(unique);
    draft->insert_note(30,33,79,75,3,2);
    editor.apply_pattern(unique, *draft);
    editor.remove_clip(copy);
    // Same-key nesting is ambiguous under FIFO note-off pairing. Exact
    // duplicate notes must also retain their multiplicity.
    const auto nested = editor.create_pattern("Nested", 96);
    auto chord = editor.edit_pattern(nested);
    chord->insert_note(0,90,72,80,2,2);
    chord->insert_note(10,20,72,85,2,2);
    chord->insert_note(10,20,72,85,2,2);
    editor.apply_pattern(nested, *chord);
    editor.place_pattern(nested, 128);
    const auto path = dir / "hidden.mid";
    check(editor.export_current(path.wstring()), "Could not save an unused pattern.");
    midi_editor loaded;
    check(loaded.load_file(path.wstring()) && loaded.playlist_warning().empty() &&
        loaded.playlist().patterns.size() == 3 && loaded.playlist().clips.size() == 3 &&
        same_notes(*loaded.playlist().patterns.at(nested).notes, chord->get_all_notes()) &&
        same_notes(*loaded.playlist().patterns.at(unique).notes, draft->get_all_notes()) &&
        same_notes(*loaded.playlist().patterns.at(id).notes, source), "Cropped or unplaced source notes were lost.");

    const auto standalone = dir / "standalone.mid";
    loaded.update_pattern(id, "With trailing rest", 191);
    check(loaded.export_pattern(id, standalone.wstring()), "Could not export an individual pattern.");
    midi_editor plain;
    check(plain.load_file(standalone.wstring()) && same_notes(plain.get_all_notes(), source),
        "Standalone MIDI did not contain the uncropped phrase.");
    const auto imported = loaded.import_pattern(standalone.wstring(), "Imported");
    check(loaded.pattern_length(imported) == 191 && same_notes(*loaded.playlist().patterns.at(imported).notes, source),
        "Standalone import changed notes or lost trailing silence.");
}

void backbone(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    editor.update_clip(0, 200, 28, 12);
    const auto path = dir / "backbone.mid";
    check(editor.backbone_trimmed() && editor.save_file(path.wstring()), "Trimmed Backbone could not be saved.");
    midi_editor loaded;
    check(loaded.load_file(path.wstring()) && !loaded.backbone_trimmed() && loaded.playlist().patterns.empty() &&
        loaded.playlist().clips.size() == 1 && same_notes(loaded.get_all_notes(),
            {{200,212,44,87}, {200,208,61,91,1,1}, {208,212,62,92,1,1}, {200,212,72,77,2,2}}),
        "Trimmed Backbone was not baked into ordinary MIDI.");
    check(playback(editor) == playback(loaded), "Backbone audition disagrees with its baked output.");

    const auto distant = dir / "long-delta.mid";
    loaded.insert_note(0x10001000, 0x20002000, 80, 96, 2, 2);
    check(loaded.export_current(distant.wstring()), "Long delta could not be encoded.");
    midi_editor reloaded;
    check(reloaded.load_file(distant.wstring()) && same_notes(loaded.get_all_notes(), reloaded.get_all_notes()) &&
        reloaded.get_meta_events(2) == loaded.get_meta_events(2), "Long-delta spacers altered the score.");
}

void sparse_selection(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    editor.select_rect(0, 96, 60, 60);
    editor.select_rect(0, 96, 65, 65, 1, midi_editor::select_mode::add);
    const auto id = editor.extract_pattern("Bookends");
    check(!editor.playlist_conflict().empty(), "Unselected Backbone notes in the interval must warn.");
    editor.select_rect(0, 96, 61, 64, 1);
    editor.move_selection_to_track(0);
    check(editor.playlist_conflict().empty(), "Moving notes off the reserved track did not resolve the conflict.");
    editor.undo();
    check(!editor.playlist_conflict().empty(), "Undo lost a Backbone conflict.");
    editor.resolve_playlist_conflicts();
    check(editor.playlist_conflict().empty() && editor.playlist().clips.back().routes.at(1) == 3,
        "Resolution should route only the conflicting source track.");
    const auto empty = editor.create_pattern("Silent", 240);
    editor.place_pattern(empty, 12);
    const auto path = dir / "sparse.mid";
    check(editor.save_file(path.wstring()), "Saving a silent pattern failed.");
    midi_editor reopened;
    check(reopened.load_file(path.wstring()) && reopened.playlist_warning().empty() &&
        reopened.playlist().patterns.at(id).notes->size() == 2 && reopened.get_note_count() == 6 &&
        reopened.playlist().patterns.at(empty).notes->empty() && reopened.pattern_length(empty) == 240 &&
        playback(reopened) == playback(editor), "Sparse extraction captured unrelated notes.");
}

void shifted_repeats(const fs::path& dir)
{
    midi_editor editor;
    check(editor.load_file((dir / "input.mid").wstring()), "Missing fixture.");
    // Four equal steps, then [234], [23], [1], [4]. The remaining two
    // notes of the fixture move off the output track before repetition.
    editor.select_rect(0, 96, 60, 63);
    const auto pattern = editor.extract_pattern("Offsets");
    editor.select_rect(0, 96, 64, 65);
    editor.move_selection_to_track(0);
    for (const auto& slice : std::vector<midi_editor::pattern_clip>{
        {0,pattern,60,12,0,{}}, {0,pattern,96,12,24,{}},
        {0,pattern,120,0,12,{}}, {0,pattern,132,36,0,{}}})
    {
        const auto id = editor.place_pattern(pattern, slice.start);
        editor.update_clip(id, slice.start, slice.offset, slice.length);
    }
    const auto path = dir / "offsets.mid";
    check(editor.save_file(path.wstring()), "Could not save shifted repetitions.");
    midi_editor loaded;
    check(loaded.load_file(path.wstring()) && loaded.playlist_warning().empty() &&
        loaded.playlist().patterns.size() == 1 && loaded.playlist().clips.size() == 6 &&
        loaded.playlist().patterns.at(pattern).notes->size() == 4, "Shifted clips lost their shared source.");
    auto reader = loaded.make_playback_source();
    generated_event event;
    bytes keys;
    while (reader->next(event))
        if (event.k == generated_event::kind::note_on && event.track_index == 1)
            keys.push_back(event.key);
    check(keys == bytes{60,61,62,63,61,62,63,61,62,60,63}, "Wrong notes in shifted or truncated repeats.");

    const auto imported_file = dir / "different-ppqn.mid";
    auto data = read_file(dir / "input.mid");
    data[12] = 0;
    data[13] = 240;
    write_file(imported_file, data);
    const auto imported = loaded.import_pattern(imported_file.wstring(), "Scaled");
    const auto& scaled = loaded.playlist().patterns.at(imported);
    check(scaled.length == 168 && scaled.notes->front().start_tick == 24 &&
        scaled.notes->front().end_tick == 48, "Pattern import did not convert the input PPQN.");
}

void pattern_event_ownership(const fs::path& dir)
{
    // Keep the track name, tempo and first volume change on Backbone.
    // Two identical CCs, program, bend, marker and SysEx share one tick.
    bytes track{0,0xFF,3,1,'A', 0,0xFF,0x51,3,5,0xB8,0xD8,
        12,0xB2,7,100, 0,0xB2,7,81, 0,0xB2,7,81, 0,0xC2,45, 0,0xE2,0,65,
        0,0xFF,6,1,'M', 0,0xF0,3,0x7D,1,0xF7, 12,0xB2,10,73,
        0,0x92,66,91, 48,0x82,66,64, 0,0xFF,0x2F,0};
    bytes file{'M','T','h','d',0,0,0,6,0,1,0,1,1,224,'M','T','r','k',0,0,0,std::uint8_t(track.size())};
    file.insert(file.end(), track.begin(), track.end());
    write_file(dir / "events.mid", file);

    using events = std::vector<midi_editor::pattern_event>;
    midi_editor editor;
    check(editor.load_file((dir / "events.mid").wstring()), "Cannot load event fixture.");
    const auto initial = editor.pattern_events(0);
    check(initial.size() == 9, "Track name was offered for transfer or the event list is incomplete.");
    const events backbone{initial[0], initial[1]};
    events local(initial.begin() + 2, initial.end());
    for (auto& e : local) e.tick -= 8;
    const auto id = editor.create_pattern("Automation", 32);
    editor.transfer_pattern_events(0, id, {8,7,6,5,4,3,2}, 12, 4, false);
    check(editor.pattern_events(0) == backbone && editor.pattern_events(id) == local,
        "Transfer changed simultaneous event order or selected the wrong messages.");
    editor.undo();
    check(editor.pattern_events(0) == initial && editor.pattern_events(id).empty(),
        "Transfer undo did not restore both owners.");
    editor.redo();
    check(editor.pattern_events(0) == backbone && editor.pattern_events(id) == local,
        "Transfer redo failed.");

    const auto other = editor.create_pattern("Unplaced", 16);
    bool refused = false;
    try { editor.transfer_pattern_events(id, other, {0,6}, 4, 4, false); }
    catch (const std::runtime_error&) { refused = true; }
    check(refused && editor.pattern_events(id) == local && editor.pattern_events(other).empty(),
        "A transfer past the destination end partially changed the source.");
    editor.transfer_pattern_events(id, other, {0,6}, 4, 2, true);
    const events copied{{0,2,local[0].bytes}, {0,14,local[6].bytes}};
    check(editor.pattern_events(other) == copied && editor.pattern_events(id) == local,
        "Copy lost the source or mapped the offsets incorrectly.");
    editor.transfer_pattern_events(other, 0, {1}, 14, 96, false);
    check(editor.pattern_events(other).size() == 1 && editor.pattern_events(0).back().tick == 96,
        "A pattern event could not be moved back to Backbone.");
    editor.undo();

    // The CC at local tick 16 is hidden in both slices. An event-only clip
    // may overlap Backbone notes and unrelated events on the same track.
    editor.update_clip(editor.place_pattern(id, 8), 8, 0, 16);
    editor.update_clip(editor.place_pattern(id, 48), 48, 4, 12);
    check(editor.playlist_conflict().empty(), "An event-only clip reserved a whole note track.");
    const auto before = editor.get_seconds_at_tick(48);
    editor.transfer_pattern_events(0, id, {0}, 0, 8, false);
    check(editor.get_seconds_at_tick(48) > before, "Moving the tempo ignored its placement.");
    editor.undo();
    check(editor.get_seconds_at_tick(48) == before, "Undo did not restore the tempo map.");
    auto draft = editor.edit_pattern(id);
    check(draft->pattern_events(0) == local &&
        !draft->edit_meta_event(0, std::nullopt, midi_editor::meta_event{0,3,{'T'}}) &&
        draft->edit_meta_event(0, std::nullopt, midi_editor::meta_event{32,6,{'X'}}),
        "Source editor lost events or permitted editing a structural record.");
    draft->set_channel_control_point(0, 2, midi_editor::control_lane::pan, 2, 99);
    editor.apply_pattern(id, *draft);
    check(editor.pattern_events(id) == draft->pattern_events(0) && editor.pattern_length(id) == 33 &&
        editor.pattern_events(0) == backbone, "Applying event edits failed to extend the pattern or changed Backbone.");
    editor.undo();
    check(editor.pattern_events(id) == local && editor.pattern_length(id) == 32,
        "Pattern event edits did not undo in one step.");
    events expected = backbone;
    for (auto tick : {12u,48u})
        for (const auto& event : local)
            if (event.tick == 4) expected.push_back({0,tick,event.bytes});
    const auto tagged = dir / "events-tagged.mid", split = dir / "events-split.mid", flat = dir / "events-flat.mid";
    check(editor.export_current(tagged.wstring()) && editor.export_current(split.wstring(), true, 96) &&
        editor.export_current(flat.wstring(), false), "Failed to render event placements.");
    check_shard_sizes(split, 96);
    midi_editor rendered;
    check(rendered.load_file(flat.wstring()) && rendered.pattern_events(0) == expected &&
        playback(editor) == playback(rendered), "Playback and flattened events disagree.");
    auto reader = editor.make_playback_source();
    generated_event message;
    bytes volume;
    while (reader->next(message))
        if ((message.short_msg & 0xFFFF) == 0x07B2) volume.push_back(std::uint8_t(message.short_msg >> 16));
    check(volume == bytes{100,81,81,81,81}, "Simultaneous controller order or duplicate count changed.");
    for (const auto& path : {tagged, split})
    {
        midi_editor loaded;
        check(loaded.load_file(path.wstring()) && loaded.playlist_warning().empty() &&
            loaded.pattern_events(0) == backbone && loaded.pattern_events(id) == local &&
            loaded.pattern_events(other) == copied && playback(loaded) == playback(rendered),
            "A hidden event, shared-tick Backbone message or unplaced source was lost.");
    }
    const auto standalone = dir / "automation.mid";
    check(editor.export_pattern(id, standalone.wstring()), "Cannot export standalone automation.");
    const auto imported = rendered.import_pattern(standalone.wstring(), "Imported automation", true);
    check(rendered.pattern_events(imported) == local, "Standalone pattern lost its non-note events.");

    // An external edit changes only the second duplicate in the last clip.
    auto changed = read_file(tagged);
    const bytes cc{0xB2,7,81};
    auto it = std::find_end(changed.begin(), changed.end(), cc.begin(), cc.end());
    check(it != changed.end(), "Missing projected controller.");
    it[2] = 55;
    write_file(dir / "events-conflict.mid", changed);
    midi_editor variants;
    check(variants.load_file((dir / "events-conflict.mid").wstring()) && !variants.playlist_warning().empty() &&
        variants.playlist().mismatches.size() == 1, "Changed controller did not produce a conflict.");
    const auto variant = variants.playlist().clips.back().pattern;
    auto slice = events(local.begin(), local.end() - 1);
    for (auto& event : slice) event.tick = 0;
    slice[1].bytes[2] = 55;
    const auto saved = dir / "events-variants.mid";
    check(variants.pattern_events(id) == local && variants.pattern_events(variant) == slice &&
        variants.export_current(saved.wstring()), "Event variant overwrote its source.");
    midi_editor reopened;
    check(reopened.load_file(saved.wstring()) && reopened.playlist().mismatches.contains(variant) &&
        reopened.pattern_events(variant) == slice && playback(reopened) == playback(variants),
        "Saving a variant lost its controller edit or link.");
    const auto& link = reopened.playlist().mismatches.at(variant);
    check(link.original == id && link.offset == 4 && !link.follows_end, "Variant alignment changed after reload.");
    const auto comparison = reopened.compare_patterns(id, variant);
    refused = false;
    try { reopened.merge_patterns(comparison, {}, true); }
    catch (const std::runtime_error&) { refused = true; }
    check(!comparison.events_match && refused && reopened.pattern_events(variant) == slice,
        "Relinking silently discarded a conflicting non-note event.");

    auto damaged = read_file(tagged);
    const bytes owner{0x7D,'S','A','F','C','P','A','T',1,'R'};
    auto tag = std::search(damaged.begin(), damaged.end(), owner.begin(), owner.end());
    check(damaged.end() - tag >= 13, "Missing event ownership tag.");
    tag[11] = 127; // Invalid starting index. Never consume messages on a failed decode.
    write_file(dir / "events-broken.mid", damaged);
    midi_editor fallback;
    check(fallback.load_file((dir / "events-broken.mid").wstring()) && !fallback.playlist_warning().empty() &&
        fallback.playlist().patterns.empty() && fallback.pattern_events(0) == expected &&
        playback(fallback) == playback(editor), "Damaged event ownership lost the playable output.");

    damaged = read_file(tagged);
    auto hidden = std::search(damaged.begin(), damaged.end(), cc.begin(), cc.end());
    check(hidden != damaged.end(), "Missing stored controller.");
    *hidden = 0x92; // A note-on is not a transferable non-note event.
    write_file(dir / "events-invalid.mid", damaged);
    check(fallback.load_file((dir / "events-invalid.mid").wstring()) && !fallback.playlist_warning().empty() &&
        fallback.playlist().patterns.empty() && playback(fallback) == playback(editor),
        "Invalid stored event was interpreted as playable MIDI.");
}
}

int main()
{
    try
    {
        const auto dir = fs::temp_directory_path() / ("safc-patterns-" + std::to_string(GetCurrentProcessId()));
        check(fs::create_directory(dir), "Test directory already exists.");
        struct cleanup
        {
            fs::path path;
            ~cleanup() { std::error_code ec; fs::remove_all(path, ec); }
        } temporary{dir};
        fixture(dir / "input.mid");
        partial_clips(dir);
        zero_tick_boundary(dir);
        route_reuse(dir);
        repeated_mismatches(dir);
        repeated_event_edits(dir);
        cropped_blocks(dir);
        selective_merge(dir);
        merge_routed_slice(dir);
        hidden_notes(dir);
        backbone(dir);
        sparse_selection(dir);
        shifted_repeats(dir);
        pattern_event_ownership(dir);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
