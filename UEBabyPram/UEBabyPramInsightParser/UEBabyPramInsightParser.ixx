module;

#include <cassert>
#include "UEBabyPramInsightParserInterface.h"

export module UEBabyPramInsightParser;
import std;
import Potato;

export namespace UEBabyPram::InsightParser
{
	struct EventID
	{
		std::size_t id = std::numeric_limits<std::size_t>::max();
		operator bool() const { return id != std::numeric_limits<std::size_t>::max(); }
		std::strong_ordering operator<=>(EventID const&) const = default;
		bool operator==(EventID const&) const = default;
	};

	struct ThreadID
	{
		std::size_t id = std::numeric_limits<std::size_t>::max();
		operator bool() const { return id != std::numeric_limits<std::size_t>::max(); }
		std::strong_ordering operator<=>(ThreadID const&) const = default;
		bool operator==(ThreadID const&) const = default;
	};

	struct ThreadSystemID
	{
		std::size_t id = std::numeric_limits<std::size_t>::max();
		operator bool() const { return id != std::numeric_limits<std::size_t>::max(); }
		std::strong_ordering operator<=>(ThreadSystemID const&) const = default;
		bool operator==(ThreadSystemID const&) const = default;
	};

	// The id of a memory tag, 0 is the invalid id and also the parent id of a tag which has no parent,
	// which is what the memory model of the trace services uses.
	struct MemoryTagId
	{
		int64 id = 0;
		operator bool() const { return id != 0; }
		std::strong_ordering operator<=>(MemoryTagId const&) const = default;
		bool operator==(MemoryTagId const&) const = default;
	};

	// The id of a memory tracker, -1 is the invalid id.
	struct MemoryTrackerId
	{
		int32 id = -1;
		operator bool() const { return id != -1; }
		std::strong_ordering operator<=>(MemoryTrackerId const&) const = default;
		bool operator==(MemoryTrackerId const&) const = default;
	};

	// The id of a memory tag set, -1 is the invalid id.
	struct MemoryTagSetId
	{
		int32 id = -1;
		operator bool() const { return id != -1; }
		std::strong_ordering operator<=>(MemoryTagSetId const&) const = default;
		bool operator==(MemoryTagSetId const&) const = default;
	};

	struct BookMarksId
	{
		std::uint64_t id = std::numeric_limits<std::uint64_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint64_t>::max(); }
		std::strong_ordering operator<=>(BookMarksId const&) const = default;
		bool operator==(BookMarksId const&) const = default;
	};

	using DurationSec = std::chrono::duration<double, std::ratio<1, 1>>;

	// A time point (or duration) which is displayed as "<minutes>m<seconds>s",
	// e.g. 90.5 seconds is displayed as "1m30.500000s".
	struct DisplayTimePoint
	{
		std::chrono::minutes minutes = std::chrono::minutes::zero();
		DurationSec seconds = DurationSec::zero();
		DisplayTimePoint(DurationSec duration);
	};

}

export namespace std
{
	template<>
	struct hash<UEBabyPram::InsightParser::EventID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::EventID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::ThreadID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::ThreadID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::ThreadSystemID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::ThreadSystemID key) const { return key.id; }
	};

	// Format a DisplayTimePoint as "[minutes]m[seconds]s", where the minutes are printed
	// as an integer and the seconds are printed with 6 digits after the decimal point,
	// i.e. the output looks like "1m30.500000s". No format spec is accepted.
	template<typename CharT>
	struct formatter<UEBabyPram::InsightParser::DisplayTimePoint, CharT>
	{
		constexpr auto parse(std::basic_format_parse_context<CharT>& parse_context)
		{
			if (*parse_context.begin() == static_cast<CharT>('}'))
				return parse_context.begin();
			throw std::format_error("std::formatter<UEBabyPram::InsightParser::DisplayTimePoint> does not accept any format spec");
		}

		template<typename FormatContext>
		auto format(UEBabyPram::InsightParser::DisplayTimePoint time_point, FormatContext& format_context) const
		{
			if constexpr (std::is_same_v<CharT, char>)
			{
				return std::format_to(
					format_context.out(), "{:}m{:.6f}s",
					time_point.minutes.count(), time_point.seconds.count()
				);
			}
			else
			{
				return std::format_to(
					format_context.out(), L"{:}m{:.6f}s",
					time_point.minutes.count(), time_point.seconds.count()
				);
			}
		}
	};
}

export namespace UEBabyPram::InsightParser
{
	using UEBabyPram::InsightParser::DataResourceInterface;

	struct ContextSwitchEventList
	{
		static constexpr std::size_t event_block_capacity = 1024 * 16;

		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
			// How many completed blocks one thread keeps in the query stream. When the query stream carries
			// more blocks than this and covers more than min_query_time_span, the earliest block is dropped.
			std::size_t max_query_block_count = 3;
			DurationSec min_query_time_span = DurationSec{ 1 };
			// How many completed blocks may wait in the cache stream before a writer waits for the query
			// stream lock and writes them.
			std::size_t max_cache_block_count = 4;
		};

		struct Statis
		{
			// The time of the range with the context switch time removed, i.e. the time which the
			// thread really spent on the CPU in the range.
			DurationSec removed_context_switch_time = DurationSec::zero();
			std::size_t switch_count = 0;
		};

