module;

export module UEBabyPramInsightParserGameFrameRecoder;

import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserThreadCPUEvent;
import std;
import Potato;

export namespace UEBabyPram::InsightParser
{
	// The recorder of the frames of the game thread.
	//
	// The two events which begin a frame are written into the recorder, they are FEngineLoop::Tick and Frame, and
	// the thread which the frames are recorded on is written into it as well, which is GameThread, so the recorder
	// only keeps the ids of the three of them and it answers whether an id is one of them.
	//
	// One event name may be carried by several event ids (the same name may be declared in several places, and the
	// event of the CPU scope logger is a separate id as well), so the ids of a watched name are kept in a list, and
	// an id is one of the watched events when it is one of them.
	//
	// A frame is a stack tree of the game thread whose first event is one of the two watched events, and the time
	// range of the frame is the whole time range of that stack tree, so the frames are collected as the stack
	// trees are analyzed.
	//
	// The frames are kept in two areas. The input area maps the system thread id directly to the block which is
	// being filled, with its own lock, and only the parse thread touches it through OnCPUStackTree(). When a block
	// is full, a new block is created and the completed one waits in the temporary buffer until the query area is
	// written. The query area maps the system thread id to its retained block array and is guarded by a shared lock:
	// writers take it exclusively and readers take it shared.
	//
	// The query area keeps the recent blocks and reports the versions of the thread and of every thread. A query
	// names the version which it has already seen; the frame is located only when the query area carries a newer
	// version, or when the query is forced. The position of the queried point relative to the retained time range is
	// reported with the frame, so the caller can drop a point which has fallen before the retained blocks and can
	// keep waiting for a point which is still in the future.
	struct GameFrameRecoder
	{
		// The names which the recorder watches, they are the only names which it accepts.
		static constexpr std::u8string_view tick_event_name = u8"FEngineLoop::Tick";
		static constexpr std::u8string_view frame_event_name = u8"Frame";
		static constexpr std::string_view game_thread_name = "GameThread";

		// How many frames one block of the frames holds.
		static constexpr std::size_t frame_block_capacity = 128;

		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
			// How many completed frame blocks the query area keeps. When the query area carries more blocks
			// than this and covers more than min_query_time_span, the earliest block is dropped.
			std::size_t max_query_block_count = 64;
			DurationSec min_query_time_span = DurationSec{ 1 };
			// How many completed blocks may wait in the temporary buffer before a writer waits for the query area lock.
			std::size_t max_cache_block_count = 10;
		};

		// Where the queried time point is relative to the time range which the query area currently carries for
		// the thread.
		enum class QueryPosition
		{
			// The point is before the earliest retained block.
			Left,
			// The point is inside the time range which the retained blocks cover.
			Middle,
			// The point is at or after the end of the newest retained block.
			Right,
		};

		struct FrameReference
		{
			std::size_t frame_index = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;
		};

		struct QueryResult
		{
			std::optional<FrameReference> frame;
			QueryPosition position = QueryPosition::Right;
			// How many blocks of the thread have been written into the query area. It is the version which a
			// later query passes as its known version.
			std::size_t thread_version = 0;
			// How many blocks of every thread have been written into the query area.
			std::size_t global_version = 0;
			// Whether the frame was located by this query. A query may be answered without a frame when the
			// point is between two frames, or when it is before or after the whole trace.
			bool queried = false;
		};

		GameFrameRecoder(Config config = {});
		GameFrameRecoder(GameFrameRecoder const&) = delete;
		GameFrameRecoder& operator=(GameFrameRecoder const&) = delete;

		// Record the id of the event when its name is one of the watched events, true is only returned when the name
		// is watched, so the caller knows that the id is kept. The same id is only kept once.
		bool RecordEvent(EventID id, std::wstring_view event_name);
		bool RecordEvent(EventID id, std::u8string_view event_name);
		// Record the ids of the thread when its name is the watched thread, true is only returned when it is.
		bool RecordThread(ThreadID id, ThreadSystemID system_id, std::string_view thread_name);

		// Whether the id is the event of FEngineLoop::Tick, of Frame, or one of the two.
		bool IsTickEvent(EventID id) const;
		bool IsFrameEvent(EventID id) const;
		bool IsFrameBeginningEvent(EventID id) const;
		// Whether the stack tree begins with one of the two events which begin a frame, which is what tells a frame
		// from the other stack trees of the thread.
		bool IsFrameBeginningEvent(ThreadCPUEventView event_scope) const;
		// Whether the id is the watched thread, which is the game thread.
		bool IsGameThread(ThreadID id) const;

		// The ids which the watched names are recorded with, and the ids of the watched thread. A list is empty
		// while the name is not discovered, and the ids of the thread are invalid.
		std::span<EventID const> GetTickEventIDs() const { return tick_event_ids; }
		std::span<EventID const> GetFrameEventIDs() const { return frame_event_ids; }
		ThreadID GetGameThreadID() const { return game_thread_id; }
		ThreadSystemID GetGameThreadSystemID() const { return game_thread_system_id; }

