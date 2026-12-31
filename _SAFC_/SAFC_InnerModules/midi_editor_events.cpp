#define NOMINMAX
#include <Windows.h>

#include "midi_editor_internal.h"

#include <algorithm>
#include <cmath>

struct midi_editor::tempo_change_op : edit_operation
{
	tick_type tick;
	std::uint32_t tempo_us;
	std::vector<std::pair<std::uint16_t, raw_event>> previous;

	tempo_change_op(tick_type tk, std::uint32_t us) : tick(tk), tempo_us(us) {}

	void execute(midi_editor& editor) override
	{
		previous = editor.remove_tempo_events_at(tick);
		editor.raw_track_events[0].push_back({tick, editor.make_tempo_event_bytes(tempo_us)});
		editor.sort_raw_track(0);
		editor.rebuild_tempo_events();
		editor.mark_dirty_keep_order();
	}

	void undo(midi_editor& editor) override
	{
		editor.remove_tempo_events_at(tick);
		for (const auto& [track, event] : previous)
		{
			editor.raw_track_events[track].push_back(event);
			editor.sort_raw_track(track);
		}
		editor.rebuild_tempo_events();
		editor.mark_dirty_keep_order();
	}

	std::string description() const override { return "Edit Tempo Map"; }
};

struct midi_editor::tempo_batch_op : edit_operation
{
	std::vector<tempo_change_op> changes;

	explicit tempo_batch_op(std::vector<std::pair<tick_type, std::uint32_t>> points)
	{
		changes.reserve(points.size());
		for (const auto& [tick, tempo_us] : points)
			changes.emplace_back(tick, tempo_us);
	}

	void execute(midi_editor& editor) override
	{
		for (auto& change : changes)
			change.execute(editor);
	}

	void undo(midi_editor& editor) override
	{
		for (auto it = changes.rbegin(); it != changes.rend(); ++it)
			it->undo(editor);
	}

	std::string description() const override { return "Edit Tempo Map"; }
};

struct midi_editor::raw_control_change_op : edit_operation
{
	std::uint16_t track;
	control_lane lane;
	std::uint8_t channel;
	tick_type tick;
	std::uint16_t value;
	std::optional<raw_event> previous;

	raw_control_change_op(
		std::uint16_t tr,
		control_lane ln,
		std::uint8_t ch,
		tick_type tk,
		std::uint16_t val):
		track(tr), lane(ln), channel(ch), tick(tk), value(val)
	{
	}

	void execute(midi_editor& editor) override
	{
		previous = editor.remove_control_event_at(track, lane, channel, tick);
		editor.raw_track_events[track].push_back({tick,
			editor.make_control_event_bytes(lane, channel, value)});
		editor.sort_raw_track(track);
		editor.mark_dirty_keep_order();
	}

	void undo(midi_editor& editor) override
	{
		editor.remove_control_event_at(track, lane, channel, tick);
		if (previous)
			editor.raw_track_events[track].push_back(*previous);
		editor.sort_raw_track(track);
		editor.mark_dirty_keep_order();
	}

	std::string description() const override { return "Edit Controller Lane"; }
};

struct midi_editor::raw_control_change_batch_op : edit_operation
{
	struct entry
	{
		tick_type tick;
		std::uint16_t value;
		std::optional<raw_event> previous;
	};

	std::uint16_t track;
	control_lane lane;
	std::uint8_t channel;
	std::vector<entry> entries;

	raw_control_change_batch_op(std::uint16_t tr, control_lane ln, std::uint8_t ch,
		std::vector<std::pair<tick_type, std::uint16_t>> points)
		: track(tr), lane(ln), channel(ch)
	{
		entries.reserve(points.size());
		for (const auto& [tick, value] : points)
			entries.push_back({tick, value, std::nullopt});
	}

	void execute(midi_editor& editor) override
	{
		for (auto& en : entries)
		{
			en.previous = editor.remove_control_event_at(track, lane, channel, en.tick);
			editor.raw_track_events[track].push_back({en.tick,
				editor.make_control_event_bytes(lane, channel, en.value)});
		}
		editor.sort_raw_track(track);
		editor.mark_dirty_keep_order();
	}

	void undo(midi_editor& editor) override
	{
		for (const auto& en : entries)
		{
			editor.remove_control_event_at(track, lane, channel, en.tick);
			if (en.previous)
				editor.raw_track_events[track].push_back(*en.previous);
		}
		editor.sort_raw_track(track);
		editor.mark_dirty_keep_order();
	}

