#define NOMINMAX
#include <Windows.h>
#include "midi_editor_internal.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>
#include <utility>

struct midi_editor::editor_event_source::snapshot_data
{
	std::shared_ptr<const loaded_note_data> base;
	std::vector<piano_note> notes;
	std::vector<control_ev> controls;
	std::vector<std::pair<tick_type, std::uint32_t>> tempo;
	std::unordered_set<note_id_type> suppressed;
	std::uint16_t ppqn;
	tick_type max_tick = 0;

	snapshot_data(std::vector<piano_note>&& edits, std::vector<control_ev>&& events,
		std::vector<std::pair<tick_type, std::uint32_t>>&& tempos, std::uint16_t division,
		std::shared_ptr<const loaded_note_data> loaded, std::unordered_set<note_id_type> excluded)
		: base(loaded ? std::move(loaded) : std::make_shared<loaded_note_data>()),
		notes(std::move(edits)), controls(std::move(events)), tempo(std::move(tempos)),
		suppressed(std::move(excluded)), ppqn(division ? division : 480)
	{
		// Consecutive linked repeats often arrive in playback order already.
		if (!std::is_sorted(notes.begin(), notes.end()))
			std::sort(notes.begin(), notes.end());

		std::stable_sort(controls.begin(), controls.end(),
			[](const control_ev& a, const control_ev& b) { return a.tick < b.tick; });

		for (const auto& note : notes)
			max_tick = std::max(max_tick, note.end_tick);

		if (!controls.empty())
			max_tick = std::max(max_tick, controls.back().tick);

		for (std::size_t block = base->block_max_end.size(); block-- > 0;)
		{
			if (base->block_max_end[block] <= max_tick)
				continue;

			if (suppressed.empty())
			{
				max_tick = base->block_max_end[block];
				continue;
			}

			const auto end = std::min(base->notes.size(), (block + 1) * loaded_note_data::block_size);
			for (auto i = block * loaded_note_data::block_size; i < end; ++i)
			{
				if (!suppressed.count(base->notes[i].id))
					max_tick = std::max(max_tick, base->notes[i].end_tick);
			}
		}
	}
};

midi_editor::editor_event_source::editor_event_source(std::vector<piano_note>&& notes,
	std::vector<control_ev>&& controls,
	std::vector<std::pair<tick_type, std::uint32_t>>&& tempo,
	std::uint16_t ppqn, std::shared_ptr<const loaded_note_data> base,
	std::unordered_set<note_id_type> suppressed)
	: editor_event_source(std::make_shared<snapshot_data>(std::move(notes),
		std::move(controls), std::move(tempo), ppqn, std::move(base), std::move(suppressed)))
{
}

midi_editor::editor_event_source::editor_event_source(std::shared_ptr<const snapshot_data> data,
	std::optional<std::uint64_t> duration) :
	data_(std::move(data)),
	base_notes_(data_->base->notes),
	notes_(data_->notes),
	controls_(data_->controls),
	tempo_(data_->tempo),
	ppqn_(data_->ppqn),
	total_us_(0)
{
	total_us_ = duration ? *duration : us_at_tick_scan(data_->max_tick);
	rewind();
}

std::shared_ptr<midi_editor::editor_event_source> midi_editor::editor_event_source::fork_reader() const
{
	return std::shared_ptr<editor_event_source>(new editor_event_source(data_, total_us_));
}

std::uint64_t midi_editor::editor_event_source::total_duration_us() const
{
	return total_us_;
}

void midi_editor::editor_event_source::rewind()
{
	on_idx_ = 0;
	base_idx_ = 0;
	raw_idx_ = 0;
	off_heap_ = {};
	tempo_idx_ = 0;
	seg_tick_ = 0;
	seg_us_ = 0;
	cur_tempo_ = 500000; // 120 BPM until the first tempo event
	seek_state_.clear();
	seek_state_idx_ = 0;
	seek_held_notes_.clear();
	seek_held_idx_ = 0;
	seek_anchor_pending_ = false;
	seek_target_us_ = 0;
}

