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
	// Every query carries one chain element (see EventQuery and GetFilterEbnf()), and the element is the event
	// whose timing is collected: every event which the element matches is counted, and the matching is recursive,
	// so an event which is nested inside another matched event is counted too. A child whose event id is the same
	// as the id of its parent is not counted, but its own children are still searched. The P and the C condition
	// of the query only select the matches, the events which complete them are never counted.
	//
	// During the analysis every event id of every chain element is accumulated into its own record, which keeps no name,
	// and the records are aggregated into the statistics of the names in AllAnalyzeDone(): every query keeps its own
	// statistics, the events which carry the same name share one statistic inside one query, and a merged element
	// reports one statistic of the element itself. An id which is discovered but never occurs keeps no record, so it
	// is not reported.
	//
	// The matches of one query inside one stack tree are collapsed before they are counted: two matches of the same
	// event whose time ranges overlap are the same call, so only the longest of them is counted and the shorter ones
	// are ignored, which is what keeps a recursive call of the same event from being counted twice. The matches of
	// two queries are never compared.
	//
	// Every counted occurrence is accumulated into the record of its event id:
	//   - the occurrence count, the total duration and the total exclude time (the duration without
	//     the time spent in the child events),
	//   - the median and the standard deviation of the duration of the single occurrence, which are
	//     built from the stored occurrences in AllAnalyzeDone(), when the records are merged by name,
	//   - the time ranges of the top N (Config::top_count) longest occurrences, with the exclude time
	//     of every one of them and its exclude time without the context switch time, which are merged
	//     by name and completed in AllAnalyzeDone() when the context switch events are complete.
	// The median, the standard deviation, the duration histogram and the counts of the occurrences inside one
	// game frame are only collected when Config::detailed is set; a trace which does not need them does not pay
	// for the stored durations and time ranges, and the report leaves them out.
	struct EventStatisticParser : public Parser
	{
		struct Config
		{
			// The queries of the analysis, every one of them is built from its text by ParseEventQuery,
			// ex: std::get<EventQuery>(ParseEventQuery(u8"(^Tick^)")). The command line
			// collects them from the -es arguments, and it reports the error of a query which is not
			// acceptable, so the parser only receives the queries which are ready to be analyzed.
			// Every query keeps its own statistics, and the same event name is counted independently by
			// two queries, so the same name may be reported twice when it is matched by two queries.
			// The queries are taken over by the parser.
			std::vector<EventQuery> queries;
			// How many of the longest occurrences of every event name are kept as a time range,
			// 0 for none.
			std::size_t top_count = 5;
			// Whether the detailed statistics are collected: the median and the standard deviation of the duration,
			// the histogram of the duration and the counts of the occurrences inside one game frame. They are not
			// collected by default, so a trace which only needs the count and the total time does not pay for them,
			// and the report and the CSV file leave them out when they are not collected.
			bool detailed = false;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
			// How many buckets the histogram of the duration of the single occurrence carries, it is only built when the
			// count of the occurrences of an event is greater than top_count, and the range from the shortest duration to
			// the longest one is split into this count of buckets.
			std::size_t duration_bucket_count = 5;
			// The path of the CSV file which the statistics are written into instead of the text report, the file is
			// created and its previous content is emptied. Every statistic which carries an occurrence is one row of
			// the file, the content is UTF-8 and the fields follow RFC 4180 (a field which carries the delimiter, the
			// quote or a line break is quoted, and the quotes inside it are doubled), so a spreadsheet or a script can
			// read it. The text report is not printed when the path is set.
			std::optional<std::filesystem::path> csv_path;
		};

		// One of the longest occurrences of an event name, the time range of the occurrence, its
		// exclude time, the context switch time, the exclude time without the context switch time
		// and the thread which the occurrence happened on are kept, so that the occurrence can be
		// reported.
		struct TopEventOccurrence
		{
			Potato::Misc::IndexSpan<DurationSec> time_range;
			// The depth of the occurrence in the stack tree.
			std::size_t depth = 0;
			// The duration of the occurrence without the time spent in the child events.
			DurationSec exclude_time = DurationSec::zero();
			// The time which the thread spent out of the CPU in the whole time range of the occurrence,
			// which is the context switch time of the occurrence. It is built in AllAnalyzeDone(), when
			// the context switch events are complete.
			DurationSec context_switch_time = DurationSec::zero();
			// The thread which the occurrence happened on. The id is kept instead of the name, the
			// name is resolved from the thread info in PrintToLog, so the occurrence does not have
			// to own a copy of the name.
			ThreadID thread_id;
			// The listener which collects the context switch blocks of the thread for the occurrence: it is created
			// with the time range of the stack tree which the occurrence is in, and it is the source of the context
			// switch time of the occurrence.
			std::shared_ptr<ContextSwitchStreamer::Listener> context_switch_listener;
		};

		// The accumulated timing of one event name of one query, or of one merged element of one query: the records
		// are keyed by the query and the name (or by the query of a merged element), so the ids which carry the same
		// name share one record and AllAnalyzeDone() does not have to aggregate by the name again. The record keeps
		// the ids which it counts, so the report tells every id of the name.
		struct EventStatisticRecord
		{
			EventStatisticRecord(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: event_ids(resource), durations(resource), occurrence_time_ranges(resource), top_occurrences(resource) {}

			std::size_t query_index = 0;
			// The name of the record, it is the key of a normal element; a merged element carries no name.
			std::u8string_view event_name;
			// The ids which the record counts: the ids which carry the name, or every id of a merged element.
			std::pmr::vector<EventID> event_ids;
			// The count of the occurrences of the event.
			std::size_t count = 0;
			DurationSec total_duration = DurationSec::zero();
			DurationSec total_exclude_time = DurationSec::zero();
			// One duration per occurrence.
			std::pmr::vector<DurationSec> durations;
			// The time ranges of the occurrences.
			std::pmr::vector<Potato::Misc::IndexSpan<DurationSec>> occurrence_time_ranges;
			// The buffered top occurrences of the record.
			std::pmr::vector<TopEventOccurrence> top_occurrences;
			// The shortest duration of the buffered occurrences, 0 while the buffer has never been sorted: an occurrence
			// which is shorter than it can not be one of the longest ones, so it never enters the buffer.
			DurationSec min_top_occurrence_duration = DurationSec::zero();
		};

		// The statistic of one event name of one query, or of one merged element of one query. It is built in
		// AllAnalyzeDone() from the records of the ids which carry the name, and it is what the report prints.
		// Every occurrence of the name is accumulated here, and the time ranges of the longest occurrences are kept,
		// so that the occurrences which cost the most time can be reported.
		struct EventStatistic
		{
			// One bucket of the histogram of the duration of the single occurrence: the range of the durations which it
			// carries, how many occurrences fell into it, and the share of them over the whole count.
			struct DurationDistributionBucket
			{
				// The range of the durations of the bucket.
				Potato::Misc::IndexSpan<DurationSec> duration_range;
				// How many occurrences fell into the bucket.
				std::size_t count = 0;
				// The share of the bucket over the whole count of the occurrences, in percent.
				double percent = 0.0;
			};

			// The statistics of one count with which the event occurred inside one game frame: the frames which carry that
			// count, and the mean of the total time which the event took inside those frames.
			struct FrameCountStatistic
			{
				// The count of the occurrences of the event inside one game frame.
				std::size_t count = 0;
				// How many game frames carry that count.
				std::size_t frame_count = 0;
				// The mean of the total time which the event took inside such a frame.
				DurationSec mean_duration = DurationSec::zero();
				// The game frame which carries that count and in which the event took the most time, and that time.
				Potato::Misc::IndexSpan<DurationSec> longest_frame_time_range;
				DurationSec longest_frame_duration = DurationSec::zero();
			};

			EventStatistic(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: event_name(resource), event_ids(resource), durations(resource), occurrence_time_ranges(resource), frame_count_statistics(resource), duration_distribution(resource), top_occurrences(resource) {}

			// The index of the query which counts the event, see EventQueryMapping::GetQueries(). Together with the name
			// of the event it is the key of the statistic: one name keeps one statistic inside one query, and two queries
			// never share a statistic.
			std::size_t query_index = 0;
			// The ids of the events which carry the name of the statistic, the ids are collected when the records are
			// aggregated, and the report tells how many of them the name belongs to.
			std::pmr::vector<EventID> event_ids;
			// Whether the statistic merges every event which its chain element matches: the name of such a statistic is
			// the regular expression of the element, and the ids of all matched events are counted together.
			bool is_merged = false;
			// The name of the event, or the regular expression of the merged element, it is taken from the record of
			// the statistic in AllAnalyzeDone().
			std::pmr::u8string event_name;
			// The count of the occurrences of the event.
			std::size_t count = 0;
			// One duration per occurrence, the durations are kept to build the median and the
			// standard deviation of the duration of the single occurrence in AllAnalyzeDone().
			std::pmr::vector<DurationSec> durations;
			// The time ranges of the occurrences, they are what the occurrences are grouped into the game frames by, the
			// game frame of an occurrence is the one which carries its beginning.
			std::pmr::vector<Potato::Misc::IndexSpan<DurationSec>> occurrence_time_ranges;
			// The statistics which are merged by the count of the occurrences inside one game frame, the order is the
			// ascending order of the count.
			std::pmr::vector<FrameCountStatistic> frame_count_statistics;
			// The histogram of the duration of the single occurrence, it is built in AllAnalyzeDone() when the count of the
			// occurrences is greater than Config::top_count: the range from the shortest duration to the longest one is split
			// into Config::duration_bucket_count buckets.
			std::pmr::vector<DurationDistributionBucket> duration_distribution;
			// The total duration of the occurrences, which is the sum of the duration of every
			// single occurrence.
			DurationSec total_duration = DurationSec::zero();
			// The total duration of the occurrences without the time spent in the child events.
			DurationSec total_exclude_time = DurationSec::zero();
			// The median of the duration of the single occurrence, which is built in AllAnalyzeDone().
			DurationSec median_duration = DurationSec::zero();
			// The standard deviation of the duration of the single occurrence, which is the square
			// root of the variance of the durations, it is built in AllAnalyzeDone().
			DurationSec duration_standard_deviation = DurationSec::zero();
			// The top N (Config::top_count) longest occurrences, each one keeps its time range, its
			// exclude time and its exclude time without the context switch time. The occurrences are buffered: the
			// buffer is only sorted when it carries more than top_count plus half of top_count (capped at 200)
			// occurrences, and it is cut to top_count when the analysis is done, so exactly the longest ones are
			// reported.
			std::pmr::vector<TopEventOccurrence> top_occurrences;
			// The shortest duration of the buffered occurrences, 0 while the buffer has never been sorted: an occurrence
			// which is shorter than it can not be one of the longest ones, so it never enters the buffer.
			DurationSec min_top_occurrence_duration = DurationSec::zero();
		};

		// One occurrence of the stack tree which the query system matched: the event and the query.
		struct Occurrence
		{
			ThreadCPUEventView::EventView event_view;
			std::size_t query_index = 0;
		};

		// The capacity of one block which maps an event id to the index of its record.
		static constexpr std::size_t event_record_block_capacity = 2048;

		// One slot of the block which maps an event id to the index of its record, the id of the slot tells whether
		// the slot is used.
		struct EventRecordSlot
		{
			EventID event_id;
			std::size_t record_index = 0;
		};

		// One block of the map, it always begins at its aligned index, which means that the block of an id is the
		// index divided by the capacity, and the slot inside the block is the remainder.
		struct EventRecordBlock
		{
			std::array<EventRecordSlot, event_record_block_capacity> slots;
		};

		// One block which is not next to the sequential blocks, it carries the index which it begins at, so the block
		// of an id is found by searching the queue.
		struct RandomEventRecordBlock
		{
			EventRecordBlock* block = nullptr;
			std::size_t begin_index = 0;
		};

		// The blocks of one query which map the event ids to their records, with the same scheme as
		// SubEventSpecManager: the blocks of the ids which follow each other begin at 0 and are found by the id
		// divided by the capacity, the other blocks carry the index which they begin at.
		struct EventRecordIndex
		{
			EventRecordIndex(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: sequential_blocks(resource), random_blocks(resource) {}

			std::pmr::vector<EventRecordBlock*> sequential_blocks;
			std::pmr::vector<RandomEventRecordBlock> random_blocks;
		};

		EventStatisticParser(Config config = {});

		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEventView event_scope) override;
		virtual void ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration) override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		// Only the threads which at least one query counts are analyzed: a query which carries a thread
		// condition only counts the threads which its matcher matched, so a thread which is matched by no
		// query carries no event which has to be counted. The thread is known by its thread id and by its
		// system thread id, so both of them are answered.
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		virtual void AllAnalyzeDone() override;
		// The conditions of a query which the parser reads: a query which carries another condition is rejected by the
		// command line instead of being accepted with a condition which the parser would silently ignore.
		static constexpr QueryConditionFlag AcceptedQueryCondition()
		{
			return QueryConditionFlag::Time | QueryConditionFlag::Thread | QueryConditionFlag::Parent | QueryConditionFlag::Child;
		}

		bool PrintToLog(Potato::Log::LogPrinter& printer) override;

		// The statistics of every event of every query, keyed by EventStatistic::query_index and by the id of the
		// event, the order is unspecified.
		std::span<EventStatistic const> GetEventStatistics() const { return event_statistics; }

		// The query system which is built from Config::queries, it resolves the regular expression of
		// every chain element into the ids of the events and it tells which occurrences are counted.
		EventQueryMapping const& GetQueryMapping() const { return query_mapping; }

	protected:

		// Find or create the record of one event of one query. The record of a normal element is keyed by the query
		// and the name of the event, so the ids which carry the same name share one record and AllAnalyzeDone() does
		// not have to aggregate the names again; the record of a merged element is shared by every id of the query.
		// The id is mapped to the record in a block, so the record of an id which is already counted is found without
		// a search.
		EventStatisticRecord& AddEventStatisticRecord(std::size_t query_index, EventID id);
		// Find the block of the map which the event id is in, or nullptr when the block is not created yet.
		EventRecordBlock* FindEventRecordBlock(EventRecordIndex& index, std::size_t event_id);
		// Create the block of the map which the event id is in, and put it into the queue which it belongs to.
		EventRecordBlock* CreateEventRecordBlock(EventRecordIndex& index, std::size_t event_id);
		// Record one occurrence of the event of the record: the occurrence count, the total
		// duration and the total exclude time are accumulated, the sample of the occurrence is
		// stored for the median and the standard deviation, and the time range of the occurrence is
		// kept with its thread and its exclude time when it enters the buffered top N of the record.
		// The listener of the context switch events is created once for the stack tree and shared by every
		// occurrence of the tree, so the events of the thread are only collected once per tree.
		void RecordEventOccurrence(
			ThreadCPUEventView event_scope,
			ThreadCPUEventView::EventView event_view,
			DurationSec exclude_time,
			EventStatisticRecord& record,
			std::shared_ptr<ContextSwitchStreamer::Listener> const& context_switch_listener
		);
		// Build the statistics which are merged by the count of the occurrences inside one game frame, and find the game
		// frame in which the event took the most time, they are built in AllAnalyzeDone() from the frames which the
		// recorder of the game frames collected.
		void BuildFrameStatistic(EventStatistic& statistic);
		// Build the histogram of the duration of the single occurrence when the count of the occurrences is greater than
		// top_count: the range from the shortest duration to the longest one is split into duration_bucket_count buckets,
		// and every bucket keeps how many occurrences fell into it and the share of them over the whole count.
		void BuildDurationDistribution(EventStatistic& statistic);
		// Print the timing of one event, the name is the copy which the statistic carries.
		void PrintEventStatistic(Potato::Log::LogPrinter& printer, EventStatistic const& statistic) const;
		// Write every statistic which carries an occurrence into the CSV file of Config::csv_path, the file is
		// created or emptied. One row carries one statistic, and the rows are ordered by the query and by the total
		// duration of the statistic, the longest one first. The header of the file names the columns.
		bool WriteCSV() const;
		// Write one query back into the text of the query grammar: the regular expression of every element with the
		// delimiters of its kind, and the thread and the time conditions, so the text can be used as an input query
		// again. The text is also reported with the query and with every row of the CSV file.
		std::wstring FormatQueryText(std::size_t query_index) const;

		std::pmr::unsynchronized_pool_resource resource;
		// The streamer of the context switch events, the blocks of the events are streamed to the listeners which a
		// stack tree creates for its time range, and the occurrences of the tree read the time which their thread
		// spent out of the CPU from the blocks which the listener collected.
		ContextSwitchStreamer context_switch_streamer;
		// The recorder of the game frames: the events which begin a frame and the game thread itself are recorded by it,
		// and the time range of every frame which the analysis meets is kept, so an occurrence is grouped into the frame
		// which carries its beginning.
		GameFrameRecoder game_frame_recoder;
		// The events manager dedups the discovered events and keeps their names, so the query system is asked about
		// every event once, and the name of an event is resolved from it when the stack tree creates its statistic.
		EventSpecManager events_manager;
		// The query system which is built from Config::queries, the ids of the events are resolved
		// into it when they are discovered, so the stack tree is never matched by a name.
		EventQueryMapping query_mapping;
		// Whether the listener of the context switch events is shared by the stack trees of one thread: it is set when
		// a query carries an element which matches every event and carries no time condition, so every stack tree of
		// the thread is counted and one listener which covers the whole trace is enough for all of them.
		bool share_context_switch_listener_by_thread = false;
		// The listener of every thread which is shared by its stack trees, keyed by the thread id. The listener covers
		// the whole trace, so the context switch events of the thread are collected once instead of once per tree. It
		// is only used when share_context_switch_listener_by_thread is set.
		std::map<ThreadID, std::shared_ptr<ContextSwitchStreamer::Listener>> thread_context_switch_listeners;
		// The accumulated timing of every event name of every chain element, keyed by the query and the name, or by
		// the query of a merged element. The ids which carry the same name share one record, so the records are the
		// statistics which the report prints after AllAnalyzeDone().
		std::pmr::vector<EventStatisticRecord> event_statistic_records;
		// One block map for every query which maps the event id to the index of its record, so an occurrence finds
		// its record without a walk.
		std::pmr::vector<EventRecordIndex> event_record_indices;
		// The index of the merged record of every query, max when the query has not created its record yet.
		std::pmr::vector<std::size_t> merged_record_indices;
		// The index of the record of a (query, event name), the name is the key of a normal record.
		std::map<std::pair<std::size_t, std::u8string_view>, std::size_t> name_record_indices;
		// The statistics of every event name of every query, or of every merged element, they are built from the
		// records in AllAnalyzeDone() and they are what the report prints.
		std::pmr::vector<EventStatistic> event_statistics;
		// The occurrences of the current query which an outer match may still replace: a merged query keeps every
		// match of the query here until the query ends, a non-merged query keeps only the matches which carry a
		// same-id ancestor. The buffer is cleared for every stack tree, and it is emptied whenever the walk moves to
		// the next query.
		std::pmr::vector<Occurrence> candidate_occurrences;
		// The occurrences of the current stack tree after the nested matches are collapsed, in the order of the query.
		// An occurrence is never compared again after it is moved here, so the recording after the walk does not have
		// to deduplicate anything.
		std::pmr::vector<Occurrence> matched_occurrences;

		std::size_t top_count = 5;
		// The count of the buffered occurrences which triggers a sort and a trim: every statistic keeps the occurrences
		// until its buffer carries top_count plus the slack, which is half of top_count capped at 200, and only a buffer
		// which is over it is sorted, so the sort is paid for once per slack kept occurrences instead of once per
		// occurrence.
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