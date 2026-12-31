#pragma once
#ifndef SAFC_MIDI_EDITOR
#define SAFC_MIDI_EDITOR

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <memory_mapped_file_reader.h>
#include "single_midi_processor_2.h"
#include "playback_event_source.h"

// MIDI piano roll, playlist and shared undo history.
struct midi_editor
{
private:
	struct loaded_note_data;

public:
	using tick_type = std::uint64_t;
	using sgtick_type = std::int64_t;
	using base_type = std::uint8_t;
	using note_id_type = std::size_t;

	// Core Data Structures

	// Editor-friendly note representation for piano roll
	struct piano_note
	{
		tick_type start_tick;
		tick_type end_tick;

		// Stable identity minted by the editor on load/insert; selection and
		// undo target notes through it, so it survives moves and edits
		note_id_type id;

		std::uint16_t track_index;	// Track identifier

		std::uint8_t key;		// 0-127
		std::uint8_t velocity;		// 1-127
		std::uint8_t channel;		// 0-15

		piano_note() : start_tick(0), end_tick(0), key(60), velocity(100), channel(0), track_index(0), id(0) {}

		piano_note(tick_type start,
			tick_type end,
			std::uint8_t k,
			std::uint8_t vel,
			std::uint8_t ch = 0,
			std::uint16_t track = 0) :
			start_tick(start), end_tick(end), key(k), velocity(vel), channel(ch), track_index(track), id(0)
		{
		}

		tick_type length() const { return end_tick - start_tick; }

		bool operator<(const piano_note& other) const
		{
			if (start_tick != other.start_tick)
				return start_tick < other.start_tick;
			if (key != other.key)
				return key < other.key;
			if (track_index != other.track_index)
				return track_index < other.track_index;

			return id < other.id;
		}

		bool operator==(const piano_note& other) const
		{
			return
				start_tick == other.start_tick &&
				end_tick == other.end_tick &&
				key == other.key &&
				velocity == other.velocity &&
				channel == other.channel &&
				track_index == other.track_index &&
				id == other.id;
		}
	};

	// Track metadata
	struct track_info
	{
		std::string name;
		std::uint8_t channel;  // Primary channel (0-15) or 0xFF for multi-channel
		bool is_visible;
		bool is_solo;
		bool is_muted;

		track_info() : channel(0xFF), is_visible(true), is_solo(false), is_muted(false) {}
	};

	static constexpr std::uint16_t all_tracks = 0xFFFF;

	struct pattern_event
	{
		std::uint16_t track;
		tick_type tick;
		std::vector<base_type> bytes; // Complete normalized event without delta time.
		bool operator==(const pattern_event&) const = default;
	};

	// Pattern sources are immutable between edits. Linked clips and history
	// snapshots share even a very large source without copying its notes.
	struct pattern_source
	{
		std::uint64_t id;
		std::string name;
		tick_type length;
		std::shared_ptr<const std::vector<piano_note>> notes;
		std::shared_ptr<const std::vector<pattern_event>> events =
			std::make_shared<const std::vector<pattern_event>>();
	};
	struct pattern_clip
	{
		std::uint64_t id, pattern;
		tick_type start, offset, length; // zero length follows the source end
		std::map<std::uint16_t, std::uint16_t> routes;
	};
	struct pattern_mismatch
	{
		std::uint64_t original;
		tick_type offset;
		bool follows_end;
	};
	struct pattern_playlist
	{
		std::map<std::uint64_t, pattern_source> patterns;
		std::vector<pattern_clip> clips{{0, 0, 0, 0, 0, {}}}; // permanent Backbone
		std::map<std::uint64_t, pattern_mismatch> mismatches; // keyed by independent variant
	};

	struct pattern_difference
	{
		std::optional<piano_note> original, variant;
		bool shared;
		std::size_t original_index; // Identity even for identical stacked notes.
	};
	struct pattern_comparison
	{
		std::uint64_t original, variant;
		tick_type offset, length;
		std::vector<pattern_difference> rows;
		bool events_match;
		std::uint64_t revision;
	};

	/**
	 * How a selection gesture combines with the current note set:
	 * replace it, add the hit notes, or remove them (Shift+Alt).
	 */
	enum class select_mode : std::uint8_t { replace, add, remove };

	enum class control_lane : std::uint8_t { pitch_bend, pan, channel_volume };
	enum class lfo_shape : std::uint8_t { sine, triangle, square };

	// Compact score-wide selection. A tree node per selected note is prohibitively
	// expensive at black-MIDI scale; membership is a bitset and the dense id list
	// keeps iteration proportional to the selection. Erases are lazy and compacted
	// when stale entries outnumber live ones.
	struct note_selection
	{
		std::vector<std::uint64_t> bits;
		std::vector<note_id_type> ids;
		std::unordered_set<note_id_type> stale_ids;
		std::size_t live_count = 0;
		// Monotonic stamp shared by every selection instance, so a frontend can
		// tell whether its cached selected flags are still current.
		std::uint64_t version = 0;

		static std::uint64_t next_version();
		bool contains(note_id_type id) const;
		std::size_t count(note_id_type id) const { return contains(id) ? 1 : 0; }
		bool empty() const { return live_count == 0; }
		std::size_t size() const { return live_count; }

		void insert(note_id_type id);
		std::size_t erase(note_id_type id);
		void clear();
		void compact();

		struct iterator
		{
			const note_selection* owner = nullptr;
			std::size_t index = 0;

			void skip_stale()
			{
				while (index < owner->ids.size() && !owner->contains(owner->ids[index]))
					++index;
			}

			note_id_type operator*() const { return owner->ids[index]; }
			iterator& operator++() { ++index; skip_stale(); return *this; }
			bool operator==(const iterator& other) const { return index == other.index; }
			bool operator!=(const iterator& other) const { return !(*this == other); }
		};

		iterator begin() const { iterator it{this, 0}; it.skip_stale(); return it; }
		iterator end() const { return iterator{this, ids.size()}; }

		void swap(note_selection& other);
	};

	struct channel_control_point
	{
		tick_type tick = 0;
		std::uint8_t channel = 0;
		std::uint16_t value = 0; // pitch bend: 0..16383, CC lanes: 0..127
	};

