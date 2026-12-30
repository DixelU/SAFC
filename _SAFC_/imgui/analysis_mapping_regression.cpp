#include "analysis_panel.h"
#include "diagnostics_panel.h"
#include "mapping_panel.h"
#include "folded_theme.h"
#include "../app/project_model.h"
#include "../tests/imgui_id_audit.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace imgui_test = safc::imgui_test;

namespace
{
void require(bool condition, const char* text)
{
	if (!condition)
		throw std::runtime_error(text);
}

template<class Predicate>
void wait_for(Predicate&& predicate)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	while (!predicate())
	{
		if (std::chrono::steady_clock::now() > end)
			throw std::runtime_error("Timed out waiting for owned worker.");
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

void write_fixture(const std::filesystem::path& path, bool invalid_division = false)
{
	// 120 BPM, one note; at tick 480 change to 60 BPM and add another
	// note; releases at 720 and 960. Duration 1.5s, peak polyphony/NPS 2.
	const unsigned char bytes[] = {
		'M','T','h','d', 0,0,0,6, 0,0, 0,1, 1,0xE0,
		'M','T','r','k', 0,0,0,37,
		0,0xFF,0x51,3,7,0xA1,0x20,
		0,0x90,60,100,
		0x83,0x60,0xFF,0x51,3,0x0F,0x42,0x40,
		0,0x90,64,100,
		0x81,0x70,0x80,60,0,
		0x81,0x70,0x80,64,0,
		0,0xFF,0x2F,0
	};

	std::ofstream output(path, std::ios::binary);
	output.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
	if (invalid_division)
	{
		output.seekp(12);
		output.put(0);
		output.put(0);
	}
}

void write_cancellation_fixture(const std::filesystem::path& path)
{
	constexpr unsigned count = 100000, size = count * 8 + 4;
	const unsigned char header[] = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 1, 0xE0, 
		'M', 'T', 'r', 'k', 
		static_cast<unsigned char>(size >> 24), static_cast<unsigned char>(size >> 16), static_cast<unsigned char>(size >> 8), static_cast<unsigned char>(size)}; 

	const unsigned char notes[] = {1, 0x90, 60, 100, 1, 0x80, 60, 0};
	const unsigned char end[] = {0, 0xFF, 0x2F, 0};

	std::ofstream output(path, std::ios::binary);

	output.write(reinterpret_cast<const char*>(header), sizeof(header));

	for (unsigned i = 0; i < count; ++i)
		output.write(reinterpret_cast<const char*>(notes), sizeof(notes));
		
	output.write(reinterpret_cast<const char*>(end), sizeof(end));
}

void check_diagnostics(const std::filesystem::path& directory, const std::filesystem::path& cancellation_path)
{
	using namespace safc::imgui_ui;
	const auto path = directory / "diagnose.mid";
	write_fixture(path);
	{
		std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
		file.seekp(25);
		file.put(2); // Short tempo length, four bytes before the first downstream failure.
		file.seekp(31);
		file.put(61); // Now the release of key 60 is unmatched.
		require(bool(file), "Could not damage the diagnostics fixture.");
	}
	native_dialogs dialogs;
	dialogs.open_midi = [&] { return path.wstring(); };
	const auto output = directory /
		("corrected-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".mid");
	std::wstring suggested;
	dialogs.save_midi = [&](const std::wstring& name)
	{
		suggested = name;
		return output.wstring();
	};
	diagnostics_panel panel(dialogs);
	bool open = true;
	const auto draw = [&] { panel.draw(&open); };
	const auto frame = [&]
	{
		ImGui::NewFrame();
		ImGui::LogToBuffer();
		draw();
		const std::string text = GImGui->LogBuffer.c_str();
		ImGui::LogFinish();
		ImGui::Render();
		return text;
	};
	frame();
	ImGuiWindow* content = nullptr;
	for (auto* window : GImGui->Windows)
		if (window->ParentWindow == ImGui::FindWindowByName("Deep MIDI diagnostics") &&
			std::string_view(window->Name).contains("##folded-content"))
			content = window;
	require(content != nullptr, "Diagnostics content was not submitted.");
	ImGui::ActivateItemByID(content->GetID("Open MIDI..."));
	frame();
	wait_for([&] { return !panel.busy(); });
	const auto report = frame();
	require(report.contains("0x00000019 (25)") && report.contains("[02]") && report.contains("0x0000001D") &&
		report.contains("Unmatched note-off"), "Diagnostics omitted the suspect field, continuation, or note warning.");
	require(suggested.empty() && report.contains("1 one-byte meta length fix"),
		"Inspection must preview the correction before requesting a file.");
	for (const auto* label : {"Copy details", "Errors only", "Save corrected copy..."})
		require(imgui_test::probe_item_id(content->GetID(label), draw) == 1,
			"Missing or conflicting diagnostics control ID.");
	ImGui::ActivateItemByID(content->GetID("Errors only"));
	frame();
	const auto filtered = frame();
	require(filtered.contains("[02]") && !filtered.contains("Unmatched note-off"), "Diagnostics filter failed.");

	const auto save = [&]
	{
		ImGui::ActivateItemByID(content->GetID("Save corrected copy..."));
		frame();
		wait_for([&] { return !panel.busy(); });
		return frame();
	};
	const auto saved = save();
	require(suggested == path.wstring() + L".repaired.mid" && saved.contains("Saved corrected copy") &&
		saved.contains("[02]"), "Saving lost the original diagnostic or the completion notice.");
	require(save().contains("Save failed."), "Reusing an existing destination must report the failure.");
	const auto bytes = [](const std::filesystem::path& source)
	{
		std::ifstream stream(source, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(stream), {});
	};
	auto original = bytes(path);
	require(original.at(25) == 2, "Saving a corrected copy changed the original.");
	original[25] = 3;
	require(bytes(output) == original, "The copy must differ only in the reviewed length byte.");
	std::filesystem::remove(output);

	// Cancelling an in-flight scan must release its state even if the worker wins the race.
	panel.open_file(cancellation_path.wstring());
	panel.shutdown();
	require(!panel.busy() && !frame().contains("Copy details"), "Cancelled diagnostics published stale findings.");
	panel.open_file((directory / "tempo-change.mid").wstring());
	wait_for([&] { return !panel.busy(); });
	const auto clean = frame();
	require(clean.contains("No issues found.") && !clean.contains("Save corrected copy..."),
		"Clean MIDI offered a repair or failed after cancelling diagnostics.");
}

void check_note_counts(const std::filesystem::path& path)
{
	const unsigned char bytes[] = {
		'M','T','h','d', 0,0,0,6, 0,1, 0,2, 1,0xE0,
		'M','T','r','k', 0,0,0,29,
		0,0x90,60,100, 0,60,90,    // overlapping starts, running status
		0,60,0, 1,0x80,60,64,       // both kinds of release
		0,60,0,                     // unmatched release
		0,0x90,61,100, 0,0x81,61,0, // wrong channel
		0,0xFF,0x2F,0,
		'M','T','r','k', 0,0,0,12,
		2,0x80,61,0,                // wrong track
		0,0x90,62,90,               // dangling start
		0,0xFF,0x2F,0
	};
	std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
	single_midi_info_collector data(path.wstring(), 0);
	data.fetch_data();
	require(data.tracks.size() == 2 && data.note_on_count == 4 && data.complete_note_pairs == 2,
		"Overlaps, running status or unmatched notes changed the collector totals.");
}

void check_processing_map_snapshots(const std::filesystem::path& path)
{
	using panel = safc::imgui_ui::mapping_panel;
	file_settings file(path.wstring(), 0);
	file.channels_split = false;
	const auto unmapped = file.build_smrp_processing_data();
	require(!unmapped->settings.key_converter && !unmapped->settings.volume_map && !unmapped->settings.pitch_map,
	    "Disabled project maps must remain absent from processing settings.");
	require(single_midi_processor_lean::can_handle(unmapped->settings),
	    "Disabled project maps must preserve access to the lean processor.");

	file.key_map = std::make_shared<cut_and_transpose>(60, 64, -60);
	file.volume_map = std::make_shared<panel::volume_curve>();
	file.volume_map->insert(64, 32);
	file.volume_map->insert(128, 96);
	file.pitch_bend_map = std::make_shared<panel::pitch_curve>();
	file.pitch_bend_map->insert(4096, 0);
	file.pitch_bend_map->insert(8192, 8192);
	const auto snapshot = file.build_smrp_processing_data();
	const auto& settings = snapshot->settings;
	require(!single_midi_processor_lean::can_handle(settings),
	    "Mapped project requests must use the feature-rich processor.");
	require(settings.key_converter->process(60) == 0 && settings.key_converter->process(64) == 4 &&
	        settings.key_converter->process(65) == cut_and_transpose::rejected,
	    "Project cut/transpose must preserve mapped key zero and the inclusive cut range.");
	require((*settings.volume_map)[31] == 31 && (*settings.volume_map)[100] == 68 && (*settings.volume_map)[255] == 223,
	    "Project velocity baking changed interpolation, linear extrapolation or input fallback.");
	require((*settings.pitch_map)[0] == 0 && (*settings.pitch_map)[4096] == 0 &&
	        (*settings.pitch_map)[8192] == 8192 && (*settings.pitch_map)[12287] == 16382 &&
	        (*settings.pitch_map)[12288] == 12288,
	    "Project pitch baking changed interpolation, linear extrapolation or the pass-through fallback.");

	// Editing the same UI-owned objects after submission must leave the earlier
	// request intact, while a later request must use the newly edited maps.
	*file.key_map = cut_and_transpose(0, 255, 12);
	file.volume_map->clear();
	file.volume_map->insert(0, 0);
	file.volume_map->insert(255, 0);
	file.pitch_bend_map->clear();
	file.pitch_bend_map->insert(0, 0);
	file.pitch_bend_map->insert(16383, 0);
	const auto edited = file.build_smrp_processing_data();
	require(settings.key_converter->process(60) == 0 && (*settings.volume_map)[100] == 68 &&
	        (*settings.pitch_map)[8192] == 8192,
	    "Editing project maps changed an already submitted processing snapshot.");
	require(edited->settings.key_converter->process(60) == 72 && (*edited->settings.volume_map)[100] == 0 &&
	        (*edited->settings.pitch_map)[8192] == 0,
	    "A new processing request ignored edits to project maps or rejected a valid zero mapping.");

	file.key_map.reset();
	file.volume_map->clear();
	file.pitch_bend_map->clear();
	const auto empty = file.build_smrp_processing_data();
	require(!empty->settings.key_converter && (*empty->settings.volume_map)[100] == 100 &&
	        (*empty->settings.pitch_map)[8192] == 8192,
	    "Enabled empty maps must retain their established velocity and pitch fallbacks.");
}
}

int main(int argc, char** argv)
{
	using namespace safc::imgui_ui;
	try
	{
		const auto directory = std::filesystem::path(argc > 1 ? argv[1] : "analysis-regression-output");
		std::filesystem::create_directories(directory);
		const auto path = directory / "tempo-change.mid";
		write_fixture(path);
		check_note_counts(directory / "note-counts.mid");
		check_processing_map_snapshots(path);
		analysis_panel panel;
		panel.open_file(path.wstring());
		wait_for([&] { return !panel.busy(); });
		const auto result = panel.result();
		require(bool(result), panel.status().c_str());
		require(result->source->tracks.size() == 1, "Wrong track count.");
		require(result->source->ppq == 480, "Wrong PPQN.");
		require(result->last_tick == 960, "Wrong final tick.");
		require(std::abs(result->duration_seconds - 1.5) < 1e-9, "Wrong duration across tempo changes.");
		require(result->peak_polyphony == 2 && result->peak_nps == 2, "Wrong polyphony/NPS peaks.");
		require(result->source->note_on_count == 2 && result->source->complete_note_pairs == 2,
			"Wrong Note On or complete pair count in the analysis summary.");
		require(std::abs(result->ticks_to_seconds(720) - 1.) < 1e-9, "Tick to time did not integrate tempo changes.");
		require(result->seconds_to_ticks(1.) == 720, "Time to tick did not integrate tempo changes.");
		require(result->seconds_to_ticks(2.5) == 1440, "Time extrapolation beyond final tempo failed.");
		for (std::int64_t tick = 0; tick <= 1440; ++tick)
			require(result->seconds_to_ticks(result->ticks_to_seconds(tick)) == tick,
			    "Tick/time roundtrip lost a tick to floating-point rounding.");
		require(!result->source->internal_time_map.empty(), "Time map missing.");

		const auto csv = directory / "combined.csv";
		require(panel.export_to(csv.wstring(), analysis_panel::export_kind::combined_csv, ","),
		    "Could not start CSV export.");
		wait_for([&] { return !panel.export_busy(); });
		require(panel.export_status().starts_with("Export saved:"), panel.export_status().c_str());
		std::ifstream input(csv);
		const std::string text((std::istreambuf_iterator<char>(input)), {});
		require(text.starts_with("Tick,Polyphony,Time(seconds),Tempo\n"), "Combined CSV format changed.");
		require(text.find("-1,0,0,120\n") != std::string::npos, "Initial synthetic CSV row must retain time zero.");
		require(text.find("720,1,1,60\n") != std::string::npos, "Combined CSV has an incorrect tempo boundary row.");
		require(text.find("960,0,1.5,60\n") != std::string::npos, "Combined CSV tail is missing.");
		input.close();
		// Verify atomic overwrite of an existing destination as used by Save As.
		require(panel.export_to(csv.wstring(), analysis_panel::export_kind::tempo_csv),
		    "Could not start overwrite export.");
		wait_for([&] { return !panel.export_busy(); });
		require(panel.export_status().starts_with("Export saved:"), panel.export_status().c_str());

		const auto binary = directory / "combined.atraw";
		require(panel.export_to(binary.wstring(), analysis_panel::export_kind::combined_binary),
		    "Could not start ATRAW export.");
		wait_for([&] { return !panel.export_busy(); });
		require(panel.export_status().starts_with("Export saved:"), panel.export_status().c_str());
		require(std::filesystem::file_size(binary) % 32 == 0 && std::filesystem::file_size(binary) >= 160,
		    "ATRAW row size changed.");
		std::ifstream raw(binary, std::ios::binary);
		bool found = false;
		while (raw)
		{
			std::int64_t tick = 0, poly = 0;
			double seconds = 0, tempo = 0;
			raw.read(reinterpret_cast<char*>(&tick), 8);
			raw.read(reinterpret_cast<char*>(&poly), 8);
			raw.read(reinterpret_cast<char*>(&seconds), 8);
			raw.read(reinterpret_cast<char*>(&tempo), 8);
			if (raw && tick == 720)
			{
				found = poly == 1 && seconds == 1. && tempo == 60.;
			}
		}
		require(found, "ATRAW values differ from CSV.");

		const auto midi_size = std::filesystem::file_size(path);
		require(panel.export_to(path.wstring(), analysis_panel::export_kind::combined_csv),
		    "Could not start input-collision validation.");
		wait_for([&] { return !panel.export_busy(); });
		require(panel.export_status().find("must not overwrite") != std::string::npos,
		    "Analysis export was allowed to overwrite the source MIDI.");
		require(std::filesystem::file_size(path) == midi_size, "Rejected analysis export changed the source MIDI.");

		// Exercise each native panel with the real ImGui layout/draw pipeline,
		// without requiring a GL context, display or audio device.
		ImGui::CreateContext();
		auto& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.DisplaySize = ImVec2(1920, 1200);
		io.DeltaTime = 1.f / 60;
		unsigned char* pixels = nullptr;
		int width = 0, height = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
		mapping_panel mappings;
		auto keys = std::make_shared<::cut_and_transpose>(0, 127, 0);
		auto volume = std::make_shared<mapping_panel::volume_curve>();
		volume->insert(0, 0);
		volume->insert(127, 127);
		auto pitch = std::make_shared<mapping_panel::pitch_curve>();
		pitch->insert(0, 0);
		pitch->insert(8192, 8192);
		pitch->insert(16383, 16383);
		bool opened = true;
		for (int frame = 0; frame < 3; ++frame)
		{
			apply_theme();
			ImGui::NewFrame();
			panel.draw(&opened);
			mappings.draw_key_map("Fixture MIDI", keys, &opened);
			mappings.draw_volume_map("Fixture MIDI", volume, &opened);
			mappings.draw_pitch_map("Fixture MIDI", pitch, &opened);
			ImGui::Render();
			require(ImGui::GetDrawData()->TotalVtxCount > 0, "Native panels emitted no geometry.");
			for (const auto* list : ImGui::GetDrawData()->CmdLists)
				for (const auto& vertex : list->VtxBuffer)
					require(std::isfinite(vertex.pos.x) && std::isfinite(vertex.pos.y),
					    "A graph produced non-finite geometry.");
		}
		// Match ImGui's runtime diagnostic, including items that are only
		// counted after an ID was hovered in the previous frame. Rendering
		// geometry alone did not catch the old Polyphony checkbox/plot alias.
		ImGui::SetWindowSize("MIDI analysis", {910, 1100});
		auto draw_analysis = [&]
		{
			panel.draw(&opened);
		};
		auto frame_analysis = [&]
		{
			ImGui::NewFrame();
			draw_analysis();
			ImGui::Render();
		};
		frame_analysis();
		frame_analysis();
		ImGuiWindow* content = nullptr;
		for (auto* window : ImGui::GetCurrentContext()->Windows)
			if (window->ParentWindow && std::string_view(window->ParentWindow->Name) == "MIDI analysis" &&
			    std::string_view(window->Name).find("##folded-content") != std::string_view::npos)
				content = window;
		require(content != nullptr, "Analysis content window was not submitted.");
		constexpr const char* controls[] = {"Tempo", "Polyphony", "Notes/sec", "Seconds on horizontal axis",
		    "Auto vertical scale", "From", "To", "Fit all", "Ticks", "Seconds", "Delimiter", "Format", "Ticks -> time",
		    "Time -> ticks", "Export tempo CSV", "Export combined data", "Export notes/sec CSV", "##tempo-plot",
		    "##polyphony-plot", "##nps-plot"};
		for (const auto* label : controls)
			require(imgui_test::probe_item_id(content->GetID(label), draw_analysis) == 1,
			    (std::string("Analysis item has a missing or conflicting ID: ") + label).c_str());

		ImGui::ActivateItemByID(content->GetID("Auto vertical scale"));
		frame_analysis();
		require(imgui_test::probe_item_id(content->GetID("Maximum"), draw_analysis) == 1,
		    "Manual graph maximum has a missing or conflicting ID.");
		ImGui::ActivateItemByID(content->GetID("Auto vertical scale"));
		frame_analysis();

		auto hover = [&](ImGuiID id)
		{
			// Sweep native hit targets rather than hard-coding font-dependent
			// checkbox positions. Only pointer motion is submitted here.
			for (float y = content->InnerClipRect.Min.y + 4; y < content->InnerClipRect.Max.y; y += 8)
				for (float x = content->InnerClipRect.Min.x + 4; x < content->InnerClipRect.Max.x; x += 16)
				{
					io.AddMousePosEvent(x, y);
					frame_analysis();
					if (ImGui::GetHoveredID() == id)
						return;
				}
			throw std::runtime_error("Could not find the analysis item's native hit target.");
		};
		const auto checkbox = content->GetID("Polyphony"), plot = content->GetID("##polyphony-plot");
		require(checkbox != plot, "Polyphony graph aliases its visibility checkbox.");
		hover(plot);
		io.AddMouseButtonEvent(0, true);
		frame_analysis();
		require(ImGui::GetActiveID() == plot, "Clicking the graph activated the checkbox.");
		io.AddMouseButtonEvent(0, false);
		frame_analysis();
		require(imgui_test::probe_item_id(plot, draw_analysis) == 1, "Clicking the graph hid it.");
		hover(checkbox);
		io.AddMouseButtonEvent(0, true);
		frame_analysis();
		io.AddMouseButtonEvent(0, false);
		frame_analysis();
		require(imgui_test::probe_item_id(plot, draw_analysis) == 0, "Checkbox did not hide its graph.");
		io.AddMouseButtonEvent(0, true);
		frame_analysis();
		io.AddMouseButtonEvent(0, false);
		frame_analysis();
		require(imgui_test::probe_item_id(plot, draw_analysis) == 1, "Checkbox did not restore its graph.");
		const auto cancellation_path = directory / "cancel-analysis.mid";
		write_cancellation_fixture(cancellation_path);
		check_diagnostics(directory, cancellation_path);
		ImGui::DestroyContext();
		require(keys->process(127) == 127, "Rendering unexpectedly changed key transform.");
		require(
		    volume->evaluate_as<std::uint8_t>(127).value_or(0) == 127, "Rendering unexpectedly changed volume map.");
		require(pitch->evaluate_as<std::uint16_t>(8192).value_or(0) == 8192,
		    "Pitch center 8192 became an invalid sentinel.");

		panel.open_file(cancellation_path.wstring());
		panel.cancel();
		wait_for([&] { return !panel.busy(); });
		require(!panel.result(), "Cancelled analysis published partial data.");
		panel.open_file(path.wstring());
		wait_for([&] { return !panel.busy(); });
		require(bool(panel.result()), "Reopening after cancellation failed.");
		const auto invalid = directory / "invalid-division.mid";
		write_fixture(invalid, true);
		panel.open_file(invalid.wstring());
		wait_for([&] { return !panel.busy(); });
		require(!panel.result() && panel.status().find("nonzero") != std::string::npos,
		    "Invalid MIDI time division was accepted.");
		panel.open_file((directory / "missing.mid").wstring());
		wait_for([&] { return !panel.busy(); });
		require(!panel.result(), "Missing MIDI was accepted.");
		panel.shutdown();
		std::cout << "Analysis/mapping regression passed: project map snapshots, tempo integration, exact graph peaks, "
		             "CSV/ATRAW, overwrite, native draw, cancel/reopen and invalid input.\n";
		return 0;
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
}
