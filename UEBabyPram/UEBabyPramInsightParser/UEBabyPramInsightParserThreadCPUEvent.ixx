module;

export module UEBabyPramInsightParserThreadCPUEvent;

import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserContextSwitchEventList;
import std;
import Potato;

export namespace UEBabyPram::InsightParser
{
	struct ThreadCPUEventEntry
	{
		// The fields are ordered by their alignment, so the entry is 16 bytes instead of 24. The
		// constructor keeps the (event_id, time, depth) order at the call sites.
		DurationSec time;
		EventID event_id;
		std::uint32_t depth;

		ThreadCPUEventEntry(EventID in_event_id, DurationSec in_time, std::uint32_t in_depth)
			: time(in_time), event_id(in_event_id), depth(in_depth) {}
	};
	static_assert(sizeof(ThreadCPUEventEntry) == 16);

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
	// A view only points into the events of a ThreadCPUEvent which the parser builds, and the DefaultThreadTimeLine
	// hands the owning tree to the parser as an lvalue reference. A parser can read the tree through the view, or it
	// can move the tree into its own queue for the asynchronous tasks. A tree which a parser moves out of the
	// reference is replaced by an empty tree in the reference, so the DefaultThreadTimeLine can fill it again for the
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
}
