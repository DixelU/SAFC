#define NOMINMAX
#include <Windows.h>

#include "meta_event_editor.h"
#include "folded_theme.h"
#include "widgets.h"

#include <imgui_stdlib.h>

#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>

namespace safc::imgui_ui
{
namespace
{
using event = midi_editor::meta_event;
using byte = std::uint8_t;
constexpr struct
{
	byte code;
	const char* name;
} types[] = {{0x01, "Text"}, {0x02, "Copyright"}, {0x03, "Track name"}, {0x04, "Instrument name"}, {0x05, "Lyric"},
    {0x06, "Marker"}, {0x07, "Cue point"}, {0x08, "Program name"}, {0x09, "Device name"}, {0x51, "Tempo"},
    {0x58, "Time signature"}, {0x59, "Key signature"}, {0x00, "Sequence number"}, {0x20, "Channel prefix"},
    {0x21, "MIDI port"}, {0x54, "SMPTE offset"}, {0x7F, "Sequencer specific"}};
constexpr const char* keys[2][15] = {
    {"Cb", "Gb", "Db", "Ab", "Eb", "Bb", "F", "C", "G", "D", "A", "E", "B", "F#", "C#"},
    {"Ab", "Eb", "Bb", "F", "C", "G", "D", "A", "E", "B", "F#", "C#", "G#", "D#", "A#"}};
constexpr const char* custom = "Other (hex)";

const char* type_name(byte code)
{
	for (const auto& item : types)
		if (item.code == code)
			return item.name;
	return custom;
}

bool is_text(byte type)
{
	return type >= 1 && type <= 9;
}

bool needs_hex(const event& value)
{
	const auto& data = value.data;
	if (value.validation_error() || type_name(value.type) == custom)
		return true;
	if (value.type == 0x58 && data[1] > 30)
		return true;
	// Preserve embedded zeroes and legacy encodings instead of letting an
	// ImGui text field truncate or replace unrepresentable bytes.
	return is_text(value.type) && !data.empty() &&
	    (std::find(data.begin(), data.end(), 0) != data.end() ||
	        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(data.data()),
	            int(data.size()), nullptr, 0));
}

std::string hex_bytes(std::span<const byte> data)
{
	constexpr char digits[] = "0123456789ABCDEF";
	std::string result;
	result.reserve(data.size() * 3);
	for (const auto b : data)
	{
		if (!result.empty())
			result += ' ';
		result += digits[b >> 4];
		result += digits[b & 15];
	}
	return result;
}

double tempo_bpm(const std::vector<byte>& data)
{
	return 60000000. / ((data[0] << 16) | (data[1] << 8) | data[2]);
}

std::string preview(const event& value)
{
	const auto& d = value.data;
	if (is_text(value.type))
	{
		const auto size = std::min<std::size_t>(d.size(), 100);
		std::string line(d.begin(), d.begin() + size);
		for (auto& c : line)
			if (static_cast<byte>(c) < 32)
				c = ' ';
		return line + (size < d.size() ? "..." : "");
	}
	if (!needs_hex(value))
	{
		if (value.type == 0x51)
		{
			char label[48];
			std::snprintf(label, sizeof(label), "%.6g BPM", tempo_bpm(d));
			return label;
		}
		if (value.type == 0x58)
			return std::to_string(d[0]) + "/" + std::to_string(1 << d[1]);
		if (value.type == 0x59)
			return std::string(keys[d[1]][int(std::int8_t(d[0])) + 7]) + (d[1] ? " minor" : " major");
	}
	const auto size = std::min<std::size_t>(d.size(), 16);
	return hex_bytes(std::span(d).first(size)) + (size < d.size() ? " ..." : "");
}
}

void meta_event_editor::select(int row, midi_editor::tick_type start)
{
	error.clear();
	selected = row;
	const event empty{start, 0x06, {}};
	const auto& value = row < 0 ? empty : rows[row];
	tick = value.tick;
	type = value.type;
	raw = needs_hex(value);
	const auto& data = value.data;
	text.clear();
	bpm = 120.;
	numerator = denominator = 4;
	clocks = 24;
	thirty_seconds = 8;
	key = 7;
	mode = 0;
	if (!raw && is_text(type))
		text.assign(data.begin(), data.end());
	else if (!raw && type == 0x51)
		bpm = tempo_bpm(data);
	else if (!raw && type == 0x58)
	{
		numerator = data[0];
		denominator = 1 << data[1];
		clocks = data[2];
		thirty_seconds = data[3];
	}
	else if (!raw && type == 0x59)
	{
		key = int(std::int8_t(data[0])) + 7;
		mode = data[1];
	}
	else
		text = hex_bytes(data);
}

