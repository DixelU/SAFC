#pragma once

#include "folded_theme.h"
#include "widgets.h"
#include "../SAFC_InnerModules/midi_editor.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <optional>
#include <string>
#include <vector>

namespace safc::imgui_ui
{
// The modal owns a snapshot in source order. Filtering never changes the
// indices sent to the model, even for identical messages at the same tick.
class pattern_event_transfer
{
	using tick = midi_editor::tick_type;
	using event = midi_editor::pattern_event;
	struct window
	{
		tick id, start, offset, duration;
	};
	struct endpoint
	{
		tick id = 0;
		std::size_t active = 0;
		std::vector<window> clips;
		std::vector<tick> starts, ends;

		void load(const midi_editor& editor, tick owner, tick preferred)
		{
			*this = {};
			id = owner;
			if (!id)
				return; // Backbone messages stay in song time, independent of its notes.
			for (const auto& c : editor.playlist().clips)
			{
				if (c.pattern != id)
					continue;
				if (c.id == preferred)
					active = clips.size();
				const auto length = editor.clip_duration(c);
				clips.push_back({c.id, c.start, c.offset, length});
				starts.push_back(c.offset);
				ends.push_back(c.offset + length);
			}
			std::sort(starts.begin(), starts.end());
			std::sort(ends.begin(), ends.end());
		}

		const window* chosen() const { return clips.empty() ? nullptr : &clips[active]; }

		std::size_t plays(tick t) const
		{
			if (!id)
				return 1;
			auto count = [t](const auto& points)
			{
				return std::upper_bound(points.begin(), points.end(), t) - points.begin();
			};
			return std::size_t(count(starts) - count(ends));
		}
	};

	endpoint from, to;
	std::vector<tick> owners;
	tick preferred_clip = 0, origin = 0, target = 0, limit = 0;
	tick begin = 0, end = 0;
	std::uint16_t track = midi_editor::all_tracks;
	int kind = 0, anchor = -1;
	bool range = false, copy = false, dirty = true;
	std::string error;
	std::vector<event> events;
	std::vector<bool> marked;
	std::vector<std::size_t> filtered, selection;
	std::size_t hidden = 0, invalid = 0, silent = 0, repeated = 0;
	bool tempo = false;

	enum category { all, control, tempo_change, bend, program, pressure, meta, sysex, other };
	static category classify(const event& ev)
	{
		if (ev.bytes.empty())
			return other;
		switch (ev.bytes[0] & 0xF0)
		{
			case 0xA0: case 0xD0: return pressure;
			case 0xB0: return control;
			case 0xC0: return program;
			case 0xE0: return bend;
			case 0xF0:
				if (ev.bytes[0] == 0xFF && ev.bytes.size() > 1)
					return ev.bytes[1] == 0x51 ? tempo_change : meta;
				if (ev.bytes[0] == 0xF0 || ev.bytes[0] == 0xF7)
					return sysex;
		}
		return other;
	}

	// Decode only visible rows. Text and binary previews are bounded even
	// when the source contains very large SysEx messages or lyrics.
	static std::string describe(const event& ev)
	{
		const auto& b = ev.bytes;
		const auto type = classify(ev);
		if (type == control && b.size() >= 3)
			return "CC " + std::to_string(b[1]) + "   value " + std::to_string(b[2]);
		if (type == program && b.size() >= 2)
			return "Program " + std::to_string(b[1]);
		if (type == bend && b.size() >= 3)
			return "Pitch bend " + std::to_string(b[1] + (b[2] << 7) - 8192);
		if (type == pressure && b.size() >= 2)
			return b.size() >= 3 ? "Key " + std::to_string(b[1]) + " pressure " + std::to_string(b[2])
			                     : "Channel pressure " + std::to_string(b[1]);
		char text[64];
		if (type == tempo_change || type == meta || type == sysex)
		{
			std::size_t i = type == sysex ? 1 : 2;
			while (i < b.size() && (b[i++] & 0x80)) {}
			if (type == tempo_change && b.size() - i == 3)
			{
				const int us = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2];
				if (!us)
					return "Tempo (invalid)";
				std::snprintf(text, sizeof(text), "Tempo   %.6g BPM", 60000000. / us);
				return text;
			}
			if (type == meta && b[1] >= 1 && b[1] <= 9)
			{
				static constexpr const char* names[] = {"", "Text", "Copyright", "Track", "Instrument",
					"Lyric", "Marker", "Cue", "Program name", "Device"};
				std::string label = std::string(names[b[1]]) + "   ";
				for (auto stop = (std::min)(b.size(), i + 80); i < stop; ++i)
					label += b[i] < 32 ? ' ' : char(b[i]);
				return label + (i < b.size() ? "..." : "");
			}
			if (type == meta && b[1] == 0x58 && b.size() - i >= 2 && b[i + 1] <= 30)
				return "Time signature " + std::to_string(b[i]) + "/" + std::to_string(1u << b[i + 1]);
			if (type == sysex)
				std::snprintf(text, sizeof(text), "SysEx   %zu bytes  ", b.size() - i);
			else
				std::snprintf(text, sizeof(text), "Meta FF %02X   %zu bytes  ", unsigned(b[1]), b.size() - i);
			std::string label = text;
			for (auto stop = (std::min)(b.size(), i + 10); i < stop; ++i)
			{
				std::snprintf(text, sizeof(text), " %02X", unsigned(b[i]));
				label += text;
			}
			return label + (i < b.size() ? " ..." : "");
		}
		return "MIDI event   " + std::to_string(b.size()) + " bytes";
	}

