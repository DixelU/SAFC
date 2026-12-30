#include "midi_diagnostics.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <buffered_file_reader.h>
#include <memory_mapped_file_reader.h>

namespace safc::midi_diagnostics
{
const char* name(severity level) noexcept
{
	switch (level)
	{
	case severity::error: return "Error";
	case severity::warning: return "Warning";
	default: return "Info";
	}
}

const char* name(issue code) noexcept
{
	switch (code)
	{
	case issue::invalid_header: return "Invalid MIDI header";
	case issue::invalid_format: return "Invalid MIDI format";
	case issue::invalid_division: return "Invalid time division";
	case issue::track_count: return "Track count mismatch";
	case issue::unexpected_bytes: return "Unexpected file data";
	case issue::track_length: return "Track length mismatch";
	case issue::missing_eot: return "Missing end of track";
	case issue::early_eot: return "Early end of track";
	case issue::invalid_vlq: return "Invalid variable-length quantity";
	case issue::invalid_status: return "Invalid status";
	case issue::invalid_data: return "Invalid data byte";
	case issue::missing_status: return "Missing status";
	case issue::legacy_running_status: return "Running status after meta or SysEx";
	case issue::missing_delta: return "Possible missing delta";
	case issue::meta_length: return "Unexpected meta length";
	case issue::truncated_event: return "Truncated event";
	case issue::invalid_tempo: return "Invalid tempo";
	case issue::zero_run: return "Long run of zeros";
	case issue::gap: return "Undecoded track data";
	case issue::unmatched_off: return "Unmatched note-off";
	case issue::open_notes: return "Notes left open";
	case issue::search_limit: return "Search limit reached";
	}
	return "Unknown";
}

namespace
{
using byte = std::uint8_t;
using pos = std::uint64_t;
using std::to_string;
constexpr auto error = severity::error;
constexpr auto warning = severity::warning;

// A whole-file mapping is cheap on x64. Keep absolute positions even if a
// 32-bit build needs a moving window. Never retain pointers across a refill.
struct source
{
	std::span<const byte> data;
	pos size;
	dixelu::buffered_file_reader* file = nullptr;
	std::vector<std::byte> window;
	pos base = 0;

	byte operator[](pos at)
	{
		if (at - base >= data.size()) [[unlikely]]
		{
			if (!file || at >= size)
				throw std::out_of_range("MIDI diagnostic read outside input");
			base = at > 4096 ? at - 4096 : 0;
			if (!file->seek(base))
				throw std::runtime_error("Cannot seek MIDI input");
			const auto count = file->read(window);
			if (count != (std::min)(size - base, pos(window.size())))
				throw std::runtime_error("Cannot read MIDI input");
			data = {reinterpret_cast<const byte*>(window.data()), count};
		}
		return data[static_cast<std::size_t>(at - base)];
	}

	std::uint32_t be(pos at, int count = 4)
	{
		std::uint32_t n = 0;
		for (int i = 0; i < count; ++i)
			n = (n << 8) | (*this)[at + i];
		return n;
	}

	bool track_at(pos at)
	{
		return size - at >= 8 && (*this)[at] == 'M' && be(at) == 0x4d54726b;
	}

	std::string hex(pos at)
	{
		constexpr char digits[] = "0123456789ABCDEF";
		std::string text;
		for (pos i = at > 8 ? at - 8 : 0; i < size && i < at + 9; ++i)
		{
			const auto value = (*this)[i];
			if (!text.empty()) text += ' ';
			if (i == at) text += '[';
			text += digits[value >> 4];
			text += digits[value & 15];
			if (i == at) text += ']';
		}
		if (at == size) text += " [EOF]";
		return text;
	}
};

// The same bounded decoder handles ordinary events and speculative reads.
// Speculation never updates the report, the running status or the note counts.
struct event
{
	pos start, next, field = 0, payload = 0;
	std::uint32_t delta = 0, length = 0;
	byte status = 0, first = 0, second = 0;
	bool running = false;
	std::optional<issue> fault;