const char* meta_event_editor::encode(event& value) const
{
	value = {tick, type, {}};
	auto& data = value.data;
	if (!raw && is_text(type))
		data.assign(text.begin(), text.end());
	else if (!raw && type == 0x51)
	{
		if (!std::isfinite(bpm) || bpm < 60000000. / 0xFFFFFF || bpm > 60000000.)
			return "Enter a tempo between 3.576279 and 60,000,000 BPM.";
		const auto us = std::lround(60000000. / bpm);
		data = {byte(us >> 16), byte(us >> 8), byte(us)};
	}
	else if (!raw && type == 0x58)
	{
		if (numerator < 1 || numerator > 255 || denominator < 1 || !std::has_single_bit(unsigned(denominator)))
			return "Use a numerator from 1 to 255 and a power of two for the denominator.";
		if (clocks < 0 || clocks > 255 || thirty_seconds < 0 || thirty_seconds > 255)
			return "Clocks and 32nd notes must each be between 0 and 255.";
		data = {byte(numerator), byte(std::countr_zero(unsigned(denominator))), byte(clocks), byte(thirty_seconds)};
	}
	else if (!raw && type == 0x59)
		data = {byte(key - 7), byte(mode)};
	else
	{
		for (std::size_t i = 0; i < text.size();)
		{
			if (std::isspace(static_cast<unsigned char>(text[i])))
			{
				++i;
				continue;
			}
			byte b = 0;
			if (i + 2 > text.size() ||
			    std::from_chars(text.data() + i, text.data() + i + 2, b, 16).ptr != text.data() + i + 2)
				return "Enter two hex digits per byte, for example 00 7F FF.";
			data.push_back(b);
			i += 2;
		}
	}
	return value.validation_error();
}

void meta_event_editor::draw_fields()
{
	ImGui::SetNextItemWidth(scaled(155));
	ImGui::InputScalar("Tick", ImGuiDataType_U64, &tick);
	ImGui::SameLine();
	ImGui::SetNextItemWidth(scaled(203));
	if (ImGui::BeginCombo("Type", raw ? custom : type_name(type)))
	{
		for (const auto& item : types)
		{
			const bool current = !raw && type == item.code;
			if (ImGui::Selectable(item.name, current) && !current)
			{
				if (raw || !is_text(type) || !is_text(item.code))
					text.clear();
				type = item.code;
				raw = false;
				error.clear();
			}
			if (current)
				ImGui::SetItemDefaultFocus();
		}
		if (ImGui::Selectable(custom, raw) && !raw)
		{
			event value;
			if (!encode(value))
				text = hex_bytes(value.data);
			raw = true;
			error.clear();
		}
		ImGui::EndCombo();
	}
	if (raw)
	{
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(62));
		ImGui::InputScalar(
		    "Hex type", ImGuiDataType_U8, &type, nullptr, nullptr, "%02X", ImGuiInputTextFlags_CharsHexadecimal);
	}

	if (!raw && type == 0x51)
	{
		ImGui::SetNextItemWidth(scaled(180));
		ImGui::InputDouble("BPM", &bpm, 0, 0, "%.6f");
	}
	else if (!raw && type == 0x58)
	{
		ImGui::SetNextItemWidth(scaled(80));
		ImGui::InputInt("Numerator", &numerator, 0);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(80));
		ImGui::InputInt("Denominator", &denominator, 0);
		ImGui::SetNextItemWidth(scaled(80));
		ImGui::InputInt("Clocks per click", &clocks, 0);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(80));
		ImGui::InputInt("32nds per quarter", &thirty_seconds, 0);
	}
	else if (!raw && type == 0x59)
	{
		ImGui::SetNextItemWidth(scaled(95));
		ImGui::Combo("Key", &key, keys[mode], 15);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(scaled(125));
		ImGui::Combo("Mode", &mode, "Major\0Minor\0");
	}
	else
	{
		ImGui::TextUnformatted(!raw && is_text(type) ? "Text" : "Payload in hex (omit FF, type and length)");
		ImGui::InputTextMultiline("##payload", &text, ImVec2(-1, ImGui::GetTextLineHeight() * 3.5f));
	}
}

