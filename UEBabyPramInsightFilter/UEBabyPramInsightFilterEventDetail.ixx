module;

#include <cassert>

export module UEBabyPramInsightFilterEventDetail;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserDefaultThreadTimeLine;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// Keep a copy of the stack trees which the event query matches, and report the copies when the
	// whole trace is analyzed.
	//
	// The query is the same single-element query which EventStatisticParser counts (see EventQuery and
	// GetFilterEbnf()): a stack tree is kept when one of its events matches the chain element and carries the
	// P and the C chain, the thread condition and the time ranges of the query are matched as well, so a stack
	// tree which the query does not match is not kept.
	//
	// The report of a kept stack tree is built from the events which the query matched: every matched event is
	// reported with its whole subtree, the ancestors which the query did not match are left out, and a match which
	// is nested inside another match is already a part of the subtree of that outer match, so it is only reported
	// once. The events which only complete the P or the C condition are never reported.
	//
	// One kept stack tree is one copy, and Config::max_view_count of the longest ones are kept: the trees are buffered
	// and the buffer is only sorted when it carries more than that count plus half of it (capped at 200), then it is
	// cut back to the count, and the shortest kept tree is what the trees which follow are compared with. The events
	// of the stack tree are copied into the storage of the parser, because the view of the stack tree only points into
	// the storage of the analysis, which is reused after the stack tree is analyzed.
	struct EventDetailParser : public Parser, public DefaultThreadTimeLineReceiver
	{
		struct Config
		{
			// The query which the stack trees are kept by, it is built from its text by
			// ParseEventQuery, ex: std::get<EventQuery>(ParseEventQuery(u8"(^Tick^)&C:(^Update^)")).
			// The command line reports the error of a query which is not acceptable, so the parser
			// only receives a query which is ready to be analyzed.
			EventQuery query;
			// The text which the query is built from, it is only reported with the saved views.
			std::u8string query_text;
			// How many of the longest stack trees are kept, 0 for none. The trees are buffered and the buffer is only
			// sorted when it carries more than this count plus half of it (capped at 200), and it is cut to this count
			// when the analysis is done, so the report carries exactly the longest trees.
			std::size_t max_view_count = 10;
			// How many nodes of one reported tree are printed at most, the nodes over the count are not printed and
			// their place is marked with '...', 0 for no limit. The limit is applied to every reported tree, so a
			// query which captures several calls limits every one of them separately.
			std::size_t max_node_count = 100;
			// How many levels of one reported tree are printed at most, the nodes which are deeper than the count are
			// not printed and their place is marked with '...', 0 for no limit. The root of a reported tree is level 1,
			// so the first count levels are printed, and the mark of a cut off subtree is printed once per node of the
			// deepest printed level.
			std::size_t max_depth = 8;
			// Print only the nodes whose event id is matched by the query, the nodes which are not matched are
			// represented by '...' when they are between two printed nodes or at the edge of a printed subtree.
			bool filter_matched_events = false;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		// One saved stack tree: the storage of the events of the whole tree, so the time which the thread spent off
		// the CPU is reported for the view and for every event of it from the retained query blocks. The view which
		// the parser receives only points into the events of the parser's tree, so the events are copied into the
		// storage of the saved view (see ThreadCPUEvent), and the saved view can be reported after the analysis is
		// done.
		struct StoredView
		{
			StoredView(ThreadCPUEventView view, std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: storage(view, resource) {}

			// The duration of the whole stack tree, it is what the longest ones are picked by.
			DurationSec duration = DurationSec::zero();
			// The events of the saved stack tree and the identity of its thread, the report converts it back into a
			// view of the whole tree.
			ThreadCPUEvent storage;
		};

		EventDetailParser(Config config = {});
		EventDetailParser(EventDetailParser const&) = delete;
		EventDetailParser(EventDetailParser&&) = default;

		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) override;
		// The context switch events are stored in the event list, and the report reads the retained blocks of the
		// saved stack trees.
		virtual void ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration) override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		// Only the threads which the query counts are analyzed, a query which carries a thread
		// condition only counts the threads which its matcher matched. The thread is known by its thread id and by
		// its system thread id, so both of them are answered.
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		virtual void Finish() override;
		// Report every saved stack tree with the events which it carries, the analysis has to be done
		// before this is called.
		// The conditions of a query which the parser reads: a query which carries another condition is rejected by the
		// command line instead of being accepted with a condition which the parser would silently ignore.
		static constexpr QueryConditionFlag AcceptedQueryCondition()
		{
			return QueryConditionFlag::Time | QueryConditionFlag::Thread | QueryConditionFlag::Parent | QueryConditionFlag::Child;
		}

		bool PrintToLog(Potato::Log::LogPrinter& printer) override;

		// The stack trees which are saved, the order is the analysis order.
		std::span<StoredView const> GetStoredViews() const { return stored_views; }

	protected:

		std::pmr::unsynchronized_pool_resource resource;
		// The streamed context switch events, the report reads the retained blocks of the saved stack trees.
		ContextSwitchEventList context_switch_event_list;
		EventSpecManager events_manager;
		ThreadManager thread_manager;
		// The query system which is built from Config::query, the ids of the events are resolved into
		// it when they are discovered, so the stack tree is never matched by a name.
		EventQueryMapping query_mapping;
		// The scratch stack of the query walk, it is sized for every reported tree and reused.
		std::vector<ThreadCPUEventView::EventStackEntry> find_stack;
		std::pmr::vector<StoredView> stored_views;
		std::u8string query_text;
		std::size_t max_view_count = 10;
		// The count of the stored views which triggers a sort and a trim: the trees are buffered until the buffer
		// carries max_view_count plus the slack, which is half of max_view_count capped at 200, and only a buffer
		// which is over it is sorted, so the sort is paid for once per slack kept trees instead of once per tree.
		std::size_t view_buffer_limit = 10;
		// The shortest duration of the stored views, 0 while the buffer has never been sorted: a tree which is shorter
		// than it can not be one of the longest trees, so it is dropped without entering the buffer.
		DurationSec min_view_duration = DurationSec::zero();
		// The limits of the report of one saved stack tree, they are described by Config::max_node_count and
		// Config::max_depth. Every limit is applied to every saved stack tree separately, and the nodes which are
		// left out are marked with '...'.
		std::size_t max_node_count = 100;
		std::size_t max_depth = 8;
		bool filter_matched_events = false;
	};
}
