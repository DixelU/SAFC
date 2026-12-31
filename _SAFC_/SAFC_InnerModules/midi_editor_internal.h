#pragma once

#include "midi_editor.h"
#include <algorithm>
#include <immintrin.h>

// Definitions for the private traversal templates shared by editor implementations.

template<typename func_type>
void midi_editor::for_each_logical_note(func_type&& fn) const
{
	const bool has_suppressed = !suppressed_base_note_ids.empty();
	for (const auto& note : base_notes())
	{
		if (!has_suppressed || !suppressed_base_note_ids.count(note.id))
			fn(note);
	}

	for (const auto& [_, note] : edited_notes)
		fn(note);
}

/**
 * Visit every base note intersecting [start, end). Starts in [start, end) are
 * visited in start-tick order after the notes that started before start and
 * still sound; block_max_end skips whole blocks of already-ended notes, so a
 * long pad does not widen every query. A track filter uses the per-track
 * index instead of scanning other tracks' notes. Requires editor_mutex.
 */
template<typename func_type>
void midi_editor::for_each_base_note_intersecting(tick_type start, tick_type end, func_type&& fn,
	std::uint16_t track_filter) const
{
	ensure_note_order();
	const auto& notes = base_notes();
	const auto& block_max_end = notes_storage->block_max_end;
	const auto block_size = loaded_note_data::block_size;
	const bool has_suppressed = !suppressed_base_note_ids.empty();
	const auto suppressed = [&](note_id_type id)
	{
		return has_suppressed && suppressed_base_note_ids.find(id) != suppressed_base_note_ids.end();
	};
	const auto lower_bound_start = [&](tick_type value)
	{
		return std::size_t(std::lower_bound(notes.begin(), notes.end(), value,
			[](const piano_note& note, tick_type t) { return note.start_tick < t; }) - notes.begin());
	};
	const auto range_start = lower_bound_start(start);

	// Notes that started before the range and still sound: only blocks whose
	// maximum end reaches past start can contain any.
	for (std::size_t block = 0; block * block_size < range_start; ++block)
	{
		if (block >= block_max_end.size() || block_max_end[block] <= start)
			continue;
		const auto begin = block * block_size;
		const auto finish = std::min(range_start, begin + block_size);
		for (auto i = begin; i < finish; ++i)
		{
			const auto& note = notes[i];
			if (note.end_tick > start &&
				(track_filter == all_tracks || note.track_index == track_filter) && !suppressed(note.id))
				fn(note);
		}
	}

	if (track_filter == all_tracks)
	{
		for (auto i = range_start; i < notes.size() && notes[i].start_tick < end; ++i)
		{
			const auto& note = notes[i];
			if (note.end_tick > start && !suppressed(note.id))
				fn(note);
		}
	}
	else if (const auto found = base_indices_by_track.find(track_filter); found != base_indices_by_track.end())
	{
		const auto& indices = found->second;
		const auto first_index = std::size_t(std::lower_bound(indices.begin(), indices.end(), start,
			[&](std::uint32_t index, tick_type value) { return notes[index].start_tick < value; }) -
			indices.begin());
		for (auto position = first_index; position < indices.size(); ++position)
		{
			if (position + 32 < indices.size())
				_mm_prefetch(reinterpret_cast<const char*>(&notes[indices[position + 32]]), _MM_HINT_T0);
			const auto& note = notes[indices[position]];
			if (note.start_tick >= end)
				break;
			if (note.end_tick > start && !suppressed(note.id))
				fn(note);
		}
	}
}

// Interactive edits are sparse and deliberately kept out of the giant
// sorted base vector. Scanning this overlay is proportional to edits in
// the current session, not to notes in the source file.
template<typename func_type>
void midi_editor::for_each_edited_note_intersecting(tick_type start, tick_type end, func_type&& fn,
	std::uint16_t track_filter) const
{
	for (const auto& [_, note] : edited_notes)
		if (note.start_tick < end && note.end_tick > start &&
			(track_filter == all_tracks || note.track_index == track_filter))
			fn(note);
}

template<typename func_type>
void midi_editor::for_each_note_intersecting(tick_type start, tick_type end, func_type&& fn,
	std::uint16_t track_filter) const
{
	for_each_base_note_intersecting(start, end, fn, track_filter);
	if (!edited_notes.empty())
		for_each_edited_note_intersecting(start, end, fn, track_filter);
}

