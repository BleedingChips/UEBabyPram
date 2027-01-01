module;

#include <cmath>
#include <re2/re2.h>

module UEBabyPramInsightFilterExcludeStatistic;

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
		std::u8string ToUtf8(std::wstring_view text)
		{
			std::u8string utf8;
			Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(text, std::back_inserter(utf8));
			return utf8;
		}

		std::wstring ToWide(std::u8string_view text)
		{
			std::wstring wide;
			Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(text, std::back_inserter(wide));
			return wide;
		}

		// Every time of the row is reported in milliseconds, except the time range which stays in the m/s form of the
		// trace. At most three decimals are kept, and the trailing zeros are removed, so 5.715000 is written as 5.715.
		std::wstring FormatMilliseconds(DurationSec duration)
		{
			std::wstring text = std::format(L"{:.3f}", duration.count() * 1000.0);

			while (!text.empty() && text.back() == L'0')
			{
				text.pop_back();
			}

			if (!text.empty() && text.back() == L'.')
			{
				text.pop_back();
			}

			text += L" ms";
			return text;
		}
	}

	ExcludeStatisticParser::ExcludeStatisticParser(Config in_config)
		: resource(InsightParser::DefaultPoolOptions, in_config.resource)
		, shared_resource(InsightParser::DefaultPoolOptions, &resource)
		, query_mapping(EventQueryMapping::Config{
			std::vector<EventQuery>{ std::move(in_config.query) },
			&resource
		})
		, events_manager(EventSpecManager::Config{ false, &resource })
		, event_statistics(&resource)
		, report_order(&resource)
		, top_count(in_config.top_count)
		, top_occurrence_count(in_config.top_occurrence_count)
	{
		auto queries = query_mapping.GetQueries();
		count_all_events = !queries.empty() && queries.front().node.IsAny();

		// The statistics of a shard are allocated from the shared pool, because the task which records them runs
		// beside the parse thread.
		for (auto& statistics : shard_statistics)
		{
			statistics = std::pmr::vector<EventStatistic>(&shared_resource);
		}
	}

	void ExcludeStatisticParser::OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name)
	{
		thread_manager.AddThread(thread_id, thread_system_id, thread_name);
		query_mapping.AddThread(thread_id, thread_system_id, thread_name);
	}

	std::unique_ptr<ThreadTimeLineInterface> ExcludeStatisticParser::CreateThreadTimeLine(ThreadID thread_id)
	{
		return std::make_unique<DefaultThreadTimeLine>(thread_id, *this);
	}

	void ExcludeStatisticParser::RecordEventName(EventID id, std::u8string_view event_name)
	{
		std::unique_lock lock(event_name_mutex);
		event_names.try_emplace(id.id, std::u8string{ event_name });
	}

	void ExcludeStatisticParser::RecordEventName(EventID id, std::wstring_view event_name)
	{
		std::unique_lock lock(event_name_mutex);
		event_names.try_emplace(id.id, ToUtf8(event_name));
	}

	void ExcludeStatisticParser::OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view, std::size_t)
	{
		// The events manager dedups the event, so the query system is asked about it once and the dedup lookup of the
		// query system is skipped.
		if (!events_manager.AddEvent(id, event_name, {}, 0))
		{
			return;
		}

		EventQueryMapping::AddEventResult result = query_mapping.AddEvent(id, event_name, {}, true);

		if (result.is_matched)
		{
			RecordEventName(id, event_name);
		}
	}

	void ExcludeStatisticParser::OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name)
	{
		// The event of the CPU scope logger is reported once per scope instance, so it is deduplicated by the events
		// manager instead of by the query system, which is only asked about the event once.
		if (!events_manager.AddEvent(id, event_name, {}, 0))
		{
			return;
		}

		EventQueryMapping::AddEventResult result = query_mapping.AddEvent(id, event_name, {}, true);

		if (result.is_matched)
		{
			RecordEventName(id, event_name);
		}
	}

	void ExcludeStatisticParser::RecordOccurrence(std::size_t slot, std::size_t event_id, Potato::Misc::IndexSpan<DurationSec> time_range, DurationSec exclude_time)
	{
		// The tree is analyzed by one task, and the statistics of the slot of that task are only written by it, so
		// neither the statistics nor the index of their ids needs a lock. The statistic is keyed by the id of the
		// event, and the name of the id is resolved when the analysis is done, so the result does not depend on the
		// order in which the names are discovered and the trees are analyzed.
		auto& statistics = shard_statistics[slot];
		auto& indices = shard_indices[slot];

		auto found = indices.find(event_id);
		if (found == indices.end())
		{
			EventStatistic statistic{ &shared_resource };

			std::size_t index = statistics.size();
			indices.emplace(event_id, index);
			statistics.push_back(std::move(statistic));
			found = indices.find(event_id);
		}

		EventStatistic& statistic = statistics[found->second];
		std::size_t const new_count = statistic.count + 1;
		long double const value = exclude_time.count();
		long double const delta = value - statistic.running_exclude_mean;
		statistic.running_exclude_mean += delta / static_cast<long double>(new_count);
		statistic.running_exclude_m2 += delta * (value - statistic.running_exclude_mean);
		statistic.count = new_count;
		statistic.total_exclude_time += exclude_time;
		InsertTopExcludeOccurrence(statistic, exclude_time, time_range);

		if (new_count == 1 || exclude_time > statistic.max_exclude_time)
		{
			statistic.max_exclude_time = exclude_time;
			statistic.max_time_range = time_range;
			statistic.max_duration = time_range.Size();
		}
	}

	void ExcludeStatisticParser::InsertTopExcludeOccurrence(
		EventStatistic& statistic,
		DurationSec exclude_time,
		Potato::Misc::IndexSpan<DurationSec> time_range
	)
	{
		if (top_occurrence_count == 0)
		{
			return;
		}

		auto const is_before = [](EventStatistic::TopExcludeOccurrence const& left, EventStatistic::TopExcludeOccurrence const& right) {
			if (left.exclude_time != right.exclude_time)
			{
				return left.exclude_time > right.exclude_time;
			}
			if (left.time_range.Begin() != right.time_range.Begin())
			{
				return left.time_range.Begin() < right.time_range.Begin();
			}
			return left.time_range.End() < right.time_range.End();
		};

		EventStatistic::TopExcludeOccurrence const occurrence{ exclude_time, time_range };
		auto& occurrences = statistic.top_occurrences;
		if (occurrences.size() >= top_occurrence_count && !is_before(occurrence, occurrences.back()))
		{
			return;
		}

		auto position = std::lower_bound(occurrences.begin(), occurrences.end(), occurrence, is_before);
		occurrences.insert(position, occurrence);
		if (occurrences.size() > top_occurrence_count)
		{
			occurrences.pop_back();
		}
	}

	void ExcludeStatisticParser::OnTaskContext(Potato::Task::Context& context)
	{
		task_context = &context;
		stop_recording.store(false, std::memory_order_release);

		// The analysis of every tree runs on the tasks of the queue, which are the shards of the statistics.
		tree_queue.Start(context, [this](ThreadCPUEventView stored_scope, std::size_t slot)
		{
			AnalyzeStoredTree(stored_scope, slot);
		});

		analysis_task_count = tree_queue.GetTaskCount();
		recording_task_count = analysis_task_count;
		running_recording_task_count.store(recording_task_count, std::memory_order_release);

		recording_nodes.clear();
		recording_nodes.reserve(recording_task_count);
		for (std::size_t task_index = 0; task_index < recording_task_count; ++task_index)
		{
			bool const is_primary = task_index == 0;
			recording_nodes.push_back(context.CreateLambdaNodeWithSelf(
				[this, task_index, is_primary](Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self) mutable
				{
					AsyncRecordingFunction(task_index, is_primary, context, param, self);
				}
			));
		}

		for (auto& node : recording_nodes)
		{
			if (!node || !context.Commit(*node))
			{
				RetireRecordingTask();
			}
		}
	}

	void ExcludeStatisticParser::AnalyzeStoredTree(ThreadCPUEventView event_scope, std::size_t slot)
	{
		auto& scratch = analysis_scratches[slot];
		auto& candidate_occurrences = scratch.candidate_occurrences;
		auto& matched_occurrences = scratch.matched_occurrences;

		// The query system has already filtered the chain element, the time and the thread, so every match is an
		// occurrence which the query counts. The walk visits the events of a stack tree in postorder, so the matches
		// of a subtree are the tail of the candidate buffer when the event which contains them is reported:
		// - the merged element replaces every nested match with the outer one, so the nested matches are popped from
		//   the tail;
		// - a non-merged element counts one occurrence of an event id, so a match which carries a same-id ancestor is
		//   only kept as a candidate until the ancestor replaces it. A candidate whose same-id ancestor is not a
		//   match of the query is a real occurrence when the tree ends.
		// The parser carries one query, so the candidates are only flushed at the end of the tree.
		candidate_occurrences.clear();
		matched_occurrences.clear();

		auto append_candidates = [&]()
		{
			matched_occurrences.insert(
				matched_occurrences.end(),
				std::make_move_iterator(candidate_occurrences.begin()),
				std::make_move_iterator(candidate_occurrences.end())
			);
			candidate_occurrences.clear();
		};

		// The matches of a non-merged element are recorded in batches instead of keeping the whole tree in
		// matched_occurrences, so a tree which carries many occurrences does not raise the temporary memory peak.
		constexpr std::size_t matched_record_batch_threshold = 1024;
		auto record_matched = [&]()
		{
			if (matched_occurrences.empty())
			{
				return;
			}

			OccurrenceStorage storage = TakeReusedOccurrenceStorage();
			storage.occurrences.clear();
			storage.occurrences.reserve(matched_occurrences.size());
			for (auto const& occurrence : matched_occurrences)
			{
				storage.occurrences.push_back(ExcludeOccurrence{
					occurrence.event_view.event_id.id,
					occurrence.event_view.time_range,
					occurrence.exclude_time
				});
			}
			matched_occurrences.clear();
			PushOccurrenceStorage(std::move(storage));
		};

		// The stack of the query walk is sized for this tree and reused for the next one.
		scratch.find_stack.resize(event_scope.max_depth + 1);

		{
			// The walk only reads the query system, which guards its ids internally.
			query_mapping.ForEachMatchedEvent(event_scope, scratch.find_stack, [&](EventQueryMapping::EventMatch const& match) {
			if (count_all_events)
			{
				matched_occurrences.push_back(AnalysisScratch::MatchedOccurrence{ match.event_view, match.exclude_time });
				if (matched_occurrences.size() >= matched_record_batch_threshold)
				{
					record_matched();
				}
				return;
			}

			if (match.is_merged)
			{
				while (
					!candidate_occurrences.empty()
					&& match.event_view.index_range.IsContainsOrEqual(candidate_occurrences.back().event_view.index_range)
					)
				{
					candidate_occurrences.pop_back();
				}

				candidate_occurrences.push_back(AnalysisScratch::MatchedOccurrence{ match.event_view, match.exclude_time });
				return;
			}

			// A same-id nested match which this event contains is the recursive call which this event replaces.
			for (std::size_t index = 0; index < candidate_occurrences.size();)
			{
				auto const& nested = candidate_occurrences[index];
				if (
					nested.event_view.event_id == match.event_view.event_id
					&& match.event_view.index_range.IsContainsOrEqual(nested.event_view.index_range)
					)
				{
					candidate_occurrences.erase(candidate_occurrences.begin() + index);
					continue;
				}

				++index;
			}

			// A same-id ancestor makes this match the recursive call of the ancestor, which replaces it when it is
			// reported. A match without such an ancestor is an occurrence now, it is never compared again.
			bool has_same_id_ancestor = false;
			for (auto const& ancestor : match.find_stack)
			{
				if (ancestor.event_id == match.event_view.event_id)
				{
					has_same_id_ancestor = true;
					break;
				}
			}

			if (has_same_id_ancestor)
			{
				candidate_occurrences.push_back(AnalysisScratch::MatchedOccurrence{ match.event_view, match.exclude_time });
			}
			else {
				matched_occurrences.push_back(AnalysisScratch::MatchedOccurrence{ match.event_view, match.exclude_time });
				if (matched_occurrences.size() >= matched_record_batch_threshold)
				{
					record_matched();
				}
			}
			});
		}

		append_candidates();

		// Every occurrence is recorded by the id of its event: the name of the id is resolved when the analysis is
		// done, so the result does not depend on the order in which the names are discovered.
		record_matched();
	}

	ExcludeStatisticParser::OccurrenceStorage ExcludeStatisticParser::TakeReusedOccurrenceStorage()
	{
		std::lock_guard lock(occurrence_mutex);
		if (reused_occurrence_storage.empty())
		{
			return {};
		}

		OccurrenceStorage storage = std::move(reused_occurrence_storage.back());
		reused_occurrence_storage.pop_back();
		return storage;
	}

	void ExcludeStatisticParser::PushOccurrenceStorage(OccurrenceStorage&& storage)
	{
		std::size_t const max_pending_count = 6 * recording_task_count;
		for (;;)
		{
			while (
				pending_occurrence_count.load(std::memory_order_acquire) >= max_pending_count
				&& running_recording_task_count.load(std::memory_order_acquire) != 0
				)
			{
				CpuPause();
			}

			std::lock_guard lock(occurrence_mutex);
			if (
				pending_occurrence_storage.size() < max_pending_count
				|| running_recording_task_count.load(std::memory_order_acquire) == 0
				)
			{
				pending_occurrence_storage.push_back(std::move(storage));
				pending_occurrence_count.store(pending_occurrence_storage.size(), std::memory_order_release);
				return;
			}
		}
	}

	void ExcludeStatisticParser::AsyncRecordingFunction(
		std::size_t task_index,
		bool is_primary,
		Potato::Task::Context& context,
		Potato::Task::Node::Parameter& param,
		Potato::Task::Node& self
	)
	{
		bool has_recorded = false;
		for (;;)
		{
			OccurrenceStorage storage;
			{
				std::lock_guard lock(occurrence_mutex);
				if (pending_occurrence_storage.empty())
				{
					break;
				}

				storage = std::move(pending_occurrence_storage.front());
				pending_occurrence_storage.pop_front();
				pending_occurrence_count.store(pending_occurrence_storage.size(), std::memory_order_release);
			}

			for (auto const& occurrence : storage.occurrences)
			{
				RecordOccurrence(
					task_index,
					occurrence.event_id,
					occurrence.time_range,
					occurrence.exclude_time
				);
			}

			{
				std::lock_guard lock(occurrence_mutex);
				reused_occurrence_storage.push_back(std::move(storage));
			}
			has_recorded = true;
		}

		if (stop_recording.load(std::memory_order_acquire))
		{
			RetireRecordingTask();
			return;
		}

		if (is_primary && has_recorded)
		{
			param.trigger_time.reset();
		}
		else {
			param.trigger_time = Potato::Task::TimeT::now() + std::chrono::microseconds{
				is_primary ? 1 : 10
			};
		}

		if (!context.Commit(self, param))
		{
			RetireRecordingTask();
		}
	}

	void ExcludeStatisticParser::RetireRecordingTask()
	{
		running_recording_task_count.fetch_sub(1);
	}

	void ExcludeStatisticParser::OnCPUStackTree(ThreadCPUEvent& event)
	{
		// The parse thread only tests the thread and the time of the query, then moves the tree into the queue, so a
		// tree which no query can count costs nothing more than the test.
		ThreadCPUEventView event_scope = event;
		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return;
		}

		if (!query_mapping.IsThreadTimeMatched(event_scope.thread_id, *time_range))
		{
			return;
		}

		tree_queue.Push(event);
	}

	bool ExcludeStatisticParser::IsParserRequired(ParserRequireFlag flag) const
	{
		// The event spec carries the names, the metadata carries the spec of the CPU scope logger, and the CPU event
		// carries the stack tree which carries the timing of every occurrence.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::CPU_EVENT;
	}

	bool ExcludeStatisticParser::IsThreadRequired(ThreadID thread_id) const
	{
		return query_mapping.IsThreadMatched(thread_id);
	}

	bool ExcludeStatisticParser::IsThreadRequired(ThreadSystemID thread_system_id) const
	{
		auto thread_info = thread_manager.GetThreadInfo(thread_system_id);
		if (!thread_info)
		{
			return false;
		}

		return IsThreadRequired(thread_info->thread_id);
	}

	void ExcludeStatisticParser::BuildStatistic(EventStatistic& statistic)
	{
		if (statistic.count == 0)
		{
			return;
		}

		statistic.mean_exclude_time = DurationSec{
			statistic.total_exclude_time.count() / static_cast<double>(statistic.count)
		};

		statistic.standard_deviation = DurationSec{
			std::sqrt(static_cast<double>(statistic.running_exclude_m2 / static_cast<long double>(statistic.count)))
		};
	}

	void ExcludeStatisticParser::Finish()
	{
		// The tasks of the analysis drain the trees which are still queued and stop, and this thread waits for them.
		tree_queue.StopAndWait();
		stop_recording.store(true, std::memory_order_release);
		while (running_recording_task_count.load(std::memory_order_acquire) != 0)
		{
			std::this_thread::yield();
		}

		// A task which the context stopped before it drained the occurrence queue leaves its storages here; record
		// them on this thread so no occurrence is lost.
		for (;;)
		{
			OccurrenceStorage storage;
			{
				std::lock_guard lock(occurrence_mutex);
				if (pending_occurrence_storage.empty())
				{
					break;
				}
				storage = std::move(pending_occurrence_storage.front());
				pending_occurrence_storage.pop_front();
				pending_occurrence_count.store(pending_occurrence_storage.size(), std::memory_order_release);
			}

			for (auto const& occurrence : storage.occurrences)
			{
				RecordOccurrence(0, occurrence.event_id, occurrence.time_range, occurrence.exclude_time);
			}
		}

		// The names of the events are resolved here, when the whole trace is analyzed and the table of the names is
		// complete, so the result does not depend on the order in which the names were discovered. The statistics of
		// the ids are merged by name: the same name may be carried by several ids, and the trees of a name may be
		// analyzed by several tasks, so the counts and the statistics of the name are combined here. The report is ordered
		// by the highest Exclude Time and by the name, so its order does not depend on the task which recorded it.
		std::unordered_map<std::u8string, std::size_t> merged_indices;
		for (std::size_t slot = 0; slot < recording_task_count; ++slot)
		{
			for (auto const& [event_id, statistic_index] : shard_indices[slot])
			{
				// An event whose spec is not discovered carries no name, so it is not counted.
				auto const name = event_names.find(event_id);
				if (name == event_names.end())
				{
					continue;
				}

				EventStatistic& statistic = shard_statistics[slot][statistic_index];
				statistic.name.assign(name->second.begin(), name->second.end());

				std::u8string name_copy{ statistic.name };
				auto found = merged_indices.find(name_copy);
				if (found == merged_indices.end())
				{
					merged_indices.emplace(std::move(name_copy), event_statistics.size());
					event_statistics.push_back(std::move(statistic));
					continue;
				}

				EventStatistic& merged = event_statistics[found->second];
				if (statistic.count != 0)
				{
					if (merged.count == 0)
					{
						merged.running_exclude_mean = statistic.running_exclude_mean;
						merged.running_exclude_m2 = statistic.running_exclude_m2;
					}
					else {
						long double const merged_count = static_cast<long double>(merged.count);
						long double const source_count = static_cast<long double>(statistic.count);
						long double const total_count = merged_count + source_count;
						long double const delta = statistic.running_exclude_mean - merged.running_exclude_mean;
						merged.running_exclude_mean += delta * source_count / total_count;
						merged.running_exclude_m2 += statistic.running_exclude_m2
							+ delta * delta * merged_count * source_count / total_count;
					}
					for (auto const& occurrence : statistic.top_occurrences)
					{
						InsertTopExcludeOccurrence(merged, occurrence.exclude_time, occurrence.time_range);
					}
				}

				merged.count += statistic.count;
				merged.total_exclude_time += statistic.total_exclude_time;

				// The occurrence which is reported is the first one which carries the highest Exclude Time, so the
				// merged statistic only takes the occurrence of the slot when it is strictly higher.
				if (statistic.max_exclude_time > merged.max_exclude_time)
				{
					merged.max_exclude_time = statistic.max_exclude_time;
					merged.max_time_range = statistic.max_time_range;
					merged.max_duration = statistic.max_duration;
				}
			}

			shard_statistics[slot].clear();
			shard_indices[slot].clear();
		}

		// The statistics are independent of each other, so they are built by the tasks of the context.
		RunParallelChunks(
			task_context,
			recording_task_count,
			event_statistics.size(),
			[this](std::size_t begin, std::size_t end)
			{
				for (std::size_t index = begin; index < end; ++index)
				{
					BuildStatistic(event_statistics[index]);
				}
			}
		);

		report_order.resize(event_statistics.size());
		for (std::size_t index = 0; index < event_statistics.size(); ++index)
		{
			report_order[index] = index;
		}

		std::sort(report_order.begin(), report_order.end(), [this](std::size_t left, std::size_t right) {
			auto const& left_statistic = event_statistics[left];
			auto const& right_statistic = event_statistics[right];

			if (left_statistic.max_exclude_time != right_statistic.max_exclude_time)
			{
				return left_statistic.max_exclude_time > right_statistic.max_exclude_time;
			}

			return left_statistic.name < right_statistic.name;
		});

		Parser::Finish();
	}

	bool ExcludeStatisticParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		std::size_t reported_count = top_count == 0
			? report_order.size()
			: std::min(top_count, report_order.size());

		PrintReportLine(printer, L"ExcludeStatisticParser Output:");
		PrintReportLine(printer, std::format(
			L"    Event <{}>, Top <{}>",
			event_statistics.size(),
			reported_count
		));

		if (reported_count == 0)
		{
			PrintReportLine(printer, L"    No event is selected by the query, or the trace carries no CPU stack tree.");
			return true;
		}

		for (std::size_t rank = 0; rank < reported_count; ++rank)
		{
			EventStatistic const& statistic = event_statistics[report_order[rank]];

			PrintReportLine(printer, std::format(
				L"    [{}] {}",
				rank + 1,
				ToWide(statistic.name)
			));

			PrintReportLine(printer, std::format(
				L"        Max Exclude:<{}>, Range:<{}, {}>, Duration:<{}>",
				FormatMilliseconds(statistic.max_exclude_time),
				FormatTimePoint(statistic.max_time_range.Begin()),
				FormatTimePoint(statistic.max_time_range.End()),
				FormatMilliseconds(statistic.max_duration)
			));

			PrintReportLine(printer, std::format(
				L"        Count:<{}>, Mean Exclude:<{}>, StdDev Exclude:<{}>",
				statistic.count,
				FormatMilliseconds(statistic.mean_exclude_time),
				FormatMilliseconds(statistic.standard_deviation)
			));
		}

		return true;
	}
}