	bool eot() const { return status == 0xff && first == 0x2f; }
	byte following_status() const { return status < 0xf0 ? status : 0; }
	int expected() const
	{
		if (status != 0xff) return -1;
		switch (first)
		{
		case 0x00: return 2;
		case 0x20: case 0x21: return 1;
		case 0x2f: return 0;
		case 0x51: return 3;
		case 0x54: return 5;
		case 0x58: return 4;
		case 0x59: return 2;
		default: return -1;
		}
	}
};

bool vlq(source& in, pos& p, pos end, std::uint32_t& value)
{
	for (int i = 0; i != 4 && p < end; ++i)
	{
		const auto b = in[p++];
		value = (value << 7) | (b & 127);
		if (b < 128) return true;
	}
	return false;
}

event decode(source& in, pos start, pos end, byte running, bool omit_delta = false)
{
	event e{start, start};
	auto& p = e.next;
	const auto fail = [&](issue code, pos at)
	{
		e.field = at;
		e.fault = code;
		return e;
	};
	if (!omit_delta && !vlq(in, p, end, e.delta))
		return fail(issue::invalid_vlq, start);
	if (p == end)
		return fail(issue::truncated_event, p);

	e.status = in[p];
	if (e.status < 128)
	{
		if (!running) return fail(issue::missing_status, p);
		e.status = running;
		e.running = true;
	}
	else
		++p;

	if (e.status < 0xf0)
	{
		if (p == end) return fail(issue::truncated_event, p);
		e.first = in[p++];
		if (e.first >= 128) return fail(issue::invalid_data, p - 1);
		if ((e.status & 0xe0) != 0xc0)
		{
			if (p == end) return fail(issue::truncated_event, p);
			e.second = in[p++];
			if (e.second >= 128) return fail(issue::invalid_data, p - 1);
		}
		return e;
	}

	if (e.status == 0xff)
	{
		if (p == end) return fail(issue::truncated_event, p);
		e.first = in[p++];
		if (e.first >= 128) return fail(issue::invalid_data, p - 1);
	}
	else if (e.status != 0xf0 && e.status != 0xf7)
		return fail(issue::invalid_status, p - 1);
	e.field = p;
	if (!vlq(in, p, end, e.length))
		return fail(issue::invalid_vlq, e.field);
	e.payload = p;
	if (e.length > end - p)
		return fail(issue::truncated_event, e.field);
	p += e.length;
	return e;
}

struct probe
{
	pos end;
	unsigned events = 0, explicit_events = 0;
	bool anchored = false;
	bool failed = false;

	bool plausible() const { return anchored || (events >= 4 && explicit_events >= 2); }
};

struct inspector
{
	source& in;
	const options& settings;
	report result;
	std::array<unsigned, static_cast<unsigned>(issue::search_limit) + 1> examples{};
	pos tick = 0, progress = 0;
	bool known = true;
	std::uint32_t track = 0;
	pos limit = 0;
	unsigned budget = 0;

	void check(pos p)
	{
		if (settings.stop.stop_requested())
			throw std::runtime_error("MIDI diagnostics cancelled");
		if (settings.progress && (p >= progress + 65536 || p == in.size))
		{
			progress = p;
			settings.progress(p, in.size);
		}
	}

	void add(issue code, severity level, pos at, std::string message,
		std::optional<pos> detected = {}, std::optional<pos> resume = {},
		std::optional<byte> corrected_length = {})
	{
		if (level == error) ++result.errors;
		if (level == warning) ++result.warnings;
		auto& count = examples[static_cast<unsigned>(code)];
		if (count >= 128)
		{
			++result.omitted;
			return;
		}
		++count;
		result.findings.push_back({code, level, track, at, detected.value_or(at), tick, known,
			resume, std::move(message), in.hex(at), corrected_length});
	}

	// Require independent evidence for a restart. Running data alone can make
	// arbitrary stretches of garbage look like a perfectly legal track.
	probe look_ahead(pos p, byte running)
	{
		const auto start = p;
		probe r{p};
		while (p < limit && r.events < 64 && p - start < 4096 && budget)
		{
			--budget;
			const auto e = decode(in, p, limit, running);
			if (e.fault)
			{
				r.end = e.field;
				r.failed = true;
				break;
			}
			if (e.expected() >= 0 && e.length != static_cast<unsigned>(e.expected()))
				break;
			++r.events;
			if (!e.running) ++r.explicit_events;
			r.end = p = e.next;
			if (e.eot())
			{
				r.anchored = p == limit || in.track_at(p);
				break;
			}
			running = e.following_status();
		}
		if (p == limit && !r.anchored) r.failed = true;
		return r;
	}

