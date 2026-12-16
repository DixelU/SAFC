// Adapted from DixelU/SAFOR 1.6.0 (088bbfd), Apache-2.0.
// The packed runs, stable radix sort and note priority rules follow SAFOR.
// SAFC owns each job, checks MIDI boundaries and publishes a completed file.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "safor.h"
#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace safc::safor
{
namespace
{
using tick_t = std::uint64_t;
constexpr std::uint8_t tempo_key = 0xff;

#pragma pack(push, 4)
struct note_record
{
	tick_t tick;
	std::uint32_t length;
	std::uint32_t track;
	std::uint8_t key;
	std::uint8_t velocity;
};
#pragma pack(pop)

bool operator<(const note_record& a, const note_record& b)
{
	if (a.tick < b.tick)
		return true;

	if (a.tick == b.tick)
		return a.key < b.key;

	return false;
}

// Notes packed as tick deltas and varints (~7 bytes per note), written once and then read once.
// Blocks are freed as soon as they are read, so moving notes from one stream
// into another never needs memory for both copies at the same time.
class note_stream
{
	struct block
	{
		std::unique_ptr<std::uint8_t[]> data;
		std::uint32_t capacity;
		std::uint32_t used;
	};

	static constexpr std::size_t min_block_size = 256;
	static constexpr std::size_t max_block_size = 64 * 1024;
	// tick delta + key + velocity + length + track
	static constexpr std::size_t max_record_size = 10 + 1 + 1 + 5 + 5;

	std::vector<block> blocks;
	std::size_t read_block = 0;
	std::size_t read_pos = 0;
	tick_t push_tick = 0;
	tick_t pop_tick = 0;
	std::size_t notes_left = 0;
	std::size_t bytes_pushed = 0;

	static void put_varint(std::uint8_t*& ptr, std::uint64_t value)
	{
		while (value >= 0x80)
		{
			*ptr++ = static_cast<std::uint8_t>(value | 0x80);
			value >>= 7;
		}
		*ptr++ = static_cast<std::uint8_t>(value);
	}

	static std::uint64_t get_varint(const std::uint8_t*& ptr)
	{
		std::uint64_t value = 0;
		int shift = 0;
		std::uint8_t byte;

		do
		{
			byte = *ptr++;
			value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
			shift += 7;
		} while (byte & 0x80);

		return value;
	}

public:
	[[nodiscard]] bool empty() const { return notes_left == 0; }
	[[nodiscard]] std::size_t size() const { return notes_left; }
	[[nodiscard]] std::size_t bytes() const { return bytes_pushed; }

	// works with any order of ticks, but only sorted ones give small deltas
	void push(const note_record& note)
	{
		if (blocks.empty() || blocks.back().capacity - blocks.back().used < max_record_size)
		{
			// small streams stay small, big ones end up with big blocks
			const auto capacity = std::clamp(bytes_pushed, min_block_size, max_block_size);
			blocks.push_back(
			    {std::make_unique_for_overwrite<std::uint8_t[]>(capacity), static_cast<std::uint32_t>(capacity), 0});
		}

		auto& last = blocks.back();
		auto* const begin = last.data.get() + last.used;
		auto* ptr = begin;

		put_varint(ptr, note.tick - push_tick);
		*ptr++ = note.key;
		*ptr++ = note.velocity;
		put_varint(ptr, note.length);
		put_varint(ptr, note.track);
		push_tick = note.tick;

		const auto written = static_cast<std::size_t>(ptr - begin);
		last.used += static_cast<std::uint32_t>(written);
		bytes_pushed += written;
		notes_left++;
	}

	// returns false once every note has been read
	bool pop(note_record& note)
	{
		if (!notes_left)
			return false;

		if (read_pos == blocks[read_block].used)
		{
			blocks[read_block].data.reset();
			read_block++;
			read_pos = 0;
		}

		const auto* const begin = blocks[read_block].data.get() + read_pos;
		const auto* ptr = begin;

		note.tick = (pop_tick += get_varint(ptr));
		note.key = *ptr++;
		note.velocity = *ptr++;
		note.length = static_cast<std::uint32_t>(get_varint(ptr));
		note.track = static_cast<std::uint32_t>(get_varint(ptr));

		read_pos += ptr - begin;
		notes_left--;
		return true;
	}
};

std::uint32_t read_be(std::istream& file, int count)
{
	unsigned char bytes[4];
	file.read(reinterpret_cast<char*>(bytes), count);
	std::uint32_t value = 0;
	for (int i = 0; i < count; ++i)
		value = (value << 8) | bytes[i];
	return value;
}

void write_be(std::ostream& file, std::uint32_t value, int count)
{
	while (count)
		file.put(static_cast<char>(value >> (--count * 8)));
}

// Bound every event by the declared MTrk size, including events crossing a buffer boundary.
struct track_reader
{
	std::istream& file;
	std::uint8_t* buffer;
	std::uint32_t unread;
	const std::uint8_t* ptr = buffer;
	const std::uint8_t* end = buffer;
	static constexpr std::size_t capacity = 4 << 20;

	void refill()
	{
		if (!unread)
			throw std::runtime_error("Unexpected end of MIDI track.");
		const auto count = std::min<std::size_t>(capacity, unread);
		file.read(reinterpret_cast<char*>(buffer), count);
		unread -= static_cast<std::uint32_t>(count);
		ptr = buffer;
		end = buffer + count;
	}

	std::uint8_t get()
	{
		if (ptr == end)
			refill();
		return *ptr++;
	}

	std::uint32_t vlq()
	{
		std::uint32_t value = 0;
		for (int i = 0; i < 4; ++i)
		{
			const auto byte = get();
			value = (value << 7) | (byte & 0x7f);
			if (!(byte & 0x80))
				return value;
		}
		throw std::runtime_error("Invalid MIDI variable-length quantity.");
	}

	void skip(std::uint32_t count)
	{
		while (count)
		{
			if (ptr == end)
				refill();
			const auto step = std::min(count, static_cast<std::uint32_t>(end - ptr));
			ptr += step;
			count -= step;
		}
	}
};

struct worker
{
	options settings;
	std::stop_token stop;
	result stats;
	std::uint16_t division = 0;

	// raw notes are collected into chunks of this size, then sorted and packed into a run
	static constexpr std::size_t chunk_size = 1 << 18;
	// runs get folded into the survivors once they take at least this much space...
	static constexpr std::size_t min_runs_bytes = 16 << 20;
	// ...and at least 1/N of the space the survivors take
	static constexpr std::size_t survivors_to_runs_ratio = 2;

	// notes which survived so far, ordered by (tick, key, insertion order)
	note_stream note_set;
	// notes pushed since the last compaction:
	// each run is sorted by (tick, key), the runs themselves follow insertion order
	std::vector<note_stream> runs;
	std::size_t runs_bytes = 0;
	// the newest notes, in insertion order
	std::vector<note_record> chunk;
	std::vector<note_record> chunk_buffer;

	// the first 128 is the first channel, next 128 are the second...
	std::array<std::vector<tick_t>, 2048> poly;

	void check_stop() const
	{
		if (stop.stop_requested())
			throw std::runtime_error("SAFOR cancelled.");
	}

	void read_track(track_reader in, std::uint32_t track)
	{
		for (auto& stack : poly)
			stack.clear();

		tick_t tick = 0;
		std::uint8_t running = 0;
		std::uint32_t events = 0;
		for (;;)
		{
			if ((events++ & 0xffff) == 0)
				check_stop();
			std::uint8_t status, key, velocity;
			// Dense exports typically use one delta byte, explicit note status
			// and two data bytes. Check the whole event fits before reading it.
			const auto* p = in.ptr;
			if (in.end - p >= 4 && p[0] < 0x80 && (p[1] & 0xe0) == 0x80)
			{
				tick += p[0];
				running = status = p[1];
				key = p[2] & 0x7f;
				velocity = p[3] & 0x7f;
				in.ptr += 4;
			}
			else
			{
				tick += in.vlq();
				status = in.get();
				if (status == 0xff || status == 0xf0 || status == 0xf7)
				{
					running = 0;
					const auto kind = status == 0xff ? in.get() : -1;
					const auto size = in.vlq();
					if (kind == 0x2f)
					{
						if (size != 0)
							throw std::runtime_error("Invalid end-of-track event.");
						// Some writers append a redundant end marker within the chunk.
						in.skip(in.unread + static_cast<std::uint32_t>(in.end - in.ptr));
						return;
					}
					if (kind == 0x51 && size == 3)
					{
						std::uint32_t tempo = in.get();
						tempo = (tempo << 8) | in.get();
						tempo = (tempo << 8) | in.get();
						push({tick, tempo, 0, tempo_key, 0});
					}
					else
						in.skip(size);
					continue;
				}

				if (status < 0x80)
				{
					if (!running)
						throw std::runtime_error("Missing MIDI running status.");
					key = status;
					status = running;
				}
				else
				{
					if (status >= 0xf0)
						throw std::runtime_error("Invalid MIDI channel event.");
					running = status;
					key = in.get() & 0x7f;
				}
				const auto type = status >> 4;
				if (type == 0xc || type == 0xd)
					continue;
				velocity = in.get() & 0x7f;
				if (type != 8 && type != 9)
					continue;
			}

			// Pair with the most recent note-on of this channel/key, including
			// velocity-zero note-offs. Only matched pairs enter the sorter.
			const auto channel = status & 15u;
			auto& stack = poly[channel * 128 + key];
			constexpr tick_t tick_mask = (tick_t{1} << 56) - 1;
			if (tick > tick_mask)
				throw std::runtime_error("MIDI tick exceeds SAFOR's range.");
			if ((status >> 4) == 9 && velocity)
				stack.push_back(tick | (tick_t{velocity} << 56));
			else if (!stack.empty())
			{
				const auto start = stack.back();
				stack.pop_back();
				++stats.input_notes;
				const auto onset = start & tick_mask;
				const auto volume = static_cast<std::uint8_t>(start >> 56);
				if ((settings.operation == mode::sustains && tick == onset) ||
				    (settings.operation == mode::velocity && volume < settings.minimum_velocity))
					continue;
				if (tick - onset > UINT32_MAX)
					throw std::runtime_error("MIDI note length exceeds SAFOR's range.");
				push({onset, static_cast<std::uint32_t>(tick - onset), (track << 4) | channel, key, volume});
			}
		}
	}

	void read_midi(const std::filesystem::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file)
			throw std::runtime_error("Cannot open the input MIDI.");
		file.exceptions(std::ios::failbit | std::ios::badbit);
		if (read_be(file, 4) != 0x4d546864 || read_be(file, 4) != 6 || read_be(file, 2) > 1)
			throw std::runtime_error("SAFOR requires a format 0 or 1 MIDI.");
		const auto tracks = read_be(file, 2);
		division = static_cast<std::uint16_t>(read_be(file, 2));
		if (!tracks || !division)
			throw std::runtime_error("Invalid MIDI header.");

		auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(track_reader::capacity);
		chunk.reserve(
		    static_cast<std::size_t>(std::min<std::uintmax_t>(std::filesystem::file_size(path) / 6, chunk_size)));
		for (std::uint32_t i = 0; i < tracks; ++i)
		{
			if (read_be(file, 4) != 0x4d54726b)
				throw std::runtime_error("Expected a MIDI track.");
			// Reserve track zero for tempo. SAFOR numbers the first source track 2.
			read_track({file, buffer.get(), read_be(file, 4)}, i + 2);
		}
		for (auto& stack : poly)
			std::vector<tick_t>().swap(stack);
	}

	void push(const note_record& event)
	{
		// overlaps are resolved later, in bulk, by compact()
		chunk.push_back(event);
		if (chunk.size() >= chunk_size)
			flush_chunk();
	}

	void flush_chunk()
	{
		if (chunk.empty())
			return;

		check_stop();
		sort_chunk();

		note_stream run;
		for (const auto& note : chunk)
			run.push(note);
		chunk.clear();

		runs_bytes += run.bytes();
		runs.push_back(std::move(run));

		if (runs_bytes >= std::max(min_runs_bytes, note_set.bytes() / survivors_to_runs_ratio))
			compact();
	}

	// Stable LSD radix sort by (tick, key), so notes of the same (tick, key) keep the order they were pushed in.
	// Several times faster than std::stable_sort here, since ticks of a chunk span few bits.
	void sort_chunk()
	{
		const auto [min_note, max_note] = std::ranges::minmax_element(chunk, {}, &note_record::tick);
		const auto min_tick = min_note->tick;
		const int key_bits = std::bit_width(max_note->tick - min_tick) + 8;

		if (key_bits > 64)
		{
			std::stable_sort(chunk.begin(), chunk.end());
			return;
		}

		const auto sort_key = [min_tick](const note_record& note)
		{
			return ((note.tick - min_tick) << 8) | note.key;
		};

		constexpr int digit_bits = 11;
		constexpr std::uint64_t digit_mask = (1 << digit_bits) - 1;
		std::array<std::size_t, 1 << digit_bits> offsets;

		chunk_buffer.resize(chunk.size());

		for (int shift = 0; shift < key_bits; shift += digit_bits)
		{
			offsets.fill(0);
			for (const auto& note : chunk)
				offsets[(sort_key(note) >> shift) & digit_mask]++;

			// every note has the same digit here, nothing to move
			if (offsets[(sort_key(chunk.front()) >> shift) & digit_mask] == chunk.size())
				continue;

			std::size_t offset = 0;
			for (auto& count : offsets)
				offset += std::exchange(count, offset);

			for (const auto& note : chunk)
				chunk_buffer[offsets[(sort_key(note) >> shift) & digit_mask]++] = note;

			chunk.swap(chunk_buffer);
		}
	}

	// pushes the notes of all runs against the survivors
	void compact()
	{
		std::vector<note_stream*> inputs{&note_set};
		for (auto& run : runs)
			inputs.push_back(&run);

		note_set = merge(inputs, settings.operation != mode::velocity);
		runs.clear();
		runs_bytes = 0;
	}

	// Every member of the group has the same (tick, key). The replacement
	// inherits the loudest velocity among the notes it hides.
	static void fold_note(std::vector<note_record>& group, note_record note)
	{
		std::size_t kept = 0;
		for (const auto& old : group)
		{
			if (note.track >= old.track && note.length < old.length)
				group[kept++] = old;
			else
				note.velocity = std::max(note.velocity, old.velocity);
		}
		group.resize(kept);
		group.push_back(note);
	}

	// Merges sorted streams into one; notes of the same (tick, key) follow the order of the inputs.
	// With `fold`, the first input must hold survivors,
	// and the notes of every other input get pushed against them one by one.
	note_stream merge(const std::vector<note_stream*>& inputs, bool fold)
	{
		note_stream result;
		std::vector<note_record> heads(inputs.size());
		std::vector<std::size_t> heap;

		// std heap keeps the "largest" element on top, so this puts the earliest head there
		const auto heap_order = [&heads](std::size_t a, std::size_t b)
		{
			if (heads[b] < heads[a])
				return true;

			if (heads[a] < heads[b])
				return false;

			return b < a;
		};

		for (std::size_t i = 0; i < inputs.size(); i++)
		{
			if (inputs[i]->pop(heads[i]))
				heap.push_back(i);
		}

		std::ranges::make_heap(heap, heap_order);

		// notes of the current (tick, key)
		std::vector<note_record> group;

		while (!heap.empty())
		{
			std::ranges::pop_heap(heap, heap_order);
			const auto index = heap.back();
			heap.pop_back();

			// keep taking notes from this input for as long as it stays ahead of all the others
			bool has_more;
			do
			{
				if ((inputs[index]->size() & 0xffff) == 0)
					check_stop();
				note_record note = heads[index];
				has_more = inputs[index]->pop(heads[index]);

				if (!group.empty() && (group.front() < note || note < group.front()))
				{
					for (const auto& grouped : group)
						result.push(grouped);

					group.clear();
				}

				if (fold && index != 0)
					fold_note(group, note);
				else
					group.push_back(note);
			} while (has_more && (heap.empty() || heap_order(heap.front(), index)));

			if (has_more)
			{
				heap.push_back(index);
				std::ranges::push_heap(heap, heap_order);
			}
		}

		for (const auto& grouped : group)
			result.push(grouped);

		return result;
	}

	void notes_remapping() // sustain removal - sparse version
	{
		if (note_set.empty())
			return;

		// Group notes by key in a single pass - O(n) instead of O(128*n)
		std::array<note_stream, 128> notes_by_key;
		// Keep tempo events (key == 0xFF) and other special events
		note_stream other_events;

		note_record note;
		while (note_set.pop(note))
		{
			if ((note_set.size() & 0xffff) == 0)
				check_stop();
			if (note.key < 128)
				notes_by_key[note.key].push(note);
			else
				other_events.push(note);
		}
		note_set = note_stream();

		struct visible_note
		{
			tick_t end;
			std::uint32_t track;
		};
		std::vector<visible_note> active;
		std::array<note_stream, 128> remapped;
		for (std::size_t key = 0; key < notes_by_key.size(); ++key)
		{
			auto& key_notes = notes_by_key[key];
			tick_t segment_start = 0;
			std::uint32_t segment_track = 0;
			std::uint8_t segment_velocity = 0;
			note_record next;
			bool has_next = key_notes.pop(next);
			std::size_t edges = 0;
			while (has_next || !active.empty())
			{
				if ((edges++ & 0xffff) == 0)
					check_stop();
				const auto tick =
				    !has_next || (!active.empty() && active.back().end < next.tick) ? active.back().end : next.tick;
				if (!active.empty() && active.back().end == tick)
					active.pop_back();

				// The last note to start owns this key. A covered note ending
				// before its replacement can never reappear. The remaining
				// stack has strictly decreasing end times, with the owner last.
				std::uint8_t max_velocity = 0;
				while (has_next && next.tick == tick)
				{
					const auto end = tick + next.length;
					while (!active.empty() && active.back().end <= end)
						active.pop_back();
					active.push_back({end, next.track});
					max_velocity = std::max(max_velocity, next.velocity);
					has_next = key_notes.pop(next);
				}

				const auto track = active.empty() ? 0 : active.back().track;
				const bool new_note_on = max_velocity && tick > segment_start;
				if (track != segment_track || new_note_on)
				{
					if (segment_track && tick > segment_start)
					{
						if (tick - segment_start > UINT32_MAX)
							throw std::runtime_error("Remapped note exceeds SAFOR's range.");
						remapped[key].push({segment_start, static_cast<std::uint32_t>(tick - segment_start),
						    segment_track, static_cast<std::uint8_t>(key), segment_velocity});
					}
					segment_start = tick;
					segment_track = track;
					// Match SAFOR's velocity for a revived note or a start at tick zero.
					segment_velocity = new_note_on ? max_velocity : 1;
				}
			}
		}

		// segments of a key never share a tick, so this restores (tick, key) order unambiguously
		std::vector<note_stream*> inputs;
		for (auto& key_notes : remapped)
			inputs.push_back(&key_notes);
		inputs.push_back(&other_events);

		note_set = merge(inputs, false);
	}

	static void push_vlq(tick_t delta, std::vector<std::uint8_t>& bytes)
	{
		if (delta > 0x0fffffff)
			throw std::runtime_error("Output delta exceeds the MIDI range.");
		if (delta >= (1 << 21))
			bytes.push_back(static_cast<std::uint8_t>((delta >> 21) | 0x80));
		if (delta >= (1 << 14))
			bytes.push_back(static_cast<std::uint8_t>((delta >> 14) | 0x80));
		if (delta >= (1 << 7))
			bytes.push_back(static_cast<std::uint8_t>((delta >> 7) | 0x80));
		bytes.push_back(delta & 0x7f);
	}

	// Converts the notes of a single track back to MIDI events and writes them out.
	// Note offs wait in a heap until their tick comes, which gives the same event order
	// the old per-track multisets had: by tick, then by the order the events were added in.
	void write_track(note_stream& notes, std::ostream& fout)
	{
		struct note_off_event
		{
			tick_t tick;
			std::size_t order;
			std::uint8_t status;
			std::uint8_t key;
		};

		// std heap keeps the "largest" element on top, so this puts the earliest note off there
		const auto later = [](const note_off_event& a, const note_off_event& b)
		{
			if (a.tick != b.tick)
				return a.tick > b.tick;

			return a.order > b.order;
		};

		constexpr std::size_t flush_size = 1 << 20;

		std::vector<note_off_event> note_offs;
		std::vector<std::uint8_t> track_data;
		tick_t previous_tick = 0;
		std::uint64_t track_size = 0;

		const auto flush = [&]()
		{
			check_stop();
			fout.write(reinterpret_cast<const char*>(track_data.data()), track_data.size());
			track_size += track_data.size();
			track_data.clear();
		};

		const auto push_delta = [&](tick_t tick)
		{
			push_vlq(tick - previous_tick, track_data);
			previous_tick = tick;
		};

		const auto push_note_offs = [&](tick_t until)
		{
			while (!note_offs.empty() && note_offs.front().tick <= until)
			{
				std::ranges::pop_heap(note_offs, later);
				const auto& note_off = note_offs.back();

				push_delta(note_off.tick);
				track_data.push_back(note_off.status);
				track_data.push_back(note_off.key);
				track_data.push_back(0x40);

				note_offs.pop_back();
				if (track_data.size() >= flush_size)
					flush();
			}
		};

		// the size is not known yet, it gets patched in at the end
		const auto header_pos = fout.tellp();
		fout.write("MTrk\0\0\0\0", 8);

		std::size_t order = 0;
		note_record note;
		while (notes.pop(note))
		{
			push_note_offs(note.tick);
			push_delta(note.tick);

			if (note.key == tempo_key)
			{
				track_data.push_back(0xFF);
				track_data.push_back(0x51);
				track_data.push_back(0x03);
				track_data.push_back((note.length & 0xFF0000) >> 16);
				track_data.push_back((note.length & 0xFF00) >> 8);
				track_data.push_back(note.length & 0xFF);
			}
			else
			{
				const std::uint8_t channel = note.track & 0xF;

				track_data.push_back(0x90 | channel);
				track_data.push_back(note.key);
				track_data.push_back(note.velocity);

				note_offs.push_back(
				    {note.tick + note.length, order++, static_cast<std::uint8_t>(0x80 | channel), note.key});
				std::ranges::push_heap(note_offs, later);
			}

			if (track_data.size() >= flush_size)
				flush();
		}

		push_note_offs(std::numeric_limits<tick_t>::max());

		track_data.push_back(0x00);
		track_data.push_back(0xFF);
		track_data.push_back(0x2F);
		track_data.push_back(0x00);
		flush();

		if (track_size > UINT32_MAX)
			throw std::runtime_error("Output track exceeds the MIDI chunk size limit.");
		const auto end_pos = fout.tellp();
		fout.seekp(header_pos + static_cast<std::streamoff>(4));
		write_be(fout, static_cast<std::uint32_t>(track_size), 4);
		fout.seekp(end_pos);
	}

	void write_midi(std::ostream& file)
	{
		std::vector<std::unique_ptr<note_stream>> tracks;
		std::uint32_t count = 0;
		note_record note;
		while (note_set.pop(note))
		{
			if ((note_set.size() & 0xffff) == 0)
				check_stop();
			if (note.track >= tracks.size())
				tracks.resize(note.track + 1);
			auto& track = tracks[note.track];
			if (!track)
			{
				if (++count > UINT16_MAX)
					throw std::runtime_error("Too many MIDI tracks after splitting by channel.");
				track = std::make_unique<note_stream>();
			}
			track->push(note);
			stats.output_notes += note.key != tempo_key;
		}
		note_set = {};

		// A completely filtered file still needs one track with an end marker.
		if (!count)
		{
			tracks.push_back(std::make_unique<note_stream>());
			count = 1;
		}
		file.write("MThd\0\0\0\6\0\1", 10);
		write_be(file, count, 2);
		write_be(file, division, 2);
		for (auto& track : tracks)
			if (track)
			{
				write_track(*track, file);
				track.reset();
			}
	}
};
}

