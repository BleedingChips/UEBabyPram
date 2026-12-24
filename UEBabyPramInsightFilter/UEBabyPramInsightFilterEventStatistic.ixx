module;

#include <cassert>

export module UEBabyPramInsightFilterEventStatistic;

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
	// Collect the timing of the events which the event queries match.
	//
	// Every event which the chain element of a query matches is counted, and the matching is recursive, so an event
	// nested inside another match is counted too; a child whose id equals the id of its parent is not counted. The P
	// and the C conditions only select the matches.
	//
	// One stack tree is analyzed in two steps: MatchOccurrences() writes the matches of the tree which are counted into
	// the occurrences, and the recording accumulates every occurrence directly into the statistic of the name of its
	// event. A merged element collapses its nested matches into the outer one, while a non-merged element writes every
	// match directly and does not deduplicate them, so a recursive call with the same event id is counted as well. The
	// statistics of a query are kept by EventStatisticMap, keyed by the event name which the event manager stores for
	// the id, and a merged element keys its single name (see merged_event_names), so no statistic is merged by name
	// after the analysis.
	//
	// The tree is analyzed by two stages of tasks which run beside the thread which parses the trace, so a tree never
	// blocks the parse loop:
	//
	// - OnCPUStackTree() only tests the thread and the time of the queries, then moves the ThreadCPUEvent into the
	//   queue of the matching stage and gives the ParserThreadTimeLine a recycled empty tree to fill again. It returns
	//   at once.
	// - AsyncQueryMatchingFunction() consumes the stored trees, matches them, and resolves the name and the exclude
	//   time of every occurrence while the events of the tree are alive. The occurrences of one tree are handed to
	//   the recording stage together with the identity of the tree and its time range.
	// - AsyncOrrcuenceFunction() consumes the occurrence storages of the queue into a local statistic map of the
	//   recording task. When the local map carries more than local_statistic_merge_threshold entries, the task tries
	//   to take the statistics lock: if it succeeds the local map is merged into the shared statistics, otherwise
	//   the task keeps accumulating. The remaining local map is merged when the task stops.
	//
	// Every stage is one primary task and several secondary tasks, and both of the stages are scheduled once: the
	// primary task commits itself again without a delay after every call, and a secondary task commits itself after a
	// short delay, so the pipeline is drained eagerly while the idle secondary tasks do not spin. Both of the stages
	// are asked to finish at the end of the analysis. The matching stage sets the matching-complete marker after
	// it drains its trees, the recording stage waits for that marker and sets the recording-complete marker after
	// it drains its occurrences and merges its local statistics, and the main thread waits for the recording marker.
	//
	// The matches of a merged element inside one tree are collapsed first: every nested match which the outer match
	// contains is dropped, so the merged statistic counts the outer match once. The matches of a non-merged element are
	// never collapsed or deduplicated: every match which the query system reports is one occurrence. The matches of two
	// queries are never compared.
	//
	// An occurrence is accumulated into the count, the total duration and the total exclude time, and into the stored
	// durations and time ranges which the median, the standard deviation, the histogram, the game frame statistics and
	// the top N (Config::top_count) longest occurrences are built from in AllAnalyzeDone(). The durations, the time
	// ranges and the frames of the game thread are only collected when Config::detailed is set.
	struct EventStatisticParser : public Parser
	{
		enum class SortMode
		{
			MeanDuration,
			MeanExcludeTime,
			MaxDuration,
			MaxExcludeTime,
		};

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
			// How many events of a query the report prints, ordered by Config::sort_mode from the largest one. 0 prints
			// every event.
			std::size_t max_output_count = 10000;
			// How the events of a query are ordered in the report and the CSV file.
			SortMode sort_mode = SortMode::MaxDuration;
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
			// The entry which resolves the context switch statistic of the occurrence's range.
			std::shared_ptr<ContextSwitchStatisEntry> context_switch_statis;
		};

		// One of the highest Exclude Time occurrences of an event name. It matches TopEventOccurrence but carries
		// no context switch statistic.
		struct TopExcludeOccurrence
		{
			Potato::Misc::IndexSpan<DurationSec> time_range;
			std::size_t depth = 0;
			DurationSec exclude_time = DurationSec::zero();
			ThreadID thread_id;
		};

		// The statistic of one event name of one query, or of one merged element of one query. It is the value of the
		// map of its query (see EventStatisticMap), so the name of the statistic is the key of the map. A map node
		// never moves once it is inserted, so a pointer to the statistic stays valid while the map is alive. The
		// recording tasks update a statistic under the statistics lock when they merge their local occurrence list.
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
				// The mean of the total exclude time which the event took inside such a frame.
				DurationSec mean_exclude_time = DurationSec::zero();
				// The frame of that count in which the event took the most time, and that time.
				Potato::Misc::IndexSpan<DurationSec> longest_frame_time_range;
				DurationSec longest_frame_duration = DurationSec::zero();
				// The frame of that count in which the event took the most exclude time, and that time.
				Potato::Misc::IndexSpan<DurationSec> longest_exclude_time_frame_range;
				DurationSec longest_frame_exclude_time = DurationSec::zero();
			};

			// The online statistics of one event inside one game frame, built while the occurrences are recorded.
			struct FrameAccumulator
			{
				std::size_t count = 0;
				DurationSec total_duration = DurationSec::zero();
				DurationSec total_exclude_time = DurationSec::zero();
				Potato::Misc::IndexSpan<DurationSec> frame_time_range;
			};

			EventStatistic(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: durations(resource), exclude_times(resource), frame_accumulators(resource), frame_count_statistics(resource), duration_distribution(resource), exclude_time_distribution(resource), top_occurrences(resource), top_exclude_occurrences(resource) {}

			// The count of the occurrences of the event.
			std::size_t count = 0;
			// One duration per occurrence, they are what the median and the standard deviation are built from.
			std::pmr::vector<DurationSec> durations;
			// One exclude time per occurrence, they are what the median and the standard deviation are built from.
			std::pmr::vector<DurationSec> exclude_times;
			// The occurrences grouped by the game frame which carries their beginning, accumulated while they are
			// recorded so the frame ranges do not have to be kept for the whole trace.
			std::pmr::unordered_map<std::size_t, FrameAccumulator> frame_accumulators;
			// The statistics which are merged by the count of the occurrences inside one game frame, the order is the
			// ascending order of the count.
			std::pmr::vector<FrameCountStatistic> frame_count_statistics;
			// The histogram of the duration of the single occurrence, it is built in AllAnalyzeDone() when the count of
			// the occurrences is greater than Config::top_count.
			std::pmr::vector<DurationDistributionBucket> duration_distribution;
			// The histogram of the exclude time of the single occurrence.
			std::pmr::vector<DurationDistributionBucket> exclude_time_distribution;
			// The total duration of the occurrences.
			DurationSec total_duration = DurationSec::zero();
			// The total duration of the occurrences without the time spent in the child events.
			DurationSec total_exclude_time = DurationSec::zero();
			// The highest single duration and exclude time of the event.
			DurationSec max_duration = DurationSec::zero();
			DurationSec max_exclude_time = DurationSec::zero();
			// The median of the duration of the single occurrence, which is built in AllAnalyzeDone().
			DurationSec median_duration = DurationSec::zero();
			// The standard deviation of the duration of the single occurrence, which is built in AllAnalyzeDone().
			DurationSec duration_standard_deviation = DurationSec::zero();
			// The median and the standard deviation of the exclude time of the single occurrence.
			DurationSec median_exclude_time = DurationSec::zero();
			DurationSec exclude_time_standard_deviation = DurationSec::zero();
			// The top N (Config::top_count) longest occurrences. The occurrences are buffered: the buffer is only sorted
			// when it carries more than top_count plus the slack, and it is cut to top_count in AllAnalyzeDone().
			std::pmr::vector<TopEventOccurrence> top_occurrences;
			// The shortest duration of the buffered occurrences, 0 while the buffer has never been sorted: an occurrence
			// which is shorter than it can not be one of the longest ones, so it never enters the buffer.
			DurationSec min_top_occurrence_duration = DurationSec::zero();
			// The highest Exclude Time occurrences, buffered in the same way as the top occurrences.
			std::pmr::vector<TopExcludeOccurrence> top_exclude_occurrences;
			DurationSec min_top_exclude_occurrence_exclude_time = DurationSec::zero();
		};

		// One memory block of the shared statistics. A block holds a fixed number of statistic entries, so the address
		// of an entry stays stable after the block is full and a new block is added.
		static constexpr std::size_t statistic_block_capacity = 512;

		struct StatisticBlock
		{
			explicit StatisticBlock(std::pmr::memory_resource* resource)
				: entries(resource)
			{
				entries.reserve(statistic_block_capacity);
			}

			std::pmr::vector<EventStatistic> entries;
		};

		// The shared statistics of one query: an EventID to flat index map and a list of blocks which hold the
		// EventStatistic entries. Index is the flat index across the blocks.
		struct StatisticManager
		{
			using Index = std::size_t;

			explicit StatisticManager(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: resource(resource) {}
			StatisticManager(StatisticManager const&) = delete;
			StatisticManager& operator=(StatisticManager const&) = delete;
			StatisticManager(StatisticManager&&) noexcept = default;
			StatisticManager& operator=(StatisticManager&&) noexcept = default;

			std::unordered_map<EventID, Index> indices;
			std::vector<std::unique_ptr<StatisticBlock>> blocks;
			std::pmr::memory_resource* resource = nullptr;

			EventStatistic& At(Index index)
			{
				return blocks[index / statistic_block_capacity]->entries[index % statistic_block_capacity];
			}

			EventStatistic const& At(Index index) const
			{
				return blocks[index / statistic_block_capacity]->entries[index % statistic_block_capacity];
			}

			EventStatistic* Find(EventID id)
			{
				auto found = indices.find(id);
				return found == indices.end()
					? nullptr
					: &At(found->second);
			}

			EventStatistic* FindOrCreate(EventID id)
			{
				auto found = indices.find(id);
				if (found != indices.end())
				{
					return &At(found->second);
				}

				return &InsertNew(id);
			}

			EventStatistic* Insert(EventID id, EventStatistic&& statistic)
			{
				auto found = indices.find(id);
				if (found != indices.end())
				{
					At(found->second) = std::move(statistic);
					return &At(found->second);
				}

				if (blocks.empty() || blocks.back()->entries.size() >= statistic_block_capacity)
				{
					blocks.push_back(std::make_unique<StatisticBlock>(resource));
				}

				Index const index = (blocks.size() - 1) * statistic_block_capacity + blocks.back()->entries.size();
				blocks.back()->entries.emplace_back(std::move(statistic));
				indices.emplace(id, index);
				return &blocks.back()->entries.back();
			}

		protected:

			EventStatistic& InsertNew(EventID id)
			{
				if (blocks.empty() || blocks.back()->entries.size() >= statistic_block_capacity)
				{
					blocks.push_back(std::make_unique<StatisticBlock>(resource));
				}

				Index const index = (blocks.size() - 1) * statistic_block_capacity + blocks.back()->entries.size();
				blocks.back()->entries.emplace_back(resource);
				indices.emplace(id, index);
				return blocks.back()->entries.back();
			}
		};

		// The statistics of one query, keyed by the name of the event, or by the single name of a merged element (see
		// merged_event_names), so the ids which carry the same name share one statistic while the trees are analyzed.
		using EventStatisticMap = std::unordered_map<std::u8string_view, EventStatistic>;

		// One occurrence which waits for the frame which carries its beginning. The query is retried by the recording
		// tasks while a frame is pending and settled from the final query after Flush. The version is the version of
		// the frame query area which the occurrence has already seen. Only the time point and the duration are kept,
		// the range of the occurrence is not needed once its beginning is selected for the frame lookup.
		struct PendingFrameQuery
		{
			DurationSec occurrence_time = DurationSec::zero();
			DurationSec duration = DurationSec::zero();
			DurationSec exclude_time = DurationSec::zero();
			std::size_t query_index = 0;
			EventID event_id;
			std::size_t thread_version = 0;
		};

		// One occurrence of the stack tree which the query system matched: the event and the query. The exclude time is
		// read from the tree while the tree is being matched, so the recording of the occurrences does not need the
		// events of the tree any more, and the name of the statistic is resolved when the analysis is done.
		struct Occurrence
		{
			ThreadCPUEventView::EventView event_view;
			std::size_t query_index = 0;
			// The time of the event without the time which its child events took.
			DurationSec exclude_time = DurationSec::zero();
		};

		// The occurrences of one matched stack tree, which is what the matching task hands to the recording task. The
		// duration of an occurrence is read from its own time range, and the tree is only described by its identity
		// and by its time range, so the events of the tree do not have to be carried to the recording.
		struct OccurrenceStorage
		{
			ThreadID thread_id;
			ThreadSystemID system_thread_id;
			// The whole time range of the tree.
			Potato::Misc::IndexSpan<DurationSec> time_range;
			std::vector<Occurrence> occurrences;
		};

		// How many local statistic entries a recording task carries before it tries to take the statistics lock.
		static constexpr std::size_t local_statistic_merge_threshold = 512;
		// How many occurrences the matching task keeps in its local buffer before it hands them to the recording
		// task, takes a new buffer from the reuse cache and continues the walk.
		static constexpr std::size_t occurrence_stream_threshold = 10000;
		// How many pending storages one task of the consumer stage allows: the producer waits while the queue is over
		// this multiplier times the count of the consumer tasks.
		static constexpr std::size_t pending_queue_multiplier = 6;

		// The local statistics of one recording task: the occurrences which the task took from the queue are
		// accumulated here first, and the map is merged into the shared statistics after it carries more than
		// local_statistic_merge_threshold entries.
		struct RecordingTaskState
		{
			std::vector<std::unordered_map<EventID, std::size_t>> indices;
			std::vector<EventStatistic> statistics;
		};

		EventStatisticParser(Config config = {});

		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) override;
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
			std::pmr::vector<ThreadCPUEventView::EventStackEntry> find_stack;
			// The occurrences of the tree which is being matched, which are collapsed into the storage of the tree.
			// The buffer is exchanged with the occurrences vector of a recycled storage, so the walk receives a new
			// cache without allocating when the current buffer is handed to the recording task.
			std::vector<Occurrence> matched_occurrences;
		};

		enum class TaskLevel
		{
			L0,
			L1,
			L2,
		};

		// The matching stage is split into L0, L1 and L2 tasks: every one of them consumes the stored trees itself.
		// L0 and L1 re-commit eagerly while data exists, while L2 waits longer between its calls.
		virtual void AsyncQueryMatchingFunction(QueryMatchingContext& walk_context, TaskLevel level, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
		// The recording stage is one primary task and several secondary tasks as well. Every one of them accumulates
		// the occurrences into its own local statistic map and tries to merge it into the shared statistics after the
		// map carries more than local_statistic_merge_threshold entries.
		virtual void AsyncOrrcuenceFunction(std::size_t task_index, TaskLevel level, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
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
		// query replaces every nested match with the outer one, while a non-merged query writes every match into the
		// matched list directly without deduplicating them.
		static void MatchOccurrences(
			ThreadCPUEventView event_scope,
			EventQueryMapping const& query_mapping,
			QueryMatchingContext& context,
			std::vector<Occurrence>& matched_occurrences,
			Potato::TMP::FunctionRef<void()> flush_matched
		);
		// Accumulate the occurrences of one matched stack tree into the local statistics of a recording task.
		void RecordOccurrencesLocal(std::size_t task_index, OccurrenceStorage& storage);

		// Match one stored tree: the matches are collapsed, the exclude time of every occurrence is read from the tree,
		// and the occurrences are put into the storage of the recording stage, which is what lets the events of the
		// tree be dropped before the recording runs. False is returned when the tree carries no occurrence which has
		// to be recorded, and the walk context is the scratch of the walk, so it is reused for every tree.
		bool MatchEventStorage(
			ThreadCPUEvent& event_storage,
			QueryMatchingContext& walk_context,
			Potato::TMP::FunctionRef<void(OccurrenceStorage&)> emit_storage
		);
		// Take a recycled occurrence storage from the reuse queue, preferring the one whose occurrences vector
		// carries the largest capacity, so the matching walk keeps a larger cache to continue counting into.
		OccurrenceStorage TakeReusedOccurrenceStorage();
		// Push an occurrence storage to the recording queue. L0 and L1 wait with a one millisecond sleep while the
		// queue carries more than 6 * worker_thread_count storages; L2 uses the lighter CPU pause loop.
		void PushOccurrenceStorage(OccurrenceStorage&& storage, TaskLevel level);

		// Find or create the statistic of one event id in the shared statistics of its query, the caller holds the
		// statistics lock.
		EventStatistic* GetEventStatisticLocked(std::size_t query_index, EventID id);
		// Combine two statistics of the same name, which the deferred name resolution may produce when the name is carried by
		// several ids: the counts, the totals and the samples of the two are added, and the top N of the pair is kept.
		void MergeEventStatistic(EventStatistic& target, EventStatistic& source);

		// Merge the local list of one recording task into the shared statistics when the statistics lock is taken,
		// and give the empty occurrence storages back to the reuse queue. A non-blocking merge returns false when
		// another task holds the statistics lock, so the caller keeps accumulating.
		bool MergeRecordingTask(std::size_t task_index, bool blocking);
		// Resolve the event ids of the shared statistics into the name-keyed statistics which the report reads. The
		// names are complete at the end of the analysis, so this is done after all tasks stopped.
		void ResolveEventStatistics();

		// Build the values of one statistic which are built from its whole count: the top N, the median, the standard
		// deviation, the histogram and the statistics of the game frames. The statistics do not share anything, so
		// they are built by several tasks when the analysis is archived (see ArchiveStatistics).
		void BuildStatistic(EventStatistic& statistic);
		// Whether one event statistic comes before another one in the configured sort mode.
		bool IsEventStatisticBefore(
			EventStatistic const& left,
			std::u8string_view left_name,
			EventStatistic const& right,
			std::u8string_view right_name
		) const;
		// Archive every statistic with the tasks of the task context, or with this thread when it carries none, and
		// wait for the tasks which were taken.
		void ArchiveStatistics();

		// Record one occurrence of the statistic: the count, the total duration, the total exclude time, the sample
		// which the median and the standard deviation are built from, and the buffered top N.
		void RecordEventOccurrence(
			std::size_t query_index,
			ThreadID thread_id,
			ThreadSystemID system_thread_id,
			ThreadCPUEventView::EventView event_view,
			DurationSec exclude_time,
			EventStatistic& statistic
		);
		// Update the frame statistics of one occurrence which is being recorded. When the frame is not complete
		// yet the occurrence waits in the pending list for the frame query signal.
		void RecordFrameOccurrence(
			std::size_t query_index,
			EventID event_id,
			EventStatistic& statistic,
			Potato::Misc::IndexSpan<DurationSec> time_range,
			DurationSec exclude_time
		);
		// Resolve the pending frame queries against the retained frame query area.
		void ProcessPendingFrameQueries(bool final);
		// Build the statistics which are merged by the count of the occurrences inside one game frame, and find the
		// frame in which the event took the most time.
		void BuildFrameStatistic(EventStatistic& statistic);
		// Build the histogram of the duration of the single occurrence when the count of the occurrences is greater
		// than top_count.
		void BuildDurationDistribution(EventStatistic& statistic);
		// Build the histogram of the exclude time of the single occurrence when the count of the occurrences is
		// greater than top_count.
		void BuildExcludeTimeDistribution(EventStatistic& statistic);
		// Print the timing of one event: event_name is the key of the statistic in the map of its query, and is_merged
		// tells whether it merges every event of its element.
		void PrintEventStatistic(Potato::Log::LogPrinter& printer, EventStatistic const& statistic, std::u8string_view event_name, bool is_merged) const;
		// Write one statistic per row into the CSV file of Config::csv_path, ordered by the query and by the total
		// duration, the longest one first. The file is created or emptied.
		bool WriteCSV() const;
		// Write one query back into the text of the query grammar, with the conditions, so the text can be used as an
		// input query again. It is reported with the query and with every row of the CSV file.
		std::wstring FormatQueryText(std::size_t query_index) const;

		// The parse thread and the async tasks share the upstream resource through the synchronized shared_resource,
		// so the parser pool itself is synchronized as well: every allocation path is serialized.
		std::pmr::synchronized_pool_resource resource;

		// The analysis is split into tasks which run beside the thread which parses the trace (see OnCPUStackTree and
		// the two async functions below), so the memory which those tasks allocate is taken from a pool of its own
		// whose upstream is the parse pool: a statistic, its samples and the queries of the context switch events
		// are created and used by both of the threads.
		std::pmr::synchronized_pool_resource shared_resource;

		// The streamed context switch events of every thread, the pending top occurrence ranges read the recent
		// blocks and accumulate their range statistic while the trace is parsed.
		ContextSwitchEventList context_switch_event_list;
		// The ranges which still wait for the context switch blocks of their thread.
		ContextSwitchStatisList context_switch_statis_list;
		// The recorder of the game frames, the frames are grouped into the game frame statistics of the occurrences.
		// They are only collected when Config::detailed is set, because those statistics are their only reader.
		GameFrameRecoder game_frame_recoder;
		// The events manager dedups the discovered events and keeps their names.
		EventSpecManager events_manager;
		// The query system which is built from Config::queries, the ids of the events are resolved into it when they
		// are discovered, so the stack tree is never matched by a name.
		EventQueryMapping query_mapping;
		// The shared statistics manager of every query, and the mutex which guards them. The recording tasks merge their
		// local statistics into these managers under the lock, and the names are resolved into event_statistics when
		// the analysis is done, which is the map which the report reads.
		std::vector<StatisticManager> id_event_statistics;
		std::mutex statistics_mutex;
		std::vector<EventStatisticMap> event_statistics;
		// The count of the distinct event names of every query before the report limit is applied, so the report
		// can tell how many events the query counted even when only the top max_output_count of them are kept.
		std::vector<std::size_t> event_statistic_counts;
		// The name of the merged statistic of every query, empty for a query which does not merge its events. The key
		// of a merged statistic is a view of it, so the names are built once in the constructor and never changed.
		std::pmr::vector<std::pmr::u8string> merged_event_names;
		// Every stage runs one primary task and at most this many secondary tasks, so this is the largest count of
		// secondary tasks of one stage. It is also the largest count of tasks of one stage minus the primary one.
		// The largest count of worker threads and of tasks of one stage. The stage uses L0 = 1, L1 = (threads - 2) / 2
		// and L2 = threads - 2 - L1 tasks, so a stage has thread_count - 1 tasks.
		static constexpr std::size_t max_worker_thread_count = 10;
		static constexpr std::size_t max_stage_task_count = max_worker_thread_count - 1;

		// How many tasks every stage runs on, see OnTaskContext.
		std::size_t matching_task_count = 1;
		std::size_t recording_task_count = 1;
		// The count of the threads which the task context carries, used by the final parallel sort.
		std::size_t worker_thread_count = 1;

		std::atomic_bool analyze_done{ true };
		std::atomic_bool recorded_done{ true };
		// The parse thread asks the tasks to finish: they drain what they still carry, mark themselves done and stop
		// re-committing themselves, and the end of the analysis waits for both of the stages.
		std::atomic_bool stop_async{ false };

		// How many tasks of a stage still run: the stage is done when the last of them stops.
		std::atomic<std::size_t> running_matching_task_count{ 0 };
		std::atomic<std::size_t> running_recording_task_count{ 0 };
		// How many archiving tasks still run, see ArchiveStatistics.
		std::atomic<std::size_t> running_archive_task_count{ 0 };

		void RetireMatchingTask();
		void RetireRecordingTask();

		// The context which the tasks are committed to, and the nodes of the tasks: the parser keeps them, because the
		// task context only queues a node, so a node which commits itself has to outlive the call which created it.
		Potato::Task::Context* task_context = nullptr;
		std::vector<Potato::Task::Node::Ptr> async_nodes;
		std::vector<Potato::Task::Node::Ptr> archive_nodes;

		// The trees which the parse thread stored and which the matching tasks have not consumed yet, and the storages
		// which are empty and can be filled again, so a tree does not allocate its storage every time.
		std::mutex reused_mutex;
		std::vector<ThreadCPUEvent> reused_event_storage;

		std::mutex event_view_mutex;
		// The trees which the parse thread stored and which the matching tasks have not consumed yet. The queue is a
		// deque, because a matching task takes the trees from its front one by one in the order of the parse loop.
		std::deque<ThreadCPUEvent> pending_event_storage;
		// The counts are on their own cache lines because the producers and the consumers spin on them while the
		// queues are at their bounds.
		alignas(64) std::atomic<std::size_t> pending_event_count{ 0 };

		// The occurrence storages which the matching tasks produced and which the recording tasks have not taken yet,
		// and the storages which the recording tasks released so a new tree can fill them again. The queue and the
		// reuse list are shared by all recording tasks.
		std::mutex occurrence_mutex;
		std::deque<OccurrenceStorage> pending_occurrence_storage;
		std::deque<OccurrenceStorage> reused_occurrence_storage;
		alignas(64) std::atomic<std::size_t> pending_occurrence_count{ 0 };
		// The local occurrence list of every recording task, indexed by the task slot.
		std::array<RecordingTaskState, max_stage_task_count> recording_task_states;

		// The pending frame queries are retried when a game frame block completes.
		std::vector<PendingFrameQuery> pending_frame_queries;
		std::atomic_bool has_pending_frame_queries{ false };
		std::atomic_bool has_new_frame_query_blocks{ false };

		// The names of the events are written by the parse thread while the tasks read them, so they are guarded by
		// this lock. The query system guards itself (see EventQueryMapping), so it needs no lock here.
		mutable std::shared_mutex event_name_mutex;
		// The name which the event manager stored for the id, which is published here when the event is discovered.
		// The manager itself is only written by the parse thread, so a task reads the name of an event from this map
		// instead of the manager. The names point into the blocks of the manager, which never move.
		std::pmr::unordered_map<EventID, std::u8string_view> event_names;

		std::size_t top_count = 5;
		// The count of the buffered occurrences which triggers a sort and a trim: top_count plus the slack, which is
		// half of top_count capped at 200, so the sort is paid once per slack occurrences instead of once per one.
		std::size_t top_occurrence_buffer_limit = 5;
		// The count of the buckets of the histogram of the duration of the single occurrence.
		std::size_t duration_bucket_count = 5;
		// How many events of a query the report prints, see Config::max_output_count.
		std::size_t max_output_count = 10000;
		// The order of the events of a query in the report and the CSV file, see Config::sort_mode.
		SortMode sort_mode = SortMode::MaxDuration;
		// Whether the detailed statistics are collected, see Config::detailed.
		bool detailed = false;
		// The path of the CSV file which the statistics are written into instead of the text report, it is
		// described by Config::csv_path.
		std::optional<std::filesystem::path> csv_path;
	};
}
