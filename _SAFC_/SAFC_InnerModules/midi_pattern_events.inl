// Included inside midi_editor. A local event is a point in [0, source.length).
// Its ownership is explicit so unrelated automation can share a clip's track.
private:
	static bool event_order(const pattern_event& a, const pattern_event& b)
	{
		return std::tie(a.tick, a.track) < std::tie(b.tick, b.track);
	}

	static bool transferable_event(const raw_event& event)
	{
		const auto& bytes = event.bytes;
		if (bytes.size() < 2)
			return false;
		const auto status = bytes[0];
		if (status < 0xF0)
		{
			const auto size = (status & 0xE0) == 0xC0 ? 2u : 3u;
			return status >= 0xA0 && bytes.size() == size &&
				std::all_of(bytes.begin() + 1, bytes.end(), [](auto b) { return b < 128; });
		}
		if (status != 0xFF && status != 0xF0 && status != 0xF7)
			return false;
		if (status == 0xFF && (bytes[1] == 0x03 || bytes[1] == 0x2F || bytes[1] >= 0x80))
			return false; // Track names and End of Track belong to the physical track.

		std::size_t pos = status == 0xFF ? 2 : 1;
		std::size_t length = 0;
		for (unsigned i = 0; ; ++i)
		{
			if (i == 4 || pos == bytes.size())
				return false;
			const auto b = bytes[pos++];
			if (!i && b == 0x80)
				return false;
			length = (length << 7) | (b & 127);
			if (!(b & 0x80))
				break;
		}
		if (length != bytes.size() - pos)
			return false;
		if (status == 0xFF && bytes[1] == 0x7F && length >= 6)
		{
			const auto* payload = bytes.data() + pos;
			if (!std::memcmp(payload, "\x7D" "SAFC", 5) &&
				(payload[5] == 'G' || payload[5] == 'S' ||
					(length >= 8 && !std::memcmp(payload + 5, "PAT", 3))))
				return false;
		}
		return true;
	}

	static bool has_pattern_tempo(const pattern_playlist& list)
	{
		for (const auto& [id, pattern] : list.patterns)
			for (const auto& event : *pattern.events)
				if (event.bytes.size() == 6 && event.bytes[0] == 0xFF && event.bytes[1] == 0x51)
					return true;
		return false;
	}

	template<class F>
	void for_each_pattern_event(F&& emit) const
	{
		for (const auto& clip : arrangement.clips)
		{
			if (!clip.pattern)
				continue;
			const auto& source = arrangement.patterns.at(clip.pattern);
			const auto& events = *source.events;
			const auto end = clip.offset + clip_duration(clip);
			auto it = std::lower_bound(events.begin(), events.end(), clip.offset,
				[](const pattern_event& event, tick_type tick) { return event.tick < tick; });
			for (; it != events.end() && it->tick < end; ++it)
				emit(clip, std::size_t(it - events.begin()), output_track(clip, it->track),
					clip.start + (it->tick - clip.offset), it->bytes);
		}
	}

	// Consumers stable-sort by tick. Match the file's ordering for ties:
	// destination track, then Backbone, then playlist order within the track.
	template<class F>
	void for_each_song_event(F&& emit) const
	{
		using ref = std::pair<tick_type, const std::vector<base_type>*>;
		std::map<std::uint16_t, std::vector<ref>> projected;
		for_each_pattern_event([&](const pattern_clip&, std::size_t, std::uint16_t track,
			tick_type tick, const auto& bytes) { projected[track].emplace_back(tick, &bytes); });
		auto next = projected.begin();
		auto emit_track = [&]
		{
			for (const auto& [tick, bytes] : next->second)
				emit(tick, *bytes);
			++next;
		};
		for (const auto& [track, events] : raw_track_events)
		{
			while (next != projected.end() && next->first < track)
				emit_track();
			for (const auto& event : events)
				emit(event.tick, event.bytes);
		}
		while (next != projected.end())
			emit_track();
	}

	struct event_position
	{
		std::uint16_t track;
		std::size_t index;
		tick_type tick;
	};

	std::vector<event_position> backbone_event_positions() const
	{
		std::vector<event_position> positions;
		for (const auto& [track, events] : raw_track_events)
			for (std::size_t i = 0; i < events.size(); ++i)
				if (transferable_event(events[i]))
					positions.push_back({track, i, events[i].tick});
		std::stable_sort(positions.begin(), positions.end(),
			[](const auto& a, const auto& b) { return a.tick < b.tick; });
		return positions;
	}