	std::optional<tick> mapped(tick t) const
	{
		if (target >= origin)
		{
			const auto delta = target - origin;
			if (delta > INT64_MAX || t > INT64_MAX - delta)
				return {};
			t += delta;
		}
		else if (t >= origin - target)
			t -= origin - target;
		else
			return {};
		if (to.id && t >= limit)
			return {};
		return t;
	}

	void align_clips()
	{
		const auto* a = from.chosen();
		const auto* b = to.chosen();
		origin = target = 0;
		if ((!from.id || a) && (!to.id || b))
		{
			const auto song = (std::max)(a ? a->start : tick(0), b ? b->start : tick(0));
			origin = a ? a->offset + (song - a->start) : song;
			target = b ? b->offset + (song - b->start) : song;
		}
		dirty = true;
	}

	// Independent copies of a cropped clip start at local tick zero. Map
	// that point to the original source, regardless of the song placement.
	std::optional<std::pair<tick, tick>> variant_origins(const midi_editor& editor) const
	{
		const auto& pairs = editor.playlist().mismatches;
		if (const auto it = pairs.find(from.id); it != pairs.end() && it->second.original == to.id)
			return std::pair<tick, tick>{0, it->second.offset};
		if (const auto it = pairs.find(to.id); it != pairs.end() && it->second.original == from.id)
			return std::pair<tick, tick>{it->second.offset, 0};
		return {};
	}

	void filter()
	{
		filtered.clear();
		for (std::size_t i = 0; i < events.size(); ++i)
		{
			const auto& e = events[i];
			if ((track == midi_editor::all_tracks || track == e.track) && (!kind || classify(e) == kind) &&
				(!range || (begin <= e.tick && e.tick < end)))
				filtered.push_back(i);
		}
		anchor = -1;
		dirty = true;
	}

	void refresh(const midi_editor& editor)
	{
		events = editor.pattern_events(from.id);
		marked.assign(events.size(), false);
		range = false;
		begin = 0;
		end = events.empty() ? 1 : (std::min)(events.back().tick, UINT64_MAX - 1) + 1;
		filter();
	}

	static std::string name(const midi_editor& editor, tick id)
	{
		if (!id)
			return "Backbone (song ticks)";
		const auto& p = editor.playlist().patterns.at(id);
		return "#" + std::to_string(id) + "   " + p.name;
	}

	static std::string clip_name(const window& c)
	{
		return "Clip #" + std::to_string(c.id) + "   Start " + std::to_string(c.start) + "   Offset " +
			std::to_string(c.offset) + "   Length " + std::to_string(c.duration);
	}

