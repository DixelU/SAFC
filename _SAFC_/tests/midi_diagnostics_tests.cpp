#include "../SAFC_InnerModules/midi_diagnostics.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
namespace diag = safc::midi_diagnostics;
namespace fs = std::filesystem;
using diag::inspect;
using diag::issue;
using diag::severity;
using bytes = std::vector<std::uint8_t>;

void require(bool condition, const char* reason)
{
	if (!condition)
		throw std::runtime_error(reason);
}

void must_fail(auto attempt, const char* reason)
{
	try
	{
		attempt();
	}
	catch (const std::exception&)
	{
		return;
	}
	throw std::runtime_error(reason);
}

void write_fixture(const fs::path& path, const bytes& data)
{
	std::ofstream file(path, std::ios::binary);
	file.exceptions(std::ios::badbit | std::ios::failbit);
	file.write(reinterpret_cast<const char*>(data.data()), data.size());
}

bytes read_fixture(const fs::path& path)
{
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), {}};
}

diag::finding expect(const diag::report& report, issue code, severity level = severity::error)
{
	for (const auto& finding : report.findings)
		if (finding.code == code && finding.level == level)
			return finding;
	std::string message = std::string("Expected ") + diag::name(level) + " " + diag::name(code) + ". Got";
	for (const auto& finding : report.findings)
		message += " " + std::string(diag::name(finding.level)) + " " + diag::name(finding.code) +
		    "@" + std::to_string(finding.offset);
	throw std::runtime_error(message);
}

constexpr std::size_t body = 14 + 8; // File offset of the first track's first delta.

