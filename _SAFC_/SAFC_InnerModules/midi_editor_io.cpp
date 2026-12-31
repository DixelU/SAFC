#define NOMINMAX
#include <Windows.h>

#include "midi_editor_internal.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <fstream>

void midi_editor::report_load_progress(const std::uint8_t* cur)
{
	if (!on_load_progress || cur < progress_next_report)
		return;
	progress_next_report = cur + progress_chunk;
	on_load_progress(std::uint64_t(cur - progress_begin), progress_total);
}

bool midi_editor::load_file(const std::wstring& filepath)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	is_loaded = false;
	is_dirty = false;
	notes_storage = std::make_shared<loaded_note_data>();
	edited_notes.clear();
	notes_order_dirty = true;
	base_indices_by_track.clear();
	++note_generation;
	suppressed_base_note_ids.clear();
	base_note_index_by_id.clear();
	logical_note_count = 0;
	tracks.clear();
	tempo_events.clear();
	raw_track_events.clear();
	arrangement = {};
	++playlist_revision;
	pattern_draft = false;
	pattern_warning.clear();
	loaded_end_tick = 0;
	checked_playlist_generation.reset();
	next_pattern_id = next_clip_id = 1;
	undo_stack.clear();
	redo_stack.clear();
	tool_preview.reset();
	tool_preview_session = false;
	selected_notes.clear();
	next_note_id = 1;
	active_track = 0;

	mmap_file = std::make_unique<dixelu::memory_mapped_file_reader>(filepath);
	if (!mmap_file || !mmap_file->good())
		return false;

	filename = filepath;

	const auto begin = reinterpret_cast<const std::uint8_t*>(mmap_file->data());
	const auto size = mmap_file->size();
	const auto end = begin + size;

	if (size < 18 || std::memcmp(begin, "MThd", 4) != 0)
		return false;

	// Read division; SMPTE division is unsupported, fall back to a sane default
	ppqn = (begin[12] << 8) | (begin[13]);
	if (ppqn == 0 || (ppqn & 0x8000))
		ppqn = 480;

	ticks_per_beat = ppqn;

	// Progress reporting: at most ~200 updates, at least 1 MB apart
	progress_begin = begin;
	progress_total = size;
	progress_chunk = std::max<std::uint64_t>(size / 200, std::uint64_t(1) << 20);
	progress_next_report = begin;

	// Parse tracks and extract notes
	auto ptr = begin + 14;
	std::uint16_t track_index = 0;

	while (ptr < end && track_index < 0xFFFF)
	{
		if (!parse_track_mmap(ptr, end, track_index++))
			return false;
	}

	// The final sorts can take a moment too on huge files; signal parse done
	if (on_load_progress)
		on_load_progress(size, size);

	rejoin_split_tracks();
	if (pattern_warning.empty())
		decode_pattern_tags();
	for (const auto& [id, source] : arrangement.patterns)
		next_pattern_id = std::max(next_pattern_id, id + 1);
	for (const auto& clip : arrangement.clips)
		next_clip_id = std::max(next_clip_id, clip.id + 1);
	// A successful decode moved projected tempo events into sources.
	// Rebuild from exactly the same track and clip order used for export.
	if (!arrangement.patterns.empty())
		rebuild_tempo_events();
	else
		sort_tempo_events();
	std::sort(base_notes().begin(), base_notes().end());
	notes_order_dirty = true; // recompute scan bounds for the new file
	rebuild_base_note_index();
	logical_note_count = base_notes().size();
	// Finish the full-score query index on the loading worker. The first
	// frame or click must not trigger this scan for a huge MIDI.
	ensure_note_order();

	is_loaded = true;

	reset_view_to_content();
	return true;
}

