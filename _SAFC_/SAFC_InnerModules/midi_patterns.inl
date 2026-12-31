// Included in midi_editor. The ordinary piano roll owns Backbone notes.
// A source is edited in an isolated roll and replaced in one history step.
private:
	static constexpr tick_type pattern_tick_limit = INT64_MAX;

	struct playlist_op : edit_operation
	{
		pattern_playlist other;
		std::vector<piano_note> extracted;
		// A transfer swaps only the Backbone tracks it actually touched.
		std::map<std::uint16_t, std::vector<raw_event>> raw_replacements;
		std::size_t old_tracks, new_tracks;

		void exchange(midi_editor& editor)
		{
			for (auto& [track, events] : raw_replacements)
				events.swap(editor.raw_track_events[track]);
			std::swap(other, editor.arrangement);
			++editor.playlist_revision;
			editor.checked_playlist_generation.reset();
			if (!raw_replacements.empty() || has_pattern_tempo(other) || has_pattern_tempo(editor.arrangement))
				editor.rebuild_tempo_events();
			editor.mark_dirty();
		}
		void execute(midi_editor& editor) override
		{
			for (auto i = old_tracks; i < new_tracks; ++i)
				editor.tracks.try_emplace(std::uint16_t(i));
			for (const auto& note : extracted)
			{
				editor.remove_note_by_id(note.id);
				editor.selected_notes.erase(note.id);
			}
			exchange(editor);
		}
		void undo(midi_editor& editor) override
		{
			for (auto i = old_tracks; i < new_tracks; ++i)
				editor.tracks.erase(std::uint16_t(i));
			if (editor.active_track >= old_tracks)
				editor.active_track = 0;
			for (const auto& note : extracted)
			{
				editor.add_note(note);
				editor.selected_notes.insert(note.id);
			}
			exchange(editor);
		}
		std::string description() const override { return "Edit playlist"; }
	};

	static pattern_clip& find_clip(pattern_playlist& list, std::uint64_t id)
	{
		for (auto& clip : list.clips)
			if (clip.id == id)
				return clip;
		throw std::runtime_error("Select an existing clip.");
	}

	static void check_window(const pattern_clip& clip, tick_type extent)
	{
		if (clip.offset >= extent || clip.length > extent - clip.offset)
			throw std::runtime_error("The offset and length must fit inside the source.");
		const auto duration = clip.length ? clip.length : extent - clip.offset;
		if (duration > pattern_tick_limit || clip.start > pattern_tick_limit - duration)
			throw std::runtime_error("The clip ends beyond the supported tick range.");
	}

	static void check_source(const std::string& name, tick_type length)
	{
		if (name.empty() || name.size() > 4096 || name.find('\0') != std::string::npos)
			throw std::runtime_error("Use a pattern name between 1 and 4096 bytes.");
		if (!length || length > pattern_tick_limit)
			throw std::runtime_error("Use a positive pattern length within the supported tick range.");
	}

	void commit_playlist(pattern_playlist next, std::vector<piano_note> extracted = {}, std::size_t count = 0,
		std::map<std::uint16_t, std::vector<raw_event>> raw_replacements = {})
	{
		if (count > all_tracks)
			throw std::runtime_error("The playlist would exceed 65,535 MIDI tracks.");
		auto op = std::make_unique<playlist_op>();
		op->other = std::move(next);
		op->extracted = std::move(extracted);
		op->raw_replacements = std::move(raw_replacements);
		op->old_tracks = tracks.size();
		op->new_tracks = std::max(count, tracks.size());
		op->execute(*this);
		push_undo(std::move(op));
	}

	static std::uint64_t allocate_playlist_id(std::uint64_t& counter)
	{
		if (counter > INT64_MAX)
			throw std::runtime_error("No more playlist identifiers are available.");
		return counter++;
	}

	static std::uint16_t output_track(const pattern_clip& clip, std::uint16_t track)
	{
		const auto it = clip.routes.find(track);
		return it == clip.routes.end() ? track : it->second;
	}

	static std::optional<piano_note> project_note(const piano_note& source,
		const pattern_clip& clip, tick_type duration)
	{
		const auto begin = std::max(source.start_tick, clip.offset);
		const auto end = std::min(source.end_tick, clip.offset + duration);
		if (begin >= end)
			return {};
		auto result = source;
		result.start_tick = clip.start + (begin - clip.offset);
		result.end_tick = clip.start + (end - clip.offset);
		result.track_index = output_track(clip, source.track_index);
		return result;
	}

	bool backbone_changed() const
	{
		const auto& main = arrangement.clips.front();
		return main.start || main.offset || main.length;
	}

	template<class F>
	void for_each_arranged_note(F&& emit, bool include_backbone = true) const
	{
		if (include_backbone)
		{
			if (!backbone_changed())
				for_each_logical_note(emit);
			else
			{
				const auto& main = arrangement.clips.front();
				const auto duration = clip_duration(main);
				for_each_logical_note([&](const piano_note& note)
				{
					if (const auto rendered = project_note(note, main, duration))
						emit(*rendered);
				});
			}
		}
		for (const auto& clip : arrangement.clips)
		{
			if (!clip.pattern)
				continue;
			const auto duration = clip_duration(clip);
			for (const auto& note : *arrangement.patterns.at(clip.pattern).notes)
			{
				if (note.start_tick >= clip.offset + duration)
					break; // All source rolls are sorted by onset.
				if (const auto rendered = project_note(note, clip, duration))
					emit(*rendered);
			}
		}
	}

	// Reserve the whole window on every track the source uses, including
	// its rests. Backbone reserves only the intervals of its actual notes.
	std::string check_collisions(pattern_playlist& list, bool resolve, std::size_t& track_count) const
	{
		using interval_map = std::map<tick_type, std::pair<tick_type, std::uint64_t>>;
		std::map<std::uint16_t, interval_map> reserved;
		std::map<std::uint64_t, std::set<std::uint16_t>> occupied;
		const auto& main = list.clips.front();
		const auto main_end = main.start + clip_duration(main);
		for (auto& clip : list.clips)
		{
			if (!clip.pattern)
				continue;
			auto [entry, inserted] = occupied.try_emplace(clip.pattern);
			if (inserted)
				for (const auto& note : *list.patterns.at(clip.pattern).notes)
					entry->second.insert(note.track_index);
			const auto end = clip.start + clip_duration(clip);
			for (const auto source : entry->second)
			{
				auto dest = output_track(clip, source);
				auto& windows = reserved[dest];
				auto next = windows.lower_bound(clip.start);
				if (next != windows.begin() && std::prev(next)->second.first > clip.start)
					--next;
				const bool overlap = next != windows.end() && next->first < end;
				bool backbone = false;
				if (!overlap && main.start < end && clip.start < main_end)
				{
					const auto lo = main.offset + (std::max(clip.start, main.start) - main.start);
					const auto hi = main.offset + (std::min(end, main_end) - main.start);
					for_each_note_intersecting(lo, hi, [&](const piano_note&) { backbone = true; }, dest);
				}
				if (backbone || overlap)
				{
					if (!resolve)
						return "Track " + std::to_string(dest) + " overlaps: clip " +
							std::to_string(clip.id) + " and " +
							(backbone ? "Backbone" : "clip " + std::to_string(next->second.second)) +
							" at ticks " + std::to_string(clip.start) + "-" + std::to_string(end) + ".";
					if (track_count >= all_tracks)
						throw std::runtime_error("No free MIDI tracks remain. Move or trim the clips.");
					dest = std::uint16_t(track_count++);
					clip.routes[source] = dest;
				}
				reserved[dest].emplace(clip.start, std::pair{end, clip.id});
			}
		}
		return {};
	}

