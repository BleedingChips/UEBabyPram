module;
#include <cassert>
module UEBabyPramInsightParser;


namespace UEBabyPram::InsightParser
{

	DisplayTimePoint::DisplayTimePoint(DurationSec duration)
	{
		minutes = std::chrono::duration_cast<std::chrono::minutes>(duration);
		seconds = duration - minutes;
	}

	void ParserThreadTimeLine::AppendBeginEvent(double start_time, std::uint32_t event_id)
	{
		auto start_time_duration = DurationSec{ start_time };
		if (depth == 0)
		{
			// The parser may have replaced the tree with a recycled one of another thread, so the identity of this
			// timeline is restored at the beginning of every tree.
			event.Reset();
			event.thread_id = thread_id;
			event.system_thread_id = thread_system_id;
		}
		max_depth = std::max(max_depth, depth);
		event.events.emplace_back(
			EventID{ event_id },
			start_time_duration,
			depth
		);
		++depth;
		last_time = start_time_duration;
	}

	void ParserThreadTimeLine::AppendEndEvent(double end_time)
	{
		DurationSec current_time = DurationSec{ end_time };
		if (end_time == std::numeric_limits<double>::infinity())
		{
			current_time = last_time;
		}
		assert(depth > 0);
		if (depth > 0)
		{
			--depth;
		}
		event.events.emplace_back(
			EventID{},
			current_time,
			depth
		);
		last_time = current_time;
		if (depth == 0)
		{
			event.max_depth = max_depth;
			reference.OnCPUStackTree(event);
			// A parser which moved the tree into its queue has replaced it with a recycled tree, and a parser which
			// only read it leaves the tree here, so clearing it lets the next tree reuse the same storage either way.
			event.Reset();
			last_time = DurationSec::zero();
			max_depth = 0;
		}
	}

	ParserThreadTimeLine::~ParserThreadTimeLine()
	{
		assert(depth == 0);
	}

	SubEventSpecManager::SubEventSpecManager(Config config)
		: need_file(config.need_file)
		, sequential_spec_blocks(config.resource)
		, random_spec_blocks(config.resource)
		, string_blocks(config.resource)
		, resource(config.resource)
	{
	}

	SubEventSpecManager::~SubEventSpecManager()
	{
		// The blocks are owned by the manager, the storage of a block is freed to the resource which it was
		// allocated from.
		for (auto block : string_blocks)
		{
			resource->deallocate(block, sizeof(StringBlock), alignof(StringBlock));
		}

		for (auto block : sequential_spec_blocks)
		{
			resource->deallocate(block, sizeof(SpecBlock), alignof(SpecBlock));
		}

		for (auto& block : random_spec_blocks)
		{
			resource->deallocate(block.block, sizeof(SpecBlock), alignof(SpecBlock));
		}
	}

	auto SubEventSpecManager::StoreString(std::u8string_view string) -> std::u8string_view
	{
		if (string.empty())
		{
			return {};
		}

		// The characters of the string are UTF-8 already, so they are written into the blocks as they are.
		return WriteString(string);
	}

	auto SubEventSpecManager::StoreString(std::wstring_view string) -> std::u8string_view
	{
		if (string.empty())
		{
			return {};
		}

		// The wide characters are encoded into UTF-8 by a local buffer, and the UTF-8 string is stored by the rule of
		// the string which is UTF-8 already.
		std::array<char8_t, 1024> encoded_buffer;
		auto info = Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(
			std::span<wchar_t const>{ string.data(), string.size() },
			std::span<char8_t>{ encoded_buffer }
		);

		// The encoding stops when the buffer is full, so the characters which are encoded before that are stored, and
		// the characters of the string which do not fit into the buffer are cut off.
		return StoreString(std::u8string_view{ encoded_buffer.data(), info.target_space });
	}

	auto SubEventSpecManager::WriteString(std::u8string_view string) -> std::u8string_view
	{
		// The characters are written after the characters which are already written into the block which is being
		// written, when the room of the block is enough for them.
		if (current_block != nullptr)
		{
			auto room = string_block_capacity - current_block_count;
			if (string.size() <= room)
			{
				auto offset = current_block_count;
				std::copy(string.begin(), string.end(), current_block->characters.data() + offset);
				current_block_count += string.size();
				return std::u8string_view{ current_block->characters.data() + offset, string.size() };
			}
		}

		// The block is allocated for the string, and the block becomes the block which is being written. The
		// characters of a string are always a slice of one block, so the characters which do not fit into the new
		// block are cut off.
		auto block = static_cast<StringBlock*>(resource->allocate(sizeof(StringBlock), alignof(StringBlock)));
		std::construct_at(block);
		string_blocks.push_back(block);
		current_block = block;
		current_block_count = 0;

		auto size = std::min(string.size(), string_block_capacity);
		std::copy(string.begin(), string.begin() + size, block->characters.data());
		current_block_count = size;
		return std::u8string_view{ block->characters.data(), size };
	}

	auto SubEventSpecManager::FindSpecBlock(std::size_t index) -> SpecBlock*
	{
		return const_cast<SpecBlock*>(std::as_const(*this).FindSpecBlock(index));
	}

	auto SubEventSpecManager::FindSpecBlock(std::size_t index) const -> SpecBlock const*
	{
		// The blocks of the sequential queue begin at 0 and they are next to each other, so the block of the index
		// is the index divided by the capacity of a block.
		auto block_index = index / spec_block_capacity;
		if (block_index < sequential_spec_blocks.size())
		{
			return sequential_spec_blocks[block_index];
		}

		// The blocks of the random queue are not next to each other, every one of them carries the index which it
		// begins at, so the block of the index is found by searching the beginning of the blocks.
		for (auto& random_block : random_spec_blocks)
		{
			if (random_block.begin_index <= index && index < random_block.begin_index + spec_block_capacity)
			{
				return random_block.block;
			}
		}

		return nullptr;
	}

