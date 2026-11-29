module;
#include <cassert>
#include <cmath>
#include <re2/re2.h>
module UEBabyPramInsightFilterEventStatistic;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserContextSwitchStreamer;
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

		// One match of the query system which survives the collapsing of the identical calls.
		struct MatchedOccurrence
		{
			ThreadCPUEventView::EventView event_view;
			std::size_t query_index = 0;
			// The index of the chain element which reports the occurrence, it tells the kind of the statistic and the
			// element of a merged statistic.
			std::size_t node_index = 0;
			// Whether the query merges every event which it matches into one statistic. The query system reports
			// every nested match of such a query, and the outer one replaces the nested ones here.
			bool is_merged = false;
			// Whether an outer match of the same merged query has already replaced this occurrence.
			bool removed = false;
		};

	}

	EventStatisticParser::EventStatisticParser(Config in_config)
		: resource(in_config.resource)
		, context_switch_streamer(ContextSwitchStreamer::Config{ 3, DurationSec{ 1 }, &resource })
		, game_frame_recoder(GameFrameRecoder::Config{ &resource })
		, events_manager(EventSpecManager::Config{ false, &resource })
		, query_mapping(EventQueryMapping::Config{ std::move(in_config.queries), &resource })
		, event_statistic_records(&resource)
		, event_statistics(&resource)
		, top_count(in_config.top_count)
		, top_occurrence_buffer_limit(GetTopNBufferLimit(in_config.top_count))
		, duration_bucket_count(in_config.duration_bucket_count)
		, csv_path(std::move(in_config.csv_path))
	{
		// The queries are built and checked by the creator of the config, so the parser only takes the
		// ones which are ready to be analyzed.
		auto queries = query_mapping.GetQueries();
		assert(!queries.empty());
	}

	void EventStatisticParser::OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name)
	{
		// The thread condition of every query is resolved from the name of the thread once, so the walk
		// of the stack tree only looks the thread of the tree up in the query which it belongs to, and
		// IsThreadRequired() is answered from the same ids.
		query_mapping.AddThread(thread_id, thread_system_id, thread_name);
		game_frame_recoder.RecordThread(thread_id, thread_system_id, thread_name);
	}

	void EventStatisticParser::OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line)
	{
		// The events manager stores the name of the event and dedups it, so the query system is asked about the event
		// once and the statistic of the event is only created when the stack tree carries it. The file and the line of
		// the spec are not read here.
		if (!events_manager.AddEvent(id, event_name, file_name, file_line))
		{
			return;
		}

		query_mapping.AddEvent(id, event_name);

		game_frame_recoder.RecordEvent(id, event_name);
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

		game_frame_recoder.RecordEvent(id, event_name);
	}

	bool EventStatisticParser::IsParserRequired(ParserRequireFlag flag) const
	{
		// The event spec carries the name of every event, the metadata carries the spec of the
		// event of the CPU scope logger, the CPU event carries the stack tree which carries the
		// timing of every event, and the context switch event carries the time which the thread
		// spent out of the CPU, which is removed from the exclude time of the occurrences.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::META_DATA
			|| flag == ParserRequireFlag::CPU_EVENT
			|| flag == ParserRequireFlag::CONTEXT_SWITCH;
	}

	bool EventStatisticParser::IsThreadRequired(ThreadID thread_id) const
	{
		// A query which carries no thread condition counts every thread, so this is only false when every
		// query carries a thread condition which the thread is not matched by, and such a thread carries
		// no event which has to be counted.
		// The game thread is analyzed even when no query counts it, because the game frames which the occurrences are
		// grouped by are the stack trees of the game thread.
		return query_mapping.IsThreadMatched(thread_id) || game_frame_recoder.IsGameThread(thread_id);
	}

	bool EventStatisticParser::IsThreadRequired(ThreadSystemID thread_system_id) const
	{
		// The thread is known by its system thread id as well, which is what the events carry which are not carried
		// by the stack tree, ex: the context switch event, so the id of the thread is looked up by it first, and a
		// thread which is not discovered yet carries no info which the query could be matched with.
		auto thread_info = GetThreadInfo(thread_system_id);
		if (!thread_info)
		{
			return false;
		}

		// The thread of the stack tree is resolved by the id of the thread, so the rest of the answer is the same as
		// the answer of the thread id.
		return IsThreadRequired(thread_info->thread_id);
	}

	void EventStatisticParser::ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration)
	{
		// The listeners only exist for the occurrences of the threads which the query counts, so an event of a thread
		// which is not discovered yet, or which the query does not count, carries no time which is read: it is dropped
		// before it enters the streamer.
		auto thread_info = GetThreadInfo(thread_id);
		if (!thread_info || !query_mapping.IsThreadMatched(thread_info->thread_id))
		{
			return;
		}

		// The events are streamed to the listeners of the top occurrences, so an occurrence reads the time which its
		// thread spent out of the CPU from the blocks which its listener collected.
		context_switch_streamer.AddContextSwitchEvent(thread_id, core_name, duration);
	}

	void EventStatisticParser::OnCPUStackTree(ThreadCPUEventView event_scope)
	{
		// The stack tree is offered to the recorder of the game frames as well: the tree of the game thread which begins
		// with the event which begins a frame is the time range of that frame.
		game_frame_recoder.OnCPUStackTree(event_scope);

		// The query system has already filtered the thread, the time and the P and the C condition of every
		// query, so every match which it visits is an occurrence which the query counts, and the
		// statistics of the match only have to be accumulated.
		//
		// A merged query reports every nested match as well, because the query system does not skip its subtree.
		// The matches of one query are collected first, and the outer match replaces the nested ones; the walk
		// reports the events when they end, so the nested matches of one query are the latest entries of that
		// query in the buffer.
		//
		// Two matches of a non-merged query may be the same call, though: an event may be nested inside another
		// event with the same id, so the same call can be reported more than once. A same-id event can only be
		// nested inside the other one in a stack tree, so the outer index range is the one which is kept; the
		// index range also detects the nesting when the time range of the inner call is empty. The matches of two
		// queries are never compared, so the same event is still counted independently by both of them.
		std::pmr::vector<MatchedOccurrence> occurrences(&resource);
		// The indices of the occurrences of a non-merged query which carry one event id. Only the occurrences of
		// the same id can be the same call, so this avoids a scan of every occurrence of the tree for every match.
		std::pmr::map<std::pair<std::size_t, std::size_t>, std::pmr::vector<std::size_t>> occurrences_by_id(&resource);

		query_mapping.ForEachMatchedEvent(event_scope, [&](EventQueryMapping::EventMatch const& match) {
			EventID event_id = match.event_view.event_id;

			if (match.is_merged)
			{
				for (std::size_t index = occurrences.size(); index > 0; --index)
				{
					auto& exist = occurrences[index - 1];
					if (exist.query_index != match.query_index || exist.removed)
					{
						continue;
					}

					if (match.event_view.index_range.IsContainsOrEqual(exist.event_view.index_range))
					{
						exist.removed = true;
						continue;
					}

					// An outer match which is already kept makes this one redundant. The postorder walk does not
					// produce it before the outer match, but the check keeps the buffer independent of the order.
					if (exist.event_view.index_range.IsContainsOrEqual(match.event_view.index_range))
					{
						return;
					}

					break;
				}

				occurrences.push_back(MatchedOccurrence{
					match.event_view,
					match.query_index,
					match.node_index,
					true
				});
				return;
			}

			auto key = std::pair{ match.query_index, event_id.id };
			auto& indices = occurrences_by_id[key];

			for (std::size_t index = 0; index < indices.size();)
			{
				auto& exist = occurrences[indices[index]];
				if (exist.removed)
				{
					indices.erase(indices.begin() + index);
					continue;
				}

				if (exist.event_view.index_range.IsOverlap(match.event_view.index_range))
				{
					// A same-id event can only be nested inside the other one in a stack tree. The outer one is the
					// call, the inner one is the recursive call which is already a part of it, and the index range
					// also tells this for a call whose time range is empty.
					if (exist.event_view.index_range.IsContainsOrEqual(match.event_view.index_range))
					{
						return;
					}

					exist.removed = true;
					indices.erase(indices.begin() + index);
					continue;
				}

				++index;
			}

			indices.push_back(occurrences.size());
			occurrences.push_back(MatchedOccurrence{ match.event_view, match.query_index, match.node_index, false });
		});

		// The occurrences which are left are the calls which have to be counted, the exclude time of an
		// occurrence is the duration of its subtree without the time of its child events. The record of the
		// occurrence is keyed by the query, the element and the id of the event, so every id is counted separately
		// and the record keeps no name: the name is resolved when the records are aggregated in AllAnalyzeDone().
		for (auto const& occurrence : occurrences)
		{
			if (occurrence.removed)
			{
				continue;
			}

			DurationSec exclude_time = DurationSec::zero();
			if (auto exclude_statistic = event_scope.GetExcludeTime(occurrence.event_view); exclude_statistic)
			{
				exclude_time = exclude_statistic->active_time;
			}

			EventStatisticRecord& record = AddEventStatisticRecord(
				occurrence.query_index,
				occurrence.node_index,
				occurrence.event_view.event_id
			);

			RecordEventOccurrence(event_scope, occurrence.event_view, exclude_time, record);
		}
	}

	EventStatisticParser::EventStatisticRecord& EventStatisticParser::AddEventStatisticRecord(std::size_t query_index, std::size_t node_index, EventID id)
	{
		// The record is keyed by the query, the chain element and the id of the event, so every id is counted
		// separately and an occurrence finds its record without walking the statistics. The name of the event is not
		// stored here: it is resolved from the events manager when the records are aggregated in AllAnalyzeDone().
		auto key = std::make_tuple(query_index, node_index, id.id);
		auto found = event_statistic_record_indices.find(key);
		if (found != event_statistic_record_indices.end())
		{
			return event_statistic_records[found->second];
		}

		std::size_t index = event_statistic_records.size();
		auto& record = event_statistic_records.emplace_back(&resource);
		record.query_index = query_index;
		record.node_index = node_index;
		record.event_id = id;
		event_statistic_record_indices.emplace(std::move(key), index);
		return record;
	}

	void EventStatisticParser::RecordEventOccurrence(ThreadCPUEventView event_scope, ThreadCPUEventView::EventView event_view, DurationSec exclude_time, EventStatisticRecord& record)
	{
		// The duration of the occurrence is the whole time which it takes.
		DurationSec duration = event_view.time_range.Size();

		// Accumulate the occurrence into the record of its event id, the duration of the single
		// occurrence is kept for the median and the standard deviation.
		++record.count;
		record.total_duration += duration;
		record.total_exclude_time += exclude_time;
		record.durations.push_back(duration);
		record.occurrence_time_ranges.push_back(event_view.time_range);

		if (top_count == 0)
		{
			return;
		}

		// An occurrence which is shorter than the shortest buffered one can not be one of the longest occurrences of
		// the record, so it is dropped without creating its listener. The shortest buffered occurrence is recorded
		// when the buffer is sorted, and it is 0 while the buffer has never been sorted, when every occurrence enters.
		if (duration < record.min_top_occurrence_duration)
		{
			return;
		}

		// Keep the buffered top N longest occurrences of this event id: the occurrence is recorded, and the buffer
		// is only sorted when it carries more than top_count plus the slack, so the occurrences which do not rank in
		// the top N are dropped once per slack occurrences instead of once per occurrence. The thread of the stack tree
		// is kept with the occurrence, its name is resolved when the occurrence is reported, and the exclude time
		// without the context switch time is initialized to the exclude time, the context switch time is only removed
		// in AllAnalyzeDone(), when the context switch events are complete.
		auto& occurrence = record.top_occurrences.emplace_back();
		occurrence.time_range = event_view.time_range;
		occurrence.depth = event_view.depth;
		occurrence.exclude_time = exclude_time;
		occurrence.exclude_time_without_context_switch = exclude_time;
		occurrence.thread_id = event_scope.thread_id;

		// The listener of the context switch events of the occurrence is created with the time range of the stack
		// tree which the occurrence is in, so the events of the thread which are in the range of the tree are
		// collected for the occurrence, and the occurrence reads the time which its thread spent out of the CPU from
		// the blocks which the listener collected.
		if (auto thread_info = GetThreadInfo(event_scope.thread_id); thread_info)
		{
			if (auto stack_tree_time_range = event_scope.GetTimeRange(); stack_tree_time_range)
			{
				occurrence.context_switch_listener = context_switch_streamer.AddListener(
					thread_info->thread_system_id,
					*stack_tree_time_range
				);
			}
		}

		// The buffer is only sorted when it carries more than top_count plus the slack, so the sort is paid once per
		// slack occurrences instead of once per occurrence: the sort keeps the longest top_count occurrences, the ones
		// beyond them are the shortest of the buffer and they are dropped, and the shortest of the kept ones is what
		// the occurrences which follow are compared with.
		if (record.top_occurrences.size() > top_occurrence_buffer_limit)
		{
			record.min_top_occurrence_duration = SortAndTrimTopN(
				record.top_occurrences,
				top_count,
				[](TopEventOccurrence const& item) { return item.time_range.Size(); }
			);
		}
	}

	void EventStatisticParser::AllAnalyzeDone()
	{
		Parser::AllAnalyzeDone();

		// The whole trace is analyzed, so the block which is still being written by the streamer is completed and
		// given to the listeners of the occurrences, which is what makes the listeners carry the last events of the
		// trace as well when their statistic is read below.
		context_switch_streamer.Flush();

		// The records are aggregated by name, which is where the name of the event is resolved: a normal element
		// reports one statistic per name, so the ids which carry the same name share it, and a merged element reports
		// one statistic per element, so every id which the element matched is counted together. The records are
		// sorted by the key of the group first, so the records of one group are next to each other.
		struct GroupKey
		{
			std::size_t query_index = 0;
			bool is_merged = false;
			// The element of a merged group, the name of a normal group.
			std::size_t node_index = 0;
			std::u8string_view event_name;
		};

		std::vector<std::pair<GroupKey, std::size_t>> groups;
		groups.reserve(event_statistic_records.size());

		for (std::size_t index = 0; index < event_statistic_records.size(); ++index)
		{
			auto const& record = event_statistic_records[index];
			auto const& node = query_mapping.GetQueries()[record.query_index].nodes[record.node_index];
			bool is_merged = IsMergedKind(node.kind);

			GroupKey key{ record.query_index, is_merged, record.node_index, {} };
			if (!is_merged)
			{
				auto event_spec = events_manager.GetEventSpec(record.event_id);
				if (!event_spec)
				{
					// The name of the event is not discovered, so the report would carry no name for it.
					continue;
				}
				key.event_name = event_spec.name_view;
			}

			groups.emplace_back(key, index);
		}

		auto is_group_less = [](std::pair<GroupKey, std::size_t> const& left, std::pair<GroupKey, std::size_t> const& right) {
			if (left.first.query_index != right.first.query_index)
			{
				return left.first.query_index < right.first.query_index;
			}
			if (left.first.is_merged != right.first.is_merged)
			{
				return left.first.is_merged < right.first.is_merged;
			}
			if (left.first.is_merged)
			{
				return left.first.node_index < right.first.node_index;
			}
			return left.first.event_name < right.first.event_name;
		};

		std::sort(groups.begin(), groups.end(), is_group_less);

		auto is_same_group = [](GroupKey const& left, GroupKey const& right) {
			if (left.query_index != right.query_index || left.is_merged != right.is_merged)
			{
				return false;
			}
			return left.is_merged ? left.node_index == right.node_index : left.event_name == right.event_name;
		};

		event_statistics.clear();

		for (std::size_t group_begin = 0; group_begin < groups.size();)
		{
			std::size_t group_end = group_begin + 1;
			while (group_end < groups.size() && is_same_group(groups[group_begin].first, groups[group_end].first))
			{
				++group_end;
			}

			GroupKey const& key = groups[group_begin].first;

			auto& statistic = event_statistics.emplace_back(&resource);
			statistic.query_index = key.query_index;
			statistic.is_merged = key.is_merged;

			if (key.is_merged)
			{
				// The name of a merged statistic is the regular expression of its element, it is written back with the
				// delimiters of the query grammar, so the report tells which element the timing belongs to. The element
				// which matches every event carries no regular expression, so its name is the pattern which matches
				// every name instead.
				auto const& node = query_mapping.GetQueries()[key.query_index].nodes[key.node_index];
				if (node.matcher)
				{
					std::string_view pattern = node.matcher->pattern();
					statistic.event_name.push_back(u8'\u005e');
					statistic.event_name.append(
						reinterpret_cast<char8_t const*>(pattern.data()),
						static_cast<std::size_t>(pattern.size())
					);
					statistic.event_name.push_back(u8'\u005e');
				}
				else {
					statistic.event_name.assign(u8"^.*^");
				}
			}
			else {
				statistic.event_name.assign(key.event_name.begin(), key.event_name.end());
			}

			for (std::size_t index = group_begin; index < group_end; ++index)
			{
				auto& record = event_statistic_records[groups[index].second];

				statistic.count += record.count;
				statistic.total_duration += record.total_duration;
				statistic.total_exclude_time += record.total_exclude_time;

				statistic.durations.insert(
					statistic.durations.end(),
					std::make_move_iterator(record.durations.begin()),
					std::make_move_iterator(record.durations.end())
				);
				statistic.occurrence_time_ranges.insert(
					statistic.occurrence_time_ranges.end(),
					std::make_move_iterator(record.occurrence_time_ranges.begin()),
					std::make_move_iterator(record.occurrence_time_ranges.end())
				);

				if (key.is_merged)
				{
					// The records of a merged element are keyed by the id of the event, so the ids are unique already.
					statistic.event_ids.push_back(record.event_id);
				}
				else if (std::find(statistic.event_ids.begin(), statistic.event_ids.end(), record.event_id) == statistic.event_ids.end())
				{
					statistic.event_ids.push_back(record.event_id);
				}

				statistic.top_occurrences.insert(
					statistic.top_occurrences.end(),
					std::make_move_iterator(record.top_occurrences.begin()),
					std::make_move_iterator(record.top_occurrences.end())
				);

				if (statistic.top_occurrences.size() > top_occurrence_buffer_limit)
				{
					SortAndTrimTopN(
						statistic.top_occurrences,
						top_count,
						[](TopEventOccurrence const& item) { return item.time_range.Size(); }
					);
				}
			}

			group_begin = group_end;
		}

		// The records are only needed to build the statistics of the names, so their memory is given back here.
		event_statistic_records.clear();
		event_statistic_record_indices.clear();

		for (auto& statistic : event_statistics)
		{
			if (statistic.count == 0)
			{
				continue;
			}

			// The buffer is only sorted when it is over its limit, so the occurrences which were added after the last
			// sort are kept as well: the buffer is cut to top_count here, so the report carries exactly the longest
			// occurrences of the event.
			if (statistic.top_occurrences.size() > top_count)
			{
				SortAndTrimTopN(
					statistic.top_occurrences,
					top_count,
					[](TopEventOccurrence const& item) { return item.time_range.Size(); }
				);
			}

			// The median and the standard deviation are computed from the duration of the single
			// occurrence, so the durations are sorted first.
			std::sort(statistic.durations.begin(), statistic.durations.end());

			// The median is the middle duration for an odd count, and the mean of the two middle
			// durations for an even count.
			std::size_t middle_index = statistic.count / 2;
			if ((statistic.count % 2) != 0)
			{
				statistic.median_duration = statistic.durations[middle_index];
			}
			else {
				statistic.median_duration = (statistic.durations[middle_index - 1] + statistic.durations[middle_index]) / 2.0;
			}

			// The standard deviation is the square root of the variance of the durations, the two
			// pass form keeps the precision, the mean is taken from the total which is accumulated.
			DurationSec mean_duration = statistic.total_duration / static_cast<double>(statistic.count);
			double square_distance = 0.0;
			for (auto const& duration : statistic.durations)
			{
				double distance = (duration - mean_duration).count();
				square_distance += distance * distance;
			}
			statistic.duration_standard_deviation = DurationSec{ std::sqrt(square_distance / static_cast<double>(statistic.count)) };

			// The statistics which are merged by the count of the occurrences inside one game frame are built now, when
			// the frames are complete, and the game frame in which the event took the most time is found as well.
			BuildFrameStatistic(statistic);

			// The histogram of the duration of the single occurrence is built from the sorted durations as well.
			BuildDurationDistribution(statistic);

			// The context switch events are complete now, so the time which the thread spent out of
			// the CPU in the whole time range of the occurrence is kept as the context switch time of
			// the occurrence and removed from its exclude time, which the occurrence is initialized
			// with. The time is read from the listener which the occurrence collected its blocks with, and
			// a range which carries no collected context switch event is treated as active in the whole
			// range by GetContextSwitchStatis(), so its context switch time stays zero and its exclude
			// time stays.
			for (auto& occurrence : statistic.top_occurrences)
			{
				auto get_context_switch_statis = [&](Potato::Misc::IndexSpan<DurationSec> time_range)
				{
					// The listener of the occurrence carries the context switch events of the thread which are in the
					// range of its stack tree, and an occurrence which has no listener carries no event of the thread,
					// so the whole range is its active time.
					if (occurrence.context_switch_listener)
					{
						return occurrence.context_switch_listener->GetContextSwitchStatis(time_range);
					}

					return ContextSwitchStreamer::Listener::Statis{ time_range.Size(), 0 };
				};

				auto context_switch_statis = get_context_switch_statis(occurrence.time_range);
				DurationSec switched_out_time = occurrence.time_range.Size() - context_switch_statis.removed_context_switch_time;
				occurrence.context_switch_time = switched_out_time;
				occurrence.exclude_time_without_context_switch = std::max(
					DurationSec::zero(),
					occurrence.exclude_time_without_context_switch - switched_out_time
				);
			}

			// Report the longest occurrence of the top list first, the shortest one is the last, the
			// occurrence which did not rank in the top N is not in the list at all.
			std::sort(statistic.top_occurrences.begin(), statistic.top_occurrences.end(), [](TopEventOccurrence const& left, TopEventOccurrence const& right) {
				return left.time_range.Size() > right.time_range.Size();
				});
		}
	}

	void EventStatisticParser::BuildFrameStatistic(EventStatistic& statistic)
	{
		std::size_t frame_count = game_frame_recoder.GetFrameCount();
		if (frame_count == 0 || statistic.occurrence_time_ranges.empty())
		{
			return;
		}

		// The count of the occurrences of the event and the time which they took inside every game frame.
		struct FrameRecord
		{
			std::size_t count = 0;
			DurationSec total_duration = DurationSec::zero();
		};

		std::pmr::vector<FrameRecord> frame_records(&resource);
		frame_records.resize(frame_count);

		for (auto& occurrence_time_range : statistic.occurrence_time_ranges)
		{
			// The frame of an occurrence is the one which carries its beginning; the recorder locates the first frame
			// whose end is greater than the point, and a point which is before the begin of that frame belongs to no frame.
			std::size_t frame_index = game_frame_recoder.LocateFirstFrameIndex(occurrence_time_range.Begin());
			if (frame_index >= frame_count)
			{
				continue;
			}

			if (occurrence_time_range.Begin() < game_frame_recoder.GetFrameTimeRange(frame_index).Begin())
			{
				continue;
			}

			frame_records[frame_index].count += 1;
			frame_records[frame_index].total_duration += occurrence_time_range.Size();
		}

		// The frames are merged by the count of the occurrences which they carry: every count keeps how many frames carry
		// it and the sum of the time which the event took inside those frames, which is averaged below.
		for (std::size_t frame_index = 0; frame_index < frame_records.size(); ++frame_index)
		{
			auto const& frame_record = frame_records[frame_index];
			if (frame_record.count == 0)
			{
				continue;
			}

			auto find = std::find_if(
				statistic.frame_count_statistics.begin(),
				statistic.frame_count_statistics.end(),
				[&](EventStatistic::FrameCountStatistic const& ite) { return ite.count == frame_record.count; }
			);

			if (find == statistic.frame_count_statistics.end())
			{
				auto& frame_count_statistic = statistic.frame_count_statistics.emplace_back();
				frame_count_statistic.count = frame_record.count;
				frame_count_statistic.frame_count = 1;
				frame_count_statistic.mean_duration = frame_record.total_duration;
				frame_count_statistic.longest_frame_time_range = game_frame_recoder.GetFrameTimeRange(frame_index);
				frame_count_statistic.longest_frame_duration = frame_record.total_duration;
			}
			else {
				find->frame_count += 1;
				find->mean_duration += frame_record.total_duration;

				// The longest frame is only kept inside the count which it carries, so every count tells the frame in which
				// the event took the most time when it occurred that count of times in one frame.
				if (frame_record.total_duration > find->longest_frame_duration)
				{
					find->longest_frame_duration = frame_record.total_duration;
					find->longest_frame_time_range = game_frame_recoder.GetFrameTimeRange(frame_index);
				}
			}
		}

		// The sum of the time of a count is averaged by the count of the frames which carry it, and the counts are
		// reported in the ascending order.
		for (auto& frame_count_statistic : statistic.frame_count_statistics)
		{
			if (frame_count_statistic.frame_count > 0)
			{
				frame_count_statistic.mean_duration = frame_count_statistic.mean_duration / static_cast<double>(frame_count_statistic.frame_count);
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
		// The histogram is only built for the events which occur more than top_count times, a histogram of a few
		// occurrences tells nothing.
		if (duration_bucket_count == 0 || statistic.count <= top_count || statistic.durations.empty())
		{
			return;
		}

		// The durations are sorted before this is called, so the first one is the shortest and the last one is the
		// longest, and the range between them is split into duration_bucket_count buckets of the same width.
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
			// The bucket of a duration is found by its distance from the shortest one, and the longest duration, which
			// is on the end of the last bucket, is counted by the last bucket.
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


	void EventStatisticParser::PrintEventStatistic(Potato::Log::LogPrinter& printer, EventStatistic const& statistic) const
	{
		using InsightFilter::OutputLog;

		// The statistic which has no occurrence carries no timing information, so it is not reported.
		if (statistic.count == 0)
		{
			return;
		}

		// The name of the event is the copy which the statistic carries, so the report is built from the statistic
		// alone. The name of a merged statistic is the regular expression of its element, which is reported with the
		// label of the regex, and the count of the merged events is reported with it.
		std::u8string_view event_name = statistic.event_name.empty()
			? std::u8string_view{ u8"<Unknow>" }
			: std::u8string_view{ statistic.event_name };

		// The statistic is only reported when it has at least one occurrence, so the count is never zero
		// here.
		double mean_duration = (statistic.total_duration / static_cast<double>(statistic.count)).count() * 1000.0;
		double mean_exclude_time = (statistic.total_exclude_time / static_cast<double>(statistic.count)).count() * 1000.0;

		if (statistic.is_merged)
		{
			OutputLog<L"            Regex:<{:}>, Merged Event(s):<{}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Median D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>">(
				printer,
				event_name,
				statistic.event_ids.size(),
				statistic.count,
				statistic.total_duration.count() * 1000.0,
				mean_duration,
				statistic.median_duration.count() * 1000.0,
				statistic.duration_standard_deviation.count() * 1000.0,
				statistic.total_exclude_time.count() * 1000.0,
				mean_exclude_time
			);
		}
		else {
			OutputLog<L"            Name:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Median D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>">(
				printer,
				event_name,
				statistic.count,
				statistic.total_duration.count() * 1000.0,
				mean_duration,
				statistic.median_duration.count() * 1000.0,
				statistic.duration_standard_deviation.count() * 1000.0,
				statistic.total_exclude_time.count() * 1000.0,
				mean_exclude_time
			);
		}
		if (statistic.top_occurrences.empty())
		{
			return;
		}

		OutputLog<L"                Top <{}> Longest Occurrence:">(printer, statistic.top_occurrences.size());

		std::size_t index = 0;
		for (auto const& occurrence : statistic.top_occurrences)
		{
			DisplayTimePoint begin_time{ occurrence.time_range.Begin() };
			DisplayTimePoint end_time{ occurrence.time_range.End() };

			// The name of the thread is not kept by the occurrence, it is resolved from the thread id
			// which is kept at the time of the occurrence. The thread info may be missing when the thread
			// was never discovered.
			std::string_view thread_name{ "<Unknow>" };
			if (auto thread_info = GetThreadInfo(occurrence.thread_id); thread_info && !thread_info->thread_name.empty())
			{
				thread_name = thread_info->thread_name;
			}

			OutputLog<L"                    <{:<4}> TName:<{:}>, D:<{:.3f}ms>, E:<{:.3f}ms>, ENCS:<{:.3f}ms>, CS:<{:.3f}ms>, TR: [{}, {}]">(
				printer,
				index,
				thread_name,
				occurrence.time_range.Size().count() * 1000.0,
				occurrence.exclude_time.count() * 1000.0,
				occurrence.exclude_time_without_context_switch.count() * 1000.0,
				occurrence.context_switch_time.count() * 1000.0,
				begin_time,
				end_time
			);

			++index;
		}

		// The statistics which are merged by the count of the occurrences inside one game frame: every count keeps how
		// many game frames carry it, the mean of the time which the event took inside those frames, and the frame of that
		// count in which the event took the most time.
		if (!statistic.frame_count_statistics.empty())
		{
			OutputLog<L"                GameFrame Statistics:">(printer);

			// Every count of the occurrences inside one game frame keeps how many frames carry it, the mean of the time which
			// the event took inside those frames, and the frame of that count in which it took the most time.
			for (auto const& frame_count_statistic : statistic.frame_count_statistics)
			{
				OutputLog<L"                    <{} Time(s) In One Frame>: Frames <{}>, Mean Total D:<{:.3f}ms>, Longest TR:<[{}, {}]>, Longest D:<{:.3f}ms>">(
					printer,
					frame_count_statistic.count,
					frame_count_statistic.frame_count,
					frame_count_statistic.mean_duration.count() * 1000.0,
					DisplayTimePoint{ frame_count_statistic.longest_frame_time_range.Begin() },
					DisplayTimePoint{ frame_count_statistic.longest_frame_time_range.End() },
					frame_count_statistic.longest_frame_duration.count() * 1000.0
				);
			}
		}

		// The histogram of the duration of the single occurrence: the range of every bucket and the share of the
		// occurrences which fell into it.
		if (!statistic.duration_distribution.empty())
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
	}

	std::wstring EventStatisticParser::FormatQueryText(std::size_t query_index) const
	{
		// The query is written back from the regular expressions of its elements, with the same delimiters which the
		// grammar of the query accepts, so the text can be used as an input query again: '(^Re^)' for the element
		// which counts every event by its name, '%(^Re^)' for the element which merges the timing of every event
		// which it matches, '%' for the element which counts every event, and '%%' for the element which merges the
		// timing of every event.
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

		append_chain(query.nodes);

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

		// The file is created and its previous content is emptied, the same as the report of -o, so the CSV file
		// always carries the result of one analysis.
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

		// The header names every column, the user of the file never has to look at the order of the report.
		row.Text(u8"QueryIndex");
		row.Text(u8"Event");
		row.Text(u8"Kind");
		row.Text(u8"EventIdCount");
		row.Text(u8"OccurrenceCount");
		row.Text(u8"TotalD_ms");
		row.Text(u8"MeanD_ms");
		row.Text(u8"MedianD_ms");
		row.Text(u8"StdD_ms");
		row.Text(u8"TotalE_ms");
		row.Text(u8"MeanE_ms");
		row.Text(u8"Query");
		row.EndLine();

		auto queries = query_mapping.GetQueries();
		for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
		{
			// The query text is written with every row of it, so a row stays meaningful when the rows of several
			// queries are mixed, ex: by sorting the file of a spreadsheet.
			std::wstring query_text = FormatQueryText(query_index);
			std::u8string encoded_query_text;
			Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(query_text, std::back_inserter(encoded_query_text));

			// The statistics of the query which carry an occurrence, the longest one is written first, so the events
			// which cost the most time are the first rows of the query.
			std::vector<EventStatistic const*> statistics;
			for (auto const& statistic : event_statistics)
			{
				if (statistic.query_index == query_index && statistic.count != 0)
				{
					statistics.push_back(&statistic);
				}
			}

			std::sort(statistics.begin(), statistics.end(), [](EventStatistic const* left, EventStatistic const* right) {
				if (left->total_duration != right->total_duration)
				{
					return left->total_duration > right->total_duration;
				}
				return left->event_name < right->event_name;
			});

			for (auto const* statistic : statistics)
			{
				// The name of a merged statistic is the regular expression of its element, and the row tells the kind
				// so the two are never mixed up.
				std::u8string_view event_name = statistic->event_name.empty()
					? std::u8string_view{ u8"<Unknow>" }
					: std::u8string_view{ statistic->event_name };

				row.Integer(query_index);
				row.Text(event_name);
				row.Text(statistic->is_merged ? u8"Regex" : u8"Name");
				row.Integer(statistic->event_ids.size());
				row.Integer(statistic->count);
				row.Milliseconds(statistic->total_duration);
				row.Milliseconds(statistic->total_duration / static_cast<double>(statistic->count));
				row.Milliseconds(statistic->median_duration);
				row.Milliseconds(statistic->duration_standard_deviation);
				row.Milliseconds(statistic->total_exclude_time);
				row.Milliseconds(statistic->total_exclude_time / static_cast<double>(statistic->count));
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

		// The CSV file is written instead of the text report: the report nests the statistics of an event below its
		// name, which is hard to consume, while the CSV file carries one statistic per row.
		if (csv_path)
		{
			return WriteCSV();
		}

		OutputLog<L"EventStatisticParser Output:">(printer);

		// The context switch time of an occurrence is the time which the thread spent out of the CPU inside it, so a
		// trace which carries no context switch event carries no such time, and the report tells it instead of
		// printing the ENCS column as if the thread was always on the CPU.
		if (!context_switch_streamer.HasContextSwitchEvent())
		{
			OutputNoContextSwitchEventNote(printer);
		}

		OutputLog<L"    (D: Duration; E: Exclude; ENCS: E without CS; CS: Context Switch; TR: Time Range; TName: Thread Name)">(
			printer
		);

		auto queries = query_mapping.GetQueries();
		for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
		{
			// The query is printed back from the regular expressions of its elements, with the same delimiters which the
			// grammar of the query accepts, so the printed query can be used as an input query again.
			std::wstring header = std::format(L"    Query <{}>:", query_index);
			header += L' ';
			header += FormatQueryText(query_index);

			OutputLog<L"{}">(printer, header);

			// The statistics which belong to this query, every one of them is keyed by the query and by the
			// name of the event, so the statistics of two queries are never mixed.
			std::size_t counted_event_count = 0;
			for (auto const& statistic : event_statistics)
			{
				if (statistic.query_index == query_index && statistic.count != 0)
				{
					++counted_event_count;
				}
			}

			if (counted_event_count == 0)
			{
				continue;
			}

			OutputLog<L"        <{}> Event(s):">(printer, counted_event_count);

			for (auto const& statistic : event_statistics)
			{
				if (statistic.query_index == query_index)
				{
					PrintEventStatistic(printer, statistic);
				}
			}
		}

		return true;
	}
}
