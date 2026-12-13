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
		, event_statistics(&resource)
		, merged_event_names(&resource)
		, query_matching_context(&resource)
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
		// one listener of the whole trace per thread is enough for the context switch events.
		for (auto const& query : queries)
		{
			if (query.node.matcher == nullptr && query.time_ranges.empty())
			{
				share_context_switch_listener_by_thread = true;
				break;
			}
		}

		// Every query carries one statistic map, the elements allocate from the resource as well.
		event_statistics.reserve(queries.size());
		for (std::size_t index = 0; index < queries.size(); ++index)
		{
			event_statistics.emplace_back();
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
		// The thread condition of every query is resolved from the name of the thread once.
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

		query_mapping.AddEvent(id, event_name);

		// The frame which an event begins is only recorded in the detailed mode, see OnThreadDiscovered.
		if (detailed)
		{
			game_frame_recoder.RecordEvent(id, event_name);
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

		// The frame which an event begins is only recorded in the detailed mode, see OnThreadDiscovered.
		if (detailed)
		{
			game_frame_recoder.RecordEvent(id, event_name);
		}
	}

	bool EventStatisticParser::IsParserRequired(ParserRequireFlag flag) const
	{
		// The names of the events come from the specs and from the metadata, the stack trees carry the timing, and the
		// context switch events carry the time which the thread spent out of the CPU.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::META_DATA
			|| flag == ParserRequireFlag::CPU_EVENT
			|| flag == ParserRequireFlag::CONTEXT_SWITCH;
	}

	bool EventStatisticParser::IsThreadRequired(ThreadID thread_id) const
	{
		// A query which carries no thread condition counts every thread, so a thread which no query matches carries no
		// event which has to be counted. The game thread is analyzed as well in the detailed mode, because the frames
		// which the occurrences are grouped by are its stack trees.
		return query_mapping.IsThreadMatched(thread_id)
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
		if (!thread_info || !query_mapping.IsThreadMatched(thread_info->thread_id))
		{
			return;
		}

		context_switch_streamer.AddContextSwitchEvent(thread_id, core_name, duration);
	}

	void EventStatisticParser::OnCPUStackTree(ThreadCPUEventView event_scope)
	{
		// The frames of the game thread are only collected in the detailed mode, because the game frame statistics of
		// the occurrences are their only reader.
		if (detailed)
		{
			game_frame_recoder.OnCPUStackTree(event_scope);
		}

		// Collapse the matches of the tree into the occurrences which have to be counted, and accumulate them.
		MatchOccurrences(event_scope, query_mapping, query_matching_context, matched_occurrences);
		CollectStatistics(event_scope, matched_occurrences);
	}

	void EventStatisticParser::MatchOccurrences(
		ThreadCPUEventView event_scope,
		EventQueryMapping const& query_mapping,
		QueryMatchingContext& context,
		std::pmr::vector<Occurrence>& matched_occurrences
	)
	{
		// The query system has already filtered the thread, the time and the P and the C condition, so every match is
		// an occurrence which the query counts. The walk reports the matches of one query together and the events of the
		// tree in postorder, which is what the candidate buffer is for:
		//
		// - A merged query replaces every nested match with the outer one, so the nested matches are dropped from the
		//   tail of the candidate buffer when the outer event is reported.
		// - A non-merged query counts one occurrence of an event id, so a match which carries a same-id ancestor only
		//   waits in the buffer until the ancestor drops it; it is a real occurrence when the ancestor is not a match.
		auto& candidate_occurrences = context.candidate_occurrences;
		candidate_occurrences.clear();
		matched_occurrences.clear();

		// The stack of the query walk is the scratch storage of the context, it is sized for this tree.
		context.find_stack.resize(event_scope.max_depth + 1);

		std::size_t current_query_index = std::numeric_limits<std::size_t>::max();

		auto append_candidates = [&]()
		{
			matched_occurrences.insert(
				matched_occurrences.end(),
				std::make_move_iterator(candidate_occurrences.begin()),
				std::make_move_iterator(candidate_occurrences.end())
			);
			candidate_occurrences.clear();
		};

		query_mapping.ForEachMatchedEvent(event_scope, context.find_stack, [&](EventQueryMapping::EventMatch const& match) {
			// The matches of one query are visited together, so the candidates of the previous query are complete when
			// the query changes.
			if (match.query_index != current_query_index)
			{
				append_candidates();
				current_query_index = match.query_index;
			}

			if (match.is_merged)
			{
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

				candidate_occurrences.push_back(Occurrence{ match.event_view, match.query_index });
				return;
			}

			// A same-id nested match is the recursive call which this event replaces.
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

			// A same-id ancestor replaces this match later, so the match only waits in the buffer. A match without such
			// an ancestor is an occurrence now, it is never compared again.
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
	}

	void EventStatisticParser::CollectStatistics(ThreadCPUEventView event_scope, std::span<Occurrence const> matched_occurrences)
	{
		// The listener is created once for every thread when a query matches every event without a time condition, and
		// once for every stack tree otherwise, so the events of the thread are collected once instead of once per
		// occurrence.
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

		// The exclude time of an occurrence is the time of its subtree without the time of its child events.
		for (auto const& occurrence : matched_occurrences)
		{
			DurationSec exclude_time = DurationSec::zero();
			if (auto exclude_statistic = event_scope.GetExcludeTime(occurrence.event_view); exclude_statistic)
			{
				exclude_time = exclude_statistic->active_time;
			}

			// An event whose spec is not discovered carries no name, so it is not counted.
			EventStatistic* statistic = GetEventStatistic(occurrence.query_index, occurrence.event_view.event_id);
			if (statistic == nullptr)
			{
				continue;
			}

			RecordEventOccurrence(event_scope, occurrence.event_view, exclude_time, *statistic, context_switch_listener);
		}
	}

	EventStatisticParser::EventStatistic* EventStatisticParser::GetEventStatistic(std::size_t query_index, EventID id)
	{
		auto const& query = query_mapping.GetQueries()[query_index];
		auto& statistics = event_statistics[query_index];

		// A merged element keys the single name of the query, so every id of it lands in the same statistic. Any other
		// element keys the name which the event manager stores for the id.
		std::u8string_view event_name;
		if (IsMergedKind(query.node.kind))
		{
			event_name = merged_event_names[query_index];
		}
		else {
			auto event_spec = events_manager.GetEventSpec(id);
			if (!event_spec || event_spec.name_view.empty())
			{
				return nullptr;
			}
			event_name = event_spec.name_view;
		}

		// The statistic is created once per name and kept by a shared pointer, so the map never moves it while the
		// trees are analyzed.
		auto found = statistics.find(event_name);
		if (found == statistics.end())
		{
			found = statistics.emplace(
				event_name,
				std::allocate_shared<EventStatistic>(std::pmr::polymorphic_allocator<EventStatistic>{ &resource }, &resource)
			).first;
		}

		return found->second.get();
	}

	void EventStatisticParser::RecordEventOccurrence(
		ThreadCPUEventView event_scope,
		ThreadCPUEventView::EventView event_view,
		DurationSec exclude_time,
		EventStatistic& statistic,
		std::shared_ptr<ContextSwitchStreamer::Listener> const& context_switch_listener
	)
	{
		DurationSec duration = event_view.time_range.Size();

		// Accumulate the occurrence into the statistic of its name.
		++statistic.count;
		statistic.total_duration += duration;
		statistic.total_exclude_time += exclude_time;
		if (detailed)
		{
			// The durations and the time ranges are only collected for the detailed statistics.
			statistic.durations.push_back(duration);
			statistic.occurrence_time_ranges.push_back(event_view.time_range);
		}

		if (top_count == 0)
		{
			return;
		}

		// An occurrence which is shorter than the shortest buffered one can not be one of the longest occurrences, so
		// it is dropped without creating its listener. The shortest is 0 while the buffer has never been sorted.
		if (duration < statistic.min_top_occurrence_duration)
		{
			return;
		}

		// Keep the buffered top N longest occurrences, the buffer is only sorted when it is over its limit.
		auto& occurrence = statistic.top_occurrences.emplace_back();
		occurrence.time_range = event_view.time_range;
		occurrence.depth = event_view.depth;
		occurrence.exclude_time = exclude_time;
		occurrence.thread_id = event_scope.thread_id;

		// The listener of the stack tree which the occurrence is in is the source of its context switch time.
		occurrence.context_switch_listener = context_switch_listener;

		// The sort keeps the longest top_count occurrences, and the shortest of the kept ones is what the occurrences
		// which follow are compared with.
		if (statistic.top_occurrences.size() > top_occurrence_buffer_limit)
		{
			statistic.min_top_occurrence_duration = SortAndTrimTopN(
				statistic.top_occurrences,
				top_count,
				[](TopEventOccurrence const& item) { return item.time_range.Size(); }
			);
		}
	}

	void EventStatisticParser::AllAnalyzeDone()
	{
		Parser::AllAnalyzeDone();

		// The whole trace is analyzed, so the block which is still being written by the streamer is completed and
		// given to the listeners of the occurrences, which makes them carry the last events of the trace as well.
		context_switch_streamer.Flush();

		// Nothing is merged by name here: every occurrence is accumulated into the statistic of the name of its event
		// while the stack trees are analyzed, so only the values which are built from the whole count are built now.
		for (auto& statistics : event_statistics)
		{
			for (auto& entry : statistics)
			{
				EventStatistic& statistic = *entry.second;

				// The buffer is only sorted when it is over its limit, so it is cut to top_count here.
				if (statistic.top_occurrences.size() > top_count)
				{
					SortAndTrimTopN(
						statistic.top_occurrences,
						top_count,
						[](TopEventOccurrence const& item) { return item.time_range.Size(); }
					);
				}

				// The durations are sorted first, so the median is the middle one for an odd count and the mean of the
				// two middle ones for an even count.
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

					// The frames are complete now, and the histogram is built from the sorted durations.
					BuildFrameStatistic(statistic);
					BuildDurationDistribution(statistic);
				}

				// The context switch events are complete now, so an occurrence reads the time which its thread spent
				// out of the CPU from its listener. A range without a collected context switch event is active in the
				// whole range, so its context switch time stays zero.
				for (auto& occurrence : statistic.top_occurrences)
				{
					auto get_context_switch_statis = [&](Potato::Misc::IndexSpan<DurationSec> time_range)
					{
						if (occurrence.context_switch_listener)
						{
							return occurrence.context_switch_listener->GetContextSwitchStatis(time_range);
						}

						return ContextSwitchStreamer::Listener::Statis{ time_range.Size(), 0 };
					};

					auto context_switch_statis = get_context_switch_statis(occurrence.time_range);
					occurrence.context_switch_time = occurrence.time_range.Size() - context_switch_statis.removed_context_switch_time;
				}

				// Report the longest occurrence first.
				std::sort(statistic.top_occurrences.begin(), statistic.top_occurrences.end(), [](TopEventOccurrence const& left, TopEventOccurrence const& right) {
					return left.time_range.Size() > right.time_range.Size();
					});
			}
		}
	}

	void EventStatisticParser::OnTaskContext(Potato::Task::Context& context)
	{
		std::size_t sub_task_count = 1;
		std::size_t suggest_thread_count = 0;
		if (Potato::Task::Context::GetSuggestThreadCount() > 2)
		{
			suggest_thread_count = Potato::Task::Context::GetSuggestThreadCount() - 2;
			if (suggest_thread_count > 2)
			{
				sub_task_count = suggest_thread_count - 1;
			}
		}

		if (suggest_thread_count != 0)
		{
			context.CreateThreads(suggest_thread_count);
		}
		
		auto node2 = context.CreateLambdaNodeWithSelf([this](Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& node) mutable {
			AsyncOrrcuenceFunction(context, param, node);
			});

		for (std::size_t i = 0; i < sub_task_count; ++i)
		{
			auto node1 = context.CreateLambdaNodeWithSelf([this, walk_context = QueryMatchingContext{}](Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& node) mutable {
				AsyncQueryMatchingFunction(walk_context, context, param, node);
				});

			Potato::Task::Node::Parameter parameter;

			if (i != 0)
			{
				parameter.trigger_time = Potato::Task::TimeT::now() + std::chrono::milliseconds{1};
			}

			context.Commit(*node1, parameter);
			context.Commit(*node2, parameter);
		}
	}

	void EventStatisticParser::AsyncOrrcuenceFunction(Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self)
	{

	}

	void EventStatisticParser::AsyncQueryMatchingFunction(QueryMatchingContext& walk_context, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self)
	{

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
			// The frame of an occurrence is the one which carries its beginning; a point before the begin of the
			// located frame belongs to no frame.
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

		// The frames are merged by the count of the occurrences which they carry.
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

				// Every count keeps the frame of that count in which the event took the most time.
				if (frame_record.total_duration > find->longest_frame_duration)
				{
					find->longest_frame_duration = frame_record.total_duration;
					find->longest_frame_time_range = game_frame_recoder.GetFrameTimeRange(frame_index);
				}
			}
		}

		// The sum of the time of a count is averaged by the count of the frames which carry it.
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
				OutputLog<L"            Regex:<{:}>, Count:<{}>, Total D:<{:.3f}ms>, Mean D:<{:.3f}ms>, Median D:<{:.3f}ms>, Std D:<{:.3f}ms>, Total E:<{:.3f}ms>, Mean E:<{:.3f}ms>">(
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

		// The statistics which are merged by the count of the occurrences inside one game frame.
		if (detailed && !statistic.frame_count_statistics.empty())
		{
			OutputLog<L"                GameFrame Statistics:">(printer);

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
				if (entry.second->count != 0)
				{
					statistics.emplace_back(entry.first, entry.second.get());
				}
			}

			std::sort(statistics.begin(), statistics.end(), [](auto const& left, auto const& right) {
				if (left.second->total_duration != right.second->total_duration)
				{
					return left.second->total_duration > right.second->total_duration;
				}
				return left.first < right.first;
			});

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
			// The query is printed with the delimiters of the grammar, so it can be used as an input query again.
			std::wstring header = std::format(L"    Query <{}>:", query_index);
			header += L' ';
			header += FormatQueryText(query_index);

			OutputLog<L"{}">(printer, header);

			// The values of the map of the query, keyed by the name of the event.
			auto const& statistics = event_statistics[query_index];

			std::size_t counted_event_count = 0;
			for (auto const& entry : statistics)
			{
				if (entry.second->count != 0)
				{
					++counted_event_count;
				}
			}

			if (counted_event_count == 0)
			{
				continue;
			}

			OutputLog<L"        <{}> Event(s):">(printer, counted_event_count);

			bool is_merged = IsMergedKind(queries[query_index].node.kind);
			for (auto const& entry : statistics)
			{
				PrintEventStatistic(printer, *entry.second, entry.first, is_merged);
			}
		}

		return true;
	}
}
