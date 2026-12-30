#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace safc::midi_diagnostics
{
enum class severity { info, warning, error };
enum class issue
{
	invalid_header, invalid_format, invalid_division, track_count, unexpected_bytes,
	track_length, missing_eot, early_eot, invalid_vlq, invalid_status, invalid_data,
	missing_status, legacy_running_status, missing_delta, meta_length, truncated_event,
	invalid_tempo, zero_run, gap, unmatched_off, open_notes, search_limit
};

const char* name(issue code) noexcept;
const char* name(severity level) noexcept;

struct finding
{
	issue code;
	severity level;
	std::uint32_t track; // One-based, zero for file-level findings.
	std::uint64_t offset; // Absolute input byte offset of the suspect field.
	std::uint64_t detected; // Where decoding first failed, possibly EOF.
	std::uint64_t tick; // Last decoded time before this event. Relative after a gap.
	bool tick_known;
	std::optional<std::uint64_t> resume; // Start of the next event if a continuation was found.
	std::string message;
	std::string context; // Hex around offset, with suspect byte or EOF in brackets.
	std::optional<std::uint8_t> corrected_length; // Only for a supported one-byte substitution.
	bool operator==(const finding&) const = default;
};

struct report
{
	std::uint64_t bytes = 0, events = 0, running_events = 0, note_ons = 0;
	std::uint64_t errors = 0, warnings = 0, omitted = 0, skipped_bytes = 0;
	std::uint32_t tracks = 0;
	std::uint16_t format = 0, declared_tracks = 0, division = 0;
	std::vector<finding> findings;
	std::optional<std::filesystem::file_time_type> modified;
	bool repairable() const;
	bool operator==(const report&) const = default;
};

struct options
{
	std::stop_token stop;
	std::function<void(std::uint64_t done, std::uint64_t total)> progress;
};

// Counts decoded events including meta, SysEx and EOT. Limits retained examples
// per issue while keeping totals. Throws on I/O failure or cancellation.
// All recovery is virtual. Never changes the source or writes a MIDI.
report inspect(std::span<const std::uint8_t> bytes, const options& settings = {});
report inspect_file(const std::filesystem::path& input, const options& settings = {});

// Only publish a new file if the current scan matches the reviewed findings
// and every error is resolved by replacing one-byte meta lengths.
void save_corrected_copy(const std::filesystem::path& input, const std::filesystem::path& output,
	const report& reviewed, const options& settings = {});
}
