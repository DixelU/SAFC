#define NOMINMAX
#include <Windows.h>

#include "editor_panel.h"
#include "editor_playlist.h"
#include "pattern_compare.h"
#include "pattern_event_transfer.h"
#include "meta_event_editor.h"
#include "folded_theme.h"
#include "widgets.h"
#include "playback_session.h"
#include "../SAFC_InnerModules/midi_editor.h"

#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <thread>
#include <unordered_set>

namespace safc::imgui_ui
{
namespace
{

using tick = midi_editor::tick_type;
using note = midi_editor::piano_note;
using lane_type = midi_editor::control_lane;
using velocity_entry = midi_editor::recorded_velocity_op::entry;

enum class edit_mode
{
	draw,
	select,
	erase,
	split,
	// FL Studio's playback tool: sounds the visible notes the pointer crosses.
	playback
};
enum class lane_kind
{
	velocity,
	pitch_bend,
	pan,
	volume,
	tempo
};

constexpr int midi_key_count = 128;
constexpr int midi_key_max = midi_key_count - 1;
constexpr int midi_value_max = 127;
constexpr int pitch_bend_max = 16383;
constexpr int pitch_bend_center = 8192;
// MIDI Set Tempo stores microseconds per quarter note in three bytes.
constexpr double microseconds_per_minute = 60000000.;
constexpr double minimum_tempo_bpm = microseconds_per_minute / 0xFFFFFF;
constexpr double maximum_tempo_bpm = microseconds_per_minute;
// The full Set Tempo range is too wide to paint; start with a musical range.
constexpr double default_tempo_low_bpm = 20.;
constexpr double default_tempo_high_bpm = 400.;
constexpr tick maximum_ramp_steps = 4096;
// Pixel sizes at the workspace font size; apply scaled() where they are used.
constexpr float note_resize_handle_width = 7.f;
constexpr float velocity_brush_radius = 4.f;
// Editor playback starts hot: the player's default three-second run-up serves
// the falling-notes view, which the editor does not show. A short lead-in only
// covers output buffering so the first notes are not late.
constexpr std::uint64_t editor_start_lead_in_us = 120'000;
// Note-ons one scrub step may trigger; a dense chord beyond this is clipped.
constexpr std::size_t scrub_polyphony_limit = 128;

// m:ss.t clock for the ruler and tooltips; hours appear once reached.
std::string clock_label(double seconds)
{
	if (!std::isfinite(seconds) || seconds < 0.)
		seconds = 0.;
	auto tenths = std::llround(seconds * 10.);
	const auto fraction = tenths % 10;
	auto whole = tenths / 10;
	const auto hours = whole / 3600;
	whole %= 3600;
	const auto minutes = whole / 60;
	whole %= 60;
	char text[48];
	if (hours)
		std::snprintf(text, sizeof(text), "%lld:%02lld:%02lld.%lld", hours, minutes, whole, fraction);
	else
		std::snprintf(text, sizeof(text), "%lld:%02lld.%lld", minutes, whole, fraction);
	return text;
}

// Step between time-ruler labels: a round number of seconds (or tenths)
// such that neighbouring labels sit at least `minimum_pixels` apart.
double time_ruler_step(double seconds_per_pixel, float minimum_pixels)
{
	static constexpr double steps[] = {.1, .2, .5, 1., 2., 5., 10., 15., 30., 60., 120., 300., 600., 900., 1800.,
		3600., 7200.};
	const double wanted = seconds_per_pixel * double(minimum_pixels);
	for (const double step : steps)
		if (step >= wanted)
			return step;
	double step = 7200.;
	while (step < wanted)
		step *= 2.;
	return step;
}

std::string utf8(const std::wstring& value)
{
	if (value.empty())
		return {};
	const auto count = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
	std::string result(count, '\0');
	WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), result.data(), count, nullptr, nullptr);
	return result;
}

std::string note_count(std::size_t count)
{
	return std::to_string(count) + (count == 1 ? " note" : " notes");
}

ImU32 note_color(unsigned track, unsigned channel, bool selected, bool ghost = false)
{
	if (selected)
		return IM_COL32(255, 208, 99, 255);
	if (ghost)
		return IM_COL32(117, 136, 151, 110);
	constexpr float track_hue_step = .618034f; // Golden-ratio spacing separates neighboring tracks.
	constexpr float channel_hue_step = .1031f;
	constexpr float starting_hue = .51f;
	const float hue = std::fmod(float(track) * track_hue_step + float(channel) * channel_hue_step + starting_hue, 1.f);
	float red, green, blue;
	ImGui::ColorConvertHSVtoRGB(hue, .66f, .88f, red, green, blue);
	return ImGui::GetColorU32(ImVec4(red, green, blue, 1.f));
}

bool contains(ImVec2 p, ImVec2 low, ImVec2 high)
{
	return p.x >= low.x && p.x < high.x && p.y >= low.y && p.y < high.y;
}

bool clip_segment_to_rect(ImVec2& first, ImVec2& last, ImVec2 low, ImVec2 high)
{
	const ImVec2 origin = first;
	const ImVec2 delta(last.x - first.x, last.y - first.y);
	float enter = 0.f, leave = 1.f;

	auto clip_axis = [&](float value, float change, float minimum, float maximum)
	{
		if (std::abs(change) < 1.e-6f)
			return value >= minimum && value <= maximum;

		float lower_t = (minimum - value) / change;
		float upper_t = (maximum - value) / change;
		if (lower_t > upper_t)
			std::swap(lower_t, upper_t);
		enter = std::max(enter, lower_t);
		leave = std::min(leave, upper_t);
		return enter <= leave;
	};

	if (!clip_axis(origin.x, delta.x, low.x, high.x) ||
		!clip_axis(origin.y, delta.y, low.y, high.y))
		return false;

	first = ImVec2(origin.x + delta.x * enter, origin.y + delta.y * enter);
	last = ImVec2(origin.x + delta.x * leave, origin.y + delta.y * leave);
	return true;
}

bool segment_intersects_rect(ImVec2 first, ImVec2 last, ImVec2 low, ImVec2 high)
{
	return clip_segment_to_rect(first, last, low, high);
}

void help_tip(const char* text)
{
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
		ImGui::SetTooltip("%s", text);
}

void require(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}
}

struct editor_panel::impl
{
	playback_session& playback;
	native_dialogs dialogs;

	std::shared_ptr<midi_editor> document = std::make_shared<midi_editor>();
	// While editing a source, document is a private piano roll. The song and
	// its history stay intact until Apply replaces the shared source.
	std::shared_ptr<midi_editor> song;
	playlist_view playlist;
	pattern_compare comparison;
	pattern_event_transfer event_transfer;
	bool show_playlist = false, across_tracks = false, playlist_focused = false;
	bool confirm_trim = false, trim_export = false;
	std::uint64_t imported_pattern = 0;
	std::jthread worker;
	std::atomic<bool> busy = false;
	// Loading, saving and tool previews own the document and replace the
	// editor with a progress screen; preparing playback copies a snapshot
	// under the model lock and leaves the editor drawn and usable.
	bool job_hides_document = true;
	std::atomic<std::uint64_t> progress = 0, total = 0;
	std::string status = "Open a MIDI to edit its notes and controllers.";
	std::string job_status, completed_status;
	std::shared_ptr<midi_editor> loaded_document;
	std::shared_ptr<midi_editor::editor_event_source> prepared_source;
	std::shared_ptr<playback_event_source> active_playback_source;
	double prepared_seek = 0;
	bool completion_pending = false;
	bool stopped = false;
	std::wstring requested_path;
	bool ask_discard = false;

	int draw_channel = -1, draw_velocity = 100;
	tick draw_length = 0;
	int snap_index = 2;
	edit_mode mode = edit_mode::draw;
	lane_kind lane = lane_kind::velocity;
	bool ghosts = true, show_lane = true, help = false;
	// Ruler labels: clock time by default, or bar.beat positions.
	bool time_ruler = true;
	// Track list: only tracks with notes inside the visible time and key range.
	bool tracks_in_view_only = false;
	// Per-track flags for the current view, refreshed when the view or notes change.
	std::vector<std::uint8_t> tracks_in_view;
	std::uint64_t tracks_in_view_generation = ~std::uint64_t(0);
	tick tracks_in_view_start = 0, tracks_in_view_duration = 0;
	int tracks_in_view_low = -1, tracks_in_view_high = -1;
	const midi_editor* tracks_in_view_document = nullptr;
	// Transport state read once per frame; a new playback error becomes a status line.
	playback_snapshot transport;
	std::string last_playback_error;
	float lane_height = 110.f;
	double tempo_low = default_tempo_low_bpm;
	double tempo_high = default_tempo_high_bpm;
	double tempo_point = 120.;
	tick tempo_tick = 0;
	float scale_percent = 100.f;
	meta_event_editor meta_editor;
	std::string track_name, original_track_name;
	int named_track = -1;
	int audition_key = -1, audition_channel = 0;

	enum class gesture_kind
	{
		none,
		draw,
		select,
		erase,
		split,
		move,
		resize,
		stretch,
		pan,
		keyboard_pan,
		velocity,
		control,
		divider,
		// Playback tool drag: sounds notes as the pointer crosses their starts.
		scrub
	};

	gesture_kind gesture = gesture_kind::none;
	ImVec2 anchor_mouse{}, current_mouse{};
	tick anchor_tick = 0, current_tick = 0, pan_start = 0;
	int anchor_key = 60, current_key = 60, pan_low = 0, pan_high = midi_key_max;
	// A middle-drag started over the notes also scrolls keys; over the lane only time.
	bool pan_keys = false;
	// Notes sounding under the playback tool, released as the pointer leaves them.
	std::vector<note> scrub_held;
	std::int64_t delta_tick = 0;
	int delta_key = 0;
	tick gesture_earliest = 0;
	int gesture_lowest = 0, gesture_highest = 0;
	tick gesture_length = 0, stretch_begin = 0, stretch_end = 1;
	double stretch_factor = 1.;
	midi_editor::select_mode selection_mode = midi_editor::select_mode::add;
	std::vector<note> gesture_notes;
	std::vector<midi_editor::display_note> display_notes;
	// The visible note snapshot is reused while the view, notes, selection and
	// filters are unchanged; selection drags and other idle frames skip the scan.
	const midi_editor* display_cache_document = nullptr;
	std::uint64_t display_cache_generation = 0, display_cache_selection = 0;
	tick display_cache_start = 0, display_cache_duration = 0;
	int display_cache_low = -1, display_cache_high = -1;
	std::uint16_t display_cache_track = midi_editor::all_tracks;
	int display_cache_active = -1;
	bool display_cache_valid = false;
	bool note_batch_valid = false, ghost_batch_valid = false, velocity_columns_valid = false;
	ImVec2 batch_roll_min{}, batch_roll_max{}, batch_lane_min{}, batch_lane_max{};
	int batch_low = -1, batch_high = -1;
	struct note_quad
	{
		int x0, y0, x1, y1;
		ImU32 color;
		ImU32 border;
		std::uint32_t repeats = 1;
	};
	std::vector<note_quad> note_batch, ghost_batch, preview_batch;
	struct velocity_column
	{
		float y = 0.f;
		ImU32 color = 0;
		bool used = false;
		bool selected = false;
		bool held = false;
	};
	std::vector<velocity_column> velocity_columns;
	std::unordered_set<midi_editor::note_id_type> erased_notes;
	// Whether the previous erase stroke crossed no note; gates the ghost double-click.
	bool last_erase_was_empty = false;
	std::vector<std::pair<midi_editor::note_id_type, tick>> split_cuts;
	std::map<midi_editor::note_id_type, velocity_entry> velocities;

	std::map<tick, double> control_values;
	double anchor_value = 0;
	bool line_gesture = false, snap_bypass = false;
	ImGuiMouseButton gesture_button = ImGuiMouseButton_Left;
	double lane_hover_since = -1.;
	bool popup_was_open = false;
	// Tick under the pointer while it is over the note area; Ctrl+V pastes there.
	std::optional<tick> pointer_tick;

	enum class tool_kind
	{
		none,
		chopper,
		flip,
		claw,
		lfo
	};

	tool_kind tool = tool_kind::none;
	bool tool_open = false, preview_dirty = false;
	// Enter in the tool or editor window accepts once the preview catches up with
	// the settings, so the same tool can be reapplied without reaching for Accept.
	bool accept_pending = false, editor_focused = false;
	int divisions = 4, trash_every = 4, lfo_shape = 0;
	float time_multiplier = 1.f, gap = 0.f, period = 1.f, distortion = .5f;
	bool absolute_pattern = false, horizontal = true, vertical = false, preserve_starts = false;
	bool remove_short = true, compensate = false;
	float lfo_center = 64.f, lfo_range = 63.f, lfo_cycles = 1.f, lfo_phase = 0.f;

	explicit impl(playback_session& player, native_dialogs callbacks) : playback(player), dialogs(std::move(callbacks))
	{
	}

	// Whether the worker owns the document, so the editor must not be drawn.
	bool blocking() const { return busy.load(std::memory_order_acquire) && job_hides_document; }

	template<class Function>
	void start_job(std::string message, Function function, bool hides_document = true)
	{
		poll();

		if (busy || stopped)
			return;

		if (worker.joinable())
			worker.join();

		job_hides_document = hides_document;
		job_status = std::move(message);
		completed_status.clear();
		progress = total = 0;
		completion_pending = true;

		busy.store(true, std::memory_order_release);

		worker = std::jthread([this, function = std::move(function)](std::stop_token stop) mutable
		{
			try
			{
				function(stop);
			}
			catch (const std::exception& error)
			{
				completed_status = error.what();
			}
			catch (...)
			{
				completed_status = "Editor operation failed.";
			}

			busy.store(false, std::memory_order_release);
		});
	}

	void poll()
	{
		if (busy.load(std::memory_order_acquire) || !completion_pending)
			return;

		if (worker.joinable())
			worker.join();

		completion_pending = false;
		if (!completed_status.empty())
			status = std::move(completed_status);

		if (loaded_document)
		{
			document = std::move(loaded_document);
			song.reset();
			playlist = {};
			comparison = {};
			event_transfer = {};
			if (!document->playlist().mismatches.empty())
				playlist.select_source(document->playlist().mismatches.begin()->first);
			show_playlist = !document->playlist().patterns.empty();
			across_tracks = playlist_focused = false;
			display_cache_valid = false;
			tracks_in_view_document = nullptr;
			meta_editor = {};
			named_track = -1;
			draw_channel = -1;
			draw_length = 0;
			gesture = gesture_kind::none;
		}
		if (imported_pattern)
		{
			playlist.select_source(imported_pattern);
			imported_pattern = 0;
		}

		if (prepared_source)
		{
			auto pristine = std::move(prepared_source);
			active_playback_source = pristine->fork_reader();
			auto factory = [pristine]() -> std::shared_ptr<playback_event_source>
			{
				return pristine->fork_reader();
			};

			if (!playback.open_external(
					active_playback_source, false, prepared_seek, std::move(factory), editor_start_lead_in_us))
				status = "Playback is busy; stop it before playing the editor.";
		}
	}

	void load(std::wstring path)
	{
		if (path.empty() || busy || stopped)
			return;

		finish_gesture(false);

		if (tool != tool_kind::none)
			document->cancel_tool_preview();

		tool = tool_kind::none;
		tool_open = false;

		start_job("Loading MIDI...", [this, path = std::move(path)](std::stop_token stop)
		{
			auto next = std::make_shared<midi_editor>();
			next->on_load_progress = [this, stop](std::uint64_t done, std::uint64_t size)
			{
				progress = done;
				total = size;
				if (stop.stop_requested())
					throw std::runtime_error("Load cancelled.");
			};

			if (!next->load_file(path))
				throw std::runtime_error("Could not load the MIDI file.");

			if (stop.stop_requested())
				throw std::runtime_error("Load cancelled.");

			next->on_load_progress = {};
			completed_status = "Loaded " + utf8(std::filesystem::path(path).filename().wstring());
			if (!next->playlist_warning().empty())
				completed_status = next->playlist_warning();

			loaded_document = std::move(next);
		});
	}

	void request_load(std::wstring path)
	{
		poll();

		if (path.empty() || busy)
			return;
		if (document->is_modified() || (song && song->is_modified()))
		{
			requested_path = std::move(path);
			ask_discard = true;
		}
		else
			load(std::move(path));
	}

	void save(bool export_only, bool confirmed = false)
	{
		if (song)
		{
			status = "Apply or cancel the pattern edits before saving the song.";
			return;
		}
		if (!dialogs.save_midi || busy || tool != tool_kind::none || !document->is_file_loaded())
			return;
		if (!export_only && !document->playlist_conflict().empty())
		{
			show_playlist = true;
			status = "Resolve the highlighted track overlap before saving, or use Export MIDI for a flat copy.";
			return;
		}
		if (!confirmed && document->backbone_trimmed())
		{
			confirm_trim = true;
			trim_export = export_only;
			return;
		}

		auto suggested = std::filesystem::path(document->get_filename());
		suggested.replace_filename(suggested.stem().wstring() + (export_only ? L"-export.mid" : L"-edited.mid"));
		auto path = dialogs.save_midi(suggested.wstring());
		if (path.empty())
			return;

		start_job(export_only ? "Exporting MIDI..." : "Saving MIDI...",
			[this, path = std::move(path), export_only](std::stop_token)
		{
			write_document(path, export_only);
			completed_status = (export_only ? "Exported " : "Saved ") + utf8(path);
		});
	}

	void write_document(const std::wstring& path, bool export_only, std::uint64_t pattern = 0)
	{
		const auto output = std::filesystem::absolute(path);

		// A mapped source remains open for the lifetime of this document.
		// Replacing another output is transactional; the source is never truncated.
		const auto source_path = std::filesystem::absolute(document->get_filename());
		const auto normalized_output = std::filesystem::weakly_canonical(output.parent_path()) / output.filename();
		const auto normalized_source =
			std::filesystem::weakly_canonical(source_path.parent_path()) / source_path.filename();

		if (_wcsicmp(normalized_output.c_str(), normalized_source.c_str()) == 0)
			throw std::runtime_error("Choose a file different from the currently mapped source MIDI.");

		const auto temporary = output.parent_path() /
			(L".safc-editor-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) +
				L".mid");
		// CREATE_NEW reserves this exact temporary path without replacing
		// anything left by an earlier run or another document.

		const auto handle =
			CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);

