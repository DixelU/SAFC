#define NOMINMAX
#include <Windows.h>

#include "midi_editor_internal.h"

#include <algorithm>

midi_editor::midi_editor()
	: is_dirty(false), is_loaded(false), ppqn(480), ticks_per_beat(480),
	view_start_tick(0), view_duration_ticks(480 * 4),
	view_key_low(0), view_key_high(127), zoom_level(1.0f)
{
}

std::uint64_t midi_editor::note_selection::next_version()
{
	static std::atomic<std::uint64_t> counter{1};
	return counter.fetch_add(1, std::memory_order_relaxed);
}

bool midi_editor::note_selection::contains(note_id_type id) const
{
	const auto word = std::size_t(id) >> 6;
	return word < bits.size() && (bits[word] & (std::uint64_t(1) << (id & 63))) != 0;
}

void midi_editor::note_selection::insert(note_id_type id)
{
	const auto word = std::size_t(id) >> 6;
	if (word >= bits.size())
		bits.resize(word + 1);

	const auto mask = std::uint64_t(1) << (id & 63);
	if (bits[word] & mask)
		return;

	bits[word] |= mask;
	if (stale_ids.empty() || !stale_ids.erase(id))
		ids.push_back(id);

	++live_count;
	version = next_version();
}

std::size_t midi_editor::note_selection::erase(note_id_type id)
{
	const auto word = std::size_t(id) >> 6;
	if (word >= bits.size())
		return 0;

	const auto mask = std::uint64_t(1) << (id & 63);
	if (!(bits[word] & mask))
		return 0;

	bits[word] &= ~mask;
	--live_count;
	stale_ids.insert(id);
	version = next_version();

	return 1;
}

void midi_editor::note_selection::clear()
{
	if (bits.empty() && ids.empty() && stale_ids.empty() && live_count == 0)
		return;
	bits.clear();
	ids.clear();
	stale_ids.clear();
	live_count = 0;
	version = next_version();
}

void midi_editor::note_selection::compact()
{
	if (ids.size() <= live_count * 2 + 64)
		return;

	ids.erase(std::remove_if(ids.begin(), ids.end(),
		[&](std::size_t id) { return !contains(id); }), ids.end());

	stale_ids.clear();
}

void midi_editor::note_selection::swap(note_selection& other)
{
	bits.swap(other.bits);
	ids.swap(other.ids);
	stale_ids.swap(other.stale_ids);
	std::swap(live_count, other.live_count);
	std::swap(version, other.version);
}

midi_editor::filter_func_t midi_editor::make_deletion_filter(const std::vector<piano_note>& notes_to_remove)
{
	return [notes_to_remove](
		const single_midi_processor_2::data_iterator& begin,
		const single_midi_processor_2::data_iterator& end,
		const single_midi_processor_2::data_iterator& cur,
		single_midi_processor_2::single_track_data& std_ref) -> bool
	{
		const auto& tick = single_midi_processor_2::get_value<single_midi_processor_2::stored_tick_type>(cur,
			single_midi_processor_2::tick_position);
		const auto& type = single_midi_processor_2::get_value<base_type>(cur,
			single_midi_processor_2::event_type);

		if ((type & 0xF0) == 0x90 || (type & 0xF0) == 0x80)
		{
			const auto& key = single_midi_processor_2::get_value<base_type>(cur,
				single_midi_processor_2::event_param1);
			const auto& channel = type & 0x0F;

			for (const auto& note : notes_to_remove)
			{
				if (note.key == key && note.channel == channel &&
					tick >= note.start_tick && tick <= note.end_tick)
				{
					// Disable this event
					auto& ref_tick = single_midi_processor_2::get_value<single_midi_processor_2::stored_tick_type>(
						begin, single_midi_processor_2::get_value<single_midi_processor_2::stored_ref_type>(cur,
							single_midi_processor_2::event_param3));
					ref_tick = single_midi_processor_2::disable_tick;
					return false;
				}
			}
		}
		return true;
	};
}