	// Keep the declared payload if it has a coherent continuation. An
	// extension is not evidence that a writer swallowed the following event.
	void check_length(event& e)
	{
		const auto expected = e.expected();
		if (!e.payload || expected < 0 || static_cast<unsigned>(expected) == e.length)
			return;
		const auto nominal = static_cast<unsigned>(expected);
		const auto detail = (e.first == 0x51 ? std::string("Tempo") : "Meta event " + to_string(e.first))
			+ " declares " + to_string(e.length)
			+ " payload bytes, normally " + to_string(nominal) + ". ";
		const bool fits = nominal <= limit - e.payload;
		const auto declared = e.fault ? probe{limit} : look_ahead(e.next, 0);
		// Reaching the lookahead limit is not a failure. The declared
		// interpretation must actually break before offering a correction.
		if (fits && (e.fault || declared.failed) && !declared.plausible())
		{
			const auto next = e.payload + nominal;
			const auto other = look_ahead(next, 0);
			if (other.plausible() || (e.eot() && next == limit))
			{
				add(issue::meta_length, error, e.field,
					detail + "Using " + to_string(nominal) + " for inspection restores alignment. "
					+ to_string(other.events) + " following events checked"
					+ (other.anchored ? " through the track end." : "."), declared.end, next,
					!e.eot() && e.payload == e.field + 1 && budget
						? std::optional<byte>(static_cast<byte>(nominal)) : std::nullopt);
				e.next = next;
				e.length = nominal;
				e.fault.reset();
				return;
			}
		}
		add(issue::meta_length, e.length < nominal || e.eot() || e.fault ? error : warning,
			e.field, detail + (e.fault ? "Payload crosses the track boundary." : "Kept the declared boundary."));
	}

	// Hold a few events until their alignment is known. A status swallowed by
	// a delta can look like a perfectly valid running event until a later byte.
	std::array<event, 8> pending{};
	unsigned head = 0, count = 0;
	std::array<pos, 16 * 128> notes{};
	pos held = 0;

	void commit(const event& e)
	{
		++result.events;
		if (e.running) ++result.running_events;
		if (e.status == 0xff && e.first == 0x51 && e.length >= 3 && !in.be(e.payload, 3))
			add(issue::invalid_tempo, error, e.payload, "Tempo is zero microseconds per quarter note.");
		if ((e.status & 0xe0) == 0x80)
		{
			const auto channel = e.status & 15;
			auto& depth = notes[channel * 128 + e.first];
			if ((e.status & 0x10) && e.second)
			{
				++depth;
				++held;
				++result.note_ons;
			}
			else if (depth)
			{
				--depth;
				--held;
			}
			else
				add(issue::unmatched_off, warning, e.start, "No matching note-on in this segment for channel "
					+ to_string(channel + 1) + ", key " + to_string(e.first) + ".");
		}
		tick += e.delta;
	}

	void flush(unsigned n)
	{
		while (n--)
		{
			commit(pending[head]);
			head = (head + 1) % pending.size();
			--count;
		}
	}

	void finish_segment(pos end)
	{
		flush(count);
		if (held)
		{
			add(issue::open_notes, warning, end, to_string(held) + " note-ons remain unmatched at this boundary.");
			notes.fill(0);
			held = 0;
		}
	}

	// Only suggest an omitted delta when an explicit event and its suffix
	// explain the bytes. Do not silently treat an unknown wait as zero ticks.
	bool try_delta(event& bad)
	{
		std::optional<event> candidate;
		unsigned keep = 0;
		for (unsigned i = 0; i <= count; ++i)
		{
			const auto& e = i == count ? bad : pending[(head + i) % pending.size()];
			if (in[e.start] < 0x80 || (i != count && !e.running))
				continue;
			const auto attempt = decode(in, e.start, limit, 0, true);
			if (attempt.fault || (attempt.expected() >= 0 && attempt.length != unsigned(attempt.expected())))
				continue;
			const auto suffix = look_ahead(attempt.next, attempt.following_status());
			if ((!attempt.eot() && suffix.plausible() && suffix.end > bad.field)
				|| (attempt.eot() && attempt.next == limit))
			{
				if (candidate) return false; // Multiple possible realignments.
				keep = i;
				candidate = attempt;
			}
		}
		if (!candidate) return false;
		flush(keep);
		count = 0;
		add(issue::missing_delta, error, candidate->start,
			"An explicit event fits here without a delta. The original wait is unknown. "
			"Subsequent ticks are relative to this event.", bad.field, candidate->next);
		bad = *candidate;
		known = false;
		tick = 0;
		return true;
	}

