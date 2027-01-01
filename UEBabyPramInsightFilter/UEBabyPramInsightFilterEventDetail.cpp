module;

#include <cassert>

module UEBabyPramInsightFilterEventDetail;

import UEBabyPramInsightFilterEventDetail;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserDefaultThreadTimeLine;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	EventDetailParser::EventDetailParser(Config config)
		: resource(InsightParser::DefaultPoolOptions, config.resource)
		, context_switch_event_list(ContextSwitchEventList::Config{ &resource, 3, DurationSec{ 1 }, 10 })
		, events_manager(EventSpecManager::Config{ false, &resource })
		, query_mapping(EventQueryMapping::Config{ { std::move(config.query) }, &resource })
		, stored_views(&resource)
		, query_text(std::move(config.query_text))
		, max_view_count(config.max_view_count)
		, view_buffer_limit(GetTopNBufferLimit(config.max_view_count))
		, min_view_duration(DurationSec::zero())
		, max_node_count(config.max_node_count)
		, max_depth(config.max_depth)
		, filter_matched_events(config.filter_matched_events)
	{
		// The query is built and checked by the creator of the config, so the parser only takes the one
		// which is ready to be analyzed.
		auto queries = query_mapping.GetQueries();
		assert(queries.size() == 1);
	}

	void EventDetailParser::OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name)
	{
		thread_manager.AddThread(thread_id, thread_system_id, thread_name);
		// The thread condition of the query is resolved from the name of the thread once, so the
		// stack tree only looks the thread of the tree up in the query, and IsThreadRequired() is
		// answered from the same ids.
		query_mapping.AddThread(thread_id, thread_system_id, thread_name);
	}

	std::unique_ptr<ThreadTimeLineInterface> EventDetailParser::CreateThreadTimeLine(ThreadID thread_id)
	{
		return std::make_unique<DefaultThreadTimeLine>(thread_id, *this);
	}

	void EventDetailParser::OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line)
	{
		// Every event spec is stored, the name of an event is resolved from the manager when a saved
		// view is reported, and the events are resolved by the query system as well, so the stack tree
		// is matched by ids instead of by names.
		if (events_manager.AddEvent(id, event_name, file_name, file_line))
		{
			query_mapping.AddEvent(id, event_name);
		}
	}

	void EventDetailParser::OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name)
	{
		// The event of the CPU scope logger carries no file and no line, its name is the only
		// information of the spec. The name is already UTF-8, which is what the matcher needs.
		if (events_manager.AddEvent(id, event_name, {}, 0))
		{
			query_mapping.AddEvent(id, event_name);
		}
	}

	bool EventDetailParser::IsParserRequired(ParserRequireFlag flag) const
	{
		// The event spec carries the name of every event, the metadata carries the spec of the event of
		// the CPU scope logger, the CPU event carries the stack tree which is saved, and the context
		// switch event carries the time which the thread spent off the CPU.
		return flag == ParserRequireFlag::EVENT_SPEC
			|| flag == ParserRequireFlag::META_DATA
			|| flag == ParserRequireFlag::CPU_EVENT
			|| flag == ParserRequireFlag::CONTEXT_SWITCH;
	}

	bool EventDetailParser::IsThreadRequired(ThreadID thread_id) const
	{
		return query_mapping.IsThreadMatched(thread_id);
	}

	bool EventDetailParser::IsThreadRequired(ThreadSystemID thread_system_id) const
	{
		// The events which are not carried by the stack tree carry the system thread id of the thread, ex: the
		// context switch event, so the id of the thread is looked up by it first, and a thread which is not
		// discovered yet carries no info which the query could be matched with.
		auto thread_info = thread_manager.GetThreadInfo(thread_system_id);
		if (!thread_info)
		{
			return false;
		}

		// The thread of the stack tree is resolved by the id of the thread, so the rest of the answer is the same as
		// the answer of the thread id.
		return IsThreadRequired(thread_info->thread_id);
	}

	void EventDetailParser::ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration)
	{
		// The context switch events are only stored for the threads which the query counts, so an event of a
		// thread which is not discovered yet, or which the query does not count, carries no time which is read.
		auto thread_info = thread_manager.GetThreadInfo(thread_id);
		if (!thread_info || !query_mapping.IsThreadMatched(thread_info->thread_id))
		{
			return;
		}

		context_switch_event_list.AddContextSwitchEvent(thread_id, core_name, duration);
	}

	void EventDetailParser::OnCPUStackTree(ThreadCPUEvent& event)
	{
		ThreadCPUEventView event_scope = event;
		if (max_view_count == 0)
		{
			return;
		}

		// The query system has already filtered the thread and the time of the query, and it tells whether the chain
		// element of the query matches an event of the tree whose P and C conditions are satisfied, which is what the
		// tree is kept by. The judge stops at the first match instead of enumerating every match of the tree.
		//
		// The report of this parser is a whole tree, so the tree itself is the event which the time condition is
		// applied to: a [begin, end] range keeps the tree only when it contains the whole tree, while a (begin, end)
		// range keeps the trees which it overlaps, which is the same condition as the one the collected occurrences
		// are selected by.
		auto matched_query = query_mapping.FindMatchedQuery(event_scope);
		if (!matched_query)
		{
			return;
		}

		auto time_range = event_scope.GetTimeRange();
		if (!time_range)
		{
			return;
		}

		if (auto queries = query_mapping.GetQueries(); *matched_query < queries.size())
		{
			if (!query_mapping.IsTreeInsideTime(*matched_query, *time_range))
			{
				return;
			}
		}

		DurationSec duration = time_range->Size();

		// A tree which is shorter than the shortest kept one can not be one of the longest trees which are kept, so it
		// is dropped without touching the storage or creating its listener. The shortest kept tree is recorded when
		// the buffer is sorted, and it is 0 while the buffer has never been sorted, when every tree is stored.
		if (duration < min_view_duration)
		{
			return;
		}

		// The view of the stack tree points into the storage of the analysis, which is reused after the
		// stack tree is analyzed, so the events are copied into the storage of the parser.
		auto& stored_view = stored_views.emplace_back(event_scope, &resource);
		stored_view.duration = duration;

		// The buffer is only sorted when it carries more than max_view_count plus the slack, so the sort is paid once
		// per slack kept trees instead of once per tree: the sort keeps the longest max_view_count trees of the buffer,
		// the ones beyond them are the shortest of the buffer and they are dropped, and the shortest of the kept trees
		// is what the trees which follow are compared with.
		if (stored_views.size() > view_buffer_limit)
		{
			min_view_duration = SortAndTrimTopN(
				stored_views,
				max_view_count,
				[](StoredView const& view) { return view.duration; }
			);
		}
	}

	void EventDetailParser::Finish()
	{
		Parser::Finish();

		// The buffer is only sorted when it is over its limit, so a trace which ends before that keeps more than
		// max_view_count trees: the buffer is cut to max_view_count here, so the report carries exactly the longest
		// trees which the query matched.
		if (stored_views.size() > max_view_count)
		{
			SortAndTrimTopN(
				stored_views,
				max_view_count,
				[](StoredView const& view) { return view.duration; }
			);
		}

		context_switch_event_list.Flush();
	}

	bool EventDetailParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		using InsightFilter::OutputLog;

		OutputLog<L"EventDetailParser Output:">(printer);

		// The context switch time of a node is the time which the thread spent out of the CPU inside it, so a trace
		// which carries no context switch event carries no such time, and the report tells it instead of leaving the
		// CS column out as if the thread was never switched out.
		if (!context_switch_event_list.HasContextSwitchEvent())
		{
			OutputNoContextSwitchEventNote(printer);
		}
		OutputLog<L"    (View E: Elapsed; Node D/E/CS: Duration/Exclude/Context Switch; TR: Time Range)">(
			printer
		);
		OutputLog<L"    Query: <{}>">(printer, std::u8string_view{ query_text });

		// One event of the saved stack tree and the children of it.
		struct PrintNode
		{
			ThreadCPUEventView::EventView view;
			std::vector<std::size_t> children;
			bool is_ellipsis = false;
		};

		// A time which is smaller than one nanosecond is treated as zero.
		constexpr double context_switch_epsilon = 1.0e-9;

		for (std::size_t view_index = 0; view_index < stored_views.size(); ++view_index)
		{
			auto const& stored_view = stored_views[view_index];

			// The stored tree is read as a view again, it is the source of the time ranges and of the exclude
			// time of the events, the context switch statis of every range is asked from the retained query
			// blocks of the list. A sub-range whose blocks have already been dropped is abandoned to its whole
			// time, which means that no context switch time is known for it.
			ThreadCPUEventView event_scope = stored_view.storage;

			// The time ranges only decide which stack trees are kept, not which events of a kept tree are
			// reported, so the report of this view is not cut to the ranges whichever report it carries.
			std::string_view thread_name{ "<Unknow>" };
			if (auto thread_info = thread_manager.GetThreadInfo(event_scope.thread_id); thread_info && !thread_info->thread_name.empty())
			{
				thread_name = thread_info->thread_name;
			}

			DurationSec begin_time = event_scope.view.empty() ? DurationSec::zero() : event_scope.view.front().time;
			DurationSec end_time = event_scope.view.empty() ? DurationSec::zero() : event_scope.view.back().time;
			Potato::Misc::IndexSpan<DurationSec> view_time_range{ begin_time, end_time };

			OutputLog<L"    View <{}>: TName:<{}>, TR:<[{}, {}]>, E:<{:.3f}ms>">(
				printer,
				view_index,
				thread_name,
				DisplayTimePoint{ begin_time },
				DisplayTimePoint{ end_time },
				view_time_range.Size().count() * 1000.0
			);

			if (event_scope.view.empty())
			{
				continue;
			}

			auto context_switch_provider = [this, &stored_view](Potato::Misc::IndexSpan<DurationSec> range) {
				auto result = context_switch_event_list.QueryContextSwitchStatis(
					stored_view.storage.system_thread_id,
					range,
					0,
					true
				);
				return ThreadCPUEventView::ContextSwitchStatis{ result.statis.removed_context_switch_time, result.statis.switch_count };
			};

			// Print a tree of nodes which are already in the reporting order. A node which is not an ellipsis is
			// printed with its data, and an ellipsis node is printed as '...' and may carry the printed descendants
			// which were separated from their printed parent by hidden nodes.
			auto print_nodes = [&](std::vector<PrintNode> const& nodes, std::vector<std::size_t> const& roots)
			{
				// The tree is printed with box drawing characters. The exclude time of an event is the time
				// which it consumed outside of its children, and the context switch time of the exclude time
				// is the part of it which the thread spent off the CPU, it is only printed when it is not
				// zero.
				// The tree is printed up to the limits of the report: the nodes over the count of the nodes and the
				// nodes which are deeper than the depth limit are not printed, their place is marked with '...'. The
				// mark of the nodes which are left by the count is printed once, because the rest of the tree is left as
				// well, while the mark of the nodes which are left by the depth is printed once per level.
				std::vector<bool> is_ellipsis_printed;
				std::size_t printed_node_count = 0;
				bool is_node_count_marked = false;
				std::function<void(std::size_t, std::wstring const&, bool, bool, std::size_t)> print_node =
					[&](std::size_t node_index, std::wstring const& prefix, bool is_last, bool is_root, std::size_t level)
				{
					auto const& node = nodes[node_index];

					std::wstring line_prefix;
					if (!is_root)
					{
						line_prefix = prefix + (is_last ? L"\u2514\u2500 " : L"\u251C\u2500 ");
					}

					// The nodes over the count are not printed, and the rest of the tree is left with them, so the mark of
					// the count is printed once.
					if (max_node_count != 0 && printed_node_count >= max_node_count)
					{
						if (!is_node_count_marked)
						{
							is_node_count_marked = true;
							OutputLog<L"        {}... (Node Count Limit)">(printer, line_prefix);
						}
						return;
					}

					if (is_ellipsis_printed.size() <= level)
					{
						is_ellipsis_printed.resize(level + 1, false);
					}

					// The nodes which are deeper than the depth limit are not printed, the mark of such a level is printed
					// once, and it is printed again only when a printed node of the same level comes before it.
					if (max_depth != 0 && level > max_depth)
					{
						if (!is_ellipsis_printed[level])
						{
							is_ellipsis_printed[level] = true;
							OutputLog<L"        {}... (Depth Limit)">(printer, line_prefix);
						}
						return;
					}

					is_ellipsis_printed[level] = false;
					if (node.is_ellipsis)
					{
						OutputLog<L"        {}... (Not Matched)">(printer, line_prefix);
					}
					else {
						++printed_node_count;
						std::u8string_view event_name = events_manager.GetEventSpec(node.view.event_id).name_view;

						// The exclude time is the one of the event in the whole stack tree, so it excludes every
						// child of the event, including the children which are not reported; the time of such a
						// child is not a part of the report.
						auto exclude_time = event_scope.GetExcludeTime(node.view, context_switch_provider);
						DurationSec exclude = exclude_time ? exclude_time->active_time : DurationSec::zero();
						DurationSec exclude_without_context_switch = exclude_time ? exclude_time->active_time_without_context_switch : exclude;
						DurationSec context_switch_time = exclude - exclude_without_context_switch;

						if (context_switch_time.count() > context_switch_epsilon)
						{
							OutputLog<L"        {}<{}>, TR:<[{}, {}]>, D:<{:.3f}ms>, E:<{:.3f}ms>, CS:<{:.3f}ms>">(
								printer,
								line_prefix,
								event_name,
								DisplayTimePoint{ node.view.time_range.Begin() },
								DisplayTimePoint{ node.view.time_range.End() },
								node.view.time_range.Size().count() * 1000.0,
								exclude.count() * 1000.0,
								context_switch_time.count() * 1000.0
							);
						}
						else {
							OutputLog<L"        {}<{}>, TR:<[{}, {}]>, D:<{:.3f}ms>, E:<{:.3f}ms>">(
								printer,
								line_prefix,
								event_name,
								DisplayTimePoint{ node.view.time_range.Begin() },
								DisplayTimePoint{ node.view.time_range.End() },
								node.view.time_range.Size().count() * 1000.0,
								exclude.count() * 1000.0
							);
						}
					}

					std::wstring child_prefix = prefix;
					if (!is_root)
					{
						child_prefix += is_last ? L"   " : L"\u2502  ";
					}

					for (std::size_t child_index = 0; child_index < node.children.size(); ++child_index)
					{
						bool child_is_last = child_index + 1 == node.children.size();
						print_node(node.children[child_index], child_prefix, child_is_last, false, level + 1);
					}
				};

				for (auto root_index : roots)
				{
					print_node(root_index, L"", true, true, 1);
				}
			};

			// Print one reported tree: the events are in the order of the call, and the depth of an event is
			// its level in the report. The reported events are not always the events of the stack tree: when
			// the query captures the events, the ancestors which it did not capture are left out, so the
			// depth of a reported event is compressed into the levels which are reported.
			auto print_event_tree = [&](std::span<ThreadCPUEventView::EventView const> reported_events)
			{
				if (reported_events.empty())
				{
					return;
				}

				// The tree is built from the reported events: the events are in the call order, so every
				// event is a child of the event which is above it.
				std::vector<PrintNode> nodes;
				std::vector<std::size_t> roots;
				std::vector<std::size_t> node_stack;
				for (auto const& current : reported_events)
				{
					std::size_t node_index = nodes.size();
					nodes.push_back(PrintNode{ current, {}, false });

					while (!node_stack.empty() && nodes[node_stack.back()].view.depth >= current.depth)
					{
						node_stack.pop_back();
					}

					if (node_stack.empty())
					{
						roots.push_back(node_index);
					}
					else {
						nodes[node_stack.back()].children.push_back(node_index);
					}

					node_stack.push_back(node_index);
				}

				print_nodes(nodes, roots);
			};

			// Print the subtree of a matched event with only the events which the query matched. The hidden
			// nodes are represented by ellipsis nodes: an ellipsis between a printed parent and its printed
			// descendants represents the omitted path, and an ellipsis among the children of a printed node
			// represents the omitted siblings at that position.
			auto print_filtered_event_tree = [&](ThreadCPUEventView::EventView const& root, std::unordered_set<std::size_t> const& matched_begin_indices)
			{
				struct RawNode
				{
					ThreadCPUEventView::EventView view;
					std::vector<std::size_t> children;
					bool matched = false;
					bool has_match = false;
				};

				std::vector<RawNode> raw_nodes;
				std::vector<std::size_t> raw_roots;
				std::vector<std::size_t> raw_stack;
				auto add_raw_node = [&](ThreadCPUEventView::EventView const& view)
				{
					std::size_t node_index = raw_nodes.size();
					raw_nodes.push_back(RawNode{ view, {}, false, false });

					while (!raw_stack.empty() && raw_nodes[raw_stack.back()].view.depth >= view.depth)
					{
						raw_stack.pop_back();
					}

					if (raw_stack.empty())
					{
						raw_roots.push_back(node_index);
					}
					else {
						raw_nodes[raw_stack.back()].children.push_back(node_index);
					}

					raw_stack.push_back(node_index);
				};

				add_raw_node(root);
				std::size_t offset = root.index_range.Begin() + 1;
				while (offset < root.index_range.End())
				{
					auto descendant = event_scope.FindNextEvent({}, { offset, root.index_range.End() });
					if (!descendant)
					{
						break;
					}

					add_raw_node(descendant);
					offset = descendant.index_range.Begin() + 1;
				}

				for (auto& node : raw_nodes)
				{
					node.matched = matched_begin_indices.contains(node.view.index_range.Begin());
				}
				for (std::size_t index = raw_nodes.size(); index > 0; --index)
				{
					auto& node = raw_nodes[index - 1];
					node.has_match = node.matched;
					for (auto child : node.children)
					{
						node.has_match = node.has_match || raw_nodes[child].has_match;
					}
				}

				std::function<void(std::size_t, std::vector<std::size_t>&)> collect_nearest_matches =
					[&](std::size_t raw_index, std::vector<std::size_t>& output)
				{
					for (auto child : raw_nodes[raw_index].children)
					{
						if (raw_nodes[child].matched)
						{
							output.push_back(child);
						}
						else if (raw_nodes[child].has_match)
						{
							collect_nearest_matches(child, output);
						}
					}
				};

				std::vector<PrintNode> filtered_nodes;
				std::function<std::size_t(std::size_t)> build_visible_node = [&](std::size_t raw_index) -> std::size_t
				{
					std::size_t node_index = filtered_nodes.size();
					PrintNode node;
					node.view = raw_nodes[raw_index].view;
					filtered_nodes.push_back(std::move(node));

					auto const& raw_children = raw_nodes[raw_index].children;
					for (std::size_t child_position = 0; child_position < raw_children.size();)
					{
						std::size_t const raw_child = raw_children[child_position];
						if (raw_nodes[raw_child].matched)
						{
							std::size_t const child_node = build_visible_node(raw_child);
							filtered_nodes[node_index].children.push_back(child_node);
							++child_position;
							continue;
						}

						// Consecutive hidden children form one ellipsis: it represents the omitted siblings, and
						// when the omitted subtree carries matches, the nearest matched descendants are printed
						// under that ellipsis so the omitted path between the two printed nodes is visible.
						std::size_t const run_begin = child_position;
						bool run_has_match = false;
						while (child_position < raw_children.size() && !raw_nodes[raw_children[child_position]].matched)
						{
							run_has_match = run_has_match || raw_nodes[raw_children[child_position]].has_match;
							++child_position;
						}

						std::size_t const ellipsis_index = filtered_nodes.size();
						PrintNode ellipsis;
						ellipsis.is_ellipsis = true;
						filtered_nodes.push_back(std::move(ellipsis));

						if (run_has_match)
						{
							std::vector<std::size_t> nearest_matches;
							for (std::size_t position = run_begin; position < child_position; ++position)
							{
								std::size_t const raw_hidden = raw_children[position];
								if (raw_nodes[raw_hidden].has_match)
								{
									collect_nearest_matches(raw_hidden, nearest_matches);
								}
							}

							for (auto raw_match : nearest_matches)
							{
								filtered_nodes[ellipsis_index].children.push_back(build_visible_node(raw_match));
							}
						}

						filtered_nodes[node_index].children.push_back(ellipsis_index);
					}

					return node_index;
				};

				std::size_t const root_node = build_visible_node(raw_roots.front());
				std::vector<std::size_t> filtered_roots;
				if (root.depth != 0)
				{
					// The matched root is nested inside hidden ancestors: the leading ellipsis represents the
					// omitted parent path above it.
					PrintNode ellipsis;
					ellipsis.children.push_back(root_node);
					ellipsis.is_ellipsis = true;
					std::size_t const ellipsis_index = filtered_nodes.size();
					filtered_nodes.push_back(std::move(ellipsis));
					filtered_roots.push_back(ellipsis_index);
				}
				else {
					filtered_roots.push_back(root_node);
				}

				print_nodes(filtered_nodes, filtered_roots);
			};

			// Every match of the chain element is one report: the matched event is reported with its whole subtree,
			// and a match which is nested inside another match is already a part of the subtree of that outer match,
			// so it is skipped below. The ancestors of the matched event are left out.
			struct CapturedGroup
			{
				std::vector<ThreadCPUEventView::EventView> captured;
			};

			std::vector<CapturedGroup> groups;

			// The mapping reports the matches when they end, so the matches of a subtree are the tail of the buffer
			// when the event which contains them is reported: the nested matches are already a part of the subtree of
			// the outer match, so they are popped and only the outermost matches are reported, which is what keeps a
			// broad element like '%' from creating one group per event. The filtered report still needs the whole set
			// of matched event ids, because it prints every matched event and not only its group root.
			std::vector<ThreadCPUEventView::EventView> outermost_matches;
			std::unordered_set<std::size_t> matched_begin_indices;
			find_stack.resize(event_scope.max_depth + 1);
			query_mapping.ForEachMatchedEvent(event_scope, find_stack, [&](EventQueryMapping::EventMatch const& match)
			{
				if (filter_matched_events)
				{
					matched_begin_indices.insert(match.event_view.index_range.Begin());
				}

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

			for (std::size_t group_index = 0; group_index < groups.size(); ++group_index)
			{
				auto const& captured = groups[group_index].captured;
				assert(!captured.empty());

				// The captured events are the first levels of the report, the ancestors which the query did
				// not capture are left out, so they are compressed into the levels 1..count.
				std::vector<ThreadCPUEventView::EventView> reported_events;
				reported_events.reserve(captured.size());
				std::u8string chain_text;
				for (std::size_t capture_index = 0; capture_index < captured.size(); ++capture_index)
				{
					auto view = captured[capture_index];
					view.depth = capture_index + 1;
					reported_events.push_back(view);

					if (capture_index != 0)
					{
						chain_text.append(u8" -> ");
					}
					chain_text.append(events_manager.GetEventSpec(view.event_id).name_view);
				}

				auto const& last_captured = captured.back();
				OutputLog<L"        Match <{}>: <{}>">(printer, group_index, std::u8string_view{ chain_text });
				if (filter_matched_events)
				{
					print_filtered_event_tree(last_captured, matched_begin_indices);
				}
				else {
					// The whole subtree of the last captured event is reported under it, the depth of an event is
					// shifted so that the child of the last captured event is the next level of the report.
					std::size_t last_captured_depth = captured.size();
					std::size_t offset = last_captured.index_range.Begin() + 1;
					while (offset < last_captured.index_range.End())
					{
						auto descendant = event_scope.FindNextEvent({}, { offset, last_captured.index_range.End() });
						if (!descendant)
						{
							break;
						}

						auto view = descendant;
						view.depth = last_captured_depth + (descendant.depth - last_captured.depth);
						reported_events.push_back(view);
						offset = descendant.index_range.Begin() + 1;
					}

					print_event_tree(reported_events);
				}
			}
		}

		return true;
	}
}