// Base query results arrive already sorted; only the overlay subset needs a
// sort, so a sparse edit no longer forces a full-viewport re-sort per frame.
template<typename value_type, typename comparator_type>
void midi_editor::append_sorted_edits(std::vector<value_type>& result,
	std::vector<value_type>& edits, comparator_type compare)
{
	if (edits.empty())
		return;
	std::sort(edits.begin(), edits.end(), compare);
	if (result.empty())
	{
		result = std::move(edits);
		return;
	}
	const auto base_count = result.size();
	result.insert(result.end(), edits.begin(), edits.end());
	std::inplace_merge(result.begin(),
		result.begin() + static_cast<std::ptrdiff_t>(base_count), result.end(), compare);
}

template<class F>
void midi_editor::for_each_arranged_note(F&& emit, bool include_backbone) const
{
	if (include_backbone)
	{
		if (!backbone_changed())
			for_each_logical_note(emit);
		else
		{
			const auto& main = arrangement.clips.front();
			const auto duration = clip_duration(main);
			for_each_logical_note([&](const piano_note& note)
			{
				if (const auto rendered = project_note(note, main, duration))
					emit(*rendered);
			});
		}
	}
	// Build bounds lazily for the skipped prefix of each cropped source.
	// Repeated short tails otherwise rescan every preceding note per clip.
	constexpr auto block_size = loaded_note_data::block_size;
	std::map<std::uint64_t, std::vector<tick_type>> block_ends;
	for (const auto& clip : arrangement.clips)
	{
		if (!clip.pattern)
			continue;
		const auto duration = clip_duration(clip);
		const auto& notes = *arrangement.patterns.at(clip.pattern).notes;
		auto first = notes.begin();
		if (clip.offset && notes.size() >= block_size)
		{
			auto& ends = block_ends[clip.pattern];
			while (std::size_t(notes.end() - first) >= block_size && first[block_size - 1].start_tick < clip.offset)
			{
				const auto block = std::size_t(first - notes.begin()) / block_size;
				const auto next = first + block_size;
				if (block == ends.size())
				{
					tick_type latest = 0;
					for (auto it = first; it != next; ++it)
						latest = std::max(latest, it->end_tick);
					ends.push_back(latest);
				}
				// A sustained note can still sound when the slice begins.
				if (ends[block] > clip.offset)
					for (auto it = first; it != next; ++it)
						if (const auto rendered = project_note(*it, clip, duration))
							emit(*rendered);
				first = next;
			}
		}
		for (; first != notes.end(); ++first)
		{
			if (first->start_tick >= clip.offset + duration)
				break; // All source rolls are sorted by onset.
			if (const auto rendered = project_note(*first, clip, duration))
				emit(*rendered);
		}
	}
}

template<class F>
void midi_editor::for_each_pattern_event(F&& emit) const
{
	for (const auto& clip : arrangement.clips)
	{
		if (!clip.pattern)
			continue;
		const auto& source = arrangement.patterns.at(clip.pattern);
		const auto& events = *source.events;
		const auto end = clip.offset + clip_duration(clip);
		auto it = std::lower_bound(events.begin(), events.end(), clip.offset,
			[](const pattern_event& event, tick_type tick) { return event.tick < tick; });
		for (; it != events.end() && it->tick < end; ++it)
			emit(clip, std::size_t(it - events.begin()), output_track(clip, it->track),
				clip.start + (it->tick - clip.offset), it->bytes);
	}
}

// Consumers stable-sort by tick. Match the file's ordering for ties:
// destination track, then Backbone, then playlist order within the track.
template<class F>
void midi_editor::for_each_song_event(F&& emit) const
{
	using ref = std::pair<tick_type, const std::vector<base_type>*>;
	std::map<std::uint16_t, std::vector<ref>> projected;
	for_each_pattern_event([&](const pattern_clip&, std::size_t, std::uint16_t track,
		tick_type tick, const auto& bytes) { projected[track].emplace_back(tick, &bytes); });
	auto next = projected.begin();
	auto emit_track = [&]
	{
		for (const auto& [tick, bytes] : next->second)
			emit(tick, *bytes);
		++next;
	};
	for (const auto& [track, events] : raw_track_events)
	{
		while (next != projected.end() && next->first < track)
			emit_track();
		for (const auto& event : events)
			emit(event.tick, event.bytes);
	}
	while (next != projected.end())
		emit_track();
}