	struct meta_event
	{
		tick_type tick = 0;
		base_type type = 0x01;
		std::vector<base_type> data; // Payload only, without FF, type or length.

		bool operator==(const meta_event&) const = default;
		const char* validation_error() const;
	};

	// Functor System - Edit Operations

	/**
	 * Base class for editor operations (command pattern)
	 * Each operation can be executed, undone, and redone
	 */
	struct edit_operation
	{
		virtual ~edit_operation() = default;
		virtual void execute(midi_editor&) = 0;
		virtual void undo(midi_editor&) = 0;
		virtual void redo(midi_editor& ed) { execute(ed); }
		virtual std::string description() const = 0;
	};

	// Functor for inserting a note (id preassigned by the editor)
	struct insert_note_op : edit_operation
	{
		piano_note note;

		insert_note_op(piano_note n) : note(n) {}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Insert Note"; }
	};

	// Functor for deleting a set of notes by id
	struct delete_notes_op : edit_operation
	{
		std::vector<note_id_type> ids;
		std::vector<piano_note> removed_notes;

		delete_notes_op(std::vector<note_id_type>&& target_ids) : ids(std::move(target_ids)) {}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Delete Notes"; }
	};

	// Functor for moving notes by delta ticks and/or semitones
	struct move_notes_op : edit_operation
	{
		std::vector<note_id_type> ids;
		std::vector<std::pair<note_id_type, piano_note>> before; // id, prior geometry
		sgtick_type delta_ticks;
		int delta_keys;

		move_notes_op(std::vector<note_id_type>&& target_ids, sgtick_type dt = 0, int dk = 0)
			: ids(std::move(target_ids)), delta_ticks(dt), delta_keys(dk)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override;
	};

	// Functor for resizing note length
	struct resize_note_op : edit_operation
	{
		note_id_type target_id;
		tick_type new_length;
		tick_type old_length = 0;
		bool applied = false;

		resize_note_op(note_id_type id, tick_type len) : target_id(id), new_length(len) {}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Resize Note"; }
	};

	/**
	 * Functor for changing the length of a set of notes by a common delta.
	 * Each note squashes to a 1-tick minimum instead of vanishing.
	 */
	struct resize_notes_op : edit_operation
	{
		std::vector<note_id_type> ids;
		sgtick_type delta_length;
		std::vector<std::pair<note_id_type, tick_type>> before; // id, prior end_tick

		resize_notes_op(std::vector<note_id_type>&& target_ids, sgtick_type delta)
			: ids(std::move(target_ids)), delta_length(delta)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override;
	};

	/**
	 * Functor for scaling notes in time about a pivot tick (FL-style selection
	 * scale handle). Both edges move proportionally; a note that would collapse
	 * squashes to a 1-tick minimum instead.
	 */
	struct stretch_notes_op : edit_operation
	{
		std::vector<note_id_type> ids;
		tick_type pivot;
		double factor;
		std::vector<std::pair<note_id_type, piano_note>> before; // id, prior geometry

		stretch_notes_op(std::vector<note_id_type>&& target_ids, tick_type pivot_tick, double f)
			: ids(std::move(target_ids)), pivot(pivot_tick), factor(f)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override;
	};

	// Functor for changing note velocity
	struct velocity_change_op : edit_operation
	{
		std::vector<note_id_type> ids;
		std::uint8_t new_velocity;
		std::vector<std::pair<note_id_type, std::uint8_t>> changes; // id, old velocity

		velocity_change_op(std::vector<note_id_type>&& target_ids, std::uint8_t vel)
			: ids(std::move(target_ids)), new_velocity(vel)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Change Velocity"; }
	};

	/** Functor for assigning a MIDI channel to a set of notes. */
	struct channel_change_op : edit_operation
	{
		std::vector<note_id_type> ids;
		std::uint8_t new_channel;
		std::vector<std::pair<note_id_type, std::uint8_t>> changes; // id, old channel

		channel_change_op(std::vector<note_id_type>&& target_ids, std::uint8_t channel)
			: ids(std::move(target_ids)), new_channel(channel & 0x0F)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Change Channel"; }
	};

	// Functor for adjusting note velocity by a relative amount
	struct velocity_adjust_op : edit_operation
	{
		std::vector<note_id_type> ids;
		int delta;
		std::vector<std::pair<note_id_type, std::uint8_t>> changes; // id, old velocity

		velocity_adjust_op(std::vector<note_id_type>&& target_ids, int d)
			: ids(std::move(target_ids)), delta(d)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override;
	};

	// Functor for deleting one exact note (right-click removal)
	struct delete_single_note_op : edit_operation
	{
		piano_note target; // full copy, id included

		delete_single_note_op(piano_note n) : target(n) {}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Erase Note"; }
	};

	/**
	 * Functor for inserting a batch of notes at once (paste, duplicate);
	 * ids are preassigned by the editor
	 */
	struct insert_notes_op : edit_operation
	{
		std::vector<piano_note> inserted;

		insert_notes_op(std::vector<piano_note>&& n) : inserted(std::move(n)) {}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Insert Notes"; }
	};

	/**
	 * Undo entry for a velocity-lane gesture: per-note old/new velocities recorded
	 * while the drag was applied transiently, committed as one operation.
	 */
	struct recorded_velocity_op : edit_operation
	{
		struct entry
		{
			piano_note note; // identity (matched by note.id)
			std::uint8_t old_velocity;
			std::uint8_t new_velocity;
		};
		std::vector<entry> entries;

		recorded_velocity_op(std::vector<entry>&& e) : entries(std::move(e)) {}

		void apply(midi_editor& editor, bool use_new);
		void execute(midi_editor& editor) override { apply(editor, true); }
		void undo(midi_editor& editor) override { apply(editor, false); }

		std::string description() const override { return "Edit Velocities"; }
	};

	/** One undo entry for tools which can replace/split a group of notes. */
	struct note_tool_op : edit_operation
	{
		std::vector<piano_note> before;
		std::vector<piano_note> after;
		std::string label;
		// Preview tools select their whole result. A direct edit such as Glue
		// instead keeps the user's selection: the notes it replaced leave it and,
		// when anything was selected, their replacements join it.
		bool merge_selection = false;

