module;

#include <re2/re2.h>

export module UEBabyPramInsightFilterExcludeStatistic;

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
	// Report the events which the query selects, ordered by the highest Exclude Time of their occurrences. The event
	// name is the key: every occurrence of the same name is counted into one statistic, and the occurrence which has
	// the highest Exclude Time of the name is the one which the row reports. The row also carries the count, the mean,
	// the median and the standard deviation of the Exclude Time of every occurrence of the name.
	struct ExcludeStatisticParser : public Parser, public DefaultThreadTimeLineReceiver
	{
		struct Config
		{
			// The query of the analysis, it is built by ParseEventQuery and checked by the command line, so it only
			// carries the conditions which the parser reads.
			EventQuery query;
			// How many event names the report lists, 0 for no limit, the default is 50.
			std::size_t top_count = 50;
			// How many occurrences of one event keep the highest Exclude Time values and their time ranges.
			std::size_t top_occurrence_count = 5;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		// The statistic of one event name. The occurrences are counted by name, so two event ids which carry the same
		// name share the statistic.
		struct EventStatistic
		{
			explicit EventStatistic(std::pmr::memory_resource* resource)
				: name(resource)
				, top_occurrences(resource) {}

			struct TopExcludeOccurrence
			{
				DurationSec exclude_time = DurationSec::zero();
				Potato::Misc::IndexSpan<DurationSec> time_range;
			};

			std::pmr::u8string name;
			std::size_t count = 0;
			DurationSec total_exclude_time = DurationSec::zero();
			// The incremental mean and sum of squared deviations of the Exclude Time of every occurrence.
			long double running_exclude_mean = 0.0L;
			long double running_exclude_m2 = 0.0L;
			// The highest Exclude Time occurrences, ordered from the highest Exclude Time to the lowest.
			std::pmr::vector<TopExcludeOccurrence> top_occurrences;
			// The occurrence which carries the highest Exclude Time of the name: its Exclude Time, its time range and
			// its duration.
			DurationSec max_exclude_time = DurationSec::zero();
			Potato::Misc::IndexSpan<DurationSec> max_time_range;
			DurationSec max_duration = DurationSec::zero();
			// The statistics of the Exclude Time of every occurrence of the name.
			DurationSec mean_exclude_time = DurationSec::zero();
			DurationSec standard_deviation = DurationSec::zero();
		};

		ExcludeStatisticParser(Config config = {});

		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		virtual void Finish() override;
		bool PrintToLog(Potato::Log::LogPrinter& printer) override;
		virtual void OnTaskContext(Potato::Task::Context& context) override;

		// The conditions which the query may carry, which are the same as the ones of -es.
		static constexpr QueryConditionFlag AcceptedQueryCondition()
		{
			return QueryConditionFlag::Time | QueryConditionFlag::Thread | QueryConditionFlag::Parent | QueryConditionFlag::Child;
		}

		std::span<EventStatistic const> GetEventStatistics() const { return event_statistics; }

	protected:

		// The scratch of one analysis task: the matches of the tree which an outer match may still replace, the
		// occurrences which are counted, and the stack of the query walk.
		struct AnalysisScratch
		{
			struct MatchedOccurrence
			{
				ThreadCPUEventView::EventView event_view;
				DurationSec exclude_time = DurationSec::zero();
			};

			AnalysisScratch(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: candidate_occurrences(resource), matched_occurrences(resource), find_stack(resource) {}

			std::pmr::vector<MatchedOccurrence> candidate_occurrences;
			std::pmr::vector<MatchedOccurrence> matched_occurrences;
			std::pmr::vector<ThreadCPUEventView::EventStackEntry> find_stack;
		};

		// How many tasks the analysis may run on, which is also the count of the shards of the statistics. The tasks
		// of every parser of a run share the threads of the task context, so the count is bounded.
		static constexpr std::size_t max_analysis_task_count = 4;

		// Store the name of an event id, the name is what the occurrences of every id are counted by.
		void RecordEventName(EventID id, std::u8string_view event_name);
		void RecordEventName(EventID id, std::wstring_view event_name);

		// The analysis of one stored tree, which runs on one of the tasks: the matches are collapsed into the
		// occurrences which are counted, and every occurrence is recorded into the slot of the task.
		void AnalyzeStoredTree(ThreadCPUEventView event_scope, std::size_t slot);
		// One occurrence which a matching task hands to the recording tasks.
		struct ExcludeOccurrence
		{
			std::size_t event_id = 0;
			Potato::Misc::IndexSpan<DurationSec> time_range;
			DurationSec exclude_time = DurationSec::zero();
		};
		struct OccurrenceStorage
		{
			std::vector<ExcludeOccurrence> occurrences;
		};
		OccurrenceStorage TakeReusedOccurrenceStorage();
		void PushOccurrenceStorage(OccurrenceStorage&& storage);
		void AsyncRecordingFunction(std::size_t task_index, bool is_primary, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
		void RetireRecordingTask();
		// Add one occurrence to the statistic of its event id, and replace the highest occurrence of the id when this
		// one carries a higher Exclude Time. The name of the id is resolved when the analysis is done (see
		// Finish), so the analysis of a tree does not depend on the order of the discovery of the names.
		void RecordOccurrence(std::size_t slot, std::size_t event_id, Potato::Misc::IndexSpan<DurationSec> time_range, DurationSec exclude_time);
		// Keep the highest top_occurrence_count Exclude Time occurrences of one statistic.
		void InsertTopExcludeOccurrence(EventStatistic& statistic, DurationSec exclude_time, Potato::Misc::IndexSpan<DurationSec> time_range);
		// Build the mean and the standard deviation of one statistic, and the order of the report.
		void BuildStatistic(EventStatistic& statistic);

		// The parse thread and the async tasks share the upstream resource through the synchronized shared_resource,
		// so every allocation path is serialized.
		std::pmr::synchronized_pool_resource resource;
		// The analysis runs on tasks beside the parse thread, so the memory which a task allocates is taken from a
		// synchronized pool of its own: the statistics of the slots and their samples.
		std::pmr::synchronized_pool_resource shared_resource;

		// The query system which resolves the chain, the time and the thread conditions and tells which occurrences the
		// query counts.
		EventQueryMapping query_mapping;
		// The events manager dedups the discovered events, so the query system is only asked about an event once, and
		// the lookup of the dedup of the query system is skipped. The file and the line of the spec are not read here.
		EventSpecManager events_manager;
		ThreadManager thread_manager;

		// The queue of the stored trees and the tasks which analyze them, and the scratch of every task slot.
		AsyncTreeQueue tree_queue;
		std::array<AnalysisScratch, max_analysis_task_count> analysis_scratches;

		// The matching tasks hand completed occurrence storages to the dedicated recording tasks through this
		// bounded queue, and the recording tasks return the empty storages for reuse.
		std::mutex occurrence_mutex;
		std::deque<OccurrenceStorage> pending_occurrence_storage;
		std::deque<OccurrenceStorage> reused_occurrence_storage;
		alignas(64) std::atomic<std::size_t> pending_occurrence_count{ 0 };
		std::size_t recording_task_count = 1;
		std::atomic<std::size_t> running_recording_task_count{ 0 };
		std::atomic_bool stop_recording{ true };
		std::vector<Potato::Task::Node::Ptr> recording_nodes;

		// The context which the archive of the statistics is committed to, and the count of the tasks of the analysis.
		Potato::Task::Context* task_context = nullptr;
		std::size_t analysis_task_count = 1;

		// The names of the events are written by the parse thread, and the analysis reads them while it runs. The query
		// system guards its own ids (see EventQueryMapping), so it needs no lock here.
		mutable std::shared_mutex event_name_mutex;

		// The statistics of one slot of the tasks, keyed by the id of the event: a task only writes the slot of its own,
		// so neither the statistics nor the index of their ids needs a lock. The names are resolved when the analysis
		// is done, so every statistic is keyed by the id until then.
		std::array<std::pmr::vector<EventStatistic>, max_analysis_task_count> shard_statistics;
		std::array<std::unordered_map<std::size_t, std::size_t>, max_analysis_task_count> shard_indices;

		// The statistics of every name, merged from the shards for the report.
		std::pmr::vector<EventStatistic> event_statistics;
		// The name of every event id, so an occurrence finds the name which it is counted by.
		std::unordered_map<std::size_t, std::u8string> event_names;
		// The event names ordered by the highest Exclude Time, the order is built in Finish().
		std::pmr::vector<std::size_t> report_order;
		std::size_t top_count = 50;
		std::size_t top_occurrence_count = 5;
		// Whether the query matches every event, in which case every match is counted without collapsing same-id
		// nested matches.
		bool count_all_events = false;
	};
}