midi_editor::filter_func_t midi_editor::make_velocity_filter(const std::vector<piano_note>& velocity_changes)
{
	return [velocity_changes](
		const single_midi_processor_2::data_iterator& begin,
		const single_midi_processor_2::data_iterator& end,
		const single_midi_processor_2::data_iterator& cur,
		single_midi_processor_2::single_track_data& std_ref) -> bool
	{
		const auto& tick = single_midi_processor_2::get_value<single_midi_processor_2::stored_tick_type>(cur,
			single_midi_processor_2::tick_position);
		const auto& type = single_midi_processor_2::get_value<base_type>(cur,
			single_midi_processor_2::event_type);

		if ((type & 0xF0) == 0x90)
		{
			const auto& key = single_midi_processor_2::get_value<base_type>(cur,
				single_midi_processor_2::event_param1);
			const auto& channel = type & 0x0F;

			for (const auto& note : velocity_changes)
			{
				if (note.key == key && note.channel == channel &&
					tick >= note.start_tick && tick <= note.end_tick)
				{
					auto& vel = single_midi_processor_2::get_value<base_type>(cur,
						single_midi_processor_2::event_param2);
					vel = note.velocity;
					break;
				}
			}
		}
		return true;
	};
}

void midi_editor::reset_view_to_content()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	view_start_tick = 0;
	view_duration_ticks = tick_type(ppqn) * 4 * 4;

	return;

	const auto total = get_total_ticks();
	view_duration_ticks = total ? total : tick_type(ppqn) * 4;

	if (base_notes().empty())
	{
		view_key_low = 24;
		view_key_high = 108;
		return;
	}

	std::uint8_t min_key = 127, max_key = 0;
	for (const auto& note : base_notes())
	{
		min_key = std::min(min_key, note.key);
		max_key = std::max(max_key, note.key);
	}

	view_key_low = min_key > 2 ? min_key - 2 : 0;
	view_key_high = max_key < 125 ? max_key + 2 : 127;

	// Keep a sensible minimum of visible lanes so short files don't look stretched
	if (view_key_high - view_key_low < 24)
	{
		int mid = (int(view_key_low) + int(view_key_high)) / 2;
		int low = std::max(0, mid - 12);
		view_key_low = std::uint8_t(low);
		view_key_high = std::uint8_t(std::min(127, low + 24));
	}
}

std::vector<midi_editor::piano_note> midi_editor::get_notes_in_range(
	tick_type start_tick, tick_type end_tick,
	std::uint8_t key_low, std::uint8_t key_high,
	std::uint16_t track_filter) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::vector<piano_note> result;
	for_each_base_note_intersecting(start_tick, end_tick,
		[&](const piano_note& note)
	{
		if (note.key >= key_low && note.key <= key_high)
			result.push_back(note);
	}, track_filter);

	if (!edited_notes.empty())
	{
		std::vector<piano_note> edits;
		for_each_edited_note_intersecting(start_tick, end_tick,
			[&](const piano_note& note)
		{
			if (note.key >= key_low && note.key <= key_high)
				edits.push_back(note);
		}, track_filter);
		append_sorted_edits(result, edits,
			[](const piano_note& a, const piano_note& b) { return a < b; });
	}
	return result;
}

void midi_editor::get_display_notes(std::vector<display_note>& result,
	tick_type start_tick, tick_type end_tick,
	std::uint8_t key_low, std::uint8_t key_high,
	std::uint16_t track_filter) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	result.clear();
	for_each_base_note_intersecting(start_tick, end_tick, [&](const piano_note& note)
	{
		if (note.key >= key_low && note.key <= key_high)
			result.push_back({note, selected_notes.contains(note.id)});
	}, track_filter);
	if (edited_notes.empty())
		return;

	std::vector<display_note> edits;
	for_each_edited_note_intersecting(start_tick, end_tick, [&](const piano_note& note)
	{
		if (note.key >= key_low && note.key <= key_high)
			edits.push_back({note, selected_notes.contains(note.id)});
	}, track_filter);
	append_sorted_edits(result, edits,
		[](const display_note& a, const display_note& b) { return a.note < b.note; });
}

