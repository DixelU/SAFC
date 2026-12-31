#define NOMINMAX
#include <Windows.h>

#include "midi_editor_internal.h"

#include <algorithm>
#include <cmath>

void midi_editor::insert_note_op::execute(midi_editor& editor)
{
	editor.add_note(note);
	editor.mark_dirty_keep_order();
}

void midi_editor::insert_note_op::undo(midi_editor& editor)
{
	editor.remove_note_by_id(note.id);
	editor.mark_dirty_keep_order();
}

void midi_editor::delete_notes_op::execute(midi_editor& editor)
{
	removed_notes.clear();
	removed_notes.reserve(ids.size());

	for (const auto id : ids)
	{
		if (const auto* note = editor.find_note_by_id(id))
		{
			removed_notes.push_back(*note);
			editor.remove_note_by_id(id);
		}
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::delete_notes_op::undo(midi_editor& editor)
{
	for (const auto& note : removed_notes)
		editor.add_note(note);

	editor.mark_dirty_keep_order();
}

void midi_editor::move_notes_op::execute(midi_editor& editor)
{
	before.clear();
	before.reserve(ids.size());
	for (const auto id : ids)
	{
		const auto* current = editor.find_note_by_id(id);
		if (!current)
			continue;

		auto note = *current;

		before.emplace_back(note.id, note);

		if (delta_ticks != 0)
		{
			auto new_start = sgtick_type(note.start_tick) + delta_ticks;
			auto new_end = sgtick_type(note.end_tick) + delta_ticks;
			if (new_start >= 0 && new_end >= 0)
			{
				note.start_tick = tick_type(new_start);
				note.end_tick = tick_type(new_end);
			}
		}

		if (delta_keys != 0)
		{
			int new_key = int(note.key) + delta_keys;
			if (new_key >= 0 && new_key <= 127)
				note.key = base_type(new_key);
		}
		editor.replace_note(std::move(note));
	}
	editor.mark_dirty_keep_order();
}

void midi_editor::move_notes_op::undo(midi_editor& editor)
{
	for (auto& [id, prior] : before)
	{
		if (editor.find_note_by_id(id))
			editor.replace_note(prior);
	}

	editor.mark_dirty_keep_order();
}

std::string midi_editor::move_notes_op::description() const
{
	return "Move Notes (" + std::to_string(delta_ticks) + " ticks, " +
		std::to_string(delta_keys) + " semitones)";
}

void midi_editor::resize_note_op::execute(midi_editor& editor)
{
	applied = false;
	if (const auto* current = editor.find_note_by_id(target_id))
	{
		auto note = *current;
		old_length = note.length();
		note.end_tick = note.start_tick + new_length;
		editor.replace_note(std::move(note));
		applied = true;
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::resize_note_op::undo(midi_editor& editor)
{
	if (!applied)
		return;

	if (const auto* current = editor.find_note_by_id(target_id))
	{
		auto note = *current;
		note.end_tick = note.start_tick + old_length;
		editor.replace_note(std::move(note));
	}
	editor.mark_dirty_keep_order();
}

void midi_editor::resize_notes_op::execute(midi_editor& editor)
{
	before.clear();
	before.reserve(ids.size());

	for (const auto id : ids)
	{
		const auto* current = editor.find_note_by_id(id);
		if (!current)
			continue;

		auto note = *current;

		before.emplace_back(note.id, note.end_tick);
		const auto new_length = std::max<sgtick_type>(1,
			sgtick_type(note.length()) + delta_length);
		note.end_tick = note.start_tick + tick_type(new_length);
		editor.replace_note(std::move(note));
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::resize_notes_op::undo(midi_editor& editor)
{
	for (auto& [id, prior_end] : before)
	{
		if (const auto* current = editor.find_note_by_id(id))
		{
			auto note = *current;
			note.end_tick = prior_end;
			editor.replace_note(std::move(note));
		}
	}

	editor.mark_dirty_keep_order();
}

std::string midi_editor::resize_notes_op::description() const
{
	return "Resize Notes (" + std::to_string(delta_length) + " ticks)";
}

void midi_editor::stretch_notes_op::execute(midi_editor& editor)
{
	before.clear();
	before.reserve(ids.size());

	for (const auto id : ids)
	{
		const auto* current = editor.find_note_by_id(id);
		if (!current)
			continue;

		auto note = *current;

		before.emplace_back(note.id, note);

		auto new_start = std::llround(double(pivot) +
			(double(note.start_tick) - double(pivot)) * factor);
		auto new_end = std::llround(double(pivot) +
			(double(note.end_tick) - double(pivot)) * factor);
		if (new_start < 0)
			new_start = 0;
		if (new_end <= new_start)
			new_end = new_start + 1;

		note.start_tick = tick_type(new_start);
		note.end_tick = tick_type(new_end);
		editor.replace_note(std::move(note));
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::stretch_notes_op::undo(midi_editor& editor)
{
	for (auto& [id, prior] : before)
	{
		if (editor.find_note_by_id(id))
			editor.replace_note(prior);
	}

	editor.mark_dirty_keep_order();
}

std::string midi_editor::stretch_notes_op::description() const
{
	return "Scale Notes (" + std::to_string(int(std::lround(factor * 100.0))) + "%)";
}

void midi_editor::velocity_change_op::execute(midi_editor& editor)
{
	changes.clear();
	changes.reserve(ids.size());
	for (const auto id : ids)
	{
		if (auto* note = editor.find_note_by_id(id))
		{
			changes.emplace_back(note->id, note->velocity);
			auto updated = *note;
			updated.velocity = new_velocity;
			editor.replace_note(updated);
		}
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::velocity_change_op::undo(midi_editor& editor)
{
	for (const auto& [id, old_vel] : changes)
	{
		if (auto* note = editor.find_note_by_id(id))
		{
			auto updated = *note;
			updated.velocity = old_vel;
			editor.replace_note(updated);
		}
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::channel_change_op::execute(midi_editor& editor)
{
	changes.clear();
	changes.reserve(ids.size());

	for (const auto id : ids)
	{
		auto* note = editor.find_note_by_id(id);
		if (!note)
			continue;

		changes.emplace_back(note->id, note->channel);
		auto updated = *note;
		updated.channel = new_channel;
		editor.replace_note(updated);
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::channel_change_op::undo(midi_editor& editor)
{
	for (auto& [id, old_channel] : changes)
	{
		if (auto* note = editor.find_note_by_id(id))
		{
			auto updated = *note;
			updated.channel = old_channel;
			editor.replace_note(updated);
		}
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::velocity_adjust_op::execute(midi_editor& editor)
{
	changes.clear();
	changes.reserve(ids.size());

	for (const auto id : ids)
	{
		if (auto* note = editor.find_note_by_id(id))
		{
			changes.emplace_back(note->id, note->velocity);
			auto updated = *note;
			updated.velocity = std::uint8_t(std::clamp(int(note->velocity) + delta, 1, 127));
			editor.replace_note(updated);
		}
	}

	editor.mark_dirty_keep_order();
}

void midi_editor::velocity_adjust_op::undo(midi_editor& editor)
{
	for (auto& [id, old_vel] : changes)
	{
		if (auto* note = editor.find_note_by_id(id))
		{
			auto updated = *note;
			updated.velocity = old_vel;
			editor.replace_note(updated);
		}
	}

	editor.mark_dirty_keep_order();
}

std::string midi_editor::velocity_adjust_op::description() const
{
	return "Adjust Velocity (" + std::to_string(delta) + ")";
}

void midi_editor::delete_single_note_op::execute(midi_editor& editor)
{
	editor.remove_note_by_id(target.id);
	editor.mark_dirty_keep_order();
}

void midi_editor::delete_single_note_op::undo(midi_editor& editor)
{
	editor.add_note(target);
	editor.mark_dirty_keep_order();
}

void midi_editor::insert_notes_op::execute(midi_editor& editor)
{
	for (const auto& note : inserted)
		editor.add_note(note);
	editor.mark_dirty_keep_order();
}

void midi_editor::insert_notes_op::undo(midi_editor& editor)
{
	for (const auto& note : inserted)
		editor.remove_note_by_id(note.id);
	editor.mark_dirty_keep_order();
}

void midi_editor::recorded_velocity_op::apply(midi_editor& editor, bool use_new)
{
	for (const auto& en : entries)
	{
		if (auto* note = editor.find_note_by_id(en.note.id))
		{
			auto updated = *note;
			updated.velocity = use_new ? en.new_velocity : en.old_velocity;
			editor.replace_note(updated);
		}
	}
	editor.mark_dirty_keep_order();
}

void midi_editor::note_tool_op::remove(midi_editor& editor, const std::vector<piano_note>& values)
{
	for (const auto& note : values)
		editor.remove_note_by_id(note.id);
}

void midi_editor::note_tool_op::apply(midi_editor& editor, const std::vector<piano_note>& remove_values,
	const std::vector<piano_note>& add_values)
{
	const bool had_selection = !editor.selected_notes.empty();
	remove(editor, remove_values);
	for (const auto& note : add_values)
		editor.add_note(note);
	if (merge_selection)
	{
		for (const auto& note : remove_values)
			editor.selected_notes.erase(note.id);
		if (had_selection)
			for (const auto& note : add_values)
				editor.selected_notes.insert(note.id);
	}
	else
	{
		editor.selected_notes.clear();
		for (const auto& note : add_values)
			editor.selected_notes.insert(note.id);
	}
	editor.mark_dirty_keep_order();
}

void midi_editor::split_notes_op::apply(midi_editor& editor,
	const std::vector<piano_note>& remove_values,
	const std::vector<piano_note>& add_values,
	const std::vector<note_id_type>& next_selection)
{
	for (const auto& value : remove_values)
	{
		editor.selected_notes.erase(value.id);
		editor.remove_note_by_id(value.id);
	}
	for (const auto& value : add_values)
		editor.add_note(value);
	for (const auto id : next_selection)
		editor.selected_notes.insert(id);

	editor.selected_notes.compact();
	editor.mark_dirty_keep_order();
}

void midi_editor::split_notes_op::execute(midi_editor& editor)
{
	apply(editor, before, after, selected_after);
}

void midi_editor::split_notes_op::undo(midi_editor& editor)
{
	apply(editor, after, before, selected_before);
}

void midi_editor::quantize_op::execute(midi_editor& editor)
{
	changes.clear();
	changes.reserve(ids.size());
	for (const auto id : ids)
	{
		const auto* current = editor.find_note_by_id(id);
		if (!current)
			continue;

		auto note = *current;
		const auto before = note;

		// Quantize start
		auto remainder = note.start_tick % grid_resolution;
		if (remainder < grid_resolution / 2)
			note.start_tick -= remainder;
		else
			note.start_tick += (grid_resolution - remainder);

		// Adjust end to maintain relative length
		auto length_before = before.length();
		// Optionally quantize length too
		auto end_remainder = note.end_tick % grid_resolution;
		if (end_remainder < grid_resolution / 2)
			note.end_tick = note.start_tick + (length_before - end_remainder);
		else
			note.end_tick = note.start_tick + (length_before + (grid_resolution - end_remainder));

		if (!(before == note))
		{
			changes.emplace_back(note.id, before);
			editor.replace_note(std::move(note));
		}
	}
	editor.mark_dirty_keep_order();
}

void midi_editor::quantize_op::undo(midi_editor& editor)
{
	for (auto& [id, prior] : changes)
	{
		if (editor.find_note_by_id(id))
			editor.replace_note(prior);
	}
	editor.mark_dirty_keep_order();
}

midi_editor::note_id_type midi_editor::insert_note(tick_type start, tick_type end, std::uint8_t key,
	std::uint8_t velocity, std::uint8_t channel, std::uint16_t track)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	piano_note note(start, end, key, velocity, channel, track);
	note.id = next_note_id++;
	auto op = std::make_unique<insert_note_op>(note);
	op->execute(*this);
	push_undo(std::move(op));
	return note.id;
}

void midi_editor::insert_note_active_track(
	tick_type start,
	tick_type end,
	std::uint8_t key,
	std::uint8_t velocity)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::uint8_t channel = 0;
	auto it = tracks.find(active_track);
	if (it != tracks.end() && it->second.channel != 0xFF)
		channel = it->second.channel;

	insert_note(start, end, key, velocity, channel, active_track);
}

bool midi_editor::set_note_velocity_transient(const piano_note& ident, std::uint8_t velocity,
	std::uint8_t& old_velocity)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (auto* note = find_note_by_id(ident.id))
	{
		old_velocity = note->velocity;
		auto updated = *note;
		updated.velocity = std::clamp<std::uint8_t>(velocity, 1, 127);
		replace_note(updated);
		mark_dirty_keep_order();
		return true;
	}
	return false;
}

void midi_editor::commit_velocity_gesture(std::vector<recorded_velocity_op::entry>&& entries)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (entries.empty())
		return;
	push_undo(std::make_unique<recorded_velocity_op>(std::move(entries)));
	mark_dirty_keep_order();
}

void midi_editor::adjust_velocity_selected(int delta)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty() || !delta)
		return;

	auto op = std::make_unique<velocity_adjust_op>(selected_ids_vector(), delta);
	op->execute(*this);
	push_undo(std::move(op));
}

bool midi_editor::erase_note_at(tick_type tick, std::uint8_t key,
	std::uint16_t track_filter)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	const piano_note* found = nullptr;
	for_each_note_intersecting(tick, tick + 1,
		[&](const piano_note& note)
	{
		if (note.key == key && (!found || *found < note))
			found = &note;
	}, track_filter);
	if (!found)
		return false;

	const auto id = found->id;
	auto op = std::make_unique<delete_single_note_op>(*found);
	op->execute(*this);
	push_undo(std::move(op));
	selected_notes.erase(id);
	return true;
}

std::size_t midi_editor::erase_notes(std::vector<note_id_type> ids)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (ids.empty())
		return 0;

	std::sort(ids.begin(), ids.end());
	ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
	ids.erase(std::remove_if(ids.begin(), ids.end(),
		[&](note_id_type id) { return find_note_by_id(id) == nullptr; }), ids.end());
	if (ids.empty())
		return 0;

	auto op = std::make_unique<delete_notes_op>(std::move(ids));
	op->execute(*this);

	for (const auto& value : op->removed_notes)
		selected_notes.erase(value.id);
	selected_notes.compact();

	const auto count = op->removed_notes.size();
	push_undo(std::move(op));
	return count;
}

std::size_t midi_editor::split_notes_at(std::vector<std::pair<note_id_type, tick_type>> cuts)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (cuts.empty())
		return 0;

	std::vector<piano_note> before;
	std::vector<piano_note> after;
	std::vector<note_id_type> selected_before;
	std::vector<note_id_type> selected_after;
	std::unordered_set<note_id_type> seen;

	before.reserve(cuts.size());
	after.reserve(cuts.size() * 2);
	selected_before.reserve(cuts.size());
	selected_after.reserve(cuts.size());

	for (const auto& [id, cut] : cuts)
	{
		if (!seen.insert(id).second)
			continue;

		const auto* source_ptr = find_note_by_id(id);
		if (!source_ptr || cut <= source_ptr->start_tick || cut >= source_ptr->end_tick)
			continue;

		const auto source = *source_ptr;
		before.push_back(source);
		if (selected_notes.count(source.id))
			selected_before.push_back(source.id);

		auto left = source;
		left.end_tick = cut;
		auto right = source;
		right.start_tick = cut;
		right.id = next_note_id++;

		after.push_back(left);
		after.push_back(right);
		selected_after.push_back(left.length() <= right.length() ? left.id : right.id);
	}

	if (before.empty())
		return 0;

	const auto count = before.size();
	auto op = std::make_unique<split_notes_op>(std::move(before), std::move(after),
		std::move(selected_before), std::move(selected_after));
	op->execute(*this);
	push_undo(std::move(op));
	return count;
}

bool midi_editor::find_note_at(tick_type tick, std::uint8_t key, piano_note& out,
	tick_type tick_tolerance, std::uint8_t key_tolerance,
	std::uint16_t track_filter) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	bool found = false;
	for_each_note_intersecting(tick, tick + 1,
		[&](const piano_note& note)
	{
		if (note.key == key)
		{
			if (!found || out < note)
			{
				out = note;
				found = true;
			}
		}
	}, track_filter);

	if (found || (!tick_tolerance && !key_tolerance))
		return found;

	const auto lo_tick = tick > tick_tolerance ? tick - tick_tolerance : 0;
	const auto hi_tick = tick + tick_tolerance;

	for_each_note_intersecting(lo_tick, hi_tick + 1,
		[&](const piano_note& note)
	{
		if (std::abs(int(note.key) - int(key)) <= int(key_tolerance))
		{
			if (!found || out < note)
			{
				out = note;
				found = true;
			}
		}
	}, track_filter);

	return found;
}

bool midi_editor::find_note_covering(tick_type tick, tick_type earliest_start, std::uint8_t key,
	piano_note& out, std::uint16_t track_filter) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	// A qualifying note ends after its own start, so scanning from the
	// tick before earliest_start reaches every one of them
	const auto scan_from = std::min(tick, earliest_start > 0 ? earliest_start - 1 : tick_type(0));
	bool found = false;
	for_each_note_intersecting(scan_from, tick + 1,
		[&](const piano_note& note)
	{
		if (note.key != key || note.start_tick > tick)
			return;
		if (note.end_tick <= tick && note.start_tick < earliest_start)
			return;

		if (!found || out < note)
		{
			out = note;
			found = true;
		}
	}, track_filter);

	return found;
}

std::uint16_t midi_editor::next_track_with_notes(int direction) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	std::set<std::uint16_t> populated;
	for_each_logical_note([&](const piano_note& note)
	{
		populated.insert(note.track_index);
	});

	if (populated.empty())
		return active_track;

	if (direction >= 0)
	{
		auto it = populated.upper_bound(active_track);
		if (it == populated.end())
			it = populated.begin();

		return *it;
	}

	auto it = populated.lower_bound(active_track);
	if (it == populated.begin())
		it = populated.end();

	return *(--it);
}

void midi_editor::delete_selected_notes()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty())
		return;

	auto op = std::make_unique<delete_notes_op>(selected_ids_vector());
	op->execute(*this);
	push_undo(std::move(op));
	selected_notes.clear();
}

std::size_t midi_editor::copy_selected_notes()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty())
		return 0;

	std::vector<piano_note> copied;
	copied.reserve(selected_notes.size());
	for (const auto id : selected_notes)
	{
		if (const auto* note = find_note_by_id(id))
			copied.push_back(*note);
	}

	std::sort(copied.begin(), copied.end());

	if (copied.empty())
		return 0;

	clipboard = std::move(copied);
	return clipboard.size();
}

