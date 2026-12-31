#pragma once

#include "editor_navigation.h"
#include "folded_theme.h"
#include "widgets.h"
#include "../SAFC_InnerModules/midi_editor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <string>
#include <vector>

namespace safc::imgui_ui
{
// All decisions are local to the modal until one command commits to song history.
struct pattern_compare
{
	static constexpr const char* title = "Compare patterns";

	void open(midi_editor& editor, std::uint64_t selected_pattern)
	{
		const auto& list = editor.playlist();
		if (list.patterns.size() < 2)
			return;
		auto pending = list.mismatches.begin();
		for (auto it = pending; it != list.mismatches.end(); ++it)
			if (it->first == selected_pattern || it->second.original == selected_pattern)
			{
				pending = it;
				if (it->first == selected_pattern)
					break;
			}
		if (pending != list.mismatches.end())
			choose(editor, pending->second.original, pending->first);
		else
		{
			const auto id = list.patterns.contains(selected_pattern) ? selected_pattern : list.patterns.begin()->first;
			auto other = list.patterns.begin();
			if (other->first == id)
				++other;
			choose(editor, id, other->first);
		}
		ImGui::OpenPopup(title);
	}

	void draw(midi_editor& editor, std::string& status)
	{
		if (!ImGui::IsPopupOpen(title))
			return;
		const auto display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowSize({std::min(scaled(1000.f), display.x * .96f),
			std::min(scaled(680.f), display.y * .95f)}, ImGuiCond_Appearing);
		if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoSavedSettings))
			return;
		select_pair(editor);
		if (ready)
		{
			filters(editor);
			roll(editor.get_ppqn());
			decisions(editor, status);
		}
		else if (ImGui::Button("Cancel"))
			close();
		if (!error.empty())
			ImGui::TextWrapped("%s", error.c_str());
		ImGui::EndPopup();
	}

