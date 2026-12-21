module UEBabyPramInsightParserContextSwitchEventList;

import UEBabyPramInsightParserCommon;
import std;
import Potato;

namespace UEBabyPram::InsightParser
{
	ContextSwitchEventList::ContextSwitchEventList(Config config)
		: resource(DefaultPoolOptions, config.resource)
		, max_query_block_count(config.max_query_block_count)
		, min_query_time_span(config.min_query_time_span)
		, max_cache_block_count(config.max_cache_block_count)
	{
	}

	auto ContextSwitchEventList::AllocateBlock() -> MutableEventBlockPtr
	{
		return std::allocate_shared<EventBlock>(
			std::pmr::polymorphic_allocator<EventBlock>{ &resource }
		);
	}

	std::size_t ContextSwitchEventList::WriteBlocksToQuery(ThreadSystemID thread_id, std::deque<MutableEventBlockPtr>& blocks)
	{
		if (blocks.empty())
		{
			return 0;
		}

		QueryThread& thread = query_threads[thread_id];
		for (auto& block : blocks)
		{
			thread.query_blocks.push_back(std::move(block));
			thread.version += 1;
			global_version += 1;
		}
		blocks.clear();

		// The query area keeps the recent blocks: the earliest block is dropped only while the count
		// is over the limit and the retained blocks cover more than the minimum span. A single write
		// operation removes at most two blocks for the thread, so a writer which published many blocks
		// does not erase the whole retained history at once.
		std::size_t removed_block_count = 0;
		while (
			thread.query_blocks.size() > max_query_block_count
			&& thread.query_blocks.size() > 1
			&& removed_block_count < 2
			)
		{
			auto const retained_span = thread.query_blocks.back()->time_range.End()
				- thread.query_blocks.front()->time_range.Begin();
			if (retained_span <= min_query_time_span)
			{
				break;
			}

			thread.query_blocks.erase(thread.query_blocks.begin());
			removed_block_count += 1;
		}

		thread.has_time_range = !thread.query_blocks.empty();
		if (thread.has_time_range)
		{
			thread.time_range = Potato::Misc::IndexSpan<DurationSec>{
				thread.query_blocks.front()->time_range.Begin(),
				thread.query_blocks.back()->time_range.End()
			};
		}
		else {
			thread.time_range = {};
		}

		return global_version;
	}

	std::size_t ContextSwitchEventList::AddContextSwitchEvent(ThreadSystemID thread_id, std::size_t active_core, Potato::Misc::IndexSpan<DurationSec> active_time)
	{
		context_switch_event_count.fetch_add(1, std::memory_order_relaxed);

		// The input mapping and its lock are only touched by the parse thread through this method (and
		// by the final Flush). The query area has its own lock, so the input side is not blocked by a
		// query which is reading the retained blocks.
		std::lock_guard input_lock(input_mutex);
		InputThread& input = input_threads[thread_id];

		if (!input.input_block)
		{
			input.input_block = AllocateBlock();
		}

		auto& block = *input.input_block;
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

		// The input block is full: create the next input block and put the completed one into the
		// temporary buffer. The temporary blocks are moved to the query area when its lock can be taken.
		if (block.event_count >= event_block_capacity)
		{
			block.serial = input.next_serial++;
			input.cache_blocks.push_back(std::move(input.input_block));
			input.input_block = AllocateBlock();
		}

		if (input.cache_blocks.empty())
		{
			return 0;
		}

		// While the temporary buffer is below its limit, only try the query lock. Once it reaches the
		// limit, wait for the lock, so the input side cannot keep an unbounded number of blocks.
		std::unique_lock<std::shared_mutex> query_lock(query_mutex, std::defer_lock);
		if (input.cache_blocks.size() < max_cache_block_count)
		{
			if (!query_lock.try_lock())
			{
				return 0;
			}
		}
		else {
			query_lock.lock();
		}

		return WriteBlocksToQuery(thread_id, input.cache_blocks);
	}