public:
	std::vector<pattern_event> pattern_events(std::uint64_t owner) const
	{
		std::lock_guard lock(editor_mutex);
		if (owner)
			return *arrangement.patterns.at(owner).events;
		std::vector<pattern_event> result;
		const auto positions = backbone_event_positions();
		result.reserve(positions.size());
		for (const auto& pos : positions)
			result.push_back({pos.track, pos.tick, raw_track_events.at(pos.track)[pos.index].bytes});
		return result;
	}

	// Origins can represent two local timelines, or a clip's start and
	// offset. Check every mapped point before altering either owner.
	void transfer_pattern_events(std::uint64_t from, std::uint64_t to,
		const std::vector<std::size_t>& indices, tick_type from_origin, tick_type to_origin, bool copy)
	{
		std::lock_guard lock(editor_mutex);
		if (from == to || (from && !arrangement.patterns.contains(from)) ||
			(to && !arrangement.patterns.contains(to)))
			throw std::runtime_error("Choose two different, existing event owners.");
		if (indices.empty())
			throw std::runtime_error("Select events to transfer.");
		auto selected = indices;
		std::sort(selected.begin(), selected.end());
		const auto positions = from ? std::vector<event_position>{} : backbone_event_positions();
		const auto count = from ? arrangement.patterns.at(from).events->size() : positions.size();
		if (selected.back() >= count || std::adjacent_find(selected.begin(), selected.end()) != selected.end())
			throw std::runtime_error("Invalid event selection. Reopen the transfer dialog.");

		auto next = arrangement;
		std::map<std::uint16_t, std::vector<raw_event>> replacements;
		auto backbone_track = [&](std::uint16_t track) -> std::vector<raw_event>&
		{
			auto [it, added] = replacements.try_emplace(track);
			if (added && raw_track_events.contains(track))
				it->second = raw_track_events.at(track);
			return it->second;
		};
		auto destination = to ? std::make_shared<std::vector<pattern_event>>(*next.patterns.at(to).events) : nullptr;
		for (auto index : selected)
		{
			pattern_event event;
			if (from)
				event = next.patterns.at(from).events->at(index);
			else
			{
				const auto& pos = positions[index];
				event = {pos.track, pos.tick, raw_track_events.at(pos.track)[pos.index].bytes};
				if (!copy)
					backbone_track(pos.track)[pos.index].bytes.clear();
			}
			if (to_origin >= from_origin)
			{
				const auto add = to_origin - from_origin;
				if (add > pattern_tick_limit || event.tick > pattern_tick_limit - add)
					throw std::runtime_error("An event would exceed the supported tick range.");
				event.tick += add;
			}
			else
			{
				if (event.tick < from_origin - to_origin)
					throw std::runtime_error("An event would fall before tick zero.");
				event.tick -= from_origin - to_origin;
			}
			if (to)
			{
				if (event.tick >= next.patterns.at(to).length)
					throw std::runtime_error("An event would fall outside the destination. Adjust the timing or extend the pattern.");
				destination->push_back(std::move(event));
			}
			else
				backbone_track(event.track).push_back({event.tick, std::move(event.bytes)});
		}

		if (from && !copy)
		{
			auto& events = next.patterns.at(from).events;
			auto remaining = std::make_shared<std::vector<pattern_event>>();
			remaining->reserve(events->size() - selected.size());
			auto removing = selected.begin();
			for (std::size_t i = 0; i < events->size(); ++i)
			{
				if (removing != selected.end() && *removing == i)
					++removing;
				else
					remaining->push_back((*events)[i]);
			}
			events = std::move(remaining);
		}
		if (destination)
		{
			std::stable_sort(destination->begin(), destination->end(), event_order);
			next.patterns.at(to).events = std::move(destination);
		}
		for (auto& [_, events] : replacements)
		{
			std::erase_if(events, [](const raw_event& event) { return event.bytes.empty(); });
			std::stable_sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.tick < b.tick; });
		}
		commit_playlist(std::move(next), {}, 0, std::move(replacements));
	}