void meta_event_editor::draw_list()
{
	const auto height = std::max(scaled(120), ImGui::GetContentRegionAvail().y - scaled(210));
	if (!ImGui::BeginTable("##events", 3,
	        ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
	        {0, height}))
		return;
	ImGui::TableSetupScrollFreeze(0, 1);
	ImGui::TableSetupColumn("Tick", ImGuiTableColumnFlags_WidthFixed, scaled(120));
	ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, scaled(210));
	ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
	ImGui::TableHeadersRow();
	ImGuiListClipper clipper;
	clipper.Begin(int(rows.size()));
	if (reveal && selected >= 0)
		clipper.IncludeItemByIndex(selected);
	while (clipper.Step())
	{
		for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
		{
			const auto& value = rows[i];
			ImGui::PushID(i);
			ImGui::TableNextColumn();
			if (literal_selectable("##row", std::to_string(value.tick), i == selected,
			        ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_NoAutoClosePopups))
				select(i, 0);
			if (reveal && i == selected)
				ImGui::SetScrollHereY();
			ImGui::TableNextColumn();
			ImGui::Text("%02X  %s", unsigned(value.type), type_name(value.type));
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(preview(value).c_str());
			ImGui::PopID();
		}
	}
	reveal = false;
	if (rows.empty())
	{
		ImGui::TableNextColumn();
		ImGui::TextDisabled("No events");
	}
	ImGui::EndTable();
}

void meta_event_editor::refresh(midi_editor& document, int row)
{
	rows = document.get_meta_events(track);
	select(std::min(row, int(rows.size()) - 1), document.get_view_start_tick());
	reveal = true;
}

void meta_event_editor::open(midi_editor& document)
{
	track = document.get_active_track();
	refresh(document, 0);
	ImGui::OpenPopup("Meta events");
}

void meta_event_editor::draw(midi_editor& document)
{
	if (!ImGui::IsPopupOpen("Meta events"))
		return;
	const auto display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(
	    {std::min(scaled(760), display.x * .95f), std::min(scaled(590), display.y * .95f)}, ImGuiCond_Appearing);
	if (!ImGui::BeginPopupModal("Meta events", nullptr, ImGuiWindowFlags_NoSavedSettings))
		return;

	ImGui::SetNextItemWidth(std::max(scaled(160), ImGui::GetContentRegionAvail().x - scaled(310)));
	if (begin_literal_combo("##track", document.get_track_label(track)))
	{
		ImGuiListClipper clipper;
		clipper.Begin(document.get_track_count());
		clipper.IncludeItemByIndex(track);
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				ImGui::PushID(i);
				if (literal_selectable("##track", document.get_track_label(std::uint16_t(i)), i == track))
				{
					track = std::uint16_t(i);
					refresh(document, 0);
				}
				if (i == track)
					ImGui::SetItemDefaultFocus();
				ImGui::PopID();
			}
		}
		ImGui::EndCombo();
	}
	ImGui::SameLine();
	ImGui::TextDisabled("%zu events", rows.size());
	ImGui::SameLine();
	ImGui::BeginDisabled(!document.can_undo());
	if (ImGui::Button("Undo"))
	{
		document.undo();
		refresh(document, selected);
	}
	ImGui::EndDisabled();
	ImGui::SetItemTooltip("Undo the last edit in the MIDI editor.");
	ImGui::SameLine();
	ImGui::BeginDisabled(!document.can_redo());
	if (ImGui::Button("Redo"))
	{
		document.redo();
		refresh(document, selected);
	}
	ImGui::EndDisabled();
	ImGui::SetItemTooltip("Redo the last edit in the MIDI editor.");

	draw_list();
	if (ImGui::Button("New event"))
		select(-1, document.get_view_start_tick());
	ImGui::SameLine();
	ImGui::BeginDisabled(selected < 0);
	if (ImGui::Button("Delete") && document.edit_meta_event(track, selected, std::nullopt))
		refresh(document, selected);
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::TextDisabled("End of track is automatic.");

	draw_fields();
	if (ImGui::Button(selected < 0 ? "Add event" : "Apply changes"))
	{
		event value;
		if (auto reason = encode(value))
			error = reason;
		else
		{
			const bool adding = selected < 0;
			const auto row = adding ? std::nullopt : std::optional<std::size_t>(selected);
			int next = selected;
			if (adding || rows[selected].tick != value.tick)
			{
				const auto end = std::upper_bound(
				    rows.begin(), rows.end(), value.tick, [](auto t, const event& e) { return t < e.tick; });
				next = int(end - rows.begin()) - (!adding && rows[selected].tick < value.tick);
			}
			if (document.edit_meta_event(track, row, std::move(value)))
				refresh(document, next);
			else if (document.is_pattern_draft())
				error = "No change. Track names and SAFC records belong to the song.";
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Close") ||
	    (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::GetIO().WantTextInput &&
	        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)))
	{
		ImGui::CloseCurrentPopup();
		*this = {};
	}
	if (!error.empty())
	{
		ImGui::SameLine();
		ImGui::TextWrapped("%s", error.c_str());
	}
	ImGui::EndPopup();
}
}