bool midi_editor::parse_track_mmap(const uint8_t*& cur, const uint8_t* end, std::uint16_t track_index)
{
	tick_type current_tick = 0;
	std::uint8_t rsb = 0;
	std::uint8_t primary_channel = 0xFF;
	std::string track_name;
	std::vector<raw_event> captured_events;

	// Track state for note parsing
	struct pending_note
	{
		tick_type start;
		std::uint8_t key;
		std::uint8_t velocity;
		std::uint8_t channel;
	};
	std::unordered_map<std::uint16_t, std::deque<pending_note>> active_notes; // key=(channel<<8)|key

	// Skip to MTrk header
	std::uint32_t header = 0;
	while (header != single_midi_processor_2::MTrk_header && (cur < end))
		header = (header << 8) | (*(cur++));

	// Keep accepting trailing padding after the last complete track.
	if (header != single_midi_processor_2::MTrk_header)
		return track_index != 0;
	if (end - cur < 4)
		return false;

	// Read track size
	std::uint32_t track_size = 0;
	for (int i = 0; i < 4; i++)
		track_size = (track_size << 8) | (*(cur++));

	if (track_size > std::size_t(end - cur))
		return false;
	const auto track_end = cur + track_size;

	while (cur < track_end)
	{
		report_load_progress(cur);

		// Read delta time (VLV)
		std::uint64_t delta = 0;
		std::uint8_t byte;
		do
		{
			byte = *(cur++);
			if (delta > (UINT64_MAX >> 7))
				return false;
			delta = (delta << 7) | (byte & 0x7F);
		}
		while (byte & 0x80 && cur < track_end);

		if (cur == track_end || delta > UINT64_MAX - current_tick)
			return false;
		current_tick += delta;

		// Read event
		std::uint8_t command = *(cur++);
		std::uint8_t data1 = 0, data2 = 0;

		if (command < 0x80)
		{
			// Running status
			data1 = command;
			command = rsb;
		}
		else
		{
			if (command < 0xF0)
				rsb = command;

			if ((command < 0xF0 || command == 0xFF) && cur == track_end)
				return false;
			if (command < 0xF0 || command == 0xFF)
				data1 = *(cur++);
			else
				data1 = 0xFF;
		}

		if (command < 0x80)
			break;
		if (cur == track_end && (command & 0xE0) != 0xC0)
			return false;

		switch (command >> 4)
		{
			case 0x9: // Note On
			{
				data2 = *(cur++);
				if (data2 > 0)
				{
					std::uint16_t note_key = (std::uint16_t(command & 0x0F) << 8) | data1;
					active_notes[note_key].push_back(
						{current_tick, data1, data2, static_cast<std::uint8_t>(command & 0x0F)});
					if (primary_channel == 0xFF)
						primary_channel = command & 0x0F;
				}
				else
				{
					// Note On with velocity 0 = Note Off
					std::uint16_t note_key = (std::uint16_t(command & 0x0F) << 8) | data1;
					auto it = active_notes.find(note_key);
					if (it != active_notes.end() && !it->second.empty())
					{
						auto note = it->second.front();
						it->second.pop_front();
						base_notes().emplace_back(note.start, current_tick,
							note.key, note.velocity,
							note.channel, track_index);
						base_notes().back().id = next_note_id++;
						if (it->second.empty())
							active_notes.erase(it);
					}
				}
				break;
			}
			case 0x8: // Note Off
			{
				data2 = *(cur++);
				std::uint16_t note_key = (std::uint16_t(command & 0x0F) << 8) | data1;
				auto it = active_notes.find(note_key);

				if (it != active_notes.end() && !it->second.empty())
				{
					auto note = it->second.front();
					it->second.pop_front();
					base_notes().emplace_back(note.start, current_tick,
						note.key, note.velocity,
						note.channel, track_index);
					base_notes().back().id = next_note_id++;
					if (it->second.empty())
						active_notes.erase(it);
				}

				break;
			}
			case 0xA: case 0xB: case 0xE:
			{
				data2 = *(cur++);
				captured_events.push_back({current_tick, { command, data1, data2 }});
				break;
			}
			case 0xC: case 0xD:
			{
				captured_events.push_back({current_tick, { command, data1 }});
				break;
			}
			case 0xF:
			{
				if (command == 0xFF && data1 == 0x2F)
				{
					// End of track
					cur = track_end;
					continue;
				}

				// Read meta/sysex length
				std::uint32_t length = 0;
				do
				{
					byte = *(cur++);
					if (length > (0x0FFFFFFFu >> 7))
						return false;
					length = (length << 7) | (byte & 0x7F);
				}
				while (byte & 0x80 && cur < track_end);

				if ((byte & 0x80) || length > std::size_t(track_end - cur))
					return false;
				{
					// Tempo map for time computations
					if (command == 0xFF && data1 == 0x51 && length == 3 && (cur[0] || cur[1] || cur[2]))
						tempo_events.emplace_back(current_tick,
							(std::uint32_t(cur[0]) << 16) | (std::uint32_t(cur[1]) << 8) | cur[2]);

					// Track name meta
					if (command == 0xFF && data1 == 0x03 && track_name.empty())
						track_name.assign(reinterpret_cast<const char*>(cur), length);

					// Keep the event verbatim so it survives a save
					raw_event ev{current_tick, {}};
					ev.bytes.push_back(command);
					if (command == 0xFF)
						ev.bytes.push_back(data1);
					single_midi_processor_2::push_vlv(length, ev.bytes);
					ev.bytes.insert(ev.bytes.end(), cur, cur + length);
					captured_events.push_back(std::move(ev));
				}

				cur += length;
				break;
			}
		}
	}

	// Close any remaining active notes (malformed MIDI)
	for (auto& [key, pending] : active_notes)
	{
		for (const auto& note : pending)
		{
			base_notes().emplace_back(note.start, current_tick + 1,
				note.key, note.velocity, note.channel, track_index);
			base_notes().back().id = next_note_id++;
		}
	}

	loaded_end_tick = std::max(loaded_end_tick, current_tick);
	auto& info = tracks[track_index];
	info.name = std::move(track_name);
	info.channel = primary_channel;

	if (!captured_events.empty())
		raw_track_events[track_index] = std::move(captured_events);

	return true;
}