void midi_editor::editor_event_source::seek(std::uint64_t target_us)
{
	rewind();

	// First tick whose time is at/after the target (ceiling). Positioning
	// here means every event next() yields has time >= target_us, so the
	// parser's fast-forward completes on the very first one — no note is
	// ever pulled-and-skipped, even if the boundary tick holds millions.
	tick_type cross_tick = tick_at_us(target_us);
	if (us_at_tick_scan(cross_tick) < target_us)
		++cross_tick;

	on_idx_ = std::size_t(std::lower_bound(notes_.begin(), notes_.end(), cross_tick,
		[](const piano_note& note, tick_type t) { return note.start_tick < t; })
		- notes_.begin());
	base_idx_ = std::size_t(std::lower_bound(base_notes_.begin(), base_notes_.end(), cross_tick,
		[](const piano_note& note, tick_type t) { return note.start_tick < t; }) - base_notes_.begin());

	// Notes crossing the boundary must be re-struck. Without this, a view
	// beginning inside a long chord can be silent until the next note-on (or
	// forever). Only active polyphony is copied into this side buffer.
	for (std::size_t i = 0; i < on_idx_; ++i)
	{
		if (notes_[i].end_tick > cross_tick)
			seek_held_notes_.push_back(notes_[i]);
	}

	// Skip whole blocks of ended notes instead of scanning a huge prefix.
	for (std::size_t block = 0; block * loaded_note_data::block_size < base_idx_; ++block)
	{
		if (data_->base->block_max_end[block] <= cross_tick)
			continue;

		const auto end = std::min(base_idx_, (block + 1) * loaded_note_data::block_size);

		for (auto i = block * loaded_note_data::block_size; i < end; ++i)
		{
			if (base_notes_[i].end_tick > cross_tick && !data_->suppressed.count(base_notes_[i].id))
				seek_held_notes_.push_back(base_notes_[i]);
		}
	}

	std::sort(seek_held_notes_.begin(), seek_held_notes_.end());

	seek_held_idx_ = 0;
	seek_target_us_ = target_us;
	seek_anchor_pending_ = true;

	const std::size_t raw_target = std::size_t(std::lower_bound(
		controls_.begin(), controls_.end(), cross_tick,
		[](const control_ev& c, tick_type t) { return c.tick < t; })
		- controls_.begin());
	raw_idx_ = raw_target;

	// Reconstruct channel state at the seek point, emitted first by next()
	// during fast-forward. Same final synth state as replaying every event
	// below the target, without touching the dense note prefix. Held notes
	// are emitted separately at the seek boundary below.
	//
	// Absolute controllers (volume, pan, pitch bend, program, pressure,
	// aftertouch) collapse to their last value per channel/lane. RPN/NRPN
	// is different: Data Entry (CC6/38) has no meaning on its own — it acts
	// on the parameter currently selected by CC101/100 (RPN) or CC99/98
	// (NRPN). Latching those CC numbers independently and re-sorting by time
	// scrambles the select->data-entry order, so e.g. this file's ±12
	// semitone pitch-bend range (RPN 00,00 + CC6=12) never gets established
	// and every bend plays at the default ±2. Instead we track the selected
	// parameter as we scan, remember the last Data Entry written to *each*
	// parameter, and re-emit a correctly ordered block per parameter.
	auto is_rpn_cc = [](std::uint8_t cc)
	{
		return cc == 0x06 || cc == 0x26 || cc == 0x60 || cc == 0x61 ||
			cc == 0x62 || cc == 0x63 || cc == 0x64 || cc == 0x65;
	};

	struct rpn_param
	{
		std::uint8_t msb = 0, lsb = 0, data_msb = 0, data_lsb = 0;
		bool is_nrpn = false, has_msb = false, has_lsb = false;
		tick_type tick = 0;
	};
	struct chan_rpn
	{
		std::uint8_t sel_msb = 0x7F, sel_lsb = 0x7F; // RPN null until selected
		bool is_nrpn = false, had_selection = false;
		tick_type sel_tick = 0;
		std::unordered_map<std::uint32_t, rpn_param> params; // is_nrpn<<16 | msb<<8 | lsb
	};
	chan_rpn rpn[16];

	std::unordered_map<std::uint32_t, control_ev> latest;
	for (std::size_t i = 0; i < raw_target; ++i)
	{
		const std::uint32_t msg = controls_[i].short_msg;
		const std::uint8_t status = std::uint8_t(msg & 0xFF);
		const std::uint8_t d1 = std::uint8_t((msg >> 8) & 0xFF);
		const std::uint8_t d2 = std::uint8_t((msg >> 16) & 0xFF);
		const std::uint8_t hi = status & 0xF0;
		const std::uint8_t ch = status & 0x0F;

		if (hi == 0xB0 && is_rpn_cc(d1))
		{
			chan_rpn& cs = rpn[ch];
			switch (d1)
			{
				case 0x65: cs.sel_msb = d2; cs.is_nrpn = false; cs.had_selection = true; cs.sel_tick = controls_[i].tick; break; // RPN MSB
				case 0x64: cs.sel_lsb = d2; cs.is_nrpn = false; cs.had_selection = true; cs.sel_tick = controls_[i].tick; break; // RPN LSB
				case 0x63: cs.sel_msb = d2; cs.is_nrpn = true;  cs.had_selection = true; cs.sel_tick = controls_[i].tick; break; // NRPN MSB
				case 0x62: cs.sel_lsb = d2; cs.is_nrpn = true;  cs.had_selection = true; cs.sel_tick = controls_[i].tick; break; // NRPN LSB
				case 0x06: case 0x26: // Data Entry MSB / LSB -> current parameter
				{
					const std::uint32_t key = (std::uint32_t(cs.is_nrpn ? 1 : 0) << 16) |
						(std::uint32_t(cs.sel_msb) << 8) | cs.sel_lsb;
					rpn_param& p = cs.params[key];
					p.msb = cs.sel_msb; p.lsb = cs.sel_lsb; p.is_nrpn = cs.is_nrpn;
					p.tick = controls_[i].tick;
					if (d1 == 0x06) { p.data_msb = d2; p.has_msb = true; }
					else { p.data_lsb = d2; p.has_lsb = true; }
					break;
				}
				// Data Increment/Decrement (0x60/0x61) are relative to the
				// synth's internal value and can't be reconstructed; skipped.
				default: break;
			}
			continue;
		}

		// Absolute controller/program/pitch/pressure: last value per lane.
		// Include the data byte for per-key/per-CC lanes (poly aftertouch, CC);
		// program/pressure/pitch are one value per channel.
		std::uint32_t id = std::uint32_t(status) << 8;
		if (hi == 0xA0 || hi == 0xB0)
			id |= d1;
		latest[id] = controls_[i];
	}

	seek_state_.reserve(latest.size() + 64);
	for (const auto& [id, ev] : latest)
	{
		generated_event ge;
		ge.time_us = us_at_tick_scan(ev.tick);
		ge.short_msg = ev.short_msg;
		ge.k = generated_event::kind::control;
		seek_state_.push_back(ge);
	}

	// Correctly ordered RPN/NRPN block per channel: select the parameter,
	// then its Data Entry. Finally restore whichever parameter the channel
	// had selected at the seek point, so any Data Entry that arrives after
	// the seek acts on the right parameter. stable_sort keeps this order for
	// events sharing a tick (select before data entry).
	auto push_cc = [&](std::uint8_t ch, std::uint8_t cc, std::uint8_t val, tick_type tick)
	{
		generated_event ge;
		ge.time_us = us_at_tick_scan(tick);
		ge.short_msg = smsg(0xB0 | (ch & 0x0F), cc, val);
		ge.k = generated_event::kind::control;
		seek_state_.push_back(ge);
	};

	for (std::uint8_t ch = 0; ch < 16; ++ch)
	{
		chan_rpn& cs = rpn[ch];
		for (const auto& [key, p] : cs.params)
		{
			if (p.is_nrpn) { push_cc(ch, 0x63, p.msb, p.tick); push_cc(ch, 0x62, p.lsb, p.tick); }
			else { push_cc(ch, 0x65, p.msb, p.tick); push_cc(ch, 0x64, p.lsb, p.tick); }
			if (p.has_msb) push_cc(ch, 0x06, p.data_msb, p.tick);
			if (p.has_lsb) push_cc(ch, 0x26, p.data_lsb, p.tick);
		}
		if (cs.had_selection)
		{
			if (cs.is_nrpn) { push_cc(ch, 0x63, cs.sel_msb, cs.sel_tick); push_cc(ch, 0x62, cs.sel_lsb, cs.sel_tick); }
			else { push_cc(ch, 0x65, cs.sel_msb, cs.sel_tick); push_cc(ch, 0x64, cs.sel_lsb, cs.sel_tick); }
		}
	}

	std::stable_sort(seek_state_.begin(), seek_state_.end(),
		[](const generated_event& a, const generated_event& b) { return a.time_us < b.time_us; });

	// These are a reconstructed snapshot, not historical playback events.
	// Keeping their original pre-seek times lets the parser cross the seek
	// boundary while some are still buffered; the timed sender then computes
	// old_time - seek_offset as uint64_t and waits almost forever. Preserve
	// the established ordering, but apply the whole snapshot at the boundary.
	for (auto& event : seek_state_)
		event.time_us = target_us;
}

