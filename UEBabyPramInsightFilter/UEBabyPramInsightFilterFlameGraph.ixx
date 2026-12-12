module;

#include <cassert>

export module UEBabyPramInsightFilterFlameGraph;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// Collect the stack trees which the event query matches and report the timing of every call path as
	// a flame graph.
	//
	// A call path is a chain of events from the root of a stack tree to the event itself, and the node of
	// a path carries the sum of the duration of every occurrence of that path in the matched stack
	// trees. The children of a node are the calls which were made inside it, so their sum may be larger
	// than the node itself, which is the inclusive time of the call, the same as a flame graph.
	//
	// The query is the same single-element query which EventDetailParser reads (see EventQuery and
	// GetFilterEbnf()): a stack tree is aggregated when one of its events matches the chain element and carries
	// the P and the C chain, the thread condition and the time ranges of the query are matched as well.
	//
	// The time ranges only decide which stack trees are aggregated, not which events of an aggregated tree are
	// counted: the report is the union of the subtrees of the matches, and the time of an event is never cut to
	// the ranges.
	//
	// The query also decides which events of a kept stack tree are aggregated: every event which the chain element
	// matched is aggregated with its whole subtree, and a match which is nested inside another match is already a
	// part of the subtree of that outer match, so the flame graph is the breakdown of the matched subtrees instead
	// of the whole stack tree. The events which only complete the P or the C condition are never aggregated.
	struct EventFlameGraphParser : public Parser
	{
		struct Config
		{
			// The query which the stack trees are selected by, it is built from its text by
			// ParseEventQuery, ex: std::get<EventQuery>(ParseEventQuery(u8"(^Tick^)&C:(^Update^)")).
			// The command line reports the error of a query which is not acceptable, so the parser
			// only receives a query which is ready to be analyzed.
			EventQuery query;
			// The text which the query is built from, it is only reported with the flame graph.
			std::u8string query_text;
			// How many of the longest stack trees are aggregated, 0 for none. The trees are buffered and the buffer is
			// only sorted when it carries more than this count plus half of it (capped at 200), and it is cut to this
			// count when the analysis is done, so the report carries exactly the longest trees.
			std::size_t max_view_count = 10;
			// The path of the folded stack file which the flame graph is written into instead of the text report, the
			// file is created and its previous content is emptied. Every line of the file is one call path and the time
			// which it took on its own, "<Frame>;<Frame>;... <Microsecond>", which is the format of the folded stacks
			// which the flame graph tools (ex: flamegraph.pl) read. The text report is not printed when the path is set.
			std::optional<std::filesystem::path> folded_stack_path;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		EventFlameGraphParser(Config config = {});
		EventFlameGraphParser(EventFlameGraphParser const&) = delete;
		EventFlameGraphParser(EventFlameGraphParser&&) = default;

		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEventView event_scope) override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		// Only the threads which the query counts are analyzed, a query which carries a thread
		// condition only counts the threads which its matcher matched. The thread is known by its
		// thread id and by its system thread id, so both of them are answered.
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		// The stack trees which are kept are aggregated here, the aggregation of a stack tree needs its events, which
		// are only complete after the whole trace is analyzed together with the longest ones which are kept.
		virtual void AllAnalyzeDone() override;
		// Report the flame graph, the analysis has to be done before this is called.
		// The conditions of a query which the parser reads: a query which carries another condition is rejected by the
		// command line instead of being accepted with a condition which the parser would silently ignore.
		static constexpr QueryConditionFlag AcceptedQueryCondition()
		{
			return QueryConditionFlag::Time | QueryConditionFlag::Thread | QueryConditionFlag::Parent | QueryConditionFlag::Child;
		}

		bool PrintToLog(Potato::Log::LogPrinter& printer) override;
	protected:

		// One node of the flame graph. The children are the indices of the nodes of the storage, so a
		// node stays valid when the storage grows.
		struct FlameNode
		{
			FlameNode(std::pmr::memory_resource* resource)
				: children(resource) {}

			EventID event_id;
			// The sum of the duration of every occurrence of this call path. The duration of an occurrence is the
			// time from its beginning to the end of its subtree, and it is never cut to the time ranges of the
			// query: an occurrence which crosses the boundary of a range counts with its whole time.
			DurationSec total_duration = DurationSec::zero();
			std::pmr::vector<std::size_t> children;
		};

		// One kept stack tree: the duration which picks the longest ones and a copy of the events, which are the source
		// of the aggregation. The events of the view which the parser receives only point into the storage of the
		// analysis, which is reused after the stack tree is analyzed, so they are copied here.
		struct StoredView
		{
			StoredView(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: events(resource) {}

			DurationSec duration = DurationSec::zero();
			ThreadID thread_id;
			ThreadSystemID system_thread_id;
			std::optional<std::size_t> frame_count;
			// The largest depth of the copied stack tree, it is handed to the ThreadCPUEventView which the
			// aggregation builds over the copied events.
			std::size_t max_depth = 0;
			std::pmr::vector<ThreadCPUEvent> events;
		};

		// Aggregate one kept stack tree into the flame graph.
		void AggregateStackTree(ThreadCPUEventView event_scope);
		// Write the flame graph into the folded stack file of Config::folded_stack_path instead of the text report:
		// every line is one call path and the time which the path took on its own, the format of the folded stacks.
		bool WriteFoldedStack() const;

		std::pmr::unsynchronized_pool_resource resource;
		EventSpecManager events_manager;
		// The query system which is built from Config::query, the ids of the events are resolved into
		// it when they are discovered, so the stack tree is never matched by a name.
		EventQueryMapping query_mapping;
		// The scratch stack of the query walk, it is sized for every aggregated tree and reused.
		std::vector<ThreadCPUEventView::FindResult> find_stack;
		// The storage of the nodes, the node 0 is the synthetic root of the graph.
		std::pmr::vector<FlameNode> nodes;
		std::u8string query_text;
		// The stack trees which are kept, they are the Config::max_view_count longest ones which the query matches.
		std::pmr::vector<StoredView> stored_views;
		std::size_t max_view_count = 10;
		// The count of the stored views which triggers a sort and a trim: the trees are buffered until the buffer
		// carries max_view_count plus the slack, which is half of max_view_count capped at 200, and only a buffer
		// which is over it is sorted, so the sort is paid for once per slack kept trees instead of once per tree.
		std::size_t view_buffer_limit = 10;
		// The shortest duration of the stored views, 0 while the buffer has never been sorted: a tree which is shorter
		// than it can not be one of the longest trees, so it is dropped without entering the buffer.
		DurationSec min_view_duration = DurationSec::zero();
		// The path of the folded stack file which the flame graph is written into instead of the text report, it is
		// described by Config::folded_stack_path.
		std::optional<std::filesystem::path> folded_stack_path;
	};
}