bool midi_editor::has_clipboard() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return !clipboard.empty();
}

std::size_t midi_editor::paste_clipboard(std::optional<tick_type> at)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (clipboard.empty())
		return 0;

	tick_type earliest = clipboard.front().start_tick;
	for (const auto& note : clipboard)
		earliest = (std::min)(earliest, note.start_tick);
	const auto shift = at ? static_cast<sgtick_type>(*at) - static_cast<sgtick_type>(earliest) : 0;

	std::uint8_t channel_override = 0xFF;
	auto it = tracks.find(active_track);
	if (it != tracks.end() && it->second.channel != 0xFF)
		channel_override = it->second.channel;

	auto pasted = clipboard;

	note_selection new_ids;
	for (auto& note : pasted)
	{
		note.id = next_note_id++;
		note.track_index = active_track;
		note.start_tick = static_cast<tick_type>(static_cast<sgtick_type>(note.start_tick) + shift);
		note.end_tick = static_cast<tick_type>(static_cast<sgtick_type>(note.end_tick) + shift);
		if (channel_override != 0xFF)
			note.channel = channel_override;
		new_ids.insert(note.id);
	}

	const auto count = pasted.size();
	auto op = std::make_unique<insert_notes_op>(std::move(pasted));
	op->execute(*this);
	push_undo(std::move(op));

	selected_notes = std::move(new_ids);
	return count;
}