bool midi_editor::save_file(const std::wstring& filepath)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	if (!is_loaded)
		return false;

	if (!write_midi_from_notes(filepath))
		return false;

	is_dirty = false;
	return true;
}

bool midi_editor::export_current(const std::wstring& filepath, bool tagged, std::uint32_t byte_limit)
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);
	if (!is_loaded)
		return false;
	return write_midi_from_notes(filepath, tagged, byte_limit);
}

// SMF limits a chunk to 32 bits, a delta to
// 28 bits and the physical track count to 16 bits. Count the exact encoding
// before emitting each MTrk. The only event queue is the set of active notes.
static constexpr midi_editor::tick_type max_smf_delta = 0x0FFFFFFF;
static constexpr midi_editor::base_type delta_spacer[] = {
	0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0x7F, 7, 0x7D, 'S', 'A', 'F', 'C', 'G', 1
};
// After this prefix: logical track, zero-based part, part count (all BE16).
static constexpr midi_editor::base_type shard_prefix[] = {0xFF, 0x7F, 13, 0x7D, 'S', 'A', 'F', 'C', 'S', 1};
static constexpr std::uint32_t shard_overhead = 1 + sizeof(shard_prefix) + 6;
static constexpr midi_editor::base_type track_end_bytes[] = {0, 0xFF, 0x2F, 0};

static bool is_split_header(std::span<const midi_editor::base_type> bytes)
{
	return bytes.size() == sizeof(shard_prefix) + 6 &&
		std::memcmp(bytes.data(), shard_prefix, sizeof(shard_prefix)) == 0;
}

struct midi_editor::track_event_sink
{
	std::ostream* out;
	std::uint64_t limit;
	std::uint64_t count = 0;
	tick_type previous = 0;

	bool event(tick_type tick, std::span<const base_type> bytes)
	{
		if (tick < previous || bytes.empty() || bytes.size() > limit)
			return false;
		auto delta = tick - previous;
		const auto gaps = delta ? (delta - 1) / max_smf_delta : 0;
		delta -= gaps * max_smf_delta;
		const auto width = delta < 128 ? 1 : delta < 16384 ? 2 : delta < 2097152 ? 3 : 4;
		const auto size = gaps * sizeof(delta_spacer) + width + bytes.size();
		if (size > limit - count)
			return false;
		count += size;
		previous = tick;
		if (!out)
			return true;

		for (tick_type gap = 0; gap < gaps && *out; ++gap)
			out->write(reinterpret_cast<const char*>(delta_spacer), sizeof(delta_spacer));
		char encoded[4];
		for (int i = width - 1; i >= 0; --i)
		{
			encoded[i] = char((delta & 0x7F) | (i == width - 1 ? 0 : 0x80));
			delta >>= 7;
		}
		out->write(encoded, width);
		out->write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
		return out->good();
	}