	void choose_endpoint(const midi_editor& editor, endpoint& side, const endpoint& opposite)
	{
		const bool source = &side == &from;
		const auto label = source ? "From" : "To";
		ImGui::PushID(label);
		if (side.id)
			ImGui::TextDisabled("%s   |   Ticks 0 to %llu", label, editor.pattern_length(side.id) - 1);
		else
			ImGui::TextDisabled("%s   |   Song timeline", label);
		ImGui::SetNextItemWidth(-1);
		if (begin_literal_combo("##source", name(editor, side.id)))
		{
			for (auto id : owners)
			{
				if (id == opposite.id)
					continue;
				ImGui::PushID(std::to_string(id).c_str());
				if (literal_selectable("##item", name(editor, id), side.id == id) && side.id != id)
				{
					side.load(editor, id, preferred_clip);
					if (source)
						refresh(editor);
					if (const auto origins = variant_origins(editor))
						std::tie(origin, target) = *origins;
					else if (from.id && to.id)
						origin = target = 0;
					else
						align_clips();
					dirty = true;
				}
				if (side.id == id)
					ImGui::SetItemDefaultFocus();
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		if (!side.chosen())
			ImGui::TextDisabled("%s", side.id ? "Unplaced pattern" : "Independent of the Backbone note clip");
		else
		{
			ImGui::SetNextItemWidth(-1);
			if (ImGui::BeginCombo("##clip", clip_name(*side.chosen()).c_str()))
			{
				ImGuiListClipper rows;
				rows.Begin(int(side.clips.size()));
				rows.IncludeItemByIndex(int(side.active));
				while (rows.Step())
					for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i)
					{
						if (ImGui::Selectable(clip_name(side.clips[i]).c_str(), i == int(side.active)))
						{
							side.active = std::size_t(i);
							align_clips();
						}
						if (i == int(side.active))
							ImGui::SetItemDefaultFocus();
					}
				ImGui::EndCombo();
			}
			ImGui::SetItemTooltip("Choose a reference clip to align events in song time. All linked clips share the edit.");
		}
		ImGui::PopID();
	}

	static bool field(const char* label, tick& value)
	{
		ImGui::SetNextItemWidth(scaled(113));
		return ImGui::InputScalar(label, ImGuiDataType_U64, &value);
	}

	static void continue_if_room(float width)
	{
		const auto right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + scaled(width) <= right)
			ImGui::SameLine();
	}

	void timing(const midi_editor& editor)
	{
		if (ImGui::BeginTable("Endpoints", 2, ImGuiTableFlags_SizingStretchSame))
		{
			ImGui::TableNextColumn();
			choose_endpoint(editor, from, to);
			ImGui::TableNextColumn();
			choose_endpoint(editor, to, from);
			ImGui::EndTable();
		}
		if (ImGui::Button("Swap"))
		{
			std::swap(from, to);
			std::swap(origin, target);
			refresh(editor);
		}
		ImGui::SetItemTooltip("Reverse the transfer and clear the event selection.");
		ImGui::SameLine();
		ImGui::TextUnformatted("Source tick");
		ImGui::SameLine();
		dirty |= field("##origin", origin);
		ImGui::SameLine();
		ImGui::TextUnformatted("maps to");
		ImGui::SameLine();
		dirty |= field("##target", target);
		ImGui::SetItemTooltip("Events keep their spacing, tracks and channels. Destination ticks must fit the pattern.");
		continue_if_room(230);
		if (ImGui::Button("Same ticks"))
		{
			origin = target = 0;
			dirty = true;
		}
		ImGui::SameLine();
		ImGui::BeginDisabled((from.id && !from.chosen()) || (to.id && !to.chosen()));
		if (ImGui::Button("Align clips"))
			align_clips();
		ImGui::EndDisabled();
		ImGui::SetItemTooltip("Match the same song tick in the two reference clips.");
		if (const auto origins = variant_origins(editor))
		{
			continue_if_room(128);
			if (ImGui::Button("Align variant"))
			{
				std::tie(origin, target) = *origins;
				dirty = true;
			}
			ImGui::SetItemTooltip("Align the variant with its original slice as shown in Compare patterns.");
		}
		limit = to.id ? editor.pattern_length(to.id) : 0;
	}