std::uint64_t midi_editor::get_note_generation() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return note_generation;
}

void midi_editor::collect_tracks_in_range(std::vector<std::uint8_t>& flags, tick_type start_tick, tick_type end_tick,
	std::uint8_t key_low, std::uint8_t key_high) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	ensure_note_order();
	flags.assign(tracks.empty() ? 0 : std::size_t(tracks.rbegin()->first) + 1, 0);
	const auto& notes = base_notes();
	const auto mark = [&](std::uint16_t track)
	{
		if (track >= flags.size())
			flags.resize(std::size_t(track) + 1, 0);
		flags[track] = 1;
	};
	const bool has_suppressed = !suppressed_base_note_ids.empty();
	const auto is_suppressed = [&](note_id_type id)
	{
		return has_suppressed && suppressed_base_note_ids.find(id) != suppressed_base_note_ids.end();
	};

	// One binary search per track for notes starting inside the view; the
	// first matching note settles the track, so dense views stay cheap.
	for (const auto& [track, indices] : base_indices_by_track)
	{
		if (track < flags.size() && flags[track])
			continue;
		auto it = std::lower_bound(indices.begin(), indices.end(), start_tick,
			[&](std::uint32_t index, tick_type value) { return notes[index].start_tick < value; });
		for (; it != indices.end(); ++it)
		{
			const auto& note = notes[*it];
			if (note.start_tick >= end_tick)
				break;
			if (note.key < key_low || note.key > key_high || is_suppressed(note.id))
				continue;
			mark(track);
			break;
		}
	}

	// Notes held from before the view start.
	const auto range_start = std::size_t(std::lower_bound(notes.begin(), notes.end(), start_tick,
		[](const piano_note& note, tick_type value) { return note.start_tick < value; }) - notes.begin());
	const auto block_size = loaded_note_data::block_size;
	const auto& block_max_end = notes_storage->block_max_end;
	for (std::size_t block = 0; block * block_size < range_start; ++block)
	{
		if (block >= block_max_end.size() || block_max_end[block] <= start_tick)
			continue;
		const auto begin = block * block_size;
		const auto finish = std::min(range_start, begin + block_size);
		for (auto i = begin; i < finish; ++i)
		{
			const auto& note = notes[i];
			if (note.end_tick > start_tick && note.key >= key_low && note.key <= key_high &&
				!is_suppressed(note.id))
				mark(note.track_index);
		}
	}

	for (const auto& [_, note] : edited_notes)
	{
		if (note.start_tick < end_tick && note.end_tick > start_tick &&
			note.key >= key_low && note.key <= key_high)
			mark(note.track_index);
	}
}

std::vector<midi_editor::piano_note> midi_editor::get_notes_at_tick(tick_type tick) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::vector<piano_note> result;
	for_each_base_note_intersecting(tick, tick + 1,
		[&](const piano_note& note)
	{
		result.push_back(note);
	});
	if (!edited_notes.empty())
	{
		std::vector<piano_note> edits;
		for_each_edited_note_intersecting(tick, tick + 1,
			[&](const piano_note& note)
		{
			edits.push_back(note);
		});
		append_sorted_edits(result, edits,
			[](const piano_note& a, const piano_note& b) { return a < b; });
	}
	return result;
}

std::vector<midi_editor::piano_note> midi_editor::get_notes_on_key(std::uint8_t key) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::vector<piano_note> result;
	for_each_logical_note([&](const piano_note& note)
	{
		if (note.key == key)
			result.push_back(note);
	});
	std::sort(result.begin(), result.end());
	return result;
}

midi_editor::note_iterator midi_editor::begin_notes() const
{
	return note_iterator(base_notes().begin(), base_notes().end(), view_start_tick,
		view_start_tick + view_duration_ticks);
}

midi_editor::note_iterator midi_editor::end_notes() const
{
	return note_iterator(base_notes().end(), base_notes().end(), view_start_tick,
		view_start_tick + view_duration_ticks);
}