bool midi_editor::editor_event_source::next(generated_event& out)
{
	// Emit reconstructed channel state first (fast-forward drains it),
	// then the merged stream, which seek() positioned at/after the target.
	if (seek_state_idx_ < seek_state_.size())
	{
		out = seek_state_[seek_state_idx_++];
		return true;
	}

	// Always provide an event at the requested time. It closes fast-forward
	// cleanly when the view starts after the last real event; short_msg == 0
	// makes it a timing marker only.
	if (seek_anchor_pending_)
	{
		seek_anchor_pending_ = false;
		out = generated_event{};
		out.time_us = seek_target_us_;
		return true;
	}

	if (seek_held_idx_ < seek_held_notes_.size())
	{
		const auto& note = seek_held_notes_[seek_held_idx_++];
		const std::uint8_t vel = std::max<std::uint8_t>(note.velocity, 1);
		out.time_us = seek_target_us_;
		out.short_msg = smsg(0x90 | (note.channel & 0x0F), note.key, vel);
		out.tick = note.start_tick;
		out.k = generated_event::kind::note_on;
		out.key = note.key;
		out.velocity = vel;
		out.channel = note.channel;
		out.track_index = note.track_index;
		off_heap_.push({note.end_tick, note.key, note.channel, note.track_index});
		return true;
	}

	constexpr tick_type inf = ~tick_type(0);

	while (base_idx_ < base_notes_.size() && data_->suppressed.count(base_notes_[base_idx_].id)) ++base_idx_;
	const bool pick_base = base_idx_ < base_notes_.size() &&
		(on_idx_ == notes_.size() || base_notes_[base_idx_] < notes_[on_idx_]);
	const auto* next_note = pick_base ? &base_notes_[base_idx_] : on_idx_ < notes_.size() ? &notes_[on_idx_] : nullptr;
	const tick_type on_tick = next_note ? next_note->start_tick : inf;
	const tick_type off_tick = off_heap_.empty() ? inf : off_heap_.top().end_tick;
	const tick_type raw_tick = raw_idx_ < controls_.size() ? controls_[raw_idx_].tick : inf;

	if (on_tick == inf && off_tick == inf && raw_tick == inf)
		return false;

	// Tie-break at equal ticks: note-off, then controller, then note-on
	// (matches write_midi_from_notes ordering so playback == the saved file).
	tick_type tick;
	enum { pick_off, pick_raw, pick_on } which;

	if (off_tick <= raw_tick && off_tick <= on_tick)
	{
		which = pick_off;
		tick = off_tick;
	}
	else if (raw_tick <= on_tick)
	{
		which = pick_raw;
		tick = raw_tick;
	}
	else
	{
		which = pick_on;
		tick = on_tick;
	}

	const std::uint64_t time_us = advance_us_to(tick);
	out.tick = tick;

	if (which == pick_off)
	{
		const auto entry = off_heap_.top();
		off_heap_.pop();
		out.time_us = time_us;
		out.short_msg = smsg(0x80 | (entry.channel & 0x0F), entry.key, 0x40);
		out.k = generated_event::kind::note_off;
		out.key = entry.key;
		out.velocity = 0;
		out.channel = entry.channel;
		out.track_index = entry.track_index;
	}
	else if (which == pick_raw)
	{
		out.time_us = time_us;
		out.short_msg = controls_[raw_idx_].short_msg;
		out.k = generated_event::kind::control;
		out.key = out.velocity = out.channel = 0;
		out.track_index = 0;
		++raw_idx_;
	}
	else // pick_on
	{
		const auto& note = *next_note;
		const std::uint8_t vel = std::max<std::uint8_t>(note.velocity, 1);
		out.time_us = time_us;
		out.short_msg = smsg(0x90 | (note.channel & 0x0F), note.key, vel);
		out.k = generated_event::kind::note_on;
		out.key = note.key;
		out.velocity = vel;
		out.channel = note.channel;
		out.track_index = note.track_index;
		off_heap_.push({note.end_tick, note.key, note.channel, note.track_index});
		if (pick_base)
			++base_idx_;
		else ++on_idx_;
	}

	return true;
}

