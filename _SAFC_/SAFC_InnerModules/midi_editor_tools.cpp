#define NOMINMAX
#include <Windows.h>

#include "midi_editor_internal.h"

#include <algorithm>
#include <cmath>

struct midi_editor::meta_change_op : edit_operation
{
	// Keep only the affected event. A raw position preserves the order of
	// simultaneous events, including controllers and SysEx.
	struct entry
	{
		raw_event event;
		std::size_t index;
		std::optional<std::size_t> ordinal;

		std::size_t locate(const std::vector<raw_event>& events, bool inserting);
	};
	std::uint16_t track;
	std::optional<entry> before, after;

	void apply(midi_editor& editor, std::optional<entry>& remove, std::optional<entry>& insert);
	void execute(midi_editor& editor) override { apply(editor, before, after); }
	void undo(midi_editor& editor) override { apply(editor, after, before); }
	std::string description() const override { return "Edit Meta Event"; }
};
/** Replaces a controller range, rather than leaving old points between LFO samples. */
struct midi_editor::raw_control_range_op : edit_operation
{
	std::uint16_t track;
	control_lane lane;
	std::uint8_t channel;
	tick_type begin, end;
	std::vector<raw_event> before;
	std::vector<raw_event> after;

	raw_control_range_op(std::uint16_t tr, control_lane ln, std::uint8_t ch,
		tick_type first, tick_type last,
		std::vector<std::pair<tick_type, std::uint16_t>> points)
		: track(tr), lane(ln), channel(ch), begin(first), end(last)
	{
		for (const auto& [tick, value] : points)
			after.push_back({tick, midi_editor::make_control_event_bytes(lane, channel, value)});
	}

	void remove_range(midi_editor& editor, bool capture)
	{
		auto& events = editor.raw_track_events[track];
		if (capture)
			before.clear();
		events.erase(std::remove_if(events.begin(), events.end(), [&](const raw_event& ev)
		{
			std::uint16_t ignored = 0;
			const bool match = ev.tick >= begin && ev.tick <= end &&
				editor.decode_control_event(ev, lane, channel, ignored);
			if (match && capture)
				before.push_back(ev);
			return match;
		}), events.end());
	}

	void execute(midi_editor& editor) override
	{
		remove_range(editor, true);
		auto& events = editor.raw_track_events[track];
		events.insert(events.end(), after.begin(), after.end());
		editor.sort_raw_track(track);
		editor.mark_dirty_keep_order();
	}

	void undo(midi_editor& editor) override
	{
		remove_range(editor, false);
		auto& events = editor.raw_track_events[track];
		events.insert(events.end(), before.begin(), before.end());
		editor.sort_raw_track(track);
		editor.mark_dirty_keep_order();
	}

	std::string description() const override { return "LFO Controller"; }
};

const char* midi_editor::meta_event::validation_error() const
{
	if (type > 0x7F)
		return "Meta event types range from 00 to 7F.";
	if (data.size() > 0x0FFFFFFF)
		return "The payload exceeds the MIDI length limit.";
	switch (type)
	{
	case 0x00:
		if (data.size() != 2)
			return "Sequence number needs two bytes.";
		break;
	case 0x20:
		if (data.size() != 1 || data[0] > 15)
			return "Channel prefix needs one byte from 00 to 0F.";
		break;
	case 0x21:
		if (data.size() != 1)
			return "MIDI port needs one byte.";
		break;
	case 0x2F:
		return "End of track is written automatically.";
	case 0x51:
		if (data.size() != 3 || !(data[0] || data[1] || data[2]))
			return "Tempo needs three bytes with a nonzero value.";
		break;
	case 0x54:
		if (data.size() != 5)
			return "SMPTE offset needs five bytes.";
		break;
	case 0x58:
		if (data.size() != 4 || !data[0])
			return "Time signature needs four bytes and a positive numerator.";
		break;
	case 0x59:
		if (data.size() != 2 || std::abs(int(std::int8_t(data[0]))) > 7 || data[1] > 1)
			return "Key signature needs -7 to +7 accidentals and mode 00 or 01.";
		break;
	}
	return nullptr;
}

std::vector<midi_editor::meta_event> midi_editor::get_meta_events(std::uint16_t track) const
{
	std::lock_guard lock(editor_mutex);
	std::vector<meta_event> result;
	const auto found = raw_track_events.find(track);
	if (found == raw_track_events.end())
		return result;
	for (const auto& event : found->second)
	{
		if (!is_meta_event(event))
			continue;
		const auto data = meta_payload(event);
		result.push_back({event.tick, event.bytes[1], {data.begin(), data.end()}});
	}
	return result;
}