	void filters(const midi_editor& editor)
	{
		ImGui::SetNextItemWidth(scaled(174));
		bool changed = ImGui::Combo("##type", &kind,
			"All events\0Controller (CC)\0Tempo\0Pitch bend\0Program change\0Aftertouch\0Other meta\0SysEx\0");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(170));
		if (begin_literal_combo("##track", track == midi_editor::all_tracks ? "All tracks" : editor.get_track_label(track)))
		{
			if (ImGui::Selectable("All tracks", track == midi_editor::all_tracks))
			{
				track = midi_editor::all_tracks;
				changed = true;
			}
			ImGuiListClipper rows;
			rows.Begin(editor.get_track_count());
			if (track != midi_editor::all_tracks)
				rows.IncludeItemByIndex(track);
			while (rows.Step())
				for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i)
				{
					ImGui::PushID(i);
					if (literal_selectable("##row", editor.get_track_label(std::uint16_t(i)), track == i))
					{
						track = std::uint16_t(i);
						changed = true;
					}
					if (track == i)
						ImGui::SetItemDefaultFocus();
					ImGui::PopID();
				}
			ImGui::EndCombo();
		}
		continue_if_room(480);
		changed |= ImGui::Checkbox("Range", &range);
		ImGui::BeginDisabled(!range);
		ImGui::SameLine();
		changed |= field("##begin", begin);
		ImGui::SetItemTooltip("First source tick, included.");
		ImGui::SameLine();
		ImGui::TextUnformatted("to");
		ImGui::SameLine();
		changed |= field("##end", end);
		ImGui::SetItemTooltip("End tick, excluded.");
		ImGui::EndDisabled();
		ImGui::SameLine();
		const auto* clip = from.id ? from.chosen() : to.chosen();
		ImGui::BeginDisabled(!clip);
		if (ImGui::Button("Clip range") && clip)
		{
			begin = from.id ? clip->offset : clip->start;
			end = begin + clip->duration;
			changed = range = true;
		}
		ImGui::EndDisabled();
		ImGui::SetItemTooltip("Show events in the reference clip, excluding its end tick.");
		if (changed)
			filter();
	}

	void draw_list()
	{
		if (ImGui::Button("Select filtered"))
		{
			for (auto i : filtered)
				marked[i] = true;
			dirty = true;
		}
		ImGui::SameLine();
		if (ImGui::Button("Clear selection"))
		{
			std::fill(marked.begin(), marked.end(), false);
			anchor = -1;
			dirty = true;
		}
		continue_if_room(405);
		ImGui::TextDisabled("%zu of %zu events   |   Click to toggle, Shift for a range", filtered.size(), events.size());
		const auto height = (std::max)(scaled(95), ImGui::GetContentRegionAvail().y - scaled(125));
		if (!ImGui::BeginTable("Events", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
				ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable, {0, height}))
			return;
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableSetupColumn("Source tick", ImGuiTableColumnFlags_WidthFixed, scaled(103));
		ImGui::TableSetupColumn("Target tick", ImGuiTableColumnFlags_WidthFixed, scaled(110));
		ImGui::TableSetupColumn("Plays", ImGuiTableColumnFlags_WidthFixed, scaled(58));
		ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthFixed, scaled(58));
		ImGui::TableSetupColumn("Ch", ImGuiTableColumnFlags_WidthFixed, scaled(35));
		ImGui::TableSetupColumn("Event", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableHeadersRow();
		ImGuiListClipper rows;
		rows.Begin(int(filtered.size()));
		while (rows.Step())
			for (int row = rows.DisplayStart; row < rows.DisplayEnd; ++row)
			{
				const auto i = filtered[row];
				const auto& e = events[i];
				const auto t = mapped(e.tick);
				const auto detail = describe(e);
				ImGui::PushID(row);
				ImGui::TableNextColumn();
				if (literal_selectable("##row", std::to_string(e.tick), marked[i],
					ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_NoAutoClosePopups))
				{
					const bool select = !marked[i];
					const auto a = ImGui::GetIO().KeyShift && anchor >= 0 ? anchor : row;
					for (int j = (std::min)(a, row); j <= (std::max)(a, row); ++j)
						marked[filtered[j]] = select;
					anchor = row;
					dirty = true;
				}
				ImGui::SetItemTooltip("%s\nSource tick %llu   |   Target tick %s", detail.c_str(), e.tick,
					t ? std::to_string(*t).c_str() : "out of range");
				ImGui::TableNextColumn();
				if (t)
					ImGui::Text("%llu", *t);
				else
					ImGui::TextColored({1.f,.72f,.35f,1.f}, "Out of range");
				ImGui::TableNextColumn();
				if (t)
					ImGui::Text("%zu", to.plays(*t));
				ImGui::TableNextColumn();
				ImGui::Text("%u", unsigned(e.track));
				ImGui::TableNextColumn();
				if (!e.bytes.empty() && e.bytes[0] < 0xF0)
					ImGui::Text("%u", 1u + (e.bytes[0] & 15u));
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(detail.c_str());
				ImGui::PopID();
			}
		if (filtered.empty())
		{
			ImGui::TableNextColumn();
			ImGui::TextDisabled("No events");
		}
		ImGui::EndTable();
	}

	void summarize()
	{
		if (!dirty)
			return;
		dirty = false;
		error.clear();
		selection.clear();
		invalid = silent = repeated = 0;
		tempo = false;
		for (std::size_t i = 0; i < events.size(); ++i)
		{
			if (!marked[i])
				continue;
			selection.push_back(i);
			tempo |= classify(events[i]) == tempo_change;
			const auto t = mapped(events[i].tick);
			if (!t)
				++invalid;
			else
			{
				const auto count = to.plays(*t);
				silent += count == 0;
				repeated += count > 1;
			}
		}
		hidden = selection.size();
		for (auto i : filtered)
			hidden -= marked[i];
	}