std::size_t midi_editor::duplicate_selected()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	tick_type begin = 0, end = 0;
	std::uint8_t key_low = 0, key_high = 0;
	if (!get_selection_bounds(begin, end, key_low, key_high))
		return 0;
	const auto shift = end - begin;

	std::vector<piano_note> copies;
	note_selection new_ids;
	copies.reserve(selected_notes.size());
	for (const auto id : selected_notes)
	{
		const auto* source = find_note_by_id(id);
		if (!source)
			continue;
		auto copy = *source;
		copy.id = next_note_id++;
		copy.start_tick += shift;
		copy.end_tick += shift;
		new_ids.insert(copy.id);
		copies.push_back(copy);
	}
	if (copies.empty())
		return 0;

	const auto count = copies.size();
	auto op = std::make_unique<insert_notes_op>(std::move(copies));
	op->execute(*this);
	push_undo(std::move(op));

	selected_notes = std::move(new_ids);
	return count;
}

void midi_editor::move_selected_notes(sgtick_type delta_ticks, int delta_keys)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty())
		return;

	auto op = std::make_unique<move_notes_op>(selected_ids_vector(), delta_ticks, delta_keys);
	op->execute(*this);
	push_undo(std::move(op));
	// Ids are stable, so the selection follows the moved notes by itself
}