		note_tool_op(std::vector<piano_note> old_notes,
			std::vector<piano_note> new_notes, std::string description, bool keep_selection = false)
			: before(std::move(old_notes)), after(std::move(new_notes)),
			label(std::move(description)), merge_selection(keep_selection)
		{
		}

		static void remove(midi_editor& editor, const std::vector<piano_note>& values);
		void apply(midi_editor& editor, const std::vector<piano_note>& remove_values,
			const std::vector<piano_note>& add_values);
		void execute(midi_editor& editor) override { apply(editor, before, after); }
		void undo(midi_editor& editor) override { apply(editor, after, before); }
		std::string description() const override { return label; }
	};

	/** One undo entry for an interactive cut-line gesture. */
	struct split_notes_op : edit_operation
	{
		std::vector<piano_note> before;
		std::vector<piano_note> after;
		std::vector<note_id_type> selected_before;
		std::vector<note_id_type> selected_after;

		split_notes_op(std::vector<piano_note> old_notes,
			std::vector<piano_note> new_notes,
			std::vector<note_id_type> old_selection,
			std::vector<note_id_type> new_selection)
			: before(std::move(old_notes)), after(std::move(new_notes)),
			selected_before(std::move(old_selection)), selected_after(std::move(new_selection))
		{
		}

		static void apply(midi_editor& editor,
			const std::vector<piano_note>& remove_values,
			const std::vector<piano_note>& add_values,
			const std::vector<note_id_type>& next_selection);
		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Split Notes"; }
	};

	// Functor for quantizing notes to grid
	struct quantize_op : edit_operation
	{
		std::vector<note_id_type> ids;
		tick_type grid_resolution;
		std::vector<std::pair<note_id_type, piano_note>> changes; // id, prior geometry

		quantize_op(std::vector<note_id_type>&& target_ids, tick_type grid)
			: ids(std::move(target_ids)), grid_resolution(grid)
		{
		}

		void execute(midi_editor& editor) override;
		void undo(midi_editor& editor) override;
		std::string description() const override { return "Quantize to Grid"; }
	};

	// Filter Functors for single_midi_processor_2.h Integration

	/**
	 * Creates an event_transforming_filter that applies editor changes
	 * This bridges the piano roll edits to the processor's filter system
	 */
	using filter_func_t = std::function<bool(
		const single_midi_processor_2::data_iterator&,
		const single_midi_processor_2::data_iterator&,
		const single_midi_processor_2::data_iterator&,
		single_midi_processor_2::single_track_data&)>;

	// Filter that removes notes marked for deletion
	static filter_func_t make_deletion_filter(const std::vector<piano_note>& notes_to_remove);

	// Filter that modifies velocity of matching notes
	static filter_func_t make_velocity_filter(const std::vector<piano_note>& velocity_changes);

	// Load progress feedback: (bytes parsed, bytes total). Called from inside
	// load_file on the loading thread, throttled to ~200 reports per file.
	std::function<void(std::uint64_t, std::uint64_t)> on_load_progress;

	midi_editor();

	// File Loading (mmap-based like simple_player)

	/**
	 * Load MIDI file via memory-mapped I/O
	 * Parses directly from mmap without loading into intermediate buffer
	 */
	bool load_file(const std::wstring& filepath);

	// Parse a single track from mmap (similar to simple_player::read_through_one_track)
	bool parse_track_mmap(const uint8_t*& cur, const uint8_t* end, std::uint16_t track_index);

	// File Saving

	/**
	 * Save edited MIDI back to file
	 * Merge the edited notes with the track's meta, SysEx and channel events.
	 */
	bool save_file(const std::wstring& filepath);

	/**
	 * Write the current in-memory state to a file without treating it as a save
	 * (dirty flag untouched). Flat exports omit pattern records. A smaller
	 * chunk cap lets tests exercise the same path as multi-gigabyte tracks.
	 */
	bool export_current(const std::wstring& filepath, bool tagged = true, std::uint32_t byte_limit = UINT32_MAX);

	// Getters

	bool is_file_loaded() const { return is_loaded; }
	bool is_pattern_draft() const { return pattern_draft; }
	bool is_modified() const { return is_dirty; }

	// An owner that writes to a temporary file may clear the dirty flag only
	// after it successfully installs that file as the user's destination.
	void mark_saved();
	std::vector<piano_note> get_all_notes() const;
	size_t get_note_count() const;
	std::uint16_t get_ppqn() const { return ppqn; }
	tick_type get_ticks_per_beat() const { return ticks_per_beat; }

	tick_type get_total_ticks() const;
	const std::map<std::uint16_t, track_info>& get_tracks() const { return tracks; }
	const std::wstring& get_filename() const { return filename; }

	// Piano Roll Query Interface

	// Get all notes within a time and pitch range
	std::vector<piano_note> get_notes_in_range(
		tick_type start_tick, tick_type end_tick,
		std::uint8_t key_low = 0, std::uint8_t key_high = 127,
		std::uint16_t track_filter = all_tracks) const;

	struct display_note
	{
		piano_note note;
		bool selected;
	};

	// One reusable snapshot serves the roll, selection highlights and velocity
	// lane. Copy under one lock; drawing never holds a model lock per note.
	void get_display_notes(std::vector<display_note>& result,
		tick_type start_tick, tick_type end_tick,
		std::uint8_t key_low = 0, std::uint8_t key_high = 127,
		std::uint16_t track_filter = all_tracks) const;
	std::uint64_t get_note_generation() const;

	/**
	 * Mark, per track index, whether any note intersects [start_tick, end_tick)
	 * within [key_low, key_high]. `flags` is resized to cover every known track
	 * and filled with 0/1; the scan costs as much as drawing that view.
	 */
	void collect_tracks_in_range(std::vector<std::uint8_t>& flags, tick_type start_tick, tick_type end_tick,
		std::uint8_t key_low = 0, std::uint8_t key_high = 127) const;

	// Get notes at a specific time slice (for vertical selection)
	std::vector<piano_note> get_notes_at_tick(tick_type tick) const;

	// Get notes on a specific key/pitch (for horizontal selection)
	std::vector<piano_note> get_notes_on_key(std::uint8_t key) const;