// Start with complete chunks, then mutate the body, header, or declared length independently.
bytes midi(std::initializer_list<bytes> tracks)
{
	bytes file{'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, static_cast<std::uint8_t>(tracks.size()), 1, 0xe0};
	for (const auto& track : tracks)
	{
		file.insert(file.end(), {'M', 'T', 'r', 'k'});
		for (int shift = 24; shift >= 0; shift -= 8)
			file.push_back(static_cast<std::uint8_t>((track.size() + 4) >> shift));
		file.insert(file.end(), track.begin(), track.end());
		file.insert(file.end(), {0, 0xff, 0x2f, 0});
	}
	return file;
}

void valid_events()
{
	const auto source = midi({
	    {0, 0xff, 0x51, 3, 7, 0xa1, 0x20,
	        // Signature-like bytes inside bounded payloads must never change track boundaries.
	        0, 0xff, 0x7f, 12, 'M', 'T', 'r', 'k', 0, 0, 0, 4, 0, 0xff, 0x2f, 0,
	        0, 0xf0, 2, 0x7e, 0xf7, 0, 0xf7, 4, 0, 0xff, 0x2f, 0},
	    {0, 0xc2, 5, 0, 6, 0, 0xd2, 64, 0, 0xb2, 7, 127, 0, 0xe2, 0, 64,
	        0, 0x92, 60, 100, 0, 60, 80, 0x81, 0, 60, 0, 0, 0xa2, 60, 50, 0, 0x82, 60, 64}});
	const auto result = inspect(source);
	require(!result.errors && !result.warnings && !result.skipped_bytes && result.bytes == source.size(),
	    "Well-formed events or payloads reported as damaged.");
	require(result.format == 1 && result.division == 480 && result.declared_tracks == 2 && result.tracks == 2,
	    "Incorrect file summary.");
	require(result.events == 16 && result.note_ons == 2 && result.running_events == 3,
	    "Unexpected channel, running-status, note-on or EOT counts.");

	auto smpte = midi({{0xff, 0xff, 0xff, 0x7f, 0xc0, 1}});
	smpte[12] = 0xe7; // -25 frames per second, 40 ticks per frame.
	smpte[13] = 40;
	require(!inspect(smpte).errors, "Valid SMPTE division or maximum four-byte delta rejected.");

	bytes zeros{0, 0xb0, 1, 64};
	zeros.insert(zeros.end(), 4096 * 3, 0); // 4096 legitimate zero-delta bank selects.
	const auto dense = inspect(midi({zeros}));
	expect(dense, issue::zero_run, severity::warning);
	require(!dense.errors && !dense.skipped_bytes && dense.events == 4098 && dense.running_events == 4096,
	    "A long run of legal zeros was discarded or changed.");
}

void headers_and_chunks()
{
	const auto original = midi({{0, 0xb0, 7, 100}, {0, 0xc1, 1}});
	auto file = original;
	file[0] = 'X';
	expect(inspect(file), issue::invalid_header);
	file = original;
	file[9] = 3;
	expect(inspect(file), issue::invalid_format);
	file = original;
	file[12] = file[13] = 0;
	expect(inspect(file), issue::invalid_division);
	file = original;
	file[11] = 1;
	const auto counts = inspect(file);
	expect(counts, issue::track_count);
	require(counts.tracks == 2, "Declared count hid a later track.");

	for (auto length : {6, 10}) // True size is eight bytes.
	{
		file = original;
		file[body - 1] = static_cast<std::uint8_t>(length);
		const auto result = inspect(file);
		expect(result, issue::track_length);
		require(result.tracks == 2, "Bad chunk length swallowed the next track.");
	}
	file = original;
	file.erase(file.begin() + body + 4, file.begin() + body + 8);
	file[body - 1] = 4;
	const auto missing = inspect(file);
	expect(missing, issue::missing_eot);
	require(missing.tracks == 2, "Missing EOT hid the next track.");
	const auto redundant = inspect(midi({{0, 0xff, 0x2f, 0}}));
	expect(redundant, issue::early_eot, severity::warning);
	require(!redundant.errors, "Duplicate EOT should be a warning.");
}

void tempo_length(const fs::path& dir)
{
	const auto original = midi({{0, 0xff, 0x51, 3, 7, 0xa1, 0x20, 0, 0xb0, 7, 100}});
	auto source = original;
	source[body + 3] = 2; // Consuming two bytes leaves 0x20 as a spurious delta.
	const auto path = dir / "tempo-length.mid";
	write_fixture(path, source);
	const auto result = diag::inspect_file(path);
	const auto error = expect(result, issue::meta_length);
	require(error.track == 1 && error.offset == body + 3 && error.detected == body + 7 &&
	        error.resume == body + 7 && error.tick_known && error.tick == 0,
	    "Tempo length cause, downstream failure or realigned controller offset was lost.");
	require(error.context.find("[02]") != std::string::npos && !error.message.empty(),
	    "Tempo error needs marked input bytes and an explanation.");
	require(result.errors == 1 && result.events == 3 && !result.skipped_bytes,
	    "A virtual length correction must retain the following controller without cascaded errors.");
	require(error.corrected_length == 3 && result.repairable() && read_fixture(path) == source,
	    "Expected a read-only diagnosis offering a three-byte payload length.");
	const auto output = dir / "corrected-tempo.mid";
	std::stop_source cancel;
	cancel.request_stop();
	must_fail([&] { diag::save_corrected_copy(path, output, result, {.stop = cancel.get_token()}); },
	    "Cancelled repair unexpectedly succeeded.");
	require(!fs::exists(output), "Cancelled repair published an output.");

	diag::save_corrected_copy(path, output, result);
	require(read_fixture(output) == original, "Correction changed bytes outside the tempo length.");
	const auto corrected = diag::inspect_file(output);
	require(!corrected.errors && !corrected.warnings && !corrected.repairable() && corrected.events == 3,
	    "Corrected copy did not re-scan cleanly.");
	const auto existing = midi({{0, 0xc0, 42}});
	write_fixture(output, existing);
	must_fail([&] { diag::save_corrected_copy(path, path, result); }, "Repair allowed overwriting the input.");
	must_fail([&] { diag::save_corrected_copy(path, output, result); }, "Repair allowed overwriting an existing file.");
	require(read_fixture(path) == source && read_fixture(output) == existing, "Repair modified a protected file.");
	fs::remove(output);

	// Keep the same length fault and file size but change a controller after review.
	auto changed = source;
	++changed[body + 10];
	write_fixture(path, changed);
	must_fail([&] { diag::save_corrected_copy(path, output, result); }, "Stale review accepted after source change.");
	require(!fs::exists(output) && read_fixture(path) == changed, "Stale review touched the input or output.");
	write_fixture(path, source);

	// A longer declared payload with a valid continuation must keep its own boundary.
	const auto extended = inspect(midi({{0, 0xff, 0x51, 4, 7, 0xa1, 0x20, 1, 0, 0xc0, 1}}));
	expect(extended, issue::meta_length, severity::warning);
	require(!extended.errors && !extended.skipped_bytes && extended.events == 3 && !extended.repairable(),
	    "Coherent extended metadata was realigned unnecessarily.");
	expect(inspect(midi({{0, 0xff, 0x51, 3, 0, 0, 0}})), issue::invalid_tempo);
}

void unsafe_repairs(const fs::path& dir)
{
	const bytes tempo{0, 0xff, 0x51, 2, 7, 0xa1, 0x20, 0, 0xb0, 7, 100};
	const auto source = midi({tempo, {0, 0xf1, 0}});
	const auto input = dir / "mixed-damage.mid";
	const auto output = dir / "unsafe-copy.mid";
	write_fixture(input, source);
	const auto mixed = diag::inspect_file(input);
	expect(mixed, issue::meta_length);
	expect(mixed, issue::invalid_status);
	require(!mixed.repairable(), "A correctable tempo hid an unresolved error in another track.");
	must_fail([&] { diag::save_corrected_copy(input, output, mixed); }, "Unsafe repair was accepted.");
	require(!fs::exists(output) && read_fixture(input) == source, "Unsafe repair wrote MIDI data.");

	// A replacement must never leave a trailing byte of a multi-byte length.
	auto wide = tempo;
	wide.insert(wide.begin() + 3, 0x81);
	const auto multibyte = inspect(midi({wide}));
	require(multibyte.errors && !multibyte.repairable(), "Multi-byte length enabled a one-byte repair.");

	// Warnings may be omitted even when every error is correctable.
	bytes offs;
	for (int i = 0; i < 1024; ++i)
		offs.insert(offs.end(), {0, 0x80, 60, 0});
	const auto incomplete = inspect(midi({tempo, offs}));
	require(incomplete.omitted && incomplete.errors == 1 && !incomplete.repairable(),
	    "An incomplete report enabled repair.");

	// Extra payload bytes happen to decode as four explicit events. The
	// declared branch follows a large text event and reaches the probe
	// horizon without failing. This is not evidence for a substitution.
	bytes extended{0, 0xff, 0x51, 15, 7, 0xa1, 0x20};
	for (int i = 0; i < 4; ++i)
		extended.insert(extended.end(), {0, 0xc0, 42});
	extended.insert(extended.end(), {0, 0xff, 1, 0xa0, 0});
	extended.insert(extended.end(), 4096, 'X');
	const auto ambiguous = inspect(midi({extended}));
	require(!ambiguous.errors && !ambiguous.repairable() && ambiguous.events == 3,
	    "The probe horizon was mistaken for an invalid declared length.");
}

void multiple_corrections(const fs::path& dir)
{
	bytes track{0, 0xff, 0x51, 3, 7, 0xa1, 0x20, 0, 0xb0, 7, 100};
	bytes payload{0, 0xff, 1, 0xc0, 0x80, 0};
	payload.insert(payload.end(), 1 << 20, 'X');
	const auto clean = midi({track, payload, track});
	track[3] = 2;
	const auto damaged = midi({track, payload, track});
	const auto input = dir / "two-errors.mid";
	const auto output = dir / "two-fixed.mid";
	write_fixture(input, damaged);
	const auto report = diag::inspect_file(input);
	require(report.repairable() && report.errors == 2, "Missed one of two independent corrections.");
	std::stop_source cancel;
	diag::options opts{cancel.get_token(), [&](std::uint64_t done, std::uint64_t total)
	{
		if (done > total / 3) cancel.request_stop();
	}};
	must_fail([&] { diag::save_corrected_copy(input, output, report, opts); }, "Mid-copy cancellation ignored.");
	require(!fs::exists(output), "Cancelled copy published an incomplete destination.");
	diag::save_corrected_copy(input, output, report);
	require(read_fixture(output) == clean, "Corrections on opposite sides of a large payload changed other bytes.");
	fs::remove(output);
}

void in_track_faults()
{
	const bytes controllers{0, 0xb0, 7, 100, 0, 0xb0, 1, 50, 1, 0xb0, 2, 55, 1, 0xb0, 3, 60};
	auto damaged = controllers;
	damaged.erase(damaged.begin());
	const auto no_delta = inspect(midi({damaged}));
	const auto delta = expect(no_delta, issue::missing_delta);
	require(delta.offset == body && no_delta.events == 5, "Missing delta lost the first or later controller.");
	// The first misaligned event consumes the next delta as the last
	// parameter of a running controller. Only the following event fails.
	const auto delayed = inspect(midi({{0, 0xb0, 7, 100, 0xb0, 1, 64, 0, 37, 33, 0x81, 0, 0xb0, 3, 60}}));
	const auto rewound = expect(delayed, issue::missing_delta);
	require(rewound.offset == body + 4 && rewound.detected == body + 10 && delayed.events == 5 &&
	        delayed.running_events == 1 && !delayed.repairable() && !delayed.skipped_bytes,
	    "Failed to rewind a superficially valid running event before the error.");
	damaged = controllers;
	damaged.erase(damaged.begin() + 1);
	const auto no_status = inspect(midi({damaged}));
	expect(no_status, issue::missing_status);
	require(no_status.events >= 4, "Missing status lost the intact suffix.");

	const auto legacy = inspect(midi({{0, 0xb0, 1, 64, 0, 0xff, 1, 0, 0, 1, 32}}));
	expect(legacy, issue::legacy_running_status);
	require(legacy.events == 4 && !legacy.skipped_bytes, "Legacy status across a meta event lost a controller.");
	const auto new_track = inspect(midi({{0, 0xb0, 1, 64}, {0, 1, 32}}));
	require(expect(new_track, issue::missing_status).track == 2, "Running status leaked across track boundaries.");
	expect(inspect(midi({{0, 0xf1, 0}})), issue::invalid_status);
	expect(inspect(midi({{0, 0x90, 60, 0x80}})), issue::invalid_data);

	const auto imbalance = inspect(midi({{0, 0x90, 60, 100, 0, 0x81, 60, 0}}));
	expect(imbalance, issue::unmatched_off, severity::warning);
	expect(imbalance, issue::open_notes, severity::warning);
	require(!imbalance.errors, "Unmatched notes across channels were treated as parse failures.");
}

void sector_loss(std::size_t size, std::uint8_t fill)
{
	// No running status at the start of the hole. The four-byte delta at the
	// restart prevents stray leading 0xff bytes from being part of that delta.
	bytes track{5, 0xff, 1, 0};
	track.insert(track.end(), size, fill);
	track.insert(track.end(), {0x81, 0x80, 0x80, 1, 0xb0, 1, 2, 1, 0xb0, 2, 3, 1, 0xb0, 3, 4,
	    1, 0xb0, 4, 5, 1, 0x80, 60, 0});
	const auto result = inspect(midi({track, {0, 0x90, 61, 100, 1, 61, 0, 1, 0x80, 62, 0}}));
	const auto gap = expect(result, issue::gap);
	require(gap.track == 1 && gap.offset == body + 4 && gap.resume == body + 4 + size && result.skipped_bytes == size,
	    "Sector boundaries were not localized.");
	const auto suffix = expect(result, issue::unmatched_off, severity::warning);
	require(suffix.track == 1 && !suffix.tick_known && suffix.offset >= *gap.resume,
	    "Events after a gap must remain visible with uncertain absolute timing.");
	require(std::any_of(result.findings.begin(), result.findings.end(), [](const auto& finding)
	        { return finding.track == 2 && finding.code == issue::unmatched_off && finding.tick_known; }),
	    "Timing uncertainty from the damaged track leaked into the next one.");
	require(result.tracks == 2 && result.events == 11 && result.note_ons == 1,
	    "Sector damage lost the suffix, hid another track or fabricated events.");
}

void malformed_and_truncated()
{
	expect(inspect(midi({{0x81, 0x80, 0x80, 0x80, 1, 0xc0, 0}})), issue::invalid_vlq);
	expect(inspect(midi({{0, 0xff, 1, 0x81, 0x80, 0x80, 0x80, 1}})), issue::invalid_vlq);
	for (const bytes& partial : {bytes{0x80}, bytes{0, 0x90, 64}, bytes{0, 0xff, 1, 0xff, 0xff, 0xff, 0x7f}})
	{
		auto file = midi({partial});
		file.resize(file.size() - 4);
		file[body - 1] -= 4;
		expect(inspect(file), partial.size() == 1 ? issue::invalid_vlq : issue::truncated_event);
	}
	// Every prefix of this valid file (including the empty span) lacks at
	// least part of a required header, event, or end marker.
	const auto valid = midi({{0x81, 0x7f, 0xc0, 3, 0, 0xf0, 3, 0x7e, 1, 0xf7}});
	for (std::size_t size = 0; size < valid.size(); ++size)
	{
		const auto result = inspect(std::span(valid).first(size));
		require(result.errors, "Truncated prefix was treated as valid.");
		for (const auto& f : result.findings)
			require(f.offset <= size && f.detected <= size && (!f.resume || *f.resume <= size),
			    "Diagnostic refers beyond physical EOF.");
	}
}

void limits_and_cancellation()
{
	bytes track;
	constexpr int count = 8192;
	for (int i = 0; i < count; ++i)
		track.insert(track.end(), {0, 0x80, 60, 0});
	const auto file = midi({track});
	const auto report = inspect(file);
	require(report.warnings == count && report.omitted > 0 && report.omitted + report.findings.size() == count,
	    "Repeated findings must retain totals without an unbounded report.");

	std::stop_source cancel;
	cancel.request_stop();
	must_fail([&] { inspect(file, {.stop = cancel.get_token()}); }, "Cancelled diagnostics returned a complete report.");
}
}

int main(int argc, char** argv)
{
	try
	{
		require(argc == 2, "Expected a scratch directory.");
		const fs::path dir(argv[1]);
		fs::create_directories(dir);
		valid_events();
		headers_and_chunks();
		tempo_length(dir);
		unsafe_repairs(dir);
		multiple_corrections(dir);
		in_track_faults();
		sector_loss(512, 0xff);
		sector_loss(4096, 0);
		malformed_and_truncated();
		limits_and_cancellation();
		std::cout << "MIDI diagnostics regression passed.\n";
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << '\n';
		return 1;
	}
}