void midi_editor::undo()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (undo_stack.empty())
		return;

	auto op = std::move(undo_stack.back());
	undo_stack.pop_back();
	op->undo(*this);
	redo_stack.push_back(std::move(op));
	prune_selection();
}

void midi_editor::redo()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (redo_stack.empty())
		return;

	auto op = std::move(redo_stack.back());
	redo_stack.pop_back();
	op->redo(*this);
	undo_stack.push_back(std::move(op));
	prune_selection();
}

bool midi_editor::can_undo() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return !undo_stack.empty();
}

bool midi_editor::can_redo() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return !redo_stack.empty();
}

void midi_editor::clear_undo_history()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	undo_stack.clear();
	redo_stack.clear();
	tool_preview.reset();
	tool_preview_session = false;
}

midi_editor::history_stats midi_editor::get_history_stats() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return {edited_notes.size(), suppressed_base_note_ids.size(), undo_stack.size(), redo_stack.size()};
}

midi_editor::compaction_result midi_editor::compact_history()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	// A tool preview lives outside the undo stacks; revert it first so the
	// folded score matches the last committed edit.
	if (tool_preview)
		tool_preview->undo(*this);
	tool_preview.reset();
	if (tool_preview_session)
	{
		is_dirty = tool_preview_was_dirty;
		selected_notes = tool_preview_original_selection;
	}
	tool_preview_session = false;

	compaction_result result;
	result.discarded_undo_steps = undo_stack.size();
	result.discarded_redo_steps = redo_stack.size();
	undo_stack.clear();
	redo_stack.clear();

	if (edited_notes.empty() && suppressed_base_note_ids.empty())
		return result;

	ensure_note_order();
	const auto& base = base_notes();
	std::vector<piano_note> edits;
	edits.reserve(edited_notes.size());
	for (const auto& [_, note] : edited_notes)
		edits.push_back(note);
	std::sort(edits.begin(), edits.end());
	result.merged_notes = edits.size();

	// Base and overlay are each sorted, so a linear merge replaces the
	// O(N log N) sort of the whole score. Suppressed base ids are skipped.
	auto compacted = std::make_shared<loaded_note_data>();
	compacted->notes.reserve(std::max(logical_note_count, edits.size()));
	const bool has_suppressed = !suppressed_base_note_ids.empty();
	std::size_t base_index = 0, edit_index = 0;
	while (base_index < base.size() || edit_index < edits.size())
	{
		if (has_suppressed)
			while (base_index < base.size() &&
				suppressed_base_note_ids.find(base[base_index].id) != suppressed_base_note_ids.end())
				++base_index;

		if (edit_index >= edits.size() ||
			(base_index < base.size() && base[base_index] < edits[edit_index]))
			compacted->notes.push_back(base[base_index++]);
		else
			compacted->notes.push_back(edits[edit_index++]);
	}

	notes_storage = std::move(compacted);
	std::unordered_map<note_id_type, piano_note>().swap(edited_notes);
	std::unordered_set<note_id_type>().swap(suppressed_base_note_ids);
	base_indices_by_track.clear();
	logical_note_count = notes_storage->notes.size();
	notes_order_dirty = true;
	rebuild_base_note_index();
	ensure_note_order();
	++note_generation;
	return result;
}

void midi_editor::push_undo(std::unique_ptr<edit_operation> op)
{
	if (undo_stack.size() >= max_undo_depth)
		undo_stack.erase(undo_stack.begin());
	undo_stack.push_back(std::move(op));
	redo_stack.clear();
}

void midi_editor::rebuild_base_note_index() const
{
	base_note_index_by_id.assign(std::size_t(next_note_id), invalid_note_index);
	for (std::size_t index = 0; index < base_notes().size(); ++index)
	{
		const auto id = base_notes()[index].id;
		if (id >= base_note_index_by_id.size())
			base_note_index_by_id.resize(std::size_t(id) + 1, invalid_note_index);
		base_note_index_by_id[id] = static_cast<note_id_type>(index);
	}
}

