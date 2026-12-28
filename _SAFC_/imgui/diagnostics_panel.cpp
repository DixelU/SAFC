#include "diagnostics_panel.h"
#include "folded_theme.h"
#include "../SAFC_InnerModules/midi_diagnostics.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <utility>

namespace safc::imgui_ui
{
namespace md = midi_diagnostics;

struct diagnostics_panel::scan_job
{
	std::filesystem::path input;
	std::u8string path;
	bool saving = false;
	std::atomic<float> progress{-1.f};
	std::atomic_bool finished{false};
	// The scan publishes these once. Subsequent saves only read the report.
	md::report data;
	std::vector<int> error_rows;
	std::string status;
	// Destroyed first so cancellation and join precede releasing the result.
	std::jthread worker;

	explicit scan_job(std::filesystem::path file) : input(std::move(file)), path(input.u8string())
	{
		start();
	}

	void start(std::filesystem::path output = {})
	{
		if (worker.joinable())
			worker.join();
		saving = !output.empty();
		status.clear();
		progress.store(-1.f, std::memory_order_relaxed);
		finished.store(false, std::memory_order_relaxed);
		worker = std::jthread([this, output = std::move(output)](std::stop_token stop)
		{
			try
			{
				md::options options;
				options.stop = stop;
				options.progress = [this](std::uint64_t done, std::uint64_t total)
				{
					if (total)
						progress.store(static_cast<float>(done) / total, std::memory_order_relaxed);
				};
				if (saving)
				{
					md::save_corrected_copy(input, output, data, options);
					const auto name = output.u8string();
					status = "Saved corrected copy to " + std::string(name.begin(), name.end());
				}
				else
				{
					data = md::inspect_file(input, options);
					for (int i = 0; i < static_cast<int>(data.findings.size()); ++i)
						if (data.findings[i].level == md::severity::error)
							error_rows.push_back(i);
				}
			}
			catch (const std::exception& e)
			{
				if (stop.stop_requested())
					status = saving ? "Save cancelled." : "Inspection cancelled.";
				else
					status = std::string(saving ? "Save failed. " : "Inspection failed. ") + e.what();
			}
			finished.store(true, std::memory_order_release);
		});
	}
};

diagnostics_panel::diagnostics_panel(native_dialogs dialogs) : dialogs_(std::move(dialogs)) {}
diagnostics_panel::~diagnostics_panel() = default;

void diagnostics_panel::shutdown()
{
	job_.reset();
}

bool diagnostics_panel::busy() const
{
	return job_ && job_->worker.joinable() && !job_->finished.load(std::memory_order_acquire);
}

void diagnostics_panel::open_file(std::wstring path)
{
	if (busy() && job_->saving)
	{
		error_ = "Finish or cancel the save before inspecting another MIDI.";
		return;
	}
	shutdown();
	error_.clear();
	selected_ = 0;
	errors_only_ = false;
	try
	{
		job_ = std::make_unique<scan_job>(std::move(path));
	}
	catch (const std::exception& e)
	{
		error_ = e.what();
	}
}

void diagnostics_panel::draw_controls()
{
	ImGui::BeginDisabled(busy());
	if (ImGui::Button("Open MIDI...") && dialogs_.open_midi)
	{
		try
		{
			if (auto path = dialogs_.open_midi(); !path.empty())
				open_file(std::move(path));
		}
		catch (const std::exception& e)
		{
			error_ = e.what();
		}
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::TextDisabled("Read-only inspection   |   Original file without project edits");
	if (!error_.empty())
		ImGui::TextWrapped("%s", error_.c_str());
	if (!job_)
	{
		ImGui::TextWrapped("Open a MIDI here even if SAFC could not add it to a project. "
			"Select a finding to see the suspect bytes and where decoding resumed.");
		return;
	}
	ImGui::TextWrapped("%s", reinterpret_cast<const char*>(job_->path.c_str()));
	if (busy())
	{
		const float progress = job_->progress.load(std::memory_order_relaxed);
		ImGui::ProgressBar(progress < 0 ? -static_cast<float>(ImGui::GetTime()) : progress, {-1, 0});
		if (job_->worker.get_stop_token().stop_requested())
			ImGui::TextDisabled("Cancelling...");
		else if (ImGui::Button(job_->saving ? "Cancel save" : "Cancel inspection"))
			job_->worker.request_stop();
		if (!job_->saving)
			return;
	}
	else if (!job_->status.empty())
	{
		ImGui::TextWrapped("%s", job_->status.c_str());
		if (!job_->saving)
			return;
	}
	draw_report();
}

namespace
{
void draw_finding(const md::finding& f)
{
	ImGui::SeparatorText(md::name(f.code));
	const bool copy = ImGui::Button("Copy details");
	if (copy)
		ImGui::LogToClipboard();
	ImGui::SameLine();
	if (f.track)
		ImGui::TextWrapped("%s   |   Track %u   |   %s %llu", md::name(f.level), f.track,
			f.tick_known ? "Last tick" : "Relative tick", f.tick);
	else
		ImGui::Text("%s   |   File", md::name(f.level));
	ImGui::TextWrapped("%s", f.message.c_str());
	ImGui::TextWrapped("Byte 0x%08llX (%llu)", f.offset, f.offset);
	if (f.detected != f.offset && f.resume)
		ImGui::TextWrapped("Detected at 0x%08llX   |   Resumed at 0x%08llX", f.detected, *f.resume);
	else if (f.detected != f.offset)
		ImGui::TextWrapped("Detected at 0x%08llX", f.detected);
	else if (f.resume)
		ImGui::TextWrapped("Resumed at 0x%08llX", *f.resume);
	ImGui::TextWrapped("%s", f.context.c_str());
	if (copy)
		ImGui::LogFinish();
}
}

void diagnostics_panel::draw_report()
{
	const auto& data = job_->data;
	ImGui::TextWrapped("%llu bytes   |   %u tracks   |   %llu events   |   %llu using running status   |   %llu note-ons",
		data.bytes, data.tracks, data.events, data.running_events, data.note_ons);
	if (data.findings.empty())
	{
		ImGui::TextUnformatted("Inspection complete. No issues found.");
		return;
	}
	ImGui::TextWrapped("%llu errors   |   %llu warnings   |   %llu bytes skipped",
		data.errors, data.warnings, data.skipped_bytes);
	if (data.omitted)
		ImGui::TextWrapped("%llu additional findings are included in the totals but omitted from the list.", data.omitted);
	if (data.repairable())
	{
		ImGui::BeginDisabled(busy() || !dialogs_.save_midi);
		if (ImGui::Button("Save corrected copy..."))
		{
			error_.clear();
			try
			{
				if (auto output = dialogs_.save_midi(job_->input.wstring() + L".repaired.mid"); !output.empty())
					job_->start(std::move(output));
			}
			catch (const std::exception& e)
			{
				error_ = e.what();
			}
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::TextWrapped("%llu one-byte meta length %s. Choose a new filename.", data.errors,
			data.errors == 1 ? "fix" : "fixes");
	}
	if (!job_->error_rows.empty() && job_->error_rows.size() != data.findings.size() &&
		ImGui::Checkbox("Errors only", &errors_only_))
		selected_ = 0;

	const auto& rows = job_->error_rows;
	const int count = static_cast<int>(errors_only_ ? rows.size() : data.findings.size());
	const auto row = [&](int index) -> const md::finding& { return data.findings[errors_only_ ? rows[index] : index]; };
	const float height = std::max(scaled(130), ImGui::GetContentRegionAvail().y - scaled(216));
	const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
	if (ImGui::BeginTable("Findings", 5, flags, {0, height}))
	{
		ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, scaled(78));
		ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthFixed, scaled(55));
		ImGui::TableSetupColumn("Offset", ImGuiTableColumnFlags_WidthFixed, scaled(125));
		ImGui::TableSetupColumn("Tick", ImGuiTableColumnFlags_WidthFixed, scaled(105));
		ImGui::TableSetupColumn("Finding", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableHeadersRow();
		ImGuiListClipper clipper;
		clipper.Begin(count);
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const auto& f = row(i);
				ImGui::PushID(i);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::PushStyleColor(ImGuiCol_Text, f.level == md::severity::error ? ImVec4{1.f, .55f, .46f, 1.f}
					: f.level == md::severity::warning ? ImVec4{1.f, .78f, .36f, 1.f}
													  : ImGui::GetStyleColorVec4(ImGuiCol_Text));
				if (ImGui::Selectable(md::name(f.level), i == selected_, ImGuiSelectableFlags_SpanAllColumns))
					selected_ = i;
				ImGui::PopStyleColor();
				ImGui::TableNextColumn();
				if (f.track)
					ImGui::Text("%u", f.track);
				else
					ImGui::TextUnformatted("File");
				ImGui::TableNextColumn();
				ImGui::Text("0x%08llX", f.offset);
				ImGui::TableNextColumn();
				if (f.track)
					ImGui::Text("%s%llu", f.tick_known ? "" : "+", f.tick);
				else
					ImGui::TextDisabled("-");
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(md::name(f.code));
				ImGui::PopID();
			}
		}
		ImGui::EndTable();
	}
	draw_finding(row(selected_));
}

void diagnostics_panel::draw(bool* open)
{
	const auto display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowPos({scaled(60), scaled(86)}, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize({std::min(scaled(940), display.x - scaled(84)),
		std::min(scaled(680), display.y - scaled(116))}, ImGuiCond_FirstUseEver);
	if (begin_folded_window("Deep MIDI diagnostics", open))
		draw_controls();
	else if (open && !*open && busy())
		job_->worker.request_stop();
	end_folded_window();
}
}