std::uint32_t midi_editor::editor_event_source::smsg(std::uint8_t status, std::uint8_t d1, std::uint8_t d2)
{
	return std::uint32_t(status) | (std::uint32_t(d1) << 8) | (std::uint32_t(d2) << 16);
}

// Overflow-safe (delta_ticks * tempo) / ppqn. Forming the full product
// wraps uint64 once a single tempo span covers a large tick range (common:
// most files have one tempo, so the span is the whole file). Split into
// whole quarters + remainder so no intermediate exceeds the real duration.
std::uint64_t midi_editor::editor_event_source::ticks_to_us(std::uint64_t delta_ticks,
	std::uint32_t tempo, std::uint16_t ppqn)
{
	return (delta_ticks / ppqn) * tempo + (delta_ticks % ppqn) * tempo / ppqn;
}

// Inverse, equally overflow-safe: (delta_us * ppqn) / tempo.
midi_editor::tick_type midi_editor::editor_event_source::us_to_ticks(std::uint64_t delta_us,
	std::uint32_t tempo, std::uint16_t ppqn)
{
	return (delta_us / tempo) * ppqn + (delta_us % tempo) * ppqn / tempo;
}

// Monotonic tick->us walker; ticks arrive non-decreasing across next() calls.
std::uint64_t midi_editor::editor_event_source::advance_us_to(tick_type tick)
{
	while (tempo_idx_ < tempo_.size() && tempo_[tempo_idx_].first <= tick)
	{
		const auto& [change_tick, tempo] = tempo_[tempo_idx_];
		seg_us_ += ticks_to_us(change_tick - seg_tick_, cur_tempo_, ppqn_);
		seg_tick_ = change_tick;
		cur_tempo_ = tempo;
		++tempo_idx_;
	}
	return seg_us_ + ticks_to_us(tick - seg_tick_, cur_tempo_, ppqn_);
}