const midi_editor::piano_note* midi_editor::find_base_note_by_id(note_id_type id)
{
	if (id >= base_note_index_by_id.size())
		return nullptr;
	const auto index = base_note_index_by_id[id];
	if (index == invalid_note_index || index >= base_notes().size() || base_notes()[index].id != id)
		return nullptr;
	return &base_notes()[index];
}

const midi_editor::piano_note* midi_editor::find_base_note_by_id(note_id_type id) const
{
	return const_cast<midi_editor*>(this)->find_base_note_by_id(id);
}

const midi_editor::piano_note* midi_editor::find_note_by_id(note_id_type id)
{
	if (!edited_notes.empty())
		if (auto changed = edited_notes.find(id); changed != edited_notes.end())
			return &changed->second;
	if (!suppressed_base_note_ids.empty() && suppressed_base_note_ids.count(id))
		return nullptr;
	return find_base_note_by_id(id);
}

const midi_editor::piano_note* midi_editor::find_note_by_id(note_id_type id) const
{
	return const_cast<midi_editor*>(this)->find_note_by_id(id);
}

void midi_editor::update_cached_bounds(const piano_note& note)
{
	cached_max_end_tick = std::max(cached_max_end_tick, note.end_tick);
}

void midi_editor::release_empty_overlays()
{
	if (edited_notes.empty() && edited_notes.bucket_count() > 64)
		std::unordered_map<note_id_type, piano_note>().swap(edited_notes);
	if (suppressed_base_note_ids.empty() && suppressed_base_note_ids.bucket_count() > 64)
		std::unordered_set<note_id_type>().swap(suppressed_base_note_ids);
}

void midi_editor::replace_note(piano_note value)
{
	++note_generation;
	const auto id = value.id;
	if (auto* base = find_base_note_by_id(id))
	{
		if (*base == value)
		{
			edited_notes.erase(id);
			if (!suppressed_base_note_ids.empty())
				suppressed_base_note_ids.erase(id);
			update_cached_bounds(value);
			release_empty_overlays();
			return;
		}
		suppressed_base_note_ids.insert(id);
	}
	edited_notes[id] = value;
	update_cached_bounds(value);
}

void midi_editor::add_note(piano_note value)
{
	if (find_note_by_id(value.id))
	{
		replace_note(std::move(value));
		return;
	}
	++logical_note_count;
	replace_note(std::move(value));
}

bool midi_editor::remove_note_by_id(note_id_type id)
{
	if (!find_note_by_id(id))
		return false;
	++note_generation;
	edited_notes.erase(id);
	if (find_base_note_by_id(id))
		suppressed_base_note_ids.insert(id);
	else if (!suppressed_base_note_ids.empty())
		suppressed_base_note_ids.erase(id);
	release_empty_overlays();
	--logical_note_count;
	return true;
}

std::vector<midi_editor::piano_note> midi_editor::materialize_logical_notes() const
{
	std::vector<piano_note> result;
	result.reserve(logical_note_count);
	for_each_logical_note([&](const piano_note& note) { result.push_back(note); });
	std::sort(result.begin(), result.end());
	return result;
}

std::vector<midi_editor::note_id_type> midi_editor::selected_ids_vector() const
{
	std::vector<note_id_type> result;

	result.reserve(selected_notes.size());
	for (const auto id : selected_notes)
		result.push_back(id);

	return result;
}

void midi_editor::prune_selection(std::uint16_t track)
{
	if (selected_notes.empty())
		return;

	// Compact in place. A cross-track selection can include millions of IDs.
	auto& selection = selected_notes;
	std::erase_if(selection.ids, [&](note_id_type id)
	{
		if (!selection.contains(id))
			return true;
		const auto* n = find_note_by_id(id);
		if (n && (track == all_tracks || n->track_index == track))
			return false;
		selection.bits[id >> 6] &= ~(std::uint64_t(1) << (id & 63));
		return true;
	});
	selection.stale_ids.clear();
	if (selection.live_count != selection.ids.size())
	{
		selection.live_count = selection.ids.size();
		selection.version = note_selection::next_version();
	}
}