result process(const std::filesystem::path& input, const std::filesystem::path& output, options settings,
    std::stop_token stop, const std::function<void(const char*)>& progress)
{
	if (settings.operation == mode::velocity && settings.minimum_velocity > 127)
		throw std::invalid_argument("Minimum velocity must be in 0..127.");
	if (output.empty() || (std::filesystem::exists(output) && std::filesystem::equivalent(input, output)))
		throw std::invalid_argument("Choose a different output MIDI.");

	worker job{settings, stop};
	const auto stage = [&](const char* name)
	{
		job.check_stop();
		if (progress)
			progress(name);
	};

	stage("SAFOR - reading MIDI");
	job.read_midi(input);
	stage("SAFOR - merging notes");
	job.flush_chunk();
	if (!job.runs.empty())
		job.compact();
	std::vector<note_record>().swap(job.chunk);
	std::vector<note_record>().swap(job.chunk_buffer);
	if (settings.operation == mode::sustains)
	{
		stage("SAFOR - removing sustains");
		job.notes_remapping();
	}

	stage("SAFOR - writing MIDI");
	auto temporary = output;
	temporary += ".safor-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp";
	const HANDLE reserved =
	    CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (reserved == INVALID_HANDLE_VALUE)
		throw std::runtime_error("Cannot create a temporary MIDI next to the output.");
	CloseHandle(reserved);
	try
	{
		std::ofstream file;
		file.exceptions(std::ios::failbit | std::ios::badbit);
		file.open(temporary, std::ios::binary);
		job.write_midi(file);
		file.close();
		job.check_stop();
		if (!MoveFileExW(temporary.c_str(), output.c_str(), MOVEFILE_REPLACE_EXISTING))
			throw std::runtime_error("Cannot install the completed SAFOR output.");
	}
	catch (...)
	{
		DeleteFileW(temporary.c_str());
		throw;
	}
	return job.stats;
}
}