	bool try_legacy(event& bad, byte previous)
	{
		if (bad.fault != issue::missing_status || !previous) return false;
		const auto attempt = decode(in, bad.start, limit, previous);
		if (attempt.fault || !look_ahead(attempt.next, previous).plausible()) return false;
		flush(count);
		add(issue::legacy_running_status, error, bad.field,
			"The preceding meta or SysEx event cleared running status. Reusing the last channel status ("
			+ to_string(previous) + ") allows decoding to continue.", {}, attempt.next);
		bad = attempt;
		return true;
	}

	pos restart(pos start)
	{
		// Scan once through the damage. Avoid spending the probe budget on
		// every byte in a sector of uniform data or on implicit statuses.
		for (pos p = start + 1; p < limit && budget; ++p)
		{
			if (!(p & 4095)) check(p);
			if (in[p] == 'M' && verified_track(p))
			{
				limit = p;
				break;
			}
			pos status = p;
			std::uint32_t delta = 0;
			if (!vlq(in, status, limit, delta) || status == limit || in[status] < 128)
				continue;
			const auto candidate = look_ahead(p, 0);
			if (candidate.plausible())
				return p;
		}
		if (!budget)
			add(issue::search_limit, warning, start,
				"Stopped testing continuations for this track after reaching the probe limit.");
		return limit;
	}

	pos skip(const event& bad)
	{
		finish_segment(bad.start);
		const char* detail;
		switch (*bad.fault)
		{
		case issue::invalid_vlq: detail = "A delta or length did not terminate within four bytes."; break;
		case issue::invalid_status: detail = "This system status cannot start a MIDI file event."; break;
		case issue::invalid_data: detail = "The high bit is set where a seven-bit data byte was expected."; break;
		case issue::missing_status: detail = "A data byte needs a channel status, but none is active."; break;
		default: detail = "The event does not fit in the available track data."; break;
		}
		add(*bad.fault, error, bad.field, detail);
		const auto resume = restart(bad.start);
		result.skipped_bytes += resume - bad.start;
		add(issue::gap, error, bad.start, to_string(resume - bad.start) + " bytes could not be decoded. "
			+ (resume == limit ? "No reliable continuation found." :
				"Resumed at a possible event boundary. Subsequent ticks are relative to the gap."),
			bad.field, resume == limit ? std::nullopt : std::optional<pos>(resume));
		known = false;
		tick = 0;
		return resume;
	}

	// Only expand a suspect track extent if the declared boundary is not
	// backed by another chunk or EOF. Stay inside the file in either case.
	bool chunk_at(pos p)
	{
		if (p == in.size || in.track_at(p)) return true;
		if (in.size - p < 8) return false;
		for (int i = 0; i < 4; ++i)
			if (in[p + i] < 32 || in[p + i] > 126) return false;
		return in.be(p + 4) <= in.size - p - 8;
	}

	// Outside the normal chunk walk a signature might be text or junk.
	// Require both a plausible size and a trailing end marker before
	// abandoning the rest of a damaged track for it.
	bool verified_track(pos p)
	{
		if (!in.track_at(p)) return false;
		const pos length = in.be(p + 4);
		if (length < 4 || length > in.size - p - 8) return false;
		const auto next = p + 8 + length;
		return in.be(next - 3, 3) == 0xff2f00 && chunk_at(next);
	}