		enum class QueryStatus
		{
			// The range is complete and the blocks which carry it are still in the query stream.
			Normal,
			// The range ends after the completed blocks which the query stream carries; more events can
			// still arrive for it.
			Pending,
			// Blocks which overlap the range have been dropped, so the streaming query can not be answered
			// completely any more. The final Flush settles the remaining queries.
			Lost,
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
		};

		using EventBlockPtr = std::shared_ptr<EventBlock const>;

		struct Snapshot
		{
			struct PrefixEntry
			{
				Potato::Misc::IndexSpan<DurationSec> event_time_range;
				DurationSec covered_time = DurationSec::zero();
			};

			explicit Snapshot(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: prefix_entries(resource) {}

			Statis GetContextSwitchStatis(Potato::Misc::IndexSpan<DurationSec> time_range) const;

			std::pmr::vector<PrefixEntry> prefix_entries;
		};

		ContextSwitchEventList(Config config = {});
		ContextSwitchEventList(ContextSwitchEventList const&) = delete;
		ContextSwitchEventList& operator=(ContextSwitchEventList const&) = delete;

		// Store one context switch event. True is returned only when completed blocks were actually written
		// to the query stream, which is the signal for the pending range queries of the thread.
		bool AddContextSwitchEvent(ThreadSystemID thread_id, std::size_t active_core, Potato::Misc::IndexSpan<DurationSec> active_time);

		// Complete the input and cache streams of every thread and move them into the query streams.
		void Flush();

		bool HasContextSwitchEvent() const { return context_switch_event_count.load(std::memory_order_relaxed) != 0; }

		Statis GetContextSwitchStatis(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) const;

		QueryStatus QueryContextSwitchStatus(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) const;

		// Copy the retained query blocks which overlap the range into a snapshot which can answer sub-ranges
		// after the query stream dropped the blocks.
		Snapshot CreateSnapshot(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) const;

	protected:

		struct ThreadList
		{
			ThreadList(ThreadSystemID thread_id, std::pmr::memory_resource* resource);

			ThreadSystemID thread_system_id;
			std::pmr::memory_resource* resource;
			std::mutex query_mutex;
			// The blocks which the pending queries of the consumers read. Only the recent blocks are kept,
			// so the memory of the context switch events of one thread stays bounded.
			std::deque<EventBlockPtr> query_blocks;
			// The completed input blocks which could not enter the query stream because its lock was held.
			std::deque<EventBlockPtr> cache_blocks;
			// The block which is currently being filled by the parse thread.
			std::shared_ptr<EventBlock> input_block;
			std::uint64_t next_serial = 1;
			DurationSec latest_dropped_end = DurationSec::zero();
			bool has_dropped_blocks = false;
			bool flushed = false;
			bool has_event = false;
		};

		ThreadList* FindThread(ThreadSystemID thread_id) const;
		ThreadList& GetOrCreateThread(ThreadSystemID thread_id);
		void WriteBlocksToQuery(ThreadList& list, std::deque<EventBlockPtr>& blocks);
		void FinishInputBlock(ThreadList& list);
		static void AccumulateRangeStatis(EventBlock const& block, Potato::Misc::IndexSpan<DurationSec> time_range, DurationSec& active_time, std::size_t& switch_count);

		mutable std::pmr::synchronized_pool_resource resource;
		std::size_t max_query_block_count = 3;
		DurationSec min_query_time_span = DurationSec{ 1 };
		std::size_t max_cache_block_count = 4;
		mutable std::mutex thread_map_mutex;
		mutable std::unordered_map<ThreadSystemID, std::unique_ptr<ThreadList>> thread_list;
		std::atomic<std::size_t> context_switch_event_count{ 0 };
	};

	using ContextSwitchEventSnapshot = ContextSwitchEventList::Snapshot;

	struct SubEventSpecManager
	{
		// How many characters one block of the strings holds.
		static constexpr std::size_t string_block_capacity = 1024 * 8;
		// How many specs one block of the specs holds.
		static constexpr std::size_t spec_block_capacity = 2048;

		struct Config
		{
			bool need_file = true;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		// The spec of one event, which is also the storage of the spec: the name and the file are the views
		// of the blocks of the strings, so they stay valid while the manager is alive.
		struct EventSpecView
		{
			EventID id;
			std::u8string_view name_view = u8"UnknowEvent";
			std::u8string_view file_view;
			std::size_t line = 0;
			operator bool() const { return id; }
		};

		SubEventSpecManager(Config config = {});
		SubEventSpecManager(SubEventSpecManager const&) = delete;
		SubEventSpecManager(SubEventSpecManager&&) = default;
		~SubEventSpecManager();

		// Store the name and the file of one event, false is returned when the event is already stored.
		bool AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line);
		bool AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line);
		EventSpecView GetEventSpec(EventID id) const;