	bool note(const piano_note& n, bool on)
	{
		const base_type bytes[] = {
			base_type((on ? 0x90 : 0x80) | n.channel), n.key,
			on ? std::max<base_type>(n.velocity, 1) : base_type(0x40)
		};
		return event(on ? n.start_tick : n.end_tick, bytes);
	}
};

struct midi_editor::track_part
{
	std::span<const piano_note> notes;
	std::span<const raw_event> raw;
	std::uint32_t body_size = 0;
	tick_type end_tick = 0;

	bool transfer(track_event_sink& sink) const
	{
		auto later = [](const piano_note* a, const piano_note* b)
		{
			return a->end_tick == b->end_tick ? a > b : a->end_tick > b->end_tick;
		};
		std::priority_queue<const piano_note*, std::vector<const piano_note*>, decltype(later)> offs(later);
		auto on = notes.begin();
		auto other = raw.begin();
		// At a shared tick release old notes, then emit raw events in source
		// order, then attack notes. Even a zero-length note gets its own off.
		while (on != notes.end() || other != raw.end() || !offs.empty())
		{
			if (!offs.empty() &&
				(on == notes.end() || offs.top()->end_tick <= on->start_tick) &&
				(other == raw.end() || offs.top()->end_tick <= other->tick))
			{
				if (!sink.note(*offs.top(), false))
					return false;
				offs.pop();
			}
			else if (other != raw.end() && (on == notes.end() || other->tick <= on->start_tick))
			{
				if (!sink.event(other->tick, other->bytes))
					return false;
				++other;
			}
			else
			{
				if (on->end_tick < on->start_tick || !sink.note(*on, true))
					return false;
				offs.push(&*on);
				++on;
			}
		}
		return sink.event(std::max(end_tick, sink.previous), std::span(track_end_bytes).subspan(1));
	}

	bool measure(std::uint32_t limit)
	{
		if (notes.size() > limit / 8) // two explicit three-byte events and their deltas
			return false;
		track_event_sink sink{nullptr, limit};
		if (!transfer(sink))
			return false;
		body_size = std::uint32_t(sink.count);
		return true;
	}
};

void midi_editor::write_be16(std::ostream& out, std::uint16_t v)
{
	const char bytes[2] = {char(v >> 8), char(v)};
	out.write(bytes, 2);
}

void midi_editor::write_be32(std::ostream& out, std::uint32_t v)
{
	const char bytes[4] = {char(v >> 24), char(v >> 16), char(v >> 8), char(v)};
	out.write(bytes, 4);
}

