module;

#include <cassert>

export module UEBabyPramInsightFilterFlameGraph;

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
	struct EventFlameGraphParser : public Parser, public DefaultThreadTimeLineReceiver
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
			// How many of the longest stack trees of every thread are aggregated, 0 for none. The trees are buffered
			// per thread and the report keeps this many longest trees of each thread, then groups them by thread.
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
		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		// Only the threads which the query counts are analyzed, a query which carries a thread
		// condition only counts the threads which its matcher matched. The thread is known by its
		// thread id and by its system thread id, so both of them are answered.
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		// The stack trees which are kept are aggregated here, the aggregation of a stack tree needs its events, which
		// are only complete after the whole trace is analyzed together with the longest ones which are kept.
		virtual void Finish() override;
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

		// One kept stack tree: the duration which picks the longest ones and the storage of the events, which are the
		// source of the aggregation. The events of the view which the parser receives only point into the storage of
		// the analysis, which is reused after the stack tree is analyzed, so they are copied into the storage of the
		// kept tree (see ThreadCPUEvent).
		struct StoredView
		{
			StoredView(ThreadCPUEventView view, std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: storage(view, resource) {}
			explicit StoredView(ThreadCPUEvent&& value)
				: storage(std::move(value)) {}

			DurationSec duration = DurationSec::zero();
			// The events of the kept stack tree and the identity of its thread, the aggregation converts it back into
			// a view of the whole tree.
			ThreadCPUEvent storage;
		};

		struct ThreadIDHash
		{
			std::size_t operator()(ThreadID const& id) const noexcept
			{
				return std::hash<std::uint32_t>{}(id.id);
			}
		};

		// The top views and their own lock for one thread. Local task samples use the same structure; only the global
		// samples are ever shared, so only they contend on the lock.
		struct ThreadStatistic
		{
			explicit ThreadStatistic(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: stored_views(resource) {}

			std::unique_ptr<std::shared_mutex> mutex = std::make_unique<std::shared_mutex>();
			std::pmr::vector<StoredView> stored_views;
			DurationSec min_view_duration = DurationSec::zero();
		};

		// The final flame graph of one thread.
		struct ThreadFlameGraph
		{
			ThreadFlameGraph(ThreadID id, std::string name, std::pmr::memory_resource* resource)
				: thread_id(id)
				, thread_name(std::move(name))
				, nodes(resource) {}

			ThreadID thread_id;
			std::string thread_name;
			std::pmr::vector<FlameNode> nodes;
			DurationSec total_duration = DurationSec::zero();
		};

		struct TaskLocalState
		{
			std::unordered_map<ThreadID, ThreadStatistic, ThreadIDHash> statistics;
			std::size_t sample_count = 0;
		};

		// Process one stored tree and add its matched views to the local statistics of the task. True is returned when
		// the tree carried a matching sample.
		bool ProcessEventTree(ThreadCPUEvent& event, std::size_t task_index);
		bool ProcessEventTreeWithReadLock(ThreadCPUEvent& event, std::size_t task_index);
		void AddStoredView(ThreadStatistic& statistic, ThreadCPUEvent& event, DurationSec duration);
		// Merge the local statistics of one task into the global per-thread statistics. The directory map is guarded
		// by statistics_directory_mutex and every global per-thread statistic is guarded by its own mutex. A
		// non-blocking merge keeps the entries whose locks are busy.
		bool MergeLocalStatistics(std::size_t task_index, bool blocking);
		void MergeThreadStatistic(ThreadStatistic& target, ThreadStatistic& source);
		void RetireMatchingTask();
		void OnTaskContext(Potato::Task::Context& context) override;
		void AsyncMatchingFunction(std::size_t task_index, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
		// Aggregate one kept stack tree into the flame graph of its thread.
		void AggregateStackTree(ThreadFlameGraph& graph, ThreadCPUEventView event_scope);
		void BuildThreadGraphs();
		// Write the flame graph into the folded stack file of Config::folded_stack_path instead of the text report:
		// every line is one call path and the time which the path took on its own, the format of the folded stacks.
		bool WriteFoldedStack() const;

		static constexpr std::size_t local_sample_merge_threshold = 512;
		static constexpr std::size_t pending_event_queue_multiplier = 10;
		static constexpr std::size_t event_batch_size = 8;
		static constexpr std::size_t max_worker_thread_count = 10;

		std::pmr::unsynchronized_pool_resource resource;
		std::pmr::synchronized_pool_resource shared_resource;
		EventSpecManager events_manager;
		ThreadManager thread_manager;
		// The query system which is built from Config::query, the ids of the events are resolved into
		// it when they are discovered, so the stack tree is never matched by a name.
		EventQueryMapping query_mapping;
		std::u8string query_text;
		std::size_t max_view_count = 10;
		// The count of the stored views which triggers a sort and a trim: the trees are buffered until the buffer
		// carries max_view_count plus the slack, which is half of max_view_count capped at 200, and only a buffer
		// which is over it is sorted, so the sort is paid for once per slack kept trees instead of once per tree.
		std::size_t view_buffer_limit = 10;
		// The path of the folded stack file which the flame graph is written into instead of the text report, it is
		// described by Config::folded_stack_path.
		std::optional<std::filesystem::path> folded_stack_path;

		// The global statistics: ThreadId -> its own statistic. The directory map has one lock and every statistic
		// has its own lock.
		std::unordered_map<ThreadID, std::unique_ptr<ThreadStatistic>, ThreadIDHash> global_statistics;
		std::mutex statistics_directory_mutex;
		std::deque<TaskLocalState> task_local_states;
		std::vector<ThreadFlameGraph> thread_graphs;

		// The task context and the asynchronous matching tasks.
		std::size_t matching_task_count = 1;
		std::size_t worker_thread_count = 1;
		std::atomic_bool stop_async{ true };
		std::atomic<std::size_t> running_matching_task_count{ 0 };
		Potato::Task::Context* task_context = nullptr;
		std::vector<Potato::Task::Node::Ptr> async_nodes;

		std::mutex reused_mutex;
		std::vector<ThreadCPUEvent> reused_event_storage;

		std::mutex event_view_mutex;
		std::condition_variable event_view_cv;
		std::deque<ThreadCPUEvent> pending_event_storage;
		alignas(64) std::atomic<std::size_t> pending_event_count{ 0 };
	};
}