	pos read_track(pos header)
	{
		const pos body = header + 8;
		const auto length = in.be(header + 4);
		const bool bounded = length <= in.size - body && chunk_at(body + length);
		limit = bounded ? body + length : in.size;
		track = ++result.tracks;
		tick = 0;
		known = true;
		budget = 65536;
		byte running = 0, previous = 0;
		bool ended = false;
		pos p = body, zeros_end = body;
		while (p < limit)
		{
			check(p);
			if (!bounded && in.track_at(p)) break;
			if (p >= zeros_end && !in[p] && limit - p >= 512 && !in[p + 511])
			{
				zeros_end = p;
				while (zeros_end < limit && !in[zeros_end])
				{
					if (!(zeros_end & 4095)) check(zeros_end);
					++zeros_end;
				}
				if (zeros_end - p >= 512)
				{
					flush(count);
					add(issue::zero_run, warning, p, to_string(zeros_end - p)
						+ " consecutive zero bytes. Running status may make this valid data.");
				}
			}

			auto e = decode(in, p, limit, running);
			if (e.status >= 0xf0)
			{
				flush(count);
				check_length(e);
			}
			if (e.fault && !try_delta(e) && !try_legacy(e, previous))
			{
				p = skip(e);
				running = previous = 0;
				continue;
			}

			if (count == pending.size()) flush(1);
			pending[(head + count++) % pending.size()] = e;
			p = e.next;
			running = e.following_status();
			if (running) previous = running;
			if (!e.eot()) continue;

			ended = true;
			flush(count);
			if (!bounded || p == limit) break;
			if (limit - p == 4 && in.be(p) == 0x00ff2f00)
			{
				add(issue::early_eot, warning, p, "A second end-of-track marker follows the first.");
				p = limit;
				break;
			}
			if (in.track_at(p)) break;
			add(issue::early_eot, error, e.start, "Data follows the end marker inside this track. "
				"Continuing inspection of the remaining bytes.", {}, p);
			ended = false;
		}
		finish_segment(p);
		if (!ended)
			add(issue::missing_eot, error, p, "The track ended without a complete end-of-track event.");
		if (p - body != length)
			add(issue::track_length, error, header + 4, "The track declares " + to_string(length)
				+ " bytes. Inspection found " + to_string(p - body) + ".", p);
		track = 0;
		known = true;
		tick = 0;
		return p;
	}

