module;
#include <cassert>
#include <cmath>
#include <re2/re2.h>
module UEBabyPramInsightFilterEventStatistic;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserDefaultThreadTimeLine;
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

		// The text of one fixed histogram boundary: milliseconds below one second, seconds from one second up, with
		// the trailing zeros of the fixed three decimals removed (0ms, 0.01ms, 200ms, 2s).
		std::wstring FormatDistributionBoundary(double milliseconds)
		{
			if (milliseconds == 0.0)
			{
				return L"0ms";
			}
			if (!std::isfinite(milliseconds))
			{
				return L"+inf";
			}

			double value = milliseconds;
			std::wstring unit = L"ms";
			if (milliseconds >= 1000.0)
			{
				value = milliseconds / 1000.0;
				unit = L"s";
			}

			std::wstring text = std::format(L"{:.3f}", value);
			while (!text.empty() && text.back() == L'0')
			{
				text.pop_back();
			}
			if (!text.empty() && text.back() == L'.')
			{
				text.pop_back();
			}
			text += unit;
			return text;
		}

		// Sort the items in parallel chunks and merge the sorted chunks in parallel levels. The merge tree keeps
		// the compare order stable while every level only touches disjoint ranges of the item vector.
		template<typename T, typename CompareT>
		void SortParallelChunks(
			std::vector<T>& items,
			Potato::Task::Context* context,
			std::size_t task_count,
			CompareT compare
		)
		{
			std::size_t const item_count = items.size();
			if (item_count <= 1)
			{
				return;
			}

			task_count = std::clamp<std::size_t>(std::min(task_count, item_count), 1, item_count);
			if (task_count <= 1)
			{
				std::sort(items.begin(), items.end(), compare);
				return;
			}

			RunParallelChunks(
				context,
				task_count,
				item_count,
				[&](std::size_t begin, std::size_t end)
				{
					std::sort(items.begin() + begin, items.begin() + end, compare);
				}
			);

			for (std::size_t span = 1; span < task_count; span *= 2)
			{
				std::size_t const group_count = (task_count + 2 * span - 1) / (2 * span);
				RunParallelChunks(
					context,
					group_count,
					group_count,
					[&](std::size_t group_begin, std::size_t group_end)
					{
						for (std::size_t group = group_begin; group < group_end; ++group)
						{
							std::size_t const first_chunk = group * 2 * span;
							std::size_t const middle_chunk = std::min(first_chunk + span, task_count);
							std::size_t const last_chunk = std::min(first_chunk + 2 * span, task_count);
							if (middle_chunk >= last_chunk)
							{
								continue;
							}

							std::size_t const begin = item_count * first_chunk / task_count;
							std::size_t const middle = item_count * middle_chunk / task_count;
							std::size_t const end = item_count * last_chunk / task_count;
							std::inplace_merge(
								items.begin() + begin,
								items.begin() + middle,
								items.begin() + end,
								compare
							);
						}
					}
				);
			}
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
		, events_manager(EventSpecManager::Config{ false, &resource })
		, query_mapping(EventQueryMapping::Config{ std::move(in_config.queries), &resource })
		, merged_event_names(&resource)
		, event_names(&resource)
		, top_count(in_config.top_count)
		, top_occurrence_buffer_limit(GetTopNBufferLimit(in_config.top_count))
		, max_output_count(in_config.max_output_count)
		, sort_mode(in_config.sort_mode)
		, csv_path(std::move(in_config.csv_path))
	{
		// The queries are built and checked by the creator of the config, so the parser only takes the
		// ones which are ready to be analyzed.
		auto queries = query_mapping.GetQueries();
		assert(!queries.empty());

		// Every query carries one shared id-keyed statistic map, which the recording tasks merge their local lists into,
		// and one name-keyed map which the report reads after the names are resolved.
		id_event_statistics.reserve(queries.size());
		for (std::size_t index = 0; index < queries.size(); ++index)
		{
			event_statistics.emplace_back();
			id_event_statistics.emplace_back(&shared_resource);
		}
		event_statistic_counts.resize(queries.size(), 0);

		// The local statistics of every recording task keep one EventID -> statistic map per query, without locks.
		// The maps are sized once because the query count is fixed.
		for (auto& state : recording_task_states)
		{
			state.statistics.resize(queries.size());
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
		thread_manager.AddThread(thread_id, thread_system_id, thread_name);
		// The thread condition of every query is resolved from the name of the thread once, the query system guards
		// the ids itself because the matching tasks read them.
		query_mapping.AddThread(thread_id, thread_system_id, thread_name);
	}

	std::unique_ptr<ThreadTimeLineInterface> EventStatisticParser::CreateThreadTimeLine(ThreadID thread_id)
	{
		return std::make_unique<DefaultThreadTimeLine>(thread_id, *this);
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
		// The names of the events come from the specs and from the metadata, and the stack trees carry the timing.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::CPU_EVENT;
	}

	bool EventStatisticParser::IsThreadRequired(ThreadID thread_id) const
	{
		// A query which carries no thread condition counts every thread, so a thread which no query matches carries no
		// event which has to be counted.
		return query_mapping.IsThreadMatched(thread_id);
	}

	bool EventStatisticParser::IsThreadRequired(ThreadSystemID thread_system_id) const
	{
		// The events which are not carried by a stack tree carry the system id of the thread, so it is resolved first.
		auto thread_info = thread_manager.GetThreadInfo(thread_system_id);
		if (!thread_info)
		{
			return false;
		}

		return IsThreadRequired(thread_info->thread_id);
	}

	void EventStatisticParser::OnCPUStackTree(ThreadCPUEvent& event)
	{
		ThreadCPUEventView event_scope = event;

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
		// 10 * matching task count, and the thread spins with a CPU pause while the queue is full. When the matching
		// tasks are gone the tree is still queued, because the end of the analysis drains the queue.
		std::size_t const max_pending_event_count = pending_event_queue_multiplier * matching_task_count;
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

	void EventStatisticParser::PushOccurrenceStorage(OccurrenceStorage&& storage)
	{
		std::size_t const max_pending_count = pending_occurrence_queue_multiplier * worker_thread_count;
		for (;;)
		{
			while (pending_occurrence_count.load(std::memory_order_acquire) >= max_pending_count
				&& running_recording_task_count.load(std::memory_order_acquire) != 0)
			{
				std::this_thread::yield();
			}

			std::lock_guard lock(occurrence_mutex);
			if (pending_occurrence_storage.size() < max_pending_count
				|| running_recording_task_count.load(std::memory_order_acquire) == 0)
			{
				// The matched storage is placed at the head of the queue, so the recording tasks take the newest
				// result first.
				pending_occurrence_storage.push_front(std::move(storage));
				pending_occurrence_count.store(pending_occurrence_storage.size(), std::memory_order_release);
				return;
			}
		}
	}

	bool EventStatisticParser::RecordOccurrencesLocal(std::size_t task_index, OccurrenceStorage& storage)
	{
		auto& state = recording_task_states[task_index];
		bool has_new_entry = false;
		for (auto const& occurrence : storage.occurrences)
		{
			auto& local_statistics = state.statistics[occurrence.query_index];
			auto [found, inserted] = local_statistics.try_emplace(
				occurrence.event_view.event_id,
				&shared_resource
			);
			if (inserted)
			{
				state.local_entry_count += 1;
				has_new_entry = true;
			}

			RecordEventOccurrence(
				storage.thread_id,
				occurrence.event_view,
				occurrence.exclude_time,
				found->second
			);
		}
		return has_new_entry;
	}

	bool EventStatisticParser::MergeRecordingTask(std::size_t task_index, bool blocking)
	{
		auto& state = recording_task_states[task_index];
		if (state.local_entry_count == 0)
		{
			return false;
		}

		for (std::size_t query_index = 0; query_index < state.statistics.size(); ++query_index)
		{
			auto& local_statistics = state.statistics[query_index];
			if (local_statistics.empty())
			{
				continue;
			}

			auto& global_statistics = id_event_statistics[query_index];
			auto& merges = state.merge_pairs;
			merges.clear();
			merges.reserve(local_statistics.size());

			// The directory lock only guards the lookup and the insertion of the entries, never the merge of an
			// existing entry, so the recording tasks merge different entries concurrently.
			std::unique_lock directory_lock(statistics_directory_mutex, std::defer_lock);
			if (blocking)
			{
				directory_lock.lock();
			}
			else if (!directory_lock.try_lock())
			{
				continue;
			}

			for (auto& [event_id, statistic] : local_statistics)
			{
				LockedEventStatistic* target = global_statistics.Find(event_id);
				if (target == nullptr)
				{
					global_statistics.Insert(event_id, std::move(statistic));
				}
				else {
					merges.emplace_back(target, &statistic);
				}
			}
			directory_lock.unlock();

			for (auto const& [target, source] : merges)
			{
				std::lock_guard entry_lock(target->mutex);
				MergeEventStatistic(target->statistic, *source);
			}
			local_statistics.clear();
		}

		std::size_t remaining_count = 0;
		for (auto const& local_statistics : state.statistics)
		{
			remaining_count += local_statistics.size();
		}
		state.local_entry_count = remaining_count;
		return remaining_count == 0;
	}

	void EventStatisticParser::MergeEventStatistic(EventStatistic& target, EventStatistic& source)
	{
		// Two statistics are only merged when the same name is carried by several ids, which the deferred name
		// resolution of the analysis produces: the counts and the totals are added, the running statistics and the
		// histograms are combined, and the buffer of the top N is combined and cut back to the longest occurrences.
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

		target.duration_statistics.Merge(source.duration_statistics);
		target.exclude_time_statistics.Merge(source.exclude_time_statistics);
		for (std::size_t index = 0; index < distribution_bucket_count; ++index)
		{
			target.duration_distribution[index] += source.duration_distribution[index];
			target.exclude_time_distribution[index] += source.exclude_time_distribution[index];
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
	}

	void EventStatisticParser::RecordEventOccurrence(
		ThreadID thread_id,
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
		// The running statistics and the fixed-bucket histograms keep their whole state in the statistic, so no
		// sample is stored per occurrence.
		statistic.duration_statistics.Add(duration.count());
		statistic.exclude_time_statistics.Add(exclude_time.count());
		statistic.duration_distribution[GetDistributionBucket(duration)] += 1;
		statistic.exclude_time_distribution[GetDistributionBucket(exclude_time)] += 1;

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

			// The sort keeps the longest top_count occurrences, and the shortest of the kept ones is what the occurrences
			// which follow are compared with.
			if (statistic.top_occurrences.size() > top_occurrence_buffer_limit)
			{
				statistic.min_top_occurrence_duration = TrimTopOccurrences(statistic.top_occurrences, top_count);
			}
		}

		if (exclude_time >= statistic.min_top_exclude_occurrence_exclude_time)
		{
			// The Top Exclude Time list keeps the highest Exclude Time occurrences.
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

	void EventStatisticParser::Finish()
	{
		Parser::Finish();

		// The parse thread only sets the finish marker. The matching tasks see it, drain all stored trees, and set the
		// matching-complete marker. The recording tasks wait for that marker, drain all occurrences, merge their local
		// statistics, and set the recording-complete marker. This thread waits for the recording marker before the
		// report work begins.
		stop_async = true;
		while (!analyze_done || !recorded_done)
		{
			std::this_thread::yield();
		}

		// Every recording task merged its local statistics into the shared id-keyed statistics, and the names are
		// resolved into the map which the report reads now that the whole trace is analyzed.
		ResolveEventStatistics();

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

		// The running statistics were updated per occurrence and merged across the buffers, so the standard
		// deviation needs no pass over stored samples.
		statistic.duration_standard_deviation = DurationSec{ statistic.duration_statistics.StandardDeviation() };
		statistic.exclude_time_standard_deviation = DurationSec{
			statistic.exclude_time_statistics.StandardDeviation()
		};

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
				pending_occurrence_count.load(std::memory_order_acquire) >= pending_occurrence_queue_multiplier * worker_thread_count
				&& running_recording_task_count.load(std::memory_order_acquire) != 0
				)
			{
				// The recording queue is over its limit: commit the matching task immediately instead of waiting
				// for the delayed trigger of L1/L2.
				param.trigger_time.reset();
				if (!context.Commit(self, param))
				{
					RetireMatchingTask();
				}
				return;
			}

			ThreadCPUEvent event_storage;
			{
				std::lock_guard lock(event_view_mutex);
				if (pending_event_storage.empty())
				{
					break;
				}

				if (level == TaskLevel::L2 && !stop_async.load(std::memory_order_acquire))
				{
					// Leave every oversized tree at the front for L0/L1: L2 scans past them for a new small tree,
					// and directly breaks when the queue carries no small tree any more.
					auto ite = pending_event_storage.begin();
					while (ite != pending_event_storage.end())
					{
						ThreadCPUEventView event_scope = *ite;
						if (event_scope.view.size() <= occurrence_stream_threshold * 2)
						{
							break;
						}
						++ite;
					}
					if (ite == pending_event_storage.end())
					{
						break;
					}

					event_storage = std::move(*ite);
					pending_event_storage.erase(ite);
					pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
				}
				else {
					event_storage = std::move(pending_event_storage.front());
					pending_event_storage.pop_front();
					pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
				}
			}

			// The occurrences are streamed to the recording queue while the tree is matched: the emit callback applies
			// the queue backpressure and hands every chunk over. The trees which the quick test let through but
			// which carry no match emit nothing.
			MatchEventStorage(
				event_storage,
				walk_context,
			[this](OccurrenceStorage& occurrence_storage)
				{
					PushOccurrenceStorage(std::move(occurrence_storage));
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
		// map. The local map is merged into the shared statistics only after it carries more than
		// local_statistic_merge_threshold entries, and an attempt is only made after consuming one storage which
		// inserted new local entries. A failed lock attempt keeps accumulating locally.
		auto& state = recording_task_states[task_index];

		auto try_merge_if_needed = [&](bool has_new_entry)
		{
			if (has_new_entry && state.local_entry_count > local_statistic_merge_threshold)
			{
				return MergeRecordingTask(task_index, false);
			}

			return false;
		};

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

			bool const has_new_entry = RecordOccurrencesLocal(task_index, occurrence_storage);
			{
				std::lock_guard occurrence_lock(occurrence_mutex);
				reused_occurrence_storage.push_back(std::move(occurrence_storage));
			}
			try_merge_if_needed(has_new_entry);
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
			LockedEventStatistic* locked = nullptr;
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
				LockedEventStatistic& locked = manager.At(statistic_index);
				EventStatistic& statistic = locked.statistic;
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

				entries.push_back(ResolveEntry{ event_name, &statistic, &locked });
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
				auto const compare = [this](ResolveEntry const& left, ResolveEntry const& right) {
					return IsEventStatisticBefore(*left.statistic, left.name, *right.statistic, right.name);
				};
				SortParallelChunks(entries, task_context, worker_thread_count, compare);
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

				// The tail entries which carry a name of the selected top entries are merged in parallel
				// chunks. The per-entry lock protects a target which several chunks merge concurrently.
				std::atomic_bool tail_changed{ false };
				std::size_t const tail_count = entries.size() - selected_count;
				RunParallelChunks(
					task_context,
					recording_task_count,
					tail_count,
					[&](std::size_t begin, std::size_t end)
					{
						for (std::size_t offset = begin; offset < end; ++offset)
						{
							std::size_t const index = selected_count + offset;
							auto found = top_name_indices.find(entries[index].name);
							if (found == top_name_indices.end())
							{
								continue;
							}

							LockedEventStatistic* target = entries[found->second].locked;
							EventStatistic& source = *entries[index].statistic;
							std::lock_guard entry_lock(target->mutex);
							MergeEventStatistic(target->statistic, source);
							entries[index].statistic = nullptr;
							tail_changed.store(true, std::memory_order_release);
						}
					}
				);
				changed = tail_changed.load(std::memory_order_acquire);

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
			OutputLog<L"            Regex:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>, Std E:<{:.3f}ms>">(
				printer,
				event_name,
				statistic.count,
				statistic.total_duration.count() * 1000.0,
				mean_duration,
				statistic.duration_standard_deviation.count() * 1000.0,
				statistic.total_exclude_time.count() * 1000.0,
				mean_exclude_time,
				statistic.exclude_time_standard_deviation.count() * 1000.0
			);
		}
		else {
			OutputLog<L"            Name:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>, Std E:<{:.3f}ms>">(
				printer,
				event_name,
				statistic.count,
				statistic.total_duration.count() * 1000.0,
				mean_duration,
				statistic.duration_standard_deviation.count() * 1000.0,
				statistic.total_exclude_time.count() * 1000.0,
				mean_exclude_time,
				statistic.exclude_time_standard_deviation.count() * 1000.0
			);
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
				if (auto thread_info = thread_manager.GetThreadInfo(occurrence.thread_id); thread_info && !thread_info->thread_name.empty())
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

		if (!statistic.top_exclude_occurrences.empty())
		{
			OutputLog<L"                Top <{}> Highest Exclude Time:">(printer, statistic.top_exclude_occurrences.size());

			std::size_t index = 0;
			for (auto const& occurrence : statistic.top_exclude_occurrences)
			{
				DisplayTimePoint begin_time{ occurrence.time_range.Begin() };
				DisplayTimePoint end_time{ occurrence.time_range.End() };

				std::string_view thread_name{ "<Unknow>" };
				if (auto thread_info = thread_manager.GetThreadInfo(occurrence.thread_id); thread_info && !thread_info->thread_name.empty())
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

		auto print_distribution = [&](std::wstring_view title, auto const& counts)
		{
			std::size_t non_empty_count = 0;
			for (std::size_t count : counts)
			{
				if (count != 0)
				{
					non_empty_count += 1;
				}
			}
			if (non_empty_count == 0)
			{
				return;
			}

			OutputLog<L"                {} <{}> Bucket(s):">(printer, title, non_empty_count);
			for (std::size_t index = 0; index < counts.size(); ++index)
			{
				if (counts[index] == 0)
				{
					continue;
				}

				double const lower = index == 0 ? 0.0 : distribution_bucket_upper_ms[index - 1];
				double const upper = distribution_bucket_upper_ms[index];
				double const percent = static_cast<double>(counts[index])
					/ static_cast<double>(statistic.count) * 100.0;
				std::wstring lower_text = FormatDistributionBoundary(lower);
				std::wstring upper_text = FormatDistributionBoundary(upper);
				OutputLog<L"                    <[{}, {})>, Count:<{}>, Percent:<{:.2f}%>">(
					printer,
					lower_text,
					upper_text,
					counts[index],
					percent
				);
			}
		};

		print_distribution(L"Duration Distribution", statistic.duration_distribution);
		print_distribution(L"ExcludeTime Distribution", statistic.exclude_time_distribution);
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
		row.Text(u8"StdD_ms");
		row.Text(u8"TotalE_ms");
		row.Text(u8"MeanE_ms");
		row.Text(u8"StdE_ms");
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
			auto const compare = [this](auto const& left, auto const& right) {
				return IsEventStatisticBefore(*left.second, left.first, *right.second, right.first);
			};
			SortParallelChunks(statistics, task_context, recording_task_count, compare);

			if (max_output_count != 0 && statistics.size() > max_output_count)
			{
				statistics.resize(max_output_count);
			}
			if (statistics.empty())
			{
				continue;
			}

			bool is_merged = IsMergedKind(queries[query_index].node.kind);
			std::size_t const task_count = std::min(
				statistics.size(),
				std::max<std::size_t>(recording_task_count, 1)
			);
			std::vector<std::u8string> chunk_buffers;
			chunk_buffers.reserve(task_count);
			for (std::size_t chunk = 0; chunk < task_count; ++chunk)
			{
				chunk_buffers.emplace_back();
			}

			RunParallelChunks(
				task_context,
				task_count,
				task_count,
				[&](std::size_t chunk_begin, std::size_t chunk_end)
				{
					for (std::size_t chunk = chunk_begin; chunk < chunk_end; ++chunk)
					{
						std::size_t const begin = statistics.size() * chunk / task_count;
						std::size_t const end = statistics.size() * (chunk + 1) / task_count;
						CSVRowWriter row_writer{ chunk_buffers[chunk] };
						for (std::size_t index = begin; index < end; ++index)
						{
							auto const& [statistic_name, statistic] = statistics[index];
							// A merged statistic reports the regular expression of its element, and the row tells the kind.
							std::u8string_view event_name = statistic_name.empty()
								? std::u8string_view{ u8"<Unknow>" }
								: statistic_name;

							row_writer.Integer(query_index);
							row_writer.Text(event_name);
							row_writer.Text(is_merged ? u8"Regex" : u8"Name");
							row_writer.Integer(statistic->count);
							row_writer.Milliseconds(statistic->total_duration);
							row_writer.Milliseconds(statistic->total_duration / static_cast<double>(statistic->count));
							row_writer.Milliseconds(statistic->duration_standard_deviation);
							row_writer.Milliseconds(statistic->total_exclude_time);
							row_writer.Milliseconds(statistic->total_exclude_time / static_cast<double>(statistic->count));
							row_writer.Milliseconds(statistic->exclude_time_standard_deviation);
							row_writer.Text(encoded_query_text);
							row_writer.EndLine();
						}
					}
				}
			);

			for (auto const& buffer : chunk_buffers)
			{
				content.append(buffer);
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

		OutputLog<L"    (D: Duration; E: Exclude; TR: Time Range; TName: Thread Name)">(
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
			auto const compare = [this](auto const& left, auto const& right) {
				return IsEventStatisticBefore(*left.second, left.first, *right.second, right.first);
			};
			SortParallelChunks(entries, task_context, recording_task_count, compare);

			if (max_output_count != 0 && entries.size() > max_output_count)
			{
				entries.resize(max_output_count);
			}

			OutputLog<L"        <{}> Event(s):">(printer, counted_event_count);

			bool is_merged = IsMergedKind(queries[query_index].node.kind);

			// The lines of the events are formatted by several tasks, and this thread writes them in the order of
			// the report, so the output stays ordered while each task fills one chunk buffer and this thread writes
			// the chunk buffers in order.
			std::pmr::memory_resource* buffer_resource = printer.GetSynchronizedPoolResource();
			std::size_t const task_count = std::min(
				entries.size(),
				std::max<std::size_t>(recording_task_count, 1)
			);
			std::vector<std::pmr::wstring> chunk_buffers;
			chunk_buffers.reserve(task_count);
			for (std::size_t chunk = 0; chunk < task_count; ++chunk)
			{
				chunk_buffers.emplace_back(buffer_resource);
			}

			RunParallelChunks(
				task_context,
				task_count,
				task_count,
				[&](std::size_t chunk_begin, std::size_t chunk_end)
				{
					for (std::size_t chunk = chunk_begin; chunk < chunk_end; ++chunk)
					{
						std::size_t const begin = entries.size() * chunk / task_count;
						std::size_t const end = entries.size() * (chunk + 1) / task_count;
						StringLogPrinter line_printer{ chunk_buffers[chunk] };
						for (std::size_t index = begin; index < end; ++index)
						{
							PrintEventStatistic(
								line_printer,
								*entries[index].second,
								entries[index].first,
								is_merged
							);
						}
					}
				}
			);

			for (auto const& buffer : chunk_buffers)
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