void midi_editor::mark_dirty()
{
	is_dirty = true;
}

void midi_editor::ensure_note_order() const
{
	if (!notes_order_dirty)
		return;

	// Edits leave the vector nearly sorted; the is_sorted fast path makes
	// the common "only velocities changed via undo" case O(N)
	if (!std::is_sorted(base_notes().begin(), base_notes().end()))
	{
		std::sort(base_notes().begin(), base_notes().end());
		rebuild_base_note_index();
	}

	cached_max_end_tick = 0;
	const auto blocks = (base_notes().size() + loaded_note_data::block_size - 1) / loaded_note_data::block_size;
	notes_storage->block_max_end.assign(blocks, 0);
	base_indices_by_track.clear();
	base_indices_by_track.reserve(tracks.size() + 1);

	for (std::size_t i = 0; i < base_notes().size(); ++i)
	{
		const auto& note = base_notes()[i];
		cached_max_end_tick = std::max(cached_max_end_tick, note.end_tick);
		auto& block_end = notes_storage->block_max_end[i / loaded_note_data::block_size];
		block_end = std::max(block_end, note.end_tick);
		base_indices_by_track[note.track_index].push_back(static_cast<std::uint32_t>(i));
	}

	notes_order_dirty = false;
}

std::size_t midi_editor::select_rect(tick_type begin, tick_type end,
	std::uint8_t key_begin, std::uint8_t key_end,
	std::uint16_t track_filter,
	select_mode mode)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (mode == select_mode::replace)
		selected_notes.clear();

	for_each_note_intersecting(begin, end, [&](const piano_note& note)
	{
		if (note.key < key_begin || note.key > key_end)
			return;

		if (mode == select_mode::remove)
			selected_notes.erase(note.id);
		else
			selected_notes.insert(note.id);
	}, track_filter);
	selected_notes.compact();
	return selected_notes.size();
}

std::size_t midi_editor::select_channel(std::uint8_t channel,
	std::uint16_t track_filter,
	select_mode mode)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (mode == select_mode::replace)
		selected_notes.clear();
	channel &= 0x0F;

	for_each_logical_note([&](const piano_note& note)
	{
		if (note.channel != channel ||
			(track_filter != all_tracks && note.track_index != track_filter))
			return;
		if (mode == select_mode::remove)
			selected_notes.erase(note.id);
		else
			selected_notes.insert(note.id);
	});
	selected_notes.compact();
	return selected_notes.size();
}

void midi_editor::select_note(note_id_type id, select_mode mode)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (mode == select_mode::replace)
		selected_notes.clear();
	if (mode == select_mode::remove)
		selected_notes.erase(id);
	else
		selected_notes.insert(id);
}

void midi_editor::set_selected_ids(std::set<note_id_type> ids)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	selected_notes.clear();
	for (const auto id : ids)
		selected_notes.insert(id);
}

std::set<midi_editor::note_id_type> midi_editor::get_selected_ids() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	const auto ids = selected_ids_vector();
	return std::set<note_id_type>(ids.begin(), ids.end());
}

std::set<midi_editor::note_id_type> midi_editor::get_selected_ids_in_range(tick_type begin, tick_type end,
	std::uint8_t key_low, std::uint8_t key_high) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::set<note_id_type> result;
	for_each_note_intersecting(begin, end, [&](const piano_note& note)
	{
		if (note.key >= key_low && note.key <= key_high && selected_notes.count(note.id))
			result.insert(note.id);
	});
	return result;
}

std::vector<midi_editor::piano_note> midi_editor::get_selected_notes() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::vector<piano_note> result;

	result.reserve(selected_notes.size());
	for (const auto id : selected_notes)
	{
		if (const auto* note = find_note_by_id(id))
			result.push_back(*note);
	}

	std::sort(result.begin(), result.end());

	return result;
}