	void ContextSwitchEventList::Flush()
	{
		std::lock_guard input_lock(input_mutex);

		for (auto& [thread_id, input] : input_threads)
		{
			if (input.input_block && input.input_block->event_count > 0)
			{
				input.input_block->serial = input.next_serial++;
				input.cache_blocks.push_back(std::move(input.input_block));
			}
			input.input_block.reset();
		}

		std::unique_lock query_lock(query_mutex);
		for (auto& [thread_id, input] : input_threads)
		{
			if (!input.cache_blocks.empty())
			{
				WriteBlocksToQuery(thread_id, input.cache_blocks);
			}
		}
	}

	void ContextSwitchEventList::EventBlock::BuildPrefix() const
	{
		std::call_once(prefix_once, [this]() {
			prefix_active_time.resize(event_count + 1);
			prefix_active_time[0] = DurationSec::zero();
			for (std::size_t index = 0; index < event_count; ++index)
			{
				prefix_active_time[index + 1] = prefix_active_time[index] + events[index].active_time_range.Size();
			}
		});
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

		if (begin_ite == end_ite)
		{
			return;
		}

		block.BuildPrefix();
		std::size_t const begin_index = static_cast<std::size_t>(begin_ite - block.events.begin());
		std::size_t const end_index = static_cast<std::size_t>(end_ite - block.events.begin());
		DurationSec block_active_time = block.prefix_active_time[end_index] - block.prefix_active_time[begin_index];

		// The events at the two ends may only partly overlap the queried range, so the time outside the
		// range is removed from the prefix sum. The count still counts both of the end events.
		auto const& first = *begin_ite;
		auto const& last = *(end_ite - 1);
		if (first.active_time_range.Begin() < time_range.Begin())
		{
			block_active_time -= time_range.Begin() - first.active_time_range.Begin();
		}
		if (last.active_time_range.End() > time_range.End())
		{
			block_active_time -= last.active_time_range.End() - time_range.End();
		}

		active_time += block_active_time;
		switch_count += end_index - begin_index;
	}

	auto ContextSwitchEventList::QueryContextSwitchStatis(
		ThreadSystemID thread_id,
		Potato::Misc::IndexSpan<DurationSec> time_range,
		std::size_t thread_version,
		bool force
	) const -> QueryResult
	{
		std::shared_lock query_lock(query_mutex);

		QueryResult result;
		result.global_version = global_version;

		auto const found = query_threads.find(thread_id);
		if (found == query_threads.end() || !found->second.has_time_range)
		{
			// No retained block of the thread carries time yet. Without force the caller keeps the
			// range until the first block of the thread arrives.
			result.position = QueryPosition::Right;
			if (force)
			{
				result.statis = Statis{ time_range.Size(), 0 };
				result.queried = true;
			}
			return result;
		}

		auto const& thread = found->second;
		result.thread_version = thread.version;

		if (time_range.End() < thread.time_range.Begin())
		{
			result.position = QueryPosition::Left;
		}
		else if (time_range.End() > thread.time_range.End())
		{
			result.position = QueryPosition::Right;
		}
		else {
			result.position = QueryPosition::Middle;
		}

		// The version check avoids walking the retained blocks when the thread did not receive a new
		// block. A forced query is the final query of the caller and always accumulates what remains.
		if (!force && !(thread.version > thread_version))
		{
			return result;
		}

		if (!force && result.position != QueryPosition::Middle)
		{
			return result;
		}

		DurationSec active_time = DurationSec::zero();
		std::size_t switch_count = 0;
		for (auto const& block : thread.query_blocks)
		{
			if (block->time_range.End() < time_range.Begin() || block->time_range.Begin() > time_range.End())
			{
				continue;
			}
			AccumulateRangeStatis(*block, time_range, active_time, switch_count);
		}

		if (switch_count == 0)
		{
			result.statis = Statis{ time_range.Size(), 0 };
		}
		else {
			result.statis = Statis{ active_time, switch_count };
		}
		result.queried = true;
		return result;
	}
}