	void scan()
	{
		check(0);
		result.bytes = in.size;
		if (in.size < 14 || in.be(0) != 0x4d546864)
		{
			add(issue::invalid_header, error, 0, "Expected an MThd header and at least 14 bytes.");
			return;
		}
		const auto length = in.be(4);
		pos p = 14;
		if (length < 6 || length > in.size - 8 || (length != 6 && in.track_at(14)))
			add(issue::invalid_header, error, 4, "Header size conflicts with the file layout. Trying byte 14.");
		else
			p = 8 + pos(length);
		result.format = static_cast<std::uint16_t>(in.be(8, 2));
		result.declared_tracks = static_cast<std::uint16_t>(in.be(10, 2));
		result.division = static_cast<std::uint16_t>(in.be(12, 2));
		if (result.format > 2)
			add(issue::invalid_format, error, 8, "Supported file formats are 0, 1 and 2.");
		const auto fps = 256 - (result.division >> 8);
		if (!result.division || ((result.division & 0x8000) && (!(result.division & 255)
			|| (fps != 24 && fps != 25 && fps != 29 && fps != 30))))
			add(issue::invalid_division, error, 12, "Expected nonzero PPQN or a valid SMPTE time division.");

		while (p < in.size)
		{
			check(p);
			if (in.track_at(p))
				p = read_track(p);
			else if (chunk_at(p))
				p += 8 + pos(in.be(p + 4)); // Unknown chunk, skip its opaque payload.
			else
			{
				const auto start = p;
				do
				{
					++p;
					if (!(p & 4095)) check(p);
				} while (p < in.size && !in.track_at(p));
				result.skipped_bytes += p - start;
				add(issue::unexpected_bytes, error, start, to_string(p - start) + " bytes outside a valid chunk.");
			}
		}
		if (!result.tracks || result.declared_tracks != result.tracks || (!result.format && result.tracks != 1))
			add(issue::track_count, error, 10, "Header declares " + to_string(result.declared_tracks)
				+ " tracks. Found " + to_string(result.tracks)
				+ (result.format ? "." : ". Format 0 requires exactly one track."));
		check(in.size);
	}
};

report run(source& input, const options& settings)
{
	inspector job{input, settings};
	job.scan();
	return std::move(job.result);
}
}

report inspect(std::span<const std::uint8_t> bytes, const options& settings)
{
	source input{bytes, bytes.size()};
	return run(input, settings);
}

report inspect_file(const std::filesystem::path& path, const options& settings)
{
	const auto modified = std::filesystem::last_write_time(path);
	dixelu::memory_mapped_file_reader mapping(path);
	report result;
	if (mapping)
		result = inspect({reinterpret_cast<const byte*>(mapping.data()), mapping.bytes().size()}, settings);
	else
	{
		dixelu::buffered_file_reader file(path);
		if (!file)
			throw std::system_error(file.last_error(), "Cannot read MIDI input");
		source input{{}, file.size(), &file, std::vector<std::byte>(1 << 20)};
		result = run(input, settings);
	}
	if (modified != std::filesystem::last_write_time(path))
		throw std::runtime_error("The input changed during inspection.");
	result.modified = modified;
	return result;
}

bool report::repairable() const
{
	if (!errors || skipped_bytes || omitted) return false;
	return std::count_if(findings.begin(), findings.end(), [](const finding& f)
	{
		return f.level == error && f.code == issue::meta_length && f.corrected_length;
	}) == static_cast<std::ptrdiff_t>(errors);
}

void save_corrected_copy(const std::filesystem::path& input, const std::filesystem::path& output,
	const report& reviewed, const options& settings)
{
	namespace fs = std::filesystem;
	if (!reviewed.repairable())
		throw std::invalid_argument("A complete set of supported corrections is required.");
	if (output.empty() || fs::exists(output))
		throw std::invalid_argument("Choose a new output file. Existing files cannot be replaced.");

	// Re-run the decoder on the same handle we copy from. Never use arbitrary
	// offsets supplied by the UI and never buffer a whole track in memory.
	dixelu::buffered_file_reader file(input);
	if (!file) throw std::system_error(file.last_error(), "Cannot reopen MIDI input");
	source src{{}, file.size(), &file, std::vector<std::byte>(1 << 20)};
	const auto stage = [&](int index)
	{
		return options{settings.stop, [&, index](pos done, pos total)
		{
			if (settings.progress) settings.progress(index * total + done, 3 * total);
		}};
	};
	auto current = run(src, stage(0));
	current.modified = fs::last_write_time(input);
	if (current != reviewed || !file.seek(0))
		throw std::runtime_error("The input or the findings changed. Inspect the file again.");

	auto temporary = output;
	temporary += ".safc-" + to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp";
	std::ofstream out(temporary, std::ios::binary | std::ios::noreplace);
	if (!out) throw std::runtime_error("Cannot create a temporary MIDI next to the destination.");
	try
	{
		out.exceptions(std::ios::badbit | std::ios::failbit);
		auto change = current.findings.begin();
		const auto copying = stage(1);
		while (file.position() < file.size())
		{
			if (settings.stop.stop_requested()) throw std::runtime_error("Correction cancelled.");
			const auto base = file.position();
			const auto count = file.read(src.window);
			if (!count || file.failed()) throw std::runtime_error("Cannot read MIDI input.");
			while (change != current.findings.end() && change->offset < file.position())
			{
				if (change->corrected_length)
					src.window.at(static_cast<std::size_t>(change->offset - base)) = std::byte(*change->corrected_length);
				++change;
			}
			out.write(reinterpret_cast<const char*>(src.window.data()), count);
			copying.progress(file.position(), file.size());
		}
		out.close();
		// Every virtual realignment produces an error, so a zero-error scan
		// also proves no speculation was needed to parse the corrected copy.
		const auto verified = inspect_file(temporary, stage(2));
		if (verified.errors || verified.bytes != current.bytes || verified.events != current.events ||
			verified.tracks != current.tracks || verified.note_ons != current.note_ons ||
			verified.warnings != current.warnings || fs::last_write_time(input) != current.modified)
			throw std::runtime_error("Corrected MIDI failed verification. No copy was saved.");
		if (settings.stop.stop_requested()) throw std::runtime_error("Correction cancelled.");
#ifdef _WIN32
		if (!MoveFileW(temporary.c_str(), output.c_str()))
			throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Cannot publish corrected MIDI");
#else
		fs::create_hard_link(temporary, output);
		std::error_code ec;
		fs::remove(temporary, ec);
#endif
	}
	catch (...)
	{
		out.exceptions(std::ios::goodbit);
		out.close();
		std::error_code ec;
		fs::remove(temporary, ec);
		throw;
	}
}
}