bool midi_editor::write_midi_track(std::ostream& out, std::vector<piano_note>& track_notes,
	std::vector<raw_event>& raw_events, std::uint32_t& physical_count,
	std::uint16_t logical_track, std::uint32_t byte_limit, tick_type end_tick) const
{
	if (physical_count >= UINT16_MAX || byte_limit < sizeof(track_end_bytes))
		return false;
	auto by_start = [](const piano_note& a, const piano_note& b) { return a.start_tick < b.start_tick; };
	auto by_tick = [](const raw_event& a, const raw_event& b) { return a.tick < b.tick; };
	if (!std::is_sorted(track_notes.begin(), track_notes.end(), by_start))
		std::stable_sort(track_notes.begin(), track_notes.end(), by_start);
	if (!std::is_sorted(raw_events.begin(), raw_events.end(), by_tick))
		std::stable_sort(raw_events.begin(), raw_events.end(), by_tick);

	std::vector<track_part> parts;
	track_part remaining{track_notes, raw_events};
	remaining.end_tick = end_tick;
	const auto budget = byte_limit;
	if (remaining.measure(budget))
		parts.push_back(remaining);
	else
	{
		if (budget < shard_overhead + sizeof(track_end_bytes))
			return false;
		const auto capacity = budget - shard_overhead - std::uint32_t(sizeof(track_end_bytes));
		while (!remaining.notes.empty() || !remaining.raw.empty())
		{
			if (parts.size() >= UINT16_MAX - physical_count)
				return false;
			// Prefer to keep the entire controller/meta stream on the first
			// shard. An oversized raw stream splits only at event boundaries.
			track_event_sink raw_size{nullptr, capacity};
			std::size_t nr = 0;
			for (const auto& ev : remaining.raw)
			{
				if (!raw_size.event(ev.tick, ev.bytes))
					break;
				++nr;
			}
			const auto room = capacity - raw_size.count;
			auto nn = nr == remaining.raw.size()
				? std::min(remaining.notes.size(), std::size_t(room / 8)) : std::size_t(0);
			// Each slice holds complete note pairs, including sustained notes
			// whose releases fall after the next slice starts. Every shard
			// starts at tick zero, so measure its own leading delta too.
			track_part part{remaining.notes.first(nn), remaining.raw.first(nr)};
			if (parts.empty())
				part.end_tick = end_tick;
			while (!part.measure(budget - shard_overhead))
			{
				if (!nn)
					return false;
				// At most 14 bytes per pair apart from long-delta spacers.
				nn = nn > room / 14 ? std::size_t(room / 14) : nn / 2;
				part.notes = remaining.notes.first(nn);
			}
			if (!nn && !nr)
				return false;
			parts.push_back(part);
			remaining.notes = remaining.notes.subspan(nn);
			remaining.raw = remaining.raw.subspan(nr);
		}
	}

	if (parts.empty())
		return false;
	for (std::size_t i = 0; i < parts.size(); ++i)
	{
		const auto& part = parts[i];
		out.write("MTrk", 4);
		write_be32(out, part.body_size + (parts.size() > 1 ? shard_overhead : 0));
		if (parts.size() > 1)
		{
			out.put(0);
			out.write(reinterpret_cast<const char*>(shard_prefix), sizeof(shard_prefix));
			write_be16(out, logical_track);
			write_be16(out, std::uint16_t(i));
			write_be16(out, std::uint16_t(parts.size()));
		}
		track_event_sink writer{&out, part.body_size};
		if (!part.transfer(writer) || writer.count != part.body_size)
			return false;
		if (!out)
			return false;
		++physical_count;
	}
	return true;
}