bool midi_editor::edit_meta_event(
    std::uint16_t track, std::optional<std::size_t> row, const std::optional<meta_event>& replacement)
{
	std::lock_guard lock(editor_mutex);
	if (!tracks.contains(track) || (!row && !replacement) || (replacement && replacement->validation_error()))
		return false;

	auto op = std::make_unique<meta_change_op>();
	op->track = track;
	const auto& events = raw_track_events[track];
	if (row)
	{
		std::size_t number = 0;
		for (std::size_t i = 0; i < events.size(); ++i)
			if (is_meta_event(events[i]) && number++ == *row)
			{
				op->before = {events[i], i};
				break;
			}
		if (!op->before)
			return false;
	}
	if (replacement)
	{
		const auto& [tick, type, data] = *replacement;
		raw_event event{tick, {0xFF, type}};
		single_midi_processor_2::push_vlv(std::uint32_t(data.size()), event.bytes);
		event.bytes.insert(event.bytes.end(), data.begin(), data.end());
		if (pattern_draft && !transferable_event(event))
			return false;
		std::size_t index = events.size();
		if (op->before && op->before->event.tick == tick)
		{
			if (op->before->event.bytes == event.bytes)
				return false;
			index = op->before->index;
		}
		op->after = {std::move(event), index};
	}
	op->execute(*this);
	push_undo(std::move(op));
	return true;
}

std::size_t midi_editor::meta_change_op::entry::locate(const std::vector<raw_event>& events, bool inserting)
{
	const auto first = std::lower_bound(
	    events.begin(), events.end(), event.tick, [](const raw_event& e, tick_type t) { return e.tick < t; });
	const auto last =
	    std::upper_bound(first, events.end(), event.tick, [](tick_type t, const raw_event& e) { return t < e.tick; });

	// Undo in the controller or tempo lane can move its events to the end
	// of the tick. The order within each group of meta events stays stable,
	// even when two markers have identical bytes.
	const auto same_group = [&](const raw_event& e)
	{
		return is_meta_event(e) && is_tempo_event(e) == is_tempo_event(event);
	};
	if (!ordinal)
	{
		index = std::clamp<std::size_t>(index, first - events.begin(), last - events.begin());
		ordinal = std::count_if(first, events.begin() + index, same_group);
		return index;
	}
	auto left = first;
	for (auto n = *ordinal; left != last && n; ++left)
		if (same_group(*left))
			--n;
	const auto right = std::find_if(left, last, same_group);
	if (!inserting)
		return right - events.begin();
	// Reinsert between the original neighbours, as close to the original
	// raw position as possible.
	return std::clamp<std::size_t>(index, left - events.begin(), right - events.begin());
}

void midi_editor::meta_change_op::apply(midi_editor& editor, std::optional<entry>& remove, std::optional<entry>& insert)
{
	auto& events = editor.raw_track_events[track];
	if (remove)
	{
		const auto index = remove->locate(events, false);
		if (index == events.size() || events[index].tick != remove->event.tick ||
		    events[index].bytes != remove->event.bytes)
			return;
		if (insert && insert->event.tick == remove->event.tick)
			insert->index = index;
		events.erase(events.begin() + index);
	}
	if (insert)
		events.insert(events.begin() + insert->locate(events, true), insert->event);
	const auto touched = [&](base_type type)
	{
		return (remove && remove->event.bytes[1] == type) || (insert && insert->event.bytes[1] == type);
	};
	if (touched(0x51))
		editor.rebuild_tempo_events();
	if (touched(0x03))
	{
		auto& name = editor.tracks.at(track).name;
		name.clear();
		for (const auto& event : events)
		{
			if (!is_meta_event(event) || event.bytes[1] != 0x03)
				continue;
			const auto data = meta_payload(event);
			if (!data.empty())
			{
				name.assign(data.begin(), data.end());
				break;
			}
		}
	}
	editor.mark_dirty_keep_order();
}