	std::string description() const override { return "Edit Controller Lane"; }
};

std::uint16_t midi_editor::clamp_control_value(control_lane lane, std::uint16_t value)
{
	return std::min<std::uint16_t>(value,
		lane == control_lane::pitch_bend ? 0x3FFF : 127);
}

bool midi_editor::is_tempo_event(const raw_event& event)
{
	return event.bytes.size() >= 6 && event.bytes[0] == 0xFF &&
		event.bytes[1] == 0x51 && event.bytes[2] == 0x03;
}

std::vector<midi_editor::base_type> midi_editor::make_tempo_event_bytes(std::uint32_t tempo_us)
{
	tempo_us = std::clamp<std::uint32_t>(tempo_us, 1, 0xFFFFFF);
	return {0xFF, 0x51, 0x03, base_type(tempo_us >> 16),
		base_type(tempo_us >> 8), base_type(tempo_us)};
}

std::vector<std::pair<std::uint16_t, midi_editor::raw_event>> midi_editor::remove_tempo_events_at(tick_type tick)
{
	std::vector<std::pair<std::uint16_t, raw_event>> removed;
	for (auto& [track, events] : raw_track_events)
	{
		events.erase(std::remove_if(events.begin(), events.end(), [&](const raw_event& event)
		{
			if (event.tick != tick || !is_tempo_event(event))
				return false;
			removed.push_back({track, event});
			return true;
		}), events.end());
	}
	return removed;
}

void midi_editor::rebuild_tempo_events()
{
	tempo_events.clear();
	for_each_song_event([&](tick_type tick, const std::vector<base_type>& bytes)
	{
		if (bytes.size() == 6 && bytes[0] == 0xFF && bytes[1] == 0x51 && bytes[2] == 3)
		{
			const auto us = (std::uint32_t(bytes[3]) << 16) |
				(std::uint32_t(bytes[4]) << 8) | bytes[5];
			if (us)
				tempo_events.push_back({tick, us});
		}
	});

	sort_tempo_events();
}

void midi_editor::sort_tempo_events()
{
	// At equal ticks the last tempo in file order takes effect.
	std::stable_sort(tempo_events.begin(), tempo_events.end(),
		[](const auto& a, const auto& b) { return a.first < b.first; });
}

std::uint8_t midi_editor::control_cc_number(control_lane lane)
{
	return lane == control_lane::pan ? 10 : 7;
}

std::vector<midi_editor::base_type> midi_editor::make_control_event_bytes(control_lane lane,
	std::uint8_t channel, std::uint16_t value)
{
	value = clamp_control_value(lane, value);
	if (lane == control_lane::pitch_bend)
		return {
			base_type(0xE0 | (channel & 0x0F)),
			base_type(value & 0x7F),
			base_type((value >> 7) & 0x7F)
	};

	return {
		base_type(0xB0 | (channel & 0x0F)),
		control_cc_number(lane),
		base_type(value & 0x7F)
	};
}

bool midi_editor::is_meta_event(const raw_event& event)
{
	return event.bytes.size() >= 3 && event.bytes[0] == 0xFF;
}

std::span<const midi_editor::base_type> midi_editor::meta_payload(const raw_event& event)
{
	// The loader and editor both normalize the variable-length field.
	std::size_t offset = 2;
	while (offset < event.bytes.size() && (event.bytes[offset++] & 0x80)) {}
	return std::span(event.bytes).subspan(offset);
}

bool midi_editor::decode_control_event(
	const raw_event& ev,
	control_lane lane,
	std::uint8_t channel,
	std::uint16_t& value)
{
	if (ev.bytes.size() < 3)
		return false;

	const auto status = ev.bytes[0];
	if ((status & 0x0F) != (channel & 0x0F))
		return false;

	if (lane == control_lane::pitch_bend)
	{
		if ((status & 0xF0) != 0xE0)
			return false;
		value = std::uint16_t(ev.bytes[1] & 0x7F) |
			(std::uint16_t(ev.bytes[2] & 0x7F) << 7);
		return true;
	}

	if ((status & 0xF0) != 0xB0 || ev.bytes[1] != control_cc_number(lane))
		return false;

	value = ev.bytes[2] & 0x7F;
	return true;
}

