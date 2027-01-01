module;

#include <cassert>
#include <cmath>

module UEBabyPramInsightFilterFlameGraph;

import UEBabyPramInsightFilterFlameGraph;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserDefaultThreadTimeLine;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	namespace
	{
		// Append the name of one frame to the call path of a folded stack line: the delimiter of the format and the
		// characters which would break the line are replaced in the name, so one line always carries one call path.
		void AppendFoldedFrameName(std::u8string& path, std::u8string_view frame_name)
		{
			for (char8_t character : frame_name)
			{
				switch (character)
				{
				case u8';':
					path.push_back(u8':');
					break;
				case u8'\n':
				case u8'\r':
				case u8'\t':
					path.push_back(u8' ');
					break;
				default:
					path.push_back(character);
					break;
				}
			}
		}

		// The weight of one line of the folded stack file, which is the time which the call path took on its own in
		// microseconds, the unit which the flame graph tools read the folded stacks in.
		long long FoldedStackWeight(DurationSec duration)
		{
			return static_cast<long long>(std::llround(duration.count() * 1'000'000.0));
		}
	}

	EventFlameGraphParser::EventFlameGraphParser(Config config)
		: resource(InsightParser::DefaultPoolOptions, config.resource)
		, shared_resource(InsightParser::DefaultPoolOptions, &resource)
		, events_manager(EventSpecManager::Config{ false, &resource })
		, query_mapping(EventQueryMapping::Config{ { std::move(config.query) }, &resource })
		, query_text(std::move(config.query_text))
		, max_view_count(config.max_view_count)
		, view_buffer_limit(GetTopNBufferLimit(config.max_view_count))
		, folded_stack_path(std::move(config.folded_stack_path))
	{
		// The query is built and checked by the creator of the config, so the parser only takes the one
		// which is ready to be analyzed.
		auto queries = query_mapping.GetQueries();
		assert(queries.size() == 1);
		// The synchronous fallback used by tests without a task context keeps one local state.
		task_local_states.resize(1);
	}

	void EventFlameGraphParser::OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name)
	{
		thread_manager.AddThread(thread_id, thread_system_id, thread_name);
		// The thread condition of the query is resolved from the name of the thread once, so the
		// stack tree only looks the thread of the tree up in the query, and IsThreadRequired() is
		// answered from the same ids.
		query_mapping.AddThread(thread_id, thread_system_id, thread_name);
	}

	std::unique_ptr<ThreadTimeLineInterface> EventFlameGraphParser::CreateThreadTimeLine(ThreadID thread_id)
	{
		return std::make_unique<DefaultThreadTimeLine>(thread_id, *this);
	}

	void EventFlameGraphParser::OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line)
	{
		// Every event spec is stored, the name of an event is resolved from the manager when the flame
		// graph is reported, and the events are resolved by the query system as well, so the stack tree
		// is matched by ids instead of by names.
		if (events_manager.AddEvent(id, event_name, file_name, file_line))
		{
			query_mapping.AddEvent(id, event_name);
		}
	}

	void EventFlameGraphParser::OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name)
	{
		// The event of the CPU scope logger carries no file and no line, its name is the only
		// information of the spec. The name is already UTF-8, which is what the matcher needs.
		if (events_manager.AddEvent(id, event_name, {}, 0))
		{
			query_mapping.AddEvent(id, event_name);
		}
	}

	bool EventFlameGraphParser::IsParserRequired(ParserRequireFlag flag) const
	{
		// The event spec carries the name of every event, the metadata carries the spec of the event of
		// the CPU scope logger, and the CPU event carries the stack tree which is aggregated.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::CPU_EVENT;
	}

	bool EventFlameGraphParser::IsThreadRequired(ThreadID thread_id) const
	{
		return query_mapping.IsThreadMatched(thread_id);
	}

	bool EventFlameGraphParser::IsThreadRequired(ThreadSystemID thread_system_id) const
	{
		// The events which are not carried by the stack tree carry the system thread id of the thread, so
		// the id of the thread is looked up by it first, and a thread which is not discovered yet carries
		// no info which the query could be matched with.
		auto thread_info = thread_manager.GetThreadInfo(thread_system_id);
		if (!thread_info)
		{
			return false;
		}

		return IsThreadRequired(thread_info->thread_id);
	}

	void EventFlameGraphParser::OnCPUStackTree(ThreadCPUEvent& event)
	{
		ThreadCPUEventView event_scope = event;
		if (event_scope.view.empty() || max_view_count == 0)
		{
			return;
		}

		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return;
		}

		// The filter of the report is the top-N of every thread. When the thread statistic already carries its
		// N longest trees, a tree shorter than the shortest committed one can never enter the report, whether its
		// query matches or not, so it is left to the timeline to reuse without taking the asynchronous queue. The
		// threshold only grows as longer trees are committed, so a stale threshold can only let more trees through.
		DurationSec committed_threshold = DurationSec::zero();
		{
			std::unique_lock directory_lock(statistics_directory_mutex, std::try_to_lock);
			if (directory_lock.owns_lock())
			{
				auto found = global_statistics.find(event_scope.thread_id);
				if (found != global_statistics.end() && found->second)
				{
					std::shared_lock entry_lock(*found->second->mutex, std::try_to_lock);
					if (entry_lock.owns_lock())
					{
						committed_threshold = found->second->min_view_duration;
					}
				}
			}
		}
		if (time_range->Size() < committed_threshold)
		{
			return;
		}

		// Without a task context the tree is processed by the parse thread, which is what the tests use.
		if (task_context == nullptr)
		{
			if (ProcessEventTree(event, 0) && task_local_states[0].sample_count >= local_sample_merge_threshold)
			{
				MergeLocalStatistics(0, false);
			}
			return;
		}

		// Replace the parsed tree with a recycled empty tree, so the timeline can fill the next one without
		// allocating its storage again.
		ThreadCPUEvent replacement;
		{
			std::lock_guard lock(reused_mutex);
			if (!reused_event_storage.empty())
			{
				replacement = std::move(reused_event_storage.back());
				reused_event_storage.pop_back();
			}
		}

		// Bound the pending tree queue and leave memory for the matching tasks to drain it.
		std::size_t const max_pending_event_count = pending_event_queue_multiplier * matching_task_count;
		while (pending_event_count.load(std::memory_order_acquire) >= max_pending_event_count
			&& running_matching_task_count.load(std::memory_order_acquire) != 0)
		{
			CpuPause();
		}
		bool notify_consumer = false;
		{
			std::lock_guard lock(event_view_mutex);
			pending_event_storage.push_back(std::move(event));
			notify_consumer = pending_event_storage.size() == 1;
			pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
		}
		if (notify_consumer)
		{
			event_view_cv.notify_one();
		}

		event = std::move(replacement);
	}

	void EventFlameGraphParser::Finish()
	{
		Parser::Finish();

		if (task_context != nullptr)
		{
			{
				std::lock_guard lock(event_view_mutex);
				stop_async.store(true, std::memory_order_release);
			}
			event_view_cv.notify_all();
			while (running_matching_task_count.load(std::memory_order_acquire) != 0)
			{
				std::this_thread::yield();
			}
		}

		// A context which refused every task leaves the queue on this thread; drain it here as well so no matched
		// tree is lost.
		for (;;)
		{
			ThreadCPUEvent event_storage;
			{
				std::lock_guard lock(event_view_mutex);
				if (pending_event_storage.empty())
				{
					break;
				}

				event_storage = std::move(pending_event_storage.front());
				pending_event_storage.pop_front();
				pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
			}

			ProcessEventTree(event_storage, 0);
			{
				std::lock_guard lock(reused_mutex);
				if (!event_storage.events.empty())
				{
					reused_event_storage.push_back(std::move(event_storage));
				}
			}
		}

		// Every matching task merged its local statistics on retire; this also covers the synchronous fallback
		// and a task which the context refused to run.
		for (std::size_t task_index = 0; task_index < task_local_states.size(); ++task_index)
		{
			MergeLocalStatistics(task_index, true);
		}

		BuildThreadGraphs();
	}

	bool EventFlameGraphParser::ProcessEventTree(ThreadCPUEvent& event, std::size_t task_index)
	{
		auto query_lock = query_mapping.AcquireReadLock();
		return ProcessEventTreeWithReadLock(event, task_index);
	}

	bool EventFlameGraphParser::ProcessEventTreeWithReadLock(ThreadCPUEvent& event, std::size_t task_index)
	{
		ThreadCPUEventView event_scope = event;
		if (event_scope.view.empty() || max_view_count == 0)
		{
			return false;
		}

		auto matched_query = query_mapping.FindMatchedQueryUnlocked(event_scope);
		if (!matched_query)
		{
			return false;
		}

		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return false;
		}

		if (!query_mapping.IsTreeInsideTimeUnlocked(*matched_query, *time_range))
		{
			return false;
		}

		auto& state = task_local_states[task_index];
		auto [statistic_iterator, inserted] = state.statistics.try_emplace(
			event_scope.thread_id,
			&shared_resource
		);
		auto& statistic = statistic_iterator->second;
		if (inserted)
		{
			// Reuse the global top-N threshold when it is already known, so the first local buffers of this task do
			// not copy trees which the global thread statistic can never keep.
			std::unique_lock directory_lock(statistics_directory_mutex, std::try_to_lock);
			if (directory_lock.owns_lock())
			{
				auto found = global_statistics.find(event_scope.thread_id);
				if (found != global_statistics.end())
				{
					std::shared_lock entry_lock(*found->second->mutex, std::try_to_lock);
					if (entry_lock.owns_lock())
					{
						statistic.min_view_duration = found->second->min_view_duration;
					}
				}
			}
		}
		AddStoredView(statistic, event, time_range->Size());
		state.sample_count += 1;
		return true;
	}

	void EventFlameGraphParser::AddStoredView(ThreadStatistic& statistic, ThreadCPUEvent& event, DurationSec duration)
	{
		if (duration < statistic.min_view_duration)
		{
			return;
		}

		auto& stored_view = statistic.stored_views.emplace_back(std::move(event));
		stored_view.duration = duration;
		if (statistic.stored_views.size() > view_buffer_limit)
		{
			statistic.min_view_duration = SortAndTrimTopN(
				statistic.stored_views,
				max_view_count,
				[](StoredView const& item) { return item.duration; }
			);
		}
	}

	void EventFlameGraphParser::MergeThreadStatistic(ThreadStatistic& target, ThreadStatistic& source)
	{
		for (auto& stored_view : source.stored_views)
		{
			target.stored_views.push_back(std::move(stored_view));
		}
		source.stored_views.clear();

		if (target.stored_views.size() >= max_view_count)
		{
			target.min_view_duration = SortAndTrimTopN(
				target.stored_views,
				max_view_count,
				[](StoredView const& item) { return item.duration; }
			);
		}
		else if (target.stored_views.empty())
		{
			target.min_view_duration = DurationSec::zero();
		}
		source.min_view_duration = target.min_view_duration;
	}

	bool EventFlameGraphParser::MergeLocalStatistics(std::size_t task_index, bool blocking)
	{
		if (task_index >= task_local_states.size())
		{
			return true;
		}

		auto& state = task_local_states[task_index];
		auto& local_statistics = state.statistics;
		bool has_pending = false;
		for (auto const& [thread_id, statistic] : local_statistics)
		{
			if (!statistic.stored_views.empty())
			{
				has_pending = true;
				break;
			}
		}
		if (!has_pending)
		{
			state.sample_count = 0;
			return true;
		}

		struct PendingMerge
		{
			ThreadID thread_id;
			ThreadStatistic* target;
			ThreadStatistic* source;
		};
		std::vector<PendingMerge> merges;
		merges.reserve(local_statistics.size());

		{
			// The directory lock only guards the lookup and the creation of the per-thread statistics.
			std::unique_lock directory_lock(statistics_directory_mutex, std::defer_lock);
			if (blocking)
			{
				directory_lock.lock();
			}
			else if (!directory_lock.try_lock())
			{
				return false;
			}

			for (auto& [thread_id, source] : local_statistics)
			{
				if (source.stored_views.empty())
				{
					continue;
				}

				auto found = global_statistics.find(thread_id);
				if (found == global_statistics.end())
				{
					auto target = std::make_unique<ThreadStatistic>(&shared_resource);
					found = global_statistics.emplace(thread_id, std::move(target)).first;
				}
				merges.push_back(PendingMerge{ thread_id, found->second.get(), &source });
			}
		}

		for (auto& merge : merges)
		{
			std::unique_lock entry_lock(*merge.target->mutex, std::defer_lock);
			if (blocking)
			{
				entry_lock.lock();
			}
			else if (!entry_lock.try_lock())
			{
				continue;
			}

			MergeThreadStatistic(*merge.target, *merge.source);
		}

		for (auto const& [thread_id, statistic] : local_statistics)
		{
			if (!statistic.stored_views.empty())
			{
				state.sample_count = local_sample_merge_threshold;
				return false;
			}
		}
		{
			state.sample_count = 0;
			return true;
		}
	}

	void EventFlameGraphParser::RetireMatchingTask()
	{
		running_matching_task_count.fetch_sub(1);
	}

	void EventFlameGraphParser::OnTaskContext(Potato::Task::Context& context)
	{
		task_context = &context;

		std::size_t const suggest_thread_count = Potato::Task::Context::GetSuggestThreadCount();
		std::size_t const thread_count = std::clamp<std::size_t>(
			suggest_thread_count > 2 ? suggest_thread_count - 2 : 0,
			2,
			max_worker_thread_count
		);
		std::size_t const l1_task_count = (thread_count - 2) / 2;
		std::size_t const l2_task_count = thread_count - 2 - l1_task_count;
		std::size_t const stage_task_count = 1 + l1_task_count + l2_task_count;

		context.CreateThreads(thread_count - 1);
		worker_thread_count = thread_count;
		matching_task_count = stage_task_count;
		stop_async = false;
		running_matching_task_count = matching_task_count;

		task_local_states.clear();
		task_local_states.resize(matching_task_count);
		global_statistics.clear();
		thread_graphs.clear();
		async_nodes.clear();
		async_nodes.reserve(matching_task_count);

		for (std::size_t task_index = 0; task_index < matching_task_count; ++task_index)
		{
			async_nodes.push_back(context.CreateLambdaNodeWithSelf(
				[this, task_index](Potato::Task::Context& task_context, Potato::Task::Node::Parameter& param, Potato::Task::Node& node) mutable
				{
					AsyncMatchingFunction(task_index, task_context, param, node);
				}
			));
		}

		for (std::size_t task_index = 0; task_index < async_nodes.size(); ++task_index)
		{
			if (!context.Commit(*async_nodes[task_index]))
			{
				RetireMatchingTask();
			}
		}
	}

	void EventFlameGraphParser::AsyncMatchingFunction(std::size_t task_index, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self)
	{
		std::vector<ThreadCPUEvent> batch;
		batch.reserve(event_batch_size);

		for (;;)
		{
			batch.clear();
			{
				std::unique_lock lock(event_view_mutex);
				while (pending_event_storage.empty() && !stop_async.load(std::memory_order_acquire))
				{
					event_view_cv.wait_for(lock, std::chrono::milliseconds{ 1 });
				}
				while (batch.size() < event_batch_size && !pending_event_storage.empty())
				{
					batch.emplace_back(std::move(pending_event_storage.front()));
					pending_event_storage.pop_front();
				}
				pending_event_count.store(pending_event_storage.size(), std::memory_order_release);
			}
			if (batch.empty())
			{
				break;
			}

			bool has_sample = false;
			{
				auto query_lock = query_mapping.AcquireReadLock();
				for (auto& event_storage : batch)
				{
					has_sample = ProcessEventTreeWithReadLock(event_storage, task_index) || has_sample;
				}
			}
			{
				std::lock_guard lock(reused_mutex);
				for (auto& event_storage : batch)
				{
					if (!event_storage.events.empty())
					{
						reused_event_storage.push_back(std::move(event_storage));
					}
				}
			}

			if (
				has_sample
				&& task_local_states[task_index].sample_count >= local_sample_merge_threshold
				)
			{
				MergeLocalStatistics(task_index, false);
			}
		}

		(void)context;
		(void)param;
		(void)self;
		MergeLocalStatistics(task_index, true);
		RetireMatchingTask();
	}

	void EventFlameGraphParser::BuildThreadGraphs()
	{
		thread_graphs.clear();
		if (global_statistics.empty())
		{
			return;
		}

		struct PendingGraph
		{
			ThreadID thread_id;
			std::string thread_name;
			ThreadStatistic* statistic = nullptr;
		};
		std::vector<PendingGraph> pending;
		pending.reserve(global_statistics.size());

		for (auto& [thread_id, statistic] : global_statistics)
		{
			if (!statistic || statistic->stored_views.empty())
			{
				continue;
			}

			if (statistic->stored_views.size() > max_view_count)
			{
				statistic->min_view_duration = SortAndTrimTopN(
					statistic->stored_views,
					max_view_count,
					[](StoredView const& item) { return item.duration; }
				);
			}

			std::string thread_name;
			if (auto thread_info = thread_manager.GetThreadInfo(thread_id); thread_info && !thread_info->thread_name.empty())
			{
				thread_name = thread_info->thread_name;
			}
			else {
				thread_name = "<Unknow>";
			}

			pending.push_back(PendingGraph{ thread_id, std::move(thread_name), statistic.get() });
		}

		if (pending.empty())
		{
			return;
		}

		thread_graphs.reserve(pending.size());
		for (auto& item : pending)
		{
			thread_graphs.emplace_back(item.thread_id, std::move(item.thread_name), &shared_resource);
		}

		RunParallelChunks(
			task_context,
			worker_thread_count,
			pending.size(),
			[&](std::size_t begin, std::size_t end)
			{
				for (std::size_t index = begin; index < end; ++index)
				{
					auto& graph = thread_graphs[index];
					graph.nodes.emplace_back(&shared_resource);
					for (auto& stored_view : pending[index].statistic->stored_views)
					{
						AggregateStackTree(graph, stored_view.storage);
					}

					for (auto child_index : graph.nodes[0].children)
					{
						graph.total_duration += graph.nodes[child_index].total_duration;
					}
				}
			}
		);

		std::sort(thread_graphs.begin(), thread_graphs.end(), [](ThreadFlameGraph const& left, ThreadFlameGraph const& right) {
			if (left.total_duration != right.total_duration)
			{
				return left.total_duration > right.total_duration;
			}
			return left.thread_id.id < right.thread_id.id;
		});
	}

	void EventFlameGraphParser::AggregateStackTree(ThreadFlameGraph& graph, ThreadCPUEventView event_scope)
	{
		auto& nodes = graph.nodes;

		// The events which the graph is built from, in the order of the call: every match of the chain element is
		// aggregated with its whole subtree, and an event which is already a part of a reported subtree is only
		// counted once, so a match which is nested inside another match is never counted twice. The depth of an
		// event is its level in the graph, which is compressed when the ancestors which the query did not match are
		// left out.
		std::vector<ThreadCPUEventView::EventView> reported_events;

		struct CapturedGroup
		{
			std::vector<ThreadCPUEventView::EventView> captured;
		};

		std::vector<CapturedGroup> groups;

		// The mapping reports the matches when they end, so the matches of a subtree are the tail of the buffer when
		// the event which contains them is reported: the nested matches are already a part of the subtree of the outer
		// match, so they are popped and only the outermost matches are aggregated, which is what keeps a broad element
		// like '%' from creating one group per event.
		std::vector<ThreadCPUEventView::EventView> outermost_matches;
		std::vector<ThreadCPUEventView::EventStackEntry> find_stack(event_scope.max_depth + 1);
		query_mapping.ForEachMatchedEvent(event_scope, find_stack, [&outermost_matches](EventQueryMapping::EventMatch const& match)
		{
			while (
				!outermost_matches.empty()
				&& match.event_view.index_range.IsContainsOrEqual(outermost_matches.back().index_range)
				)
			{
				outermost_matches.pop_back();
			}

			outermost_matches.push_back(match.event_view);
		});

		for (auto const& view : outermost_matches)
		{
			auto& group = groups.emplace_back();
			group.captured.push_back(view);
		}

		// Whether the event at the index of the stack tree is already a part of the graph. The subtree of a
		// match is reported by the first match which carries it.
		std::vector<bool> is_added(event_scope.view.size(), false);

		auto append_event = [&reported_events, &is_added](ThreadCPUEventView::EventView view, std::size_t depth)
		{
			std::size_t begin = view.index_range.Begin();
			if (begin >= is_added.size() || is_added[begin])
			{
				return;
			}

			is_added[begin] = true;
			view.depth = depth;
			reported_events.push_back(view);
		};

		for (auto const& group : groups)
		{
			assert(!group.captured.empty());

			for (std::size_t capture_index = 0; capture_index < group.captured.size(); ++capture_index)
			{
				append_event(group.captured[capture_index], capture_index + 1);
			}

			// The whole subtree of the last captured event is aggregated under it, the depth of an event
			// is shifted so that the child of the last captured event is the next level of the graph.
			auto const& last_captured = group.captured.back();
			std::size_t last_captured_depth = group.captured.size();
			std::size_t offset = last_captured.index_range.Begin() + 1;
			while (offset < last_captured.index_range.End())
			{
				auto descendant = event_scope.FindNextEvent({}, { offset, last_captured.index_range.End() });
				if (!descendant)
				{
					break;
				}

				append_event(descendant, last_captured_depth + (descendant.depth - last_captured.depth));
				offset = descendant.index_range.Begin() + 1;
			}
		}

		// The current call path: the depth of every level and the index of its node. The events are
		// stored in the call order, so an event is a child of the event which is above it.
		std::vector<std::pair<std::size_t, std::size_t>> path;

		for (auto const& current : reported_events)
		{
			while (!path.empty() && path.back().first >= current.depth)
			{
				path.pop_back();
			}

			std::size_t parent_index = path.empty() ? 0 : path.back().second;

			std::size_t child_index = std::numeric_limits<std::size_t>::max();
			for (auto index : nodes[parent_index].children)
			{
				if (nodes[index].event_id == current.event_id)
				{
					child_index = index;
					break;
				}
			}

			if (child_index == std::numeric_limits<std::size_t>::max())
			{
				child_index = nodes.size();
				nodes.emplace_back(&shared_resource);
				nodes[child_index].event_id = current.event_id;
				nodes[parent_index].children.push_back(child_index);
			}

			// The inclusive time of the call path is the duration of the event, which is the time from
			// its beginning to the end of its subtree.
			nodes[child_index].total_duration += current.time_range.Size();

			path.emplace_back(current.depth, child_index);
		}
	}

	bool EventFlameGraphParser::WriteFoldedStack() const
	{
		assert(folded_stack_path.has_value());

		// The file is created and its previous content is emptied, the same as the report of -o, so the folded stack
		// file always carries the flame graph of one analysis.
		Potato::Document::DocumentWriter writer{
			*folded_stack_path,
			Potato::Document::DocumentWriter::OpenMode::CREATE_OR_EMPTY
		};

		if (!writer)
		{
			Potato::Log::Log<L"Cannot open the folded stack file <{}>">(folded_stack_path->generic_wstring());
			return false;
		}

		std::u8string content;

		for (auto const& graph : thread_graphs)
		{
			auto const& nodes = graph.nodes;
			std::u8string thread_path;
			thread_path.append(u8"ThreadName:");
			AppendFoldedFrameName(
				thread_path,
				std::u8string_view{
					reinterpret_cast<char8_t const*>(graph.thread_name.data()),
					graph.thread_name.size()
				}
			);
			thread_path.push_back(u8'(');
			std::string thread_id_text = std::format("{}", graph.thread_id.id);
			thread_path.append(
				reinterpret_cast<char8_t const*>(thread_id_text.data()),
				thread_id_text.size()
			);
			thread_path.push_back(u8')');

			// The call paths are visited in the order of the text report, the children of a node are visited from
			// the longest one, so the file of the same trace is always the same.
			std::function<void(std::size_t, std::u8string const&)> write_node =
				[&](std::size_t node_index, std::u8string const& parent_path)
			{
				auto const& node = nodes[node_index];

				std::u8string path = parent_path;
				if (!path.empty())
				{
					path.push_back(u8';');
				}
				AppendFoldedFrameName(path, events_manager.GetEventSpec(node.event_id).name_view);

				// The time which the call path took on its own is the inclusive time of the node without the inclusive
				// time of its children, so the weight of a line is never counted again by another line.
				DurationSec children_duration = DurationSec::zero();

				std::vector<std::size_t> printed_children;
				printed_children.reserve(node.children.size());
				for (auto child_index : node.children)
				{
					printed_children.push_back(child_index);
					children_duration += nodes[child_index].total_duration;
				}

				// A call path which took no time on its own, because all of its time is in its children, carries no
				// line: the format only carries the time of a path, and a line of zero would only widen the graph.
				if (long long weight = FoldedStackWeight(node.total_duration - children_duration); weight > 0)
				{
					std::u8string line = path;
					line.push_back(u8' ');
					std::string encoded_weight = std::format("{}", weight);
					line.append(reinterpret_cast<char8_t const*>(encoded_weight.data()), encoded_weight.size());
					line.push_back(u8'\n');
					content.append(line);
				}

				std::sort(printed_children.begin(), printed_children.end(), [&](std::size_t left, std::size_t right) {
					return nodes[left].total_duration > nodes[right].total_duration;
				});

				for (auto child_index : printed_children)
				{
					write_node(child_index, path);
				}
			};

			// The roots of the flame graph are the roots of the aggregated call paths, every one of them is printed.
			std::vector<std::size_t> printed_roots{ nodes[0].children.begin(), nodes[0].children.end() };
			std::sort(printed_roots.begin(), printed_roots.end(), [&](std::size_t left, std::size_t right) {
				return nodes[left].total_duration > nodes[right].total_duration;
			});

			for (auto root_index : printed_roots)
			{
				write_node(root_index, thread_path);
			}
		}

		writer.Write(std::span<std::byte const>{
			reinterpret_cast<std::byte const*>(content.data()),
			content.size()
		});

		return true;
	}

	bool EventFlameGraphParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		using InsightFilter::OutputLog;

		// The folded stack file is written instead of the text report: every line of it is one call path which the flame
		// graph tools draw, while the report nests the call paths in a text which only a human reads.
		if (folded_stack_path)
		{
			return WriteFoldedStack();
		}

		OutputLog<L"EventFlameGraphParser Output:">(printer);
		OutputLog<L"    (D: Inclusive Duration; Percent: share of matched time)">(
			printer
		);
		OutputLog<L"    Query: <{}>">(printer, std::u8string_view{ query_text });

		for (auto const& graph : thread_graphs)
		{
			std::string thread_name = graph.thread_name;
			OutputLog<L"    ThreadName:<{}>, ThreadID:<{}>, Total:<{:.3f}ms>">(
				printer,
				thread_name,
				graph.thread_id.id,
				graph.total_duration.count() * 1000.0
			);

			if (graph.total_duration.count() <= 0.0)
			{
				continue;
			}

			double total_count = graph.total_duration.count();
			auto const& nodes = graph.nodes;

			// The flame graph is printed with box drawing characters, the children of a node are sorted by
			// the time which they take, so the widest call is the first one, the same as a flame graph.
			std::function<void(std::size_t, std::wstring const&, bool, bool)> print_node =
				[&](std::size_t node_index, std::wstring const& prefix, bool is_last, bool is_root)
			{
				auto const& node = nodes[node_index];

				std::wstring line_prefix;
				if (!is_root)
				{
					line_prefix = prefix + (is_last ? L"\u2514\u2500 " : L"\u251C\u2500 ");
				}

				std::u8string_view event_name = events_manager.GetEventSpec(node.event_id).name_view;
				double percent = node.total_duration.count() / total_count * 100.0;
				OutputLog<L"        {}<{}>, D:<{:.3f}ms>, Percent:<{:.2f}%>">(
					printer,
					line_prefix,
					event_name,
					node.total_duration.count() * 1000.0,
					percent
				);

				// The children are collected first and sorted by their time, so the last one of them carries the
				// corner connector of the printed tree.
				std::vector<std::size_t> printed_children;
				printed_children.reserve(node.children.size());
				for (auto child_index : node.children)
				{
					printed_children.push_back(child_index);
				}

				std::sort(printed_children.begin(), printed_children.end(), [&](std::size_t left, std::size_t right) {
					return nodes[left].total_duration > nodes[right].total_duration;
				});

				std::wstring child_prefix = prefix;
				if (!is_root)
				{
					child_prefix += is_last ? L"   " : L"\u2502  ";
				}

				for (std::size_t child_offset = 0; child_offset < printed_children.size(); ++child_offset)
				{
					bool child_is_last = child_offset + 1 == printed_children.size();
					print_node(printed_children[child_offset], child_prefix, child_is_last, false);
				}
			};

			// The roots of the flame graph are the roots of the aggregated call paths, every one of them is printed.
			std::vector<std::size_t> printed_roots{ nodes[0].children.begin(), nodes[0].children.end() };
			std::sort(printed_roots.begin(), printed_roots.end(), [&](std::size_t left, std::size_t right) {
				return nodes[left].total_duration > nodes[right].total_duration;
			});

			for (auto root_index : printed_roots)
			{
				print_node(root_index, L"", true, true);
			}
		}

		return true;
	}
}