void midi_editor::resize_note(note_id_type note_id, tick_type new_length)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	auto op = std::make_unique<resize_note_op>(note_id, new_length);
	op->execute(*this);
	push_undo(std::move(op));
}

void midi_editor::resize_notes_by(std::vector<note_id_type> ids, sgtick_type delta_length)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (ids.empty() || !delta_length)
		return;

	auto op = std::make_unique<resize_notes_op>(std::move(ids), delta_length);
	op->execute(*this);
	push_undo(std::move(op));
}

void midi_editor::stretch_selected_notes(double factor, tick_type pivot)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty() || factor <= 0.0 || factor == 1.0)
		return;

	auto op = std::make_unique<stretch_notes_op>(selected_ids_vector(), pivot, factor);
	op->execute(*this);
	push_undo(std::move(op));
}

void midi_editor::change_velocity_selected(std::uint8_t velocity)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty())
		return;

	auto op = std::make_unique<velocity_change_op>(selected_ids_vector(), velocity);
	op->execute(*this);
	push_undo(std::move(op));
}

std::size_t midi_editor::change_channel_selected(std::uint8_t channel)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	channel &= 0x0F;
	std::vector<note_id_type> ids;
	ids.reserve(selected_notes.size());
	for (const auto id : selected_notes)
		if (const auto* note = find_note_by_id(id); note && note->channel != channel)
			ids.push_back(id);
	if (ids.empty())
		return 0;

	const auto count = ids.size();
	auto op = std::make_unique<channel_change_op>(std::move(ids), channel);
	op->execute(*this);
	push_undo(std::move(op));
	return count;
}

void midi_editor::quantize_selected(tick_type grid_resolution)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (selected_notes.empty() || !grid_resolution)
		return;

	auto op = std::make_unique<quantize_op>(selected_ids_vector(), grid_resolution);
	op->execute(*this);
	push_undo(std::move(op));
}