		if (handle == INVALID_HANDLE_VALUE)
			throw std::runtime_error("Could not create a temporary MIDI beside the output.");

		CloseHandle(handle);
		struct cleanup
		{
			std::filesystem::path path;
			~cleanup()
			{
				std::error_code error;
				std::filesystem::remove(path, error);
			}
		} cleanup_temporary{temporary};

		const bool ok = pattern ? document->export_pattern(pattern, temporary.wstring())
			: document->export_current(temporary.wstring(), !export_only);
		if (!ok)
			throw std::runtime_error("Could not write MIDI. Check disk space, track limits and playlist overlaps.");

		if (!MoveFileExW(temporary.c_str(), output.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			throw std::runtime_error("Could not install edited MIDI: Windows error " + std::to_string(GetLastError()));

		if (!export_only && !pattern)
			document->mark_saved();
	}

	// Scope changes and history can restore a selection made on other tracks.
	// Trim it at those boundaries, without walking selected notes on idle frames.
	void keep_active_track_selection()
	{
		if (!across_tracks)
			document->keep_active_track_selection();
	}

	void step_history(bool redo)
	{
		const auto version = document->get_selection_version();
		if (redo)
			document->redo();
		else
			document->undo();
		if (version != document->get_selection_version())
			keep_active_track_selection();
	}

	void switch_roll(std::shared_ptr<midi_editor> roll)
	{
		finish_gesture(false);
		document = std::move(roll);
		keep_active_track_selection();
		pointer_tick.reset();
		meta_editor = {};
		draw_channel = named_track = -1;
		draw_length = 0;
		lane = lane_kind::velocity;
		tracks_in_view_document = nullptr;
		display_cache_valid = false;
		playlist_focused = false;
	}

	void playlist_action(playlist_view::action action)
	{
		const auto id = playlist.selected_pattern;
		if (action == playlist_view::action::edit && id)
		{
			auto draft = document->edit_pattern(id);
			song = document;
			switch_roll(std::move(draft));
			status = "Notes, controller lanes and meta events use pattern time. Apply updates every linked clip.";
		}
		else if (action == playlist_view::action::import_midi && dialogs.open_midi)
		{
			const auto path = dialogs.open_midi();
			if (!path.empty())
				start_job("Importing pattern...", [this, path, events = playlist.import_events](std::stop_token)
				{
					const auto name = utf8(std::filesystem::path(path).stem().wstring());
					imported_pattern = document->import_pattern(path, name, events);
					completed_status = "Imported " + name + ". Choose a start tick and click Place.";
				});
		}
		else if (action == playlist_view::action::export_midi && id && dialogs.save_midi)
		{
			auto suggested = std::filesystem::path(document->get_filename());
			suggested.replace_filename(L"pattern-" + std::to_wstring(id) + L".mid");
			const auto path = dialogs.save_midi(suggested.wstring());
			if (!path.empty())
				start_job("Exporting pattern...", [this, path, id](std::stop_token)
				{
					write_document(path, true, id);
					completed_status = "Exported pattern to " + utf8(path);
				});
		}
	}

	void draw_playlist()
	{
		playlist_focused = false;
		if (!show_playlist && !song)
			return;
		ImGui::BeginDisabled(tool != tool_kind::none || busy || gesture != gesture_kind::none);
		try
		{
			if (song)
			{
				const auto id = playlist.selected_pattern;
				const auto& list = song->playlist();
				const auto uses = std::count_if(list.clips.begin(), list.clips.end(),
					[&](const auto& clip) { return clip.pattern == id; });
				const bool apply = ImGui::Button("Apply to song");
				ImGui::SameLine();
				const bool cancel = ImGui::Button("Cancel pattern edits");
				ImGui::SameLine();
				ImGui::Text("Source  |  %s  |  %zu linked clips  |  Play auditions this pattern",
					list.patterns.at(id).name.c_str(), std::size_t(uses));
				if (apply || cancel)
				{
					if (apply && document->is_modified())
						song->apply_pattern(id, *document);
					switch_roll(std::move(song));
					status = apply ? "Pattern applied to song." : "Pattern edits discarded.";
				}
			}
			else
			{
				ImGui::BeginDisabled(!document->has_selection());
				const bool extract = ImGui::Button("Extract pattern");
				ImGui::EndDisabled();
				ImGui::SetItemTooltip("Move selected notes into a pattern. Its first clip keeps their timing.");
				if (extract)
				{
					const auto id = document->extract_pattern(
						"Pattern " + std::to_string(document->playlist().patterns.size() + 1));
					playlist.select_source(id, document->playlist().clips.back().id);
					status = "Selection moved to a linked pattern. Double-click its clip to edit the notes.";
				}
				ImGui::SameLine();
				const auto& list = document->playlist();
				ImGui::BeginDisabled(list.patterns.size() < 2);
				const bool compare = ImGui::Button("Compare...");
				ImGui::EndDisabled();
				ImGui::SetItemTooltip("Compare a mismatch or any two patterns in the piano roll.");
				if (compare)
					comparison.open(*document, playlist.selected_pattern);
				ImGui::SameLine();
				ImGui::BeginDisabled(list.patterns.empty());
				const bool transfer = ImGui::Button("Transfer events...");
				ImGui::EndDisabled();
				ImGui::SetItemTooltip("Move or copy controllers, tempo, markers and other events between sources.");
				if (transfer)
					event_transfer.open(*document, playlist.selected_pattern, playlist.selected_clip);
				ImGui::SameLine();
				if (!list.mismatches.empty())
					ImGui::TextColored({1.f, .72f, .35f, 1.f}, "%zu pending  |  Compare to review",
						list.mismatches.size());
				else
					ImGui::TextDisabled("Backbone  |  %zu patterns", list.patterns.size());
			}
			ImGui::SameLine();
			if (ImGui::Checkbox("Select across tracks", &across_tracks))
			{
				if (across_tracks)
					ghosts = true;
				else
					keep_active_track_selection();
			}
			ImGui::SetItemTooltip("Box select or Ctrl+A across all tracks. Switching tracks keeps the selection. "
				"Turning this off keeps only the active track's selection.");
			if (show_playlist && !song)
			{
				auto result = playlist_view::action::none;
				// Leave room for the roll below while showing multiple source rows
				// even when the clip controls wrap onto a second line.
				const auto height = std::clamp(ImGui::GetContentRegionAvail().y - scaled(300.f),
					scaled(245.f), scaled(320.f));
				if (ImGui::BeginChild("Pattern playlist", {0, height},
					ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeY))
				{
					playlist_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
					result = playlist.draw(*document, status, snap_ticks());
				}
				ImGui::EndChild();
				playlist_action(result);
			}
		}
		catch (const std::exception& error)
		{
			status = error.what();
		}
		ImGui::EndDisabled();
	}

	void play(bool from_view)
	{
		const auto playback_state = playback.snapshot();
		if (playback_state.busy)
		{
			playback.stop();
			return;
		}

		if (busy || !document->is_file_loaded())
			return;

		const auto start_seconds = from_view ? document->get_seconds_at_tick(document->get_view_start_tick()) : 0.;

		start_job("Preparing editor playback...", [this, start_seconds](std::stop_token stop)
		{
			auto source = document->make_playback_source();
			if (stop.stop_requested())
				return;

			prepared_seek = source->total_duration_us()
				? std::clamp(start_seconds * 1000000. / double(source->total_duration_us()), 0., 1.)
				: 0.;

			prepared_source.reset(static_cast<midi_editor::editor_event_source*>(source.release()));
			completed_status = "Playing a snapshot of the current edits.";
		}, false);
	}

	tick snap_ticks() const
	{
		// Whole-note divisions in Snap combo order: straight, then triplets, then Off.
		static constexpr int denominators[] = {4, 8, 16, 32, 64, 6, 12, 24, 0};
		return denominators[snap_index] ? std::max<tick>(1, tick(document->get_ppqn()) * 4 / denominators[snap_index])
										: 1;
	}
	tick snapped(tick value, bool bypass = false) const
	{
		const auto cell = bypass ? tick(1) : snap_ticks();
		return (value / cell) * cell;
	}
	// A drawn note keeps its picked length and reaches the end of the grid
	// cell under the pointer; Alt follows the pointer tick instead.
	tick draw_end() const
	{
		const auto cell = snap_bypass ? tick(1) : snap_ticks();
		return std::max(anchor_tick + gesture_length, snapped(current_tick, snap_bypass) + cell);
	}

	int channel() const { return draw_channel >= 0 ? draw_channel : document->get_active_track_channel(); }
	lane_type control_lane() const
	{
		switch (lane)
		{
		case lane_kind::pitch_bend:
			return lane_type::pitch_bend;
		case lane_kind::pan:
			return lane_type::pan;
		default:
			return lane_type::channel_volume;
		}
	}
	double lane_max() const { return lane == lane_kind::pitch_bend ? pitch_bend_max : midi_value_max; }
	// Latest point of the tempo or controller lane before `position`; its value still applies there.
	std::optional<std::pair<tick, double>> lane_point_before(tick position) const
	{
		if (lane == lane_kind::velocity)
			return std::nullopt;
		if (lane == lane_kind::tempo)
			return document->get_tempo_point_before(position);

		const auto point = document->get_channel_control_point_before(
			document->get_active_track(), std::uint8_t(channel()), control_lane(), position);
		if (!point)
			return std::nullopt;
		return std::pair{point->tick, double(point->value)};
	}

	void audition(int key, int note_channel = -1)
	{
		if (key == audition_key)
			return;
		if (audition_key >= 0)
			playback.audition_note(std::uint8_t(audition_key), 0, std::uint8_t(audition_channel), false);

		audition_key = key;
		if (key >= 0)
		{
			audition_channel = note_channel >= 0 ? note_channel : channel();
			playback.audition_note(
				std::uint8_t(key), std::uint8_t(draw_velocity), std::uint8_t(audition_channel), true);
		}
	}

	void apply_control_gesture()
	{
		if (control_values.empty())
			return;

		if (lane == lane_kind::tempo)
		{
			document->set_tempo_points({control_values.begin(), control_values.end()});
			return;
		}

		std::vector<std::pair<tick, std::uint16_t>> values;
		values.reserve(control_values.size());
		for (const auto& [position, value] : control_values)
			values.emplace_back(position, std::uint16_t(std::lround(value)));

		document->set_channel_control_points(
			document->get_active_track(), std::uint8_t(channel()), control_lane(), std::move(values));
	}

	void apply_gesture()
	{
		switch (gesture)
		{
		case gesture_kind::draw:
			document->insert_note(anchor_tick, draw_end(), std::uint8_t(current_key),
				std::uint8_t(draw_velocity), std::uint8_t(channel()), document->get_active_track());
			break;
		case gesture_kind::select:
			document->select_rect(std::min(anchor_tick, current_tick), std::max(anchor_tick, current_tick) + 1,
				std::uint8_t(std::min(anchor_key, current_key)), std::uint8_t(std::max(anchor_key, current_key)),
				across_tracks ? midi_editor::all_tracks : document->get_active_track(), selection_mode);
			break;
		case gesture_kind::erase:
		{
			// As in FL Studio, an erase stroke over empty space drops the selection.
			last_erase_was_empty = erased_notes.empty();
			if (last_erase_was_empty)
			{
				deselect();
				break;
			}
			std::vector<midi_editor::note_id_type> ids(erased_notes.begin(), erased_notes.end());
			const auto count = document->erase_notes(std::move(ids));
			if (count)
				status = "Erased " + std::to_string(count) + (count == 1 ? " note." : " notes.");
			break;
		}
		case gesture_kind::split:
		{
			const auto count = document->split_notes_at(std::move(split_cuts));
			status = count
				? "Split " + std::to_string(count) + (count == 1 ? " note; shorter piece selected."
					: " notes; shorter pieces selected.")
				: "The split line did not cross the middle of an active-track note.";
			break;
		}
		case gesture_kind::move:
			if (delta_tick || delta_key)
				document->move_selected_notes(delta_tick, delta_key);
			break;
		case gesture_kind::resize:
		{
			if (!delta_tick)
				break;
			std::vector<midi_editor::note_id_type> ids;
			ids.reserve(gesture_notes.size());
			for (const auto& value : gesture_notes)
				ids.push_back(value.id);

			document->resize_notes_by(std::move(ids), delta_tick);
			break;
		}
		case gesture_kind::stretch:
			document->stretch_selected_notes(stretch_factor, stretch_begin);
			break;
		case gesture_kind::control:
			apply_control_gesture();
			break;
		case gesture_kind::velocity:
		{
			std::vector<velocity_entry> entries;
			entries.reserve(velocities.size());
			for (const auto& [id, value] : velocities)
			{
				std::uint8_t previous;
				document->set_note_velocity_transient(value.note, value.new_velocity, previous);
				entries.push_back(value);
			}
			document->commit_velocity_gesture(std::move(entries));
			break;
		}
		default:
			break;
		}
	}

	struct canvas_view;

	void release_scrub()
	{
		for (const auto& value : scrub_held)
			playback.audition_note(value.key, 0, value.channel, false);
		scrub_held.clear();
	}

	// Playback tool step. The first step sounds the visible notes under the
	// pointer; later steps sound only notes whose start the pointer crossed
	// since the previous frame, so a held pointer never retriggers. Notes stop
	// once the pointer leaves their span, and all stop when the drag ends.
	void scrub_step(const canvas_view& view, tick previous, tick current, bool initial)
	{
		for (auto it = scrub_held.begin(); it != scrub_held.end();)
		{
			if (current < it->start_tick || current >= it->end_tick)
			{
				playback.audition_note(it->key, 0, it->channel, false);
				it = scrub_held.erase(it);
			}
			else
				++it;
		}

		const auto track_filter = ghosts ? midi_editor::all_tracks : document->get_active_track();
		const tick low = std::min(previous, current), high = std::max(previous, current);
		std::size_t started = 0;
		for (const auto& value : document->get_notes_in_range(
				 low, high == std::numeric_limits<tick>::max() ? high : high + 1, std::uint8_t(view.low),
				 std::uint8_t(view.high), track_filter))
		{
			const bool crossed = initial ? value.start_tick <= current && current < value.end_tick
				: current >= previous		 ? value.start_tick > previous && value.start_tick <= current
											 : value.start_tick >= current && value.start_tick < previous;
			if (!crossed || started >= scrub_polyphony_limit)
				continue;
			if (std::any_of(scrub_held.begin(), scrub_held.end(), [&](const note& held) { return held.id == value.id; }))
				continue;

			playback.audition_note(value.key, std::max<std::uint8_t>(1, value.velocity), value.channel, true);
			scrub_held.push_back(value);
			++started;
		}
	}

	void finish_gesture(bool apply)
	{
		audition(-1);
		release_scrub();
		if (apply)
			apply_gesture();
		gesture = gesture_kind::none;
		gesture_notes.clear();
		erased_notes.clear();
		split_cuts.clear();
		velocities.clear();
		control_values.clear();
		delta_tick = 0;
		delta_key = 0;
		snap_bypass = false;
	}

	// move_notes_op leaves out notes that would cross a score edge, which would
	// scatter a chord; clamp to the selection bounds and skip no-op moves.
	// key_step keeps octave transposition in whole octaves.
	void nudge_selection(std::int64_t ticks, int keys, int key_step = 1)
	{
		tick begin, end;
		std::uint8_t low, high;
		if (!document->get_selection_bounds(begin, end, low, high))
			return;

		ticks = std::max(ticks, -std::int64_t(begin));
		keys = std::clamp(keys, -int(low), midi_key_max - int(high)) / key_step * key_step;
		if (ticks || keys)
			document->move_selected_notes(ticks, keys);
	}

	void copy_selection(bool cut)
	{
		const auto count = document->copy_selected_notes();
		if (cut && count)
			document->delete_selected_notes();
		status = count ? (cut ? "Cut " : "Copied ") + note_count(count) + "." : "Select notes to copy.";
	}

	// Like FL Studio's piano roll: the copied group keeps its keys and relative
	// timing and starts at the snapped pointer tick, or at the start of the view
	// when the pointer is not over the notes (toolbar button). Alt skips snap.
	void paste_selection(bool at_pointer)
	{
		const bool use_pointer = at_pointer && pointer_tick.has_value();
		const tick target = use_pointer ? snapped(*pointer_tick, ImGui::GetIO().KeyAlt)
										: snapped(document->get_view_start_tick() + snap_ticks() - 1);
		const auto count = document->paste_clipboard(target);
		if (!count)
		{
			status = "The clipboard is empty.";
			return;
		}
		status = "Pasted " + note_count(count) + (use_pointer ? " at the pointer." : " at the start of the view.");
	}

	void deselect()
	{
		const auto count = document->selection_count();
		if (!count)
			return;
		document->clear_selection();
		status = "Deselected " + note_count(count) + ".";
	}

	void duplicate_selection()
	{
		const auto count = document->duplicate_selected();
		status = count ? "Duplicated " + note_count(count) + "." : "Select notes to duplicate.";
	}

	void delete_selection()
	{
		const auto count = document->selection_count();
		document->delete_selected_notes();
		status = count ? "Deleted " + note_count(count) + "." : "Select notes to delete.";
	}

	// Glue joins overlapping or touching notes of one key and channel; the
	// selection, or the active track when nothing is selected.
	void glue_selection()
	{
		const bool selected = document->has_selection();
		const auto [joined, produced] = document->glue_notes();
		if (joined)
			status = "Glued " + note_count(joined) + " into " + note_count(produced) + ".";
		else
			status = selected ? "No overlapping or touching notes of one key in the selection."
							  : "No overlapping or touching notes of one key on the active track.";
	}

	void quantize_selection()
	{
		const auto count = document->selection_count();
		if (!count)
			status = "Select notes to quantize.";
		else if (snap_ticks() <= 1)
			status = "Choose a Snap grid to quantize.";
		else
		{
			document->quantize_selected(snap_ticks());
			status = "Quantized " + note_count(count) + ".";
		}
	}

	void open_tool(tool_kind value)
	{
		if (busy || !document->is_file_loaded())
			return;

		finish_gesture(false);
		document->cancel_tool_preview();
		tool = value;
		tool_open = true;
		preview_dirty = true;
		accept_pending = false;

		if (tool == tool_kind::lfo)
		{
			lfo_center = lane == lane_kind::pitch_bend ? float(pitch_bend_center) : 64.f;
			lfo_range = lane == lane_kind::pitch_bend ? float(pitch_bend_max - pitch_bend_center) : 63.f;
		}
	}

	void preview()
	{
		if (busy || tool == tool_kind::none)
			return;

		preview_dirty = false;
		const auto kind = tool;
		const auto begin_initial = document->get_view_start_tick();
		tick begin = begin_initial, end = begin + document->get_view_duration_ticks();
		std::uint8_t low = 0, high = midi_key_max;

		document->get_selection_bounds(begin, end, low, high);

		const auto current_channel = channel();
		const auto step = snap_ticks();

		start_job("Updating tool preview...", [=, this](std::stop_token)
		{
			switch (kind)
			{
			case tool_kind::chopper:
				document->chop_tool(divisions, time_multiplier, gap, absolute_pattern, true);
				break;
			case tool_kind::flip:
				document->flip_tool(horizontal, preserve_starts, vertical, true);
				break;
			case tool_kind::claw:
				document->claw_tool(period, trash_every, distortion, remove_short, compensate, true);
				break;
			case tool_kind::lfo:
			{
				if (lane == lane_kind::velocity)
					document->lfo_velocity_tool(
						lfo_center, lfo_range, lfo_cycles, lfo_phase / 360., midi_editor::lfo_shape(lfo_shape), true);
				else if (lane != lane_kind::tempo)
					document->lfo_control_tool(control_lane(), std::uint8_t(current_channel), begin, end, step,
						lfo_center, lfo_range, lfo_cycles, lfo_phase / 360., midi_editor::lfo_shape(lfo_shape), true);
				break;
			}
			default:
				break;
			}
			completed_status =
				"Preview ready. Enter or Accept commits one undo step; Esc or Cancel restores the document.";
		});
	}

	bool tool_acceptable() const { return !(tool == tool_kind::lfo && lane == lane_kind::tempo); }

	void accept_tool()
	{
		document->accept_tool_preview();
		tool = tool_kind::none;
		tool_open = false;
		accept_pending = false;
		status = "Tool accepted as one undo step.";
	}

	void draw_tool()
	{
		if (tool == tool_kind::none)
			return;
		if (!tool_open && !busy)
		{
			document->cancel_tool_preview();
			tool = tool_kind::none;
			accept_pending = false;
			status = "Preview cancelled.";
			return;
		}

		const char* title = tool == tool_kind::chopper ? "Chopper"
			: tool == tool_kind::flip				  ? "Flip score"
			: tool == tool_kind::claw				  ? "Claw machine"
													   : "LFO";
		ImGui::SetNextWindowSize(
			ImVec2(scaled(390.f), scaled(tool == tool_kind::flip ? 245.f : 355.f)), ImGuiCond_FirstUseEver);
		bool open = tool_open;

		if (begin_folded_window(title, &open))
		{
			// Enter accepts and Esc cancels while this window or the editor has focus.
			// Owning the keys keeps keyboard navigation from also toggling a checkbox or
			// opening a slider's text field; a text field or popup keeps its own keys.
			const auto& io = ImGui::GetIO();
			const bool keys = (editor_focused || ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) &&
				!io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
			if (keys)
			{
				const auto owner = ImGui::GetID("##tool-keys");
				for (const auto key : {ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Escape})
					ImGui::SetKeyOwner(key, owner);
				if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
					accept_pending = tool_acceptable();
				else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
					open = false;
			}

			ImGui::TextWrapped("Preview affects selected notes, or the active track when nothing is selected. "
							   "Enter accepts; Esc cancels.");
			ImGui::Separator();
			ImGui::BeginDisabled(busy);
			bool changed = false;

			if (tool == tool_kind::chopper)
			{
				changed |= ImGui::SliderInt("Slices / beat", &divisions, 1, 64);
				changed |= ImGui::SliderFloat(
					"Time multiplier", &time_multiplier, .0625f, 16.f, "%.3f", ImGuiSliderFlags_Logarithmic);
				changed |= ImGui::SliderFloat("Gap (%)", &gap, 0.f, 99.f, "%.1f");
				changed |= ImGui::Checkbox("Align pattern to score grid", &absolute_pattern);
			}
			else if (tool == tool_kind::flip)
			{
				changed |= ImGui::Checkbox("Horizontal", &horizontal);
				changed |= ImGui::Checkbox("Preserve start-time pattern", &preserve_starts);
				changed |= ImGui::Checkbox("Vertical", &vertical);
			}
			else if (tool == tool_kind::claw)
			{
				changed |=
					ImGui::SliderFloat("Period (beats)", &period, .0625f, 64.f, "%.3f", ImGuiSliderFlags_Logarithmic);
				changed |= ImGui::SliderInt("Remove every", &trash_every, 2, 64);
				changed |= ImGui::SliderFloat("Time distortion", &distortion, 0.f, 1.f);
				changed |= ImGui::Checkbox("Remove short notes", &remove_short);
				changed |= ImGui::Checkbox("Stretch to original length", &compensate);
			}
			else
			{
				const char* lane_names[] = {"Note velocity", "Pitch bend", "Pan", "Channel volume", "Tempo"};
				ImGui::Text("Target: %s", lane_names[static_cast<int>(lane)]);
				if (lane == lane_kind::tempo)
					ImGui::TextWrapped(
						"LFO supports velocity, pitch bend, pan and channel volume. Choose one of those lanes first.");
				changed |= ImGui::SliderFloat("Center", &lfo_center, 0.f, float(lane_max()), "%.0f");
				changed |= ImGui::SliderFloat("Range", &lfo_range, 0.f, float(lane_max()), "%.0f");
				changed |=
					ImGui::SliderFloat("Cycles", &lfo_cycles, .0625f, 64.f, "%.3f", ImGuiSliderFlags_Logarithmic);
				changed |= ImGui::SliderFloat("Phase (degrees)", &lfo_phase, 0.f, 360.f, "%.0f");
				changed |= ImGui::Combo("Shape", &lfo_shape, "Sine\0Triangle\0Square\0");
			}
			if (changed)
				preview_dirty = true;
			ImGui::Separator();
			ImGui::BeginDisabled(preview_dirty || !tool_acceptable());
			if (ImGui::Button("Accept", ImVec2(scaled(100.f), 0)))
				accept_tool();
			ImGui::EndDisabled();
			ImGui::SameLine();

			if (ImGui::Button("Cancel", ImVec2(scaled(100.f), 0)))
				open = false;
			ImGui::EndDisabled();
			if (busy)
				ImGui::TextUnformatted(job_status.c_str());
		}
		end_folded_window();

		if (tool != tool_kind::none)
			tool_open = open;
		if (!tool_open)
			accept_pending = false;
		// A pending Enter waits for the preview of the current settings to finish.
		else if (accept_pending && !busy && !preview_dirty)
		{
			if (tool_acceptable())
				accept_tool();
			else
				accept_pending = false;
		}
		// Wait until a slider or field is released so dragging does not restart
		// the preview job, and the editor's progress screen, on every step.
		if (preview_dirty && tool_open && !busy && !ImGui::IsAnyItemActive())
			preview();
	}

	void shortcuts()
	{
		auto& io = ImGui::GetIO();
		// Esc that has just closed a combo or popup must not also drop the selection.
		const bool popup_closed = popup_was_open;
		popup_was_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
		if (ImGui::IsPopupOpen("Meta events") || ImGui::IsPopupOpen(pattern_compare::title) ||
			ImGui::IsPopupOpen(pattern_event_transfer::title) ||
			!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) ||
			io.WantTextInput || ImGui::IsAnyItemActive() || blocking())
			return;

		if (ImGui::IsKeyPressed(ImGuiKey_Escape))
		{
			// A gesture in progress owns Esc; otherwise it deselects, except under a tool preview.
			if (gesture != gesture_kind::none)
				finish_gesture(false);
			else if (tool == tool_kind::none && !popup_closed && !popup_was_open)
				deselect();
			return;
		}

		if (tool != tool_kind::none)
			return;

		if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z))
			step_history(io.KeyShift);
		if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y))
			step_history(true);
		if (playlist_focused)
		{
			if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false))
				save(false);
			if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
				play(false);
			return;
		}
		// Only undo/redo and moves repeat while held; the other shortcuts act once per press.
		if (io.KeyCtrl)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_C, false))
				copy_selection(false);
			if (ImGui::IsKeyPressed(ImGuiKey_X, false))
				copy_selection(true);
			if (ImGui::IsKeyPressed(ImGuiKey_V, false))
				paste_selection(true);
			if (ImGui::IsKeyPressed(ImGuiKey_B, false))
				duplicate_selection();
			if (ImGui::IsKeyPressed(ImGuiKey_A, false))
				document->select_rect(
					0, document->get_total_ticks() + 1, 0, midi_key_max,
					across_tracks ? midi_editor::all_tracks : document->get_active_track());
			if (ImGui::IsKeyPressed(ImGuiKey_D, false))
				deselect();
			if (ImGui::IsKeyPressed(ImGuiKey_G, false))
				glue_selection();
			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
				nudge_selection(0, 12, 12);
			if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
				nudge_selection(0, -12, 12);
			if (ImGui::IsKeyPressed(ImGuiKey_S, false))
				save(false);
			if (ImGui::IsKeyPressed(ImGuiKey_O, false) && dialogs.open_midi)
				request_load(dialogs.open_midi());
		}
		else if (io.KeyAlt)
		{
			if (!across_tracks && ImGui::IsKeyPressed(ImGuiKey_V, false))
			{
				ghosts = !ghosts;
				if (!ghosts)
					keep_active_track_selection();
			}
			if (ImGui::IsKeyPressed(ImGuiKey_C, false))
				document->change_channel_selected(std::uint8_t(channel()));
			if (ImGui::IsKeyPressed(ImGuiKey_U, false))
				open_tool(tool_kind::chopper);
			if (ImGui::IsKeyPressed(ImGuiKey_Y, false))
				open_tool(tool_kind::flip);
			if (ImGui::IsKeyPressed(ImGuiKey_W, false))
				open_tool(tool_kind::claw);
			if (ImGui::IsKeyPressed(ImGuiKey_O, false))
				open_tool(tool_kind::lfo);
		}
		else
		{
			if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_C, false))
				document->select_channel(std::uint8_t(channel()), document->get_active_track());
			if (!io.KeyShift)
			{
				if (ImGui::IsKeyPressed(ImGuiKey_C, false))
					mode = edit_mode::split;
				if (ImGui::IsKeyPressed(ImGuiKey_P, false))
					mode = edit_mode::draw;
				if (ImGui::IsKeyPressed(ImGuiKey_E, false))
					mode = edit_mode::select;
				if (ImGui::IsKeyPressed(ImGuiKey_D, false))
					mode = edit_mode::erase;
				if (ImGui::IsKeyPressed(ImGuiKey_Y, false))
					mode = edit_mode::playback;
			}
			if (ImGui::IsKeyPressed(ImGuiKey_Delete, false))
				delete_selection();
			if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
				play(true);
			if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
				nudge_selection(-std::int64_t(snap_ticks()), 0);
			if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
				nudge_selection(std::int64_t(snap_ticks()), 0);
			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
				nudge_selection(0, 1);
			if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
				nudge_selection(0, -1);
			if (ImGui::IsKeyPressed(ImGuiKey_Q, false))
				quantize_selection();
		}
	}

	void draw_toolbar()
	{
		const bool loaded = document->is_file_loaded();
		ImGui::BeginDisabled(tool != tool_kind::none);
		ImGui::BeginDisabled(bool(song));
		if (ImGui::Button("Open MIDI...") && dialogs.open_midi)
			request_load(dialogs.open_midi());
		ImGui::EndDisabled();

		ImGui::SameLine();
		ImGui::BeginDisabled(!loaded || busy);
		ImGui::BeginDisabled(bool(song));
		if (ImGui::Button("Save as..."))
			save(false);
		ImGui::SetItemTooltip("Save playable MIDI with linked patterns and playlist metadata.");

		ImGui::SameLine();
		if (ImGui::Button("Export MIDI..."))
			save(true);
		ImGui::SetItemTooltip("Export the song as plain MIDI without pattern metadata.");
		ImGui::EndDisabled();

		ImGui::SameLine();
		if (ImGui::Button("Play"))
			play(false);

		ImGui::SameLine();
		if (ImGui::Button("From view"))
			play(true);

		ImGui::SameLine();
		ImGui::BeginDisabled(!loaded || busy || !document->get_track_count());
		if (ImGui::Button("Meta events..."))
		{
			finish_gesture(false);
			meta_editor.open(*document);
		}
		help_tip(song ? "Edit this source's meta events in pattern ticks." :
			"Edit Backbone meta events. Open the source to edit pattern events.");
		ImGui::EndDisabled();

		ImGui::EndDisabled();
		ImGui::EndDisabled();

		// Stop and Help work before a MIDI is open, and while a tool is open.
		ImGui::SameLine();
		if (ImGui::Button("Stop"))
			playback.stop();

		ImGui::SameLine();
		if (ImGui::Button("Help"))
			help = !help;

		if (blocking() || !loaded)
			return;

		if (!song)
		{
			if (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x -
				ImGui::GetItemRectMax().x > scaled(110.f))
				ImGui::SameLine();
			ImGui::BeginDisabled(tool != tool_kind::none || gesture != gesture_kind::none);
			if (ImGui::Checkbox("Playlist", &show_playlist) && !show_playlist)
			{
				across_tracks = false;
				keep_active_track_selection();
			}
			ImGui::EndDisabled();
			ImGui::SetItemTooltip("Arrange patterns, extract selected notes across tracks and edit the Backbone.");
			if (!show_playlist && !document->playlist_conflict().empty())
			{
				ImGui::SameLine();
				ImGui::TextColored({1.f, .72f, .35f, 1.f}, "Track overlap");
			}
		}

		ImGui::BeginDisabled(tool != tool_kind::none);
		ImGui::BeginDisabled(!document->can_undo());
		if (ImGui::Button("Undo"))
			step_history(false);

		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!document->can_redo());
		if (ImGui::Button("Redo"))
			step_history(true);

		ImGui::EndDisabled();
		ImGui::SameLine();
		const auto history = document->get_history_stats();
		const bool compactable = history.edited_notes || history.suppressed_notes || history.undo_steps ||
			history.redo_steps;
		ImGui::BeginDisabled(!compactable);
		if (ImGui::Button("Compact history"))
		{
			const auto result = document->compact_history();
			status = "History compacted: " + std::to_string(result.merged_notes) + " edits folded; " +
				std::to_string(result.discarded_undo_steps + result.discarded_redo_steps) + " undo steps cleared.";
		}
		ImGui::EndDisabled();
		ImGui::SetItemTooltip(
			"Compact history: merge session edits into the score and clear Undo/Redo. Keeps notes and selection, "
			"releases history memory and restores query speed; cannot be undone.\n"
			"Session edits: %zu | Suppressed: %zu | Undo: %zu | Redo: %zu",
			history.edited_notes, history.suppressed_notes, history.undo_steps, history.redo_steps);
		ImGui::SameLine();
		if (ImGui::Button("Copy"))
			copy_selection(false);

		ImGui::SameLine();
		if (ImGui::Button("Paste"))
			paste_selection(false);
		ImGui::SetItemTooltip("Paste at the start of the view; Ctrl+V pastes at the pointer.");

		ImGui::SameLine();
		if (ImGui::Button("Duplicate"))
			duplicate_selection();

		ImGui::SameLine();
		if (ImGui::Button("Delete"))
			delete_selection();

		ImGui::SameLine();
		if (ImGui::Button("Quantize"))
			quantize_selection();

		ImGui::SameLine();
		if (ImGui::Button("Glue"))
			glue_selection();
		ImGui::SetItemTooltip("Join overlapping or touching notes of one key and channel into one note (Ctrl+G); "
							  "the selection, or the whole active track.");

		ImGui::SameLine();
		ImGui::BeginDisabled(!document->has_selection());
		if (ImGui::Button("Deselect"))
			deselect();
		ImGui::EndDisabled();
		ImGui::SetItemTooltip("Clear the selection; also Esc, Ctrl+D, or a right-click on empty space.");

		ImGui::SameLine();
		if (ImGui::Button("Chopper"))
			open_tool(tool_kind::chopper);

		ImGui::SameLine();
		if (ImGui::Button("Flip"))
			open_tool(tool_kind::flip);

		ImGui::SameLine();
		if (ImGui::Button("Claw"))
			open_tool(tool_kind::claw);

		ImGui::SameLine();
		if (ImGui::Button("LFO"))
			open_tool(tool_kind::lfo);

		ImGui::EndDisabled();
	}

	// Which tracks have notes inside the visible time and key range. The scan
	// costs about one frame of drawing, so it runs only when the view, the
	// notes or the document changed.
	void refresh_tracks_in_view()
	{
		const tick start = document->get_view_start_tick(), duration = document->get_view_duration_ticks();
		const int low = document->get_view_key_low(), high = document->get_view_key_high();
		const auto generation = document->get_note_generation();
		if (tracks_in_view_document == document.get() && tracks_in_view_generation == generation &&
			tracks_in_view_start == start && tracks_in_view_duration == duration && tracks_in_view_low == low &&
			tracks_in_view_high == high)
			return;

		tracks_in_view_document = document.get();
		tracks_in_view_generation = generation;
		tracks_in_view_start = start;
		tracks_in_view_duration = duration;
		tracks_in_view_low = low;
		tracks_in_view_high = high;
		document->collect_tracks_in_range(tracks_in_view, start, start + duration, std::uint8_t(low), std::uint8_t(high));
	}

	bool track_in_view(std::uint16_t id) const
	{
		return id < tracks_in_view.size() && tracks_in_view[id];
	}

	void draw_tracks()
	{
		const auto active = document->get_active_track();
		refresh_tracks_in_view();
		std::size_t in_view = 0;
		for (const auto flag : tracks_in_view)
			in_view += flag ? 1 : 0;

		ImGui::TextUnformatted("TRACKS");
		ImGui::SameLine();
		ImGui::TextDisabled("%zu in view", in_view);
		help_tip("Tracks with notes inside the visible time and key range; their rows carry a dot.");
		ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowContentRegionMax().x - scaled(76.f)));
		ImGui::Checkbox("In view", &tracks_in_view_only);
		help_tip("List only tracks with notes in the current view, plus the active track.");
		ImGui::BeginChild("Track list", ImVec2(0, std::max(scaled(80.f), ImGui::GetContentRegionAvail().y * .38f)),
			ImGuiChildFlags_Borders);

		for (const auto& [id, info] : document->get_tracks())
		{
			const bool visible = track_in_view(id);
			if (tracks_in_view_only && !visible && id != active)
				continue;

			ImGui::PushID(int(id));
			// Room for the in-view dot ahead of the label.
			const auto text = "    " + document->get_track_label(id);
			const auto row = ImGui::GetCursorScreenPos();

			if (literal_selectable("##track", text, id == active))
			{
				finish_gesture(false);
				document->set_active_track(id, across_tracks);
			}
			if (visible && ImGui::IsItemVisible())
				ImGui::GetWindowDrawList()->AddCircleFilled(
					ImVec2(row.x + scaled(7.f), row.y + ImGui::GetTextLineHeight() * .5f), scaled(3.f),
					IM_COL32(120, 214, 255, 255));

			ImGui::PopID();
		}

		ImGui::EndChild();

		const auto current = document->get_active_track();
		const auto found = document->get_tracks().find(current);
		if (named_track != current || (found != document->get_tracks().end() && original_track_name != found->second.name))
		{
			named_track = current;
			original_track_name = found == document->get_tracks().end() ? std::string{} : found->second.name;
			track_name = original_track_name;
		}

		if (across_tracks)
		{
			ImGui::BeginDisabled(!document->has_selection());
			if (ImGui::Button("Move to this track"))
				document->move_selection_to_track(current);
			ImGui::EndDisabled();
			ImGui::SetItemTooltip("Assign the selected notes to this MIDI track, keeping channels and ticks.");
		}
		ImGui::BeginDisabled(bool(song));
		ImGui::SetNextItemWidth(-1);
		const bool entered = ImGui::InputText("##Track name", &track_name, ImGuiInputTextFlags_EnterReturnsTrue);
		if ((entered || ImGui::IsItemDeactivatedAfterEdit()) && original_track_name != track_name)
			document->set_track_name(current, track_name);

		help_tip("Track name; press Enter or leave the field to save the name into the MIDI.");
		ImGui::EndDisabled();

		ImGui::TextUnformatted("DRAW CHANNEL");
		if (ImGui::Selectable("Follow track", draw_channel < 0))
			draw_channel = -1;

		for (int ch = 0; ch < 16; ++ch)
		{
			ImGui::PushID(ch);
			ImGui::PushStyleColor(ImGuiCol_Button, note_color(active, ch, false));

			const auto label = std::to_string(ch + 1);
			if (ImGui::Button(label.c_str(), ImVec2(scaled(34.f), 0)))
				draw_channel = ch;

			if (channel() == ch)
			{
				const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
				ImGui::GetWindowDrawList()->AddRect(a, b, IM_COL32_WHITE, 2.f, 0, 2.f);
			}

			ImGui::PopStyleColor();
			ImGui::PopID();

			if (ch % 4 != 3)
				ImGui::SameLine();
		}
		if (ImGui::Button("Select channel"))
			document->select_channel(std::uint8_t(channel()), active);
		if (ImGui::Button("Assign to selection"))
			document->change_channel_selected(std::uint8_t(channel()));

		ImGui::SetNextItemWidth(-1);
		ImGui::SliderInt("##Velocity", &draw_velocity, 1, midi_value_max, "Velocity: %d");
		if (ImGui::Button("Set selected velocity"))
			document->change_velocity_selected(std::uint8_t(draw_velocity));

		ImGui::SetNextItemWidth(-1);
		ImGui::SliderFloat("##Scale", &scale_percent, 12.5f, 800.f, "Time scale: %.1f%%", ImGuiSliderFlags_Logarithmic);
		if (ImGui::Button("Scale selection"))
		{
			tick begin, end;
			std::uint8_t low, high;
			if (document->get_selection_bounds(begin, end, low, high))
				document->stretch_selected_notes(scale_percent / 100., begin);
		}

		ImGui::BeginDisabled(across_tracks);
		if (ImGui::Checkbox("Ghost tracks", &ghosts) && !ghosts)
			keep_active_track_selection();
		ImGui::EndDisabled();
		ImGui::Checkbox("Controller lane", &show_lane);
	}

	void paint_velocity(tick first, tick last, double first_value, double last_value)
	{
		const auto begin = std::min(first, last), end = std::max(first, last);
		const bool selected_only = document->has_selection();
		const tick view_start = document->get_view_start_tick();

		for (const auto& value :
			document->get_notes_in_range(begin, end + 1, 0, 127, document->get_active_track()))
		{
			// A note held from before the view is painted where its stem is drawn: at the left edge.
			const tick position = std::max(value.start_tick, view_start);
			if (position < begin || position > end || (selected_only && !document->is_note_selected(value.id)))
				continue;

			const double fraction =
				first == last ? 1. : (double(position) - double(first)) / (double(last) - double(first));
			const auto next = std::uint8_t(
				std::clamp<long>(std::lround(first_value + (last_value - first_value) * fraction), 1, midi_value_max));

			auto found = velocities.find(value.id);

			if (found == velocities.end())
				velocities.emplace(value.id, velocity_entry{value, value.velocity, next});
			else
				found->second.new_velocity = next;
		}
	}

	struct canvas_view
	{
		// Lane height is the user's dragged size, so its limits stay unscaled.
		static constexpr float minimum_lane_height = 40.f;
		static constexpr float maximum_lane_fraction = .55f;
		const float keyboard_width = scaled(47.f);
		const float ruler_height = scaled(24.f);
		const float divider_height = scaled(6.f);

		ImVec2 origin = ImGui::GetCursorScreenPos();
		ImVec2 size = {std::max(100.f, ImGui::GetContentRegionAvail().x),
			std::max(150.f, ImGui::GetContentRegionAvail().y - scaled(34.f))};
		ImVec2 roll_min, roll_max, lane_min, lane_maximum;
		tick start, duration;
		int low, high, keys;
		float key_height, width;
		bool tempo_lane;
		double tempo_low, tempo_high, maximum_value;
		double x_scale = 0., tick_scale = 0.;

		explicit canvas_view(impl& panel)
			: start(panel.document->get_view_start_tick()), duration(panel.document->get_view_duration_ticks()),
			  low(panel.document->get_view_key_low()), high(panel.document->get_view_key_high()), keys(high - low + 1),
			  tempo_lane(panel.lane == lane_kind::tempo), tempo_low(panel.tempo_low), tempo_high(panel.tempo_high),
			  maximum_value(panel.lane_max())
		{
			panel.lane_height = std::clamp(
				panel.lane_height, minimum_lane_height, std::max(minimum_lane_height, size.y * maximum_lane_fraction));
			const float lane_size = panel.show_lane ? panel.lane_height : 0.f;
			roll_min = {origin.x + keyboard_width, origin.y + ruler_height};
			roll_max = {origin.x + size.x, origin.y + size.y - lane_size - (panel.show_lane ? divider_height : 0.f)};
			lane_min = {roll_min.x, roll_max.y + divider_height};
			lane_maximum = {origin.x + size.x, origin.y + size.y};
			key_height = (roll_max.y - roll_min.y) / float(keys);
			width = roll_max.x - roll_min.x;
			x_scale = duration ? double(width) / double(duration) : 0.;
			tick_scale = width > 0.f ? double(duration) / double(width) : 0.;
		}

		float x_at(double position) const
		{
			return roll_min.x + float((position - double(start)) * x_scale);
		}
		float y_at(int key) const { return roll_min.y + float(high - key) * key_height; }
		tick tick_at(float x) const
		{
			return tick(std::max(0., double(start) + double(x - roll_min.x) * tick_scale));
		}
		int key_at(float y) const
		{
			return std::clamp(high - int(std::floor((y - roll_min.y) / key_height)), 0, midi_key_max);
		}
		double value_at(float y) const
		{
			const double fraction = std::clamp(double(lane_maximum.y - y) / (lane_maximum.y - lane_min.y), 0., 1.);
			if (tempo_lane)
				return std::exp(std::log(tempo_low) + fraction * std::log(tempo_high / tempo_low));
			return fraction * maximum_value;
		}
		float lane_y(double value) const
		{
			const double normalized = tempo_lane
				? (std::log(std::max(.001, value)) - std::log(tempo_low)) / std::log(tempo_high / tempo_low)
				: value / maximum_value;
			return lane_maximum.y - float(std::clamp(normalized, 0., 1.)) * (lane_maximum.y - lane_min.y);
		}
	};

	std::pair<int, int> segment_key_range(const canvas_view& view, ImVec2 first, ImVec2 last) const
	{
		const float bottom = std::nextafter(view.roll_max.y, view.roll_min.y);
		const auto key_at = [&](float y)
		{
			return view.key_at(std::clamp(y, view.roll_min.y, bottom));
		};
		const int first_key = key_at(first.y), last_key = key_at(last.y);
		const int padding = std::max(1, int(std::ceil(2.f / view.key_height)));
		return {std::max(view.low, std::min(first_key, last_key) - padding),
			std::min(view.high, std::max(first_key, last_key) + padding)};
	}

	std::pair<tick, tick> segment_tick_range(const canvas_view& view, ImVec2 first, ImVec2 last) const
	{
		const tick first_tick = view.tick_at(std::min(first.x, last.x));
		const tick last_tick = view.tick_at(std::max(first.x, last.x));
		const tick padding = std::max<tick>(1,
			tick(std::ceil(double(view.duration) * 2. / double(view.width))));
		const tick begin = first_tick > padding ? first_tick - padding : 0;
		const tick remaining = std::numeric_limits<tick>::max() - last_tick;
		const tick requested_padding = padding == std::numeric_limits<tick>::max() ? padding : padding + 1;
		const tick end_padding = std::min(remaining, requested_padding);
		return {begin, last_tick + end_padding};
	}

	// The topmost note painted under the pointer on one track or, with
	// all_tracks, any. Judged like the renderer rather than at one tick: at the
	// pixel's centre and with the two-pixel minimum note width, so the pick is
	// what is on screen when a pixel spans several ticks.
	bool note_under_pointer(const canvas_view& view, ImVec2 mouse, std::uint16_t track_filter, note& out) const
	{
		const float x = std::floor(mouse.x) + .5f;
		// The earliest start whose minimum width still reaches the pointer.
		const double two_pixels_back =
			double(view.start) + double(x - 2.f - view.roll_min.x) / view.width * double(view.duration);
		const tick earliest_start = two_pixels_back < 0. ? 0 : tick(two_pixels_back) + 1;
		return document->find_note_covering(
			view.tick_at(x), earliest_start, std::uint8_t(view.key_at(mouse.y)), out, track_filter);
	}

	void collect_erased_notes(const canvas_view& view, ImVec2 first, ImVec2 last)
	{
		if (!clip_segment_to_rect(first, last, view.roll_min, view.roll_max))
			return;

		const auto [begin, end] = segment_tick_range(view, first, last);
		const auto [low, high] = segment_key_range(view, first, last);
		const auto active_track = document->get_active_track();
		for (const auto& value : document->get_notes_in_range(
			begin, end, std::uint8_t(low), std::uint8_t(high), active_track))
		{
			const float x0 = view.x_at(double(value.start_tick));
			const float x1 = std::max(x0 + 2.f, view.x_at(double(value.end_tick)));
			// The whole key row counts, as for a click: the drawn note is inset by
			// half a pixel, a large share of a row in the full-keyboard view.
			const float y0 = view.y_at(value.key);
			const float y1 = y0 + std::max(2.f, view.key_height);
			if (segment_intersects_rect(first, last, ImVec2(x0, y0), ImVec2(x1, y1)))
				erased_notes.insert(value.id);
		}
	}

	std::vector<std::pair<midi_editor::note_id_type, tick>> find_split_cuts(
		const canvas_view& view, ImVec2 first, ImVec2 last) const
	{
		std::vector<std::pair<midi_editor::note_id_type, tick>> result;
		if (!clip_segment_to_rect(first, last, view.roll_min, view.roll_max) ||
			std::abs(last.y - first.y) < .5f)
			return result;

		const auto [begin, end] = segment_tick_range(view, first, last);
		const auto [low, high] = segment_key_range(view, first, last);
		const double delta_y = double(last.y - first.y);
		const auto active_track = document->get_active_track();
		for (const auto& value : document->get_notes_in_range(
			begin, end, std::uint8_t(low), std::uint8_t(high), active_track))
		{
			const double center_y = double(view.y_at(value.key) + view.key_height * .5f);
			const double ratio = (center_y - double(first.y)) / delta_y;
			if (ratio < 0. || ratio > 1.)
				continue;

			const double x = double(first.x) + double(last.x - first.x) * ratio;
			const double position = double(view.start) +
				(x - double(view.roll_min.x)) / double(view.width) * double(view.duration);
			if (!std::isfinite(position) || position < 0. ||
				position > double(std::numeric_limits<tick>::max()))
				continue;

			const auto cut = tick(std::llround(position));
			if (cut > value.start_tick && cut < value.end_tick)
				result.emplace_back(value.id, cut);
		}

		return result;
	}

	// Clock labels at round time steps, following the tempo map. The beat grid
	// below stays in ticks, so bar lines and time marks drift apart under
	// tempo changes exactly as they do in the music.
	void draw_time_ruler(const canvas_view& view)
	{
		auto* draw = ImGui::GetWindowDrawList();
		const double begin_seconds = document->get_seconds_at_tick(view.start);
		const double end_seconds = document->get_seconds_at_tick(view.start + view.duration);
		if (!(end_seconds > begin_seconds) || !std::isfinite(begin_seconds) || !std::isfinite(end_seconds))
			return;

		const double step = time_ruler_step((end_seconds - begin_seconds) / double(view.width), scaled(84.f));
		const float tick_top = view.roll_min.y - scaled(6.f);
		for (double seconds = std::floor(begin_seconds / step) * step; seconds <= end_seconds; seconds += step)
		{
			if (seconds < begin_seconds - step * .5)
				continue;
			const float x = view.x_at(double(document->get_tick_at_seconds(seconds)));
			if (x < view.roll_min.x || x > view.roll_max.x)
				continue;

			draw->AddLine(ImVec2(x, tick_top), ImVec2(x, view.roll_min.y), IM_COL32(155, 188, 211, 255));
			draw->AddText(ImVec2(x + 3, view.origin.y + 3), IM_COL32(155, 188, 211, 255), clock_label(seconds).c_str());
		}
	}

	// Bar.beat, clock time and tick at a position, for tooltips and the footer.
	std::string describe_position(tick position) const
	{
		const tick beat = std::max<tick>(1, document->get_ppqn());
		return "bar " + std::to_string(position / beat / 4 + 1) + "." + std::to_string(position / beat % 4 + 1) +
			" | " + clock_label(document->get_seconds_at_tick(position)) + " | tick " + std::to_string(position);
	}

	void draw_ruler_tooltip(const canvas_view& view, bool hovered)
	{
		const auto mouse = ImGui::GetIO().MousePos;
		if (!hovered || gesture != gesture_kind::none ||
			!contains(mouse, ImVec2(view.roll_min.x, view.origin.y), ImVec2(view.roll_max.x, view.roll_min.y)))
			return;
		ImGui::SetTooltip("%s", describe_position(view.tick_at(mouse.x)).c_str());
	}

	void draw_piano_roll(const canvas_view& view)
	{
		auto* draw = ImGui::GetWindowDrawList();
		for (int key = view.low; key <= view.high; ++key)
		{
			const float y = view.y_at(key);
			const int semitone = key % 12;
			const bool black = semitone == 1 || semitone == 3 || semitone == 6 || semitone == 8 || semitone == 10;

			draw->AddRectFilled(ImVec2(view.origin.x, y), ImVec2(view.roll_min.x, y + view.key_height),
				audition_key == key ? IM_COL32(69, 151, 217, 255)
					: black		 ? IM_COL32(23, 41, 57, 255)
									: IM_COL32(146, 166, 183, 255));

			draw->AddRectFilled(ImVec2(view.roll_min.x, y), ImVec2(view.roll_max.x, y + view.key_height),
				black ? IM_COL32(9, 24, 36, 255) : IM_COL32(14, 31, 45, 255));

			draw->AddLine(ImVec2(view.origin.x, y), ImVec2(view.roll_max.x, y), IM_COL32(46, 68, 85, 90));

			if (semitone == 0 && view.key_height >= 8)
			{
				const auto label = "C" + std::to_string(key / 12 - 1);
				draw->AddText(ImVec2(view.origin.x + 4, y), IM_COL32(20, 36, 47, 255), label.c_str());
			}
		}

		tick grid = snap_ticks();
		while (double(grid) / double(view.duration) * view.width < scaled(14.f))
			grid *= 2;

		const tick beat = std::max<tick>(1, document->get_ppqn());
		for (tick position = (view.start / grid) * grid; position <= view.start + view.duration; position += grid)
		{
			const float x = view.x_at(double(position));
			if (x < view.roll_min.x)
				continue;

			const bool bar = position % (beat * 4) == 0;
			draw->AddLine(ImVec2(x, view.roll_min.y), ImVec2(x, view.roll_max.y),
				bar ? IM_COL32(92, 139, 174, 170) : IM_COL32(57, 83, 104, 100));

			if (!time_ruler &&
				(bar || (grid >= beat && view.width * double(grid) / double(view.duration) > scaled(50.f))))
			{
				const auto label =
					std::to_string(position / beat / 4 + 1) + "." + std::to_string(position / beat % 4 + 1);
				draw->AddText(ImVec2(x + 3, view.origin.y + 3), IM_COL32(155, 188, 211, 255), label.c_str());
			}

			if (position > std::numeric_limits<tick>::max() - grid)
				break;
		}

		if (time_ruler)
			draw_time_ruler(view);

		draw->PushClipRect(view.roll_min, view.roll_max, true);

		auto render_note =
			[&](const note& value, bool selected, bool ghost, bool preview,
				double first = -1., double last = -1., int pitch = -1)
		{
			const float x0 = view.x_at(first >= 0 ? first : double(value.start_tick));
			const float x1 = std::max(x0 + 2.f, view.x_at(last >= 0 ? last : double(value.end_tick)));
			const float y0 = view.y_at(pitch >= 0 ? pitch : value.key);
			const ImVec2 a(x0, y0 + .5f), b(x1, y0 + std::max(2.f, view.key_height - .5f));
			const auto color =
				note_color(value.track_index, value.channel, preview || selected, ghost);
			draw->AddRectFilled(a, b, color, 1.f);
			if (view.key_height >= 5 && x1 - x0 >= 5)
				draw->AddRect(a, b, preview ? IM_COL32_WHITE : IM_COL32(5, 17, 28, 155), 1.f);
		};

		// Dense views collapse notes that land on the same pixel rectangle: on a
		// large score hundreds of notes overlap every pixel, and drawing each one
		// as a rounded path only burns CPU and vertex memory for invisible overdraw.
		const bool dense_view = display_notes.size() >= 16384;
		auto same_batch_geometry = [&]()
		{
			return batch_roll_min.x == view.roll_min.x && batch_roll_min.y == view.roll_min.y &&
				batch_roll_max.x == view.roll_max.x && batch_roll_max.y == view.roll_max.y &&
				batch_low == view.low && batch_high == view.high;
		};
		auto store_batch_geometry = [&]()
		{
			if (batch_roll_min.x != view.roll_min.x || batch_roll_min.y != view.roll_min.y ||
				batch_roll_max.x != view.roll_max.x || batch_roll_max.y != view.roll_max.y ||
				batch_low != view.low || batch_high != view.high)
			{
				note_batch_valid = false;
				ghost_batch_valid = false;
			}
			batch_roll_min = view.roll_min;
			batch_roll_max = view.roll_max;
			batch_low = view.low;
			batch_high = view.high;
		};
		if (ghosts)
		{
			if (dense_view)
			{
				if (!ghost_batch_valid || !same_batch_geometry())
				{
					const auto active = document->get_active_track();
					std::array<int, midi_key_count> row_y0, row_y1;
					for (int key = view.low; key <= view.high; ++key)
					{
						const float y = view.y_at(key);
						row_y0[key] = int(std::floor(y + .5f));
						row_y1[key] = std::max(row_y0[key] + 2,
							int(std::ceil(y + std::max(2.f, view.key_height - .5f))));
					}
					const bool dedup_rows = view.key_height >= 1.f;
					std::array<int, midi_key_count> last_x0, last_x1, last_slot;
					last_slot.fill(-1);
					ghost_batch.clear();
					const double x_scale = view.x_scale;
					const double view_start = double(view.start);
					const float roll_left = view.roll_min.x - 2.f, roll_right = view.roll_max.x + 2.f;
					const bool bordered = view.key_height >= 5;
					const ImU32 border_color = IM_COL32(5, 17, 28, 155);
					for (const auto& [value, selected] : display_notes)
					{
						if (value.track_index == active || value.key < view.low || value.key > view.high)
							continue;

						const float raw_x0 = view.roll_min.x + float((double(value.start_tick) - view_start) * x_scale);
						const float raw_x1 = std::max(
							raw_x0 + 2.f, view.roll_min.x + float((double(value.end_tick) - view_start) * x_scale));
						const float left = std::clamp(raw_x0, roll_left, roll_right);
						const float right = std::clamp(raw_x1, roll_left, roll_right);
						const int x0 = int(std::floor(left));
						const int x1 = std::max(x0 + 2, int(std::ceil(right)));
						const int key = value.key;
						const ImU32 border = bordered && raw_x1 - raw_x0 >= 5.f ? border_color : 0;
						if (dedup_rows && last_slot[key] >= 0 && last_x0[key] == x0 && last_x1[key] == x1)
						{
							auto& slot = ghost_batch[std::size_t(last_slot[key])];
							if (selected)
								slot.color = note_color(value.track_index, value.channel, true);
							++slot.repeats;
							slot.border = border;
							continue;
						}
						last_x0[key] = x0;
						last_x1[key] = x1;
						last_slot[key] = int(ghost_batch.size());
						ghost_batch.push_back({x0, row_y0[key], x1, row_y1[key],
							note_color(value.track_index, value.channel, selected, true), border, 1});
					}
					for (auto& quad : ghost_batch)
					{
						if (quad.repeats <= 1)
							continue;
						const auto compound = [](double base, std::uint32_t repeats)
						{
							return std::uint32_t(std::lround(
								255. * (1. - std::pow(1. - base, double(repeats)))));
						};
						if (quad.color == IM_COL32(117, 136, 151, 110))
							quad.color = IM_COL32(117, 136, 151, compound(110. / 255., quad.repeats));
						if (quad.border)
							quad.border = IM_COL32(5, 17, 28, compound(155. / 255., quad.repeats));
					}
					store_batch_geometry();
					ghost_batch_valid = true;
				}
				for (const auto& quad : ghost_batch)
				{
					const ImVec2 a(float(quad.x0), float(quad.y0));
					const ImVec2 b(float(quad.x1), float(quad.y1));
					draw->AddRectFilled(a, b, quad.color);
					if (quad.border)
						draw->AddRect(a, b, quad.border);
				}
			}
			else
			{
				for (const auto& [value, selected] : display_notes)
				{
					if (value.track_index == document->get_active_track() || value.key < view.low || value.key > view.high)
						continue;

					render_note(value, selected, true, false);
				}
			}
		}
		if (dense_view)
		{
			const bool same_geometry = same_batch_geometry();
			const bool cacheable = gesture != gesture_kind::erase;
			if (!cacheable || !note_batch_valid || !same_geometry)
			{
				const auto active = document->get_active_track();
				std::array<ImU32, 32> active_colors{};
				for (int channel = 0; channel < 16; ++channel)
				{
					active_colors[channel] = note_color(active, channel, false);
					active_colors[16 + channel] = note_color(active, channel, true);
				}
				std::array<int, midi_key_count> row_y0, row_y1;
				for (int key = view.low; key <= view.high; ++key)
				{
					const float y = view.y_at(key);
					row_y0[key] = int(std::floor(y + .5f));
					row_y1[key] = std::max(row_y0[key] + 2,
						int(std::ceil(y + std::max(2.f, view.key_height - .5f))));
				}
				const bool dedup_rows = view.key_height >= 1.f;
				std::array<int, midi_key_count> last_x0, last_x1, last_slot;
				last_slot.fill(-1);
				note_batch.clear();
				const double x_scale = view.x_scale;
				const double view_start = double(view.start);
				const float roll_left = view.roll_min.x - 2.f, roll_right = view.roll_max.x + 2.f;
				const bool bordered = view.key_height >= 5;
				const ImU32 border_color = IM_COL32(5, 17, 28, 155);
				for (const auto& [value, selected] : display_notes)
				{
					if (value.track_index != active || value.key < view.low || value.key > view.high)
						continue;
					if (gesture == gesture_kind::erase && erased_notes.contains(value.id))
						continue;

					const float raw_x0 = view.roll_min.x + float((double(value.start_tick) - view_start) * x_scale);
					const float raw_x1 =
						std::max(raw_x0 + 2.f, view.roll_min.x + float((double(value.end_tick) - view_start) * x_scale));
					const float left = std::clamp(raw_x0, roll_left, roll_right);
					const float right = std::clamp(raw_x1, roll_left, roll_right);
					const int x0 = int(std::floor(left));
					const int x1 = std::max(x0 + 2, int(std::ceil(right)));
					const int key = value.key;
					const ImU32 color = active_colors[(selected ? 16 : 0) + value.channel];
					const ImU32 border = bordered && raw_x1 - raw_x0 >= 5.f ? border_color : 0;
					if (dedup_rows && last_slot[key] >= 0 && last_x0[key] == x0 && last_x1[key] == x1)
					{
						auto& slot = note_batch[std::size_t(last_slot[key])];
						slot.color = color;
						slot.border = border;
						continue;
					}
					last_x0[key] = x0;
					last_x1[key] = x1;
					last_slot[key] = int(note_batch.size());
					note_batch.push_back({x0, row_y0[key], x1, row_y1[key], color, border, 1});
				}
				if (cacheable)
				{
					store_batch_geometry();
					note_batch_valid = true;
				}
			}
			for (const auto& quad : note_batch)
			{
				const ImVec2 a(float(quad.x0), float(quad.y0));
				const ImVec2 b(float(quad.x1), float(quad.y1));
				draw->AddRectFilled(a, b, quad.color);
				if (quad.border)
					draw->AddRect(a, b, quad.border);
			}
		}
		else
		{
			for (const auto& [value, selected] : display_notes)
			{
				if (value.track_index != document->get_active_track() || value.key < view.low || value.key > view.high)
					continue;
				if (gesture == gesture_kind::erase && erased_notes.contains(value.id))
					continue;

				render_note(value, selected, false, false);
			}
		}

		if (gesture == gesture_kind::move || gesture == gesture_kind::resize || gesture == gesture_kind::stretch)
		{
			if (gesture_notes.size() >= 1024)
			{
				std::array<int, midi_key_count> row_y0, row_y1;
				for (int key = view.low; key <= view.high; ++key)
				{
					const float y = view.y_at(key);
					row_y0[key] = int(std::floor(y + .5f));
					row_y1[key] = std::max(row_y0[key] + 2,
						int(std::ceil(y + std::max(2.f, view.key_height - .5f))));
				}
				std::array<int, midi_key_count> last_x0, last_x1, last_slot;
				last_slot.fill(-1);
				preview_batch.clear();
				const double x_scale = view.x_scale;
				const double view_start = double(view.start);
				const float roll_left = view.roll_min.x - 2.f, roll_right = view.roll_max.x + 2.f;
				const bool dedup_rows = view.key_height >= 1.f;
				const bool bordered = view.key_height >= 5;
				const ImU32 preview_color = note_color(0, 0, true);
				for (const auto& value : gesture_notes)
				{
					double first = static_cast<double>(value.start_tick);
					double last = static_cast<double>(value.end_tick);
					int pitch = value.key;
					if (gesture == gesture_kind::move)
					{
						first += static_cast<double>(delta_tick);
						last += static_cast<double>(delta_tick);
						pitch += delta_key;
					}
					else if (gesture == gesture_kind::resize)
						last = std::max(first + 1., last + static_cast<double>(delta_tick));
					else
					{
						first = static_cast<double>(stretch_begin) +
							(first - static_cast<double>(stretch_begin)) * stretch_factor;
						last = static_cast<double>(stretch_begin) +
							(last - static_cast<double>(stretch_begin)) * stretch_factor;
					}
					pitch = std::clamp(pitch, 0, midi_key_max);
					if (pitch < view.low || pitch > view.high)
						continue;
					const float raw_x0 = view.roll_min.x + float((first - view_start) * x_scale);
					const float raw_x1 = std::max(raw_x0 + 2.f, view.roll_min.x + float((last - view_start) * x_scale));
					const float left = std::clamp(raw_x0, roll_left, roll_right);
					const float right = std::clamp(raw_x1, roll_left, roll_right);
					const int x0 = int(std::floor(left));
					const int x1 = std::max(x0 + 2, int(std::ceil(right)));
					const ImU32 border = bordered && raw_x1 - raw_x0 >= 5.f ? IM_COL32_WHITE : 0;
					if (dedup_rows && last_slot[pitch] >= 0 && last_x0[pitch] == x0 && last_x1[pitch] == x1)
					{
						preview_batch[std::size_t(last_slot[pitch])].border = border;
						continue;
					}
					last_x0[pitch] = x0;
					last_x1[pitch] = x1;
					last_slot[pitch] = int(preview_batch.size());
					preview_batch.push_back(
						{x0, row_y0[pitch], x1, row_y1[pitch], preview_color, border, 1});
				}
				for (const auto& quad : preview_batch)
				{
					const ImVec2 a(float(quad.x0), float(quad.y0));
					const ImVec2 b(float(quad.x1), float(quad.y1));
					draw->AddRectFilled(a, b, quad.color);
					if (quad.border)
						draw->AddRect(a, b, quad.border);
				}
			}
			else
			{
				for (const auto& value : gesture_notes)
				{
					auto first = static_cast<double>(value.start_tick);
					auto last = static_cast<double>(value.end_tick);
					int pitch = value.key;

					if (gesture == gesture_kind::move)
					{
						first += static_cast<double>(delta_tick);
						last += static_cast<double>(delta_tick);
						pitch += delta_key;
					}
					else if (gesture == gesture_kind::resize)
					{
						last = std::max(first + 1., last + static_cast<double>(delta_tick));
					}
					else
					{
						first = static_cast<double>(stretch_begin) +
							(first - static_cast<double>(stretch_begin)) * stretch_factor;
						last = static_cast<double>(stretch_begin) +
							(last - static_cast<double>(stretch_begin)) * stretch_factor;
					}

					render_note(value, false, false, true, first, last, std::clamp(pitch, 0, midi_key_max));
				}
			}
		}
		else if (gesture == gesture_kind::draw)
		{
			note value(anchor_tick, draw_end(), std::uint8_t(current_key), std::uint8_t(draw_velocity),
				std::uint8_t(channel()), document->get_active_track());

			render_note(value, false, false, true);
		}
		else if (gesture == gesture_kind::select)
		{
			const ImVec2 a(
				view.x_at(double(std::min(anchor_tick, current_tick))), view.y_at(std::max(anchor_key, current_key)));
			const ImVec2 b(view.x_at(double(std::max(anchor_tick, current_tick))),
				view.y_at(std::min(anchor_key, current_key)) + view.key_height);

			draw->AddRectFilled(a, b, IM_COL32(70, 169, 230, 55));
			draw->AddRect(a, b, IM_COL32(119, 207, 255, 255));
		}
		else if (gesture == gesture_kind::split)
		{
			auto first = anchor_mouse, last = current_mouse;
			if (clip_segment_to_rect(first, last, view.roll_min, view.roll_max))
			{
				draw->AddLine(first, last, IM_COL32(255, 104, 111, 255), 2.f);
				draw->AddCircleFilled(first, 3.f, IM_COL32(255, 211, 112, 255));
				draw->AddCircleFilled(last, 3.f, IM_COL32(255, 211, 112, 255));
			}
		}
		else if (gesture == gesture_kind::scrub)
		{
			const float x = view.x_at(double(current_tick));
			draw->AddLine(ImVec2(x, view.roll_min.y), ImVec2(x, view.roll_max.y), IM_COL32(116, 255, 176, 255), 2.f);
			for (const auto& value : scrub_held)
			{
				const float y0 = view.y_at(value.key);
				draw->AddRect(ImVec2(view.x_at(double(value.start_tick)), y0 + .5f),
					ImVec2(std::max(view.x_at(double(value.start_tick)) + 2.f, view.x_at(double(value.end_tick))),
						y0 + std::max(2.f, view.key_height - .5f)),
					IM_COL32(116, 255, 176, 255), 1.f, 0, 2.f);
			}
		}
		if (transport.busy && active_playback_source && playback.current_source() == active_playback_source)
		{
			const float x =
				view.x_at(double(document->get_tick_at_seconds(double(transport.position_us) / 1000000.)));
			draw->AddLine(ImVec2(x, view.roll_min.y), ImVec2(x, view.roll_max.y), IM_COL32(255, 200, 92, 255), 2.f);
		}

		draw->PopClipRect();
	}

	void draw_controller_lane(const canvas_view& view)
	{
		auto* draw = ImGui::GetWindowDrawList();

		draw->AddRectFilled(ImVec2(view.origin.x, view.roll_max.y),
			ImVec2(view.origin.x + view.size.x, view.lane_min.y), IM_COL32(44, 72, 94, 255));
		draw->AddRectFilled(ImVec2(view.origin.x, view.lane_min.y), view.lane_maximum, IM_COL32(7, 23, 36, 255));
		const char* labels[] = {"Vel", "Bend", "Pan", "Vol", "BPM"};

		draw->AddText(ImVec2(view.origin.x + 3, view.lane_min.y + 4), IM_COL32(144, 188, 219, 255),
			labels[static_cast<int>(lane)]);
		if (lane != lane_kind::velocity && lane != lane_kind::tempo)
		{
			// Channel controllers edit the draw channel; name it under the lane label.
			const auto channel_label = "Ch " + std::to_string(channel() + 1);
			draw->AddText(ImVec2(view.origin.x + 3, view.lane_min.y + 4 + ImGui::GetTextLineHeight()),
				IM_COL32(144, 188, 219, 255), channel_label.c_str());
		}
		draw->PushClipRect(view.lane_min, view.lane_maximum, true);

		if (lane == lane_kind::velocity)
		{
			const auto active = document->get_active_track();
			const std::size_t columns = std::size_t(std::max(1.f, std::ceil(view.width))) + 2;
			bool dense = display_notes.size() > std::max<std::size_t>(1024, columns * 2);
			if (dense && ghosts)
			{
				std::size_t active_count = 0;
				for (const auto& [value, selected] : display_notes)
					active_count += value.track_index == active ? 1 : 0;
				dense = active_count > columns * 2;
			}
			if (dense)
			{
				// One stem per pixel column: beyond a couple of notes per column
				// every further stem is overdrawn by the same few pixels.
				const bool same_geometry = batch_lane_min.x == view.lane_min.x &&
					batch_lane_min.y == view.lane_min.y && batch_lane_max.x == view.lane_maximum.x &&
					batch_lane_max.y == view.lane_maximum.y;
				const bool cacheable = velocities.empty();
				if (!cacheable || !velocity_columns_valid || !same_geometry)
				{
					std::array<ImU32, 32> active_colors{};
					for (int channel = 0; channel < 16; ++channel)
					{
						active_colors[channel] = note_color(active, channel, false);
						active_colors[16 + channel] = note_color(active, channel, true);
					}
					if (velocity_columns.size() != columns)
						velocity_columns.resize(columns);
					for (auto& column : velocity_columns)
						column = {};
					const bool adjusting = !velocities.empty();
					const double x_scale = view.x_scale;
					const double view_start = double(view.start);
					const float lane_left = view.lane_min.x;
					const float lane_span = view.lane_maximum.y - view.lane_min.y;
					const float y_scale = view.maximum_value > 0. ? float(lane_span / view.maximum_value) : 0.f;
					for (const auto& [value, selected] : display_notes)
					{
						if (value.track_index != active)
							continue;

						const bool held = value.start_tick < view.start;
						const float x = held
							? view.lane_min.x + 1.f
							: view.roll_min.x + float((double(value.start_tick) - view_start) * x_scale);
						double velocity = value.velocity;
						if (adjusting)
						{
							if (const auto pending = velocities.find(value.id); pending != velocities.end())
								velocity = pending->second.new_velocity;
						}
						const float y = view.lane_maximum.y - float(velocity) * y_scale;
						const int slot = std::clamp(int(std::floor(x - lane_left)), 0, int(columns) - 1);
						auto& column = velocity_columns[std::size_t(slot)];
						if (!column.used || (selected && !column.selected) ||
							(selected == column.selected && y < column.y))
						{
							column.used = true;
							column.selected = selected;
							column.y = y;
							column.color = active_colors[(selected ? 16 : 0) + value.channel];
						}
						if (held)
							column.held = true;
					}
					if (cacheable)
					{
						batch_lane_min = view.lane_min;
						batch_lane_max = view.lane_maximum;
						velocity_columns_valid = true;
					}
				}
				for (std::size_t slot = 0; slot < columns; ++slot)
				{
					const auto& column = velocity_columns[slot];
					if (!column.used)
						continue;
					const float x = view.lane_min.x + float(slot);
					draw->AddLine(ImVec2(x, view.lane_maximum.y), ImVec2(x, column.y), column.color, 2.f);
					if (column.held)
						draw->AddLine(ImVec2(x, column.y), ImVec2(x + scaled(velocity_brush_radius), column.y),
							column.color, 2.f);
					else
						draw->AddCircleFilled(ImVec2(x, column.y), 3.f, column.color);
				}
			}
			else
			{
				for (const auto& [value, selected] : display_notes)
				{
					if (value.track_index != active)
						continue;

					const auto pending_velocity = velocities.find(value.id);

					// A note held from before the view keeps its stem at the left edge,
					// capped by a flag as wide as the brush instead of a dot.
					const bool held = value.start_tick < view.start;
					const float x = held ? view.lane_min.x + 1.f : view.x_at(double(value.start_tick)),
						y = view.lane_y(pending_velocity == velocities.end()
							? value.velocity
							: pending_velocity->second.new_velocity);

					const auto color = note_color(value.track_index, value.channel, selected);

					draw->AddLine(ImVec2(x, view.lane_maximum.y), ImVec2(x, y), color, 2.f);
					if (held)
						draw->AddLine(ImVec2(x, y), ImVec2(x + scaled(velocity_brush_radius), y), color, 2.f);
					else
						draw->AddCircleFilled(ImVec2(x, y), 3.f, color);
				}
			}
		}
		else
		{
			std::vector<std::pair<tick, double>> points;

			if (lane == lane_kind::tempo)
				points = document->get_tempo_points(view.start, view.start + view.duration);
			else
			{
				auto control_points = document->get_channel_control_points(document->get_active_track(),
					std::uint8_t(channel()), control_lane(), view.start, view.start + view.duration);

				for (const auto& value : control_points)
					points.emplace_back(value.tick, value.value);
			}

			// The value set before the view still applies: its line enters at the
			// left edge, without the dot of a point that is on screen.
			const auto held = lane_point_before(view.start);

			ImVec2 previous{};
			bool first = true;
			if (held)
			{
				previous = ImVec2(view.lane_min.x, view.lane_y(held->second));
				first = false;
			}
			for (const auto& [position, value] : points)
			{
				const ImVec2 point(view.x_at(double(position)), view.lane_y(value));
				if (!first)
				{
					draw->AddLine(previous, ImVec2(point.x, previous.y), IM_COL32(70, 174, 229, 255), 2.f);
					draw->AddLine(ImVec2(point.x, previous.y), point, IM_COL32(70, 174, 229, 255));
				}

				draw->AddCircleFilled(point, 3.f, IM_COL32(135, 214, 255, 255));
				previous = point;
				first = false;
			}

			if (!first)
				draw->AddLine(previous, ImVec2(view.lane_maximum.x, previous.y), IM_COL32(70, 174, 229, 255), 2.f);

			for (const auto& [position, value] : control_values)
			{
				draw->AddCircleFilled(
					ImVec2(view.x_at(double(position)), view.lane_y(value)), 3.f, IM_COL32(255, 210, 110, 255));
			}
		}

		if (line_gesture && (gesture == gesture_kind::velocity || gesture == gesture_kind::control))
		{
			draw->AddLine(ImVec2(view.x_at(double(anchor_tick)), view.lane_y(anchor_value)), current_mouse,
				IM_COL32(255, 211, 112, 255), 2.f);
		}

		draw->PopClipRect();
	}

	void handle_canvas_wheel(const canvas_view& view)
	{
		auto& io = ImGui::GetIO();

		const auto mouse = io.MousePos;
		const bool in_roll = contains(mouse, view.roll_min, view.roll_max);
		const bool in_keys =
			contains(mouse, ImVec2(view.origin.x, view.roll_min.y), ImVec2(view.roll_min.x, view.roll_max.y));
		const bool in_lane = show_lane && contains(mouse, view.lane_min, view.lane_maximum);

		if (in_keys)
		{
			const int count = std::clamp(int(std::lround(view.keys / std::pow(1.2, io.MouseWheel))), 5, midi_key_count);
			const int cursor_key = view.key_at(mouse.y);
			const double fraction = double(view.high - cursor_key) / view.keys;
			const int next_high = std::clamp(cursor_key + int(count * fraction), count - 1, midi_key_max);

			document->set_view_keys(std::uint8_t(next_high - count + 1), std::uint8_t(next_high));
		}
		else if (in_roll || in_lane)
		{
			if (io.KeyShift)
			{
				const auto shift = std::int64_t(double(view.duration) * .1 * io.MouseWheel);

				document->set_view_range(
					tick(std::max<std::int64_t>(0, std::int64_t(view.start) - shift)), view.duration);
			}
			else
			{
				const double fraction = std::clamp(double(mouse.x - view.roll_min.x) / view.width, 0., 1.);
				const double next_duration =
					std::clamp(double(view.duration) / std::pow(1.25, io.MouseWheel), 16., 1.e15);
				const tick next_start = tick(std::max(0., double(view.tick_at(mouse.x)) - fraction * next_duration));

				document->set_view_range(next_start, tick(next_duration));
			}
		}
	}

	void begin_canvas_gesture(const canvas_view& view)
	{
		auto& io = ImGui::GetIO();

		const auto mouse = io.MousePos;
		const bool in_roll = contains(mouse, view.roll_min, view.roll_max);
		const bool in_keys =
			contains(mouse, ImVec2(view.origin.x, view.roll_min.y), ImVec2(view.roll_min.x, view.roll_max.y));
		const bool in_lane = show_lane && contains(mouse, view.lane_min, view.lane_maximum);

		if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) && (in_roll || in_lane))
		{
			gesture = gesture_kind::pan;
			gesture_button = ImGuiMouseButton_Middle;
			anchor_mouse = mouse;
			pan_start = view.start;
			pan_keys = in_roll;
			pan_low = view.low;
			pan_high = view.high;
		}
		else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) && in_keys)
		{
			gesture = gesture_kind::keyboard_pan;
			gesture_button = ImGuiMouseButton_Right;
			anchor_mouse = mouse;
			pan_low = view.low;
			pan_high = view.high;
		}
		else if (show_lane && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
			contains(mouse, ImVec2(view.origin.x, view.roll_max.y), ImVec2(view.roll_max.x, view.lane_min.y)))
		{
			gesture = gesture_kind::divider;
			gesture_button = ImGuiMouseButton_Left;
		}
		else if (in_keys && ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			audition(view.key_at(mouse.y));
		}
		else if (in_roll && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
		{
			note hit;
			const bool active_note = note_under_pointer(view, mouse, document->get_active_track(), hit);
			// As in FL Studio, a double right-click on a ghost note switches to its
			// track. The first click must have erased nothing: otherwise deleting a
			// note stacked over a ghost with two quick clicks would also switch.
			if (!active_note && ghosts && last_erase_was_empty &&
				ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Right) &&
				note_under_pointer(view, mouse, midi_editor::all_tracks, hit))
			{
				document->set_active_track(hit.track_index, across_tracks);
				status = "Switched to " + document->get_track_label(hit.track_index) + ".";
			}
			else
			{
				gesture = gesture_kind::erase;
				gesture_button = ImGuiMouseButton_Right;
				anchor_mouse = current_mouse = mouse;
				erased_notes.clear();
				collect_erased_notes(view, mouse, mouse);
			}
		}
		else if (in_roll && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			anchor_mouse = current_mouse = mouse;
			anchor_tick = current_tick = view.tick_at(mouse.x);
			anchor_key = current_key = view.key_at(mouse.y);
			gesture_button = ImGuiMouseButton_Left;
			note hit;

			if (mode == edit_mode::playback)
			{
				gesture = gesture_kind::scrub;
				scrub_held.clear();
				scrub_step(view, anchor_tick, anchor_tick, true);
				return;
			}

			const bool found =
				document->find_note_at(anchor_tick, std::uint8_t(anchor_key), hit, 0, 0, document->get_active_track());
			if (mode == edit_mode::erase)
			{
				gesture = gesture_kind::erase;
				erased_notes.clear();
				collect_erased_notes(view, mouse, mouse);
			}
			else if (mode == edit_mode::split)
			{
				gesture = gesture_kind::split;
				split_cuts.clear();
			}
			else if (io.KeyShift || (mode == edit_mode::select && !found))
			{
				gesture = gesture_kind::select;
				selection_mode = io.KeyShift
					? (io.KeyAlt ? midi_editor::select_mode::remove : midi_editor::select_mode::add)
					: midi_editor::select_mode::replace;
			}
			else if (found)
			{
				// Clicking picks the note's length and velocity for drawing; the draw
				// channel, including Follow track, is left to the channel buttons.
				draw_length = hit.length();
				draw_velocity = hit.velocity;

				if (!document->is_note_selected(hit.id))
					document->select_note(
						hit.id, io.KeyCtrl ? midi_editor::select_mode::add : midi_editor::select_mode::replace);

				gesture_notes = document->get_selected_notes();
				if (!gesture_notes.empty())
				{
					gesture_earliest = gesture_notes.front().start_tick;
					gesture_lowest = gesture_highest = gesture_notes.front().key;
					for (const auto& value : gesture_notes)
					{
						gesture_earliest = std::min(gesture_earliest, value.start_tick);
						gesture_lowest = std::min(gesture_lowest, int(value.key));
						gesture_highest = std::max(gesture_highest, int(value.key));
					}
				}
				gesture = view.x_at(double(hit.end_tick)) - mouse.x <= scaled(note_resize_handle_width)
					? gesture_kind::resize
					: gesture_kind::move;
				if (gesture == gesture_kind::resize && io.KeyCtrl)
				{
					std::uint8_t low_key, high_key;
					document->get_selection_bounds(stretch_begin, stretch_end, low_key, high_key);
					gesture = gesture_kind::stretch;
					stretch_factor = 1.;
				}

				audition(hit.key, hit.channel);
			}
			else
			{
				gesture = gesture_kind::draw;
				snap_bypass = io.KeyAlt;
				anchor_tick = snapped(anchor_tick, snap_bypass);
				gesture_length = draw_length ? draw_length : snap_ticks();

				audition(anchor_key);
			}
		}
		else if (in_lane &&
			(ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)))
		{
			gesture = lane == lane_kind::velocity ? gesture_kind::velocity : gesture_kind::control;
			line_gesture = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
			gesture_button = line_gesture ? ImGuiMouseButton_Right : ImGuiMouseButton_Left;
			anchor_mouse = current_mouse = mouse;
			anchor_tick = current_tick = view.tick_at(mouse.x);
			anchor_value = view.value_at(mouse.y);

			if (gesture == gesture_kind::velocity && !line_gesture)
			{
				const tick radius =
					std::max<tick>(1, tick(double(view.duration) * scaled(velocity_brush_radius) / view.width));
				paint_velocity(
					anchor_tick > radius ? anchor_tick - radius : 0, anchor_tick + radius, anchor_value, anchor_value);
			}
		}
	}

	void update_canvas_gesture(const canvas_view& view)
	{
		auto& io = ImGui::GetIO();
		const auto mouse = io.MousePos;

		const auto previous_mouse = current_mouse;
		current_mouse = mouse;
		const auto previous_tick = current_tick;
		current_tick = view.tick_at(mouse.x);
		current_key = view.key_at(mouse.y);
		snap_bypass = io.KeyAlt;
		if (gesture == gesture_kind::pan)
		{
			document->set_view_range(
				tick(std::max(0., double(pan_start) - (mouse.x - anchor_mouse.x) / view.width * double(view.duration))),
				view.duration);
			if (pan_keys)
			{
				// Content follows the pointer: dragging down reveals higher keys above.
				const int shift = int(std::lround((mouse.y - anchor_mouse.y) / view.key_height));
				const int next_low = std::clamp(pan_low + shift, 0, midi_key_max - (pan_high - pan_low));
				document->set_view_keys(std::uint8_t(next_low), std::uint8_t(next_low + pan_high - pan_low));
			}
		}
		else if (gesture == gesture_kind::scrub)
			scrub_step(view, previous_tick, current_tick, false);
		else if (gesture == gesture_kind::keyboard_pan)
		{
			const int shift = int(std::lround((mouse.y - anchor_mouse.y) / view.key_height));
			const int next_low = std::clamp(pan_low + shift, 0, midi_key_max - (pan_high - pan_low));

			document->set_view_keys(std::uint8_t(next_low), std::uint8_t(next_low + pan_high - pan_low));
		}
		else if (gesture == gesture_kind::divider)
			lane_height = std::clamp(view.origin.y + view.size.y - mouse.y, canvas_view::minimum_lane_height,
				view.size.y * canvas_view::maximum_lane_fraction);
		else if (gesture == gesture_kind::draw)
			audition(current_key);
		else if (gesture == gesture_kind::erase)
			collect_erased_notes(view, previous_mouse, current_mouse);
		else if (gesture == gesture_kind::move || gesture == gesture_kind::resize)
		{
			const tick cell = io.KeyAlt ? 1 : snap_ticks();
			delta_tick = std::int64_t(std::llround((double(current_tick) - double(anchor_tick)) / double(cell))) *
				std::int64_t(cell);
			delta_key = current_key - anchor_key;

			if (gesture == gesture_kind::move && !gesture_notes.empty())
			{
				delta_tick = std::max(delta_tick, -std::int64_t(gesture_earliest));
				delta_key = std::clamp(delta_key, -gesture_lowest, midi_key_max - gesture_highest);
			}
		}
		else if (gesture == gesture_kind::stretch)
			stretch_factor = std::max(1. / std::max(1., double(stretch_end - stretch_begin)),
				(double(snapped(current_tick, io.KeyAlt)) - double(stretch_begin)) /
					std::max(1., double(stretch_end - stretch_begin)));
		else if (gesture == gesture_kind::velocity && !line_gesture)
			paint_velocity(
				previous_tick, current_tick, view.value_at(io.MousePos.y - io.MouseDelta.y), view.value_at(mouse.y));
		else if (gesture == gesture_kind::control && !line_gesture)
			control_values[snapped(current_tick, io.KeyAlt)] = view.value_at(mouse.y);
		if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			finish_gesture(false);
		else if (!ImGui::IsMouseDown(gesture_button))
		{
			if (gesture == gesture_kind::split)
				split_cuts = find_split_cuts(view, anchor_mouse, current_mouse);
			if (line_gesture && gesture == gesture_kind::velocity)
				paint_velocity(anchor_tick, current_tick, anchor_value, view.value_at(mouse.y));
			if (line_gesture && gesture == gesture_kind::control)
			{
				const auto first = std::min(anchor_tick, current_tick), last = std::max(anchor_tick, current_tick);
				const auto step = std::max<tick>(snap_ticks(), (last - first) / maximum_ramp_steps + 1);
				for (tick position = snapped(first); position <= last; position += step)
				{
					const auto fraction = anchor_tick == current_tick
						? 1.
						: (double(position) - double(anchor_tick)) / (double(current_tick) - double(anchor_tick));
					const double ratio = std::clamp(fraction, 0., 1.);
					control_values[position] = lane == lane_kind::tempo
						? std::exp(std::log(anchor_value) + std::log(view.value_at(mouse.y) / anchor_value) * ratio)
						: anchor_value + (view.value_at(mouse.y) - anchor_value) * ratio;
					if (position > std::numeric_limits<tick>::max() - step)
						break;
				}
			}
			finish_gesture(true);
		}
	}

	void handle_canvas_input(const canvas_view& view, bool hovered)
	{
		auto& io = ImGui::GetIO();

		const auto mouse = io.MousePos;
		const bool in_roll = contains(mouse, view.roll_min, view.roll_max);
		const bool in_keys =
			contains(mouse, ImVec2(view.origin.x, view.roll_min.y), ImVec2(view.roll_min.x, view.roll_max.y));
		const bool in_lane = show_lane && contains(mouse, view.lane_min, view.lane_maximum);

		if (hovered && io.MouseWheel != 0 && gesture == gesture_kind::none)
			handle_canvas_wheel(view);
		if (hovered && gesture == gesture_kind::none)
			begin_canvas_gesture(view);
		if (gesture != gesture_kind::none)
			update_canvas_gesture(view);

		if (gesture == gesture_kind::none && in_keys && ImGui::IsMouseDown(ImGuiMouseButton_Left))
			audition(view.key_at(mouse.y));

		const bool in_divider = show_lane &&
			contains(mouse, ImVec2(view.origin.x, view.roll_max.y), ImVec2(view.roll_max.x, view.lane_min.y));
		if (gesture == gesture_kind::divider || (hovered && gesture == gesture_kind::none && in_divider))
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
		else if (gesture == gesture_kind::resize || gesture == gesture_kind::stretch ||
			(hovered && gesture == gesture_kind::none && in_roll && over_resize_edge(view, mouse)))
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
	}

	// Mirrors begin_canvas_gesture: a left press here would resize or stretch.
	bool over_resize_edge(const canvas_view& view, ImVec2 mouse) const
	{
		if ((mode != edit_mode::draw && mode != edit_mode::select) || ImGui::GetIO().KeyShift)
			return false;

		note hit;
		return document->find_note_at(view.tick_at(mouse.x), std::uint8_t(view.key_at(mouse.y)), hit, 0, 0,
				   document->get_active_track()) &&
			view.x_at(double(hit.end_tick)) - mouse.x <= scaled(note_resize_handle_width);
	}

	void draw_lane_tooltip(const canvas_view& view, bool hovered)
	{
		const auto mouse = ImGui::GetIO().MousePos;
		const bool resting = hovered && show_lane && gesture == gesture_kind::none &&
			!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseDown(ImGuiMouseButton_Right) &&
			!ImGui::IsMouseDown(ImGuiMouseButton_Middle) && contains(mouse, view.lane_min, view.lane_maximum);

		// Wait for a short rest in the lane so the tooltip does not cover painting.
		if (!resting)
		{
			lane_hover_since = -1.;
			return;
		}
		if (lane_hover_since < 0.)
			lane_hover_since = ImGui::GetTime();
		if (ImGui::GetTime() - lane_hover_since < ImGui::GetStyle().HoverDelayNormal)
			return;

		const tick hovered_tick = view.tick_at(mouse.x);
		const char* unit = lane == lane_kind::tempo ? "BPM" : "Value";
		// The point at or before the pointer, which may lie outside the view.
		if (const auto held = lane_point_before(hovered_tick + 1))
			ImGui::SetTooltip("Tick %llu | %s %.2f\nIn effect here: %.2f, set at tick %llu\n"
							  "Left-drag paints; right-drag draws a ramp.",
				static_cast<unsigned long long>(hovered_tick), unit, view.value_at(mouse.y), held->second,
				static_cast<unsigned long long>(held->first));
		else
			ImGui::SetTooltip("Tick %llu | %s %.2f\nLeft-drag paints; right-drag draws a ramp.",
				static_cast<unsigned long long>(hovered_tick), unit, view.value_at(mouse.y));
	}

	void draw_time_scrollbar(const canvas_view& view)
	{
		ImGui::SetNextItemWidth(-1);
		const tick scroll_max = std::max(document->get_total_ticks(), view.start + view.duration);
		auto position = static_cast<double>(view.start);
		auto maximum = static_cast<double>(scroll_max);
		auto zero = 0.;

		if (ImGui::SliderScalar("##Time scroll", ImGuiDataType_Double, &position, &zero, &maximum, "Start tick: %.0f"))
			document->set_view_range(tick(position), view.duration);
	}

	void draw_canvas(bool interactive)
	{
		const canvas_view view(*this);
		const bool velocity_lane = show_lane && lane == lane_kind::velocity;
		const int snapshot_low = velocity_lane ? 0 : view.low;
		const int snapshot_high = velocity_lane ? 127 : view.high;
		const auto snapshot_track = ghosts ? midi_editor::all_tracks : document->get_active_track();
		const auto active_track = int(document->get_active_track());
		const auto generation = document->get_note_generation();
		const auto selection = document->get_selection_version();
		if (!display_cache_valid || display_cache_document != document.get() ||
			display_cache_generation != generation || display_cache_selection != selection ||
			display_cache_start != view.start || display_cache_duration != view.duration ||
			display_cache_low != snapshot_low || display_cache_high != snapshot_high ||
			display_cache_track != snapshot_track || display_cache_active != active_track)
		{
			document->get_display_notes(display_notes, view.start, view.start + view.duration,
				std::uint8_t(snapshot_low), std::uint8_t(snapshot_high), snapshot_track);
			display_cache_document = document.get();
			display_cache_generation = generation;
			display_cache_selection = selection;
			display_cache_start = view.start;
			display_cache_duration = view.duration;
			display_cache_low = snapshot_low;
			display_cache_high = snapshot_high;
			display_cache_track = snapshot_track;
			display_cache_active = active_track;
			display_cache_valid = true;
			note_batch_valid = false;
			ghost_batch_valid = false;
			velocity_columns_valid = false;
		}
		ImGui::InvisibleButton("Piano roll canvas", view.size,
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
		const bool hovered = ImGui::IsItemHovered();
		const bool active = ImGui::IsItemActive();
		pointer_tick.reset();
		if (hovered && contains(ImGui::GetIO().MousePos, view.roll_min, view.roll_max))
			pointer_tick = view.tick_at(ImGui::GetIO().MousePos.x);
		// Arrows and Space edit and play the roll. Owning them while the roll is
		// hovered, dragged or focused stops keyboard navigation from also moving
		// focus or activating another widget; shortcuts() reads keys for any owner.
		// Only while the editor has focus, so text fields elsewhere keep their keys.
		if (interactive && (hovered || active || ImGui::IsItemFocused()) &&
			ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput)
			for (const auto key :
				{ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_Space})
				ImGui::SetKeyOwner(key, ImGui::GetItemID());
		auto* draw = ImGui::GetWindowDrawList();
		const ImVec2 corner(view.origin.x + view.size.x, view.origin.y + view.size.y);
		draw->AddRectFilled(view.origin, corner, IM_COL32(6, 18, 28, 255));
		draw->PushClipRect(view.origin, corner, true);
		draw_piano_roll(view);
		if (show_lane)
			draw_controller_lane(view);
		draw->AddRect(view.origin, corner, IM_COL32(59, 106, 143, 255));
		draw->PopClipRect();

		if (interactive && (hovered || active || gesture != gesture_kind::none))
			handle_canvas_input(view, hovered);
		draw_lane_tooltip(view, interactive && hovered);
		draw_ruler_tooltip(view, hovered);
		if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && gesture == gesture_kind::none)
			audition(-1);
		draw_time_scrollbar(view);
	}

	void draw_document()
	{
		if (blocking())
			return;
		draw_playlist();
		if (blocking())
			return;
		shortcuts();
		if (blocking())
			return;

		ImGui::BeginDisabled(tool != tool_kind::none);
		ImGui::SetNextItemWidth(scaled(135.f));
		enum_combo("Tool", mode, "Draw / move\0Select\0Erase\0Split\0Playback\0");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(135.f));
		// Order matches snap_ticks().
		ImGui::Combo("Snap", &snap_index,
			"1/4\0"
			"1/8\0"
			"1/16\0"
			"1/32\0"
			"1/64\0"
			"1/4 triplet\0"
			"1/8 triplet\0"
			"1/16 triplet\0"
			"Off\0");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(125.f));
		enum_combo("Lane", lane, "Velocity\0Pitch bend\0Pan\0Volume\0Tempo\0");
		ImGui::SameLine();

		if (ImGui::Button("Fit"))
			document->reset_view_to_content();

		ImGui::SameLine();
		if (ImGui::Button("-"))
			document->zoom_out();

		ImGui::SameLine();
		if (ImGui::Button("+"))
			document->zoom_in();

		ImGui::SameLine();
		ImGui::Checkbox("Time ruler", &time_ruler);
		help_tip("Label the ruler with clock time instead of bar.beat; hovering the ruler shows both.");

		if (lane == lane_kind::tempo)
		{

			ImGui::SetNextItemWidth(scaled(105.f));
			ImGui::InputDouble("BPM min", &tempo_low, 0, 0, "%.3f");
			ImGui::SameLine();
			ImGui::SetNextItemWidth(scaled(105.f));
			ImGui::InputDouble("BPM max", &tempo_high, 0, 0, "%.3f");

			tempo_low = std::isfinite(tempo_low) ? 
				std::clamp(tempo_low, minimum_tempo_bpm, maximum_tempo_bpm - .001) : minimum_tempo_bpm;
			tempo_high = std::isfinite(tempo_high) ?
				std::clamp(tempo_high, tempo_low + .001, maximum_tempo_bpm) : maximum_tempo_bpm;

			ImGui::SameLine();

			if (ImGui::Button("20-400 BPM"))
			{
				tempo_low = default_tempo_low_bpm;
				tempo_high = default_tempo_high_bpm;
			}

			ImGui::SameLine();
			ImGui::SetNextItemWidth(scaled(105.f));
			ImGui::InputScalar("At tick", ImGuiDataType_U64, &tempo_tick);
			ImGui::SameLine();
			ImGui::SetNextItemWidth(scaled(95.f));
			ImGui::InputDouble("BPM", &tempo_point, 0, 0, "%.3f");
			ImGui::SameLine();

			if (ImGui::Button("Insert tempo") && std::isfinite(tempo_point))
				document->set_tempo_point(tempo_tick, tempo_point);
		}

		ImGui::EndDisabled();
		draw_help();
		ImGui::Separator();
		const float footer = ImGui::GetTextLineHeightWithSpacing() * 2.f + scaled(8.f);

		if (ImGui::BeginTable("Editor workspace", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV))
		{
			ImGui::TableSetupColumn("Tracks", ImGuiTableColumnFlags_WidthFixed, scaled(181.f));
			ImGui::TableSetupColumn("Roll", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableNextColumn();
			ImGui::BeginChild(
				"Track controls", ImVec2(0, std::max(scaled(180.f), ImGui::GetContentRegionAvail().y - footer)));
			ImGui::BeginDisabled(tool != tool_kind::none);
			draw_tracks();
			ImGui::EndDisabled();
			ImGui::EndChild();
			ImGui::TableNextColumn();

			ImGui::BeginChild("Roll panel", 
				ImVec2(0, std::max(scaled(180.f), ImGui::GetContentRegionAvail().y - footer)),
				ImGuiChildFlags_None,
				ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
			draw_canvas(tool == tool_kind::none);
			ImGui::EndChild();
			ImGui::EndTable();
		}

		ImGui::Text("%s | %zu notes | %zu selected | PPQN %u%s%s",
			document->get_track_label(document->get_active_track()).c_str(), document->get_note_count(),
			document->selection_count(), unsigned(document->get_ppqn()), document->is_modified() ? " | Modified" : "",
			pointer_tick ? (" | " + describe_position(*pointer_tick)).c_str() : "");
		// The status line doubles as the progress line, so preparing playback
		// never inserts a bar above the roll and shifts it.
		if (busy && !job_hides_document)
			ImGui::TextUnformatted(job_status.c_str());
		else if (transport.preparing)
		{
			ImGui::TextUnformatted(transport.message.c_str());
			ImGui::SameLine();
			ImGui::ProgressBar(transport.preparation_total
					? float(double(transport.preparation_completed) / double(transport.preparation_total))
					: -float(ImGui::GetTime()),
				ImVec2(scaled(160.f), ImGui::GetTextLineHeight()), "");
		}
		else
			ImGui::TextUnformatted(status.c_str());
	}

	void draw_help()
	{
		if (help)
		{
			ImGui::TextWrapped(
				"Draw: left-drag empty space. Move: drag a note. Resize: drag its right edge; Ctrl stretches the "
				"selection. Shift-drag selects; Shift+Alt removes. Right-drag erases every note crossed between "
				"frames; over empty space it deselects. Double right-click a ghost note to switch to its track. "
				"Split: drag a vertical or diagonal cut line; "
				"each note is divided where the line crosses its middle, and its shorter piece is selected. "
				"Playback: click or drag to sound the visible notes under the pointer; a note sounds once when the "
				"pointer crosses its start. "
				"Middle-drag pans time and keys; wheel zooms. Alt bypasses snap. Wheel on keys zooms pitch; "
				"right-drag keys scrolls. Hover the ruler for bar, time and tick. "
				"Controller lane: left paints, right draws a ramp; a value set before the view enters from its "
				"left edge.");
			ImGui::TextWrapped(
				"Ctrl+Z/Y undo/redo; Compact merges edits into the score and clears undo history; "
				"Ctrl+C/X/V/B copy/cut/paste/duplicate; Ctrl+A/D select track/deselect; Shift+C "
				"selects channel; Alt+C assigns channel. P/E/D/C/Y choose Draw/Select/Erase/Split/Playback. Arrows "
				"move; Ctrl+Up/Down transposes octaves. Q quantizes; Ctrl+G glues overlapping or touching notes. "
				"Space plays from view. Alt+U/Y/W/O opens Chopper/Flip/Claw/LFO with its last settings; Enter "
				"accepts the tool and Esc cancels it. Esc cancels a gesture, or deselects.");
		}
	}

	void draw(bool* open)
	{
		poll();
		const auto display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowPos({60, 86}, ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSize({std::min(scaled(1180.f), display.x - 84.f),
			std::max(scaled(420.f), std::min(scaled(790.f), display.y - 116.f))}, ImGuiCond_FirstUseEver);

		editor_focused = false;
		if (begin_folded_window("MIDI editor", open, ImGuiWindowFlags_NoScrollWithMouse))
		{
			editor_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
			transport = playback.snapshot();
			if (transport.error != last_playback_error)
			{
				last_playback_error = transport.error;
				if (!transport.error.empty())
					status = "Playback: " + transport.error;
			}
			if (blocking())
			{
				ImGui::TextUnformatted(job_status.c_str());
				const auto size = total.load();
				ImGui::ProgressBar(
					size ? float(double(progress.load()) / double(size)) : -float(ImGui::GetTime()), ImVec2(-1, 0));
				if (job_status == "Loading MIDI..." && ImGui::Button("Cancel load"))
					worker.request_stop();
				ImGui::TextWrapped("The editor document is owned by its worker until this operation finishes.");
			}
			else
			{
				draw_toolbar();
				const bool loaded = document->is_file_loaded();
				// With a document open these go to its footer, where they shift nothing.
				if (!loaded && transport.preparing)
				{
					ImGui::TextWrapped("%s", transport.message.c_str());
					ImGui::ProgressBar(transport.preparation_total
							? float(double(transport.preparation_completed) / double(transport.preparation_total))
							: -float(ImGui::GetTime()),
						ImVec2(-1, 0));
				}
				else if (!loaded && !transport.error.empty())
					ImGui::TextWrapped("%s", transport.error.c_str());

				if (loaded)
				{
					draw_document();
					if (!blocking())
					{
						// The meta dialog also exposes the document's shared Undo/Redo.
						if (ImGui::IsPopupOpen("Meta events"))
						{
							const auto version = document->get_selection_version();
							meta_editor.draw(*document);
							if (version != document->get_selection_version())
								keep_active_track_selection();
						}
						if (!song)
						{
							comparison.draw(*document, status);
							event_transfer.draw(*document, status);
						}
					}
				}
				else
				{
					ImGui::TextWrapped(
						"Open a MIDI file to begin. Unsaved edits can play and render through the shared player.");
					draw_help();
				}
			}
			if (confirm_trim)
			{
				ImGui::OpenPopup("Bake Backbone trim?");
				confirm_trim = false;
			}
			if (ImGui::BeginPopupModal("Bake Backbone trim?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
			{
				ImGui::TextUnformatted("Only the visible Backbone slice will be written.\n"
					"Trimmed Backbone notes cannot be restored from this MIDI.\n"
					"Backbone events stay at their song ticks.");
				if (ImGui::Button("Write trimmed MIDI"))
				{
					ImGui::CloseCurrentPopup();
					save(trim_export, true);
				}
				ImGui::SameLine();
				if (ImGui::Button("Cancel"))
					ImGui::CloseCurrentPopup();
				ImGui::EndPopup();
			}
			if (ask_discard)
			{
				ImGui::OpenPopup("Replace edited MIDI?");
				ask_discard = false;
			}
			if (ImGui::BeginPopupModal("Replace edited MIDI?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
			{
				ImGui::TextWrapped("This MIDI has unsaved edits. Opening another file will replace them.");
				if (ImGui::Button("Open requested MIDI"))
				{
					auto path = std::move(requested_path);
					ImGui::CloseCurrentPopup();
					load(std::move(path));
				}

				ImGui::SameLine();
				if (ImGui::Button("Keep editing"))
				{
					requested_path.clear();
					ImGui::CloseCurrentPopup();
				}

				ImGui::EndPopup();
			}
		}

		end_folded_window();

		if (open && !*open)
		{
			if (!busy)
				finish_gesture(false);
			tool_open = false;
		}

		draw_tool();
	}

	void shutdown()
	{
		if (stopped)
			return;

		stopped = true;
		if (worker.joinable())
		{
			worker.request_stop();
			worker.join();
		}

		busy = false;
		prepared_source.reset();

		finish_gesture(false);

		document->cancel_tool_preview();
	}
};

editor_panel::editor_panel(playback_session& playback, native_dialogs dialogs)
	: impl_(std::make_unique<impl>(playback, std::move(dialogs)))
{
}

editor_panel::~editor_panel()
{
	shutdown();
}
void editor_panel::draw(bool* open)
{
	impl_->draw(open);
}
void editor_panel::poll()
{
	impl_->poll();
}
void editor_panel::open_file(std::wstring path)
{
	impl_->request_load(std::move(path));
}
void editor_panel::shutdown()
{
	if (impl_)
		impl_->shutdown();
}
bool editor_panel::has_unsaved_changes() const
{
	return impl_->document->is_modified() || (impl_->song && impl_->song->is_modified());
}
bool editor_panel::busy() const
{
	return impl_->busy.load(std::memory_order_acquire);
}

bool editor_panel::run_smoke(const std::wstring& output_directory, std::string& report)
{
	try
	{
		auto& state = *impl_;
		require(!state.busy, "Editor smoke started while its worker was busy.");
		const auto directory = std::filesystem::path(output_directory);
		std::filesystem::create_directories(directory);
		const auto fixture = directory / L"editor-input.mid";
		// 257 tracks with the ghost note on the last: the native ghost-switch test
		// then drives a track index above 255, which a narrower cast once folded
		// onto the first tracks.
		constexpr std::size_t filler_tracks = 255;
		const unsigned char header[] = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 1, 1, 1, 0xe0};
		const unsigned char piano[] = {'M', 'T', 'r', 'k', 0, 0, 0, 38, 0, 0xff, 0x03, 5, 'P', 'i', 'a', 'n', 'o', 0, 0xff,
			0x51, 3, 7, 0xa1, 0x20, 0, 0x90, 60, 100, 0x83, 0x60, 0x80, 60, 64, 0, 0x90, 64, 80, 0x83, 0x60, 0x80, 64,
			64, 0, 0xff, 0x2f, 0};
		const unsigned char filler[] = {'M', 'T', 'r', 'k', 0, 0, 0, 4, 0, 0xff, 0x2f, 0};
		const unsigned char ghost[] = {'M', 'T', 'r', 'k', 0, 0, 0, 17, 0, 0x91, 67, 90, 0x87, 0x40, 0x81, 67, 64, 0,
			0xb1, 10, 64, 0, 0xff, 0x2f, 0};
		{
			std::ofstream out(fixture, std::ios::binary);
			const auto write = [&](const unsigned char* bytes, std::size_t size)
			{ out.write(reinterpret_cast<const char*>(bytes), std::streamsize(size)); };
			write(header, sizeof(header));
			write(piano, sizeof(piano));
			for (std::size_t i = 0; i < filler_tracks; ++i)
				write(filler, sizeof(filler));
			write(ghost, sizeof(ghost));
		}
		state.load(fixture.wstring());
		if (state.worker.joinable())
			state.worker.join();
		state.poll();
		auto& model = *state.document;
		require(model.is_file_loaded() && model.get_note_count() == 3, "Editor owned load did not read the fixture.");
		note ghost_note;
		require(model.find_note_at(0, 67, ghost_note) && ghost_note.track_index == filler_tracks + 1,
			"Editor fixture ghost note is not on track 256.");
		model.set_active_track(0);
		note first_note, second_note;
		require(model.find_note_at(0, 60, first_note) && model.find_note_at(480, 64, second_note),
			"Editor split/erase fixture notes are missing.");
		model.select_note(second_note.id);
		require(model.split_notes_at({{first_note.id, 120}}) == 1 && model.get_note_count() == 4,
			"Interactive split did not create two note pieces.");
		const auto split_pieces = model.get_notes_on_key(60);
		require(split_pieces.size() == 2 && split_pieces[0].length() == 120 && split_pieces[1].length() == 360,
			"Interactive split used the wrong cut tick.");
		require(model.is_note_selected(second_note.id) && model.is_note_selected(split_pieces[0].id) &&
			!model.is_note_selected(split_pieces[1].id),
			"Interactive split did not add only the shorter half to selection.");
		model.undo();
		require(model.get_note_count() == 3 && model.find_note_at(0, 60, first_note),
			"Interactive split did not undo as one edit.");
		model.redo();
		require(model.get_note_count() == 4 && model.get_notes_on_key(60).size() == 2,
			"Interactive split redo did not restore both pieces.");
		model.undo();
		require(model.erase_notes({first_note.id, second_note.id}) == 2 && model.get_note_count() == 1,
			"Swept erase did not batch its collected notes.");
		model.undo();
		require(model.get_note_count() == 3, "Swept erase did not undo as one edit.");
		state.anchor_tick = 960;
		state.current_tick = 1080;
		state.anchor_key = state.current_key = 72;
		state.gesture_length = 120;
		state.draw_velocity = 101;
		state.draw_channel = 2;
		state.gesture = impl::gesture_kind::draw;
		state.finish_gesture(true);
		require(model.get_note_count() == 4, "Canvas draw did not insert a note.");
		state.anchor_tick = 950;
		state.current_tick = 1300;
		state.anchor_key = 71;
		state.current_key = 73;
		state.selection_mode = midi_editor::select_mode::replace;
		state.gesture = impl::gesture_kind::select;
		state.finish_gesture(true);
		require(model.selection_count() == 1, "Canvas rectangle selection did not select its note.");
		const auto before_move = model.get_selected_notes().front();
		state.delta_tick = 120;
		state.delta_key = -2;
		state.gesture = impl::gesture_kind::move;
		state.finish_gesture(true);
		auto moved = model.get_selected_notes().front();
		require(
			moved.start_tick == before_move.start_tick + 120 && moved.key == 70, "Canvas move lost timing or pitch.");
		state.gesture_notes = model.get_selected_notes();
		state.delta_tick = 120;
		state.gesture = impl::gesture_kind::resize;
		state.finish_gesture(true);
		require(model.get_selected_notes().front().length() == moved.length() + 120,
			"Canvas resize did not update the tail.");
		model.undo();
		require(model.get_selected_notes().front() == moved, "Resize undo did not restore the note.");
		model.redo();
		require(model.get_selected_notes().front().length() == moved.length() + 120, "Resize redo failed.");
		model.copy_selected_notes();
		model.paste_clipboard();
		model.duplicate_selected();
		require(model.get_note_count() == 6, "Editor clipboard or duplicate lost notes.");
		model.delete_selected_notes();
		model.undo();
		require(model.get_note_count() == 6, "Delete undo lost a note.");
		{
			// Positioned paste moves the group as a whole and is one undo entry.
			model.select_note(moved.id);
			const auto copied = model.copy_selected_notes();
			tick begin, end, pasted_begin, pasted_end;
			std::uint8_t low, high, pasted_low, pasted_high;
			require(copied && model.get_selection_bounds(begin, end, low, high), "Clipboard copy failed.");
			require(model.paste_clipboard(tick(9600)) == copied &&
					model.get_selection_bounds(pasted_begin, pasted_end, pasted_low, pasted_high) &&
					pasted_begin == 9600 && pasted_end - pasted_begin == end - begin && pasted_low == low &&
					pasted_high == high,
				"Positioned paste did not keep the group's shape at the target tick.");
			model.undo();
			require(model.get_note_count() == 6, "Positioned paste did not undo as one edit.");
		}
		model.select_note(moved.id);
		model.change_channel_selected(3);
		model.change_velocity_selected(117);
		require(model.get_selected_notes().front().channel == 3 && model.get_selected_notes().front().velocity == 117,
			"Channel/velocity controls failed.");
		state.lane = lane_kind::pitch_bend;
		state.draw_channel = 3;
		state.control_values = {{0, 8192}, {120, 12000}};
		state.gesture = impl::gesture_kind::control;
		state.finish_gesture(true);
		require(model.get_channel_control_points(0, 3, lane_type::pitch_bend, 0, 121).size() == 2,
			"Pitch lane did not commit a batch.");
		{
			// A view starting after a point still shows the value that point left in effect.
			const auto at_start = state.lane_point_before(0), after_first = state.lane_point_before(120),
				after_last = state.lane_point_before(100000);
			require(!at_start && after_first && after_first->first == 0 && after_first->second == 8192. &&
					after_last && after_last->first == 120 && after_last->second == 12000.,
				"Pitch lane lost the value held from before the view.");
			state.draw_channel = 4;
			require(!state.lane_point_before(100000), "Pitch lane borrowed another channel's held value.");
			state.draw_channel = 3;
		}
		model.undo();
		require(model.get_channel_control_points(0, 3, lane_type::pitch_bend, 0, 121).empty(),
			"Controller undo was not one transaction.");
		model.redo();
		state.lane = lane_kind::tempo;
		state.control_values = {{240, 140}, {480, 160}};
		state.gesture = impl::gesture_kind::control;
		state.finish_gesture(true);
		require(model.get_tempo_points(240, 481).size() == 2, "Tempo lane did not retain points.");
		{
			const auto held = state.lane_point_before(481);
			require(held && held->first == 480 && std::abs(held->second - 160.) < .01,
				"Tempo lane lost the tempo held from before the view.");
		}
		{
			// An erase stroke over empty space, like Esc and Ctrl+D, only drops the selection.
			const auto count = model.get_note_count();
			model.select_rect(0, model.get_total_ticks() + 1, 0, midi_key_max, 0);
			require(model.has_selection(), "Selection fixture is empty.");
			state.gesture = impl::gesture_kind::erase;
			state.finish_gesture(true);
			require(!model.has_selection() && model.get_note_count() == count,
				"An empty erase stroke did not just clear the selection.");
		}
		model.set_track_name(0, "ImGui smoke piano");
		model.select_rect(0, model.get_total_ticks() + 1, 0, 127, 0);
		const auto baseline = model.get_all_notes();
		const auto baseline_selection = model.get_selected_ids();
		const std::array<std::function<void()>, 4> tools = {[&] { model.chop_tool(4, 1., 10., true, true); },
			[&] { model.flip_tool(true, false, true, true); }, [&] { model.claw_tool(1., 4, .5, true, false, true); },
			[&] { model.lfo_velocity_tool(64., 40., 2., 0., midi_editor::lfo_shape::sine, true); }};
		for (const auto& transform : tools)
		{
			transform();
			model.cancel_tool_preview();
			require(model.get_all_notes() == baseline && model.get_selected_ids() == baseline_selection,
				"Tool preview cancellation changed the document or selection.");
			transform();
			const auto accepted = model.get_all_notes();
			model.accept_tool_preview();
			model.undo();
			require(model.get_all_notes() == baseline, "Tool Accept did not undo as one edit.");
			model.redo();
			require(model.get_all_notes() == accepted, "Tool redo changed the accepted result.");
			model.undo();
		}
		model.lfo_control_tool(
			lane_type::pan, 3, 0, 960, 120, 64., 63., 1., 0., midi_editor::lfo_shape::triangle, true);
		model.cancel_tool_preview();
		require(model.get_channel_control_points(0, 3, lane_type::pan, 0, 960).empty(),
			"Control LFO cancel retained events.");
		model.lfo_control_tool(
			lane_type::channel_volume, 3, 0, 960, 120, 64., 63., 1., 0., midi_editor::lfo_shape::square, true);
		model.accept_tool_preview();
		require(!model.get_channel_control_points(0, 3, lane_type::channel_volume, 0, 960).empty(),
			"Control LFO Accept did not write events.");
		const auto saved = directory / L"editor-output.mid";
		state.start_job("Smoke save", [&](std::stop_token) { state.write_document(saved.wstring(), false); });
		if (state.worker.joinable())
			state.worker.join();
		state.poll();
		require(std::filesystem::exists(saved), "Editor worker did not write output.");
		require(!model.is_modified(), "Successful editor save did not clear the dirty flag.");
		model.select_note(model.get_all_notes().front().id);
		const auto original_velocity = model.get_selected_notes().front().velocity;
		state.gesture = impl::gesture_kind::velocity;
		state.paint_velocity(0, 0, 40., 40.);
		state.finish_gesture(false);
		require(!model.is_modified() && model.get_selected_notes().front().velocity == original_velocity,
			"Cancelling a velocity preview changed a saved document.");
		model.change_velocity_selected(original_velocity == 99 ? 100 : 99);
		const auto protected_output = directory / L"editor-protected-output.mid";
		{
			std::ofstream out(protected_output, std::ios::binary);
			out << "preserve existing output";
		}
		const auto protected_handle = CreateFileW(protected_output.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		require(protected_handle != INVALID_HANDLE_VALUE, "Could not lock the editor output regression fixture.");
		bool blocked = false;
		try
		{
			state.write_document(protected_output.wstring(), false);
		}
		catch (const std::exception&)
		{
			blocked = true;
		}
		CloseHandle(protected_handle);
		require(blocked && model.is_modified(), "Failed output replacement incorrectly marked edits saved.");
		{
			std::ifstream in(protected_output, std::ios::binary);
			const std::string content((std::istreambuf_iterator<char>(in)), {});
			require(content == "preserve existing output", "Failed editor save replaced the existing destination.");
		}
		state.write_document((directory / L"editor-export.mid").wstring(), true);
		require(model.is_modified(), "Export incorrectly cleared the editor dirty flag.");
		state.write_document(saved.wstring(), false);
		require(!model.is_modified(), "Atomic save did not clear the editor dirty flag.");
		midi_editor reloaded;
		require(reloaded.load_file(saved.wstring()) && reloaded.get_note_count() == model.get_note_count(),
			"Saved editor MIDI did not reload.");
		require(reloaded.get_tracks().at(0).name == "ImGui smoke piano", "Saved MIDI lost track metadata.");
		require(reloaded.get_channel_control_points(0, 3, lane_type::pitch_bend, 0, 121).size() == 2,
			"Saved MIDI lost pitch bend events.");
		auto source = model.make_playback_source();
		generated_event event;
		std::uint64_t last_time = 0;
		std::size_t note_ons = 0;
		while (source->next(event))
		{
			require(event.time_us >= last_time, "Editor playback source was not time ordered.");
			last_time = event.time_us;
			if (event.k == generated_event::kind::note_on)
				++note_ons;
		}
		require(note_ons == model.get_note_count(), "Editor playback snapshot lost notes.");
		{
			// A double right-click picks the ghost painted under the pointer: judged
			// over the note's drawn span, not at one tick, so a note too short to
			// reach the pointer's tick still counts from its start, and a stack on
			// one key resolves to the note drawn last.
			const auto count = model.get_note_count();
			const auto lower = model.insert_note(2000, 2400, 30, 100, 0, 0);
			const auto sliver = model.insert_note(2100, 2101, 30, 100, 0, 1);
			const auto stacked = model.insert_note(2000, 2400, 30, 100, 0, 1);
			note covering;
			require(model.find_note_covering(2200, 2101, 30, covering) && covering.id == stacked,
				"Ghost pick did not take the note drawn last on a key.");
			require(model.find_note_covering(2200, 2101, 30, covering, 0) && covering.id == lower,
				"Ghost pick ignored its track filter.");
			require(model.find_note_covering(2200, 2100, 30, covering) && covering.id == sliver,
				"Ghost pick missed a note drawn under the pointer that already ended.");
			require(!model.find_note_covering(2200, 2101, 31, covering) &&
					!model.find_note_covering(1999, 0, 30, covering),
				"Ghost pick found a note off its key or before its start.");
			for (int i = 0; i < 3; ++i)
				model.undo();
			require(model.get_note_count() == count, "Ghost pick fixture did not undo.");
		}
		{
			// Glue joins only notes of one key and channel that overlap or touch,
			// keeps the earliest note's identity, leaves the rest of the selection
			// alone, and undoes as one edit.
			const auto count = model.get_note_count();
			model.clear_selection();
			const auto first = model.insert_note(4000, 4200, 40, 90, 5, 0);
			const auto second = model.insert_note(4100, 4500, 40, 70, 5, 0);
			const auto third = model.insert_note(4500, 4600, 40, 60, 5, 0); // touches the second
			const auto apart = model.insert_note(4700, 4800, 40, 60, 5, 0); // a gap: stays separate
			const auto other_channel = model.insert_note(4000, 4600, 40, 60, 6, 0);
			const auto other_key = model.insert_note(4000, 4600, 41, 60, 5, 0);
			for (const auto id : {first, second, third, apart, other_channel, other_key})
				model.select_note(id, midi_editor::select_mode::add);
			// The chain's voice: key 40 on channel 5, between the fixture's ticks.
			const auto voice = [&]
			{
				std::vector<note> result;
				for (const auto& value : model.get_notes_on_key(40))
					if (value.channel == 5 && value.start_tick >= 4000 && value.start_tick < 4900)
						result.push_back(value);
				return result;
			};
			const auto [joined, produced] = model.glue_notes();
			const auto glued = voice();
			require(joined == 3 && produced == 1 && model.get_note_count() == count + 4 && glued.size() == 2,
				"Glue did not join exactly the overlapping and touching chain.");
			require(glued.front().id == first && glued.front().start_tick == 4000 && glued.front().end_tick == 4600 &&
					glued.front().velocity == 90 && glued.back().id == apart,
				"Glue did not span the chain under the earliest note's identity.");
			require(model.selection_count() == 4 && model.is_note_selected(first) && model.is_note_selected(apart) &&
					model.is_note_selected(other_channel) && model.is_note_selected(other_key),
				"Glue replaced the selection instead of keeping it.");
			require(model.glue_notes().first == 0, "Glue found work in a selection without touching notes.");
			model.undo();
			require(model.get_note_count() == count + 6 && voice().size() == 4 && model.selection_count() == 6 &&
					model.is_note_selected(second) && model.is_note_selected(third),
				"Glue did not undo as one edit restoring the selection.");
			model.redo();
			require(model.get_note_count() == count + 4 && model.selection_count() == 4, "Glue redo lost its result.");
			model.undo();
			model.clear_selection();
			// Without a selection the whole active track is glued and nothing becomes selected.
			require(model.glue_notes().first >= 3 && !model.has_selection() && voice().size() == 2,
				"Glue on the active track selected notes or missed the chain.");
			model.undo();
			require(model.get_note_count() == count + 6, "Active-track glue did not undo as one edit.");
			for (int i = 0; i < 6; ++i)
				model.undo();
			require(model.get_note_count() == count, "Glue fixture did not undo.");
		}
		model.clear_selection();
		model.reset_view_to_content();
		state.lane = lane_kind::velocity;
		state.draw_channel = -1;
		state.status = "Editor workflow smoke passed: gestures, undo/redo, tracks, controllers, tools, glue, save and "
					   "playback snapshot.";
		report = state.status;
		return true;
	}
	catch (const std::exception& error)
	{
		report = error.what();
		return false;
	}
}
}