void midi_editor::set_track_name(std::uint16_t track, const std::string& name)
{
	std::lock_guard lock(editor_mutex);
	if (!tracks.contains(track))
		return;
	std::size_t row = 0;
	tick_type tick = 0;
	std::optional<std::size_t> target;
	for (const auto& event : raw_track_events[track])
	{
		if (!is_meta_event(event))
			continue;
		if (event.bytes[1] == 0x03)
		{
			target = row;
			tick = event.tick;
			break;
		}
		++row;
	}
	edit_meta_event(track, target, meta_event{tick, 0x03, {name.begin(), name.end()}});
}

std::vector<midi_editor::piano_note> midi_editor::get_tool_target_notes() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::vector<piano_note> result;
	if (!selected_notes.empty())
	{
		result.reserve(selected_notes.size());
		for (const auto id : selected_notes)
			if (const auto* note = find_note_by_id(id))
				result.push_back(*note);
	}
	else
	{
		for_each_logical_note([&](const piano_note& note)
		{
			if (note.track_index == active_track)
				result.push_back(note);
		});
	}

	std::sort(result.begin(), result.end());
	return result;
}

void midi_editor::prepare_tool_preview(bool preview)
{
	if (tool_preview)
	{
		tool_preview->undo(*this);
		tool_preview.reset();
		selected_notes = tool_preview_original_selection;
	}
	if (preview && !tool_preview_session)
	{
		tool_preview_session = true;
		tool_preview_was_dirty = is_dirty.load();
		tool_preview_original_selection = selected_notes;
	}
	else if (!preview && tool_preview_session)
	{
		is_dirty = tool_preview_was_dirty;
		tool_preview_session = false;
	}
}

void midi_editor::accept_tool_preview()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (tool_preview)
	{
		push_undo(std::move(tool_preview));
		is_dirty = true;
	}
	else if (tool_preview_session)
		is_dirty = tool_preview_was_dirty;
	tool_preview_session = false;
}

void midi_editor::cancel_tool_preview()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (tool_preview)
		tool_preview->undo(*this);

	tool_preview.reset();
	if (tool_preview_session)
	{
		is_dirty = tool_preview_was_dirty;
		selected_notes = tool_preview_original_selection;
	}
	tool_preview_session = false;
}

void midi_editor::commit_note_tool(std::vector<piano_note> before,
	std::vector<piano_note> after, const std::string& label, bool preview)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (before.empty())
		return;

	auto op = std::make_unique<note_tool_op>(std::move(before), std::move(after), label);
	op->execute(*this);
	if (preview)
		tool_preview = std::move(op);
	else
		push_undo(std::move(op));
}

std::size_t midi_editor::chop_tool(unsigned divisions_per_beat, double time_multiplier,
	double gap_percent, bool absolute_pattern, bool preview)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	prepare_tool_preview(preview);
	auto before = get_tool_target_notes();
	if (before.empty())
		return 0;

	divisions_per_beat = std::clamp(divisions_per_beat, 1u, 64u);
	time_multiplier = std::clamp(time_multiplier, 0.0625, 16.0);
	gap_percent = std::clamp(gap_percent, 0.0, 99.0);
	const tick_type slice = std::max<tick_type>(1,
		tick_type(std::llround(double(ppqn) * time_multiplier / divisions_per_beat)));
	std::vector<piano_note> after;

	for (const auto& source : before)
	{
		tick_type cursor = source.start_tick;
		while (cursor < source.end_tick)
		{
			tick_type boundary = absolute_pattern
				? ((cursor / slice) + 1) * slice
				: source.start_tick + ((cursor - source.start_tick) / slice + 1) * slice;
			const tick_type piece_end = std::min(source.end_tick, boundary);
			piano_note piece = source;
			piece.start_tick = cursor;
			const auto length = std::max<tick_type>(1, piece_end - cursor);
			piece.end_tick = cursor + std::max<tick_type>(1,
				tick_type(std::llround(double(length) * (1.0 - gap_percent / 100.0))));
			piece.end_tick = std::min(piece.end_tick, piece_end);
			piece.id = after.empty() ? source.id : next_note_id++;
			after.push_back(piece);
			cursor = piece_end;
		}
	}

	const auto count = after.size();
	commit_note_tool(std::move(before), std::move(after), "Chopper", preview);
	return count;
}