	// Iterator interface for piano roll rendering
	struct note_iterator
	{
		using iterator_category = std::forward_iterator_tag;
		using value_type = piano_note;
		using difference_type = std::ptrdiff_t;
		using pointer = const piano_note*;
		using reference = const piano_note&;

		std::vector<piano_note>::const_iterator it;
		std::vector<piano_note>::const_iterator end;
		tick_type view_start;
		tick_type view_end;

		note_iterator(std::vector<piano_note>::const_iterator begin,
			std::vector<piano_note>::const_iterator end,
			tick_type vs, tick_type ve)
			: it(begin), end(end), view_start(vs), view_end(ve)
		{
			// Skip notes outside view
			while (it != end && (it->end_tick <= view_start || it->start_tick >= view_end))
				++it;
		}

		reference operator*() const { return *it; }
		pointer operator->() const { return &(*it); }

		note_iterator& operator++()
		{
			++it;
			while (it != end && (it->end_tick <= view_start || it->start_tick >= view_end))
				++it;
			return *this;
		}

		note_iterator operator++(int)
		{
			note_iterator tmp = *this;
			++(*this);
			return tmp;
		}

		bool operator==(const note_iterator& other) const { return it == other.it; }
		bool operator!=(const note_iterator& other) const { return it != other.it; }
	};

	note_iterator begin_notes() const;

	note_iterator end_notes() const;

	// Edit Operations (with Undo/Redo)

	// Insert a note; returns its freshly minted id
	note_id_type insert_note(tick_type start, tick_type end, std::uint8_t key,
		std::uint8_t velocity, std::uint8_t channel = 0, std::uint16_t track = 0);

	// Insert a note into the active track using its primary channel
	void insert_note_active_track(
		tick_type start,
		tick_type end,
		std::uint8_t key,
		std::uint8_t velocity);

	/**
	 * Set one note's velocity immediately without touching undo history.
	 * Used by the velocity lane during a drag; the whole gesture is then
	 * committed as one undo entry via commit_velocity_gesture().
	 * Returns false if the note was not found; old_velocity receives the prior value.
	 */
	bool set_note_velocity_transient(const piano_note& ident, std::uint8_t velocity,
		std::uint8_t& old_velocity);

	// Push an already-applied velocity gesture onto the undo stack
	void commit_velocity_gesture(std::vector<recorded_velocity_op::entry>&& entries);
	void adjust_velocity_selected(int delta);

	/** Notes affected by an FL-style tool: selection, or all notes on the active track. */
	std::vector<piano_note> get_tool_target_notes() const;
	void prepare_tool_preview(bool preview);
	void accept_tool_preview();
	void cancel_tool_preview();
	void commit_note_tool(std::vector<piano_note> before,
		std::vector<piano_note> after, const std::string& label, bool preview = false);

	/**
	 * Glue: join notes of one track, channel and key that overlap or touch into
	 * a single note spanning the group, keeping the earliest note's identity and
	 * velocity. Targets the selection, or the active track when nothing is
	 * selected. One undo entry; the selection is kept rather than replaced.
	 * Returns {notes joined away plus their survivors, glued notes produced},
	 * both zero when nothing touched.
	 */
	std::pair<std::size_t, std::size_t> glue_notes();

	/** Chop notes against a repeated beat subdivision, optionally aligned to the score grid. */
	std::size_t chop_tool(unsigned divisions_per_beat, double time_multiplier,
		double gap_percent, bool absolute_pattern, bool preview = false);
	void flip_tool(bool horizontal, bool preserve_start_times, bool vertical, bool preview = false);

	/** Rhythmic slice/removal and nonlinear timing transform inspired by FL's Claw. */
	std::size_t claw_tool(double period_beats, unsigned trash_every,
		double time_distortion, bool remove_short, bool stretch_to_compensate,
		bool preview = false);
	static double lfo_sample(lfo_shape shape, double phase_cycles);
	std::size_t lfo_velocity_tool(double center, double range, double cycles,
		double phase, lfo_shape shape, bool preview = false);
	std::size_t lfo_control_tool(control_lane lane, std::uint8_t channel,
		tick_type begin, tick_type end, tick_type step, double center,
		double range, double cycles, double phase, lfo_shape shape, bool preview = false);

	/**
	 * Erase the topmost note at (tick, key). track_filter = all_tracks
	 * erases from any track, otherwise only from the given one.
	 */
	bool erase_note_at(tick_type tick, std::uint8_t key,
		std::uint16_t track_filter = all_tracks);

	/** Erase a gesture's collected notes as one undoable edit. */
	std::size_t erase_notes(std::vector<note_id_type> ids);

	/**
	 * Split notes at their per-note cut ticks. The shorter result from each cut
	 * is selected; equal halves deterministically select the left result.
	 */
	std::size_t split_notes_at(std::vector<std::pair<note_id_type, tick_type>> cuts);

	/**
	 * Find the topmost note at (tick, key), optionally limited to one track.
	 * With tolerances > 0, falls back to the nearest note within
	 * ±key_tolerance semitones and ±tick_tolerance ticks of the point.
	 */
	bool find_note_at(tick_type tick, std::uint8_t key, piano_note& out,
		tick_type tick_tolerance = 0, std::uint8_t key_tolerance = 0,
		std::uint16_t track_filter = all_tracks) const;

	/**
	 * Topmost note on key whose drawn span covers tick: it starts at or
	 * before tick and either still sounds there or started at or after
	 * earliest_start. A view passes as earliest_start the first start whose
	 * minimum drawn width still reaches the pointer, so a note too short to
	 * reach the pointer's tick is found under the pixels it paints, which
	 * find_note_at's single tick misses.
	 */
	bool find_note_covering(tick_type tick, tick_type earliest_start, std::uint8_t key,
		piano_note& out, std::uint16_t track_filter = all_tracks) const;

	/**
	 * Next/previous track that actually contains notes, in cyclic order.
	 * Returns the current active track if no track has notes.
	 */
	std::uint16_t next_track_with_notes(int direction) const;
	void delete_selected_notes();

	/**
	 * Copy the selected notes into the clipboard.
	 * The clipboard survives track switches, so notes can be pasted across tracks.
	 * Returns the number of notes copied.
	 */
	std::size_t copy_selected_notes();
	bool has_clipboard() const;

