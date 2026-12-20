module;
#include <cassert>

module UEBabyPramInsightParserGameFrameRecoder;

import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserThreadCPUEvent;
import std;
import Potato;

namespace UEBabyPram::InsightParser
{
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
		: resource(DefaultPoolOptions, config.resource)
		, max_query_block_count(config.max_query_block_count)
		, min_query_time_span(config.min_query_time_span)
		, max_cache_block_count(config.max_cache_block_count)
	{
	}

	auto GameFrameRecoder::AllocateBlock() -> MutableFrameBlockPtr
	{
		return std::allocate_shared<FrameBlock>(
			std::pmr::polymorphic_allocator<FrameBlock>{ &resource }
		);
	}

	std::size_t GameFrameRecoder::WriteBlocksToQuery(ThreadSystemID thread_system_id, std::deque<MutableFrameBlockPtr>& blocks)
	{
		if (blocks.empty())
		{
			return 0;
		}

		QueryThread& thread = query_threads[thread_system_id];
		for (auto& block : blocks)
		{
			thread.query_blocks.push_back(std::move(block));
			thread.version += 1;
			global_version += 1;
		}
		blocks.clear();

		// The query area keeps the recent blocks: the earliest block is dropped only while the count
		// is over the limit and the retained blocks cover more than the minimum span.
		while (thread.query_blocks.size() > max_query_block_count && thread.query_blocks.size() > 1)
		{
			auto const retained_span = thread.query_blocks.back()->time_range.End()
				- thread.query_blocks.front()->time_range.Begin();
			if (retained_span <= min_query_time_span)
			{
				break;
			}

			thread.query_blocks.erase(thread.query_blocks.begin());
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

	std::size_t GameFrameRecoder::AddFrameTimeRange(ThreadSystemID thread_system_id, Potato::Misc::IndexSpan<DurationSec> time_range)
	{
		std::size_t const frame_index = frame_count.fetch_add(1, std::memory_order_relaxed);

		// The input mapping and its lock are only touched by the parse thread through OnCPUStackTree()
		// (and by the final Flush). The query area has its own lock, so the input side is not blocked
		// by a query which is reading the retained frames.
		std::lock_guard input_lock(input_mutex);
		InputThread& input = input_threads[thread_system_id];

		if (!input.input_block)
		{
			input.input_block = AllocateBlock();
		}

		auto& block = *input.input_block;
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

		return WriteBlocksToQuery(thread_system_id, input.cache_blocks);
	}

	void GameFrameRecoder::Flush()
	{
		std::lock_guard input_lock(input_mutex);

		for (auto& [thread_system_id, input] : input_threads)
		{
			if (input.input_block && input.input_block->frame_count > 0)
			{
				input.input_block->serial = input.next_serial++;
				input.cache_blocks.push_back(std::move(input.input_block));
			}
			input.input_block.reset();
		}

		std::unique_lock query_lock(query_mutex);
		for (auto& [thread_system_id, input] : input_threads)
		{
			if (!input.cache_blocks.empty())
			{
				WriteBlocksToQuery(thread_system_id, input.cache_blocks);
			}
		}
	}

	auto GameFrameRecoder::LocateFrameLocked(QueryThread const& thread, DurationSec time_point) const -> std::optional<FrameReference>
	{
		for (auto const& block : thread.query_blocks)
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

	auto GameFrameRecoder::QueryFrame(
		ThreadSystemID thread_system_id,
		DurationSec time_point,
		std::size_t thread_version,
		bool force
	) const -> QueryResult
	{
		std::shared_lock query_lock(query_mutex);

		QueryResult result;
		result.global_version = global_version;

		auto const found = query_threads.find(thread_system_id);
		if (found == query_threads.end() || !found->second.has_time_range)
		{
			// No retained block of the thread carries a frame yet. Without force the caller keeps the
			// point until the first block of the thread arrives.
			result.position = QueryPosition::Right;
			if (force)
			{
				result.queried = true;
			}
			return result;
		}

		auto const& thread = found->second;
		result.thread_version = thread.version;

		if (time_point < thread.time_range.Begin())
		{
			result.position = QueryPosition::Left;
		}
		else if (time_point >= thread.time_range.End())
		{
			result.position = QueryPosition::Right;
		}
		else {
			result.position = QueryPosition::Middle;
		}

		// The version check avoids walking the retained frames when the thread did not receive a new block.
		// A forced query is the final query of the caller and answers every position.
		if (!force && !(thread.version > thread_version))
		{
			return result;
		}

		if (!force && result.position != QueryPosition::Middle)
		{
			return result;
		}

		if (result.position == QueryPosition::Middle)
		{
			result.frame = LocateFrameLocked(thread, time_point);
		}
		result.queried = true;
		return result;
	}

	std::size_t GameFrameRecoder::OnCPUStackTree(ThreadCPUEventView event_scope)
	{
		// The frame is a stack tree of the game thread only, and it begins with one of the watched events.
		if (!IsGameThread(event_scope.thread_id) || !IsFrameBeginningEvent(event_scope))
		{
			return 0;
		}

		// The time range of the frame is the whole time range of its stack tree.
		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return 0;
		}

		return AddFrameTimeRange(event_scope.system_thread_id, *time_range);
	}
}