public:
	// UI reads the playlist on its owning thread between worker jobs.
	const pattern_playlist& playlist() const { return arrangement; }
	const std::string& playlist_warning() const { return pattern_warning; }

	tick_type pattern_length(std::uint64_t pattern) const
	{
		if (pattern)
			return arrangement.patterns.at(pattern).length;
		const auto& main = arrangement.clips.front();
		const auto end = get_note_count() ? get_total_ticks() : 0;
		return std::max(end, main.offset + std::max<tick_type>(1, main.length));
	}

	tick_type clip_duration(const pattern_clip& clip) const
	{
		return clip.length ? clip.length : pattern_length(clip.pattern) - clip.offset;
	}

	bool backbone_trimmed() const
	{
		const auto& main = arrangement.clips.front();
		return main.offset || (main.length && main.length < get_total_ticks());
	}

	std::string playlist_conflict() const
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		if (checked_playlist_generation != note_generation)
		{
			auto copy = arrangement;
			auto count = tracks.size();
			cached_conflict = check_collisions(copy, false, count);
			checked_playlist_generation = note_generation;
		}
		return cached_conflict;
	}

	void resolve_playlist_conflicts()
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto next = arrangement;
		auto count = tracks.size();
		check_collisions(next, true, count);
		if (count != tracks.size())
			commit_playlist(std::move(next), {}, count);
	}

	std::uint64_t create_pattern(std::string name, tick_type length)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		check_source(name, length);
		auto next = arrangement;
		const auto id = allocate_playlist_id(next_pattern_id);
		next.patterns.emplace(id, pattern_source{id, std::move(name), length,
			std::make_shared<const std::vector<piano_note>>()});
		commit_playlist(std::move(next));
		return id;
	}

	std::uint64_t extract_pattern(std::string name)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto selected = get_selected_notes();
		if (selected.empty())
			throw std::runtime_error("Select notes on the Backbone piano roll first.");
		const auto begin = selected.front().start_tick;
		const auto& main = arrangement.clips.front();
		const auto end = main.offset + clip_duration(main);
		if (begin < main.offset)
			throw std::runtime_error("The selection starts outside the Backbone clip. Extend it first.");
		auto notes = std::make_shared<std::vector<piano_note>>(selected);
		tick_type length = 0;
		for (auto& note : *notes)
		{
			if (note.end_tick > end || note.start_tick >= note.end_tick)
				throw std::runtime_error("Extract only complete notes inside the Backbone clip.");
			note.start_tick -= begin;
			note.end_tick -= begin;
			length = std::max(length, note.end_tick);
		}
		check_source(name, length);
		auto next = arrangement;
		const auto id = allocate_playlist_id(next_pattern_id);
		next.patterns.emplace(id, pattern_source{id, std::move(name), length, std::move(notes)});
		next.clips.push_back({allocate_playlist_id(next_clip_id), id, main.start + (begin - main.offset), 0, 0, {}});
		check_window(next.clips.back(), length);
		commit_playlist(std::move(next), std::move(selected));
		return id;
	}

	void update_pattern(std::uint64_t pattern, std::string name, tick_type length)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		check_source(name, length);
		auto next = arrangement;
		auto& source = next.patterns.at(pattern);
		if (length == source.length && name == source.name)
			return;
		if (length < source.length)
		{
			for (const auto& note : *source.notes)
				if (note.end_tick > length)
					throw std::runtime_error("Trim the clip or shorten the source notes first.");
			if (!source.events->empty() && source.events->back().tick >= length)
				throw std::runtime_error("Move the events past the new pattern end first.");
		}
		check_variant_extent(next, pattern, length);
		for (const auto& clip : next.clips)
			if (clip.pattern == pattern)
				check_window(clip, length);
		source.name = std::move(name);
		source.length = length;
		commit_playlist(std::move(next));
	}

	void remove_pattern(std::uint64_t pattern)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto next = arrangement;
		if (!pattern || !next.patterns.erase(pattern))
			throw std::runtime_error("Select a removable pattern.");
		clear_pattern_comparisons(next, pattern);
		std::erase_if(next.clips, [&](const auto& clip) { return clip.pattern == pattern; });
		commit_playlist(std::move(next));
	}

	std::uint64_t place_pattern(std::uint64_t pattern, tick_type start)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		if (!arrangement.patterns.contains(pattern))
			throw std::runtime_error("Choose a pattern to place.");
		auto next = arrangement;
		const auto id = allocate_playlist_id(next_clip_id);
		next.clips.push_back({id, pattern, start, 0, 0, {}});
		check_window(next.clips.back(), pattern_length(pattern));
		commit_playlist(std::move(next));
		return id;
	}

	std::uint64_t duplicate_clip(std::uint64_t id)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		if (!id)
			throw std::runtime_error("There is only one Backbone clip.");
		auto next = arrangement;
		auto clip = find_clip(next, id);
		clip.start += clip_duration(clip);
		check_window(clip, pattern_length(clip.pattern));
		clip.id = allocate_playlist_id(next_clip_id);
		next.clips.push_back(clip);
		commit_playlist(std::move(next));
		return clip.id;
	}

	std::uint64_t make_unique(std::uint64_t id)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto next = arrangement;
		auto& clip = find_clip(next, id);
		auto copy = next.patterns.at(clip.pattern);
		copy.name += " (copy)";
		check_source(copy.name, copy.length);
		const auto pattern = allocate_playlist_id(next_pattern_id);
		copy.id = clip.pattern = pattern;
		next.patterns.emplace(pattern, std::move(copy));
		commit_playlist(std::move(next));
		return pattern;
	}

	void update_clip(std::uint64_t id, tick_type start, tick_type offset, tick_type length)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto next = arrangement;
		auto& clip = find_clip(next, id);
		if (start == clip.start && offset == clip.offset && length == clip.length)
			return;
		clip.start = start;
		clip.offset = offset;
		clip.length = length;
		check_window(clip, pattern_length(clip.pattern));
		commit_playlist(std::move(next));
	}

	void remove_clip(std::uint64_t id)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto next = arrangement;
		if (!id || !std::erase_if(next.clips, [&](const auto& clip) { return clip.id == id; }))
			throw std::runtime_error("Select a removable clip.");
		commit_playlist(std::move(next));
	}

	std::shared_ptr<midi_editor> edit_pattern(std::uint64_t id) const
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		const auto& source = arrangement.patterns.at(id);
		auto draft = std::make_shared<midi_editor>();
		draft->ppqn = ppqn;
		draft->ticks_per_beat = ppqn;
		draft->pattern_draft = true;
		for (const auto& event : *source.events)
			draft->raw_track_events[event.track].push_back({event.tick, event.bytes});
		draft->rebuild_tempo_events();
		if (draft->tempo_events.empty())
			draft->tempo_events = tempo_events;
		draft->tracks = tracks;
		draft->active_track = active_track;
		draft->base_notes() = *source.notes;
		for (auto& note : draft->base_notes())
			note.id = draft->next_note_id++;
		if (!source.notes->empty())
			draft->active_track = source.notes->front().track_index;
		draft->logical_note_count = source.notes->size();
		draft->rebuild_base_note_index();
		draft->ensure_note_order();
		draft->is_loaded = true;
		draft->set_view_range(0, source.length);
		draft->set_view_keys(view_key_low, view_key_high);
		return draft;
	}

	void apply_pattern(std::uint64_t id, const midi_editor& draft)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto next = arrangement;
		auto& source = next.patterns.at(id);
		auto notes = draft.get_all_notes();
		auto events = draft.pattern_events(0);
		for (const auto& event : events)
		{
			if (!tracks.contains(event.track) || event.tick >= pattern_tick_limit)
				throw std::runtime_error("The pattern event is outside the song's track or tick range.");
			source.length = std::max(source.length, event.tick + 1);
		}
		for (const auto& note : notes)
		{
			if (!tracks.contains(note.track_index) || note.start_tick >= note.end_tick)
				throw std::runtime_error("Use valid song tracks and positive note lengths.");
			source.length = std::max(source.length, note.end_tick);
		}
		check_source(source.name, source.length);
		check_variant_extent(next, id, source.length);
		for (const auto& clip : next.clips)
			if (clip.pattern == id)
				check_window(clip, source.length);
		source.notes = std::make_shared<const std::vector<piano_note>>(std::move(notes));
		source.events = std::make_shared<const std::vector<pattern_event>>(std::move(events));
		commit_playlist(std::move(next));
	}

	// A standalone pattern is a plain MIDI with the source at tick zero.
	// Preserve trailing rests via End of Track as well as the note positions.
	bool export_pattern(std::uint64_t id, const std::wstring& filepath) const
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		auto draft = edit_pattern(id);
		return draft->write_midi_from_notes(filepath, false, UINT32_MAX, pattern_length(id));
	}

	std::uint64_t import_pattern(const std::wstring& filepath, std::string name, bool include_events = false)
	{
		midi_editor imported;
		if (!imported.load_file(filepath))
			throw std::runtime_error("Could not read the pattern MIDI.");
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		const auto scale = [&](tick_type position)
		{
			const auto q = position / imported.ppqn, r = position % imported.ppqn;
			if (q > pattern_tick_limit / ppqn)
				throw std::runtime_error("Imported MIDI is too long for this PPQN.");
			return q * ppqn + (r * ppqn + imported.ppqn / 2) / imported.ppqn;
		};
		auto notes = std::make_shared<std::vector<piano_note>>();
		tick_type length = std::max<tick_type>(1, scale(imported.loaded_end_tick));
		std::size_t count = 1;
		imported.for_each_arranged_note([&](piano_note note)
		{
			note.start_tick = scale(note.start_tick);
			note.end_tick = std::max(note.start_tick + 1, scale(note.end_tick));
			length = std::max(length, note.end_tick);
			count = std::max(count, std::size_t(note.track_index) + 1);
			notes->push_back(note);
		});
		std::sort(notes->begin(), notes->end());
		auto events = std::make_shared<std::vector<pattern_event>>();
		if (include_events)
		{
			*events = imported.pattern_events(0);
			imported.for_each_pattern_event([&](const pattern_clip&, std::size_t, std::uint16_t track,
				tick_type tick, const auto& bytes) { events->push_back({track, tick, bytes}); });
			std::stable_sort(events->begin(), events->end(), event_order);
			for (auto& event : *events)
			{
				event.tick = scale(event.tick);
				length = std::max(length, event.tick + 1);
				count = std::max(count, std::size_t(event.track) + 1);
			}
			// Different input ticks can round onto the same output tick.
			std::stable_sort(events->begin(), events->end(), event_order);
		}
		check_source(name, length);
		auto next = arrangement;
		const auto id = allocate_playlist_id(next_pattern_id);
		next.patterns.emplace(id, pattern_source{id, std::move(name), length, std::move(notes), std::move(events)});
		commit_playlist(std::move(next), {}, count);
		return id;
	}

	void move_selection_to_track(std::uint16_t track)
	{
		std::lock_guard<std::recursive_mutex> lock(editor_mutex);
		if (!tracks.contains(track) || selected_notes.empty())
			return;
		auto before = get_selected_notes();
		auto after = before;
		for (auto& note : after)
			note.track_index = track;
		if (before != after)
			commit_note_tool(std::move(before), std::move(after), "Move to track", false);
	}