private:
	using tick = midi_editor::tick_type;
	using note = midi_editor::piano_note;
	using difference = midi_editor::pattern_difference;
	using playlist = midi_editor::pattern_playlist;
	static constexpr ImU32 amber = IM_COL32(255, 184, 89, 255);
	static constexpr ImU32 aqua = IM_COL32(79, 220, 209, 255);
	static constexpr ImU32 grey = IM_COL32(130, 156, 178, 255);

	midi_editor::pattern_comparison comparison{};
	std::uint64_t original = 0, variant = 0;
	std::vector<std::uint8_t> take;
	std::vector<std::size_t> stacked;
	std::vector<std::uint16_t> tracks;
	std::size_t changes = 0, picked = 0;
	tick first = 0, last = 1;
	int low = 0, high = 127;
	std::uint16_t track = midi_editor::all_tracks;
	bool ready = false, preview = false, differences_only = false, relink = false, dragging = false;
	ImVec2 anchor;
	ImGuiMouseButton pan_button = -1;
	tick pan_first = 0;
	int pan_low = 0, pan_high = 0;
	double pitch_remainder = 0, time_remainder = 0;
	std::string error;

	void close()
	{
		ImGui::CloseCurrentPopup();
		*this = {};
	}

	static const note& representative(const difference& row)
	{
		return row.original ? *row.original : *row.variant;
	}

	void fit()
	{
		pitch_remainder = time_remainder = 0;
		first = comparison.offset;
		last = first + std::max<tick>(1, comparison.length);
		low = 127;
		high = 0;
		for (const auto& row : comparison.rows)
		{
			const auto& n = representative(row);
			if (track == midi_editor::all_tracks || track == n.track_index)
			{
				low = std::min(low, int(n.key));
				high = std::max(high, int(n.key));
			}
		}
		if (high < low)
			low = high = 60;
		const int margin = std::max(1, (12 - high + low) / 2);
		low = std::max(0, low - margin);
		high = std::min(127, high + margin);
	}

	void choose(midi_editor& editor, std::uint64_t a, std::uint64_t b)
	{
		*this = {};
		original = a;
		variant = b;
		try
		{
			comparison = editor.compare_patterns(a, b);
			take.resize(comparison.rows.size());
			std::vector<bool> used(midi_editor::all_tracks);
			for (const auto& row : comparison.rows)
			{
				used[representative(row).track_index] = true;
				if (!row.shared)
					++changes;
			}
			for (std::size_t i = 0; i < used.size(); ++i)
				if (used[i])
					tracks.push_back(std::uint16_t(i));
			fit();
			ready = true;
		}
		catch (const std::exception& ex)
		{
			error = ex.what();
		}
	}

	static std::string source_name(const playlist& list, std::uint64_t id)
	{
		const auto it = list.patterns.find(id);
		return "#" + std::to_string(id) + "  " + (it != list.patterns.end() ? it->second.name : "(missing)");
	}

	void select_pair(midi_editor& editor)
	{
		const auto& list = editor.playlist();
		const auto count = list.mismatches.size();
		const float space = ImGui::GetContentRegionAvail().x;
		const float width = std::max(scaled(115.f), (space - scaled(count ? 332.f : 189.f)) * .5f);
		auto source = [&](bool is_original)
		{
			const auto here = is_original ? original : variant;
			const auto other = is_original ? variant : original;
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(is_original ? amber : aqua), "%s",
				is_original ? "Original" : "Variant");
			ImGui::SameLine();
			ImGui::SetNextItemWidth(width);
			if (begin_literal_combo(is_original ? "##Original" : "##Variant", source_name(list, here)))
			{
				for (const auto& [id, item] : list.patterns)
				{
					ImGui::PushID(std::to_string(id).c_str());
					if (literal_selectable("##Source", source_name(list, id), id == here) && id != here)
					{
						// Picking the opposite source exchanges the two roles.
						const auto counterpart = id == other ? here : other;
						choose(editor, is_original ? id : counterpart, is_original ? counterpart : id);
					}
					if (id == here)
						ImGui::SetItemDefaultFocus();
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
			ImGui::SetItemTooltip("Changing sources clears your choices in this window.");
		};
		source(true);
		ImGui::SameLine();
		source(false);
		if (count)
		{
			ImGui::SameLine();
			ImGui::SetNextItemWidth(scaled(133.f));
			if (ImGui::BeginCombo("##Pending", ("Pending " + std::to_string(count)).c_str()))
			{
				for (const auto& [id, item] : list.mismatches)
				{
					const auto label = source_name(list, item.original) + "  /  " + source_name(list, id);
					ImGui::PushID(std::to_string(id).c_str());
					const bool current = id == variant && item.original == original;
					if (literal_selectable("##Pair", label, current) && !current)
						choose(editor, item.original, id);
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
		}
		if (ready)
		{
			const auto pending = list.mismatches.find(variant);
			const auto uses = [&](std::uint64_t id)
			{
				return std::size_t(std::count_if(list.clips.begin(), list.clips.end(),
					[&](const auto& c) { return c.pattern == id; }));
			};
			ImGui::Text("Original clips %zu    Variant clips %zu    Shared notes %zu    Changes %zu",
				uses(original), uses(variant), comparison.rows.size() - changes, changes);
			if (pending != list.mismatches.end() && pending->second.original == original &&
				(comparison.offset || comparison.length < editor.pattern_length(original)))
				ImGui::TextWrapped("Source ticks %llu to %llu. Changing a held note keeps its outside fragments "
					"and can retrigger the note at a cut.", comparison.offset, comparison.offset + comparison.length);
		}
	}

	void select(std::size_t i, bool value)
	{
		if (comparison.rows[i].shared || bool(take[i]) == value)
			return;
		take[i] = value;
		if (value)
			++picked;
		else
			--picked;
	}

	bool visible(const note& n) const
	{
		return (track == midi_editor::all_tracks || track == n.track_index) && n.key >= low && n.key <= high &&
			n.start_tick < last && n.end_tick > first;
	}

	void set_visible(bool value)
	{
		for (std::size_t i = 0; i < comparison.rows.size(); ++i)
		{
			const auto& row = comparison.rows[i];
			if ((row.original && visible(*row.original)) || (row.variant && visible(*row.variant)))
				select(i, value);
		}
	}

	void filters(const midi_editor& editor)
	{
		const auto all = midi_editor::all_tracks;
		ImGui::SetNextItemWidth(scaled(153.f));
		if (begin_literal_combo("##Tracks", track == all ? "All tracks" : editor.get_track_label(track)))
		{
			if (ImGui::Selectable("All tracks", track == all))
				track = all;
			ImGuiListClipper clipper;
			clipper.Begin(int(tracks.size()));
			while (clipper.Step())
				for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
				{
					ImGui::PushID(i);
					if (literal_selectable("##Track", editor.get_track_label(tracks[i]), track == tracks[i]))
						track = tracks[i];
					ImGui::PopID();
				}
			ImGui::EndCombo();
		}
		ImGui::SameLine();
		ImGui::TextUnformatted("Keys");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(52.f));
		ImGui::InputInt("##Low", &low, 0);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(52.f));
		ImGui::InputInt("##High", &high, 0);
		low = std::clamp(low, 0, 127);
		high = std::clamp(high, low, 127);
		ImGui::SameLine();
		ImGui::TextUnformatted("Ticks");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(99.f));
		ImGui::InputScalar("##First", ImGuiDataType_U64, &first);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(99.f));
		ImGui::InputScalar("##Last", ImGuiDataType_U64, &last);
		const tick end = comparison.offset + std::max<tick>(1, comparison.length);
		first = std::clamp(first, comparison.offset, end - 1);
		last = std::clamp(last, first + 1, end);
		ImGui::SameLine();
		if (ImGui::Button("Fit"))
			fit();
		ImGui::SameLine();
		ImGui::BeginDisabled(preview);
		ImGui::Checkbox("Changes only", &differences_only);
		if (ImGui::Button("Take visible"))
			set_visible(true);
		ImGui::SameLine();
		if (ImGui::Button("Keep visible"))
			set_visible(false);
		ImGui::SameLine();
		if (ImGui::Button("Reset choices"))
		{
			std::fill(take.begin(), take.end(), 0);
			picked = 0;
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::Checkbox("Preview result", &preview);
		ImGui::SameLine();
		ImGui::Text("%zu of %zu changes selected across all tracks", picked, changes);
		ImGui::TextDisabled("%s", preview ? "Merged preview. Clear Preview result to change the selection." :
			"Click to toggle. Drag to take variant changes. Alt-drag to keep originals. Grey notes are shared.");
		ImGui::SameLine();
		ImGui::TextDisabled("(?)");
		ImGui::SetItemTooltip("Wheel scrolls pitch. Shift+wheel scrolls time. Ctrl+wheel zooms time over notes "
			"or pitch over keys. Middle-drag pans both axes. Right-drag the keyboard to scroll pitch.");
	}

	static std::string describe(const difference& row)
	{
		const auto& n = representative(row);
		const auto detail = [](const note& value)
		{
			return std::to_string(value.start_tick) + "-" + std::to_string(value.end_tick) +
				" vel " + std::to_string(value.velocity);
		};
		auto text = "Track " + std::to_string(n.track_index) + "  ch " + std::to_string(n.channel + 1) +
			"  key " + std::to_string(n.key) + "    ";
		if (row.shared)
			return text + "Shared  " + detail(n);
		if (!row.original)
			return text + "Add  " + detail(n);
		if (!row.variant)
			return text + "Remove  " + detail(n);
		return text + detail(*row.original) + "  ->  " + detail(*row.variant);
	}

	void overlap_picker()
	{
		if (!ImGui::BeginPopup("Overlapping changes"))
			return;
		ImGui::Text("Choose among %zu changes", stacked.size());
		ImGui::BeginChild("##Stack", {scaled(625.f), std::min(scaled(250.f),
			ImGui::GetFrameHeightWithSpacing() * float(stacked.size()))});
		ImGuiListClipper clipper;
		clipper.Begin(int(stacked.size()));
		while (clipper.Step())
			for (int j = clipper.DisplayStart; j < clipper.DisplayEnd; ++j)
			{
				const auto i = stacked[j];
				bool checked = take[i];
				ImGui::PushID(j);
				if (ImGui::Checkbox(describe(comparison.rows[i]).c_str(), &checked))
					select(i, checked);
				ImGui::PopID();
			}
		ImGui::EndChild();
		if (ImGui::Button("Done"))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}

	// Apply a relative displacement before adding the source offset. A single
	// tick should still be addressable at the end of a very long score.
	void set_time(tick start, tick duration, double displacement)
	{
		const auto earliest = comparison.offset;
		const auto latest = earliest + std::max<tick>(1, comparison.length) - duration;
		const auto distance = tick(std::round(std::min(std::abs(displacement), double(comparison.length))));
		first = displacement < 0 ? start - std::min(distance, start - earliest) :
			start + std::min(distance, latest - earliest);
		first = std::clamp(first, earliest, latest);
		last = first + duration;
	}

	bool navigate(const ImVec2& left, const ImVec2& right)
	{
		const bool hovered = ImGui::IsItemHovered();
		if (hovered || ImGui::IsItemActive())
			editor_navigation::claim_wheel();
		if (dragging || (pan_button < 0 && ImGui::IsMouseDown(ImGuiMouseButton_Left)))
			return false;

		const auto mouse = ImGui::GetIO().MousePos;
		const bool keys = mouse.x < left.x && mouse.y >= left.y;
		const float width = right.x - left.x;
		const float key_height = (right.y - left.y) / (high - low + 1);
		if (hovered && pan_button < 0)
		{
			if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle))
				pan_button = ImGuiMouseButton_Middle;
			else if (keys && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
				pan_button = ImGuiMouseButton_Right;
			if (pan_button >= 0)
			{
				anchor = mouse;
				pan_first = first;
				pan_low = low;
				pan_high = high;
				pitch_remainder = time_remainder = 0;
			}
		}
		if (pan_button >= 0)
		{
			const bool released = ImGui::IsMouseReleased(pan_button);
			if (ImGui::IsKeyPressed(ImGuiKey_Escape) || (!released && !ImGui::IsItemActive()) ||
				!ImGui::IsMousePosValid())
			{
				set_time(pan_first, last - first, 0.);
				low = pan_low;
				high = pan_high;
				pan_button = -1;
				return true;
			}
			const bool both = pan_button == ImGuiMouseButton_Middle;
			ImGui::SetMouseCursor(both ? ImGuiMouseCursor_ResizeAll : ImGuiMouseCursor_ResizeNS);
			if (both)
				set_time(pan_first, last - first, (anchor.x - mouse.x) / width * double(last - first));
			low = pan_low;
			high = pan_high;
			editor_navigation::pan_keys(low, high, int(std::lround((mouse.y - anchor.y) / key_height)));
			if (released)
				pan_button = -1;
			return true;
		}
		if (!hovered)
			return false;

		auto input = editor_navigation::wheel();
		if (keys && input.zoom)
		{
			const int cursor = std::clamp(high - int((mouse.y - left.y) / key_height), low, high);
			editor_navigation::zoom_keys(low, high, cursor, input.zoom);
			input.zoom = 0;
			pitch_remainder = 0;
		}
		if (input.vertical)
		{
			pitch_remainder += input.vertical;
			const int shift = int(std::trunc(pitch_remainder));
			pitch_remainder -= shift;
			editor_navigation::pan_keys(low, high, shift);
			if ((low == 0 && pitch_remainder < 0) || (high == 127 && pitch_remainder > 0))
				pitch_remainder = 0;
		}
		if (input.zoom || input.scroll)
		{
			const auto length = std::max<tick>(1, comparison.length);
			const double fraction = std::clamp(double(mouse.x - left.x) / width, 0., 1.);
			double span = double(last - first);
			double delta = 0;
			editor_navigation::navigate_time(delta, span, fraction, input, 1., double(length));
			// Round toward the zoom direction so a two-tick view can still
			// reach one tick. Compensate for rounding at the cursor.
			const auto duration = input.zoom ? std::clamp(tick(input.zoom > 0 ? std::floor(span) : std::ceil(span)),
				tick(1), length) : last - first;
			delta += input.zoom ? fraction * (span - double(duration)) : time_remainder;
			set_time(first, duration, delta);
			time_remainder = input.zoom ? 0. : delta - std::round(delta);
			if ((first == comparison.offset && time_remainder < 0) ||
				(last == comparison.offset + length && time_remainder > 0))
				time_remainder = 0;
		}
		return false;
	}

	void roll(std::uint16_t ppqn)
	{
		const float footer = 2 * ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing() *
			(error.empty() ? 1.f : 2.f);
		const ImVec2 size(std::max(scaled(135.f), ImGui::GetContentRegionAvail().x),
			std::max(scaled(132.f), ImGui::GetContentRegionAvail().y - footer));
		const auto origin = ImGui::GetCursorScreenPos();
		const ImVec2 left(origin.x + scaled(50.f), origin.y + ImGui::GetTextLineHeightWithSpacing());
		const ImVec2 right(origin.x + size.x, origin.y + size.y);
		ImGui::InvisibleButton("##Difference roll", size, ImGuiButtonFlags_MouseButtonLeft |
			ImGuiButtonFlags_MouseButtonMiddle | ImGuiButtonFlags_MouseButtonRight);
		const bool panning = navigate(left, right);
		const float width = right.x - left.x;
		const float row_h = (right.y - left.y) / float(high - low + 1);
		const auto x_at = [&](tick t)
		{
			return left.x + width * float(double(std::clamp(t, first, last) - first) / double(last - first));
		};
		const auto& io = ImGui::GetIO();
		const auto mouse = io.MousePos;
		const bool hover = !panning && ImGui::IsItemHovered() && mouse.x >= left.x && mouse.y >= left.y;
		if (hover && !preview && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			anchor = mouse;
			dragging = true;
		}
		if (dragging && (ImGui::IsKeyPressed(ImGuiKey_Escape) || (!ImGui::IsItemActive() &&
			!ImGui::IsMouseReleased(ImGuiMouseButton_Left))))
			dragging = false;
		const bool released = dragging && ImGui::IsMouseReleased(ImGuiMouseButton_Left);
		const auto delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left);
		const bool box = dragging && (delta.x != 0.f || delta.y != 0.f);
		const ImVec2 begin(box ? std::min(mouse.x, anchor.x) : mouse.x, box ? std::min(mouse.y, anchor.y) : mouse.y);
		const ImVec2 end(box ? std::max(mouse.x, anchor.x) : mouse.x, box ? std::max(mouse.y, anchor.y) : mouse.y);
		if (released)
			stacked.clear();

		auto* draw = ImGui::GetWindowDrawList();
		draw->PushClipRect(origin, right, true);
		for (int key = low; key <= high; ++key)
		{
			const float y = left.y + row_h * (high - key);
			const bool black = (0x54A >> (key % 12)) & 1;
			draw->AddRectFilled({origin.x, y}, {left.x, y + row_h},
				black ? IM_COL32(31, 49, 63, 255) : IM_COL32(176, 192, 206, 255));
			draw->AddRectFilled({left.x, y}, {right.x, y + row_h},
				black ? IM_COL32(9, 24, 36, 255) : IM_COL32(14, 31, 45, 255));
			if (row_h >= ImGui::GetTextLineHeight() || (key % 12 == 0 && row_h * 12 >= ImGui::GetTextLineHeight()))
				draw->AddText({origin.x + scaled(4.f), y}, black ? IM_COL32_WHITE : IM_COL32(15, 33, 50, 255),
					std::to_string(key).c_str());
		}
		tick step = std::max<tick>(1, ppqn);
		const auto spacing = [&](tick t) { return width * double(t) / double(last - first); };
		while (step > 1 && spacing(step) > scaled(184.f))
			step /= 2;
		while (step < (last - first) && spacing(step) < scaled(80.f))
			step *= 2;
		for (tick t = first - first % step; t < last; t += step)
		{
			if (t < first)
				continue;
			const float x = x_at(t);
			draw->AddLine({x, left.y}, {x, right.y}, IM_COL32(48, 73, 91, 225));
			draw->AddText({x + 2, origin.y}, grey, std::to_string(t).c_str());
		}

		// Merge touching screen spans for dense rolls. Hit-testing still visits
		// each comparison row so coincident copies remain individually selectable.
		struct bar { float x0, x1; int key; };
		std::array<std::vector<bar>, 5> layers;
		std::size_t previous[5][128]{};
		std::size_t under = 0, hits = 0;
		for (std::size_t i = 0; i < comparison.rows.size(); ++i)
		{
			const auto& row = comparison.rows[i];
			if (row.shared && differences_only && !preview)
				continue;
			bool inside = false;
			auto paint = [&](const note& n, int layer)
			{
				if (!visible(n))
					return;
				auto& spans = layers[layer];
				auto& slot = previous[layer][n.key];
				const float x0 = std::min(x_at(n.start_tick), right.x - 1.f);
				const float x1 = std::max(x0 + 1.f, x_at(n.end_tick));
				if (slot && x0 <= spans[slot - 1].x1 && x0 >= spans[slot - 1].x0)
					spans[slot - 1].x1 = std::max(x1, spans[slot - 1].x1);
				else
				{
					spans.push_back({x0, x1, n.key});
					slot = spans.size();
				}
				const auto y = left.y + (high - n.key) * row_h;
				inside |= begin.x < x1 && end.x >= x0 && begin.y < y + row_h && end.y >= y;
			};
			if (row.shared)
				paint(representative(row), 0);
			else
			{
				if (row.original && (!preview || !take[i]))
					paint(*row.original, take[i] ? 1 : 3);
				if (row.variant && (!preview || take[i]))
					paint(*row.variant, take[i] ? 4 : 2);
			}
			if (!inside || row.shared)
				continue;
			under = i;
			++hits;
			if (released && box)
				select(i, !io.KeyAlt);
			else if (released)
				stacked.push_back(i);
		}
		const ImU32 colors[] = {grey, IM_COL32(117, 86, 53, 255), IM_COL32(32, 98, 102, 255), amber, aqua};
		for (int layer = 0; layer < 5; ++layer)
			for (const auto& span : layers[layer])
			{
				const auto y = left.y + (high - span.key) * row_h;
				const bool split = layer && !preview && row_h >= 4;
				const float top = split && layer % 2 == 0 ? y + row_h * .5f : y;
				const float height = split ? row_h * .5f : row_h;
				draw->AddRectFilled({span.x0, top}, {span.x1, top + std::max(1.f, height - 1.f)}, colors[layer]);
			}
		if (box)
		{
			draw->AddRectFilled(begin, end, IM_COL32(140, 217, 255, 48));
			draw->AddRect(begin, end, aqua);
		}
		else if (hover && hits)
		{
			if (hits > 1)
				ImGui::SetTooltip("%zu overlapping changes%s", hits, preview ? "" : "  |  Click to choose");
			else
				ImGui::SetTooltip("%s\n%s", describe(comparison.rows[under]).c_str(),
					take[under] ? "Take variant" : "Keep original");
		}
		draw->PopClipRect();
		if (released)
		{
			dragging = false;
			if (!box && stacked.size() == 1)
				select(stacked.front(), !take[stacked.front()]);
			else if (!box && stacked.size() > 1)
				ImGui::OpenPopup("Overlapping changes");
		}
		overlap_picker();
	}

	void decisions(midi_editor& editor, std::string& status)
	{
		const auto& list = editor.playlist();
		const auto it = list.mismatches.find(variant);
		const bool pending = it != list.mismatches.end() && it->second.original == original;
		ImGui::BeginDisabled(!comparison.events_match);
		ImGui::Checkbox("Relink variant clips", &relink);
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (!comparison.events_match)
			ImGui::TextDisabled("Only notes merge. Transfer matching events before relinking clips.");
		else
			ImGui::TextDisabled("%s", relink ? "Both sets of clips will use the original. The variant will be removed." :
				pending ? "Original clips update. The variant stays separate and pending." :
				"All original clips will update. The variant stays independent.");
		ImGui::BeginDisabled(!picked && !relink);
		const bool merge = ImGui::Button("Merge selected");
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!pending);
		const bool separate = ImGui::Button("Keep separate");
		ImGui::SetItemTooltip("Dismiss this mismatch and keep both patterns unchanged.");
		ImGui::EndDisabled();
		ImGui::SameLine();
		const bool cancel = ImGui::Button("Cancel");
		ImGui::SameLine();
		ImGui::TextDisabled("%s", relink && !picked ? "No changes selected. Relink using the unchanged original." :
			"Unselected changes keep the original notes. Undo from the song.");
		try
		{
			if (merge)
			{
				std::vector<std::size_t> selected;
				selected.reserve(picked);
				for (std::size_t i = 0; i < take.size(); ++i)
					if (take[i])
						selected.push_back(i);
				editor.merge_patterns(comparison, selected, relink);
				status = "Applied " + std::to_string(picked) + " changes to the original pattern." +
					(relink ? " Variant clips relinked." : " Variant kept separately.");
				close();
			}
			else if (separate)
			{
				editor.keep_patterns_separate(variant);
				status = "Kept the two patterns separate.";
				close();
			}
			else if (cancel)
				close();
		}
		catch (const std::exception& ex)
		{
			error = ex.what();
		}
	}
};
}