bool midi_editor::has_selection() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return !selected_notes.empty();
}

std::size_t midi_editor::selection_count() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return selected_notes.size();
}

std::uint64_t midi_editor::get_selection_version() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return selected_notes.version;
}

bool midi_editor::is_note_selected(note_id_type id) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return selected_notes.count(id) != 0;
}

bool midi_editor::get_selection_bounds(tick_type& begin, tick_type& end,
	std::uint8_t& key_low, std::uint8_t& key_high) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	bool any = false;
	for (const auto id : selected_notes)
	{
		const auto* note = find_note_by_id(id);
		if (!note)
			continue;
		if (!any)
		{
			begin = note->start_tick;
			end = note->end_tick;
			key_low = key_high = note->key;
			any = true;
		}
		else
		{
			begin = std::min(begin, note->start_tick);
			end = std::max(end, note->end_tick);
			key_low = std::min(key_low, note->key);
			key_high = std::max(key_high, note->key);
		}
	}

	return any;
}

void midi_editor::set_active_track(std::uint16_t track, bool keep_selection)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	active_track = track;
	if (!keep_selection)
		selected_notes.clear();
}

std::uint16_t midi_editor::get_active_track() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return active_track;
}

std::string midi_editor::get_track_label(std::uint16_t track) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::string label = "Track " + std::to_string(track);

	auto it = tracks.find(track);
	if (it != tracks.end() && !it->second.name.empty())
		label += " (" + it->second.name + ")";

	return label;
}

std::uint16_t midi_editor::get_track_count() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return std::uint16_t(tracks.size());
}

std::uint8_t midi_editor::get_track_primary_channel(std::uint16_t track) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	auto it = tracks.find(track);
	if (it != tracks.end() && it->second.channel != 0xFF)
		return it->second.channel;

	return 0;
}

std::uint8_t midi_editor::get_active_track_channel() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	return get_track_primary_channel(active_track);
}

void midi_editor::clear_selection()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	selected_notes.clear();
}

void midi_editor::keep_active_track_selection()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	prune_selection(active_track);
}

void midi_editor::set_view_range(tick_type start, tick_type duration)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	view_start_tick = start;
	view_duration_ticks = std::max<tick_type>(duration, min_view_duration);
}

void midi_editor::set_view_keys(std::uint8_t low, std::uint8_t high)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	view_key_low = std::min(low, high);
	view_key_high = std::max(low, high);
}

void midi_editor::zoom_in(float factor)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	zoom_level *= factor;
	set_zoomed_duration(tick_type(view_duration_ticks / factor));
}

void midi_editor::zoom_out(float factor)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	zoom_level /= factor;
	set_zoomed_duration(tick_type(view_duration_ticks * factor));
}

void midi_editor::scroll_left(tick_type amount)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (view_start_tick >= amount)
		view_start_tick -= amount;
	else
		view_start_tick = 0;
}

void midi_editor::scroll_right(tick_type amount)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	view_start_tick += amount;
}

void midi_editor::set_zoomed_duration(tick_type new_duration)
{
	const auto max_duration = std::max({get_total_ticks(), tick_type(ppqn) * 4, min_view_duration}) * 2;
	new_duration = std::clamp(new_duration, min_view_duration, max_duration);

	const auto center = view_start_tick + view_duration_ticks / 2;
	view_duration_ticks = new_duration;
	view_start_tick = center > new_duration / 2 ? center - new_duration / 2 : 0;
}

void midi_editor::mark_saved()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	is_dirty = false;
}

std::vector<midi_editor::piano_note> midi_editor::get_all_notes() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return materialize_logical_notes();
}

size_t midi_editor::get_note_count() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return logical_note_count;
}

midi_editor::tick_type midi_editor::get_total_ticks() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	ensure_note_order();
	// replace_note() feeds edited/inserted ends into cached_max_end_tick, and
	// ensure_note_order() recomputes the base maximum. Keeping the running
	// bound avoids scanning a large edit overlay on every frame's scrollbar.
	return cached_max_end_tick;
}
