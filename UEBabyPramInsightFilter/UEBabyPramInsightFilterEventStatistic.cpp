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

	}

	EventStatisticParser::EventStatisticParser(Config in_config)
		: resource(in_config.resource)
		, context_switch_streamer(ContextSwitchStreamer::Config{ 3, DurationSec{ 1 }, &resource })
		, game_frame_recoder(GameFrameRecoder::Config{ &resource })
		, events_manager(EventSpecManager::Config{ false, &resource })
		, query_mapping(EventQueryMapping::Config{ std::move(in_config.queries), &resource })
		, event_statistic_records(&resource)
		, event_record_indices(&resource)
		, merged_record_indices(&resource)
		, event_statistics(&resource)
		, candidate_occurrences(&resource)
		, matched_occurrences(&resource)
		, top_count(in_config.top_count)
		, top_occurrence_buffer_limit(GetTopNBufferLimit(in_config.top_count))
		, duration_bucket_count(in_config.duration_bucket_count)
		, detailed(in_config.detailed)
		, csv_path(std::move(in_config.csv_path))
	{
		// The queries are built and checked by the creator of the config, so the parser only takes the
		// ones which are ready to be analyzed.
		auto queries = query_mapping.GetQueries();
		assert(!queries.empty());

		// A query which matches every event and carries no time condition counts every stack tree of every thread, so
		// one listener of the whole trace per thread is enough for the context switch events: the listener does not
		// have to be created for every tree with the time range of that tree.
		for (auto const& query : queries)
		{
			if (query.node.matcher == nullptr && query.time_ranges.empty())
			{
				share_context_switch_listener_by_thread = true;
				break;
			}
		}

		// Every query carries one block map, and one merged record at most.
		event_record_indices.reserve(queries.size());
		for (std::size_t index = 0; index < queries.size(); ++index)
		{
			event_record_indices.emplace_back(&resource);
		}
		merged_record_indices.resize(queries.size(), std::numeric_limits<std::size_t>::max());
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

		// The query system has already filtered the thread, the time and the P and the C condition of every query, so
		// every match which it visits is an occurrence which the query counts. The walk visits the matches of one
		// query together, and the events of a stack tree in postorder, which is what the two buffers below use:
		//
		// - A merged query replaces every nested match with the outer one: the walk reports the events of a subtree
		//   before the event which contains them, so the nested matches are the tail of the candidate buffer when the
		//   outer event is reported, and they are dropped from the tail.
		// - A non-merged query counts one occurrence of an event id, and the recursive call of a same-id ancestor is
		//   not a second occurrence: a match which carries a same-id ancestor only waits in the candidate buffer, the
		//   ancestor drops it when it is reported. A candidate whose same-id ancestor is not a match of the query
		//   stays in the buffer until the query ends, and it is a real occurrence then.
		//
		// The occurrences of the whole tree are collected first, so an occurrence is never compared with the ones
		// which follow it once it is moved into the matched buffer.
		candidate_occurrences.clear();
		matched_occurrences.clear();

		std::size_t current_query_index = std::numeric_limits<std::size_t>::max();

		auto append_candidates = [this]()
		{
			matched_occurrences.insert(
				matched_occurrences.end(),
				std::make_move_iterator(candidate_occurrences.begin()),
				std::make_move_iterator(candidate_occurrences.end())
			);
			candidate_occurrences.clear();
		};

		query_mapping.ForEachMatchedEvent(event_scope, [&](EventQueryMapping::EventMatch const& match) {
			// The matches of one query are visited together: the candidates of the previous query are complete when
			// the query changes, and every one of them is a real occurrence then.
			if (match.query_index != current_query_index)
			{
				append_candidates();
				current_query_index = match.query_index;
			}

			if (match.is_merged)
			{
				// The walk reports the events in postorder, so the matches of the subtree which the event contains are
				// the tail of the buffer, and the outer match replaces them.
				while (!candidate_occurrences.empty())
				{
					auto const& nested = candidate_occurrences.back();
					if (!match.event_view.index_range.IsContainsOrEqual(nested.event_view.index_range))
					{
						break;
					}
					candidate_occurrences.pop_back();
				}

				candidate_occurrences.push_back(Occurrence{ match.event_view, match.query_index });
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

			// A same-id ancestor makes this match the recursive call of the ancestor, which is reported later and
			// replaces it. A match without such an ancestor is an occurrence now, it is never compared again.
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
				candidate_occurrences.push_back(Occurrence{ match.event_view, match.query_index });
			}
			else {
				matched_occurrences.push_back(Occurrence{ match.event_view, match.query_index });
			}
		});

		append_candidates();

		// The listener of the context switch events is created once for every thread when a query matches every event
		// without a time condition, and once for every stack tree otherwise. It is shared by every occurrence of the
		// listener's range, so the events of the thread are collected once instead of once per occurrence.
		std::shared_ptr<ContextSwitchStreamer::Listener> context_switch_listener;
		if (top_count != 0 && !matched_occurrences.empty())
		{
			if (auto thread_info = GetThreadInfo(event_scope.thread_id); thread_info)
			{
				if (share_context_switch_listener_by_thread)
				{
					auto found = thread_context_switch_listeners.find(event_scope.thread_id);
					if (found == thread_context_switch_listeners.end())
					{
						found = thread_context_switch_listeners.emplace(
							event_scope.thread_id,
							context_switch_streamer.AddListener(
								thread_info->thread_system_id,
								Potato::Misc::IndexSpan<DurationSec>{
									DurationSec::zero(),
									DurationSec{ std::numeric_limits<double>::max() }
								}
							)
						).first;
					}

					context_switch_listener = found->second;
				}
				else if (auto tree_time_range = event_scope.GetTimeRange(); tree_time_range)
				{
					context_switch_listener = context_switch_streamer.AddListener(
						thread_info->thread_system_id,
						*tree_time_range
					);
				}
			}
		}

		// The occurrences which are kept are the calls which have to be counted, the exclude time of an occurrence is
		// the duration of its subtree without the time of its child events.
		for (auto const& occurrence : matched_occurrences)
		{
			DurationSec exclude_time = DurationSec::zero();
			if (auto exclude_statistic = event_scope.GetExcludeTime(occurrence.event_view); exclude_statistic)
			{
				exclude_time = exclude_statistic->active_time;
			}

			EventStatisticRecord& record = AddEventStatisticRecord(
				occurrence.query_index,
				occurrence.event_view.event_id
			);

			RecordEventOccurrence(event_scope, occurrence.event_view, exclude_time, record, context_switch_listener);
		}
	}

	auto EventStatisticParser::FindEventRecordBlock(EventRecordIndex& index, std::size_t event_id) -> EventRecordBlock*
	{
		// The blocks of the sequential queue begin at 0 and they are next to each other, so the block of the id is
		// the id divided by the capacity of a block.
		auto block_index = event_id / event_record_block_capacity;
		if (block_index < index.sequential_blocks.size())
		{
			return index.sequential_blocks[block_index];
		}

		// The blocks of the random queue are not next to each other, every one of them carries the index which it
		// begins at, so the block of the id is found by searching the beginning of the blocks.
		for (auto const& random_block : index.random_blocks)
		{
			if (random_block.begin_index <= event_id && event_id < random_block.begin_index + event_record_block_capacity)
			{
				return random_block.block;
			}
		}

		return nullptr;
	}

	auto EventStatisticParser::CreateEventRecordBlock(EventRecordIndex& index, std::size_t event_id) -> EventRecordBlock*
	{
		// The block is aligned to its capacity, so the index of the block inside it is the remainder of the id, and
		// the block of the id is found by the id divided by the capacity.
		auto begin_index = (event_id / event_record_block_capacity) * event_record_block_capacity;

		auto block = static_cast<EventRecordBlock*>(resource.allocate(sizeof(EventRecordBlock), alignof(EventRecordBlock)));
		// Every slot of the block is initialized with no id, so a slot which is not used tells it by its id.
		std::construct_at(block);

		// The block is moved into the sequential queue when it is next to the last block of it, and it is kept in the
		// random queue otherwise, which finds the block of an id by the index which it begins at.
		if (begin_index == index.sequential_blocks.size() * event_record_block_capacity)
		{
			index.sequential_blocks.push_back(block);

			// The new block may make the blocks of the random queue next to the sequential queue, so the random
			// queue is scanned again after a block is moved into the sequential queue, until none of its blocks
			// fits any more.
			bool moved = true;
			while (moved)
			{
				moved = false;
				for (auto ite = index.random_blocks.begin(); ite != index.random_blocks.end(); ++ite)
				{
					if (ite->begin_index == index.sequential_blocks.size() * event_record_block_capacity)
					{
						index.sequential_blocks.push_back(ite->block);
						index.random_blocks.erase(ite);
						moved = true;
						break;
					}
				}
			}
		}
		else {
			index.random_blocks.push_back(RandomEventRecordBlock{ block, begin_index });
		}

		return block;
	}

	EventStatisticParser::EventStatisticRecord& EventStatisticParser::AddEventStatisticRecord(std::size_t query_index, EventID id)
	{
		// The id is looked up in the block map of the query first: the block maps the id directly to the index of its
		// record, so the record of an id which is already counted is found without a search.
		auto& record_index = event_record_indices[query_index];
		auto* block = FindEventRecordBlock(record_index, id.id);
		if (block != nullptr)
		{
			auto& slot = block->slots[id.id % event_record_block_capacity];
			if (slot.event_id == id)
			{
				return event_statistic_records[slot.record_index];
			}
		}

		auto const& query = query_mapping.GetQueries()[query_index];
		bool is_merged = IsMergedKind(query.node.kind);

		std::size_t index = std::numeric_limits<std::size_t>::max();
		if (is_merged)
		{
			// The merged element counts every event which it matches into one statistic, so the first id creates the
			// record and every id which follows is mapped to it, regardless of the name of the event.
			index = merged_record_indices[query_index];
			if (index == std::numeric_limits<std::size_t>::max())
			{
				index = event_statistic_records.size();
				auto& record = event_statistic_records.emplace_back(&resource);
				record.query_index = query_index;
				merged_record_indices[query_index] = index;
			}
		}
		else {
			// The record is shared by the ids which carry the same name: the name of the new id is looked up in the
			// records of the query, and the id is mapped to the record of that name when it exists.
			auto event_spec = events_manager.GetEventSpec(id);
			if (event_spec)
			{
				auto key = std::pair{ query_index, event_spec.name_view };
				auto found = name_record_indices.find(key);
				if (found != name_record_indices.end())
				{
					index = found->second;
				}
			}

			if (index == std::numeric_limits<std::size_t>::max())
			{
				index = event_statistic_records.size();
				auto& record = event_statistic_records.emplace_back(&resource);
				record.query_index = query_index;
				if (event_spec)
				{
					record.event_name = event_spec.name_view;
					name_record_indices.emplace(
						std::pair{ query_index, event_spec.name_view },
						index
					);
				}
			}
		}

		// The id is mapped to the record and added to it, so the record keeps every id which it counts.
		if (block == nullptr)
		{
			block = CreateEventRecordBlock(record_index, id.id);
		}

		auto& slot = block->slots[id.id % event_record_block_capacity];
		slot.event_id = id;
		slot.record_index = index;
		event_statistic_records[index].event_ids.push_back(id);
		return event_statistic_records[index];
	}

	void EventStatisticParser::RecordEventOccurrence(
		ThreadCPUEventView event_scope,
		ThreadCPUEventView::EventView event_view,
		DurationSec exclude_time,
		EventStatisticRecord& record,
		std::shared_ptr<ContextSwitchStreamer::Listener> const& context_switch_listener
	)
	{
		// The duration of the occurrence is the whole time which it takes.
		DurationSec duration = event_view.time_range.Size();

		// Accumulate the occurrence into the record of its event id, the duration of the single
		// occurrence is kept for the median and the standard deviation.
		++record.count;
		record.total_duration += duration;
		record.total_exclude_time += exclude_time;
		if (detailed)
		{
			// The durations and the time ranges are only collected for the detailed statistics: the median and the
			// standard deviation are built from the durations, and the game frame statistics are built from the time
			// ranges, so a non-detailed analysis does not pay for them.
			record.durations.push_back(duration);
			record.occurrence_time_ranges.push_back(event_view.time_range);
		}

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
		occurrence.thread_id = event_scope.thread_id;

		// The listener of the context switch events of the occurrence is the one of the stack tree which the
		// occurrence is in: the events of the thread which are in the range of the tree are collected once for every
		// tree and shared by every occurrence of it, and the occurrence reads the time which its thread spent out of
		// the CPU from the blocks which the listener collected.
		occurrence.context_switch_listener = context_switch_listener;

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

		// The records are the statistics already: the ids which carry the same name share one record, and a merged
		// element shares one record with every id of the query, so the names do not have to be merged here again.
		event_statistics.clear();
		event_statistics.reserve(event_statistic_records.size());

		for (auto& record : event_statistic_records)
		{
			if (record.count == 0)
			{
				continue;
			}

			auto const& query = query_mapping.GetQueries()[record.query_index];
			bool is_merged = IsMergedKind(query.node.kind);
			if (!is_merged && record.event_name.empty())
			{
				// The name of the event is not discovered, so the report would carry no name for it.
				continue;
			}

			auto& statistic = event_statistics.emplace_back(&resource);
			statistic.query_index = record.query_index;
			statistic.is_merged = is_merged;

			if (is_merged)
			{
				// The name of a merged statistic is the regular expression of its element, it is written back with the
				// delimiters of the query grammar, so the report tells which element the timing belongs to. The element
				// which matches every event carries no regular expression, so its name is the pattern which matches
				// every name instead.
				if (query.node.matcher)
				{
					std::string_view pattern = query.node.matcher->pattern();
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
				statistic.event_name.assign(record.event_name.begin(), record.event_name.end());
			}

			statistic.count = record.count;
			statistic.total_duration = record.total_duration;
			statistic.total_exclude_time = record.total_exclude_time;
			statistic.durations = std::move(record.durations);
			statistic.occurrence_time_ranges = std::move(record.occurrence_time_ranges);
			statistic.top_occurrences = std::move(record.top_occurrences);
			statistic.event_ids = std::move(record.event_ids);
		}

		// The statistics are ordered by the query, the names before the merged element of the query, and then by the
		// name, which is the order which the report and the CSV file use.
		std::sort(
			event_statistics.begin(),
			event_statistics.end(),
			[](EventStatistic const& left, EventStatistic const& right)
			{
				if (left.query_index != right.query_index)
				{
					return left.query_index < right.query_index;
				}
				if (left.is_merged != right.is_merged)
				{
					return left.is_merged < right.is_merged;
				}
				return left.event_name < right.event_name;
			}
		);

		// The records are only needed to build the statistics, so their memory is given back here.
		event_statistic_records.clear();
		event_record_indices.clear();
		merged_record_indices.clear();
		name_record_indices.clear();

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

			// The median, the standard deviation, the game frame statistics and the histogram are only collected in the
			// detailed mode: the durations and the time ranges of the occurrences are not stored otherwise.
			if (detailed)
			{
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

				// The statistics which are merged by the count of the occurrences inside one game frame are built now,
				// when the frames are complete, and the game frame in which the event took the most time is found as well.
				BuildFrameStatistic(statistic);

				// The histogram of the duration of the single occurrence is built from the sorted durations as well.
				BuildDurationDistribution(statistic);
			}

			// The context switch events are complete now, so the time which the thread spent out of the CPU in the
			// whole time range of the occurrence is kept as the context switch time of the occurrence. The time is read
			// from the listener which the occurrence collected its blocks with, and a range which carries no collected
			// context switch event is treated as active in the whole range by GetContextSwitchStatis(), so its context
			// switch time stays zero.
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
				occurrence.context_switch_time = occurrence.time_range.Size() - context_switch_statis.removed_context_switch_time;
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
			if (detailed)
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
				OutputLog<L"            Regex:<{:}>, Merged Event(s):<{}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>">(
					printer,
					event_name,
					statistic.event_ids.size(),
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

		// The statistics which are merged by the count of the occurrences inside one game frame: every count keeps how
		// many game frames carry it, the mean of the time which the event took inside those frames, and the frame of that
		// count in which the event took the most time.
		if (detailed && !statistic.frame_count_statistics.empty())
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
		if (detailed)
		{
			row.Text(u8"MedianD_ms");
			row.Text(u8"StdD_ms");
		}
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
				if (detailed)
				{
					row.Milliseconds(statistic->median_duration);
					row.Milliseconds(statistic->duration_standard_deviation);
				}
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
		// printing the CS column as if the thread was always on the CPU.
		if (!context_switch_streamer.HasContextSwitchEvent())
		{
			OutputNoContextSwitchEventNote(printer);
		}

		OutputLog<L"    (D: Duration; E: Exclude; CS: Context Switch; TR: Time Range; TName: Thread Name)">(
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