	auto SubEventSpecManager::CreateSpecBlock(std::size_t index) -> SpecBlock*
	{
		// The block is aligned to its capacity, so the index of the block inside it is the remainder of the index,
		// and the block of the index is found by the index divided by the capacity.
		auto begin_index = (index / spec_block_capacity) * spec_block_capacity;

		auto block = static_cast<SpecBlock*>(resource->allocate(sizeof(SpecBlock), alignof(SpecBlock)));
		// Every spec of the block is initialized by the default value of EventSpecView, so a spec which is not
		// stored yet carries no id, and the id of the spec tells whether it is assigned.
		std::construct_at(block);

		// The block is moved into the sequential queue when it is next to the last block of it, and it is kept in
		// the random queue otherwise, which finds the block of an index by the index which it begins at.
		if (begin_index == sequential_spec_blocks.size() * spec_block_capacity)
		{
			sequential_spec_blocks.push_back(block);

			// The new block may make the blocks of the random queue next to the sequential queue, so the random
			// queue is scanned again after a block is moved into the sequential queue, until none of its blocks
			// fits any more.
			bool moved = true;
			while (moved)
			{
				moved = false;
				for (auto ite = random_spec_blocks.begin(); ite != random_spec_blocks.end(); ++ite)
				{
					if (ite->begin_index == sequential_spec_blocks.size() * spec_block_capacity)
					{
						sequential_spec_blocks.push_back(ite->block);
						random_spec_blocks.erase(ite);
						moved = true;
						break;
					}
				}
			}
		}
		else {
			random_spec_blocks.push_back(RandomSpecBlock{ block, begin_index });
		}

		return block;
	}

	bool SubEventSpecManager::AllocateEventSpec(EventID id, EventSpecView*& spec)
	{
		spec = nullptr;

		if (!id)
		{
			return false;
		}

		// The block of the id is created when it does not exist yet, and the spec of the id is the slot of it
		// inside the block, the block of an index always begins at its aligned index.
		auto block = FindSpecBlock(id.id);
		if (block == nullptr)
		{
			block = CreateSpecBlock(id.id);
		}

		auto& ref = block->specs[id.id % spec_block_capacity];
		if (ref.id)
		{
			// The id is already stored, so the strings which are stored with it are kept.
			return false;
		}

		ref.id = id;
		spec = &ref;
		return true;
	}

