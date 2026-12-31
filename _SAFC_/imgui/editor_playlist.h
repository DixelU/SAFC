#pragma once

#include "editor_navigation.h"
#include "folded_theme.h"
#include "widgets.h"
#include "../SAFC_InnerModules/midi_editor.h"

#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace safc::imgui_ui
{
struct playlist_view
{
	enum class action
	{
		none,
		edit,
		import_midi,
		export_midi
	};
	std::uint64_t selected_pattern = 0, selected_clip = 0;
	bool import_events = false;

	void select_source(std::uint64_t pattern, std::uint64_t clip_id = 0)
	{
		selected_pattern = pattern;
		selected_clip = clip_id;
		reveal = true;
	}

	action draw(midi_editor& editor, std::string& status, std::uint64_t snap)
	{
		ImGui::PushID("Playlist");
		auto result = action::none;
		sync_selection(editor);
		draw_sources(editor, status, result);
		draw_inspector(editor, status);
		const auto warning = editor.playlist_conflict();
		if (!warning.empty())
		{
			if (ImGui::Button("Route to new tracks"))
				apply(status, [&] { editor.resolve_playlist_conflicts(); });
			ImGui::SetItemTooltip("Separate overlapping clips on the affected MIDI tracks. Channels stay unchanged.");
			ImGui::SameLine();
			ImGui::TextColored({1.f, .72f, .35f, 1.f}, "%s", warning.c_str());
			ImGui::SetItemTooltip("%s", warning.c_str());
		}
		draw_timeline(editor, status, snap, result);
		ImGui::PopID();
		return result;
	}

private:
	using number = std::uint64_t;
	using clip = midi_editor::pattern_clip;
	struct placement
	{
		number id = 0, start = 0, offset = 0, length = 0;
		bool operator==(const placement&) const = default;
	};
	enum class drag_kind
	{
		none,
		move,
		left,
		right
	};
	placement original, draft;
	drag_kind drag = drag_kind::none;
	float drag_x = 0;
	double first_tick = 0, span = 0;
	bool panning = false;
	ImVec2 pan_anchor{};
	double pan_start = 0;
	float pan_scroll = 0;
	number cursor = 0, properties_id = 0, source_length = 0;
	std::string source_name;
	bool reveal = false, reset_scroll = true;

	template<class Function>
	static bool apply(std::string& status, Function operation)
	{
		try
		{
			operation();
			return true;
		}
		catch (const std::exception& error)
		{
			status = error.what();
			return false;
		}
	}

	static void input(const char* label, number& value, float width)
	{
		ImGui::SetNextItemWidth(scaled(width));
		ImGui::InputScalar(label, ImGuiDataType_U64, &value);
	}

	static void continue_if_room(float width)
	{
		const auto right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + scaled(width) <= right)
			ImGui::SameLine();
	}

	// A source can exist without a clip. In that case id zero is a sentinel,
	// distinct from the mandatory (pattern=0, id=0) Backbone placement.
	const clip* sync_selection(const midi_editor& editor)
	{
		const auto& list = editor.playlist();
		if (!list.patterns.contains(selected_pattern))
			selected_pattern = 0;
		const clip* chosen = nullptr;
		for (const auto& item : list.clips)
		{
			if (item.pattern != selected_pattern)
				continue;
			if (!chosen)
				chosen = &item;
			if (item.id == selected_clip)
			{
				chosen = &item;
				break;
			}
		}
		selected_clip = chosen ? chosen->id : 0;
		placement current;
		if (chosen)
			current = {chosen->id, chosen->start, chosen->offset, chosen->length};
		if (current != original || !chosen)
		{
			drag = drag_kind::none;
			draft = original = current;
		}
		return chosen;
	}

	void draw_sources(midi_editor& editor, std::string& status, action& result)
	{
		if (ImGui::Button("New pattern"))
		{
			properties_id = 0;
			source_name = "Pattern " + std::to_string(editor.playlist().patterns.size() + 1);
			source_length = number(editor.get_ppqn()) * 4;
			ImGui::OpenPopup("Source");
		}
		ImGui::SameLine();
		if (ImGui::Button("Import MIDI"))
			result = action::import_midi;
		ImGui::SameLine();
		ImGui::Checkbox("Include events", &import_events);
		ImGui::SetItemTooltip("Include controllers, tempo, markers and other events when importing a pattern.");
		continue_if_room(360.f);
		ImGui::BeginDisabled(!selected_pattern);
		if (ImGui::Button("Export pattern"))
			result = action::export_midi;
		ImGui::SameLine();
		if (ImGui::Button("Properties"))
		{
			properties_id = selected_pattern;
			const auto& source = editor.playlist().patterns.at(properties_id);
			source_name = source.name;
			source_length = source.length;
			ImGui::OpenPopup("Source");
		}
		ImGui::SameLine();
		if (ImGui::Button("Edit notes"))
			result = action::edit;
		ImGui::SetItemTooltip("Edit the source in the piano roll. Changes affect every linked clip.");
		ImGui::EndDisabled();
		continue_if_room(280.f);
		const bool trimmed = editor.backbone_trimmed();
		ImGui::TextColored(trimmed ? ImVec4(1.f, .72f, .35f, 1.f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled),
		    "Backbone edits are baked on save");
		ImGui::SetItemTooltip("Backbone has no pattern tags. Saving discards its trimmed notes from the output.");

		if (ImGui::BeginPopup("Source"))
		{
			ImGui::TextUnformatted(properties_id ? "Pattern properties" : "New pattern");
			ImGui::SetNextItemWidth(scaled(230.f));
			ImGui::InputText("Name", &source_name);
			input("Length in ticks", source_length, 150.f);
			ImGui::BeginDisabled(source_name.empty() || !source_length);
			if (ImGui::Button(properties_id ? "Apply" : "Create") &&
			    apply(status, [&]
			{
				if (properties_id)
					editor.update_pattern(properties_id, source_name, source_length);
				else
				{
					select_source(editor.create_pattern(source_name, source_length));
				}
			}))
				ImGui::CloseCurrentPopup();
			ImGui::EndDisabled();
			ImGui::SameLine();
			if (ImGui::Button("Cancel"))
				ImGui::CloseCurrentPopup();
			if (properties_id)
			{
				ImGui::SameLine();
				if (ImGui::Button("Delete pattern..."))
					ImGui::OpenPopup("Delete source");
				if (ImGui::BeginPopup("Delete source"))
				{
					ImGui::TextUnformatted("Remove this pattern and all its clips?");
					if (ImGui::Button("Delete") && apply(status, [&] { editor.remove_pattern(properties_id); }))
					{
						selected_pattern = selected_clip = 0;
						ImGui::CloseCurrentPopup();
					}
					ImGui::SameLine();
					if (ImGui::Button("Keep"))
						ImGui::CloseCurrentPopup();
					ImGui::EndPopup();
				}
				if (!editor.playlist().patterns.contains(properties_id))
					ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}

	void commit(midi_editor& editor, std::string& status)
	{
		if (draft != original &&
		    !apply(status, [&] { editor.update_clip(draft.id, draft.start, draft.offset, draft.length); }))
			draft = original;
	}

	void draw_inspector(midi_editor& editor, std::string& status)
	{
		const bool placed = sync_selection(editor) != nullptr;
		ImGui::BeginDisabled(!selected_pattern);
		if (ImGui::Button("Place"))
			apply(status, [&] { selected_clip = editor.place_pattern(selected_pattern, cursor); });
		ImGui::SetItemTooltip(
		    "Place the selected pattern at tick %llu. Click the grid to set the insertion point.", cursor);
		ImGui::SameLine();
		ImGui::BeginDisabled(!placed);
		// A fully covered clip has no exposed hit target on the timeline.
		ImGui::SetNextItemWidth(scaled(102.f));
		const auto current = placed ? "Clip #" + std::to_string(selected_clip) : "No clip";
		if (ImGui::BeginCombo("##Clip", current.c_str()))
		{
			for (const auto& item : editor.playlist().clips)
			{
				if (item.pattern != selected_pattern)
					continue;
				const auto label = "#" + std::to_string(item.id) + "   Start " + std::to_string(item.start) +
				    "   Offset " + std::to_string(item.offset) + "   Length " +
				    std::to_string(editor.clip_duration(item));
				if (ImGui::Selectable(label.c_str(), item.id == selected_clip))
				{
					selected_clip = item.id;
					reveal = true;
				}
				if (item.id == selected_clip)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		ImGui::SetItemTooltip("Select a clip by start tick, including overlapping clips.");
		ImGui::SameLine();
		if (ImGui::Button("Duplicate"))
			apply(status, [&] { selected_clip = editor.duplicate_clip(selected_clip); });
		ImGui::SetItemTooltip("Append a linked copy of this slice.");
		ImGui::SameLine();
		if (ImGui::Button("Make unique"))
			apply(status, [&]
			{
				selected_pattern = editor.make_unique(selected_clip);
				reveal = true;
			});
		ImGui::SetItemTooltip("Give this clip its own editable copy of the pattern.");
		ImGui::SameLine();
		if (ImGui::Button("Remove"))
			apply(status, [&] { editor.remove_clip(selected_clip); });
		ImGui::SetItemTooltip("Remove only the selected clip. Keep its source for later use.");
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		continue_if_room(selected_pattern ? 471.f : 544.f);
		ImGui::BeginDisabled(!placed);
		input("Start", draft.start, 74.f);
		ImGui::SameLine();
		input("Offset", draft.offset, 68.f);
		ImGui::SameLine();
		input("Length", draft.length, 68.f);
		ImGui::SetItemTooltip("Ticks to play from the offset. Zero follows the source to its end.");
		ImGui::SameLine();
		ImGui::BeginDisabled(draft == original);
		if (ImGui::Button("Apply"))
			commit(editor, status);
		ImGui::EndDisabled();
		if (!selected_pattern)
		{
			ImGui::SameLine();
			if (ImGui::Button("Reset"))
				apply(status, [&] { editor.update_clip(0, 0, 0, 0); });
			ImGui::SetItemTooltip("Restore the full Backbone at tick zero.");
		}
		ImGui::EndDisabled();
	}

	// Round once on the song grid. Trim handles move the source boundary and
	// leave the opposite end of the clip anchored in song time.
	static number snapped_tick(double value, number snap)
	{
		const double step = double((std::max)(number(1), snap));
		value = std::round((std::max)(0., value) / step) * step;
		return value >= double(std::numeric_limits<number>::max()) ? std::numeric_limits<number>::max() : number(value);
	}

	void preview_drag(const midi_editor& editor, const clip& active, double delta, number snap)
	{
		const auto duration = editor.clip_duration(active);
		const auto end = original.start + duration;
		const auto source = editor.pattern_length(selected_pattern);
		draft = original;
		if (drag == drag_kind::move)
			draft.start = snapped_tick(double(original.start) + delta, snap);
		else if (drag == drag_kind::left && duration)
		{
			const auto earliest = original.start - (std::min)(original.start, original.offset);
			draft.start = std::clamp(snapped_tick(double(original.start) + delta, snap), earliest, end - 1);
			draft.offset = original.offset + draft.start - original.start;
			if (original.length)
				draft.length = end - draft.start;
		}
		else if (drag == drag_kind::right && source > original.offset)
		{
			const auto edge = (std::max)(original.start + 1, snapped_tick(double(end) + delta, snap));
			draft.length = edge - original.start;
			if (draft.length >= source - original.offset)
				draft.length = 0;
		}
	}

	void navigate_timeline(bool hovered, bool held, float left, float width, float row_height, double end)
	{
		const auto mouse = ImGui::GetMousePos();
		const bool released = ImGui::IsMouseReleased(ImGuiMouseButton_Middle);
		if (panning && ((!held && !released) || ImGui::IsKeyPressed(ImGuiKey_Escape) || !ImGui::IsMousePosValid()))
		{
			first_tick = pan_start;
			ImGui::SetScrollY(pan_scroll);
			panning = false;
			return;
		}
		if (drag != drag_kind::none || ImGui::IsMouseDown(ImGuiMouseButton_Left))
			return;
		if (hovered && held && ImGui::IsMouseClicked(ImGuiMouseButton_Middle))
		{
			panning = true;
			pan_anchor = mouse;
			pan_start = first_tick;
			pan_scroll = ImGui::GetScrollY();
		}
		if (panning)
		{
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
			first_tick = pan_start - (mouse.x - pan_anchor.x) * span / width;
			ImGui::SetScrollY(pan_scroll - (mouse.y - pan_anchor.y));
			if (released)
				panning = false;
		}
		else if (hovered)
		{
			// Limit the step to one page in short, user-resized playlists.
			const float page = std::clamp(std::floor(ImGui::GetWindowHeight() / row_height), 1.f, 3.f);
			const auto input = editor_navigation::wheel(page);
			if (input.vertical)
				ImGui::SetScrollY(ImGui::GetScrollY() - float(input.vertical) * row_height);
			editor_navigation::navigate_time(first_tick, span, (mouse.x - left) / width, input, 1., end * 2);
		}
		first_tick = std::clamp(first_tick, 0., (std::max)(0., end - span * .5));
	}

	void draw_timeline(midi_editor& editor, std::string& status, number snap, action& result)
	{
		const auto* active = sync_selection(editor);
		const auto& list = editor.playlist();
		const double beat = (std::max)(1., double(editor.get_ppqn()));
		double end = beat * 16;
		for (const auto& item : list.clips)
			end = (std::max)(end, double(item.start) + double(editor.clip_duration(item)) + beat * 2);
		if (span == 0)
			span = end;
		if (ImGui::SmallButton("Fit"))
		{
			first_tick = 0;
			span = end;
		}
		ImGui::SameLine();
		if (ImGui::SmallButton("-"))
			span *= 2;
		ImGui::SameLine();
		if (ImGui::SmallButton("+"))
			span *= .5;
		ImGui::SameLine();
		span = std::clamp(span, 1., end * 2);
		const double min_tick = 0, max_tick = (std::max)(end - span * .5, 0.);
		if (reveal && active)
			first_tick = double(active->start) - span * .1;
		first_tick = std::clamp(first_tick, 0., max_tick);
		ImGui::SetNextItemWidth((std::max)(scaled(56.f), ImGui::GetContentRegionAvail().x - scaled(255.f)));
		ImGui::SliderScalar("##Scroll", ImGuiDataType_Double, &first_tick, &min_tick, &max_tick, "Tick %.0f",
		    ImGuiSliderFlags_AlwaysClamp);
		ImGui::SameLine();
		ImGui::TextDisabled("Drag or trim | Alt skips snap");
		ImGui::SetItemTooltip("Wheel scrolls rows. Ctrl+wheel zooms at the pointer. Shift+wheel scrolls time. "
		    "Middle-drag pans both axes.");

		const float label = (std::min)(scaled(155.f), ImGui::GetContentRegionAvail().x * .32f);
		const float width = (std::max)(1.f, ImGui::GetContentRegionAvail().x - label - ImGui::GetStyle().ScrollbarSize);
		const float height = ImGui::GetTextLineHeight() + scaled(13.f);
		const auto origin = ImGui::GetCursorScreenPos();
		const float left = origin.x + label;
		auto* ruler = ImGui::GetWindowDrawList();
		ImGui::InvisibleButton("##Ruler", {label + width, ImGui::GetTextLineHeight()}, ImGuiButtonFlags_MouseButtonMiddle);
		editor_navigation::claim_wheel();
		const bool over_ruler = ImGui::IsItemHovered();
		const bool ruler_held = ImGui::IsItemActive();
		ImGui::SetItemTooltip("Q counts quarter notes. Ctrl+wheel zooms time. Shift+wheel scrolls time. Middle-drag pans.");

		// A new document reuses this ImGui child ID. Start at its first lane.
		if (reset_scroll)
		{
			ImGui::SetNextWindowScroll({-1.f, 0.f});
			reset_scroll = false;
		}
		if (ImGui::BeginChild("Lanes", {0, (std::max)(height, ImGui::GetContentRegionAvail().y)}, ImGuiChildFlags_None,
		        ImGuiWindowFlags_AlwaysVerticalScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			const auto top = ImGui::GetCursorScreenPos();
			const float bottom = top.y + height * float(list.patterns.size() + 1);
			// Keep navigation active in the space below the last source, too.
			const float grid_height = (std::max)(bottom - top.y, ImGui::GetWindowHeight());
			ImGui::InvisibleButton("##Grid", {width + label, grid_height},
			    ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
			editor_navigation::claim_wheel();
			const auto& io = ImGui::GetIO();
			const auto mouse = io.MousePos;
			const bool held = ImGui::IsItemActive();
			navigate_timeline(over_ruler || ImGui::IsItemHovered(), ruler_held || held, left, width, height, end);
			const bool hovered = ImGui::IsItemHovered() && !panning;
			const bool clicked = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

			// The ruler, clip hit tests and drag previews all use the updated time range.
			auto x_at = [&](double t)
			{
				return left + float((t - first_tick) / span) * width;
			};
			double step = beat;
			while (step / span * width < scaled(44.f))
				step *= 2;
			const auto grid_start = std::ceil(first_tick / step);
			const int columns = int(span / step) + 1;
			ruler->AddText(origin, ImGui::GetColorU32(ImGuiCol_TextDisabled), "SOURCE / USES");
			for (int i = 0; i < columns; ++i)
			{
				const auto t = (grid_start + i) * step;
				const auto text = "Q" + std::to_string(snapped_tick(t / beat + 1, 1));
				if (x_at(t) + ImGui::CalcTextSize(text.c_str()).x < left + width)
					ruler->AddText({x_at(t), origin.y}, ImGui::GetColorU32(ImGuiCol_TextDisabled), text.c_str());
			}

			if (drag != drag_kind::none &&
			    (!active || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
			        (!held && !ImGui::IsMouseReleased(ImGuiMouseButton_Left))))
			{
				drag = drag_kind::none;
				draft = original;
			}
			if (drag != drag_kind::none && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
				preview_drag(editor, *active, (mouse.x - drag_x) * span / width, io.KeyAlt ? 1 : snap);
			auto* draw = ImGui::GetWindowDrawList();
			const auto low = draw->GetClipRectMin(), high = draw->GetClipRectMax();
			std::map<number, std::vector<const clip*>> rows;
			for (const auto& item : list.clips)
				if (&item != active)
					rows[item.pattern].push_back(&item);
			if (active)
				rows[active->pattern].push_back(active);

			const clip preview{draft.id, selected_pattern, draft.start, draft.offset, draft.length, {}};
			int row = 0;
			auto lane = [&](number id, const std::string& name)
			{
				const float y = top.y + float(row++) * height;
				if (reveal && selected_pattern == id)
					ImGui::SetScrollFromPosY(y + height * .5f - ImGui::GetWindowPos().y);
				if (y + height < low.y || y > high.y)
					return;
				const auto& clips = rows[id];
				const bool over = hovered && mouse.y >= y && mouse.y < y + height;
				const bool selected = id == selected_pattern;
				const auto row_color = selected ? ImGuiCol_Header : over ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg;
				draw->AddRectFilled({top.x, y}, {left + width, y + height - 1}, ImGui::GetColorU32(row_color, .65f));
				const auto ink = ImGui::GetColorU32(ImGuiCol_Text);
				const auto faded = ImGui::GetColorU32(ImGuiCol_TextDisabled);
				const auto count = std::to_string(clips.size());
				const float count_x = left - ImGui::CalcTextSize(count.c_str()).x - scaled(7.f);
				draw->PushClipRect({top.x, y}, {count_x - scaled(4.f), y + height}, true);
				draw->AddText({top.x + scaled(5.f), y + scaled(6.f)}, ink, name.c_str());
				draw->PopClipRect();
				draw->AddText({count_x, y + scaled(6.f)}, faded, count.c_str());
				if (over && mouse.x < left)
					ImGui::SetTooltip(
					    "%s | %llu ticks | %zu clips", name.c_str(), editor.pattern_length(id), clips.size());
				for (int i = 0; i < columns; ++i)
				{
					const float x = x_at((grid_start + i) * step);
					if (x <= left + width)
						draw->AddLine({x, y}, {x, y + height}, ImGui::GetColorU32(ImGuiCol_Border));
				}
				const clip* hit = nullptr;
				drag_kind edge = drag_kind::move;
				ImVec4 tone(.30f, .40f, .51f, 1.f);
				if (id)
					ImGui::ColorConvertHSVtoRGB(
					    std::fmod(float(id % 1000) * .618034f, 1.f), .60f, .60f, tone.x, tone.y, tone.z);
				for (const auto* item : clips)
				{
					const auto& shown = item == active && drag != drag_kind::none ? preview : *item;
					const auto duration = editor.clip_duration(shown);
					const float a = x_at(double(shown.start)), b = x_at(double(shown.start) + double(duration));
					if (b < left || a >= left + width)
						continue;
					const float x0 = (std::max)(left, a);
					const float x1 = (std::min)(left + width, (std::max)(x0 + scaled(3.f), b));
					const ImVec2 p(x0, y + scaled(2.f)), q(x1, y + height - scaled(3.f));
					const bool under = over && mouse.x >= x0 && mouse.x < x1;
					if (under)
					{
						hit = item;
						const float handle = (std::min)(scaled(6.f), (x1 - x0) * .22f);
						edge = mouse.x - a < handle ? drag_kind::left
						    : b - mouse.x < handle  ? drag_kind::right
						                            : drag_kind::move;
					}
					draw->AddRectFilled(p, q, ImGui::GetColorU32(tone), scaled(3.f));
					if (item == active || under)
						draw->AddRect(p, q, item == active ? IM_COL32(255, 208, 99, 255) : ink, scaled(3.f),
						    ImDrawFlags_None, scaled(1.5f));
					if (x1 - x0 > scaled(22.f))
					{
						const auto text = (shown.offset ? "+" + std::to_string(shown.offset) + "  " : "") + name;
						draw->PushClipRect(p, q, true);
						draw->AddText({x0 + scaled(7.f), y + scaled(6.f)}, ink, text.c_str());
						draw->PopClipRect();
					}
				}
				if (hit && drag == drag_kind::none)
				{
					ImGui::SetMouseCursor(
					    edge == drag_kind::move ? ImGuiMouseCursor_ResizeAll : ImGuiMouseCursor_ResizeEW);
					ImGui::SetTooltip("%s | Start %llu | Offset %llu | Length %llu", name.c_str(), hit->start,
					    hit->offset, editor.clip_duration(*hit));
				}
				if (over && clicked)
				{
					selected_pattern = id;
					selected_clip = hit ? hit->id : 0;
					sync_selection(editor);
					if (id && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
						result = action::edit;
					else if (hit)
					{
						draft = original;
						drag = edge;
						drag_x = mouse.x;
					}
					else if (mouse.x >= left)
						cursor = snapped_tick(first_tick + (mouse.x - left) / width * span, io.KeyAlt ? 1 : snap);
				}
			};
			lane(0, "Backbone");
			for (const auto& [id, source] : list.patterns)
				lane(id, source.name);
			reveal = false;
			const float x = x_at(double(cursor));
			if (x >= left && x < left + width)
				draw->AddLine({x, top.y}, {x, bottom}, IM_COL32(140, 232, 255, 220), scaled(1.5f));
			if (drag != drag_kind::none && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
			{
				drag = drag_kind::none;
				commit(editor, status);
			}
		}
		ImGui::EndChild();
	}
};
}