void midi_editor::rejoin_split_tracks()
{
	// These are timing-only events inserted by the writer for deltas too
	// large for a four-byte VLQ. Ignore all other sequencer-specific data.
	for (auto& [id, events] : raw_track_events)
	{
		events.erase(std::remove_if(events.begin(), events.end(), [](const raw_event& event)
		{
			return event.bytes.size() == sizeof(delta_spacer) - 4 &&
				std::memcmp(event.bytes.data(), delta_spacer + 4, sizeof(delta_spacer) - 4) == 0;
		}), events.end());
	}

	struct shard_id { std::uint16_t track, part, count; };
	auto tag = [&](std::size_t physical) -> std::optional<shard_id>
	{
		auto it = raw_track_events.find(std::uint16_t(physical));
		if (it == raw_track_events.end() || it->second.empty())
			return {};
		const auto& first = it->second.front();
		if (first.tick || !is_split_header(first.bytes))
			return {};
		auto field = [&](std::size_t offset)
		{
			auto ptr = first.bytes.data() + sizeof(shard_prefix) + offset;
			return std::uint16_t(ptr[0] * 256 + ptr[1]);
		};
		return shard_id{field(0), field(2), field(4)};
	};

	// Validate all groups before renumbering any tracks. A missing part
	// shifts every later logical ID, so a partial repair could conflate
	// unrelated tracks. Leave the playable MIDI and its tags intact then.
	std::vector<std::uint16_t> destinations;
	destinations.reserve(tracks.size());
	for (std::uint16_t logical = 0; destinations.size() < tracks.size(); ++logical)
	{
		const auto head = tag(destinations.size());
		if (!head)
		{
			destinations.push_back(logical);
			continue;
		}
		bool valid = head->count >= 2 && head->count <= tracks.size() - destinations.size();
		for (std::size_t i = 0; valid && i < head->count; ++i)
		{
			const auto member = tag(destinations.size());
			valid = member && member->track == logical && member->part == i && member->count == head->count;
			destinations.push_back(logical);
		}
		if (!valid)
		{
			pattern_warning += "Incomplete or inconsistent SAFC track split. Kept the physical tracks separate. ";
			return;
		}
	}
	if (destinations.empty() || std::size_t(destinations.back()) + 1 == tracks.size())
		return;

	decltype(tracks) joined;
	decltype(raw_track_events) raw;
	for (auto& [physical, info] : tracks)
	{
		const auto target = destinations[physical];
		auto& dest = joined[target];
		if (dest.name.empty())
			dest.name = std::move(info.name);
		if (dest.channel == 0xFF)
			dest.channel = info.channel;
		auto it = raw_track_events.find(physical);
		if (it == raw_track_events.end())
			continue;
		auto& events = it->second;
		if (tag(physical))
			events.erase(events.begin());
		if (events.empty())
			continue;
		auto& out = raw[target];
		if (out.empty())
			out = std::move(events);
		else
			for (auto& event : events)
				out.push_back(std::move(event));
	}
	for (auto& [id, events] : raw)
	{
		auto by_tick = [](const raw_event& a, const raw_event& b) { return a.tick < b.tick; };
		if (!std::is_sorted(events.begin(), events.end(), by_tick))
			std::stable_sort(events.begin(), events.end(), by_tick);
	}
	for (auto& n : base_notes())
		n.track_index = destinations[n.track_index];
	tracks = std::move(joined);
	raw_track_events = std::move(raw);
}

bool midi_editor::write_midi_from_notes(const std::wstring& filepath, bool tagged,
	std::uint32_t byte_limit, tick_type end_tick) const
{
	if (tagged && !playlist_conflict().empty())
		return false;

	std::map<std::uint16_t, std::vector<piano_note>> notes_by_track;
	for_each_arranged_note([&](const piano_note& note)
	{
		notes_by_track[note.track_index].push_back(note);
	});
	auto raw = raw_track_events;
	// Recovery keeps malformed split headers in the original raw stream.
	// A new catalog or flat export describes today's physical tracks. Only
	// write_midi_track may supply split headers for those tracks.
	if (!tagged || !arrangement.patterns.empty())
		for (auto& [id, events] : raw)
			std::erase_if(events, [](const raw_event& ev)
			{
				return (!ev.tick && is_split_header(ev.bytes)) || is_pattern_tag(ev);
			});
	if (!tagged)
	{
		for_each_pattern_event([&](const pattern_clip&, std::size_t, std::uint16_t track,
			tick_type tick, const auto& bytes) { raw[track].push_back({tick, bytes}); });
	}
	if (tagged && !arrangement.patterns.empty())
		append_pattern_tags(raw);

	// Keep empty tracks and holes so that routing survives a round trip.
	std::uint32_t count = 1;
	for (const auto& [id, _] : tracks)
		count = std::max(count, 1u + id);
	for (const auto& [id, _] : notes_by_track)
		count = std::max(count, 1u + id);
	for (const auto& [id, _] : raw)
		count = std::max(count, 1u + id);
	if (count > all_tracks)
		return false;

	std::ofstream out(filepath, std::ios::binary);
	if (!out)
		return false;
	out.write("MThd", 4);
	write_be32(out, 6);
	write_be16(out, 1);
	write_be16(out, 0); // Physical count includes any split tracks.
	write_be16(out, ppqn);
	std::uint32_t physical_count = 0;
	for (std::uint16_t id = 0; id < count; ++id)
	{
		if (!write_midi_track(out, notes_by_track[id], raw[id], physical_count, id,
			byte_limit, id == 0 ? end_tick : 0))
			return false;
		notes_by_track.erase(id);
		raw.erase(id);
	}
	out.seekp(10);
	write_be16(out, std::uint16_t(physical_count));
	out.close();
	return out.good();
}
