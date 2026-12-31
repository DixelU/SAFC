// Included inside midi_editor. The comparison never operates on rendered song
// copies. Both sides use the original's logical tracks and source coordinates.
private:
	static void clear_pattern_comparisons(pattern_playlist& list, std::uint64_t id)
	{
		std::erase_if(list.mismatches, [&](const auto& entry)
		{
			return entry.first == id || entry.second.original == id;
		});
	}

	static void check_variant_extent(const pattern_playlist& list, std::uint64_t id, tick_type length)
	{
		const auto it = list.mismatches.find(id);
		if (it != list.mismatches.end() && length > pattern_tick_limit - it->second.offset)
			throw std::runtime_error("The variant would extend past the supported tick range.");
	}

	static bool matching_pattern_events(const pattern_source& original,
		const pattern_source& variant, tick_type offset)
	{
		auto other = variant.events->begin();
		for (const auto& event : *original.events)
		{
			if (event.tick < offset || event.tick >= offset + variant.length)
				continue;
			if (other == variant.events->end() || other->tick != event.tick - offset ||
				other->track != event.track || other->bytes != event.bytes)
				return false;
			++other;
		}
		return other == variant.events->end();
	}

public:
	pattern_comparison compare_patterns(std::uint64_t original, std::uint64_t variant) const
	{
		std::lock_guard lock(editor_mutex);
		if (original == variant || !arrangement.patterns.contains(original) || !arrangement.patterns.contains(variant))
			throw std::runtime_error("Choose two different patterns to compare.");
		const auto& a = arrangement.patterns.at(original);
		const auto& b = arrangement.patterns.at(variant);
		const auto link = arrangement.mismatches.find(variant);
		const bool slice = link != arrangement.mismatches.end() && link->second.original == original;
		const tick_type offset = slice ? link->second.offset : 0;
		const auto length = slice ? b.length : std::max(a.length, b.length);
		const auto end = offset + length;
		pattern_comparison comparison{original, variant, offset, length, {},
			matching_pattern_events(a, b, offset), playlist_revision};

		// Canonicalize both multisets without changing the source. Match all
		// exact copies before pairing remaining velocity/length differences.
		std::vector<piano_note> left, right;
		for (std::size_t i = 0; i < a.notes->size(); ++i)
		{
			auto n = a.notes->at(i);
			if (n.start_tick >= end)
				break;
			if (n.end_tick <= offset)
				continue;
			n.start_tick = std::max(n.start_tick, offset);
			n.end_tick = std::min(n.end_tick, end);
			n.id = i; // Local ordinal identifies the uncut note for merging.
			left.push_back(n);
		}
		right = *b.notes;
		for (auto& n : right)
		{
			n.start_tick += offset;
			n.end_tick += offset;
		}
		auto voice = [](const piano_note& n)
		{
			return std::tie(n.start_tick, n.track_index, n.channel, n.key);
		};
		auto exact = [](const piano_note& n)
		{
			return std::tie(n.start_tick, n.track_index, n.channel, n.key, n.end_tick, n.velocity);
		};
		auto less = [&](const auto& x, const auto& y)
		{
			if (exact(x) != exact(y))
				return exact(x) < exact(y);
			return x.id < y.id;
		};
		std::sort(left.begin(), left.end(), less);
		std::sort(right.begin(), right.end(), less);
		auto& rows = comparison.rows;
		rows.reserve(std::max(left.size(), right.size()));
		std::size_t i = 0, j = 0;
		while (i < left.size() || j < right.size())
		{
			// Group one onset, logical track, channel and pitch. Compact just
			// the unmatched notes in place, retaining duplicate multiplicity.
			const auto first = j == right.size() || (i < left.size() && voice(left[i]) < voice(right[j]))
				? left[i] : right[j];
			auto x = i, y = j, write_x = i, write_y = j;
			while (i < left.size() && voice(left[i]) == voice(first))
				++i;
			while (j < right.size() && voice(right[j]) == voice(first))
				++j;
			const auto begin_x = x, begin_y = y;
			while (x < i || y < j)
			{
				if (y == j || (x < i && exact(left[x]) < exact(right[y])))
					left[write_x++] = left[x++];
				else if (x == i || exact(right[y]) < exact(left[x]))
					right[write_y++] = right[y++];
				else
				{
					rows.push_back({left[x], right[y], true, left[x].id});
					++x;
					++y;
				}
			}
			x = begin_x;
			y = begin_y;
			while (x < write_x || y < write_y)
			{
				pattern_difference change{{}, {}, false, invalid_note_index};
				if (x < write_x)
				{
					change.original_index = left[x].id;
					change.original = left[x++];
				}
				if (y < write_y)
					change.variant = right[y++];
				rows.push_back(std::move(change));
			}
		}
		return comparison;
	}

	void keep_patterns_separate(std::uint64_t variant)
	{
		std::lock_guard lock(editor_mutex);
		if (!arrangement.mismatches.contains(variant))
			return;
		auto next = arrangement;
		next.mismatches.erase(variant);
		commit_playlist(std::move(next));
	}

	void merge_patterns(const pattern_comparison& comparison,
		const std::vector<std::size_t>& selected_rows, bool relink)
	{
		std::lock_guard lock(editor_mutex);
		if (comparison.revision != playlist_revision || comparison.original == comparison.variant ||
			!arrangement.patterns.contains(comparison.original) || !arrangement.patterns.contains(comparison.variant))
			throw std::runtime_error("The playlist changed. Reopen the comparison before merging.");
		const auto offset = comparison.offset;
		const auto end = offset + comparison.length;
		auto next = arrangement;
		auto& source = next.patterns.at(comparison.original);
		const auto& variant = next.patterns.at(comparison.variant);
		if (relink && !matching_pattern_events(source, variant, offset))
			throw std::runtime_error("The non-note events differ. Transfer them first, or leave the clips separate.");
		if (relink)
			for (const auto& [id, link] : next.mismatches)
				if (link.original == variant.id)
					throw std::runtime_error("This variant has pending variants of its own. Review those first.");
		auto choices = selected_rows;
		std::sort(choices.begin(), choices.end());
		choices.erase(std::unique(choices.begin(), choices.end()), choices.end());
		std::vector<bool> replaced(choices.empty() ? 0 : source.notes->size());
		auto notes = std::make_shared<std::vector<piano_note>>();
		if (!choices.empty())
			notes->reserve(source.notes->size());
		bool changed = false;
		for (const auto index : choices)
		{
			if (index >= comparison.rows.size())
				throw std::runtime_error("The selected difference is no longer available.");
			const auto& row = comparison.rows[index];
			if (row.shared)
				continue;
			changed = true;
			if (row.original)
			{
				replaced.at(row.original_index) = true;
				// A partial clip gives no evidence about the rest of a held
				// note. Preserve both hidden portions even on deletion.
				const auto& old = source.notes->at(row.original_index);
				if (old.start_tick < offset)
				{
					auto prefix = old;
					prefix.end_tick = offset;
					notes->push_back(prefix);
				}
				if (old.end_tick > end)
				{
					auto suffix = old;
					suffix.start_tick = end;
					notes->push_back(suffix);
				}
			}
			if (row.variant)
			{
				notes->push_back(*row.variant);
				source.length = std::max(source.length, row.variant->end_tick);
			}
		}
		if (!changed && !relink)
			throw std::runtime_error("Select a change to merge.");
		if (changed)
		{
			for (std::size_t i = 0; i < source.notes->size(); ++i)
				if (!replaced[i])
					notes->push_back(source.notes->at(i));
			std::sort(notes->begin(), notes->end());
			source.notes = std::move(notes);
		}

		if (relink)
		{
			source.length = std::max(source.length, offset + variant.length);
			const auto pending = next.mismatches.find(variant.id);
			const bool follows_end = pending == next.mismatches.end() ||
				pending->second.original != source.id || pending->second.follows_end;
			for (auto& clip : next.clips)
			{
				if (clip.pattern != variant.id)
					continue;
				const auto duration = clip.length ? clip.length : variant.length - clip.offset;
				clip.pattern = source.id;
				clip.offset += offset;
				// An open-ended variant may represent a bounded original
				// slice. Do not expose previously hidden notes on relink.
				if (!clip.length && (!follows_end || clip.offset + duration != source.length))
					clip.length = duration;
			}
			clear_pattern_comparisons(next, variant.id);
			next.patterns.erase(comparison.variant);
		}
		check_variant_extent(next, source.id, source.length);
		for (const auto& clip : next.clips)
			if (clip.pattern == source.id)
				check_window(clip, source.length);
		commit_playlist(std::move(next));
	}