	/**
	 * Paste the clipboard into the active track. With `at`, the earliest note
	 * starts at that tick and the rest keep their relative timing and keys;
	 * without it, notes keep their original position. Notes take the target
	 * track's primary channel (kept as copied when the target is multi-channel)
	 * and fresh ids. The pasted notes become the new selection, so they can be
	 * moved right away. Returns the number pasted.
	 */
	std::size_t paste_clipboard(std::optional<tick_type> at = std::nullopt);

	/**
	 * Duplicate the selected notes right after the group ends (Ctrl+B):
	 * copies shifted right by the group's tick extent. The selection moves
	 * onto the duplicate, so repeated presses chain. Returns the copy count.
	 */
	std::size_t duplicate_selected();
	void move_selected_notes(sgtick_type delta_ticks = 0, int delta_keys = 0);
	void resize_note(note_id_type note_id, tick_type new_length);

	/**
	 * Change the length of the given notes by a common delta (tail drag);
	 * notes squash to a 1-tick minimum instead of vanishing
	 */
	void resize_notes_by(std::vector<note_id_type> ids, sgtick_type delta_length);

	// Scale the selected notes in time about the pivot tick (selection scale handle)
	void stretch_selected_notes(double factor, tick_type pivot);
	void change_velocity_selected(std::uint8_t velocity);

	/** Assign the selected notes to one MIDI channel. Returns the changed count. */
	std::size_t change_channel_selected(std::uint8_t channel);
	void quantize_selected(tick_type grid_resolution);

	// Undo/Redo System

	void undo();
	void redo();
	bool can_undo() const;
	bool can_redo() const;
	void clear_undo_history();

	struct history_stats
	{
		std::size_t edited_notes = 0;
		std::size_t suppressed_notes = 0;
		std::size_t undo_steps = 0;
		std::size_t redo_steps = 0;
	};

	history_stats get_history_stats() const;

	struct compaction_result
	{
		std::size_t merged_notes = 0;
		std::size_t discarded_undo_steps = 0;
		std::size_t discarded_redo_steps = 0;
	};

	/**
	 * Fold every session edit into a fresh sorted base vector, rebuild lookup
	 * indexes and drop undo/redo history. Queries stop scanning the sparse
	 * overlay and old command snapshots are released, which recovers the frame
	 * time lost after editing a large part of a huge score. Note ids, selection,
	 * tracks, controllers and the modified flag are preserved; note content is
	 * unchanged. The old base stays alive for any in-flight playback snapshot.
	 */
	compaction_result compact_history();

	// Selection Management (note-id set)

	/**
	 * Combine all notes intersecting the rectangle with the selection
	 * according to the mode. Returns the resulting selection size.
	 */
	std::size_t select_rect(tick_type begin, tick_type end,
		std::uint8_t key_begin, std::uint8_t key_end,
		std::uint16_t track_filter = all_tracks,
		select_mode mode = select_mode::replace);

	/** Select notes on a channel, optionally limited to one track. */
	std::size_t select_channel(std::uint8_t channel,
		std::uint16_t track_filter = all_tracks,
		select_mode mode = select_mode::replace);
	void select_note(note_id_type id, select_mode mode = select_mode::replace);
	void clear_selection();
	void keep_active_track_selection();
	void set_selected_ids(std::set<note_id_type> ids);
	std::set<note_id_type> get_selected_ids() const;

	// Rendering only needs membership for notes in the viewport. Returning this
	// compact subset avoids copying a massive score-wide selection every frame.
	std::set<note_id_type> get_selected_ids_in_range(tick_type begin, tick_type end,
		std::uint8_t key_low = 0, std::uint8_t key_high = 127) const;
	std::vector<piano_note> get_selected_notes() const;
	bool has_selection() const;
	std::size_t selection_count() const;
	std::uint64_t get_selection_version() const;
	bool is_note_selected(note_id_type id) const;

	// Tick/key bounding box of the selected notes; false when nothing is selected
	bool get_selection_bounds(tick_type& begin, tick_type& end,
		std::uint8_t& key_low, std::uint8_t& key_high) const;

	// Active Track

	void set_active_track(std::uint16_t track, bool keep_selection = false);
	std::uint16_t get_active_track() const;
	std::string get_track_label(std::uint16_t track) const;
	void set_track_name(std::uint16_t track, const std::string& name);

	// Row numbers refer to the current track's meta events in file order.
	// Omit the row to add, or the replacement to delete.
	std::vector<meta_event> get_meta_events(std::uint16_t track) const;
	bool edit_meta_event(std::uint16_t track, std::optional<std::size_t> row,
		const std::optional<meta_event>& replacement);
	std::uint16_t get_track_count() const;
	std::uint8_t get_track_primary_channel(std::uint16_t track) const;
	std::uint8_t get_active_track_channel() const;
	std::vector<channel_control_point> get_channel_control_points(
		std::uint16_t track, std::uint8_t channel, control_lane lane,
		tick_type start, tick_type end) const;

	/**
	 * Latest controller point before `tick`: the value still held at that tick
	 * when no later point replaces it. Relies on raw events staying tick-sorted.
	 */
	std::optional<channel_control_point> get_channel_control_point_before(
		std::uint16_t track, std::uint8_t channel, control_lane lane, tick_type tick) const;
	void set_channel_control_point(
		std::uint16_t track,
		std::uint8_t channel,
		control_lane lane,
		tick_type tick,
		std::uint16_t value);
	void set_channel_control_points(std::uint16_t track, std::uint8_t channel,
		control_lane lane, std::vector<std::pair<tick_type, std::uint16_t>> points);
	std::vector<std::pair<tick_type, double>> get_tempo_points(
		tick_type start, tick_type end) const;

	/** Latest tempo point before `tick`: the tempo still in effect at that tick. */
	std::optional<std::pair<tick_type, double>> get_tempo_point_before(tick_type tick) const;
	void set_tempo_point(tick_type tick, double bpm);
	void set_tempo_points(std::vector<std::pair<tick_type, double>> points);

