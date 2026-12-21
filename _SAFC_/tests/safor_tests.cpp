#include "../imgui/cli.h"
#include "../imgui/project_session.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace ui = safc::imgui_ui;
namespace sc = safc::safor;
using bytes = std::vector<std::uint8_t>;

void throw_alert_error(std::string&& text)
{
	std::cerr << text << '\n';
}
void throw_alert_warning(std::string&& text)
{
	std::cerr << text << '\n';
}

namespace
{
void require(bool condition, const char* reason)
{
	if (!condition)
		throw std::runtime_error(reason);
}

void must_fail(auto attempt)
{
	try
	{
		attempt();
	}
	catch (const std::exception&)
	{
		return;
	}
	throw std::runtime_error("Invalid or cancelled SAFOR job succeeded.");
}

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

void write(const fs::path& path, const bytes& data)
{
	std::ofstream out(path, std::ios::binary);
	out.exceptions(std::ios::badbit | std::ios::failbit);
	out.write(reinterpret_cast<const char*>(data.data()), data.size());
}

bytes read(const fs::path& path)
{
	std::ifstream in(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(in), {}};
}
}

int main(int argc, char** argv)
{
	try
	{
		const auto dir = fs::absolute(argc > 1 ? argv[1] : "safor-test-data");
		fs::create_directories(dir);
		const auto input = dir / L"\x041D\x043E\x0442\x044B.mid";
		const auto output = dir / "export.mid";
		const bytes tempo{0, 0xff, 0x51, 3, 7, 0xa1, 0x20};
		// Two simultaneous notes compete across tracks. A shorter note at tick 5
		// temporarily covers the winner. Include running status and velocity-zero offs.
		const auto source = midi({tempo, {0, 0xc0, 42, 1, 0x90, 60, 100, 10, 60, 0}, {1, 0x91, 60, 40, 20, 0x81, 60, 0},
		    {5, 0x92, 60, 70, 3, 60, 0}});
		write(input, source);
		const bytes overlay{5, 0x92, 60, 70, 3, 0x82, 60, 64};
		const auto classic = midi({tempo, {1, 0x91, 60, 100, 20, 0x81, 60, 64}, overlay});
		const auto counts = sc::process(input, output);
		require(counts.input_notes == 3 && counts.output_notes == 2 && read(output) == classic,
		    "Overlap priority, velocity transfer, tempo or channel order changed.");

		const wchar_t* sustain[] = {input.c_str(), output.c_str(), L"--sustains"};
		const auto split =
		    midi({tempo, {1, 0x91, 60, 100, 4, 0x81, 60, 64, 3, 0x91, 60, 1, 13, 0x81, 60, 64}, overlay});
		require(ui::run_safor_cli(sustain) == 0 && read(output) == split, "Covered note did not resume.");
		const wchar_t* filter[] = {input.c_str(), output.c_str(), L"--velocity", L"40"};
		require(ui::run_safor_cli(filter) == 0 &&
		        read(output) ==
		            midi({tempo, {1, 0x90, 60, 100, 10, 0x80, 60, 64}, {1, 0x91, 60, 40, 20, 0x81, 60, 64}, overlay}),
		    "Velocity mode folded overlaps or dropped the threshold.");
		filter[3] = L"128";
		must_fail([&] { ui::run_safor_cli(filter); });
		must_fail([&] { sc::process(input, input); });
		require(read(input) == source, "Input was changed.");

		ui::project_session project;
		project.add_files({input.wstring()});
		while (project.loading())
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		project.poll();
		require(project.data.files.size() == 1, "Project did not load the MIDI.");
		const auto id = project.id_at(0);
		project.find(id)->offset_ticks = 123;
		must_fail([&] { project.start_safor(id, input.wstring(), {}); });
		require(project.start_safor(id, output.wstring(), {}), "Could not start selected MIDI export.");
		while (project.merging())
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		const auto finished = project.progress();
		require(!finished.busy && finished.error.empty() && finished.safor_export && read(output) == classic,
		    "Selected MIDI export failed or applied project edits.");

		std::stop_source cancellation;
		must_fail([&]
		{
			sc::process(input, output, {}, cancellation.get_token(), [&](std::string_view stage)
			{
				if (stage.find("writing") != stage.npos)
					cancellation.request_stop();
			});
		});
		auto damaged = source;
		damaged.pop_back();
		write(input, damaged);
		must_fail([&] { sc::process(input, output); });
		require(read(output) == classic, "A failed job replaced the destination.");
		for (const auto& entry : fs::directory_iterator(dir))
			require(entry.path().extension() != ".tmp", "SAFOR left a temporary file behind.");

		// A three-byte prefix splits an event across the 4 MiB read boundary.
		// The loudest duplicate must survive multiple sorted runs.
		bytes track{0, 0xc0, 3};
		for (int i = 0; i <= (1 << 19); ++i)
			track.insert(track.end(), {0, 0x90, 64, static_cast<std::uint8_t>(i == 0 ? 99 : 1), 0, 0x80, 64, 0});
		write(input, midi({std::move(track)}));
		const auto large = sc::process(input, output);
		require(large.input_notes == (1 << 19) + 1 && read(output) == midi({{0, 0x90, 64, 99, 0, 0x80, 64, 64}}),
		    "Lost an event at a buffer boundary or during compaction.");
		sc::process(input, output, {sc::mode::velocity, 100});
		require(read(output) == midi({{}}), "Empty output needs an end-of-track marker.");
		std::cout << "SAFOR regression passed.\n";
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << '\n';
		return 1;
	}
}