public:
	static constexpr const char* title = "Transfer events";

	void open(midi_editor& editor, tick selected_pattern, tick selected_clip = 0)
	{
		*this = {};
		owners.push_back(0);
		for (const auto& [id, source] : editor.playlist().patterns)
			owners.push_back(id);
		if (owners.size() < 2)
			return;
		preferred_clip = selected_clip;
		const auto dest = editor.playlist().patterns.contains(selected_pattern) ? selected_pattern : owners[1];
		to.load(editor, dest, preferred_clip);
		align_clips();
		refresh(editor);
		ImGui::OpenPopup(title);
	}

	void draw(midi_editor& editor, std::string& status)
	{
		if (!ImGui::IsPopupOpen(title))
			return;
		const auto display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowSize({(std::min)(scaled(945), display.x * .95f),
			(std::min)(scaled(640), display.y * .95f)}, ImGuiCond_Appearing);
		if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoSavedSettings))
			return;
		timing(editor);
		ImGui::Separator();
		filters(editor);
		draw_list();
		summarize();
		ImGui::TextColored(hidden || silent || repeated ? ImVec4(1.f, .72f, .35f, 1.f) : ImGui::GetStyleColorVec4(ImGuiCol_Text),
			"%zu selected   |   %zu hidden by filters   |   %zu unplayed   |   %zu repeated",
			selection.size(), hidden, silent, repeated);
		if (!error.empty() || invalid)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, {1.f,.72f,.35f,1.f});
			if (invalid)
				ImGui::TextWrapped("%zu selected events fall outside the destination. Adjust the ticks or selection.", invalid);
			else
				ImGui::TextWrapped("%s", error.c_str());
			ImGui::PopStyleColor();
		}
		else
		{
			if (copy)
				ImGui::TextWrapped("Copies can double messages where the originals still play.");
			else if (from.id)
				ImGui::TextWrapped("Moving removes the originals from all %zu linked source clips.", from.clips.size());
			else
				ImGui::TextWrapped("Moving removes the originals from the song timeline.");
			ImGui::TextDisabled("%s", tempo ? "Tempo changes affect the entire song." :
				"Plays counts target clips that include the event. Cropped clips can skip it.");
		}
		if (ImGui::RadioButton("Move", !copy)) copy = false;
		ImGui::SameLine();
		if (ImGui::RadioButton("Copy", copy)) copy = true;
		ImGui::SameLine();
		ImGui::BeginDisabled(selection.empty() || invalid != 0);
		bool close = false;
		if (ImGui::Button(copy ? "Copy selected" : "Move selected"))
		{
			try
			{
				editor.transfer_pattern_events(from.id, to.id, selection, origin, target, copy);
				status = std::string(copy ? "Copied " : "Moved ") + std::to_string(selection.size()) +
					(selection.size() == 1 ? " MIDI event." : " MIDI events.");
				close = true;
			}
			catch (const std::exception& failure)
			{
				error = failure.what();
			}
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button("Cancel") || close ||
			(ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::GetIO().WantTextInput &&
				!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)))
		{
			ImGui::CloseCurrentPopup();
			*this = {};
		}
		ImGui::EndPopup();
	}
};
}