	/**
	 * Pitch-bend sensitivity for a channel, in semitones, read from the file's
	 * RPN 00,00 -> Data Entry (CC6 = whole semitones, optional CC38 = cents).
	 * Needed to convert a raw 14-bit bend into musical semitones/cents, since the
	 * same wheel value means different pitch under a different range. Defaults to
	 * the GM default of 2.0 when the file never sets it; if the range is set more
	 * than once, the latest (highest-tick) value wins. RPN selection is tracked
	 * per track, matching how selection + data entry are authored together.
	 */
	double get_pitch_bend_range_semitones(std::uint8_t channel) const;
	double get_total_seconds() const;
	double get_seconds_at_tick(tick_type target_tick) const;

	// Inverse of get_seconds_at_tick: walks the same tempo map
	tick_type get_tick_at_seconds(double target_seconds) const;

	// View/Viewport Management

	void set_view_range(tick_type start, tick_type duration);
	void set_view_keys(std::uint8_t low, std::uint8_t high);
	void zoom_in(float factor = 1.5f);
	void zoom_out(float factor = 1.5f);
	void scroll_left(tick_type amount);
	void scroll_right(tick_type amount);

	// Fit the viewport to the loaded notes: full length, pitch range with margins
	void reset_view_to_content();

	// Getters for viewer
	tick_type get_view_start_tick() const { return view_start_tick; }
	tick_type get_view_duration_ticks() const { return view_duration_ticks; }
	std::uint8_t get_view_key_low() const { return view_key_low; }
	std::uint8_t get_view_key_high() const { return view_key_high; }

	// Linked patterns and playlist

	// UI reads the playlist on its owning thread between worker jobs.
	const pattern_playlist& playlist() const { return arrangement; }
	const std::string& playlist_warning() const { return pattern_warning; }

	tick_type pattern_length(std::uint64_t pattern) const;
	tick_type clip_duration(const pattern_clip& clip) const;
	bool backbone_trimmed() const;
	std::string playlist_conflict() const;
	void resolve_playlist_conflicts();
	std::uint64_t create_pattern(std::string name, tick_type length);
	std::uint64_t extract_pattern(std::string name);
	void update_pattern(std::uint64_t pattern, std::string name, tick_type length);
	void remove_pattern(std::uint64_t pattern);
	std::uint64_t place_pattern(std::uint64_t pattern, tick_type start);
	std::uint64_t duplicate_clip(std::uint64_t id);
	std::uint64_t make_unique(std::uint64_t id);
	void update_clip(std::uint64_t id, tick_type start, tick_type offset, tick_type length);
	void remove_clip(std::uint64_t id);
	std::shared_ptr<midi_editor> edit_pattern(std::uint64_t id) const;
	void apply_pattern(std::uint64_t id, const midi_editor& draft);

	// A standalone pattern is a plain MIDI with the source at tick zero.
	// Preserve trailing rests via End of Track as well as the note positions.
	bool export_pattern(std::uint64_t id, const std::wstring& filepath) const;
	std::uint64_t import_pattern(const std::wstring& filepath, std::string name, bool include_events = false);
	void move_selection_to_track(std::uint16_t track);

	// Event ownership and conflict review

	std::vector<pattern_event> pattern_events(std::uint64_t owner) const;

	// Origins can represent two local timelines, or a clip's start and
	// offset. Check every mapped point before altering either owner.
	void transfer_pattern_events(std::uint64_t from, std::uint64_t to,
		const std::vector<std::size_t>& indices, tick_type from_origin, tick_type to_origin, bool copy);
	pattern_comparison compare_patterns(std::uint64_t original, std::uint64_t variant) const;
	void keep_patterns_separate(std::uint64_t variant);
	void merge_patterns(const pattern_comparison& comparison,
		const std::vector<std::size_t>& selected_rows, bool relink);

	// Immutable playback snapshot shared by independent readers for audio and video.
	struct editor_event_source : playback_event_source
	{
		// A channel-voice controller/program/pitch event, ready to send.
		struct control_ev
		{
			tick_type tick;
			std::uint32_t short_msg;
		};

		// Pending note-off, awaiting its turn in the end_tick-ordered min-heap.
		struct off_entry
		{
			tick_type end_tick;
			std::uint8_t key;
			std::uint8_t channel;
			std::uint16_t track_index;
			// std::priority_queue is a max-heap; invert so top() is the earliest end.
			bool operator<(const off_entry& o) const { return end_tick > o.end_tick; }
		};

		editor_event_source(std::vector<piano_note>&& notes,
			std::vector<control_ev>&& controls,
			std::vector<std::pair<tick_type, std::uint32_t>>&& tempo,
			std::uint16_t ppqn, std::shared_ptr<const loaded_note_data> base = {},
			std::unordered_set<note_id_type> suppressed = {});
		std::shared_ptr<editor_event_source> fork_reader() const;
		std::uint64_t total_duration_us() const override;
		void rewind() override;
		void seek(std::uint64_t target_us) override;
		bool next(generated_event& out) override;

	private:
		struct snapshot_data;
		explicit editor_event_source(std::shared_ptr<const snapshot_data> data,
			std::optional<std::uint64_t> duration = {});
		static std::uint32_t smsg(std::uint8_t status, std::uint8_t d1, std::uint8_t d2 = 0);
		static std::uint64_t ticks_to_us(std::uint64_t delta_ticks,
			std::uint32_t tempo, std::uint16_t ppqn);
		static tick_type us_to_ticks(std::uint64_t delta_us,
			std::uint32_t tempo, std::uint16_t ppqn);
		std::uint64_t advance_us_to(tick_type tick);
		tick_type tick_at_us(std::uint64_t target_us) const;
		std::uint64_t us_at_tick_scan(tick_type target) const;
		std::shared_ptr<const snapshot_data> data_;
		const std::vector<piano_note>& base_notes_;
		const std::vector<piano_note>& notes_; // sparse edited/inserted notes, sorted
		const std::vector<control_ev>& controls_;
		const std::vector<std::pair<tick_type, std::uint32_t>>& tempo_;
		std::uint16_t ppqn_;
		std::uint64_t total_us_;

		// Iteration state (reset by rewind)
		std::size_t on_idx_ = 0;
		std::size_t base_idx_ = 0;
		std::size_t raw_idx_ = 0;
		std::priority_queue<off_entry> off_heap_;

