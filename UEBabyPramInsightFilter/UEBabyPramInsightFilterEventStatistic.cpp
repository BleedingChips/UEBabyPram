module;
#include <cassert>
#include <cmath>
#include <re2/re2.h>
module UEBabyPramInsightFilterEventStatistic;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace InsightParser;

	namespace
	{
		// Whether the element merges every event which it matches into one statistic.
		bool IsMergedKind(EventQuery::ChainElement::Kind kind)
		{
			return kind == EventQuery::ChainElement::Kind::QueryAndStatisticMerged;
		}

		// The pattern of a matcher in wide characters, the report is printed in wide characters.
		std::wstring EncodePattern(re2::RE2 const& matcher)
		{
			std::wstring pattern;
			Potato::Encode::UnicodeEncoder<char, wchar_t>::EncodeTo(
				std::string_view{ matcher.pattern() },
				std::back_inserter(pattern)
			);
			return pattern;
		}

		using TopOccurrenceVector = std::pmr::vector<EventStatisticParser::TopEventOccurrence>;
		using TopExcludeOccurrenceVector = std::pmr::vector<EventStatisticParser::TopExcludeOccurrence>;

		// The order of the buffered top occurrences: the longest occurrence first, and the occurrences of the same
		// duration in the order of their time range. The durations of two occurrences are often equal, so the time range
		// is what makes the top N of an event independent of the order in which the recording tasks produced them.
		bool IsLongerTopOccurrence(EventStatisticParser::TopEventOccurrence const& left, EventStatisticParser::TopEventOccurrence const& right)
		{
			if (left.time_range.Size() != right.time_range.Size())
			{
				return left.time_range.Size() > right.time_range.Size();
			}

			if (left.time_range.Begin() != right.time_range.Begin())
			{
				return left.time_range.Begin() < right.time_range.Begin();
			}

			return left.time_range.End() < right.time_range.End();
		}

		// Sort the buffer from the longest occurrence to the shortest one, drop the occurrences beyond count and return
		// the duration of the shortest kept one, which is the duration which a later occurrence has to reach to enter
		// the buffer, or 0 when nothing is kept.
		DurationSec TrimTopOccurrences(TopOccurrenceVector& occurrences, std::size_t count)
		{
			if (occurrences.empty())
			{
				return DurationSec::zero();
			}

			std::sort(occurrences.begin(), occurrences.end(), IsLongerTopOccurrence);

			if (occurrences.size() > count)
			{
				occurrences.erase(occurrences.begin() + count, occurrences.end());
			}

			return occurrences.back().time_range.Size();
		}

		// The order of the buffered top exclude time occurrences: the highest Exclude Time first, and the occurrences
		// with the same Exclude Time in the order of their time range.
		bool IsHigherTopExcludeOccurrence(
			EventStatisticParser::TopExcludeOccurrence const& left,
			EventStatisticParser::TopExcludeOccurrence const& right
		)
		{
			if (left.exclude_time != right.exclude_time)
			{
				return left.exclude_time > right.exclude_time;
			}

			if (left.time_range.Begin() != right.time_range.Begin())
			{
				return left.time_range.Begin() < right.time_range.Begin();
			}

			return left.time_range.End() < right.time_range.End();
		}

		// Sort the buffer from the highest Exclude Time to the lowest one, drop the occurrences beyond count and
		// return the Exclude Time of the shortest kept one.
		DurationSec TrimTopExcludeOccurrences(TopExcludeOccurrenceVector& occurrences, std::size_t count)
		{
			if (occurrences.empty())
			{
				return DurationSec::zero();
			}

			std::sort(occurrences.begin(), occurrences.end(), IsHigherTopExcludeOccurrence);

			if (occurrences.size() > count)
			{
				occurrences.erase(occurrences.begin() + count, occurrences.end());
			}

			return occurrences.back().exclude_time;
		}

		// The printer which collects the lines of one statistic into a buffer, so the lines are formatted by the
		// printing tasks and written by this thread in the order of the report.
		struct StringLogPrinter : public Potato::Log::LogPrinter
		{
			explicit StringLogPrinter(std::pmr::wstring& target)
				: target(target) {}

			virtual void Print(Potato::Log::FormatedSystemTime, Potato::Log::LogLevel, std::pmr::wstring const& message) override
			{
				target.append(message);
			}

			virtual void AddLogPrinterRef() const override {}
			virtual void SubLogPrinterRef() const override {}

			std::pmr::wstring& target;
		};

	}

	EventStatisticParser::EventStatisticParser(Config in_config)
		: resource(InsightParser::DefaultPoolOptions, in_config.resource)
		, shared_resource(InsightParser::DefaultPoolOptions, &resource)
		, context_switch_event_list(ContextSwitchEventList::Config{ &shared_resource, 3, DurationSec{ 1 }, 10 })
		, game_frame_recoder(GameFrameRecoder::Config{ &shared_resource, 64, DurationSec{ 1 }, 10 })
		, events_manager(EventSpecManager::Config{ false, &resource })
		, query_mapping(EventQueryMapping::Config{ std::move(in_config.queries), &resource })
		, merged_event_names(&resource)
		, event_names(&resource)
		, top_count(in_config.top_count)
		, top_occurrence_buffer_limit(GetTopNBufferLimit(in_config.top_count))
		, duration_bucket_count(in_config.duration_bucket_count)
		, max_output_count(in_config.max_output_count)
		, sort_mode(in_config.sort_mode)
		, detailed(in_config.detailed)
		, csv_path(std::move(in_config.csv_path))
	{
		// The queries are built and checked by the creator of the config, so the parser only takes the
		// ones which are ready to be analyzed.
		auto queries = query_mapping.GetQueries();
		assert(!queries.empty());

		// Every query carries one shared id-keyed statistic map, which the recording tasks merge their local lists into,
		// and one name-keyed map which the report reads after the names are resolved.
		event_statistics.reserve(queries.size());
		id_event_statistics.reserve(queries.size());
		for (std::size_t index = 0; index < queries.size(); ++index)
		{
			event_statistics.emplace_back();
			id_event_statistics.emplace_back(&shared_resource);
		}
		event_statistic_counts.resize(queries.size(), 0);

		// The local statistics of every recording task keep one id-to-index map per query and one flat statistic
		// vector. The maps are sized once because the query count is fixed.
		for (auto& state : recording_task_states)
		{
			state.indices.resize(queries.size());
			state.statistics.reserve(local_statistic_merge_threshold + 1);
		}

		// The name of the merged statistic of a query is the key of its single statistic and the name which the report
		// prints: the regular expression of the element with the delimiters of the query grammar, or the pattern which
		// matches every name when the element carries no regular expression. The keys view these names, so they are
		// built once here and never changed.
		merged_event_names.reserve(queries.size());
		for (auto const& query : queries)
		{
			std::pmr::u8string event_name{ &resource };
			if (IsMergedKind(query.node.kind))
			{
				if (query.node.matcher)
				{
					std::string_view pattern = query.node.matcher->pattern();
					event_name.push_back(u8'\u005e');
					event_name.append(
						reinterpret_cast<char8_t const*>(pattern.data()),
						static_cast<std::size_t>(pattern.size())
					);
					event_name.push_back(u8'\u005e');
				}
				else {
					event_name.assign(u8"^.*^");
				}
			}
			merged_event_names.push_back(std::move(event_name));
		}
	}

	void EventStatisticParser::OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name)
	{
		// The thread condition of every query is resolved from the name of the thread once, the query system guards
		// the ids itself because the matching tasks read them.
		query_mapping.AddThread(thread_id, thread_system_id, thread_name);

		// The frames of the game thread are only collected in the detailed mode.
		if (detailed)
		{
			game_frame_recoder.RecordThread(thread_id, thread_system_id, thread_name);
		}
	}

	void EventStatisticParser::OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line)
	{
		// The events manager stores the name of the event and dedups it, so the query system is asked about the event
		// once. The file and the line of the spec are not read here.
		if (!events_manager.AddEvent(id, event_name, file_name, file_line))
		{
			return;
		}

		// The event is handed to the queries, and the name which the manager stored for it is published for the
		// recording task, which only reads the names of the events and never the manager itself.
		query_mapping.AddEvent(id, event_name);

		{
			std::unique_lock lock(event_name_mutex);
			event_names.try_emplace(id, events_manager.GetEventSpec(id).name_view);
		}

	}

	void EventStatisticParser::OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name)
	{
		// The event of the CPU scope logger is reported many times with the same id, so the events manager stores the
		// name once and dedups the id, and only then the query system is asked about the event. The name is already
		// UTF-8, which is what the matcher needs, so it is resolved in place without any conversion.
		if (!id)
		{
			return;
		}

		if (!events_manager.AddEvent(id, event_name, {}, 0))
		{
			return;
		}

		query_mapping.AddEvent(id, event_name);

		{
			std::unique_lock lock(event_name_mutex);
			event_names.try_emplace(id, events_manager.GetEventSpec(id).name_view);
		}

	}

	bool EventStatisticParser::IsParserRequired(ParserRequireFlag flag) const
	{
		// The names of the events come from the specs and from the metadata, the stack trees carry the timing, and the
		// context switch events carry the time which the thread spent out of the CPU.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::CPU_EVENT
			|| flag == ParserRequireFlag::CONTEXT_SWITCH;
	}

	bool EventStatisticParser::IsThreadRequired(ThreadID thread_id) const
	{
		// A query which carries no thread condition counts every thread, so a thread which no query matches carries no
		// event which has to be counted. The game thread is analyzed as well in the detailed mode, because the frames
		// which the occurrences are grouped by are its stack trees.
		bool is_thread_matched = query_mapping.IsThreadMatched(thread_id);

		return is_thread_matched
			|| (detailed && game_frame_recoder.IsGameThread(thread_id));
	}

	bool EventStatisticParser::IsThreadRequired(ThreadSystemID thread_system_id) const
	{
		// The events which are not carried by a stack tree carry the system id of the thread, so it is resolved first.
		auto thread_info = GetThreadInfo(thread_system_id);
		if (!thread_info)
		{
			return false;
		}

		return IsThreadRequired(thread_info->thread_id);
	}

	void EventStatisticParser::ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration)
	{
		// Only the threads which a query counts are streamed, the others carry no time which is read.
		auto thread_info = GetThreadInfo(thread_id);
		if (!thread_info)
		{
			return;
		}

		if (!query_mapping.IsThreadMatched(thread_info->thread_id))
		{
			return;
		}

		// The list writes completed blocks into its query area and returns a signal, which resolves the pending
		// top occurrence ranges of this thread against the new blocks.
		if (context_switch_event_list.AddContextSwitchEvent(thread_id, core_name, duration))
		{
			context_switch_statis_list.OnBlockSignal(context_switch_event_list, thread_id);
		}
	}

	void EventStatisticParser::OnCPUStackTree(ThreadCPUEvent& event)
	{
		ThreadCPUEventView event_scope = event;
		// The frames of the game thread are only collected in the detailed mode, because the game frame statistics of
		// the occurrences are their only reader.
		if (detailed)
		{
			if (game_frame_recoder.OnCPUStackTree(event_scope))
			{
				has_new_frame_query_blocks.store(true, std::memory_order_release);
			}
		}

		// The quick test of the analysis: a tree of a thread which no query counts, or in a time range which no query
		// counts, carries no occurrence, so it is left to the timeline to reuse.
		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return;
		}

		if (!query_mapping.IsThreadTimeMatched(event_scope.thread_id, *time_range))
		{
			return;
		}

		// The tree is moved into the queue instead of being copied, and the timeline is given a recycled empty tree
		// for the next tree. The matching task returns the processed tree to the reuse list.
		ThreadCPUEvent replacement;
		{
			std::lock_guard lock(reused_mutex);
			if (!reused_event_storage.empty())
			{
				replacement = std::move(reused_event_storage.back());
				reused_event_storage.pop_back();
			}
		}

		// The parse thread does not run too far ahead of the matching tasks: the pending trees are bounded to
		// 6 * matching task count, and the thread spins with a CPU pause while the queue is full. When the matching
		// tasks are gone the tree is still queued, because the end of the analysis drains the queue.
		std::size_t const max_pending_event_count = pending_queue_multiplier * matching_task_count;
		while (pending_event_count.load(std::memory_order_acquire) >= max_pending_event_count
			&& running_matching_task_count.load(std::memory_order_acquire) != 0)
		{
			CpuPause();
		}
		{
			std::lock_guard lock(event_view_mutex);
			pending_event_storage.push_back(std::move(event));
			pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
		}

		event = std::move(replacement);
	}

	void EventStatisticParser::MatchOccurrences(
		ThreadCPUEventView event_scope,
		EventQueryMapping const& query_mapping,
		QueryMatchingContext& context,
		std::vector<Occurrence>& matched_occurrences,
		Potato::TMP::FunctionRef<void()> flush_matched
	)
	{
		// The query system has already filtered the thread, the time and the P and the C condition, so every match is
		// an occurrence which the query counts. The walk reports the matches of one query together and the events of the
		// tree in postorder, which is what the candidate buffer is for:
		//
		// - A merged query replaces every nested match with the outer one, so the nested matches are dropped from the
		//   tail of the candidate buffer when the outer event is reported.
		// - A non-merged query writes every match into the matched list directly and does not deduplicate them, so a
		//   recursive call with the same event id is counted as well.
		auto& candidate_occurrences = context.candidate_occurrences;
		candidate_occurrences.clear();
		matched_occurrences.clear();

		// The stack of the query walk is the scratch storage of the context, it is sized for this tree.
		context.find_stack.resize(event_scope.max_depth + 1);

		std::size_t current_query_index = std::numeric_limits<std::size_t>::max();

		// Hand the local buffer to the recording task when it carries more than occurrence_stream_threshold
		// occurrences, so a large tree is streamed instead of being kept in one buffer until the walk ends.
		auto maybe_flush = [&]()
		{
			if (matched_occurrences.size() > occurrence_stream_threshold)
			{
				flush_matched();
			}
		};

		auto append_candidates = [&]()
		{
			matched_occurrences.insert(
				matched_occurrences.end(),
				std::make_move_iterator(candidate_occurrences.begin()),
				std::make_move_iterator(candidate_occurrences.end())
			);
			candidate_occurrences.clear();
			maybe_flush();
		};

		query_mapping.ForEachMatchedEvent(event_scope, context.find_stack, [&](EventQueryMapping::EventMatch const& match) {
			// The matches of one query are visited together, so the candidates of the previous query are complete when
			// the query changes.
			if (match.query_index != current_query_index)
			{
				append_candidates();
				current_query_index = match.query_index;
			}

			if (!match.is_merged)
			{
				matched_occurrences.push_back(Occurrence{ match.event_view, match.query_index, match.exclude_time });
				maybe_flush();
				return;
			}

			// The nested matches are the tail of the buffer, because the events are reported in postorder.
			while (!candidate_occurrences.empty())
			{
				auto const& nested = candidate_occurrences.back();
				if (!match.event_view.index_range.IsContainsOrEqual(nested.event_view.index_range))
				{
					break;
				}
				candidate_occurrences.pop_back();
			}

			candidate_occurrences.push_back(Occurrence{ match.event_view, match.query_index, match.exclude_time });
		});

		append_candidates();
	}

	bool EventStatisticParser::MatchEventStorage(
		ThreadCPUEvent& event_storage,
		QueryMatchingContext& walk_context,
		Potato::TMP::FunctionRef<void(OccurrenceStorage&)> emit_storage
	)
	{
		ThreadCPUEventView event_scope = event_storage;
		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return false;
		}

		bool has_occurrence = false;

		auto flush_occurrences = [&]()
		{
			if (walk_context.matched_occurrences.empty())
			{
				return;
			}

			// Take a recycled storage whose occurrences vector has the largest capacity, clear the processed entries
			// and exchange the vectors so the walk continues into that cache. The current occurrences stay in the
			// storage which is emitted.
			OccurrenceStorage storage = TakeReusedOccurrenceStorage();
			storage.occurrences.clear();
			storage.occurrences.swap(walk_context.matched_occurrences);

			storage.thread_id = event_scope.thread_id;
			storage.system_thread_id = event_scope.system_thread_id;
			storage.time_range = *time_range;
			has_occurrence = true;
			emit_storage(storage);
		};

		// The walk only reads the query system, which guards its ids internally.
		MatchOccurrences(
			event_scope,
			query_mapping,
			walk_context,
			walk_context.matched_occurrences,
			flush_occurrences
		);
		flush_occurrences();
		return has_occurrence;
	}

	EventStatisticParser::OccurrenceStorage EventStatisticParser::TakeReusedOccurrenceStorage()
	{
		std::lock_guard lock(occurrence_mutex);
		if (reused_occurrence_storage.empty())
		{
			return {};
		}

		// Prefer the cache which carries the largest occurrences vector, so the walk continues with the largest
		// buffer which the recording tasks returned.
		auto best = reused_occurrence_storage.begin();
		for (auto ite = std::next(best); ite != reused_occurrence_storage.end(); ++ite)
		{
			if (ite->occurrences.capacity() > best->occurrences.capacity())
			{
				best = ite;
			}
		}

		OccurrenceStorage storage = std::move(*best);
		reused_occurrence_storage.erase(best);
		return storage;
	}

	void EventStatisticParser::PushOccurrenceStorage(OccurrenceStorage&& storage, TaskLevel level)
	{
		std::size_t const max_pending_count = pending_queue_multiplier * worker_thread_count;
		for (;;)
		{
			while (pending_occurrence_count.load(std::memory_order_acquire) >= max_pending_count
				&& running_recording_task_count.load(std::memory_order_acquire) != 0)
			{
				if (level == TaskLevel::L0 || level == TaskLevel::L1)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
				}
				else {
					CpuPause();
				}
			}

			std::lock_guard lock(occurrence_mutex);
			if (pending_occurrence_storage.size() < max_pending_count
				|| running_recording_task_count.load(std::memory_order_acquire) == 0)
			{
				pending_occurrence_storage.push_back(std::move(storage));
				pending_occurrence_count.store(pending_occurrence_storage.size(), std::memory_order_release);
				return;
			}
		}
	}

	void EventStatisticParser::RecordOccurrencesLocal(std::size_t task_index, OccurrenceStorage& storage)
	{
		auto& state = recording_task_states[task_index];
		auto& statistics = state.statistics;
		for (auto const& occurrence : storage.occurrences)
		{
			auto& query_indices = state.indices[occurrence.query_index];
			auto found = query_indices.find(occurrence.event_view.event_id);
			if (found == query_indices.end())
			{
				std::size_t const index = statistics.size();
				statistics.emplace_back(&shared_resource);
				query_indices.emplace(occurrence.event_view.event_id, index);
				found = query_indices.find(occurrence.event_view.event_id);
			}

			RecordEventOccurrence(
				occurrence.query_index,
				storage.thread_id,
				storage.system_thread_id,
				occurrence.event_view,
				occurrence.exclude_time,
				statistics[found->second]
			);
		}
	}

	EventStatisticParser::EventStatistic* EventStatisticParser::GetEventStatisticLocked(std::size_t query_index, EventID id)
	{
		// The caller holds the statistics lock, so the manager and the block entries which it holds are updated
		// under it. The entries in a block do not move after the block is full, so the returned pointer stays
		// valid while the lock is held.
		return id_event_statistics[query_index].FindOrCreate(id);
	}

	bool EventStatisticParser::MergeRecordingTask(std::size_t task_index, bool blocking)
	{
		auto& state = recording_task_states[task_index];
		if (state.statistics.empty())
		{
			return false;
		}

		// Try to take the statistics lock; when another task holds it the caller keeps accumulating its local list.
		std::unique_lock lock(statistics_mutex, std::defer_lock);
		if (blocking)
		{
			lock.lock();
		}
		else if (!lock.try_lock())
		{
			return false;
		}

		for (std::size_t query_index = 0; query_index < state.indices.size(); ++query_index)
		{
			auto& local_indices = state.indices[query_index];
			if (local_indices.empty())
			{
				continue;
			}

			auto& global_statistics = id_event_statistics[query_index];
			for (auto const& [event_id, local_index] : local_indices)
			{
				EventStatistic& statistic = state.statistics[local_index];
				EventStatistic* target = global_statistics.Find(event_id);
				if (target == nullptr)
				{
					global_statistics.Insert(event_id, std::move(statistic));
				}
				else {
					MergeEventStatistic(*target, statistic);
				}
			}
			local_indices.clear();
		}
		state.statistics.clear();
		lock.unlock();

		return true;
	}

	void EventStatisticParser::MergeEventStatistic(EventStatistic& target, EventStatistic& source)
	{
		// Two statistics are only merged when the same name is carried by several ids, which the deferred name
		// resolution of the analysis produces: the counts, the totals and the samples are added, and the buffer of the
		// top N is combined and cut back to the longest occurrences.
		target.count += source.count;
		target.total_duration += source.total_duration;
		target.total_exclude_time += source.total_exclude_time;
		if (source.max_duration > target.max_duration)
		{
			target.max_duration = source.max_duration;
		}
		if (source.max_exclude_time > target.max_exclude_time)
		{
			target.max_exclude_time = source.max_exclude_time;
		}

		target.durations.insert(target.durations.end(), source.durations.begin(), source.durations.end());
		target.exclude_times.insert(target.exclude_times.end(), source.exclude_times.begin(), source.exclude_times.end());
		for (auto const& [frame_index, frame_accumulator] : source.frame_accumulators)
		{
			auto [found, inserted] = target.frame_accumulators.try_emplace(frame_index, frame_accumulator);
			if (!inserted)
			{
				found->second.count += frame_accumulator.count;
				found->second.total_duration += frame_accumulator.total_duration;
				found->second.total_exclude_time += frame_accumulator.total_exclude_time;
				found->second.frame_time_range = frame_accumulator.frame_time_range;
			}
		}

		for (auto const& occurrence : source.top_occurrences)
		{
			target.top_occurrences.push_back(occurrence);
		}

		if (target.top_occurrences.size() > top_occurrence_buffer_limit)
		{
			target.min_top_occurrence_duration = TrimTopOccurrences(target.top_occurrences, top_count);
		}

		for (auto const& occurrence : source.top_exclude_occurrences)
		{
			target.top_exclude_occurrences.push_back(occurrence);
		}

		if (target.top_exclude_occurrences.size() > top_occurrence_buffer_limit)
		{
			target.min_top_exclude_occurrence_exclude_time = TrimTopExcludeOccurrences(
				target.top_exclude_occurrences,
				top_count
			);
		}

		source.top_occurrences.clear();
		source.top_exclude_occurrences.clear();
		source.durations.clear();
		source.exclude_times.clear();
		source.frame_accumulators.clear();
	}

	void EventStatisticParser::RecordEventOccurrence(
		std::size_t query_index,
		ThreadID thread_id,
		ThreadSystemID system_thread_id,
		ThreadCPUEventView::EventView event_view,
		DurationSec exclude_time,
		EventStatistic& statistic
	)
	{
		DurationSec duration = event_view.time_range.Size();

		// Accumulate the occurrence into the statistic of its name.
		++statistic.count;
		statistic.total_duration += duration;
		statistic.total_exclude_time += exclude_time;
		if (duration > statistic.max_duration)
		{
			statistic.max_duration = duration;
		}
		if (exclude_time > statistic.max_exclude_time)
		{
			statistic.max_exclude_time = exclude_time;
		}
		if (detailed)
		{
			// The durations and the time ranges are only collected for the detailed statistics.
			statistic.durations.push_back(duration);
			statistic.exclude_times.push_back(exclude_time);
			RecordFrameOccurrence(query_index, event_view.event_id, statistic, event_view.time_range, exclude_time);
		}

		if (top_count == 0)
		{
			return;
		}

		// An occurrence which is shorter than the shortest buffered one can not be one of the longest occurrences, so
		// it is dropped without creating its listener. The shortest is 0 while the buffer has never been sorted.
		if (duration >= statistic.min_top_occurrence_duration)
		{
			// Keep the buffered top N longest occurrences, the buffer is only sorted when it is over its limit.
			auto& occurrence = statistic.top_occurrences.emplace_back();
			occurrence.time_range = event_view.time_range;
			occurrence.depth = event_view.depth;
			occurrence.exclude_time = exclude_time;
			occurrence.thread_id = thread_id;

			// The context switch statistic is resolved by the pending time range list of the parser, so the
			// occurrence does not hold the context switch blocks itself.
			occurrence.context_switch_statis = context_switch_statis_list.Add(
				context_switch_event_list,
				system_thread_id,
				event_view.time_range,
				&shared_resource
			);

			// The sort keeps the longest top_count occurrences, and the shortest of the kept ones is what the occurrences
			// which follow are compared with.
			if (statistic.top_occurrences.size() > top_occurrence_buffer_limit)
			{
				statistic.min_top_occurrence_duration = TrimTopOccurrences(statistic.top_occurrences, top_count);
			}
		}

		if (exclude_time >= statistic.min_top_exclude_occurrence_exclude_time)
		{
			// The Top Exclude Time list keeps the highest Exclude Time occurrences. It carries no context switch
			// statistic, which is what separates it from the Top Occurrence list.
			auto& occurrence = statistic.top_exclude_occurrences.emplace_back();
			occurrence.time_range = event_view.time_range;
			occurrence.depth = event_view.depth;
			occurrence.exclude_time = exclude_time;
			occurrence.thread_id = thread_id;

			if (statistic.top_exclude_occurrences.size() > top_occurrence_buffer_limit)
			{
				statistic.min_top_exclude_occurrence_exclude_time = TrimTopExcludeOccurrences(
					statistic.top_exclude_occurrences,
					top_count
				);
			}
		}
	}

	void EventStatisticParser::RecordFrameOccurrence(
		std::size_t query_index,
		EventID event_id,
		EventStatistic& statistic,
		Potato::Misc::IndexSpan<DurationSec> time_range,
		DurationSec exclude_time
	)
	{
		auto result = game_frame_recoder.QueryFrame(
			game_frame_recoder.GetGameThreadSystemID(),
			time_range.Begin(),
			0,
			false
		);
		if (result.queried)
		{
			if (result.frame)
			{
				auto [found, inserted] = statistic.frame_accumulators.try_emplace(result.frame->frame_index);
				auto& accumulator = found->second;
				accumulator.count += 1;
				accumulator.total_duration += time_range.Size();
				accumulator.total_exclude_time += exclude_time;
				accumulator.frame_time_range = result.frame->time_range;
			}
			return;
		}

		// The point has fallen before the retained frame blocks, so it can never be answered any more.
		if (result.position == GameFrameRecoder::QueryPosition::Left)
		{
			return;
		}

		if (result.position == GameFrameRecoder::QueryPosition::Right)
		{
			std::lock_guard lock(statistics_mutex);
			pending_frame_queries.push_back(PendingFrameQuery{
				time_range.Begin(),
				time_range.Size(),
				exclude_time,
				query_index,
				event_id,
				result.thread_version
			});
			has_pending_frame_queries.store(true, std::memory_order_release);
		}
	}

	void EventStatisticParser::ProcessPendingFrameQueries(bool final)
	{
		if (!has_pending_frame_queries.load(std::memory_order_acquire))
		{
			return;
		}

		std::lock_guard lock(statistics_mutex);
		if (pending_frame_queries.empty())
		{
			has_pending_frame_queries.store(false, std::memory_order_release);
			return;
		}
		if (!final && !has_new_frame_query_blocks.exchange(false, std::memory_order_acq_rel))
		{
			return;
		}

		std::vector<PendingFrameQuery> remaining;
		remaining.reserve(pending_frame_queries.size());
		for (auto& query : pending_frame_queries)
		{
			auto result = game_frame_recoder.QueryFrame(
				game_frame_recoder.GetGameThreadSystemID(),
				query.occurrence_time,
				query.thread_version,
				final
			);
			query.thread_version = result.thread_version;

			if (result.queried)
			{
				if (result.frame)
				{
					EventStatistic* statistic = GetEventStatisticLocked(query.query_index, query.event_id);
					auto [found, inserted] = statistic->frame_accumulators.try_emplace(result.frame->frame_index);
					auto& accumulator = found->second;
					accumulator.count += 1;
					accumulator.total_duration += query.duration;
					accumulator.total_exclude_time += query.exclude_time;
					accumulator.frame_time_range = result.frame->time_range;
				}
				continue;
			}

			// The point has fallen before the retained frame blocks, so it can never be answered any more.
			if (result.position == GameFrameRecoder::QueryPosition::Left)
			{
				continue;
			}

			if (!final)
			{
				remaining.push_back(query);
			}
		}

		pending_frame_queries.swap(remaining);
		has_pending_frame_queries.store(!pending_frame_queries.empty(), std::memory_order_release);
	}

	void EventStatisticParser::AllAnalyzeDone()
	{
		Parser::AllAnalyzeDone();

		// The parse thread only sets the finish marker. The matching tasks see it, drain all stored trees, and set the
		// matching-complete marker. The recording tasks wait for that marker, drain all occurrences, merge their local
		// statistics, and set the recording-complete marker. This thread waits for the recording marker before the
		// report work begins.
		stop_async = true;
		while (!analyze_done || !recorded_done)
		{
			std::this_thread::yield();
		}

		// The whole trace is analyzed, so the frame query area is complete and the pending frame queries are
		// settled before the id-keyed statistics are moved into the name-keyed map.
		game_frame_recoder.Flush();
		ProcessPendingFrameQueries(true);

		// Every recording task merged its local statistics into the shared id-keyed statistics, and the names are
		// resolved into the map which the report reads now that the whole trace is analyzed.
		ResolveEventStatistics();

		// The whole trace is analyzed, so the block which is still being written by the streamer is completed and
		// the pending top occurrence time ranges are settled with the final forced query before the statistics are built.
		context_switch_event_list.Flush();
		context_switch_statis_list.Settle(context_switch_event_list);

		// Nothing is merged by name here: every occurrence is accumulated into the statistic of the name of its event
		// while the stack trees are analyzed, so only the values which are built from the whole count are built now,
		// and the statistics do not share anything, so they are built by several tasks.
		ArchiveStatistics();
	}

	void EventStatisticParser::BuildStatistic(EventStatistic& statistic)
	{
		// The buffer is only sorted when it is over its limit, so it is cut to top_count here.
		if (statistic.top_occurrences.size() > top_count)
		{
			TrimTopOccurrences(statistic.top_occurrences, top_count);
		}
		if (statistic.top_exclude_occurrences.size() > top_count)
		{
			TrimTopExcludeOccurrences(statistic.top_exclude_occurrences, top_count);
		}

		// The durations are sorted first, so the median is the middle one for an odd count and the mean of the two
		// middle ones for an even count.
		if (detailed)
		{
			std::sort(statistic.durations.begin(), statistic.durations.end());

			std::size_t middle_index = statistic.count / 2;
			if ((statistic.count % 2) != 0)
			{
				statistic.median_duration = statistic.durations[middle_index];
			}
			else {
				statistic.median_duration = (statistic.durations[middle_index - 1] + statistic.durations[middle_index]) / 2.0;
			}

			// The standard deviation is the square root of the variance, the mean is taken from the total.
			DurationSec mean_duration = statistic.total_duration / static_cast<double>(statistic.count);
			double square_distance = 0.0;
			for (auto const& duration : statistic.durations)
			{
				double distance = (duration - mean_duration).count();
				square_distance += distance * distance;
			}
			statistic.duration_standard_deviation = DurationSec{ std::sqrt(square_distance / static_cast<double>(statistic.count)) };

			std::sort(statistic.exclude_times.begin(), statistic.exclude_times.end());
			if ((statistic.count % 2) != 0)
			{
				statistic.median_exclude_time = statistic.exclude_times[middle_index];
			}
			else {
				statistic.median_exclude_time = (statistic.exclude_times[middle_index - 1] + statistic.exclude_times[middle_index]) / 2.0;
			}

			DurationSec mean_exclude_time = statistic.total_exclude_time / static_cast<double>(statistic.count);
			double exclude_square_distance = 0.0;
			for (auto const& exclude_time : statistic.exclude_times)
			{
				double distance = (exclude_time - mean_exclude_time).count();
				exclude_square_distance += distance * distance;
			}
			statistic.exclude_time_standard_deviation = DurationSec{
				std::sqrt(exclude_square_distance / static_cast<double>(statistic.count))
			};

			// The frames are complete now, and the histogram is built from the sorted durations.
			BuildFrameStatistic(statistic);
			BuildDurationDistribution(statistic);
			BuildExcludeTimeDistribution(statistic);
		}

		// The context switch events are complete now, so an occurrence reads the time which its thread spent out of the
		// CPU from its query. A range without a context switch event is active in the whole range, so its context switch
		// time stays zero.
		for (auto& occurrence : statistic.top_occurrences)
		{
			if (occurrence.context_switch_statis && occurrence.context_switch_statis->updated)
			{
				occurrence.context_switch_time = occurrence.time_range.Size()
					- occurrence.context_switch_statis->statis.removed_context_switch_time;
			}
			else {
				occurrence.context_switch_time = DurationSec::zero();
			}
		}

		// Report the longest occurrence first, and the occurrences of the same duration in the order of their time range.
		std::sort(statistic.top_occurrences.begin(), statistic.top_occurrences.end(), IsLongerTopOccurrence);
		std::sort(statistic.top_exclude_occurrences.begin(), statistic.top_exclude_occurrences.end(), IsHigherTopExcludeOccurrence);
	}

	bool EventStatisticParser::IsEventStatisticBefore(
		EventStatistic const& left,
		std::u8string_view left_name,
		EventStatistic const& right,
		std::u8string_view right_name
	) const
	{
		auto sort_value = [this](EventStatistic const& statistic) -> double {
			switch (sort_mode)
			{
			case SortMode::MeanDuration:
				return statistic.count == 0
					? 0.0
					: statistic.total_duration.count() / static_cast<double>(statistic.count);
			case SortMode::MeanExcludeTime:
				return statistic.count == 0
					? 0.0
					: statistic.total_exclude_time.count() / static_cast<double>(statistic.count);
			case SortMode::MaxDuration:
				return statistic.max_duration.count();
			case SortMode::MaxExcludeTime:
				return statistic.max_exclude_time.count();
			}

			return 0.0;
		};

		double const left_value = sort_value(left);
		double const right_value = sort_value(right);
		if (left_value != right_value)
		{
			return left_value > right_value;
		}

		return left_name < right_name;
	}

	void EventStatisticParser::ArchiveStatistics()
	{
		// The statistics are independent of each other, so they are split into the chunks of the archiving tasks. A
		// statistic is only read here, and the tasks which build the chunks are not the tasks of the analysis, so the
		// statistics are complete before the first of them is committed.
		std::vector<EventStatistic*> statistics;
		for (auto& query_statistics : event_statistics)
		{
			statistics.reserve(statistics.size() + query_statistics.size());
			for (auto& entry : query_statistics)
			{
				statistics.push_back(&entry.second);
			}
		}

		if (statistics.empty())
		{
			return;
		}

		// Without a task context the statistics are built by this thread, which is what the tests which analyze a
		// trace without a task system do.
		std::size_t task_count = std::min<std::size_t>(recording_task_count, statistics.size());
		if (task_context == nullptr)
		{
			task_count = 1;
		}

		running_archive_task_count = task_count;
		archive_nodes.clear();
		archive_nodes.reserve(task_count);

		for (std::size_t task_index = 0; task_index < task_count; ++task_index)
		{
			std::size_t const begin = statistics.size() * task_index / task_count;
			std::size_t const end = statistics.size() * (task_index + 1) / task_count;

			auto build_chunk = [this, &statistics, begin, end]()
			{
				for (std::size_t index = begin; index < end; ++index)
				{
					BuildStatistic(*statistics[index]);
				}

				running_archive_task_count.fetch_sub(1);
			};

			if (task_context == nullptr)
			{
				build_chunk();
				continue;
			}

			auto node = task_context->CreateLambdaNodeWithSelf(
				[build_chunk](Potato::Task::Context&, Potato::Task::Node::Parameter&, Potato::Task::Node&)
				{
					build_chunk();
				}
			);

			// A task which the context does not create or does not take is built by this thread instead, so the
			// analysis never waits for a task which was never scheduled.
			if (!node || !task_context->Commit(*node))
			{
				build_chunk();
				continue;
			}

			archive_nodes.push_back(std::move(node));
		}

		// The report is built from the statistics which are archived, so the thread waits until every chunk is built.
		while (running_archive_task_count.load() != 0)
		{
			std::this_thread::yield();
		}
	}

	void EventStatisticParser::RetireMatchingTask()
	{
		analyze_done = running_matching_task_count.fetch_sub(1) == 1;
	}

	void EventStatisticParser::RetireRecordingTask()
	{
		recorded_done = running_recording_task_count.fetch_sub(1) == 1;
	}

	void EventStatisticParser::OnTaskContext(Potato::Task::Context& context)
	{
		// The analysis is a pipeline of two stages, and every task of a stage commits itself again after it drained
		// what it carries, so each of them is committed once here:
		//
		// - the matching tasks consume the trees which OnCPUStackTree stored, match them and hand the occurrences to
		//   the recording tasks;
		// - the recording tasks consume the occurrences and accumulate them into the statistics, which they share
		//
		// Every stage is split into L0, L1 and L2 tasks: L0 is fixed at one, L1 is (thread_count - 2) / 2 and L2 is
		// thread_count - 2 - L1, so a stage runs thread_count - 1 tasks. L0 re-commits without a delay, L1 after
		// 0.1ms and L2 after 10ms. The tasks run on the threads of the context: the parser creates the threads here.
		// The thread count is (GetSuggestThreadCount() - 2) clamped to [2, 10]. The parser keeps the nodes, because
		// the task context only queues them, so a node which commits itself has to outlive the call which created it.
		task_context = &context;

		std::size_t const suggest_thread_count = Potato::Task::Context::GetSuggestThreadCount();
		// The parse thread and the trace reader keep two cores, and the tasks share the rest of the machine. The
		// minimum thread count is 2 and the maximum is 10.
		std::size_t const thread_count = std::clamp<std::size_t>(
			suggest_thread_count > 2 ? suggest_thread_count - 2 : 0,
			2,
			max_worker_thread_count
		);
		std::size_t const l1_task_count = (thread_count - 2) / 2;
		std::size_t const l2_task_count = thread_count - 2 - l1_task_count;
		std::size_t const stage_task_count = 1 + l1_task_count + l2_task_count;

		// The command line creates one thread of the context before this is called, so only the others are created
		// here, and a context which refuses them keeps the tasks on the threads which it carries.
		context.CreateThreads(thread_count - 1);
		worker_thread_count = thread_count;

		matching_task_count = stage_task_count;
		recording_task_count = stage_task_count;

		analyze_done = false;
		recorded_done = false;
		stop_async = false;
		running_matching_task_count = matching_task_count;
		running_recording_task_count = recording_task_count;

		async_nodes.clear();
		async_nodes.reserve(matching_task_count + recording_task_count);
		auto level_of_task = [l1_task_count](std::size_t task_index) {
			if (task_index == 0)
			{
				return TaskLevel::L0;
			}
			return task_index <= l1_task_count ? TaskLevel::L1 : TaskLevel::L2;
		};

		for (std::size_t task_index = 0; task_index < matching_task_count; ++task_index)
		{
			TaskLevel const level = level_of_task(task_index);
			async_nodes.push_back(context.CreateLambdaNodeWithSelf(
				[this, level, walk_context = QueryMatchingContext{}](Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& node) mutable
				{
					AsyncQueryMatchingFunction(walk_context, level, context, param, node);
				}
			));
		}

		for (std::size_t task_index = 0; task_index < recording_task_count; ++task_index)
		{
			TaskLevel const level = level_of_task(task_index);
			async_nodes.push_back(context.CreateLambdaNodeWithSelf(
				[this, level, task_index](Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& node) mutable
				{
					AsyncOrrcuenceFunction(task_index, level, context, param, node);
				}
			));
		}

		// A task which the context refuses to take never runs, so it is retired at once, otherwise the end of the
		// analysis would wait for a task which was never scheduled.
		for (std::size_t task_index = 0; task_index < async_nodes.size(); ++task_index)
		{
			if (!context.Commit(*async_nodes[task_index]))
			{
				if (task_index < matching_task_count)
				{
					RetireMatchingTask();
				}
				else {
					RetireRecordingTask();
				}
			}
		}
	}

	void EventStatisticParser::AsyncQueryMatchingFunction(QueryMatchingContext& walk_context, TaskLevel level, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self)
	{
		// The trees which the parse thread stored are matched here, one at a time, until the queue is empty: the task
		// only returns to the task system when there is nothing left to match, so a burst of trees is drained by the
		// call which found it, and the tasks share the queue one tree at a time.
		for (;;)
		{
			// Do not take another tree while the occurrence queue is full: yield the matching task back to the
			// scheduler so the recording task can drain the queue, instead of holding a worker while waiting.
			if (
				!stop_async.load(std::memory_order_acquire)
				&&
				pending_occurrence_count.load(std::memory_order_acquire) >= pending_queue_multiplier * worker_thread_count
				&& running_recording_task_count.load(std::memory_order_acquire) != 0
				)
			{
				break;
			}

			ThreadCPUEvent event_storage;
			{
				// The matching task spins for a bounded time before it gives the worker back to the scheduler, so
				// a tree which the parse thread is about to publish does not wait for a full task reschedule.
				std::size_t spin_count = 0;
				while (
					pending_event_count.load(std::memory_order_acquire) == 0
					&& spin_count < 4096
					&& !stop_async.load(std::memory_order_acquire)
					)
				{
					CpuPause();
					spin_count += 1;
				}

				std::lock_guard lock(event_view_mutex);
				if (pending_event_storage.empty())
				{
					break;
				}

				if (
					level == TaskLevel::L2
					&& !stop_async.load(std::memory_order_acquire)
					)
				{
					ThreadCPUEventView event_scope = pending_event_storage.front();
					if (event_scope.view.size() > occurrence_stream_threshold * 2)
					{
						// Leave the oversized tree for L0/L1 instead of taking it away from them.
						break;
					}
				}

				event_storage = std::move(pending_event_storage.front());
				pending_event_storage.pop_front();
				pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
			}

			// The occurrences are streamed to the recording queue while the tree is matched: the emit callback applies
			// the queue backpressure and hands every chunk over. The trees which the quick test let through but
			// which carry no match emit nothing.
			MatchEventStorage(
				event_storage,
				walk_context,
				[this, level](OccurrenceStorage& occurrence_storage)
				{
					PushOccurrenceStorage(std::move(occurrence_storage), level);
				}
			);

			// The storage is empty again, so the parse thread fills it instead of allocating a new one for the tree.
			{
				std::lock_guard lock(reused_mutex);
				reused_event_storage.push_back(std::move(event_storage));
			}

		}

		// The analysis is done: what was left is consumed, and the task stops without committing itself again.
		if (stop_async)
		{
			// The finish marker may have arrived just after a backpressure yield: keep draining the stored trees
			// before the matching-complete marker is set.
			if (pending_event_count.load(std::memory_order_acquire) != 0)
			{
				param.trigger_time.reset();
				if (!context.Commit(self, param))
				{
					RetireMatchingTask();
				}
				return;
			}

			RetireMatchingTask();
			return;
		}

		// L0 re-commits without a delay, L1 after 0.1ms and L2 after 10ms. A commit which the task context refuses
		// means that the task will never be called again.
		if (level == TaskLevel::L0)
		{
			param.trigger_time.reset();
		}
		else {
			param.trigger_time = Potato::Task::TimeT::now() + std::chrono::microseconds{
				level == TaskLevel::L1 ? 100 : 10000
			};
		}

		if (!context.Commit(self, param))
		{
			RetireMatchingTask();
		}
	}

	void EventStatisticParser::AsyncOrrcuenceFunction(std::size_t task_index, TaskLevel level, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self)
	{
		// The task takes the occurrence storages from the shared queue and accumulates them into its local statistic
		// map. The local map is merged into the shared statistics once it carries more than
		// local_statistic_merge_threshold entries and the statistics lock can be taken.
		auto& state = recording_task_states[task_index];

		auto merge_if_needed = [&]()
		{
			if (state.statistics.size() > local_statistic_merge_threshold)
			{
				return MergeRecordingTask(task_index, false);
			}

			return false;
		};

		merge_if_needed();
		if (has_pending_frame_queries.load(std::memory_order_acquire))
		{
			ProcessPendingFrameQueries(false);
		}

		for (;;)
		{
			OccurrenceStorage occurrence_storage;
			{
				std::lock_guard lock(occurrence_mutex);
				if (pending_occurrence_storage.empty())
				{
					break;
				}

				occurrence_storage = std::move(pending_occurrence_storage.front());
				pending_occurrence_storage.pop_front();
				pending_occurrence_count.store(pending_occurrence_storage.size(), std::memory_order_release);
			}

			RecordOccurrencesLocal(task_index, occurrence_storage);
			{
				std::lock_guard occurrence_lock(occurrence_mutex);
				reused_occurrence_storage.push_back(std::move(occurrence_storage));
			}
			merge_if_needed();
			if (has_pending_frame_queries.load(std::memory_order_acquire))
			{
				ProcessPendingFrameQueries(false);
			}
		}

		// The queue may be empty while the local list is still over its threshold because another task held the lock
		// during the last attempt; try once more before the task waits.
		merge_if_needed();

		if (has_pending_frame_queries.load(std::memory_order_acquire))
		{
			ProcessPendingFrameQueries(false);
		}

		// The analysis is done and the matching stage is done as well, so nothing can be queued any more: the queue
		// was drained above, which are the last of its occurrences, and the remaining local list is merged before the
		// task stops.
		if (stop_async && analyze_done)
		{
			// A matching task may have pushed its last storage and set analyze_done after this task found the queue
			// empty. Drain that last storage before the recording-complete marker is set.
			if (pending_occurrence_count.load(std::memory_order_acquire) != 0)
			{
				param.trigger_time.reset();
				if (!context.Commit(self, param))
				{
					MergeRecordingTask(task_index, true);
					RetireRecordingTask();
				}
				return;
			}

			MergeRecordingTask(task_index, true);
			RetireRecordingTask();
			return;
		}

		// L0 re-commits without a delay, L1 after 0.1ms and L2 after 10ms.
		if (level == TaskLevel::L0)
		{
			param.trigger_time.reset();
		}
		else {
			param.trigger_time = Potato::Task::TimeT::now() + std::chrono::microseconds{
				level == TaskLevel::L1 ? 100 : 10000
			};
		}

		if (!context.Commit(self, param))
		{
			// The task context does not call the task again, so the local list has to be merged before the task
			// retires.
			MergeRecordingTask(task_index, true);
			RetireRecordingTask();
		}
	}

	void EventStatisticParser::ResolveEventStatistics()
	{
		// The names of the events are resolved here, when the whole trace is analyzed and the table of the names is
		// complete. The report only needs the first max_output_count names, so the id-keyed statistics are sorted
		// first and only the top entries are merged by name. The selected entries are then checked against the tail
		// so a name which is selected at the top also carries all of its ids from behind the selection boundary.
		struct ResolveEntry
		{
			std::u8string_view name;
			EventStatistic* statistic = nullptr;
		};

		for (std::size_t query_index = 0; query_index < event_statistics.size(); ++query_index)
		{
			auto& merged_statistics = event_statistics[query_index];
			auto& manager = id_event_statistics[query_index];

			// A merged element keys its single name, so every id of the query lands in the same statistic.
			bool const is_merged = IsMergedKind(query_mapping.GetQueries()[query_index].node.kind);

			std::vector<ResolveEntry> entries;
			entries.reserve(manager.indices.size());
			std::unordered_set<std::u8string_view> unique_names;
			unique_names.reserve(manager.indices.size());

			for (auto const& [event_id, statistic_index] : manager.indices)
			{
				EventStatistic& statistic = manager.At(statistic_index);
				if (statistic.count == 0)
				{
					continue;
				}

				std::u8string_view event_name;
				if (is_merged)
				{
					event_name = merged_event_names[query_index];
				}
				else {
					// An event whose spec is not discovered carries no name, so it is not counted.
					auto const name = event_names.find(event_id);
					if (name == event_names.end() || name->second.empty())
					{
						continue;
					}

					event_name = name->second;
				}

				entries.push_back(ResolveEntry{ event_name, &statistic });
				unique_names.insert(event_name);
			}

			event_statistic_counts[query_index] = unique_names.size();
			if (entries.empty())
			{
				manager.indices.clear();
				manager.blocks.clear();
				continue;
			}

			if (is_merged)
			{
				EventStatistic* target = entries.front().statistic;
				for (std::size_t index = 1; index < entries.size(); ++index)
				{
					MergeEventStatistic(*target, *entries[index].statistic);
				}
				merged_statistics.emplace(merged_event_names[query_index], std::move(*target));
				manager.indices.clear();
				manager.blocks.clear();
				continue;
			}

			auto sort_entries = [this](std::vector<ResolveEntry>& entries)
			{
				if (entries.size() <= 1)
				{
					return;
				}

				auto const compare = [this](ResolveEntry const& left, ResolveEntry const& right) {
					return IsEventStatisticBefore(*left.statistic, left.name, *right.statistic, right.name);
				};

				std::size_t const task_count = std::min<std::size_t>(
					std::max<std::size_t>(worker_thread_count, 1),
					entries.size()
				);
				if (task_count <= 1)
				{
					std::sort(entries.begin(), entries.end(), compare);
					return;
				}

				RunParallelChunks(
					task_context,
					task_count,
					entries.size(),
					[&](std::size_t begin, std::size_t end)
					{
						std::sort(entries.begin() + begin, entries.begin() + end, compare);
					}
				);

				for (std::size_t chunk = 1; chunk < task_count; ++chunk)
				{
					std::size_t const middle = entries.size() * chunk / task_count;
					std::size_t const end = entries.size() * (chunk + 1) / task_count;
					std::inplace_merge(
						entries.begin(),
						entries.begin() + middle,
						entries.begin() + end,
						compare
					);
				}
			};

			auto top_size = [this, &entries]() {
				return max_output_count == 0
					? entries.size()
					: std::min(max_output_count, entries.size());
			};

			sort_entries(entries);
			for (;;)
			{
				std::unordered_map<std::u8string_view, std::size_t> top_name_indices;
				std::size_t const current_top_size = top_size();
				top_name_indices.reserve(current_top_size);

				bool changed = false;
				for (std::size_t index = 0; index < current_top_size; ++index)
				{
					auto [found, inserted] = top_name_indices.try_emplace(entries[index].name, index);
					if (!inserted)
					{
						MergeEventStatistic(*entries[found->second].statistic, *entries[index].statistic);
						entries[index].statistic = nullptr;
						changed = true;
					}
				}

				if (changed)
				{
					entries.erase(
						std::remove_if(entries.begin(), entries.end(), [](ResolveEntry const& entry) {
							return entry.statistic == nullptr;
						}),
						entries.end()
					);
					sort_entries(entries);
					continue;
				}

				top_name_indices.clear();
				std::size_t const selected_count = top_size();
				for (std::size_t index = 0; index < selected_count; ++index)
				{
					top_name_indices.emplace(entries[index].name, index);
				}

				for (std::size_t index = selected_count; index < entries.size(); ++index)
				{
					auto found = top_name_indices.find(entries[index].name);
					if (found == top_name_indices.end())
					{
						continue;
					}

					MergeEventStatistic(*entries[found->second].statistic, *entries[index].statistic);
					entries[index].statistic = nullptr;
					changed = true;
				}

				if (changed)
				{
					entries.erase(
						std::remove_if(entries.begin(), entries.end(), [](ResolveEntry const& entry) {
							return entry.statistic == nullptr;
						}),
						entries.end()
					);
					sort_entries(entries);
					continue;
				}

				break;
			}

			std::size_t const selected_count = top_size();
			for (std::size_t index = 0; index < selected_count; ++index)
			{
				merged_statistics.emplace(entries[index].name, std::move(*entries[index].statistic));
			}
			manager.indices.clear();
			manager.blocks.clear();
		}
	}

	void EventStatisticParser::BuildFrameStatistic(EventStatistic& statistic)
	{
		if (statistic.frame_accumulators.empty())
		{
			return;
		}

		// The frames are ordered by the frame index before they are merged by the count of the occurrences which
		// they carry, so a tie of the longest frame keeps the frame which the earlier frame index carries.
		std::pmr::vector<std::pair<std::size_t, EventStatistic::FrameAccumulator const*>> frame_records(&shared_resource);
		frame_records.reserve(statistic.frame_accumulators.size());
		for (auto const& [frame_index, accumulator] : statistic.frame_accumulators)
		{
			frame_records.emplace_back(frame_index, &accumulator);
		}
		std::sort(frame_records.begin(), frame_records.end(), [](auto const& left, auto const& right) {
			return left.first < right.first;
		});

		// The frames are merged by the count of the occurrences which they carry.
		for (auto const& [frame_index, frame_record] : frame_records)
		{
			auto find = std::find_if(
				statistic.frame_count_statistics.begin(),
				statistic.frame_count_statistics.end(),
				[&](EventStatistic::FrameCountStatistic const& ite) { return ite.count == frame_record->count; }
			);

			if (find == statistic.frame_count_statistics.end())
			{
				auto& frame_count_statistic = statistic.frame_count_statistics.emplace_back();
				frame_count_statistic.count = frame_record->count;
				frame_count_statistic.frame_count = 1;
				frame_count_statistic.mean_duration = frame_record->total_duration;
				frame_count_statistic.mean_exclude_time = frame_record->total_exclude_time;
				frame_count_statistic.longest_frame_time_range = frame_record->frame_time_range;
				frame_count_statistic.longest_frame_duration = frame_record->total_duration;
				frame_count_statistic.longest_exclude_time_frame_range = frame_record->frame_time_range;
				frame_count_statistic.longest_frame_exclude_time = frame_record->total_exclude_time;
			}
			else {
				find->frame_count += 1;
				find->mean_duration += frame_record->total_duration;
				find->mean_exclude_time += frame_record->total_exclude_time;

				// Every count keeps the frame of that count in which the event took the most time.
				if (frame_record->total_duration > find->longest_frame_duration)
				{
					find->longest_frame_duration = frame_record->total_duration;
					find->longest_frame_time_range = frame_record->frame_time_range;
				}
				if (frame_record->total_exclude_time > find->longest_frame_exclude_time)
				{
					find->longest_frame_exclude_time = frame_record->total_exclude_time;
					find->longest_exclude_time_frame_range = frame_record->frame_time_range;
				}
			}
		}

		// The sum of the time of a count is averaged by the count of the frames which carry it.
		for (auto& frame_count_statistic : statistic.frame_count_statistics)
		{
			if (frame_count_statistic.frame_count > 0)
			{
				frame_count_statistic.mean_duration = frame_count_statistic.mean_duration / static_cast<double>(frame_count_statistic.frame_count);
				frame_count_statistic.mean_exclude_time = frame_count_statistic.mean_exclude_time
					/ static_cast<double>(frame_count_statistic.frame_count);
			}
		}

		std::sort(
			statistic.frame_count_statistics.begin(),
			statistic.frame_count_statistics.end(),
			[](EventStatistic::FrameCountStatistic const& left, EventStatistic::FrameCountStatistic const& right) {
				return left.count < right.count;
			}
		);
	}


	void EventStatisticParser::BuildDurationDistribution(EventStatistic& statistic)
	{
		// The histogram is only built for the events which occur more than top_count times.
		if (duration_bucket_count == 0 || statistic.count <= top_count || statistic.durations.empty())
		{
			return;
		}

		// The durations are sorted, so the range between the shortest and the longest one is split into buckets of
		// the same width.
		double min_duration = statistic.durations.front().count();
		double max_duration = statistic.durations.back().count();
		double bucket_width = (max_duration - min_duration) / static_cast<double>(duration_bucket_count);

		statistic.duration_distribution.resize(duration_bucket_count);
		for (std::size_t bucket_index = 0; bucket_index < duration_bucket_count; ++bucket_index)
		{
			auto& bucket = statistic.duration_distribution[bucket_index];
			bucket.duration_range = Potato::Misc::IndexSpan<DurationSec>{
				DurationSec{ min_duration + bucket_width * static_cast<double>(bucket_index) },
				DurationSec{ min_duration + bucket_width * static_cast<double>(bucket_index + 1) }
			};
			bucket.count = 0;
			bucket.percent = 0.0;
		}

		for (auto const& duration : statistic.durations)
		{
			// The longest duration is on the end of the last bucket, so it is counted by the last bucket.
			std::size_t bucket_index = duration_bucket_count - 1;
			if (bucket_width > 0.0)
			{
				std::size_t index = static_cast<std::size_t>((duration.count() - min_duration) / bucket_width);
				if (index < duration_bucket_count)
				{
					bucket_index = index;
				}
			}

			auto& bucket = statistic.duration_distribution[bucket_index];
			bucket.count += 1;
			bucket.percent = static_cast<double>(bucket.count) / static_cast<double>(statistic.count) * 100.0;
		}
	}

	void EventStatisticParser::BuildExcludeTimeDistribution(EventStatistic& statistic)
	{
		// The histogram is only built for the events which occur more than top_count times.
		if (duration_bucket_count == 0 || statistic.count <= top_count || statistic.exclude_times.empty())
		{
			return;
		}

		// The exclude times are sorted, so the range between the shortest and the longest one is split into buckets
		// of the same width.
		double min_exclude_time = statistic.exclude_times.front().count();
		double max_exclude_time = statistic.exclude_times.back().count();
		double bucket_width = (max_exclude_time - min_exclude_time) / static_cast<double>(duration_bucket_count);

		statistic.exclude_time_distribution.resize(duration_bucket_count);
		for (std::size_t bucket_index = 0; bucket_index < duration_bucket_count; ++bucket_index)
		{
			auto& bucket = statistic.exclude_time_distribution[bucket_index];
			bucket.duration_range = Potato::Misc::IndexSpan<DurationSec>{
				DurationSec{ min_exclude_time + bucket_width * static_cast<double>(bucket_index) },
				DurationSec{ min_exclude_time + bucket_width * static_cast<double>(bucket_index + 1) }
			};
			bucket.count = 0;
			bucket.percent = 0.0;
		}

		for (auto const& exclude_time : statistic.exclude_times)
		{
			// The longest exclude time is on the end of the last bucket, so it is counted by the last bucket.
			std::size_t bucket_index = duration_bucket_count - 1;
			if (bucket_width > 0.0)
			{
				std::size_t index = static_cast<std::size_t>((exclude_time.count() - min_exclude_time) / bucket_width);
				if (index < duration_bucket_count)
				{
					bucket_index = index;
				}
			}

			auto& bucket = statistic.exclude_time_distribution[bucket_index];
			bucket.count += 1;
			bucket.percent = static_cast<double>(bucket.count) / static_cast<double>(statistic.count) * 100.0;
		}
	}


	void EventStatisticParser::PrintEventStatistic(Potato::Log::LogPrinter& printer, EventStatistic const& statistic, std::u8string_view event_name, bool is_merged) const
	{
		using InsightFilter::OutputLog;

		// The statistic which has no occurrence carries no timing information, so it is not reported.
		if (statistic.count == 0)
		{
			return;
		}

		// The name is the key of the statistic in the map of its query; a merged statistic reports it as its regex.
		if (event_name.empty())
		{
			event_name = u8"<Unknow>";
		}

		double mean_duration = (statistic.total_duration / static_cast<double>(statistic.count)).count() * 1000.0;
		double mean_exclude_time = (statistic.total_exclude_time / static_cast<double>(statistic.count)).count() * 1000.0;

		if (is_merged)
		{
			if (detailed)
			{
				OutputLog<L"            Regex:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Median D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>, Median E:<{:.3f}ms>, Std E:<{:.3f}ms>">(
					printer,
					event_name,
					statistic.count,
					statistic.total_duration.count() * 1000.0,
					mean_duration,
					statistic.median_duration.count() * 1000.0,
					statistic.duration_standard_deviation.count() * 1000.0,
					statistic.total_exclude_time.count() * 1000.0,
					mean_exclude_time,
					statistic.median_exclude_time.count() * 1000.0,
					statistic.exclude_time_standard_deviation.count() * 1000.0
				);
			}
			else {
				OutputLog<L"            Regex:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>">(
					printer,
					event_name,
					statistic.count,
					statistic.total_duration.count() * 1000.0,
					mean_duration,
					statistic.total_exclude_time.count() * 1000.0,
					mean_exclude_time
				);
			}
		}
		else {
			if (detailed)
			{
				OutputLog<L"            Name:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Median D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>, Median E:<{:.3f}ms>, Std E:<{:.3f}ms>">(
					printer,
					event_name,
					statistic.count,
					statistic.total_duration.count() * 1000.0,
					mean_duration,
					statistic.median_duration.count() * 1000.0,
					statistic.duration_standard_deviation.count() * 1000.0,
					statistic.total_exclude_time.count() * 1000.0,
					mean_exclude_time,
					statistic.median_exclude_time.count() * 1000.0,
					statistic.exclude_time_standard_deviation.count() * 1000.0
				);
			}
			else {
				OutputLog<L"            Name:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>">(
					printer,
					event_name,
					statistic.count,
					statistic.total_duration.count() * 1000.0,
					mean_duration,
					statistic.total_exclude_time.count() * 1000.0,
					mean_exclude_time
				);
			}
		}
		if (!statistic.top_occurrences.empty())
		{
			OutputLog<L"                Top <{}> Longest Occurrence:">(printer, statistic.top_occurrences.size());

			std::size_t index = 0;
			for (auto const& occurrence : statistic.top_occurrences)
			{
				DisplayTimePoint begin_time{ occurrence.time_range.Begin() };
				DisplayTimePoint end_time{ occurrence.time_range.End() };

				// The thread name is resolved from the id, it may be missing when the thread was never discovered.
				std::string_view thread_name{ "<Unknow>" };
				if (auto thread_info = GetThreadInfo(occurrence.thread_id); thread_info && !thread_info->thread_name.empty())
				{
					thread_name = thread_info->thread_name;
				}

				OutputLog<L"                    <{:<4}> TName:<{:}>, D:<{:.3f}ms>, E:<{:.3f}ms>, CS:<{:.3f}ms>, TR: [{}, {}]">(
					printer,
					index,
					thread_name,
					occurrence.time_range.Size().count() * 1000.0,
					occurrence.exclude_time.count() * 1000.0,
					occurrence.context_switch_time.count() * 1000.0,
					begin_time,
					end_time
				);

				++index;
			}
		}

		if (!statistic.top_exclude_occurrences.empty())
		{
			OutputLog<L"                Top <{}> Highest Exclude Time:">(printer, statistic.top_exclude_occurrences.size());

			std::size_t index = 0;
			for (auto const& occurrence : statistic.top_exclude_occurrences)
			{
				DisplayTimePoint begin_time{ occurrence.time_range.Begin() };
				DisplayTimePoint end_time{ occurrence.time_range.End() };

				std::string_view thread_name{ "<Unknow>" };
				if (auto thread_info = GetThreadInfo(occurrence.thread_id); thread_info && !thread_info->thread_name.empty())
				{
					thread_name = thread_info->thread_name;
				}

				OutputLog<L"                    <{:<4}> TName:<{:}>, D:<{:.3f}ms>, E:<{:.3f}ms>, TR: [{}, {}]">(
					printer,
					index,
					thread_name,
					occurrence.time_range.Size().count() * 1000.0,
					occurrence.exclude_time.count() * 1000.0,
					begin_time,
					end_time
				);

				++index;
			}
		}

		// The statistics which are merged by the count of the occurrences inside one game frame.
		if (detailed && !statistic.frame_count_statistics.empty())
		{
			OutputLog<L"                GameFrame Statistics:">(printer);

			for (auto const& frame_count_statistic : statistic.frame_count_statistics)
			{
				OutputLog<L"                    <{} Time(s) In One Frame>: Frames <{}>, Mean Total D:<{:.3f}ms>, Longest TR:<[{}, {}]>, Longest D:<{:.3f}ms>, Mean Total E:<{:.3f}ms>, Longest ETR:<[{}, {}]>, Longest E:<{:.3f}ms>">(
					printer,
					frame_count_statistic.count,
					frame_count_statistic.frame_count,
					frame_count_statistic.mean_duration.count() * 1000.0,
					DisplayTimePoint{ frame_count_statistic.longest_frame_time_range.Begin() },
					DisplayTimePoint{ frame_count_statistic.longest_frame_time_range.End() },
					frame_count_statistic.longest_frame_duration.count() * 1000.0,
					frame_count_statistic.mean_exclude_time.count() * 1000.0,
					DisplayTimePoint{ frame_count_statistic.longest_exclude_time_frame_range.Begin() },
					DisplayTimePoint{ frame_count_statistic.longest_exclude_time_frame_range.End() },
					frame_count_statistic.longest_frame_exclude_time.count() * 1000.0
				);
			}
		}

		// The histogram of the duration of the single occurrence.
		if (detailed && !statistic.duration_distribution.empty())
		{
			OutputLog<L"                Duration Distribution <{}> Bucket(s):">(printer, statistic.duration_distribution.size());

			for (auto const& bucket : statistic.duration_distribution)
			{
				OutputLog<L"                    <[{:.3f}ms, {:.3f}ms]>, Count:<{}>, Percent:<{:.2f}%>">(
					printer,
					bucket.duration_range.Begin().count() * 1000.0,
					bucket.duration_range.End().count() * 1000.0,
					bucket.count,
					bucket.percent
				);
			}
		}

		// The histogram of the exclude time of the single occurrence.
		if (detailed && !statistic.exclude_time_distribution.empty())
		{
			OutputLog<L"                ExcludeTime Distribution <{}> Bucket(s):">(printer, statistic.exclude_time_distribution.size());

			for (auto const& bucket : statistic.exclude_time_distribution)
			{
				OutputLog<L"                    <[{:.3f}ms, {:.3f}ms]>, Count:<{}>, Percent:<{:.2f}%>">(
					printer,
					bucket.duration_range.Begin().count() * 1000.0,
					bucket.duration_range.End().count() * 1000.0,
					bucket.count,
					bucket.percent
				);
			}
		}
	}

	std::wstring EventStatisticParser::FormatQueryText(std::size_t query_index) const
	{
		// The query is written back with the delimiters of the query grammar, so the text can be used as an input
		// query again: '(^Re^)' for a name, '%' for every event, '%(^Re^)' and '%%' for the merged ones.
		auto queries = query_mapping.GetQueries();
		if (query_index >= queries.size())
		{
			return {};
		}

		auto const& query = queries[query_index];

		std::wstring text;

		auto append_element = [&text](EventQueryMapping::ChainNode const& node)
		{
			bool is_merged = IsMergedKind(node.kind);
			if (!node.matcher)
			{
				// The element matches every event and carries no regular expression.
				text += is_merged ? L"%%" : L"%";
				return;
			}

			if (is_merged)
			{
				// The merged element is written with the '%' in front of the parenthesized regular expression.
				text += L"%";
			}

			text += L"(^";
			text += EncodePattern(*node.matcher);
			text += L"^)";
		};

		auto append_chain = [&text, &append_element](std::pmr::vector<EventQueryMapping::ChainNode> const& nodes)
		{
			for (std::size_t node_index = 0; node_index < nodes.size(); ++node_index)
			{
				if (node_index != 0)
				{
					text += L" -> ";
				}
				append_element(nodes[node_index]);
			}
		};

		append_element(query.node);

		// The conditions may be written in any order, the order below is the one which the report uses.
		if (!query.time_ranges.empty())
		{
			text += L" & Time=";
			for (auto const& slice : query.time_ranges)
			{
				bool is_contained = slice.kind == EventQuery::TimeRangeKind::Contained;
				if (is_contained)
				{
					text += std::format(
						L"[{}, {}]",
						DisplayTimePoint{ slice.range.Begin() },
						DisplayTimePoint{ slice.range.End() }
					);
				}
				else {
					text += std::format(
						L"({}, {})",
						DisplayTimePoint{ slice.range.Begin() },
						DisplayTimePoint{ slice.range.End() }
					);
				}
			}
		}

		if (query.thread_matcher)
		{
			text += L" & Thread=(^";
			text += EncodePattern(*query.thread_matcher);
			text += L"^)";
		}

		if (!query.parent_nodes.empty())
		{
			text += L" & P:";
			append_chain(query.parent_nodes);
		}

		if (!query.child_nodes.empty())
		{
			text += L" & C:";
			append_chain(query.child_nodes);
		}

		return text;
	}

	bool EventStatisticParser::WriteCSV() const
	{
		assert(csv_path.has_value());

		// The file is created or emptied, so it always carries the result of one analysis.
		Potato::Document::DocumentWriter writer{
			*csv_path,
			Potato::Document::DocumentWriter::OpenMode::CREATE_OR_EMPTY
		};

		if (!writer)
		{
			Potato::Log::Log<L"Cannot open the CSV file <{}>">(csv_path->generic_wstring());
			return false;
		}

		std::u8string content;
		CSVRowWriter row{ content };

		// The header names every column.
		row.Text(u8"QueryIndex");
		row.Text(u8"Event");
		row.Text(u8"Kind");
		row.Text(u8"OccurrenceCount");
		row.Text(u8"TotalD_ms");
		row.Text(u8"MeanD_ms");
		if (detailed)
		{
			row.Text(u8"MedianD_ms");
			row.Text(u8"StdD_ms");
		}
		row.Text(u8"TotalE_ms");
		row.Text(u8"MeanE_ms");
		if (detailed)
		{
			row.Text(u8"MedianE_ms");
			row.Text(u8"StdE_ms");
		}
		row.Text(u8"Query");
		row.EndLine();

		auto queries = query_mapping.GetQueries();
		for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
		{
			// The query text is written with every row of it, so a row stays meaningful when the rows are mixed.
			std::wstring query_text = FormatQueryText(query_index);
			std::u8string encoded_query_text;
			Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(query_text, std::back_inserter(encoded_query_text));

			// The statistics of the query which carry an occurrence, the longest one is written first.
			std::vector<std::pair<std::u8string_view, EventStatistic const*>> statistics;
			for (auto const& entry : event_statistics[query_index])
			{
				if (entry.second.count != 0)
				{
					statistics.emplace_back(entry.first, &entry.second);
				}
			}

			// The rows are ordered by the configured sort mode, and the count of the reported events is limited by
			// max_output_count.
			std::sort(statistics.begin(), statistics.end(), [this](auto const& left, auto const& right) {
				return IsEventStatisticBefore(*left.second, left.first, *right.second, right.first);
			});

			if (max_output_count != 0 && statistics.size() > max_output_count)
			{
				statistics.resize(max_output_count);
			}

			bool is_merged = IsMergedKind(queries[query_index].node.kind);
			for (auto const& [statistic_name, statistic] : statistics)
			{
				// A merged statistic reports the regular expression of its element, and the row tells the kind.
				std::u8string_view event_name = statistic_name.empty()
					? std::u8string_view{ u8"<Unknow>" }
					: statistic_name;

				row.Integer(query_index);
				row.Text(event_name);
				row.Text(is_merged ? u8"Regex" : u8"Name");
				row.Integer(statistic->count);
				row.Milliseconds(statistic->total_duration);
				row.Milliseconds(statistic->total_duration / static_cast<double>(statistic->count));
				if (detailed)
				{
					row.Milliseconds(statistic->median_duration);
					row.Milliseconds(statistic->duration_standard_deviation);
				}
				row.Milliseconds(statistic->total_exclude_time);
				row.Milliseconds(statistic->total_exclude_time / static_cast<double>(statistic->count));
				if (detailed)
				{
					row.Milliseconds(statistic->median_exclude_time);
					row.Milliseconds(statistic->exclude_time_standard_deviation);
				}
				row.Text(encoded_query_text);
				row.EndLine();
			}
		}

		writer.Write(std::span<std::byte const>{
			reinterpret_cast<std::byte const*>(content.data()),
			content.size()
		});

		return true;
	}

	bool EventStatisticParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		using InsightFilter::OutputLog;

		// The CSV file carries one statistic per row, which is easier to consume than the nested report.
		if (csv_path)
		{
			return WriteCSV();
		}

		OutputLog<L"EventStatisticParser Output:">(printer);

		// A trace which carries no context switch event carries no such time, the report tells it instead of printing
		// the CS column as if the thread was always on the CPU.
		if (!context_switch_event_list.HasContextSwitchEvent())
		{
			OutputNoContextSwitchEventNote(printer);
		}

		OutputLog<L"    (D: Duration; E: Exclude; CS: Context Switch; TR: Time Range; TName: Thread Name)">(
			printer
		);

		auto queries = query_mapping.GetQueries();
		for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
		{
			// The query is printed with the delimiters of the grammar, so it can be used as an input query again.
			std::wstring header = std::format(L"    Query <{}>:", query_index);
			header += L' ';
			header += FormatQueryText(query_index);

			OutputLog<L"{}">(printer, header);

			// The values of the map of the query, keyed by the name of the event.
			auto const& statistics = event_statistics[query_index];

			std::vector<std::pair<std::u8string_view, EventStatistic const*>> entries;
			entries.reserve(statistics.size());
			for (auto const& entry : statistics)
			{
				if (entry.second.count != 0)
				{
					entries.emplace_back(entry.first, &entry.second);
				}
			}

			if (entries.empty())
			{
				continue;
			}

			// The report header tells the count of the distinct event names which the query counted, which is
			// larger than the selected top max_output_count entries when the report is limited.
			std::size_t const counted_event_count = event_statistic_counts[query_index];

			// The events are printed in the configured sort mode, and the count of the reported events is limited by
			// max_output_count.
			std::sort(entries.begin(), entries.end(), [this](auto const& left, auto const& right) {
				return IsEventStatisticBefore(*left.second, left.first, *right.second, right.first);
			});

			if (max_output_count != 0 && entries.size() > max_output_count)
			{
				entries.resize(max_output_count);
			}

			OutputLog<L"        <{}> Event(s):">(printer, counted_event_count);

			bool is_merged = IsMergedKind(queries[query_index].node.kind);

			// The lines of the events are formatted by several tasks, and this thread writes them in the order of
			// the report, so the output stays ordered while the formatting runs in parallel.
			std::pmr::memory_resource* buffer_resource = printer.GetSynchronizedPoolResource();
			std::vector<std::pmr::wstring> buffers;
			buffers.reserve(entries.size());
			for (std::size_t index = 0; index < entries.size(); ++index)
			{
				buffers.emplace_back(buffer_resource);
			}

			std::size_t const task_count = std::max<std::size_t>(recording_task_count, 1);
			RunParallelChunks(
				task_context,
				task_count,
				entries.size(),
				[&](std::size_t begin, std::size_t end)
				{
					for (std::size_t index = begin; index < end; ++index)
					{
						StringLogPrinter line_printer{ buffers[index] };
						PrintEventStatistic(
							line_printer,
							*entries[index].second,
							entries[index].first,
							is_merged
						);
					}
				}
			);

			for (auto const& buffer : buffers)
			{
				if (!buffer.empty())
				{
					printer.Print(Potato::Log::FormatedSystemTime{}, Potato::Log::LogLevel::Log, buffer);
				}
			}
		}

		return true;
	}
}
