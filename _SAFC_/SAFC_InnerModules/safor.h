#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>

namespace safc::safor
{
enum class mode
{
	overlaps,
	sustains,
	velocity
};

struct options
{
	mode operation = mode::overlaps;
	std::uint8_t minimum_velocity = 1;
};

struct result
{
	std::uint64_t input_notes = 0;
	std::uint64_t output_notes = 0;
};

// Export the original MIDI's notes and tempos to a separate file. The destination
// is replaced only after the full output has been written and closed successfully.
result process(const std::filesystem::path& input, const std::filesystem::path& output, options settings = {},
    std::stop_token stop = {}, const std::function<void(const char*)>& progress = {});
}