		// Reconstructed channel state emitted first after a seek (bounded set)
		std::vector<generated_event> seek_state_;
		std::size_t seek_state_idx_ = 0;
		std::vector<piano_note> seek_held_notes_;
		std::size_t seek_held_idx_ = 0;
		std::uint64_t seek_target_us_ = 0;
		bool seek_anchor_pending_ = false;

		// Monotonic tick->us walker state
		std::size_t tempo_idx_ = 0;
		tick_type seg_tick_ = 0;
		std::uint64_t seg_us_ = 0;
		std::uint32_t cur_tempo_ = 500000;
	};

	// Share the unmodified Backbone and snapshot arrangement edits under the editor lock.
	std::unique_ptr<playback_event_source> make_playback_source() const;

private:
	std::wstring filename;
	std::unique_ptr<dixelu::memory_mapped_file_reader> mmap_file;

	// Load progress state (only touched while load_file runs)
	const std::uint8_t* progress_begin = nullptr;
	const std::uint8_t* progress_next_report = nullptr;
	std::uint64_t progress_total = 0;
	std::uint64_t progress_chunk = 0;

	void report_load_progress(const std::uint8_t* cur);

	// Editor-friendly base note list, built once while loading and kept sorted by
	// start_tick. Interactive edits do not rewrite this potentially enormous
	// vector: changed/inserted notes live in a sparse overlay and base notes that
	// they replace (or delete) are suppressed by id. This keeps a one-note edit
	// independent of the total MIDI size.
	// Playback retains the immutable loaded vector; reloading replaces its
	// owner so existing readers keep their original score without copying it.
	struct loaded_note_data
	{
		static constexpr std::size_t block_size = 1024;
		std::vector<piano_note> notes;
		std::vector<tick_type> block_max_end;
	};
	std::shared_ptr<loaded_note_data> notes_storage = std::make_shared<loaded_note_data>();
	std::vector<piano_note>& base_notes() const { return notes_storage->notes; }
	std::unordered_map<note_id_type, piano_note> edited_notes;
	std::unordered_set<note_id_type> suppressed_base_note_ids;
	mutable std::vector<note_id_type> base_note_index_by_id;
	std::size_t logical_note_count = 0;
	// Advances on every note change (edit, undo, load), so a frontend can cache
	// per-view derived data such as which tracks have notes in the viewport.
	std::uint64_t note_generation = 0;
	std::map<std::uint16_t, track_info> tracks;

	// Sorted-base query acceleration (rebuilt after loading):
	// block_max_end frees range scans from walking back a worst-case note length,
	// and the per-track index lets a one-track view skip other tracks entirely.
	// The dense id->base-index table costs eight bytes per loaded note. Sparse
	// edit state costs memory only for notes touched in this session.
	mutable bool notes_order_dirty = true;
	mutable tick_type cached_max_end_tick = 0;
	mutable std::unordered_map<std::uint16_t, std::vector<std::uint32_t>> base_indices_by_track;

	// Tempo map captured from the source file (tick, microseconds per quarter note).
	// Used for time computations only; the events themselves live in raw_track_events.
	std::vector<std::pair<tick_type, std::uint32_t>> tempo_events;

	/**
	 * Non-note event captured verbatim from the source file so it survives a save
	 * (CC, program change, pitch bend, aftertouch, meta, sysex).
	 * bytes holds the full normalized event: status byte, data, and for meta/sysex
	 * the type byte and VLV-encoded length.
	 */
	struct raw_event
	{
		tick_type tick;
		std::vector<base_type> bytes;
	};
	std::map<std::uint16_t, std::vector<raw_event>> raw_track_events;
	pattern_playlist arrangement;
	std::uint64_t playlist_revision = 0;
	bool pattern_draft = false;
	std::string pattern_warning;
	tick_type loaded_end_tick = 0;
	std::uint64_t next_pattern_id = 1, next_clip_id = 1;
	mutable std::optional<std::uint64_t> checked_playlist_generation;
	mutable std::string cached_conflict;

	// Track edits apply to (piano roll focus); notes of other tracks are shown dimmed
	std::uint16_t active_track = 0;

	// Note-set selection: ids of the selected notes. Ids are stable across
	// moves and velocity edits, so the selection follows the notes.
	note_selection selected_notes;

	// Monotonic source for piano_note::id; never reused within a session
	note_id_type next_note_id = 1;

	// Copy/paste buffer; notes keep their original ticks and channels,
	// paste retargets them onto the active track
	std::vector<piano_note> clipboard;

	// Undo/Redo stacks
	std::vector<std::unique_ptr<edit_operation>> undo_stack;
	std::vector<std::unique_ptr<edit_operation>> redo_stack;
	std::unique_ptr<edit_operation> tool_preview;
	bool tool_preview_session = false;
	bool tool_preview_was_dirty = false;
	note_selection tool_preview_original_selection;
	static constexpr size_t max_undo_depth = 100;

	// State flags
	std::atomic_bool is_dirty;
	std::atomic_bool is_loaded;
	// Recursive: public entry points lock, and some of them call other locking getters.
	// Guards notes/tracks/tempo/selection/view state against the GL thread drawing
	// while a worker thread loads or edits.
	mutable std::recursive_mutex editor_mutex;

	// PPQN from MIDI file
	std::uint16_t ppqn;
	tick_type ticks_per_beat;

	// View state (for piano roll rendering)
	tick_type view_start_tick;
	tick_type view_duration_ticks;
	std::uint8_t view_key_low;
	std::uint8_t view_key_high;
	float zoom_level;

	struct meta_change_op;
	struct tempo_change_op;
	struct tempo_batch_op;
	struct raw_control_change_op;
	struct raw_control_change_batch_op;
	struct raw_control_range_op;

	void push_undo(std::unique_ptr<edit_operation> op);
	static constexpr note_id_type invalid_note_index =
		std::numeric_limits<note_id_type>::max();
	void rebuild_base_note_index() const;
	const piano_note* find_base_note_by_id(note_id_type id);
	const piano_note* find_base_note_by_id(note_id_type id) const;
	const piano_note* find_note_by_id(note_id_type id);
	const piano_note* find_note_by_id(note_id_type id) const;
	void update_cached_bounds(const piano_note& note);