		// Visit every stored event spec through the visitor, the order is unspecified.
		// The string views of the visited EventSpecView point into the blocks of the strings, which are never
		// moved, so they stay valid while the manager is alive.
		template<typename VisitorT>
		void ForEachEvent(VisitorT&& visitor) const
		{
			for (auto block : sequential_spec_blocks)
			{
				for (auto& spec : block->specs)
				{
					if (spec.id)
					{
						visitor(spec);
					}
				}
			}
			for (auto& random_block : random_spec_blocks)
			{
				for (auto& spec : random_block.block->specs)
				{
					if (spec.id)
					{
						visitor(spec);
					}
				}
			}
		}

	protected:

		// The characters of the strings of the events, they are kept in the blocks of string_block_capacity
		// characters. A string is written into the block which has room for it, and a string never crosses
		// the boundary of a block, so the characters of a string are always a slice of one block.
		struct StringBlock
		{
			std::array<char8_t, string_block_capacity> characters;
		};

		// One block of the specs, it always begins at its aligned index, which means that the block of the spec
		// index is the index divided by spec_block_capacity, and the spec inside the block is the remainder.
		struct SpecBlock
		{
			std::array<EventSpecView, spec_block_capacity> specs;
		};

		// One block of the random queue, which carries the index of the first spec of the block, so the block of
		// an index is found without knowing which block the index belongs to.
		struct RandomSpecBlock
		{
			SpecBlock* block = nullptr;
			std::size_t begin_index = 0;
		};

		// Find the block which the spec index is in, or nullptr when the block is not created yet.
		SpecBlock* FindSpecBlock(std::size_t index);
		SpecBlock const* FindSpecBlock(std::size_t index) const;
		// Create the block which the spec index is in, and put it into the queue which it belongs to.
		SpecBlock* CreateSpecBlock(std::size_t index);

		// Allocate the slot of the spec of the id: the block of the id is created when it does not exist yet, and the
		// slot is returned through the pointer. True is returned only when the spec is added for the first time, so
		// the strings of the spec are only stored by the first add of the id.
		bool AllocateEventSpec(EventID id, EventSpecView*& spec);

		// Write the name or the file of the event into the blocks of the strings and return the view of it.
		std::u8string_view StoreString(std::u8string_view string);
		// The wide characters are encoded into UTF-8 by a local buffer, and the UTF-8 string is stored with the same
		// rule as the string which is UTF-8 already. The characters which do not fit into the buffer are cut off.
		std::u8string_view StoreString(std::wstring_view string);
		// Write the characters of the string into the blocks of the strings as they are, and return the view of them.
		// The characters are written into the room which is left in the block which is being written when the room is
		// enough, and a new block is created otherwise. The characters which do not fit into one block are cut off,
		// because the characters of a string are always a slice of one block.
		std::u8string_view WriteString(std::u8string_view string);