std::optional<midi_editor::raw_event> midi_editor::remove_control_event_at(
	std::uint16_t track,
	control_lane lane,
	std::uint8_t channel,
	tick_type tick)
{
	auto it = raw_track_events.find(track);
	if (it == raw_track_events.end())
		return std::nullopt;

	auto& events = it->second;
	for (auto ev_it = events.begin(); ev_it != events.end(); ++ev_it)
	{
		std::uint16_t ignored = 0;
		if (ev_it->tick == tick && decode_control_event(*ev_it, lane, channel, ignored))
		{
			auto old = *ev_it;
			events.erase(ev_it);
			return old;
		}
	}
	return std::nullopt;
}

void midi_editor::sort_raw_track(std::uint16_t track)
{
	auto it = raw_track_events.find(track);
	if (it == raw_track_events.end())
		return;

	std::stable_sort(it->second.begin(), it->second.end(),
		[](const raw_event& a, const raw_event& b)
	{
		return a.tick < b.tick;
	});
}

std::vector<midi_editor::channel_control_point> midi_editor::get_channel_control_points(
	std::uint16_t track, std::uint8_t channel, control_lane lane,
	tick_type start, tick_type end) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	std::vector<channel_control_point> result;

	auto it = raw_track_events.find(track);
	if (it == raw_track_events.end())
		return result;

	for (const auto& ev : it->second)
	{
		if (ev.tick < start || ev.tick >= end)
			continue;

		std::uint16_t value = 0;
		if (decode_control_event(ev, lane, channel, value))
			result.push_back({ev.tick, std::uint8_t(channel & 0x0F), value});
	}

	return result;
}

std::optional<midi_editor::channel_control_point> midi_editor::get_channel_control_point_before(
	std::uint16_t track, std::uint8_t channel, control_lane lane, tick_type tick) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	auto it = raw_track_events.find(track);
	if (it == raw_track_events.end())
		return std::nullopt;

	const auto& events = it->second;
	auto ev = std::lower_bound(events.begin(), events.end(), tick,
		[](const raw_event& event, tick_type t) { return event.tick < t; });
	while (ev != events.begin())
	{
		--ev;
		std::uint16_t value = 0;
		if (decode_control_event(*ev, lane, channel, value))
			return channel_control_point{ev->tick, std::uint8_t(channel & 0x0F), value};
	}

	return std::nullopt;
}

void midi_editor::set_channel_control_point(
	std::uint16_t track,
	std::uint8_t channel,
	control_lane lane,
	tick_type tick,
	std::uint16_t value)
{
	auto op = std::make_unique<raw_control_change_op>(
		track,
		lane,
		std::uint8_t(channel & 0x0F),
		tick,
		clamp_control_value(lane, value));

	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	op->execute(*this);
	push_undo(std::move(op));
}

void midi_editor::set_channel_control_points(std::uint16_t track, std::uint8_t channel,
	control_lane lane, std::vector<std::pair<tick_type, std::uint16_t>> points)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (points.empty())
		return;

	for (auto& [_, value] : points)
		value = clamp_control_value(lane, value);

	std::sort(points.begin(), points.end(),
		[](const auto& a, const auto& b)
	{
		return a.first < b.first;
	});

	points.erase(std::unique(points.begin(), points.end(),
		[](const auto& a, const auto& b)
	{
		return a.first == b.first;
	}), points.end());

	auto op = std::make_unique<raw_control_change_batch_op>(track, lane,
		std::uint8_t(channel & 0x0F), std::move(points));
	op->execute(*this);
	push_undo(std::move(op));
}

std::vector<std::pair<midi_editor::tick_type, double>> midi_editor::get_tempo_points(
	tick_type start, tick_type end) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	std::vector<std::pair<tick_type, double>> result;

	for (const auto& [tick, tempo_us] : tempo_events)
	{
		if (tick >= start && tick < end && tempo_us)
			result.push_back({tick, 60000000.0 / double(tempo_us)});
	}

	return result;
}

std::optional<std::pair<midi_editor::tick_type, double>> midi_editor::get_tempo_point_before(tick_type tick) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	auto it = std::lower_bound(tempo_events.begin(), tempo_events.end(), tick,
		[](const auto& event, tick_type t) { return event.first < t; });
	while (it != tempo_events.begin())
	{
		--it;
		if (it->second)
			return std::pair{it->first, 60000000.0 / double(it->second)};
	}

	return std::nullopt;
}

void midi_editor::set_tempo_point(tick_type tick, double bpm)
{
	bpm = std::clamp(bpm, 60000000.0 / 16777215.0, 60000000.0);
	const auto tempo_us = std::uint32_t(std::lround(60000000.0 / bpm));

	auto op = std::make_unique<tempo_change_op>(tick, tempo_us);

	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	op->execute(*this);

	push_undo(std::move(op));
}