		// Record the time range of the frame when the stack tree is the one of the game thread and it begins with one
		// of the watched events, the range of a frame is the whole range of its stack tree. A non-zero value is
		// returned only when completed frame blocks were written to the query area, and the value is the global
		// block version which they made current.
		std::size_t OnCPUStackTree(ThreadCPUEventView event_scope);

		// Complete the input block of every thread and move every temporary block into the query area.
		void Flush();

		// How many frames have been recorded in the whole trace.
		std::size_t GetFrameCount() const { return frame_count.load(std::memory_order_relaxed); }

		// Query the frame which carries the point of the thread. The read lock of the query area is taken for
		// the query.
		//
		// The query is attempted when the query area carries a newer thread version than the known version, or
		// when force is true. Without force only a point whose position is Middle is located. A forced query
		// answers every position, with no frame when the point is before the retained blocks or after the last
		// frame.
		QueryResult QueryFrame(
			ThreadSystemID thread_system_id,
			DurationSec time_point,
			std::size_t thread_version,
			bool force
		) const;

	protected:

		// One block of the frames, the frames of the block are filled from its beginning, so the block does not
		// have to keep its own count, the count of the frames tells how many frames of the last block are used.
		struct FrameBlock
		{
			// How many frames one time check point of the block covers: the time of the first frame of every
			// interval is recorded, so the frames which end before a time are skipped without scanning them.
			static constexpr std::size_t check_point_frame_interval = 16;

			// How many time check points one block carries, the last interval may cover fewer frames than the
			// interval, so the count is rounded up.
			static constexpr std::size_t check_point_capacity =
				(frame_block_capacity + check_point_frame_interval - 1) / check_point_frame_interval;

			std::array<Potato::Misc::IndexSpan<DurationSec>, frame_block_capacity> frames;
			// The time of the first frame of every check_point_frame_interval frames, the times are in the order
			// of the frames, so a time is located with a binary search over the check points instead of a scan
			// from the first frame of the block.
			std::array<DurationSec, check_point_capacity> check_points;
			// How many check points are valid, the block carries one as soon as its first frame is written.
			std::size_t check_point_count = 0;
			// How many frames of the block are used.
			std::size_t frame_count = 0;
			// The global index of the first frame of the block.
			std::size_t first_frame_index = 0;
			std::uint64_t serial = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;

			// The index of the first frame of the block which can carry the point: the frames before it end before
			// the point, so a scan for the point starts here instead of at the first frame of the block. 0 is
			// returned when the point is before the beginning of the block.
			std::size_t LocateFirstFrameIndex(DurationSec point) const;
		};

		using FrameBlockPtr = std::shared_ptr<FrameBlock const>;
		using MutableFrameBlockPtr = std::shared_ptr<FrameBlock>;

		struct InputThread
		{
			MutableFrameBlockPtr input_block;
			// The completed blocks which could not enter the query area because its lock was held.
			std::deque<MutableFrameBlockPtr> cache_blocks;
			std::uint64_t next_serial = 1;
		};

		struct QueryThread
		{
			// The blocks which the consumers read. Only the recent blocks are kept, so the memory of the frames
			// of one thread stays bounded.
			std::vector<FrameBlockPtr> query_blocks;
			// How many blocks of this thread have been written into the query area.
			std::size_t version = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;
			bool has_time_range = false;
		};

		MutableFrameBlockPtr AllocateBlock();
		std::size_t WriteBlocksToQuery(ThreadSystemID thread_system_id, std::deque<MutableFrameBlockPtr>& blocks);
		std::optional<FrameReference> LocateFrameLocked(QueryThread const& thread, DurationSec time_point) const;
		std::size_t AddFrameTimeRange(ThreadSystemID thread_system_id, Potato::Misc::IndexSpan<DurationSec> time_range);

		// The ids of the watched events and the ids of the watched thread, an id which is not recorded is invalid.
		std::vector<EventID> tick_event_ids;
		std::vector<EventID> frame_event_ids;
		ThreadID game_thread_id;
		ThreadSystemID game_thread_system_id;

		// How many frames have been recorded in the whole trace.
		std::atomic<std::size_t> frame_count{ 0 };
		mutable std::pmr::synchronized_pool_resource resource;
		std::size_t max_query_block_count = 64;
		DurationSec min_query_time_span = DurationSec{ 1 };
		std::size_t max_cache_block_count = 10;

		// The input side: a direct mapping from the thread to the block which is being filled, guarded by its
		// own lock. Only the parse thread accesses it through OnCPUStackTree() and the final Flush().
		std::mutex input_mutex;
		std::unordered_map<ThreadSystemID, InputThread> input_threads;

		// The query area: a mapping from the thread to its retained block array, guarded by a shared lock.
		mutable std::shared_mutex query_mutex;
		std::unordered_map<ThreadSystemID, QueryThread> query_threads;
		// How many blocks of every thread have been written into the query area.
		std::size_t global_version = 0;
	};
}
