module;

export module UEBabyPramInsightParserContextSwitchEventList;

import UEBabyPramInsightParserCommon;
import std;
import Potato;

export namespace UEBabyPram::InsightParser
{
	struct ContextSwitchEventList
	{
		static constexpr std::size_t event_block_capacity = 1024 * 16;

		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
			// How many completed blocks one thread keeps in the query area. When the query area carries
			// more blocks than this and covers more than min_query_time_span, the earliest block is dropped.
			std::size_t max_query_block_count = 3;
			DurationSec min_query_time_span = DurationSec{ 1 };
			// How many completed blocks may wait in the temporary buffer before a writer waits for the
			// query area lock and writes them.
			std::size_t max_cache_block_count = 10;
		};

		struct Statis
		{
			// The time of the range with the context switch time removed, i.e. the time which the
			// thread really spent on the CPU in the range.
			DurationSec removed_context_switch_time = DurationSec::zero();
			std::size_t switch_count = 0;
		};

		// Where the end of the queried time range is relative to the time range which the query area
		// currently carries for the thread.
		enum class QueryPosition
		{
			// The range ends before the earliest retained block.
			Left,
			// The range ends inside the time range which the retained blocks cover.
			Middle,
			// The range ends after the newest retained block.
			Right,
		};

		struct QueryResult
		{
			Statis statis;
			QueryPosition position = QueryPosition::Right;
			// How many blocks of the thread have been written into the query area. It is the version
			// which a later query passes as its known version.
			std::size_t thread_version = 0;
			// How many blocks of every thread have been written into the query area.
			std::size_t global_version = 0;
			// Whether statis was computed by this query.
			bool queried = false;
		};

		struct Event
		{
			std::size_t active_core = std::numeric_limits<std::size_t>::max();
			Potato::Misc::IndexSpan<DurationSec> active_time_range;
		};

		struct EventBlock
		{
			std::array<Event, event_block_capacity> events;
			std::size_t event_count = 0;
			std::uint64_t serial = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;

			// Build the prefix sum of the active time of the events once. A range statistic is then the
			// difference of two prefix sums instead of a walk of every event between its bounds.
			void BuildPrefix() const;

			mutable std::once_flag prefix_once;
			// prefix_active_time[index] is the active time of the events before index.
			mutable std::vector<DurationSec> prefix_active_time;
		};

		using EventBlockPtr = std::shared_ptr<EventBlock const>;
		using MutableEventBlockPtr = std::shared_ptr<EventBlock>;

		ContextSwitchEventList(Config config = {});
		ContextSwitchEventList(ContextSwitchEventList const&) = delete;
		ContextSwitchEventList& operator=(ContextSwitchEventList const&) = delete;

		// Store one context switch event. A non-zero value is returned only when completed blocks were
		// written to the query area, and the value is the global block version which they made current.
		std::size_t AddContextSwitchEvent(ThreadSystemID thread_id, std::size_t active_core, Potato::Misc::IndexSpan<DurationSec> active_time);

		// Complete the input block of every thread and move every temporary block into the query area.
		void Flush();

		bool HasContextSwitchEvent() const { return context_switch_event_count.load(std::memory_order_relaxed) != 0; }

		// Query the statistic of a range from the retained query blocks. The read lock of the query area
		// is taken for the query.
		//
		// The query is attempted when the query area carries a newer thread version than the known
		// version, or when force is true. Without force only a range whose end is inside the current
		// thread time range (QueryPosition::Middle) is accumulated. A forced query accumulates every
		// position. The position is always reported, so a caller can drop a range which is too old
		// (Left) and can keep waiting for a range which is still in the future (Right).
		QueryResult QueryContextSwitchStatis(
			ThreadSystemID thread_id,
			Potato::Misc::IndexSpan<DurationSec> time_range,
			std::size_t thread_version,
			bool force
		) const;

	protected:

		struct InputThread
		{
			MutableEventBlockPtr input_block;
			// The completed blocks which could not enter the query area because its lock was held.
			std::deque<MutableEventBlockPtr> cache_blocks;
			std::uint64_t next_serial = 1;
		};

		struct QueryThread
		{
			// The blocks which the consumers read. Only the recent blocks are kept, so the memory of
			// the context switch events of one thread stays bounded.
			std::vector<EventBlockPtr> query_blocks;
			// How many blocks of this thread have been written into the query area.
			std::size_t version = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;
			bool has_time_range = false;
		};

		MutableEventBlockPtr AllocateBlock();
		std::size_t WriteBlocksToQuery(ThreadSystemID thread_id, std::deque<MutableEventBlockPtr>& blocks);
		static void AccumulateRangeStatis(EventBlock const& block, Potato::Misc::IndexSpan<DurationSec> time_range, DurationSec& active_time, std::size_t& switch_count);

		mutable std::pmr::synchronized_pool_resource resource;
		std::size_t max_query_block_count = 3;
		DurationSec min_query_time_span = DurationSec{ 1 };
		std::size_t max_cache_block_count = 10;

		// The input side: a direct mapping from the thread to the block which is being filled, guarded
		// by its own lock. Only the parse thread accesses it through AddContextSwitchEvent().
		std::mutex input_mutex;
		std::unordered_map<ThreadSystemID, InputThread> input_threads;

		// The query area: a mapping from the thread to its retained block array, guarded by a shared
		// lock. Writers take it exclusively and readers take it shared.
		mutable std::shared_mutex query_mutex;
		std::unordered_map<ThreadSystemID, QueryThread> query_threads;
		// How many blocks of every thread have been written into the query area.
		std::size_t global_version = 0;
		std::atomic<std::size_t> context_switch_event_count{ 0 };
	};
}
