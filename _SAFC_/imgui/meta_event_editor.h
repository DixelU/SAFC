#pragma once

#include "../SAFC_InnerModules/midi_editor.h"

namespace safc::imgui_ui
{
// A modal owns one track's list while it is open. Only committed changes
// reach the document, through the same history as the piano roll.
class meta_event_editor
{
public:
	void open(midi_editor& document);
	void draw(midi_editor& document);

private:
	using event = midi_editor::meta_event;
	std::uint16_t track = 0;
	std::vector<event> rows;
	int selected = -1;
	bool reveal = false;

	midi_editor::tick_type tick = 0;
	std::uint8_t type = 0x06;
	bool raw = false;
	std::string text, error;
	double bpm = 120.;
	int numerator = 4, denominator = 4, clocks = 24, thirty_seconds = 8;
	int key = 7, mode = 0;

	void select(int row, midi_editor::tick_type start);
	void refresh(midi_editor& document, int row);
	void draw_list();
	void draw_fields();
	const char* encode(event& value) const;
};
}