	// Undoing a large edit leaves these hash containers empty but with huge
	// bucket arrays; an empty lookup still touched that table on some STLs,
	// slowing every base-note scan. Release the capacity once they empty.
	void release_empty_overlays();

	// Store a new value for an existing logical note. If it has returned exactly
	// to its loaded value (normally through undo), discard the overlay entry.
	void replace_note(piano_note value);
	void add_note(piano_note value);
	bool remove_note_by_id(note_id_type id);
	std::vector<piano_note> materialize_logical_notes() const;
	std::vector<note_id_type> selected_ids_vector() const;

	// Drop selected ids whose notes no longer exist (after undo of an insert etc.)
	void prune_selection(std::uint16_t track = all_tracks);
	void mark_dirty();

	// For edits that cannot change note geometry (velocity, raw/meta events):
	// the sorted-scan index stays valid, so skip the O(N) re-index
	void mark_dirty_keep_order() { is_dirty = true; }

	/**
	 * Restore the sorted-scan invariants after a geometry edit. Lazy: runs on
	 * the next query, not per edit. Requires editor_mutex to be held.
	 */
	void ensure_note_order() const;
	static std::uint16_t clamp_control_value(control_lane lane, std::uint16_t value);
	static bool is_tempo_event(const raw_event& event);
	static std::vector<base_type> make_tempo_event_bytes(std::uint32_t tempo_us);
	std::vector<std::pair<std::uint16_t, raw_event>> remove_tempo_events_at(tick_type tick);
	void rebuild_tempo_events();
	void sort_tempo_events();
	static std::uint8_t control_cc_number(control_lane lane);
	static std::vector<base_type> make_control_event_bytes(control_lane lane,
		std::uint8_t channel, std::uint16_t value);
	static bool is_meta_event(const raw_event& event);
	static std::span<const base_type> meta_payload(const raw_event& event);
	static bool decode_control_event(
		const raw_event& ev,
		control_lane lane,
		std::uint8_t channel,
		std::uint16_t& value);
	std::optional<raw_event> remove_control_event_at(
		std::uint16_t track,
		control_lane lane,
		std::uint8_t channel,
		tick_type tick);
	void sort_raw_track(std::uint16_t track);
	double seconds_at_tick_unlocked(tick_type target_tick) const;
	static constexpr tick_type min_view_duration = 16;

	// Change zoom while keeping the view centre in place
	void set_zoomed_duration(tick_type new_duration);

	// Pattern editing, projection and change tracking
	static constexpr tick_type pattern_tick_limit = INT64_MAX;
	struct playlist_op;
	struct event_position;
	static pattern_clip& find_clip(pattern_playlist& list, std::uint64_t id);
	static void check_window(const pattern_clip& clip, tick_type extent);
	static void check_source(const std::string& name, tick_type length);
	void commit_playlist(pattern_playlist next, std::vector<piano_note> extracted = {}, std::size_t count = 0,
		std::map<std::uint16_t, std::vector<raw_event>> raw_replacements = {});
	static std::uint64_t allocate_playlist_id(std::uint64_t& counter);
	static std::uint16_t output_track(const pattern_clip& clip, std::uint16_t track);
	static std::optional<piano_note> project_note(const piano_note& source,
		const pattern_clip& clip, tick_type duration);
	bool backbone_changed() const;

	// Reserve the whole window on every track the source uses, including
	// its rests. Backbone reserves only the intervals of its actual notes.
	std::string check_collisions(pattern_playlist& list, bool resolve, std::size_t& track_count) const;
	static bool event_order(const pattern_event& a, const pattern_event& b);
	static bool transferable_event(const raw_event& event);
	static bool has_pattern_tempo(const pattern_playlist& list);
	std::vector<event_position> backbone_event_positions() const;
	static void clear_pattern_comparisons(pattern_playlist& list, std::uint64_t id);
	static void check_variant_extent(const pattern_playlist& list, std::uint64_t id, tick_type length);
	static bool matching_pattern_events(const pattern_source& original,
		const pattern_source& variant, tick_type offset);

	// MIDI input and output
	struct track_event_sink;
	struct track_part;
	struct pattern_codec;
	static bool is_pattern_tag(const raw_event& event);
	void append_pattern_tags(std::map<std::uint16_t, std::vector<raw_event>>& raw) const;
	void decode_pattern_tags();
	static void write_be16(std::ostream& out, std::uint16_t v);
	static void write_be32(std::ostream& out, std::uint32_t v);
	bool write_midi_track(std::ostream& out, std::vector<piano_note>& track_notes,
		std::vector<raw_event>& raw_events, std::uint32_t& physical_count,
		std::uint16_t logical_track, std::uint32_t byte_limit = UINT32_MAX, tick_type end_tick = 0) const;
	void rejoin_split_tracks();
	bool write_midi_from_notes(const std::wstring& filepath, bool tagged = true,
		std::uint32_t byte_limit = UINT32_MAX, tick_type end_tick = 0) const;

	// Shared traversal templates are defined in midi_editor_internal.h.
	template<typename func_type>
	void for_each_logical_note(func_type&& fn) const;
	template<typename func_type>
	void for_each_base_note_intersecting(tick_type start, tick_type end, func_type&& fn,
		std::uint16_t track_filter = all_tracks) const;
	template<typename func_type>
	void for_each_edited_note_intersecting(tick_type start, tick_type end, func_type&& fn,
		std::uint16_t track_filter = all_tracks) const;
	template<typename func_type>
	void for_each_note_intersecting(tick_type start, tick_type end, func_type&& fn,
		std::uint16_t track_filter = all_tracks) const;
	template<typename value_type, typename comparator_type>
	static void append_sorted_edits(std::vector<value_type>& result,
		std::vector<value_type>& edits, comparator_type compare);
	template<class F>
	void for_each_arranged_note(F&& emit, bool include_backbone = true) const;
	template<class F>
	void for_each_pattern_event(F&& emit) const;
	template<class F>
	void for_each_song_event(F&& emit) const;
};

#endif // SAFC_MIDI_EDITOR