void midi_editor::set_tempo_points(std::vector<std::pair<tick_type, double>> points)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (points.empty())
		return;

	std::sort(points.begin(), points.end());
	points.erase(std::unique(points.begin(), points.end(),
		[](const auto& a, const auto& b) { return a.first == b.first; }), points.end());

	std::vector<std::pair<tick_type, std::uint32_t>> encoded;
	encoded.reserve(points.size());

	for (const auto& [tick, bpm_value] : points)
	{
		const double bpm = std::clamp(bpm_value, 60000000.0 / 16777215.0, 60000000.0);
		encoded.push_back({tick, std::uint32_t(std::lround(60000000.0 / bpm))});
	}

	auto op = std::make_unique<tempo_batch_op>(std::move(encoded));
	op->execute(*this);

	push_undo(std::move(op));
}

double midi_editor::get_pitch_bend_range_semitones(std::uint8_t channel) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	channel &= 0x0F;

	double range = 2.0;
	tick_type best_tick = 0;
	bool found = false;

	for (const auto& [track, events] : raw_track_events)
	{
		std::uint8_t sel_msb = 0x7F, sel_lsb = 0x7F, data_msb = 0, data_lsb = 0;
		bool is_nrpn = false;
		for (const auto& ev : events)
		{
			if (ev.bytes.size() < 3 || (ev.bytes[0] & 0xF0) != 0xB0 ||
				(ev.bytes[0] & 0x0F) != channel)
				continue;

			const std::uint8_t cc = ev.bytes[1], val = ev.bytes[2];
			switch (cc)
			{
				case 0x65: sel_msb = val; is_nrpn = false; break; // RPN MSB
				case 0x64: sel_lsb = val; is_nrpn = false; break; // RPN LSB
				case 0x63: sel_msb = val; is_nrpn = true;  break; // NRPN MSB
				case 0x62: sel_lsb = val; is_nrpn = true;  break; // NRPN LSB
				case 0x06: case 0x26: // Data Entry MSB / LSB
					if (!is_nrpn && sel_msb == 0 && sel_lsb == 0) // RPN 00,00 = pitch-bend range
					{
						if (cc == 0x06) data_msb = val;
						else			data_lsb = val;
						if (!found || ev.tick >= best_tick)
						{
							best_tick = ev.tick;
							range = double(data_msb) + double(data_lsb) / 100.0;
							found = true;
						}
					}
					break;
				default: break;
			}
		}
	}
	return range;
}

double midi_editor::get_total_seconds() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return seconds_at_tick_unlocked(get_total_ticks());
}

double midi_editor::get_seconds_at_tick(tick_type target_tick) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	return seconds_at_tick_unlocked(target_tick);
}

midi_editor::tick_type midi_editor::get_tick_at_seconds(double target_seconds) const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (target_seconds <= 0.0 || !ppqn)
		return 0;

	constexpr double default_tempo_us = 500000.0; // 120 BPM
	const double us_per_tick_divisor = double(ppqn) * 1000000.0;

	double seconds = 0;
	tick_type last_tick = 0;
	double current_tempo_us = default_tempo_us;

	// tempo_events is sorted on load
	for (const auto& [tick, tempo] : tempo_events)
	{
		const double segment = double(tick - last_tick) * current_tempo_us / us_per_tick_divisor;
		if (seconds + segment >= target_seconds)
			break;
		seconds += segment;
		last_tick = tick;
		current_tempo_us = double(tempo);
	}
	return last_tick + tick_type((target_seconds - seconds) * us_per_tick_divisor / current_tempo_us);
}

double midi_editor::seconds_at_tick_unlocked(tick_type target_tick) const
{
	constexpr double default_tempo_us = 500000.0; // 120 BPM
	const auto total = target_tick;
	const double us_per_tick_divisor = double(ppqn) * 1000000.0;

	double seconds = 0;
	tick_type last_tick = 0;
	double current_tempo_us = default_tempo_us;

	// tempo_events is sorted on load
	for (const auto& [tick, tempo] : tempo_events)
	{
		if (tick >= total)
			break;
		seconds += double(tick - last_tick) * current_tempo_us / us_per_tick_divisor;
		last_tick = tick;
		current_tempo_us = double(tempo);
	}
	seconds += double(total - last_tick) * current_tempo_us / us_per_tick_divisor;
	return seconds;
}