void midi_editor::flip_tool(bool horizontal, bool preserve_start_times,
	bool vertical, bool preview)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	prepare_tool_preview(preview);
	auto before = get_tool_target_notes();
	if (before.empty() || (!horizontal && !vertical))
		return;

	auto after = before;

	tick_type min_start = before.front().start_tick, max_end = before.front().end_tick;
	tick_type max_start = before.front().start_tick;
	std::uint8_t min_key = before.front().key, max_key = before.front().key;
	for (const auto& note : before)
	{
		min_start = std::min(min_start, note.start_tick);
		max_start = std::max(max_start, note.start_tick);
		max_end = std::max(max_end, note.end_tick);
		min_key = std::min(min_key, note.key);
		max_key = std::max(max_key, note.key);
	}

	for (auto& note : after)
	{
		if (horizontal)
		{
			if (preserve_start_times)
			{
				const auto length = note.length();
				note.start_tick = min_start + (max_start - note.start_tick);
				note.end_tick = note.start_tick + length;
			}
			else
			{
				const auto old_start = note.start_tick;
				note.start_tick = min_start + (max_end - note.end_tick);
				note.end_tick = min_start + (max_end - old_start);
			}
		}
		if (vertical)
			note.key = std::uint8_t(unsigned(min_key) + unsigned(max_key) - note.key);
	}

	commit_note_tool(std::move(before), std::move(after), "Flip Score", preview);
}

std::size_t midi_editor::claw_tool(double period_beats, unsigned trash_every,
	double time_distortion, bool remove_short, bool stretch_to_compensate, bool preview)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	prepare_tool_preview(preview);
	auto before = get_tool_target_notes();
	if (before.empty())
		return 0;

	period_beats = std::clamp(period_beats, 0.0625, 64.0);
	trash_every = std::clamp(trash_every, 2u, 64u);
	time_distortion = std::clamp(time_distortion, 0.0, 1.0);
	const tick_type period = std::max<tick_type>(1,
		tick_type(std::llround(double(ppqn) * period_beats)));
	const tick_type slice = std::max<tick_type>(1, period / trash_every);
	const tick_type origin = std::min_element(before.begin(), before.end(),
		[](const piano_note& a, const piano_note& b) { return a.start_tick < b.start_tick; })->start_tick;
	const tick_type original_end = std::max_element(before.begin(), before.end(),
		[](const piano_note& a, const piano_note& b) { return a.end_tick < b.end_tick; })->end_tick;
	const double exponent = std::pow(2.0, (0.5 - time_distortion) * 3.0);

	auto warp = [&](tick_type tick)
	{
		const tick_type rel = tick - origin;
		const tick_type base = (rel / period) * period;
		const double phase = double(rel % period) / double(period);
		return origin + base + tick_type(std::llround(std::pow(phase, exponent) * period));
	};

	std::vector<piano_note> after;
	for (const auto& source : before)
	{
		tick_type cursor = source.start_tick;
		bool first_piece = true;
		while (cursor < source.end_tick)
		{
			const auto rel = cursor - origin;
			const auto boundary = origin + ((rel / slice) + 1) * slice;
			const auto piece_end = std::min(source.end_tick, boundary);
			const auto slice_index = (rel / slice) % trash_every;
			if (slice_index + 1 != trash_every)
			{
				piano_note piece = source;
				piece.start_tick = warp(cursor);
				piece.end_tick = std::max(piece.start_tick + 1, warp(piece_end));
				piece.id = first_piece ? source.id : next_note_id++;
				if (!remove_short || piece.length() >= std::max<tick_type>(1, ppqn / 64))
				{
					after.push_back(piece);
					first_piece = false;
				}
			}
			cursor = piece_end;
		}
	}

	if (stretch_to_compensate && !after.empty())
	{
		const auto made_end = std::max_element(after.begin(), after.end(),
			[](const piano_note& a, const piano_note& b) { return a.end_tick < b.end_tick; })->end_tick;
		if (made_end > origin && original_end > origin)
		{
			const double scale = double(original_end - origin) / double(made_end - origin);
			for (auto& note : after)
			{
				note.start_tick = origin + tick_type(std::llround(double(note.start_tick - origin) * scale));
				note.end_tick = std::max(note.start_tick + 1,
					origin + tick_type(std::llround(double(note.end_tick - origin) * scale)));
			}
		}
	}
	const auto count = after.size();
	commit_note_tool(std::move(before), std::move(after), "Claw Machine", preview);
	return count;
}

double midi_editor::lfo_sample(lfo_shape shape, double phase_cycles)
{
	phase_cycles -= std::floor(phase_cycles);
	switch (shape)
	{
		case lfo_shape::triangle: return 1.0 - 4.0 * std::abs(phase_cycles - 0.5);
		case lfo_shape::square: return phase_cycles < 0.5 ? 1.0 : -1.0;
		default: return std::sin(phase_cycles * 6.2831853071795864769);
	}
}