	bool SubEventSpecManager::AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line)
	{
		// The strings of the spec are only stored when the id is added for the first time.
		EventSpecView* ref = nullptr;
		if (!AllocateEventSpec(id, ref))
		{
			return false;
		}

		// The name and the file of the spec are written into the blocks of the strings as they are, the wide
		// characters are encoded into UTF-8 while they are written.
		ref->name_view = StoreString(event_name);
		if (need_file)
		{
			ref->line = line;
			ref->file_view = StoreString(file);
		}
		return true;
	}

	bool SubEventSpecManager::AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line)
	{
		// The strings of the spec are only stored when the id is added for the first time.
		EventSpecView* ref = nullptr;
		if (!AllocateEventSpec(id, ref))
		{
			return false;
		}

		if (need_file)
		{
			ref->line = line;
		}

		// The name of the event of the CPU scope logger is already UTF-8, so it is written into the blocks of the
		// strings without any conversion.
		ref->name_view = StoreString(event_name);
		if (need_file)
		{
			ref->file_view = StoreString(file);
		}
		return true;
	}

	auto SubEventSpecManager::GetEventSpec(EventID id) const ->EventSpecView
	{
		if (id)
		{
			// The spec of the id is the slot of it inside the block, and a spec which is not assigned carries no
			// id, so the empty spec of an event which is not stored is not returned.
			auto block = FindSpecBlock(id.id);
			if (block != nullptr)
			{
				auto const& ref = block->specs[id.id % spec_block_capacity];
				if (ref.id)
				{
					return ref;
				}
			}
		}
		return {};
	}

	auto EventSpecManager::GetEventSpec(EventID id) const ->EventSpecView
	{
		if (id)
		{
			if (id.id > std::numeric_limits<std::uint32_t>::max() / 2)
			{
				auto real_uint32 = ~static_cast<std::uint32_t>(id.id);
				return metadata_events.GetEventSpec({ real_uint32 });
			}
			else {
				return events.GetEventSpec(id);
			}
		}
		return {};
	}

	bool EventSpecManager::AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line)
	{
		if (id.id > std::numeric_limits<std::uint32_t>::max() / 2)
		{
			auto real_uint32 = ~static_cast<std::uint32_t>(id.id);
			return metadata_events.AddEvent({ real_uint32 }, event_name, {}, 0);
		}

		return events.AddEvent(id, event_name, file, line);
	}

	bool EventSpecManager::AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line)
	{
		if (id.id > std::numeric_limits<std::uint32_t>::max() / 2)
		{
			auto real_uint32 = ~static_cast<std::uint32_t>(id.id);
			return metadata_events.AddEvent({ real_uint32 }, event_name, {}, 0);
		}

		return events.AddEvent(id, event_name, file, line);
	}

	ContextSwitchEventList::ContextSwitchEventList(Config config)
		: resource(config.resource)
		, max_query_block_count(config.max_query_block_count)
		, min_query_time_span(config.min_query_time_span)
		, max_cache_block_count(config.max_cache_block_count)
	{
	}

	ContextSwitchEventList::ThreadList::ThreadList(ThreadSystemID thread_id, std::pmr::memory_resource* in_resource)
		: thread_system_id(thread_id)
		, resource(in_resource)
	{
	}

	auto ContextSwitchEventList::FindThread(ThreadSystemID thread_id) const -> ThreadList*
	{
		std::lock_guard lock(thread_map_mutex);
		auto found = thread_list.find(thread_id);
		if (found == thread_list.end())
		{
			return nullptr;
		}

		return found->second.get();
	}

	auto ContextSwitchEventList::GetOrCreateThread(ThreadSystemID thread_id) -> ThreadList&
	{
		std::lock_guard lock(thread_map_mutex);
		auto found = thread_list.find(thread_id);
		if (found == thread_list.end())
		{
			found = thread_list.emplace(
				thread_id,
				std::make_unique<ThreadList>(thread_id, &resource)
			).first;
		}

		return *found->second;
	}

	void ContextSwitchEventList::WriteBlocksToQuery(ThreadList& list, std::deque<EventBlockPtr>& blocks)
	{
		while (!blocks.empty())
		{
			list.query_blocks.push_back(std::move(blocks.front()));
			blocks.pop_front();
		}

		while (list.query_blocks.size() > max_query_block_count)
		{
			auto const retained_span = list.query_blocks.back()->time_range.End()
				- list.query_blocks.front()->time_range.Begin();
			if (retained_span <= min_query_time_span)
			{
				break;
			}

			auto dropped = std::move(list.query_blocks.front());
			list.query_blocks.pop_front();
			list.latest_dropped_end = std::max(list.latest_dropped_end, dropped->time_range.End());
			list.has_dropped_blocks = true;
		}
	}

	bool ContextSwitchEventList::AddContextSwitchEvent(ThreadSystemID thread_id, std::size_t active_core, Potato::Misc::IndexSpan<DurationSec> active_time)
	{
		context_switch_event_count.fetch_add(1, std::memory_order_relaxed);

		ThreadList& list = GetOrCreateThread(thread_id);
		list.has_event = true;

		if (!list.input_block)
		{
			list.input_block = std::allocate_shared<EventBlock>(
				std::pmr::polymorphic_allocator<EventBlock>{ &resource }
			);
		}

		auto& block = *list.input_block;
		block.events[block.event_count] = Event{ active_core, active_time };
		if (block.event_count == 0)
		{
			block.time_range = active_time;
		}
		else {
			block.time_range = Potato::Misc::IndexSpan<DurationSec>{
				block.time_range.Begin(),
				std::max(block.time_range.End(), active_time.End())
			};
		}
		block.event_count += 1;

		// The input block is full: try to write it together with the blocks which wait in the cache. When
		// the query stream is busy the block is kept in the cache instead of blocking the event thread.
		if (block.event_count >= event_block_capacity)
		{
			block.serial = list.next_serial++;
			EventBlockPtr completed = std::move(list.input_block);
			list.cache_blocks.push_back(std::move(completed));

			if (list.query_mutex.try_lock())
			{
				WriteBlocksToQuery(list, list.cache_blocks);
				list.query_mutex.unlock();
				return true;
			}

			return false;
		}

		if (!list.cache_blocks.empty())
		{
			// A completed block is waiting in the cache. Try to move the cache to the query stream on every
			// event, and wait for the query stream lock once the cache is at its limit.
			if (list.cache_blocks.size() >= max_cache_block_count)
			{
				std::lock_guard lock(list.query_mutex);
				WriteBlocksToQuery(list, list.cache_blocks);
				return true;
			}

			if (list.query_mutex.try_lock())
			{
				WriteBlocksToQuery(list, list.cache_blocks);
				list.query_mutex.unlock();
				return true;
			}
		}

		return false;
	}

	void ContextSwitchEventList::FinishInputBlock(ThreadList& list)
	{
		if (list.input_block && list.input_block->event_count > 0)
		{
			list.input_block->serial = list.next_serial++;
			list.cache_blocks.push_back(std::move(list.input_block));
		}
		list.input_block.reset();
	}

	void ContextSwitchEventList::Flush()
	{
		std::lock_guard map_lock(thread_map_mutex);
		for (auto& [thread_id, list] : thread_list)
		{
			FinishInputBlock(*list);
			std::lock_guard query_lock(list->query_mutex);
			if (!list->cache_blocks.empty())
			{
				WriteBlocksToQuery(*list, list->cache_blocks);
			}
			list->flushed = true;
		}
	}

	void ContextSwitchEventList::AccumulateRangeStatis(
		EventBlock const& block,
		Potato::Misc::IndexSpan<DurationSec> time_range,
		DurationSec& active_time,
		std::size_t& switch_count
	)
	{
		auto const begin_ite = std::lower_bound(
			block.events.begin(),
			block.events.begin() + static_cast<std::ptrdiff_t>(block.event_count),
			time_range.Begin(),
			[](Event const& event, DurationSec begin) {
				return event.active_time_range.End() < begin;
			}
		);
		auto const end_ite = std::upper_bound(
			begin_ite,
			block.events.begin() + static_cast<std::ptrdiff_t>(block.event_count),
			time_range.End(),
			[](DurationSec end, Event const& event) {
				return end < event.active_time_range.Begin();
			}
		);

		for (auto ite = begin_ite; ite != end_ite; ++ite)
		{
			auto const begin = std::max(ite->active_time_range.Begin(), time_range.Begin());
			auto const end = std::min(ite->active_time_range.End(), time_range.End());
			if (begin < end)
			{
				active_time += end - begin;
			}
			switch_count += 1;
		}
	}

	auto ContextSwitchEventList::GetContextSwitchStatis(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) const -> Statis
	{
		ThreadList* list = FindThread(thread_id);
		if (list == nullptr)
		{
			return Statis{ time_range.Size(), 0 };
		}

		std::lock_guard lock(list->query_mutex);
		DurationSec active_time = DurationSec::zero();
		std::size_t switch_count = 0;
		for (auto const& block : list->query_blocks)
		{
			if (block->time_range.End() < time_range.Begin() || block->time_range.Begin() > time_range.End())
			{
				continue;
			}
			AccumulateRangeStatis(*block, time_range, active_time, switch_count);
		}

		if (switch_count == 0)
		{
			return Statis{ time_range.Size(), 0 };
		}

		return Statis{ active_time, switch_count };
	}

	auto ContextSwitchEventList::QueryContextSwitchStatus(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) const -> QueryStatus
	{
		ThreadList* list = FindThread(thread_id);
		if (list == nullptr)
		{
			return QueryStatus::Pending;
		}

		std::lock_guard lock(list->query_mutex);
		if (list->has_dropped_blocks && time_range.Begin() < list->latest_dropped_end)
		{
			return QueryStatus::Lost;
		}

		if (list->flushed)
		{
			return QueryStatus::Normal;
		}

		if (list->query_blocks.empty())
		{
			return QueryStatus::Pending;
		}

		if (time_range.End() > list->query_blocks.back()->time_range.End())
		{
			return QueryStatus::Pending;
		}

		return QueryStatus::Normal;
	}

	auto ContextSwitchEventList::CreateSnapshot(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) const -> Snapshot
	{
		Snapshot snapshot(&resource);
		ThreadList* list = FindThread(thread_id);
		if (list == nullptr)
		{
			return snapshot;
		}

		std::lock_guard lock(list->query_mutex);

		std::size_t event_count = 0;
		auto count_block = [&](EventBlock const& block, std::size_t count)
		{
			if (count != 0 && !(block.time_range.End() < time_range.Begin() || block.time_range.Begin() > time_range.End()))
			{
				event_count += count;
			}
		};
		for (auto const& block : list->query_blocks)
		{
			count_block(*block, block->event_count);
		}
		for (auto const& block : list->cache_blocks)
		{
			count_block(*block, block->event_count);
		}
		if (list->input_block)
		{
			count_block(*list->input_block, list->input_block->event_count);
		}

		snapshot.prefix_entries.reserve(event_count);
		DurationSec covered_time = DurationSec::zero();
		auto append_block = [&](EventBlock const& block, std::size_t count)
		{
			if (count == 0 || block.time_range.End() < time_range.Begin() || block.time_range.Begin() > time_range.End())
			{
				return;
			}

			for (std::size_t index = 0; index < count; ++index)
			{
				auto const& event = block.events[index];
				snapshot.prefix_entries.push_back(Snapshot::PrefixEntry{ event.active_time_range, covered_time });
				covered_time += event.active_time_range.Size();
			}
		};
		for (auto const& block : list->query_blocks)
		{
			append_block(*block, block->event_count);
		}
		for (auto const& block : list->cache_blocks)
		{
			append_block(*block, block->event_count);
		}
		if (list->input_block)
		{
			append_block(*list->input_block, list->input_block->event_count);
		}

		return snapshot;
	}

	auto ContextSwitchEventList::Snapshot::GetContextSwitchStatis(Potato::Misc::IndexSpan<DurationSec> time_range) const -> Statis
	{
		auto const begin_ite = std::lower_bound(
			prefix_entries.begin(),
			prefix_entries.end(),
			time_range.Begin(),
			[](PrefixEntry const& entry, DurationSec begin) {
				return entry.event_time_range.End() < begin;
			}
		);
		auto const end_ite = std::upper_bound(
			begin_ite,
			prefix_entries.end(),
			time_range.End(),
			[](DurationSec end, PrefixEntry const& entry) {
				return end < entry.event_time_range.Begin();
			}
		);

		if (begin_ite == end_ite)
		{
			return Statis{ time_range.Size(), 0 };
		}

		auto const& first = *begin_ite;
		auto const& last = *(end_ite - 1);

		DurationSec active_time = last.covered_time + last.event_time_range.Size() - first.covered_time;
		if (first.event_time_range.Begin() < time_range.Begin())
		{
			active_time -= time_range.Begin() - first.event_time_range.Begin();
		}
		if (last.event_time_range.End() > time_range.End())
		{
			active_time -= last.event_time_range.End() - time_range.End();
		}

		return Statis{ active_time, static_cast<std::size_t>(end_ite - begin_ite) };
	}

	auto ThreadCPUEventView::FindFirstEventID(std::span<EventID const> event_ids, Potato::Misc::IndexSpan<> index_range) const -> FindResult
	{
		std::size_t end = std::min(index_range.End(), view.size());
		for (std::size_t index = index_range.Begin(); index < end; ++index)
		{
			auto& ref = view[index];
			if (ref.event_id)
			{
				if (
					event_ids.empty() || std::find(event_ids.begin(), event_ids.end(), ref.event_id) != event_ids.end()
					)
				{
					return FindResult{ ref.event_id, index, ref.depth, ref.time };
				}
			}
		}
		return {};
	}

	auto ThreadCPUEventView::FindFirstEventIDOrDepth(std::span<EventID const> event_ids, std::size_t target_depth, Potato::Misc::IndexSpan<> index_range) const -> FindResult
	{
		std::size_t end = std::min(index_range.End(), view.size());
		for (std::size_t index = index_range.Begin(); index < end; ++index)
		{
			auto& ref = view[index];
			if (ref.depth == target_depth)
			{
				return FindResult{ ref.event_id, index, ref.depth, ref.time };
			}
			if (ref.event_id)
			{
				if (
					event_ids.empty() || std::find(event_ids.begin(), event_ids.end(), ref.event_id) != event_ids.end()
					)
				{
					return FindResult{ ref.event_id, index, ref.depth, ref.time };
				}
			}
		}
		return {};
	}

	auto ThreadCPUEventView::FindFirstDepth(std::size_t depth, Potato::Misc::IndexSpan<> index_range) const -> FindResult
	{
		std::size_t end = std::min(index_range.End(), view.size());
		for (std::size_t index = index_range.Begin(); index < end; ++index)
		{
			auto& ref = view[index];
			if (depth == ref.depth)
			{
				return FindResult{ ref.event_id, index, ref.depth, ref.time };
			}
		}
		return {};
	}

	EventID ThreadCPUEventView::GetTopEvent() const {
		if (view.size() > 0)
		{
			return view[0].event_id;
		}
		return {};
	}

	auto ThreadCPUEventView::FindNextEvent(std::span<EventID const> event_id_span, Potato::Misc::IndexSpan<> index_range) const -> EventView
	{
		std::size_t edge = std::min(index_range.End(), view.size());

		auto first = FindFirstEventID(event_id_span, index_range);

		if (!first)
			return {};

		auto end = FindFirstDepth(first.depth, first.index_offset + 1);

		assert(end);

		return {
			first.event_id,
			{first.index_offset, end.index_offset + 1},
			{first.time_point, end.time_point},
			first.depth
		};
	}

	ThreadCPUEventView::EventView ThreadCPUEventView::FindChildEvent(std::span<EventID const> event_id_span, EventView parent_event) const
	{
		if (parent_event)
		{
			return FindNextEvent(event_id_span, { parent_event.index_range.Begin() + 1, parent_event .index_range.End()});
		}
		else {
			return FindNextEvent(event_id_span);
		}
	}

	ThreadCPUEventView::EventView ThreadCPUEventView::FindParentEvent(std::span<EventID const> event_id_span, EventView child_event) const
	{
		if (child_event && child_event.depth != 0)
		{
			assert(child_event.index_range.Begin() > 0);
			auto iterator = child_event.index_range.Begin();
			do {
				--iterator;
				auto cur = view[iterator];
				if (
					cur.event_id && cur.depth < child_event.depth
					&& (event_id_span.empty() || std::find(event_id_span.begin(), event_id_span.end(), cur.event_id) != event_id_span.end())
					)
				{
					auto find = FindFirstDepth(cur.depth, iterator + 1);
					assert(find);
					return EventView{
						cur.event_id,
						{iterator, find.index_offset},
						{cur.time, find.time_point},
						cur.depth
					};
				}
			} while (iterator > 0);
		}
		return {};
	}

	std::size_t ThreadCPUEventView::ForEachEvent(
		std::span<EventID const> event_ids,
		std::span<EventStackEntry> stack,
		EventVisitor visitor,
		bool exclude_time) const
	{
		if (!visitor || stack.size() <= max_depth)
		{
			return 0;
		}

		std::size_t matched_count = 0;
		// The number of entries of the stack which belong to the path of the current entry: the begin of an event
		// raises it to the depth of the event plus one, the end marker lowers it to the depth of the event.
		std::size_t valid_size = 0;
		for (std::size_t index = 0; index < view.size(); ++index)
		{
			auto const& entry = view[index];
			if (entry.event_id)
			{
				// The begin of an event: its entry is the entry of its depth, and the entries above it are stale
				// until a later event of the same depth overwrites them.
				assert(entry.depth < stack.size());
				if (entry.depth >= stack.size())
				{
					break;
				}

				auto& target = stack[entry.depth];
				target.event_id = entry.event_id;
				target.index_offset = index;
				target.depth = entry.depth;
				target.time_point = entry.time;
				if (exclude_time)
				{
					// The last child of a new event has not ended before the event itself begins.
					target.last_child_end_time = entry.time;
					target.exclude_time = DurationSec::zero();
				}
				valid_size = entry.depth + 1;
				continue;
			}

			// The end marker of the event at the same depth: the begin of that event is still in the stack, and the
			// entries above it are the ancestors which remain valid after the pop.
			std::size_t depth = entry.depth;
			if (depth >= valid_size)
			{
				continue;
			}

			EventStackEntry begin = stack[depth];
			valid_size = depth;

			DurationSec duration = DurationSec::zero();
			if (exclude_time)
			{
				// Close the gap from the last child end time of this event to its own end.
				begin.exclude_time += entry.time - begin.last_child_end_time;

				// The popped event is a child of the parent which is now the last open event on the stack. The
				// parent excludes the gap from its last child end time to this child's begin and then remembers the
				// end of this child.
				if (depth > 0)
				{
					auto& parent = stack[depth - 1];
					parent.exclude_time += begin.time_point - parent.last_child_end_time;
					parent.last_child_end_time = entry.time;
				}

				duration = begin.exclude_time;
			}
			else {
				duration = entry.time - begin.time_point;
			}

			if (
				!event_ids.empty()
				&& std::find(event_ids.begin(), event_ids.end(), begin.event_id) == event_ids.end()
				)
			{
				continue;
			}

			++matched_count;
			EventView event_view{
				begin.event_id,
				{ begin.index_offset, index + 1 },
				{ begin.time_point, entry.time },
				depth
			};

			if (!visitor(event_view, valid_size, duration))
			{
				break;
			}
		}

		return matched_count;
	}

	auto ThreadCPUEventView::GetExcludeTime(EventView view) const -> std::optional<ExcludeTimeStatis>
	{
		if (view)
		{
			DurationSec start_point = view.time_range.Begin();

			DurationSec exclude_time = DurationSec::zero();

			std::size_t offset = view.index_range.Begin() + 1;
			while (true)
			{
				auto child_event = FindNextEvent({}, { offset, view.index_range.End() });

				if (!child_event)
				{
					assert(start_point <= view.time_range.End());
					exclude_time +=  Potato::Misc::IndexSpan<DurationSec>{ start_point, view.time_range.End() }.Size();
					return ExcludeTimeStatis{ exclude_time, exclude_time, 1 };
				}

				assert(start_point <= child_event.time_range.Begin());

				exclude_time += Potato::Misc::IndexSpan<DurationSec>{ start_point, child_event.time_range.Begin() }.Size();

				start_point = child_event.time_range.End();

				offset = child_event.index_range.End();
			}
		}
		return std::nullopt;
	}

	auto ThreadCPUEventView::GetExcludeTime(EventView view, ContextSwitchStatisProvider statis_provider) const -> std::optional<ExcludeTimeStatis>
	{
		if (view)
		{
			DurationSec start_point = view.time_range.Begin();

			DurationSec exclude_time = DurationSec::zero();
			DurationSec exclude_time_remove_context_switch = DurationSec::zero();
			std::size_t context_switch_count = 0;

			std::size_t offset = view.index_range.Begin() + 1;
			while (true)
			{
				auto child_event = FindNextEvent({}, { offset, view.index_range.End() });

				if (!child_event)
				{
					assert(start_point <= view.time_range.End());
					exclude_time += Potato::Misc::IndexSpan<DurationSec>{ start_point, view.time_range.End() }.Size();
					auto statis = statis_provider(Potato::Misc::IndexSpan<DurationSec>{ start_point, view.time_range.End() });
					assert(statis.removed_context_switch_time.count() >= 0.0);
					exclude_time_remove_context_switch += statis.removed_context_switch_time;
					context_switch_count += statis.switch_count;
					return ExcludeTimeStatis{ exclude_time, exclude_time_remove_context_switch, context_switch_count };
				}

				assert(start_point <= child_event.time_range.Begin());
				exclude_time += Potato::Misc::IndexSpan<DurationSec>{ start_point, child_event.time_range.Begin() }.Size();
				auto statis = statis_provider(Potato::Misc::IndexSpan<DurationSec>{ start_point, child_event.time_range.Begin() });
				assert(statis.removed_context_switch_time.count() >= 0.0);
				exclude_time_remove_context_switch += statis.removed_context_switch_time;
				context_switch_count += statis.switch_count;

				start_point = child_event.time_range.End();

				offset = child_event.index_range.End();
			}
		}
		return std::nullopt;
	}

	auto ThreadCPUEventView::GetExcludeTime(EventView view, ContextSwitchEventList const& list) const -> std::optional<ExcludeTimeStatis>
	{
		// The statis of a range is asked from the list, the walk of the ranges is the same as the walk with any
		// provider of the statis, so it is shared with the listener of the streamer of the context switch events.
		return GetExcludeTime(view, [this, &list](Potato::Misc::IndexSpan<DurationSec> range) {
			auto statis = list.GetContextSwitchStatis(system_thread_id, range);
			return ContextSwitchStatis{ statis.removed_context_switch_time, statis.switch_count };
		});
	}


	MemoryTagId MemoryTagSnapView::GetMemoryTagId(std::size_t index) const
	{
		if (std::holds_alternative<std::span<uint32 const>>(tag_span))
		{
			auto ref = std::get<std::span<uint32 const>>(tag_span);
			if (index < ref.size())
			{
				return MemoryTagId{ref[index]};
			}
		}
		else {
			auto ref = std::get<std::span<int64 const>>(tag_span);
			if (index < ref.size())
			{
				return MemoryTagId{ ref[index] };
			}
		}
		return {};
	}

	std::optional<int64> MemoryTagSnapView::GetMemoryTagValue(std::size_t index) const
	{
		if (values.size() > index)
		{
			return values[index];
		}
		return std::nullopt;
	}

	std::size_t MemoryTagSnapView::GetMemoryTagValues(std::span<MemoryTagId const> requires_memory_tag_ids, std::span<int64> value_in_byte) const
	{
		// The output carries one value per requested tag, so a shorter output could not answer every tag of the request.
		// The assertion is the contract of the caller, and a shorter output is still filled up to its own length instead
		// of being overrun, so a caller which breaks the contract in a build without assertions corrupts no memory.
		assert(value_in_byte.size() >= requires_memory_tag_ids.size());

		std::size_t const require_count = std::min(requires_memory_tag_ids.size(), value_in_byte.size());
		if (require_count == 0)
		{
			return 0;
		}

		// A value is read at the index of its tag, so the snapshot has to carry at least one value per tag: a snapshot
		// whose values are fewer is not consistent, and it answers nothing instead of answering with the value of another
		// tag. The output is left untouched in that case, and no tag of the request is answered.
		std::size_t const tag_count = std::visit([](auto tags) { return tags.size(); }, tag_span);
		if (values.size() < tag_count)
		{
			return 0;
		}

		// A slot starts as the marker of a tag which the snapshot does not carry, so a slot which the walk below never
		// fills keeps the answer of a tag which the snapshot omits. No memory size ever reaches the marker.
		constexpr int64 MissingValue = std::numeric_limits<int64>::max();
		for (std::size_t require_index = 0; require_index < require_count; ++require_index)
		{
			value_in_byte[require_index] = MissingValue;
		}

		// The tags of the snapshot are walked first and every tag is looked up in the request, so the walk stops as soon as
		// every requested tag is answered, instead of walking the tags of the snapshot once per requested tag. The tags of
		// the snapshot are either 32 bit or 64 bit, which are the two interfaces of the trace parser, so the search reads
		// the width of the view instead of converting the whole span into one width.
		auto fill_output = [&](auto tags) {
			// The count of the slots which carry an answer drives the end of the walk, the count of the tags which were
			// found is the answer of the caller: a tag which the request carries more than once fills several slots but it
			// is one tag which the snapshot carries.
			std::size_t answered_count = 0;
			std::size_t found_tag_count = 0;

			for (std::size_t tag_index = 0; tag_index < tags.size() && answered_count < require_count; ++tag_index)
			{
				int64 tag_id = static_cast<int64>(tags[tag_index]);
				bool is_tag_found = false;

				for (std::size_t require_index = 0; require_index < require_count; ++require_index)
				{
					if (requires_memory_tag_ids[require_index].id != tag_id)
					{
						continue;
					}

					// A slot which an earlier tag of the snapshot answered is not written again, which is the case of a
					// tag which the request carries more than once: every slot of it keeps the first value which the
					// snapshot carries for it.
					if (value_in_byte[require_index] != MissingValue)
					{
						continue;
					}

					value_in_byte[require_index] = values[tag_index];
					answered_count += 1;
					is_tag_found = true;
				}

				if (is_tag_found)
				{
					found_tag_count += 1;
				}
			}

			return found_tag_count;
		};

		if (std::holds_alternative<std::span<uint32 const>>(tag_span))
		{
			return fill_output(std::get<std::span<uint32 const>>(tag_span));
		}

		return fill_output(std::get<std::span<int64 const>>(tag_span));
	}

	std::size_t MemoryTagSnapView::ForeachMemoryTagValue(Potato::TMP::FunctionRef<bool(MemoryTagId, int64)> func) const
	{
		std::size_t total_count = 0;
		if (func)
		{
			if (std::holds_alternative<std::span<uint32 const>>(tag_span))
			{
				auto ref = std::get<std::span<uint32 const>>(tag_span);
				auto min_index = std::min(ref.size(), values.size());
				for (std::size_t ite = 0; ite < min_index; ++ite)
				{
					++total_count;
					if (!func(MemoryTagId{ ref[ite] }, values[ite]))
					{
						break;
					}
				}
			}
			else {
				auto ref = std::get<std::span<int64 const>>(tag_span);
				auto min_index = std::min(ref.size(), values.size());
				for (std::size_t ite = 0; ite < min_index; ++ite)
				{
					++total_count;
					if (!func(MemoryTagId{ ref[ite] }, values[ite]))
					{
						break;
					}
				}
			}
		}
		return total_count;
	}

	std::wstring_view ParserInterface::CoverStringView(wchar_t const* ScopeName, std::size_t ScopeNameLen)
	{
		if (ScopeName != nullptr && ScopeNameLen > 0)
		{
			if (ScopeName[ScopeNameLen - 1] == 0)
			{
				return std::wstring_view{ ScopeName, ScopeNameLen - 1 };
			}
			return std::wstring_view{ ScopeName, ScopeNameLen };
		}
		return {};
	}

	ParserThreadTimeLine* ParserInterface::GetThreadTimeLine(uint32 thread_id)
	{
		auto ite = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_id.id == thread_id;
			});
		if (ite != thread_timelines.end())
		{
			if (ite->time_line)
				return ite->time_line.get();
			ite->time_line = std::unique_ptr<ParserThreadTimeLine>(new ParserThreadTimeLine{ ite->thread_id, ite->thread_system_id, *this });
			if (ite->time_line)
				return ite->time_line.get();
		}

		return nullptr;
	}

	/*
	void ParserInterface::AddThread(uint32 thread_id, char const* thread_name)
	{
		std::string_view thread_name_str;
		if (thread_name != nullptr)
		{
			thread_name_str = std::string_view(thread_name);
		}
		auto new_timeline = std::unique_ptr<ParserThreadTimeLine>(new ParserThreadTimeLine{ thread_id, *this });
		auto ite = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_id == thread_id;
			});
		if (ite != thread_timelines.end())
		{
			ite->thread_name = thread_name_str;
		}
		else {
			thread_timelines.emplace_back(TimeLineTuple{ thread_id, std::string{thread_name_str}, std::move(new_timeline) });
		}
		OnThreadDiscovered(thread_id, thread_name_str);
	}
	*/

	/*
	uint32 ParserInterface::OnCPUEventDiscovered(wchar_t const* event_name, std::size_t event_name_len, wchar_t const* file, std::size_t file_name_len, std::size_t line)
	{
		auto cur_event_name = CoverStringView(event_name, event_name_len);
		auto cur_file_name = CoverStringView(file, file_name_len);
		auto event_id = time_infos.size();
		time_infos.emplace_back(
			EventID{ event_id },
			std::wstring{ cur_event_name },
			std::wstring{ cur_file_name },
			line
		);
		if (cur_event_name == L"Frame")
		{
			frame_event_id.push_back(event_id);
		}
		OnCPUEventDiscovered(EventID{ event_id }, cur_event_name, cur_file_name, line);
		return static_cast<uint32>(event_id);
	}
	*/

	auto ParserInterface::GetCPUEventInfo(EventID event_id) const -> std::optional<ParserInterface::CPUEventInfo>
	{
		if (event_id.id < time_infos.size())
		{
			auto& ref = time_infos[event_id.id];
			return CPUEventInfo{ ref.id, ref.event_name, ref.file_name, ref.file_line };
		}
		return std::nullopt;
	}

	
	auto ParserInterface::GetThreadInfo(ThreadID thread_id) const -> std::optional<ThreadInfo>
	{
		auto find = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_id == thread_id;
			});
		if (find != thread_timelines.end())
		{
			return ThreadInfo{ find->thread_id, find->thread_system_id, find->thread_name };
		}
		return std::nullopt;
	}

	auto ParserInterface::GetThreadInfo(ThreadSystemID thread_id) const->std::optional<ThreadInfo>
	{
		auto find = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_system_id == thread_id;
			});
		if (find != thread_timelines.end())
		{
			return ThreadInfo{ find->thread_id, find->thread_system_id, find->thread_name };
		}
		return std::nullopt;
	}

	/*
	void ParserInterface::SetMetadata(uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 TimerId, uint32 ThreadId)
	{
		AddMetaData(TimerId, format, meta_data, meta_data_len, ThreadId);
	}


	uint32 ParserInterface::AddMetaData(uint32 event_id, MetaDataFormat format, uint8 const* data, std::size_t meta_data_len, uint32 thread_id)
	{
		return 0;

		if (thread_id == 1)
		{
			volatile int ui = 0;
		}
		if (data != nullptr && meta_data_len != 0)
		{
			if (std::find(frame_event_id.begin(), frame_event_id.end(), event_id) != frame_event_id.end())
			{
				wchar_t const* frame_count = nullptr;
				std::size_t frame_count_len = 0;
				if (BaseParser::TryReadFromMetaData(format, data, meta_data_len, "Name", frame_count, frame_count_len) && frame_count != nullptr)
				{
					std::wstring_view frame_count_string = { frame_count, frame_count_len };
					std::size_t frame_count_num = 0;
					auto info = Potato::Format::DirectDeformat(frame_count_string, frame_count_num);
					if (info)
					{
						auto find = std::find_if(
							thread_timelines.begin(),
							thread_timelines.end(),
							[=](TimeLineTuple const& tuple) {
								return tuple.thread_id == thread_id;
							}
						);
						if (find != thread_timelines.end())
						{
							find->time_line->frame_count = frame_count_num;
						}
					}
				}
			}
		}
		return event_id;
	}
	*/

	void ParserInterface::OnThreadDiscovered(uint32 thread_id, uint32 thread_system_id, char const* thread_name, std::size_t thread_name_len)
	{
		std::string_view thread_name_view{ thread_name, thread_name_len };
		thread_timelines.emplace_back(
			ThreadID{ thread_id },
			ThreadSystemID{ thread_system_id },
			std::string{ thread_name, thread_name_len },
			std::unique_ptr<ParserThreadTimeLine>{}
		);
		OnThreadDiscovered(ThreadID{ thread_id }, ThreadSystemID{ thread_system_id }, thread_name_view);
	}

	void ParserInterface::AllAnalyzeDone()
	{
		for (auto& ite : thread_timelines)
		{
			if (ite.time_line)
			{
				while (ite.time_line->depth != 0 && ite.time_line->event.events.size() > 0)
				{
					ite.time_line->AppendEndEvent(
						ite.time_line->last_time.count()
					);
				}
			}
		}
	}

	bool GameFrameRecoder::RecordEvent(EventID id, std::wstring_view event_name)
	{
		if (!id)
		{
			return false;
		}

		// The names are written into the recorder, so only the two of them are accepted.
		if (event_name == L"FEngineLoop::Tick")
		{
			if (std::find(tick_event_ids.begin(), tick_event_ids.end(), id) == tick_event_ids.end())
			{
				tick_event_ids.push_back(id);
			}
			return true;
		}

		if (event_name == L"Frame")
		{
			if (std::find(frame_event_ids.begin(), frame_event_ids.end(), id) == frame_event_ids.end())
			{
				frame_event_ids.push_back(id);
			}
			return true;
		}

		return false;
	}

	bool GameFrameRecoder::RecordEvent(EventID id, std::u8string_view event_name)
	{
		if (!id)
		{
			return false;
		}

		// The name of the event of the CPU scope logger is UTF-8, so it is compared with the watched names without
		// any conversion.
		if (event_name == tick_event_name)
		{
			if (std::find(tick_event_ids.begin(), tick_event_ids.end(), id) == tick_event_ids.end())
			{
				tick_event_ids.push_back(id);
			}
			return true;
		}

		if (event_name == frame_event_name)
		{
			if (std::find(frame_event_ids.begin(), frame_event_ids.end(), id) == frame_event_ids.end())
			{
				frame_event_ids.push_back(id);
			}
			return true;
		}

		return false;
	}

	bool GameFrameRecoder::RecordThread(ThreadID id, ThreadSystemID system_id, std::string_view thread_name)
	{
		// The thread which the frames are recorded on is written into the recorder, so no other thread is accepted.
		if (!id || thread_name != game_thread_name)
		{
			return false;
		}

		game_thread_id = id;
		game_thread_system_id = system_id;
		return true;
	}

	bool GameFrameRecoder::IsTickEvent(EventID id) const
	{
		return id && std::find(tick_event_ids.begin(), tick_event_ids.end(), id) != tick_event_ids.end();
	}

	bool GameFrameRecoder::IsFrameEvent(EventID id) const
	{
		return id && std::find(frame_event_ids.begin(), frame_event_ids.end(), id) != frame_event_ids.end();
	}

	bool GameFrameRecoder::IsFrameBeginningEvent(EventID id) const
	{
		return IsTickEvent(id) || IsFrameEvent(id);
	}

	bool GameFrameRecoder::IsFrameBeginningEvent(ThreadCPUEventView event_scope) const
	{
		// The stack tree begins with the event which begins the frame, and the other stack trees of the thread are
		// the trees of the events which are not a frame.
		if (event_scope.view.empty())
		{
			return false;
		}

		return IsFrameBeginningEvent(event_scope.view.front().event_id);
	}

	bool GameFrameRecoder::IsGameThread(ThreadID id) const
	{
		return id && id == game_thread_id;
	}

	GameFrameRecoder::GameFrameRecoder(Config config)
		: resource(config.resource)
		, max_query_block_count(config.max_query_block_count)
		, min_query_time_span(config.min_query_time_span)
		, max_cache_block_count(config.max_cache_block_count)
	{
	}

	auto GameFrameRecoder::GetFrameTimeRange(std::size_t index) const -> std::optional<FrameReference>
	{
		std::lock_guard lock(query_mutex);
		for (auto const& block : query_blocks)
		{
			if (index < block->first_frame_index || index >= block->first_frame_index + block->frame_count)
			{
				continue;
			}
			return FrameReference{ index, block->frames[index - block->first_frame_index] };
		}
		return std::nullopt;
	}

	void GameFrameRecoder::WriteBlocksToQuery(std::deque<FrameBlockPtr>& blocks)
	{
		while (!blocks.empty())
		{
			query_blocks.push_back(std::move(blocks.front()));
			blocks.pop_front();
		}

		while (query_blocks.size() > max_query_block_count)
		{
			auto const retained_span = query_blocks.back()->time_range.End()
				- query_blocks.front()->time_range.Begin();
			if (retained_span <= min_query_time_span)
			{
				break;
			}

			auto dropped = std::move(query_blocks.front());
			query_blocks.pop_front();
			latest_dropped_end = std::max(latest_dropped_end, dropped->time_range.End());
			has_dropped_blocks = true;
		}
	}

	bool GameFrameRecoder::AddFrameTimeRange(Potato::Misc::IndexSpan<DurationSec> time_range)
	{
		std::size_t const frame_index = frame_count.fetch_add(1, std::memory_order_relaxed);

		if (!input_block)
		{
			input_block = std::allocate_shared<FrameBlock>(
				std::pmr::polymorphic_allocator<FrameBlock>{ &resource }
			);
		}

		auto& block = *input_block;
		std::size_t const index_in_block = block.frame_count;
		if (index_in_block == 0)
		{
			block.first_frame_index = frame_index;
			block.time_range = time_range;
		}
		else {
			block.time_range = Potato::Misc::IndexSpan<DurationSec>{
				block.time_range.Begin(),
				std::max(block.time_range.End(), time_range.End())
			};
		}
		block.frames[index_in_block] = time_range;

		// The first frame of every check point interval records the time which the interval begins at, so a time
		// inside the block is located by the check points instead of a scan from the first frame of the block.
		if (index_in_block % FrameBlock::check_point_frame_interval == 0)
		{
			assert(block.check_point_count < FrameBlock::check_point_capacity);
			block.check_points[block.check_point_count] = time_range.Begin();
			block.check_point_count += 1;
		}

		block.frame_count = index_in_block + 1;
		if (block.frame_count >= frame_block_capacity)
		{
			block.serial = next_serial++;
			FrameBlockPtr completed = std::move(input_block);
			cache_blocks.push_back(std::move(completed));

			if (query_mutex.try_lock())
			{
				WriteBlocksToQuery(cache_blocks);
				query_mutex.unlock();
				return true;
			}
			return false;
		}

		if (!cache_blocks.empty())
		{
			if (cache_blocks.size() >= max_cache_block_count)
			{
				std::lock_guard lock(query_mutex);
				WriteBlocksToQuery(cache_blocks);
				return true;
			}

			if (query_mutex.try_lock())
			{
				WriteBlocksToQuery(cache_blocks);
				query_mutex.unlock();
				return true;
			}
		}

		return false;
	}

	void GameFrameRecoder::FinishInputBlock()
	{
		if (input_block && input_block->frame_count > 0)
		{
			input_block->serial = next_serial++;
			cache_blocks.push_back(std::move(input_block));
		}
		input_block.reset();
	}

	void GameFrameRecoder::Flush()
	{
		FinishInputBlock();
		std::lock_guard lock(query_mutex);
		if (!cache_blocks.empty())
		{
			WriteBlocksToQuery(cache_blocks);
		}
		flushed = true;
	}

	auto GameFrameRecoder::LocateFrameLocked(DurationSec time_point) const -> std::optional<FrameReference>
	{
		for (auto const& block : query_blocks)
		{
			if (block->time_range.End() <= time_point)
			{
				continue;
			}

			std::size_t index = block->LocateFirstFrameIndex(time_point);
			for (; index < block->frame_count; ++index)
			{
				auto const& frame = block->frames[index];
				if (frame.End() > time_point)
				{
					if (time_point < frame.Begin())
					{
						return std::nullopt;
					}
					return FrameReference{ block->first_frame_index + index, frame };
				}
			}
		}
		return std::nullopt;
	}

	auto GameFrameRecoder::FrameBlock::LocateFirstFrameIndex(DurationSec point) const -> std::size_t
	{
		// The check points are the times which the intervals begin at, so the count of the check points which are
		// before the point is the interval which the scan has to start with. The point is compared with '<' instead
		// of '<=', because a frame which ends exactly at the point still carries the point: such a frame is before
		// the point but it is kept by the scan.
		std::size_t begin = 0;
		std::size_t end = check_point_count;

		while (begin < end)
		{
			std::size_t middle = begin + (end - begin) / 2;
			if (check_points[middle] < point)
			{
				begin = middle + 1;
			}
			else {
				end = middle;
			}
		}

		return begin == 0 ? 0 : (begin - 1) * check_point_frame_interval;
	}

	auto GameFrameRecoder::QueryFrameStatus(DurationSec time_point) const -> QueryStatus
	{
		std::lock_guard lock(query_mutex);
		if (has_dropped_blocks && time_point < latest_dropped_end)
		{
			return QueryStatus::Lost;
		}

		if (flushed)
		{
			return QueryStatus::Normal;
		}

		if (query_blocks.empty())
		{
			return QueryStatus::Pending;
		}

		if (time_point >= query_blocks.back()->time_range.End())
		{
			return QueryStatus::Pending;
		}

		return QueryStatus::Normal;
	}

	auto GameFrameRecoder::QueryFrame(DurationSec time_point, std::optional<FrameReference>& frame) const -> QueryStatus
	{
		std::lock_guard lock(query_mutex);
		frame.reset();

		if (has_dropped_blocks && time_point < latest_dropped_end)
		{
			return QueryStatus::Lost;
		}

		if (query_blocks.empty())
		{
			return flushed ? QueryStatus::Normal : QueryStatus::Pending;
		}

		if (time_point >= query_blocks.back()->time_range.End())
		{
			return flushed ? QueryStatus::Normal : QueryStatus::Pending;
		}

		frame = LocateFrameLocked(time_point);
		return QueryStatus::Normal;
	}

	bool GameFrameRecoder::OnCPUStackTree(ThreadCPUEventView event_scope)
	{
		// The frame is a stack tree of the game thread only, and it begins with one of the watched events.
		if (!IsGameThread(event_scope.thread_id) || !IsFrameBeginningEvent(event_scope))
		{
			return false;
		}

		// The time range of the frame is the whole time range of its stack tree.
		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return false;
		}

		return AddFrameTimeRange(*time_range);
	}
}