// Inverse of the tempo walk: the tick whose time is target_us. Used by
// seek() to convert the parser's target time back into a note cursor.
midi_editor::tick_type midi_editor::editor_event_source::tick_at_us(std::uint64_t target_us) const
{
	std::uint64_t us = 0;
	tick_type last = 0;
	std::uint32_t tempo = 500000;
	for (const auto& [tick, tempo_value] : tempo_)
	{
		const std::uint64_t seg = ticks_to_us(tick - last, tempo, ppqn_);
		if (us + seg >= target_us)
			break;
		us += seg;
		last = tick;
		tempo = tempo_value;
	}
	return last + us_to_ticks(target_us - us, tempo, ppqn_);
}

// One-shot scan for total duration (independent of the streaming walker).
std::uint64_t midi_editor::editor_event_source::us_at_tick_scan(tick_type target) const
{
	std::uint64_t us = 0;
	tick_type last = 0;
	std::uint32_t tempo = 500000;
	for (const auto& [tick, tempo_value] : tempo_)
	{
		if (tick >= target)
			break;
		us += ticks_to_us(tick - last, tempo, ppqn_);
		last = tick;
		tempo = tempo_value;
	}
	us += ticks_to_us(target - last, tempo, ppqn_);
	return us;
}

std::unique_ptr<playback_event_source> midi_editor::make_playback_source() const
{
	std::lock_guard<std::recursive_mutex> lock(editor_mutex);

	ensure_note_order();
	std::vector<piano_note> notes_copy;
	// Full clips contribute an exact count. Avoid repeatedly reallocating
	// their expanded notes, but never reserve an entire source for a crop.
	std::size_t count = edited_notes.size();
	for (const auto& clip : arrangement.clips)
	{
		if (!clip.pattern || clip.offset || clip.length)
			continue;
		const auto size = arrangement.patterns.at(clip.pattern).notes->size();
		if (size > notes_copy.max_size() - count)
			throw std::length_error("The arrangement is too large for a playback snapshot.");
		count += size;
	}
	notes_copy.reserve(count);
	// An untouched Backbone can keep sharing the large immutable base.
	// Use the same clipping and routing for playback, video and disk.
	const bool share_base = !backbone_changed();
	if (share_base)
		for (const auto& [id, note] : edited_notes) notes_copy.push_back(note);
	for_each_arranged_note([&](const auto& note) { notes_copy.push_back(note); }, !share_base);

	std::vector<editor_event_source::control_ev> controls;
	for_each_song_event([&](tick_type tick, const std::vector<base_type>& bytes)
	{
		if (bytes.size() < 2 || bytes[0] >= 0xF0)
			return; // Metadata and SysEx are not short channel messages.
		std::uint32_t msg = bytes[0] | (std::uint32_t(bytes[1]) << 8);
		if ((bytes[0] & 0xE0) != 0xC0)
		{
			if (bytes.size() < 3)
				return;
			msg |= std::uint32_t(bytes[2]) << 16;
		}
		controls.push_back({tick, msg});
	});

	auto tempo_copy = tempo_events;

	return std::make_unique<editor_event_source>(
		std::move(notes_copy), std::move(controls), std::move(tempo_copy), ppqn,
		share_base ? notes_storage : nullptr,
		share_base ? suppressed_base_note_ids : std::unordered_set<note_id_type>{});
}