std::size_t midi_editor::lfo_velocity_tool(double center, double range, double cycles,
	double phase, lfo_shape shape, bool preview)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	prepare_tool_preview(preview);
	auto before = get_tool_target_notes();
	if (before.empty())
		return 0;

	auto after = before;
	const auto first = std::min_element(before.begin(), before.end(),
		[](const piano_note& a, const piano_note& b) { return a.start_tick < b.start_tick; })->start_tick;
	const auto last = std::max_element(before.begin(), before.end(),
		[](const piano_note& a, const piano_note& b) { return a.end_tick < b.end_tick; })->end_tick;
	const double span = double(std::max<tick_type>(1, last - first));
	for (auto& note : after)
	{
		const double x = double(note.start_tick - first) / span;
		const int value = int(std::lround(center + range * lfo_sample(shape, phase + cycles * x)));
		note.velocity = std::uint8_t(std::clamp(value, 1, 127));
	}

	const auto count = before.size();
	commit_note_tool(std::move(before), std::move(after), "Velocity LFO", preview);
	return count;
}

std::size_t midi_editor::lfo_control_tool(control_lane lane, std::uint8_t channel,
	tick_type begin, tick_type end, tick_type step, double center,
	double range, double cycles, double phase, lfo_shape shape, bool preview)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	prepare_tool_preview(preview);
	if (end <= begin)
		return 0;

	step = std::max<tick_type>(1, step);
	const double span = double(end - begin);
	const int maximum = lane == control_lane::pitch_bend ? 16383 : 127;
	std::vector<std::pair<tick_type, std::uint16_t>> points;
	for (tick_type tick = begin; tick <= end; tick += step)
	{
		const double x = double(tick - begin) / span;
		const int value = int(std::lround(center + range * lfo_sample(shape, phase + cycles * x)));
		points.emplace_back(tick, std::uint16_t(std::clamp(value, 0, maximum)));

		if (end - tick < step)
			break;
	}
	if (points.empty() || points.back().first != end)
	{
		const int value = int(std::lround(center + range * lfo_sample(shape, phase + cycles)));
		points.emplace_back(end, std::uint16_t(std::clamp(value, 0, maximum)));
	}

	auto op = std::make_unique<raw_control_range_op>(active_track, lane,
		std::uint8_t(channel & 0x0F), begin, end, std::move(points));
	const auto count = op->after.size();

	op->execute(*this);
	if (preview)
		tool_preview = std::move(op);
	else
		push_undo(std::move(op));
	return count;
}

std::pair<std::size_t, std::size_t> midi_editor::glue_notes()
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	auto targets = get_tool_target_notes();
	if (targets.size() < 2)
		return {0, 0};

	// Group by voice, then sweep each voice in time order so a chain of
	// overlapping or touching notes collapses into one.
	std::sort(targets.begin(), targets.end(), [](const piano_note& a, const piano_note& b)
	{
		if (a.track_index != b.track_index)
			return a.track_index < b.track_index;
		if (a.channel != b.channel)
			return a.channel < b.channel;
		if (a.key != b.key)
			return a.key < b.key;
		if (a.start_tick != b.start_tick)
			return a.start_tick < b.start_tick;
		if (a.end_tick != b.end_tick)
			return a.end_tick < b.end_tick;
		return a.id < b.id;
	});

	std::vector<piano_note> before, after;
	for (std::size_t i = 0; i < targets.size();)
	{
		piano_note glued = targets[i];
		std::size_t next = i + 1;
		while (next < targets.size() && targets[next].track_index == glued.track_index &&
			targets[next].channel == glued.channel && targets[next].key == glued.key &&
			targets[next].start_tick <= glued.end_tick)
		{
			glued.end_tick = std::max(glued.end_tick, targets[next].end_tick);
			++next;
		}
		if (next - i > 1)
		{
			before.insert(before.end(), targets.begin() + i, targets.begin() + next);
			after.push_back(glued);
		}
		i = next;
	}

	if (before.empty())
		return {0, 0};

	const std::pair<std::size_t, std::size_t> result{before.size(), after.size()};
	auto op = std::make_unique<note_tool_op>(std::move(before), std::move(after), "Glue Notes", true);
	op->execute(*this);
	push_undo(std::move(op));
	return result;
}
