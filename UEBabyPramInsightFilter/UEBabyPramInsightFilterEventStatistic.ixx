module;

#include <cassert>

export module UEBabyPramInsightFilterEventStatistic;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserContextSwitchStreamer;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// Collect the timing of the events which the event queries match.
	//
	// Every event which the chain element of a query matches is counted, and the matching is recursive, so an event
	// nested inside another match is counted too; a child whose id equals the id of its parent is not counted. The P
	// and the C conditions only select the matches.
	//
	// One stack tree is analyzed in two steps: MatchOccurrences() collapses the nested matches of the tree into the
	// occurrences which are counted, and CollectStatistics() accumulates every occurrence directly into the statistic
	// of the name of its event. The statistics of a query are kept by EventStatisticMap, keyed by the event name which
	// the event manager stores for the id, and a merged element keys its single name (see merged_event_names), so no
	// statistic is merged by name after the analysis.
	//
	// The matches of one query inside one tree are collapsed first: two matches of the same event whose time ranges
	// overlap are the same call, so only the longest of them is counted. The matches of two queries are never compared.
	//
	// An occurrence is accumulated into the count, the total duration and the total exclude time, and into the stored
	// durations and time ranges which the median, the standard deviation, the histogram, the game frame statistics and
	// the top N (Config::top_count) longest occurrences are built from in AllAnalyzeDone(). The durations, the time
	// ranges and the frames of the game thread are only collected when Config::detailed is set.
	struct EventStatisticParser : public Parser
	{
		struct Config
		{
			// The queries of the analysis, built from their text by ParseEventQuery, ex:
			// std::get<EventQuery>(ParseEventQuery(u8"(^Tick^)")). The command line reports the error of a query which
			// is not acceptable, so the parser only receives the ones which are ready. Every query keeps its own
			// statistics, so the same name may be reported once per query which matches it.
			std::vector<EventQuery> queries;
			// How many of the longest occurrences of every event name are kept, 0 for none.
			std::size_t top_count = 5;
			// Whether the detailed statistics are collected: the median, the standard deviation, the histogram and
			// the counts of the occurrences inside one game frame. The report leaves them out when they are not.
			bool detailed = false;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
			// How many buckets the histogram of the duration of the single occurrence carries, it is only built when
			// the count of the occurrences of an event is greater than top_count.
			std::size_t duration_bucket_count = 5;
			// The path of the CSV file which the statistics are written into instead of the text report. Every
			// statistic which carries an occurrence is one row, the content is UTF-8 and the fields follow RFC 4180.
			std::optional<std::filesystem::path> csv_path;
		};

		// One of the longest occurrences of an event name, with what the report tells about it.
		struct TopEventOccurrence
		{
			Potato::Misc::IndexSpan<DurationSec> time_range;
			// The depth of the occurrence in the stack tree.
			std::size_t depth = 0;
			// The duration of the occurrence without the time spent in the child events.
			DurationSec exclude_time = DurationSec::zero();
			// The time which the thread spent out of the CPU in the time range of the occurrence, it is built in
			// AllAnalyzeDone(), when the context switch events are complete.
			DurationSec context_switch_time = DurationSec::zero();
			// The thread which the occurrence happened on, the name is resolved from the thread info in PrintToLog.
			ThreadID thread_id;
			// The listener which the occurrence reads the context switch time of its range from, it is created for
			// the stack tree which the occurrence is in.
			std::shared_ptr<ContextSwitchStreamer::Listener> context_switch_listener;
		};

		// The statistic of one event name of one query, or of one merged element of one query. It is the value of the
		// map of its query (see EventStatisticMap), so the name of the statistic is the key of the map. The map keeps
		// it by a shared pointer, so the statistic of a name never moves once it is created and a reader may hold the
		// statistic of a map which is still being filled.
		struct EventStatistic
		{
			// One bucket of the histogram of the duration of the single occurrence.
			struct DurationDistributionBucket
			{
				// The range of the durations of the bucket.
				Potato::Misc::IndexSpan<DurationSec> duration_range;
				// How many occurrences fell into the bucket.
				std::size_t count = 0;
				// The share of the bucket over the whole count of the occurrences, in percent.
				double percent = 0.0;
			};

			// The statistics of one count with which the event occurred inside one game frame.
			struct FrameCountStatistic
			{
				// The count of the occurrences of the event inside one game frame.
				std::size_t count = 0;
				// How many game frames carry that count.
				std::size_t frame_count = 0;
				// The mean of the total time which the event took inside such a frame.
				DurationSec mean_duration = DurationSec::zero();
				// The frame of that count in which the event took the most time, and that time.
				Potato::Misc::IndexSpan<DurationSec> longest_frame_time_range;
				DurationSec longest_frame_duration = DurationSec::zero();
			};

			EventStatistic(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: durations(resource), occurrence_time_ranges(resource), frame_count_statistics(resource), duration_distribution(resource), top_occurrences(resource) {}

			// The count of the occurrences of the event.
			std::size_t count = 0;
			// One duration per occurrence, they are what the median and the standard deviation are built from.
			std::pmr::vector<DurationSec> durations;
			// The time ranges of the occurrences, they are what groups the occurrences into the game frames.
			std::pmr::vector<Potato::Misc::IndexSpan<DurationSec>> occurrence_time_ranges;
			// The statistics which are merged by the count of the occurrences inside one game frame, the order is the
			// ascending order of the count.
			std::pmr::vector<FrameCountStatistic> frame_count_statistics;
			// The histogram of the duration of the single occurrence, it is built in AllAnalyzeDone() when the count of
			// the occurrences is greater than Config::top_count.
			std::pmr::vector<DurationDistributionBucket> duration_distribution;
			// The total duration of the occurrences.
			DurationSec total_duration = DurationSec::zero();
			// The total duration of the occurrences without the time spent in the child events.
			DurationSec total_exclude_time = DurationSec::zero();
			// The median of the duration of the single occurrence, which is built in AllAnalyzeDone().
			DurationSec median_duration = DurationSec::zero();
			// The standard deviation of the duration of the single occurrence, which is built in AllAnalyzeDone().
			DurationSec duration_standard_deviation = DurationSec::zero();
			// The top N (Config::top_count) longest occurrences. The occurrences are buffered: the buffer is only sorted
			// when it carries more than top_count plus the slack, and it is cut to top_count in AllAnalyzeDone().
			std::pmr::vector<TopEventOccurrence> top_occurrences;
			// The shortest duration of the buffered occurrences, 0 while the buffer has never been sorted: an occurrence
			// which is shorter than it can not be one of the longest ones, so it never enters the buffer.
			DurationSec min_top_occurrence_duration = DurationSec::zero();
		};

		// The statistics of one query, keyed by the name of the event, or by the single name of a merged element (see
		// merged_event_names), so the ids which carry the same name share one statistic while the trees are analyzed.
		// A statistic is held by a shared pointer, so it is created once per name and is never moved by the map.
		using EventStatisticMap = std::pmr::map<std::u8string_view, std::shared_ptr<EventStatistic>>;

		// One occurrence of the stack tree which the query system matched: the event and the query.
		struct Occurrence
		{
			ThreadCPUEventView::EventView event_view;
			std::size_t query_index = 0;
		};

		EventStatisticParser(Config config = {});

		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEventView event_scope) override;
		virtual void ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration) override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		// Only the threads which a query counts are analyzed, and the game thread as well in the detailed mode,
		// because the frames which the occurrences are grouped by are its stack trees.
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		virtual void AllAnalyzeDone() override;
		virtual void OnTaskContext(Potato::Task::Context& context) override;

		// The temporary buffers of one match walk: the matches which an outer match may still replace, and the scratch
		// stack of the query walk. The parser keeps one of them for the trees which it analyzes, and a task of a
		// parallel walk keeps its own.
		struct QueryMatchingContext
		{
			QueryMatchingContext(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: candidate_occurrences(resource), find_stack(resource) {}

			std::pmr::vector<Occurrence> candidate_occurrences;
			std::pmr::vector<ThreadCPUEventView::FindResult> find_stack;
		};

		virtual void AsyncQueryMatchingFunction(QueryMatchingContext& walk_context, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
		virtual void AsyncOrrcuenceFunction(Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
		// The conditions of a query which the parser reads: a query which carries another condition is rejected by the
		// command line instead of being accepted with a condition which the parser would silently ignore.
		static constexpr QueryConditionFlag AcceptedQueryCondition()
		{
			return QueryConditionFlag::Time | QueryConditionFlag::Thread | QueryConditionFlag::Parent | QueryConditionFlag::Child;
		}

		bool PrintToLog(Potato::Log::LogPrinter& printer) override;

		// The statistics of every query, indexed by the query index.
		std::span<EventStatisticMap const> GetEventStatistics() const { return event_statistics; }

		// The query system which is built from Config::queries.
		EventQueryMapping const& GetQueryMapping() const { return query_mapping; }

	protected:

		// Collapse the matches of one stack tree into the occurrences which have to be counted, in the order of the
		// query. The context carries the scratch storage of the walk, so it is cleared and reused for the next tree,
		// and the walk only reads the query system, so it needs no state of the parser.
		//
		// The walk reports the events of the tree in postorder, which is what the candidate buffer is for: a merged
		// query replaces every nested match with the outer one, a non-merged query keeps one occurrence of an event id
		// and drops the matches which a same-id ancestor replaces (the recursive calls).
		static void MatchOccurrences(
			ThreadCPUEventView event_scope,
			EventQueryMapping const& query_mapping,
			QueryMatchingContext& context,
			std::pmr::vector<Occurrence>& matched_occurrences
		);
		// Accumulate the occurrences of one stack tree directly into the statistics of the names of their events.
		void CollectStatistics(ThreadCPUEventView event_scope, std::span<Occurrence const> matched_occurrences);

		// Find or create the statistic of one event of one query, nullptr when the event carries no name, so it is not
		// counted. A merged element keys its single name, any other element keys the name which the event manager
		// stores for the id.
		EventStatistic* GetEventStatistic(std::size_t query_index, EventID id);
		// Record one occurrence of the statistic: the count, the total duration, the total exclude time, the sample
		// which the median and the standard deviation are built from, and the buffered top N.
		void RecordEventOccurrence(
			ThreadCPUEventView event_scope,
			ThreadCPUEventView::EventView event_view,
			DurationSec exclude_time,
			EventStatistic& statistic,
			std::shared_ptr<ContextSwitchStreamer::Listener> const& context_switch_listener
		);
		// Build the statistics which are merged by the count of the occurrences inside one game frame, and find the
		// frame in which the event took the most time.
		void BuildFrameStatistic(EventStatistic& statistic);
		// Build the histogram of the duration of the single occurrence when the count of the occurrences is greater
		// than top_count.
		void BuildDurationDistribution(EventStatistic& statistic);
		// Print the timing of one event: event_name is the key of the statistic in the map of its query, and is_merged
		// tells whether it merges every event of its element.
		void PrintEventStatistic(Potato::Log::LogPrinter& printer, EventStatistic const& statistic, std::u8string_view event_name, bool is_merged) const;
		// Write one statistic per row into the CSV file of Config::csv_path, ordered by the query and by the total
		// duration, the longest one first. The file is created or emptied.
		bool WriteCSV() const;
		// Write one query back into the text of the query grammar, with the conditions, so the text can be used as an
		// input query again. It is reported with the query and with every row of the CSV file.
		std::wstring FormatQueryText(std::size_t query_index) const;

		std::pmr::unsynchronized_pool_resource resource;
		// The streamer of the context switch events, the events of a thread are streamed to the listeners which the
		// occurrences create, and an occurrence reads the time which its thread spent out of the CPU from them.
		ContextSwitchStreamer context_switch_streamer;
		// The recorder of the game frames, the frames are grouped into the game frame statistics of the occurrences.
		// They are only collected when Config::detailed is set, because those statistics are their only reader.
		GameFrameRecoder game_frame_recoder;
		// The events manager dedups the discovered events and keeps their names.
		EventSpecManager events_manager;
		// The query system which is built from Config::queries, the ids of the events are resolved into it when they
		// are discovered, so the stack tree is never matched by a name.
		EventQueryMapping query_mapping;
		// Whether the listener of the context switch events is shared by the stack trees of one thread: it is set when
		// a query matches every event and carries no time condition, so one listener of the whole trace is enough.
		bool share_context_switch_listener_by_thread = false;
		// The listener of every thread which is shared by its stack trees, keyed by the thread id.
		std::map<ThreadID, std::shared_ptr<ContextSwitchStreamer::Listener>> thread_context_switch_listeners;
		// The statistics of every query, the vector is indexed by the query index and the map of a query is keyed by
		// the name of the event, so the map is complete after the analysis and nothing is merged by name there.
		std::pmr::vector<EventStatisticMap> event_statistics;
		// The name of the merged statistic of every query, empty for a query which does not merge its events. The key
		// of a merged statistic is a view of it, so the names are built once in the constructor and never changed.
		std::pmr::vector<std::pmr::u8string> merged_event_names;
		// The scratch storage of the match walk of the trees which this parser analyzes, it is reused for every tree.
		QueryMatchingContext query_matching_context;
		// The occurrences of the current stack tree after the nested matches are collapsed, in the order of the query.
		std::pmr::vector<Occurrence> matched_occurrences;

		std::atomic_bool analyze_done;
		std::atomic_bool recorded_done;

		std::mutex reused_mutex;
		std::vector<ThreadCPUEventStorage> reused_event_storage;

		struct OccurrenceStorage
		{
			ThreadID thread_id;
			ThreadSystemID system_thread_id;
			std::vector<Occurrence> occurrences;
		};

		std::mutex event_view_mutex;
		std::vector<ThreadCPUEventStorage> pending_event_storage;
		std::vector<OccurrenceStorage> reused_occurrence_storage;
		std::size_t current_thread = 1;

		std::mutex occurrence_mutex;
		std::vector<OccurrenceStorage> pending_occurrence_storage;

		std::size_t top_count = 5;
		// The count of the buffered occurrences which triggers a sort and a trim: top_count plus the slack, which is
		// half of top_count capped at 200, so the sort is paid once per slack occurrences instead of once per one.
		std::size_t top_occurrence_buffer_limit = 5;
		// The count of the buckets of the histogram of the duration of the single occurrence.
		std::size_t duration_bucket_count = 5;
		// Whether the detailed statistics are collected, see Config::detailed.
		bool detailed = false;
		// The path of the CSV file which the statistics are written into instead of the text report, it is
		// described by Config::csv_path.
		std::optional<std::filesystem::path> csv_path;
	};
}