		const bool need_file;
		// The blocks of the specs whose ids follow each other from 0: the block of the spec index is the index
		// divided by spec_block_capacity, so the block of an id is found without any search.
		std::pmr::vector<SpecBlock*> sequential_spec_blocks;
		// The blocks of the specs whose ids are not next to the last block of the sequential queue, every block
		// carries the index which it begins at, so the block of an id is found by searching the blocks.
		std::pmr::vector<RandomSpecBlock> random_spec_blocks;
		// The blocks of the characters, they own the characters of the strings of the events.
		std::pmr::vector<StringBlock*> string_blocks;
		// The block which is being written, it is where the next string is written into, and it is empty when no
		// string is stored yet.
		StringBlock* current_block = nullptr;
		// How many characters are written into current_block, which is where the next character is written to.
		// The count is kept here instead of the block, because it only means something together with the block
		// which is being written.
		std::size_t current_block_count = 0;
		// The resource which the blocks of the characters are allocated from and freed to.
		std::pmr::memory_resource* resource;
	};

	struct EventSpecManager
	{

		using EventSpecView = typename SubEventSpecManager::EventSpecView;

		struct Config
		{
			bool need_file = true;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		EventSpecManager(Config config = {})
			: events(
				SubEventSpecManager::Config{ config.need_file, config.resource }
			),
			metadata_events(
				SubEventSpecManager::Config{ false, config.resource }
			)
		{

		}

		EventSpecManager(EventSpecManager&&) = default;
		EventSpecManager(EventSpecManager const&) = delete;

		EventSpecView GetEventSpec(EventID id) const;

		// The name and the file of the interface are stored as they are, the characters are encoded into UTF-8
		// while they are written into the blocks of the strings of the manager of the events.
		bool AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line);
		bool AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line);

		// Visit every event spec which is managed by this manager, the order is unspecified.
		// The string views of the visited EventSpecView point into the blocks of the strings of the managers
		// below, so they stay valid while this manager is alive.
		template<typename VisitorT>
		void ForEachEvent(VisitorT&& visitor) const
		{
			events.ForEachEvent(visitor);
			metadata_events.ForEachEvent(visitor);
		}

	protected:

		SubEventSpecManager events;
		SubEventSpecManager metadata_events;
	};

	struct DcomentWrapper : public UEBabyPram::InsightParser::DataResourceInterface
	{
		DcomentWrapper(Potato::Document::DocumentReader& reader) : reader(reader) {}
		virtual std::int32_t Read(void* out_data, std::uint32_t byte_size) override
		{
			return static_cast<std::int32_t>(reader.StreamRead(static_cast<std::byte*>(out_data), byte_size));
		}
	protected:
		Potato::Document::DocumentReader& reader;
	};

	struct ThreadCPUEventEntry
	{
		EventID event_id;
		DurationSec time;
		std::size_t depth;
	};

	struct ThreadCPUEventView
	{
		ThreadID thread_id;
		ThreadSystemID system_thread_id;
		std::span<ThreadCPUEventEntry const> view;
		// The largest depth of the events of the tree: the root carries 0, and the deepest event carries the count
		// of the levels which the tree has minus one. The parser fills it when the tree is completed, and the views
		// which are copied from a tree carry it as well. It is 0 for a view which was not built from a tree.
		std::size_t max_depth = 0;

		struct FindResult
		{
			EventID event_id;
			std::size_t index_offset = std::numeric_limits<std::size_t>::max();
			std::size_t depth = std::numeric_limits<std::size_t>::max();
			DurationSec time_point;
			operator bool() const { return index_offset != std::numeric_limits<std::size_t>::max(); }
		};

		// One open Event of the one-pass walk of ForEachEvent(). Besides the data of the event which is needed to
		// build its EventView, the entry carries the end time of its last child and the exclude time which is
		// accumulated from the gaps between its children. When the exclude time is not asked for, the two time fields
		// are not used.
		struct EventStackEntry
		{
			EventID event_id;
			std::size_t index_offset = std::numeric_limits<std::size_t>::max();
			std::size_t depth = std::numeric_limits<std::size_t>::max();
			DurationSec time_point;
			DurationSec last_child_end_time;
			DurationSec exclude_time = DurationSec::zero();
			operator bool() const { return index_offset != std::numeric_limits<std::size_t>::max(); }
		};

		FindResult FindFirstEventID(std::span<EventID const> event_ids, std::size_t find_offset = 0) const
		{
			return FindFirstEventID(event_ids, Potato::Misc::IndexSpan<>{find_offset, std::numeric_limits<std::size_t>::max()});
		}
		FindResult FindFirstEventID(std::span<EventID const> event_ids, Potato::Misc::IndexSpan<> index_range) const;
		FindResult FindFirstEventIDOrDepth(std::span<EventID const> event_ids, std::size_t target_depth, Potato::Misc::IndexSpan<> index_range) const;
		FindResult FindFirstEventIDOrDepth(std::span<EventID const> event_ids, std::size_t target_depth, std::size_t offset = 0) const
		{
			return FindFirstEventIDOrDepth(event_ids, target_depth, { offset, std::numeric_limits<std::size_t>::max() });
		}

		FindResult FindFirstDepth(std::size_t depth, std::size_t find_offset = 0) const
		{
			return FindFirstDepth(depth, Potato::Misc::IndexSpan<>{find_offset, std::numeric_limits<std::size_t>::max()});
		}
		FindResult FindFirstDepth(std::size_t depth, Potato::Misc::IndexSpan<> index_range) const;

		struct EventView
		{
			EventID event_id;
			Potato::Misc::IndexSpan<> index_range;
			Potato::Misc::IndexSpan<DurationSec> time_range;
			std::size_t depth = std::numeric_limits<std::size_t>::max();
			operator bool() const { return event_id; }
		};

		EventView FindNextEvent(std::span<EventID const> event_id_span, std::size_t offset = 0) const
		{
			return FindNextEvent(event_id_span, Potato::Misc::IndexSpan<>{offset, std::numeric_limits<std::size_t>::max()});
		}
		
		EventView FindNextEvent(std::span<EventID const> event_id_span, Potato::Misc::IndexSpan<> index_range) const;

		EventView FindChildEvent(std::span<EventID const> event_id_span, EventView parent_event = {}) const;
		EventView FindParentEvent(std::span<EventID const> event_id_span, EventView child_event) const;

		// The visitor of ForEachEvent(): the matched event, the number of EventStackEntry entries which remain valid
		// in the stack after the event was popped (the depth of the event and the number of its ancestors), and the
		// time which the caller asked for: the exclude time when exclude_time is true, the occurrence time
		// (the duration of the event) otherwise. Returning false stops the walk.
		using EventVisitor = Potato::TMP::FunctionRef<bool(EventView const&, std::size_t, DurationSec)>;

		// Walk the whole call tree once and visit every event whose id is in event_ids, or every event when
		// event_ids is empty. The begin of an event is pushed into stack at its depth, and the end marker of the
		// event pops it and builds its EventView. The visitor is called with that view, the number of stack entries
		// which remain valid after the pop (the ancestors of the event are stack[0..depth)), and the occurrence time
		// or the exclude time. The stack has to carry at least max_depth + 1 entries. When exclude_time is true, the
		// walk accumulates the exclude time on the stack: a stack entry starts with its last child end time at the
		// begin of the event, every popped child adds the gap from the parent's last child end time to the child's
		// begin to the parent and moves the parent's last child end time to the child's end, and the popped event adds
		// the gap from its last child end time to its own end before it is reported. The walk stops when the visitor
		// returns false, and the number of matched events is returned, including the event which stopped the walk.
		// A view without a visitor matches no event.
		std::size_t ForEachEvent(
			std::span<EventID const> event_ids,
			std::span<EventStackEntry> stack,
			EventVisitor visitor,
			bool exclude_time = false) const;

		struct ExcludeTimeStatis
		{
			DurationSec active_time = DurationSec::zero();
			DurationSec active_time_without_context_switch = DurationSec::zero();
			std::size_t context_switch_count = 0;
		};

		std::optional<ExcludeTimeStatis> GetExcludeTime(EventView view) const;
		std::optional<ExcludeTimeStatis> GetExcludeTime(EventView view, ContextSwitchEventList const& list) const;

		// The statistic of the context switch events of one time range, which the provider of the
		// exclude time answers for every range it is asked about.
		struct ContextSwitchStatis
		{
			// The time of the range with the time which the thread spent out of the CPU removed, i.e.
			// the time which the thread really spent on the CPU in the range.
			DurationSec removed_context_switch_time = DurationSec::zero();
			// How many context switch events of the thread are in the range.
			std::size_t switch_count = 0;
		};

		// The provider of the context switch statistic of a time range. The view does not depend on the
		// list or on the streamer of the context switch events: a provider is anything which answers
		// the statistic of a range, ex: the list, or the listener of the streamer.
		using ContextSwitchStatisProvider = Potato::TMP::FunctionRef<ContextSwitchStatis(Potato::Misc::IndexSpan<DurationSec>)>;

		// The exclude time of the event, which is the time of the event which is not spent in its
		// children, and the same time with the time which the thread spent out of the CPU removed. The
		// statis of a time range is asked from the provider.
		std::optional<ExcludeTimeStatis> GetExcludeTime(EventView view, ContextSwitchStatisProvider statis_provider) const;

		EventID GetTopEvent() const;
		
		std::optional<Potato::Misc::IndexSpan<DurationSec>> GetTimeRange() const {
			if (view.size() > 0)
			{
				return Potato::Misc::IndexSpan<DurationSec>{ view.begin()->time, view.rbegin()->time };
			}
			return std::nullopt;
		}
	};

	// The owning version of the view of one stack tree (see ThreadCPUEventView).
	//
	// A view only points into the events of a ThreadCPUEvent which the parser builds, and the ParserThreadTimeLine
	// hands the owning tree to the parser as an lvalue reference. A parser can read the tree through the view, or it
	// can move the tree into its own queue for the asynchronous tasks. A tree which a parser moves out of the
	// reference is replaced by an empty tree in the reference, so the ParserThreadTimeLine can fill it again for the
	// next tree without allocating its events every time.
	struct ThreadCPUEvent
	{
		ThreadCPUEvent(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
			: events(resource) {}
		ThreadCPUEvent(ThreadID thread_id, ThreadSystemID system_thread_id, std::pmr::memory_resource* resource = std::pmr::get_default_resource())
			: thread_id(thread_id)
			, system_thread_id(system_thread_id)
			, events(resource) {}
		// Copy the events of the tree and the identity of its thread out of the view.
		ThreadCPUEvent(ThreadCPUEventView event_view, std::pmr::memory_resource* resource = std::pmr::get_default_resource())
			: thread_id(event_view.thread_id)
			, system_thread_id(event_view.system_thread_id)
			, max_depth(event_view.max_depth)
			, events(event_view.view.begin(), event_view.view.end(), resource) {}

		ThreadCPUEvent(ThreadCPUEvent const&) = delete;
		ThreadCPUEvent& operator=(ThreadCPUEvent const&) = delete;
		ThreadCPUEvent(ThreadCPUEvent&&) = default;
		ThreadCPUEvent& operator=(ThreadCPUEvent&&) = default;

		// Replace the stored tree with the tree of the view, the storage is reused instead of being created again.
		ThreadCPUEvent& Assign(ThreadCPUEventView event_view)
		{
			thread_id = event_view.thread_id;
			system_thread_id = event_view.system_thread_id;
			max_depth = event_view.max_depth;
			events.assign(event_view.view.begin(), event_view.view.end());
			return *this;
		}

		// Clear the tree for the next one, the capacity of the events stays so the next tree reuses it.
		void Reset()
		{
			thread_id = ThreadID{};
			system_thread_id = ThreadSystemID{};
			max_depth = 0;
			events.clear();
		}

		// The view of the stored tree, it stays valid while the tree is alive and is not changed.
		operator ThreadCPUEventView() const
		{
			return ThreadCPUEventView{
				thread_id,
				system_thread_id,
				std::span<ThreadCPUEventEntry const>{ events },
				max_depth
			};
		}

		ThreadID thread_id;
		ThreadSystemID system_thread_id;
		// The largest depth of the stored tree, which is described by ThreadCPUEventView::max_depth.
		std::size_t max_depth = 0;
		// The events of the stored tree, which the view of the storage points into.
		std::pmr::vector<ThreadCPUEventEntry> events;
	};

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
	// The time ranges of the frames are kept in the blocks of frame_block_capacity frames: a block is only
	// allocated when the last one is full, so the frames which are already stored are never moved, and the memory
	// of the frames which are not recorded yet is not taken at all. The fast check points are kept on two levels:
	// one boundary per block, which is the begin of the first frame of the block, and one every
	// check_point_frame_interval frames inside the block, so the block is both the storage unit and the coarse
	// search step of the frames, and a time inside a block is located without scanning the whole block.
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
			// How many completed frame blocks the query stream keeps. When the query stream carries more blocks
			// than this and covers more than min_query_time_span, the earliest block is dropped.
			std::size_t max_query_block_count = 64;
			DurationSec min_query_time_span = DurationSec{ 1 };
			// How many completed blocks may wait in the cache stream before a writer waits for the query stream lock.
			std::size_t max_cache_block_count = 4;
		};

		enum class QueryStatus
		{
			// The frame which carries the time point is available, or the time point is before the first frame or
			// after the last completed frame and the trace is flushed.
			Normal,
			// The frame which may carry the time point has not been completed yet.
			Pending,
			// Blocks which overlap the time point have been dropped, so the query stream can not answer it.
			Lost,
		};

		struct FrameReference
		{
			std::size_t frame_index = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;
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
		// of the watched events, the range of a frame is the whole range of its stack tree. True is returned only
		// when completed frame blocks were actually written to the query stream, which is the query signal.
		bool OnCPUStackTree(ThreadCPUEventView event_scope);

		// Complete the input and cache streams and move them into the query stream.
		void Flush();

		// How many frames have been recorded in the whole trace.
		std::size_t GetFrameCount() const { return frame_count.load(std::memory_order_relaxed); }

		// Whether a frame which carries the point is available, is still pending, or has been dropped.
		QueryStatus QueryFrameStatus(DurationSec time_point) const;
		// Query the frame which carries the point. A normal query with no frame is the point before the first frame
		// or after the last frame of the flushed trace.
		QueryStatus QueryFrame(DurationSec time_point, std::optional<FrameReference>& frame) const;

		// The time range of the recorded frame at the index, in the order in which the frames are analyzed.
		// This is kept for the callers which read a retained frame directly.
		std::optional<FrameReference> GetFrameTimeRange(std::size_t index) const;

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

		// Append one frame, the block of the frames is only allocated when the last one is full, so the frames
		// which are already stored are never moved. True is returned when blocks were written to the query stream.
		bool AddFrameTimeRange(Potato::Misc::IndexSpan<DurationSec> time_range);
		void WriteBlocksToQuery(std::deque<FrameBlockPtr>& blocks);
		void FinishInputBlock();
		std::optional<FrameReference> LocateFrameLocked(DurationSec time_point) const;

		// The ids of the watched events and the ids of the watched thread, an id which is not recorded is invalid.
		std::vector<EventID> tick_event_ids;
		std::vector<EventID> frame_event_ids;
		ThreadID game_thread_id;
		ThreadSystemID game_thread_system_id;

		// How many frames have been recorded in the whole trace.
		std::atomic<std::size_t> frame_count{ 0 };
		// The query stream of the frames, the cache stream of the completed blocks which wait for it, and the block
		// which the parse thread is currently filling.
		mutable std::pmr::synchronized_pool_resource resource;
		mutable std::mutex query_mutex;
		std::deque<FrameBlockPtr> query_blocks;
		std::deque<FrameBlockPtr> cache_blocks;
		std::shared_ptr<FrameBlock> input_block;
		std::uint64_t next_serial = 1;
		DurationSec latest_dropped_end = DurationSec::zero();
		bool has_dropped_blocks = false;
		bool flushed = false;
		std::size_t max_query_block_count = 64;
		DurationSec min_query_time_span = DurationSec{ 1 };
		std::size_t max_cache_block_count = 4;
	};

	struct ParserInterface;

	struct ParserThreadTimeLine : public ThreadTimeLineInterface
	{
		ParserThreadTimeLine(ThreadID thread_id, ThreadSystemID thread_system_id, ParserInterface& reference)
			: thread_id(thread_id), thread_system_id(thread_system_id), event(thread_id, thread_system_id), reference(reference) {}
		virtual void AppendBeginEvent(double start_time, std::uint32_t event_id) override;
		virtual void AppendEndEvent(double end_time) override;
		ThreadID thread_id;
		ThreadSystemID thread_system_id;
		std::optional<std::size_t> frame_id;
		std::size_t depth = 0;
		// The largest depth which an event of the tree which is being built has carried, it is reset when the tree is
		// completed and handed to the parser as a ThreadCPUEvent.
		std::size_t max_depth = 0;
		// The tree which is being built. The parser receives it as an lvalue reference, and a parser which moves it
		// into its queue replaces it with a recycled tree, so the next tree still has a storage to fill.
		ThreadCPUEvent event;
		DurationSec last_time = DurationSec::zero();
		ParserInterface& reference;
		~ParserThreadTimeLine();
	};

	struct MemoryTagSnapView
	{
		MemoryTrackerId tracker_id;
		DurationSec time;
		std::variant<
			std::span<int64 const>,
			std::span<uint32 const>
		> tag_span;
		std::span<int64 const> values;
		MemoryTrackerId GetTracker() const { return tracker_id; }
		DurationSec GetTimePoint() const { return time; }
		std::size_t GetValueCount() const { return values.size(); }
		MemoryTagId GetMemoryTagId(std::size_t index) const;
		std::optional<int64> GetMemoryTagValue(std::size_t index) const;
		std::size_t ForeachMemoryTagValue(Potato::TMP::FunctionRef<bool(MemoryTagId, int64)>) const;
		// Answer the value in bytes of every requested tag: the i-th element of value_in_byte is the value which this
		// snapshot sampled for the i-th tag of requires_memory_tag_ids, and std::numeric_limits<int64>::max() when the
		// snapshot does not carry that tag. The order of the output follows the order of the request, and the slots after
		// the last requested tag are left untouched.
		//
		// The return value is the count of the requested tags which the snapshot carries, i.e. the count of the tags which
		// were found instead of the count of the slots which were written, so the caller knows whether the answer covers
		// the request without walking the output again. A tag which the request carries more than once fills several slots
		// but it is one tag which the snapshot carries, so it is counted once.
		//
		// The snapshot answers nothing when it carries fewer values than tags, because a value is read at the index of its
		// tag: the output is left untouched in that case and 0 is returned, so a caller reads the marker of a tag which the
		// snapshot omits only from a snapshot whose two spans are consistent.
		//
		// The walk is done the other way around compared to the request: the tags of the snapshot are visited first, every
		// tag is looked up in requires_memory_tag_ids, and the walk stops as soon as every requested tag is answered. A tag
		// which the request carries more than once is answered once, by the first tag of the snapshot which carries it, so
		// the weight of the walk is the count of the tags of the snapshot which are needed instead of the count of the
		// tags of the snapshot times the count of the requested tags.
		std::size_t GetMemoryTagValues(std::span<MemoryTagId const> requires_memory_tag_ids, std::span<int64> value_in_byte) const;
	};

	struct ParserInterface;

	struct ContextWrapperInterface : private BaseContextWrapper
	{
		friend void ExecuteParser(DcomentWrapper& Resource, ParserInterface& Parser, ContextWrapperInterface& Wrapper);
	};

	struct ParserInterface : private BaseParser
	{
		virtual bool IsParserRequired(ParserRequireFlag flag) const override { return false; }
		virtual void ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration) {}
		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) {}
		virtual void OnCPUStackTree(ThreadCPUEvent& event) {}
		// Called when a CPU event spec ("CpuProfiler/EventSpec") is discovered.
		// Requires ParserRequireFlag::EVENT_SPEC, it is not called without that flag.
		// Note: the same event_name may correspond to multiple EventIDs (the same name can be
		// declared more than once), but the same EventID is reported only once.
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) {}
		// Called when a CPU scoped event (a "Cpu" logger scope) is discovered.
		// Requires ParserRequireFlag::META_DATA.
		// Note: contrary to OnCPUEventDiscovered, the same EventID shows up multiple times
		// (once per scope instance), so implementations must tolerate repeated ids.
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) {}
		virtual	void AllAnalyzeDone() override;
		virtual bool IsThreadRequired(ThreadID thread_id) const { return true; }
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const { return true; }
		virtual void OnMemoryTagSpecId(MemoryTagId tag_id, MemoryTagId parent_id, MemoryTagSetId tag_set_id, std::u8string_view tag_name) {}
		virtual void OnMemoryTrackerSpec(MemoryTrackerId tracker_id, std::u8string_view tracker_name) {}
		virtual void OnMemoryTagSetSpec(MemoryTagSetId tag_set_id, std::u8string_view tag_set_name) {}
		virtual void OnMemoryTagSnap(MemoryTagSnapView snap_view) {}
		virtual void OnBookMarksSpec(int64 book_marks_id, int32 book_marks_line, std::u8string_view file_name, std::wstring_view format_string) {}
		virtual void OnBookMarks(BookMarksId book_marks_id, DurationSec time, std::span<std::uint8_t const> data, std::uint32_t call_stack_id) {}
		static std::wstring_view CoverStringView(wchar_t const* ScopeName, std::size_t ScopeNameLen);

		struct CPUEventInfo
		{
			EventID id;
			std::wstring_view event_name;
			std::wstring_view file_name;
			std::size_t file_line;
		};

		struct ThreadInfo
		{
			ThreadID thread_id;
			ThreadSystemID thread_system_id;
			std::string_view thread_name;
		};

		std::optional<CPUEventInfo> GetCPUEventInfo(EventID event_id) const;
		std::optional<ThreadInfo> GetThreadInfo(ThreadID thread_id) const;
		std::optional<ThreadInfo> GetThreadInfo(ThreadSystemID thread_system_id) const;

	private:

		virtual void OnBookMarks(uint64 book_marks_id, double time, uint8 const* data, std::size_t data_length, uint32 call_stack_id) override
		{
			OnBookMarks(BookMarksId{ book_marks_id }, DurationSec{ time }, std::span<std::uint8_t const>{ data, data_length }, call_stack_id);
		}

		virtual void OnBookMarksSpec(uint64 book_marks_id, int32 book_marks_line, char const* file_name, std::size_t file_name_len, wchar_t const* format_string, std::size_t format_string_len) override
		{
			OnBookMarksSpec(static_cast<int64>(book_marks_id), book_marks_line, std::u8string_view{ reinterpret_cast<char8_t const*>(file_name), file_name_len }, std::wstring_view{ format_string, format_string_len });
		}
		
		virtual void OnCPUEventDiscovered(uint32_t space_id, wchar_t const* event_name, std::size_t event_name_len, wchar_t const* file, std::size_t file_name_len, std::size_t line) override
		{
			return OnCPUEventDiscovered(
				EventID{ space_id }, std::wstring_view{ event_name, event_name_len }, std::wstring_view{ file, file_name_len }, line
			);
		}

		virtual void OnCPUScopeEventDiscovered(uint32_t space_id, char const* event_name, std::size_t event_name_len) override
		{
			return OnCPUScopeEventDiscovered(
				EventID{ space_id }, std::u8string_view{ reinterpret_cast<char8_t const*>(event_name), event_name_len }
			);
		}

		virtual ParserThreadTimeLine* GetThreadTimeLine(uint32 thread_id) override;

		virtual uint32 AddMetaDataLayout(wchar_t const* format, wchar_t const* const* field_names, std::size_t field_names_len) override { return 0; }

		//virtual void SetMetadataSpec(uint32 event_id, uint32 metadata_space_id) override {}
		virtual bool IsThreadRequired(uint32 thread_id) const override { return IsThreadRequired(ThreadID(thread_id)); }
		virtual bool IsThreadResuiredSystemId(uint32 thread_system_id) const override { return IsThreadRequired(ThreadSystemID{thread_system_id}); }
		//virtual uint32 AddMetaData(uint32 event_id, MetaDataFormat format, uint8 const* data, std::size_t meta_data_len, uint32 thread_id) override;
		//virtual void SetMetadata(uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 TimerId, uint32 ThreadId) override;
		virtual void ContextSwitchEvent(uint32 thread_id, uint32 active_core, double active_start_time, double active_end_time) override {
			return ContextSwitchEvent(ThreadSystemID{ thread_id }, active_core, Potato::Misc::IndexSpan<DurationSec>{DurationSec{ active_start_time }, DurationSec{ active_end_time }});
		}

		virtual void OnThreadDiscovered(uint32 thread_id, uint32 thread_system_id, char const* thread_name, std::size_t thread_name_len) override;
		virtual void OnMemoryTagsSpecId(int64 tag_id, int64 parent_id, int32 tag_set_id, char const* name, std::size_t name_count) override
		{
			return OnMemoryTagSpecId(MemoryTagId{ tag_id }, MemoryTagId{ parent_id }, MemoryTagSetId{tag_set_id}, std::u8string_view{ reinterpret_cast<char8_t const*>(name), name_count });
		}
		virtual void OnMemoryTrackerSpec(int32 tracker_id, char const* name, std::size_t name_count) override 
		{
			return OnMemoryTrackerSpec(MemoryTrackerId{tracker_id}, std::u8string_view{ reinterpret_cast<char8_t const*>(name), name_count });
		};
		virtual void OnMemoryTagSetSpec(int32 tag_set_id, char const* name, std::size_t name_count) override 
		{
			return OnMemoryTagSetSpec(MemoryTagSetId{tag_set_id}, std::u8string_view{ reinterpret_cast<char8_t const*>(name), name_count });
		};
		virtual void OnMemoryTagSnap(int32 tracker_id, double time, int64 const* tags, std::size_t tag_count, int64 const* sampled_value, std::size_t sampled_value_count)
		{
			MemoryTagSnapView view{
				MemoryTrackerId{tracker_id},
				DurationSec{time},
				std::span<std::int64_t const>{tags, tag_count},
				std::span<int64 const>{sampled_value, sampled_value_count}
			};
			return OnMemoryTagSnap(view);
		};
		virtual void OnMemoryTagSnap(int32 tracker_id, double time, uint32 const* tags, std::size_t tag_count, int64 const* sampled_value, std::size_t sampled_value_count)
		{
			MemoryTagSnapView view{
				MemoryTrackerId{tracker_id},
				DurationSec{time},
				std::span<std::uint32_t const>{tags, tag_count},
				std::span<int64 const>{sampled_value, sampled_value_count}
			};
			return OnMemoryTagSnap(view);
		};
		
		struct TimeLineTuple
		{
			ThreadID thread_id;
			ThreadSystemID thread_system_id;
			std::string thread_name;
			std::unique_ptr<ParserThreadTimeLine> time_line;
		};

		std::vector<TimeLineTuple> thread_timelines;

		struct CPUEvent
		{
			EventID id;
			std::wstring event_name;
			std::wstring file_name;
			std::size_t file_line;
		};

		std::unordered_map<EventID, CPUEvent> events;
		
		std::vector<CPUEvent> time_infos;
		std::vector<EventID> frame_event_id;

		//virtual void AddThread(uint32 thread_id, char const* thread_name);
		friend void ExecuteParser(DcomentWrapper& Resource, ParserInterface& Parser, ContextWrapperInterface& Wrapper);
	};

	void ExecuteParser(DcomentWrapper& Resource, ParserInterface& Parser, ContextWrapperInterface& Wrapper)
	{
		// The resource is already a wrapper of the document reader, so it is given to the engine as it is: a
		// caller which has to observe the reads of the input, ex: to report their progress, passes a subclass
		// of DcomentWrapper which overrides Read().
		ExecuteParser(Resource, static_cast<BaseParser&>(Parser), static_cast<BaseContextWrapper&>(Wrapper));
	}
}


//export import UEBabyPramInsightInterface;
