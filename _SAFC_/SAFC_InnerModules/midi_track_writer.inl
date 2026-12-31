	// Included inside midi_editor. SMF limits a chunk to 32 bits, a delta to
	// 28 bits and the physical track count to 16 bits. Count the exact encoding
	// before emitting each MTrk. The only event queue is the set of active notes.
	static constexpr tick_type max_smf_delta = 0x0FFFFFFF;
	static constexpr base_type delta_spacer[] = {
		0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0x7F, 7, 0x7D, 'S', 'A', 'F', 'C', 'G', 1
	};
	// After this prefix: logical track, zero-based part, part count (all BE16).
	static constexpr base_type shard_prefix[] = {0xFF, 0x7F, 13, 0x7D, 'S', 'A', 'F', 'C', 'S', 1};
	static constexpr std::uint32_t shard_overhead = 1 + sizeof(shard_prefix) + 6;
	static constexpr base_type track_end_bytes[] = {0, 0xFF, 0x2F, 0};

	struct track_event_sink
	{
		std::ostream* out;
		std::uint64_t limit;
		std::uint64_t count = 0;
		tick_type previous = 0;

		bool event(tick_type tick, std::span<const base_type> bytes)
		{
			if (tick < previous || bytes.empty() || bytes.size() > limit)
				return false;
			auto delta = tick - previous;
			const auto gaps = delta ? (delta - 1) / max_smf_delta : 0;
			delta -= gaps * max_smf_delta;
			const auto width = delta < 128 ? 1 : delta < 16384 ? 2 : delta < 2097152 ? 3 : 4;
			const auto size = gaps * sizeof(delta_spacer) + width + bytes.size();
			if (size > limit - count)
				return false;
			count += size;
			previous = tick;
			if (!out)
				return true;

			for (tick_type gap = 0; gap < gaps && *out; ++gap)
				out->write(reinterpret_cast<const char*>(delta_spacer), sizeof(delta_spacer));
			char encoded[4];
			for (int i = width - 1; i >= 0; --i)
			{
				encoded[i] = char((delta & 0x7F) | (i == width - 1 ? 0 : 0x80));
				delta >>= 7;
			}
			out->write(encoded, width);
			out->write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
			return out->good();
		}

		bool note(const piano_note& n, bool on)
		{
			const base_type bytes[] = {
				base_type((on ? 0x90 : 0x80) | n.channel), n.key,
				on ? std::max<base_type>(n.velocity, 1) : base_type(0x40)
			};
			return event(on ? n.start_tick : n.end_tick, bytes);
		}
	};

	struct track_part
	{
		std::span<const piano_note> notes;
		std::span<const raw_event> raw;
		std::uint32_t body_size = 0;
		tick_type end_tick = 0;

		bool transfer(track_event_sink& sink) const
		{
			auto later = [](const piano_note* a, const piano_note* b)
			{
				return a->end_tick == b->end_tick ? a > b : a->end_tick > b->end_tick;
			};
			std::priority_queue<const piano_note*, std::vector<const piano_note*>, decltype(later)> offs(later);
			auto on = notes.begin();
			auto other = raw.begin();
			// At a shared tick release old notes, then emit raw events in source
			// order, then attack notes. Even a zero-length note gets its own off.
			while (on != notes.end() || other != raw.end() || !offs.empty())
			{
				if (!offs.empty() &&
					(on == notes.end() || offs.top()->end_tick <= on->start_tick) &&
					(other == raw.end() || offs.top()->end_tick <= other->tick))
				{
					if (!sink.note(*offs.top(), false))
						return false;
					offs.pop();
				}
				else if (other != raw.end() && (on == notes.end() || other->tick <= on->start_tick))
				{
					if (!sink.event(other->tick, other->bytes))
						return false;
					++other;
				}
				else
				{
					if (on->end_tick < on->start_tick || !sink.note(*on, true))
						return false;
					offs.push(&*on);
					++on;
				}
			}
			return sink.event(std::max(end_tick, sink.previous), std::span(track_end_bytes).subspan(1));
		}

		bool measure(std::uint32_t limit)
		{
			if (notes.size() > limit / 8) // two explicit three-byte events and their deltas
				return false;
			track_event_sink sink{nullptr, limit};
			if (!transfer(sink))
				return false;
			body_size = std::uint32_t(sink.count);
			return true;
		}
	};

	bool write_midi_track(std::ostream& out, std::vector<piano_note>& track_notes,
		std::vector<raw_event>& raw_events, std::uint32_t& physical_count,
		std::uint16_t logical_track, std::uint32_t byte_limit = UINT32_MAX, tick_type end_tick = 0) const
	{
		if (physical_count >= UINT16_MAX || byte_limit < sizeof(track_end_bytes))
			return false;
		auto by_start = [](const piano_note& a, const piano_note& b) { return a.start_tick < b.start_tick; };
		auto by_tick = [](const raw_event& a, const raw_event& b) { return a.tick < b.tick; };
		if (!std::is_sorted(track_notes.begin(), track_notes.end(), by_start))
			std::stable_sort(track_notes.begin(), track_notes.end(), by_start);
		if (!std::is_sorted(raw_events.begin(), raw_events.end(), by_tick))
			std::stable_sort(raw_events.begin(), raw_events.end(), by_tick);

		std::vector<track_part> parts;
		track_part remaining{track_notes, raw_events};
		remaining.end_tick = end_tick;
		const auto budget = byte_limit;
		if (remaining.measure(budget))
			parts.push_back(remaining);
		else
		{
			if (budget < shard_overhead + sizeof(track_end_bytes))
				return false;
			const auto capacity = budget - shard_overhead - std::uint32_t(sizeof(track_end_bytes));
			while (!remaining.notes.empty() || !remaining.raw.empty())
			{
				if (parts.size() >= UINT16_MAX - physical_count)
					return false;
				// Prefer to keep the entire controller/meta stream on the first
				// shard. An oversized raw stream splits only at event boundaries.
				track_event_sink raw_size{nullptr, capacity};
				std::size_t nr = 0;
				for (const auto& ev : remaining.raw)
				{
					if (!raw_size.event(ev.tick, ev.bytes))
						break;
					++nr;
				}
				const auto room = capacity - raw_size.count;
				auto nn = nr == remaining.raw.size()
					? std::min(remaining.notes.size(), std::size_t(room / 8)) : std::size_t(0);
				// Each slice holds complete note pairs, including sustained notes
				// whose releases fall after the next slice starts. Every shard
				// starts at tick zero, so measure its own leading delta too.
				track_part part{remaining.notes.first(nn), remaining.raw.first(nr)};
				if (parts.empty())
					part.end_tick = end_tick;
				while (!part.measure(budget - shard_overhead))
				{
					if (!nn)
						return false;
					// At most 14 bytes per pair apart from long-delta spacers.
					nn = nn > room / 14 ? std::size_t(room / 14) : nn / 2;
					part.notes = remaining.notes.first(nn);
				}
				if (!nn && !nr)
					return false;
				parts.push_back(part);
				remaining.notes = remaining.notes.subspan(nn);
				remaining.raw = remaining.raw.subspan(nr);
			}
		}

		if (parts.empty())
			return false;
		for (std::size_t i = 0; i < parts.size(); ++i)
		{
			const auto& part = parts[i];
			out.write("MTrk", 4);
			write_be32(out, part.body_size + (parts.size() > 1 ? shard_overhead : 0));
			if (parts.size() > 1)
			{
				out.put(0);
				out.write(reinterpret_cast<const char*>(shard_prefix), sizeof(shard_prefix));
				write_be16(out, logical_track);
				write_be16(out, std::uint16_t(i));
				write_be16(out, std::uint16_t(parts.size()));
			}
			track_event_sink writer{&out, part.body_size};
			if (!part.transfer(writer) || writer.count != part.body_size)
				return false;
			if (!out)
				return false;
			++physical_count;
		}
		return true;
	}

	void rejoin_split_tracks()
	{
		// These are timing-only events inserted by the writer for deltas too
		// large for a four-byte VLQ. Ignore all other sequencer-specific data.
		for (auto& [id, events] : raw_track_events)
		{
			events.erase(std::remove_if(events.begin(), events.end(), [](const raw_event& event)
			{
				return event.bytes.size() == sizeof(delta_spacer) - 4 &&
					std::memcmp(event.bytes.data(), delta_spacer + 4, sizeof(delta_spacer) - 4) == 0;
			}), events.end());
		}

		struct shard_id { std::uint16_t track, part, count; };
		auto tag = [&](std::size_t physical) -> std::optional<shard_id>
		{
			auto it = raw_track_events.find(std::uint16_t(physical));
			if (it == raw_track_events.end() || it->second.empty())
				return {};
			const auto& first = it->second.front();
			if (first.tick || first.bytes.size() != sizeof(shard_prefix) + 6 ||
				std::memcmp(first.bytes.data(), shard_prefix, sizeof(shard_prefix)) != 0)
				return {};
			auto field = [&](std::size_t offset)
			{
				auto ptr = first.bytes.data() + sizeof(shard_prefix) + offset;
				return std::uint16_t(ptr[0] * 256 + ptr[1]);
			};
			return shard_id{field(0), field(2), field(4)};
		};

		// Validate all groups before renumbering any tracks. A missing part
		// shifts every later logical ID, so a partial repair could conflate
		// unrelated tracks. Leave the playable MIDI and its tags intact then.
		std::vector<std::uint16_t> destinations;
		destinations.reserve(tracks.size());
		for (std::uint16_t logical = 0; destinations.size() < tracks.size(); ++logical)
		{
			const auto head = tag(destinations.size());
			if (!head)
			{
				destinations.push_back(logical);
				continue;
			}
			bool valid = head->count >= 2 && head->count <= tracks.size() - destinations.size();
			for (std::size_t i = 0; valid && i < head->count; ++i)
			{
				const auto member = tag(destinations.size());
				valid = member && member->track == logical && member->part == i && member->count == head->count;
				destinations.push_back(logical);
			}
			if (!valid)
			{
				pattern_warning += "Incomplete or inconsistent SAFC track split. Kept the physical tracks separate. ";
				return;
			}
		}
		if (destinations.empty() || std::size_t(destinations.back()) + 1 == tracks.size())
			return;

		decltype(tracks) joined;
		decltype(raw_track_events) raw;
		for (auto& [physical, info] : tracks)
		{
			const auto target = destinations[physical];
			auto& dest = joined[target];
			if (dest.name.empty())
				dest.name = std::move(info.name);
			if (dest.channel == 0xFF)
				dest.channel = info.channel;
			auto it = raw_track_events.find(physical);
			if (it == raw_track_events.end())
				continue;
			auto& events = it->second;
			if (tag(physical))
				events.erase(events.begin());
			if (events.empty())
				continue;
			auto& out = raw[target];
			if (out.empty())
				out = std::move(events);
			else
				for (auto& event : events)
					out.push_back(std::move(event));
		}
		for (auto& [id, events] : raw)
		{
			auto by_tick = [](const raw_event& a, const raw_event& b) { return a.tick < b.tick; };
			if (!std::is_sorted(events.begin(), events.end(), by_tick))
				std::stable_sort(events.begin(), events.end(), by_tick);
		}
		for (auto& n : base_notes())
			n.track_index = destinations[n.track_index];
		tracks = std::move(joined);
		raw_track_events = std::move(raw);
	}
