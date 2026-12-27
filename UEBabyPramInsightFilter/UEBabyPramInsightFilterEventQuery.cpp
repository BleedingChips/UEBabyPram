module;

#include <cassert>
#include <re2/re2.h>

module UEBabyPramInsightFilterEventQuery;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace InsightParser;

	namespace
	{
		// Whether the element of the chain collects the timing of the events which it matches, which is every statistic
		// kind. The merged kind shares one statistic between all the events which it matches, the other one keeps one
		// statistic per event name.
		bool IsStatisticKind(EventQuery::ChainElement::Kind kind)
		{
			return IsStatisticChainElementKind(kind);
		}

		// Whether the element matches the event. The element without a regular expression matches every event, the
		// other one matches the ids which its regular expression resolved.
		bool IsEventMatched(EventQueryMapping::ChainNode const& node, EventID id)
		{
			if (node.matcher == nullptr)
			{
				return true;
			}

			return std::find(node.event_ids.begin(), node.event_ids.end(), id) != node.event_ids.end();
		}

		// The stack tree prepared for the capture and the judge walks: the subtree of every event and the events of the
		// current path. The tree is a preorder array with the depth of every entry, every event is followed by the
		// events of its subtree and then by an end marker, which carries no event id and the depth of the event which it
		// ends. ForEachMatchedEvent() does not use this cursor: it searches the events with the lookup of
		// ThreadCPUEventView directly, because most trees are rejected by the thread and time conditions before the
		// walk and most chain elements match only a few events.
		struct EventTreeCursor
		{
			explicit EventTreeCursor(ThreadCPUEventView in_scope)
				: scope(in_scope)
			{
				Build();
			}

			ThreadCPUEventView scope;
			// The index of the end marker of the subtree of the event at the index, the entry at that index is the
			// first entry at the depth of the event which follows it, so the subtree is [index, subtree_end[index] + 1).
			std::vector<std::size_t> subtree_end;
			// The time of the end marker of the subtree of the event at the index.
			std::vector<DurationSec> subtree_end_time;

			void Build()
			{
				constexpr std::size_t invalid = std::numeric_limits<std::size_t>::max();

				std::size_t count = scope.view.size();
				std::size_t last = count == 0 ? 0 : count - 1;
				subtree_end.assign(count, last);
				subtree_end_time.assign(count, count == 0 ? DurationSec::zero() : scope.view[last].time);

				// The event of every depth which is still open, the end marker at the depth of the event closes it.
				std::vector<std::size_t> open;
				for (std::size_t index = 0; index < count; ++index)
				{
					auto const& entry = scope.view[index];
					if (!entry.event_id)
					{
						// The end marker of the event at the same depth, the subtree of that event ends here.
						if (entry.depth < open.size() && open[entry.depth] != invalid)
						{
							std::size_t begin = open[entry.depth];
							subtree_end[begin] = index;
							subtree_end_time[begin] = entry.time;
							open.resize(entry.depth);
						}
						continue;
					}

					if (open.size() <= entry.depth)
					{
						open.resize(entry.depth + 1, invalid);
					}
					open[entry.depth] = index;
				}
			}

			ThreadCPUEventView::EventView MakeView(std::size_t index) const
			{
				auto const& entry = scope.view[index];
				return ThreadCPUEventView::EventView{
					entry.event_id,
					{ index, subtree_end[index] + 1 },
					{ entry.time, subtree_end_time[index] },
					entry.depth
				};
			}
		};

		// Whether the event carries the chain of the P condition as its ancestors, in the order of the call. The events
		// which are not a part of the chain may be between the elements of it, and the nearest match of the deepest
		// element is the one which is tried first. The walk is greedy because the chain only has to be completed: the
		// nearest ancestor which matches an element is the best candidate for it, every element above it is still
		// searched above that candidate.
		bool MatchParentChain(
			ThreadCPUEventView event_scope,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain,
			ThreadCPUEventView::EventView event
		)
		{
			ThreadCPUEventView::EventView current = event;
			for (std::size_t index = chain.size(); index-- > 0;)
			{
				auto parent = event_scope.FindParentEvent(chain[index].GetEventIDs(), current);
				if (!parent)
				{
					return false;
				}
				current = parent;
			}
			return true;
		}

		// The form of MatchParentChain() which the one-pass walk uses: the ancestors of the event are the entries
		// below valid_size of the EventStackEntry stack, from the root to the parent, so no parent event is looked up
		// and no parent EventView is built. The chain is still tried from its deepest element to its root, and the
		// nearest ancestor which matches an element is the candidate for it.
		bool MatchParentChainFromStack(
			std::span<ThreadCPUEventView::EventStackEntry const> stack,
			std::size_t valid_size,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain
		)
		{
			assert(valid_size <= stack.size());
			std::size_t stack_index = std::min(valid_size, stack.size());
			for (std::size_t chain_index = chain.size(); chain_index-- > 0;)
			{
				auto event_ids = chain[chain_index].GetEventIDs();
				bool is_found = false;
				while (stack_index > 0)
				{
					--stack_index;
					auto const& entry = stack[stack_index];
					if (
						event_ids.empty()
						|| std::find(event_ids.begin(), event_ids.end(), entry.event_id) != event_ids.end()
						)
					{
						is_found = true;
						break;
					}
				}

				if (!is_found)
				{
					return false;
				}
			}
			return true;
		}

		// The caches of the P and the C chain of one query during one tree walk. The walk reports an event when it
		// ends, so it only ever moves to an ancestor of the previous event after it moves up. A parent chain which
		// did not match stays false for every ancestor, and a child chain which matched stays true for every
		// ancestor. Each result is kept with the range of the event which proved it, and it is reused only when the
		// current event contains that range and is shallower, which is the ancestry which the postorder walk keeps.
		bool MatchChildChainDirect(
			ThreadCPUEventView event_scope,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain,
			std::size_t chain_index,
			ThreadCPUEventView::EventView parent
		);

		struct ChainCache
		{
			bool is_parent_false = false;
			std::size_t parent_false_depth = 0;
			Potato::Misc::IndexSpan<> parent_false_range;
			bool is_child_true = false;
			std::size_t child_true_depth = 0;
			Potato::Misc::IndexSpan<> child_true_range;
		};

		bool MatchParentChainCached(
			std::span<ThreadCPUEventView::EventStackEntry const> stack,
			std::size_t valid_size,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain,
			std::size_t depth,
			Potato::Misc::IndexSpan<> event_range,
			ChainCache& cache
		)
		{
			if (
				cache.is_parent_false
				&& depth < cache.parent_false_depth
				&& event_range.IsContainsOrEqual(cache.parent_false_range)
				)
			{
				return false;
			}

			bool result = MatchParentChainFromStack(stack, valid_size, chain);
			if (!result)
			{
				cache.is_parent_false = true;
				cache.parent_false_depth = depth;
				cache.parent_false_range = event_range;
			}
			return result;
		}

		bool MatchChildChainCached(
			ThreadCPUEventView event_scope,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain,
			ThreadCPUEventView::EventView event,
			ChainCache& cache
		)
		{
			if (
				cache.is_child_true
				&& event.depth < cache.child_true_depth
				&& event.index_range.IsContainsOrEqual(cache.child_true_range)
				)
			{
				return true;
			}

			bool result = MatchChildChainDirect(event_scope, chain, 0, event);
			if (result)
			{
				cache.is_child_true = true;
				cache.child_true_depth = event.depth;
				cache.child_true_range = event.index_range;
			}
			return result;
		}

		// Whether the event carries the chain of the C condition as its descendants, in the order of the call. The
		// events which are not a part of the chain may be between the elements of it. The elements of the chain have to
		// be nested into each other, so the search of the next element is limited to the subtree of the candidate which
		// matched the element before it.
		bool MatchChildChain(
			EventTreeCursor const& cursor,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain,
			std::size_t chain_index,
			std::size_t begin,
			std::size_t end
		)
		{
			if (chain_index >= chain.size())
			{
				return true;
			}

			auto const& node = chain[chain_index];
			for (std::size_t index = begin; index < end; ++index)
			{
				auto const& entry = cursor.scope.view[index];
				if (!entry.event_id || !IsEventMatched(node, entry.event_id))
				{
					continue;
				}

				if (chain_index + 1 == chain.size())
				{
					return true;
				}

				if (MatchChildChain(cursor, chain, chain_index + 1, index + 1, cursor.subtree_end[index]))
				{
					return true;
				}
			}
			return false;
		}

		// The direct form of MatchChildChain(): it searches the descendants with the lookup of ThreadCPUEventView
		// instead of the prepared subtree ranges of an EventTreeCursor. The C condition is rare, so the few subtree
		// scans which it needs are cheaper than preparing the whole tree.
		bool MatchChildChainDirect(
			ThreadCPUEventView event_scope,
			std::pmr::vector<EventQueryMapping::ChainNode> const& chain,
			std::size_t chain_index,
			ThreadCPUEventView::EventView parent
		)
		{
			if (chain_index >= chain.size())
			{
				return true;
			}

			auto const& node = chain[chain_index];
			auto event_ids = node.GetEventIDs();
			auto candidate = event_scope.FindChildEvent(event_ids, parent);
			while (candidate)
			{
				if (chain_index + 1 == chain.size())
				{
					return true;
				}

				if (MatchChildChainDirect(event_scope, chain, chain_index + 1, candidate))
				{
					return true;
				}

				// The next candidate of the same element is searched after the whole subtree of the candidate which
				// failed. A nested candidate of the same element can not succeed when the outer one failed: the search
				// for the next element already covers the whole subtree of the outer candidate.
				candidate = event_scope.FindNextEvent(
					event_ids,
					{ candidate.index_range.End(), parent.index_range.End() }
				);
			}
			return false;
		}

		// Whether the element merges every event which it matches into one statistic. The mapping reports the nested
		// matches as well; the caller collapses them into the outer one.
		bool IsMergedKind(EventQuery::ChainElement::Kind kind)
		{
			return kind == EventQuery::ChainElement::Kind::QueryAndStatisticMerged;
		}

		// What the walk of the query does after one match which satisfies the P and the C condition.
		enum class MatchWalkAction : std::uint8_t
		{
			// Search the rest of the tree.
			Continue,
			// The question of the walk is answered, the rest of the tree is not searched.
			Stop,
		};

		// Walk every event which the chain element of the query matches, using the subtree ranges which the
		// EventTreeCursor prepared. This is the walk of FindMatchedQuery(), which only asks whether the tree carries
		// a match; ForEachMatchedEvent() uses ThreadCPUEventView::ForEachEvent() instead. The matched event counts,
		// its children are searched as well, and the callback decides whether the walk continues. It is only called
		// for the events whose P and C conditions are satisfied.
		template<typename CallbackT>
		bool WalkQueryMatches(EventTreeCursor& cursor, EventQueryMapping::Query const& query, CallbackT&& callback)
		{
			auto const& main_node = query.node;

			bool matched = false;
			std::size_t index = 0;
			while (index < cursor.scope.view.size())
			{
				auto const& entry = cursor.scope.view[index];
				if (!entry.event_id)
				{
					++index;
					continue;
				}

				if (!IsEventMatched(main_node, entry.event_id))
				{
					++index;
					continue;
				}

				auto event_view = cursor.MakeView(index);
				if (!query.parent_nodes.empty() && !MatchParentChain(cursor.scope, query.parent_nodes, event_view))
				{
					++index;
					continue;
				}

				if (!query.child_nodes.empty() && !MatchChildChain(cursor, query.child_nodes, 0, index + 1, cursor.subtree_end[index]))
				{
					++index;
					continue;
				}

				matched = true;
				if (callback(event_view) == MatchWalkAction::Stop)
				{
					break;
				}

				++index;
			}

			return matched;
		}
	}

	EventQueryMapping::EventQueryMapping(Config in_config)
		: resource(InsightParser::DefaultPoolOptions, in_config.resource)
		, queries(&resource)
	{
		for (auto& query : in_config.queries)
		{
			// The query is turned into the query system of the mapping, the regular expression of its
			// chain and of the P and the C condition are kept, they are the place where the ids of the events are
			// collected.
			auto& target = queries.emplace_back(&resource);
			target.thread_matcher = std::move(query.thread_matcher);
			target.time_ranges.assign(query.time_ranges.begin(), query.time_ranges.end());

			target.node.kind = query.chain.kind;
			target.node.matcher = std::move(query.chain.matcher);

			auto add_condition_nodes = [&](
				std::vector<EventQuery::ChainElement>& elements,
				std::pmr::vector<ChainNode>& nodes
			)
			{
				for (auto& element : elements)
				{
					auto& node = nodes.emplace_back(&resource);
					node.kind = EventQuery::ChainElement::Kind::ConditionOnly;
					node.matcher = std::move(element.matcher);
				}
			};

			add_condition_nodes(query.parent_chain, target.parent_nodes);
			add_condition_nodes(query.child_chain, target.child_nodes);
		}
	}

	auto EventQueryMapping::AddEvent(EventID id, std::u8string_view event_name, ExportVisitorT visitor, bool skip_dedup) -> AddEventResult
	{
		AddEventResult result;

		if (!id || event_name.empty())
		{
			return result;
		}

		// Whether an element has to record the id, which is the only change which AddEvent() can make. The
		// comparison is done under the read lock, and an event which no element has to record returns without the
		// write lock, so the walks are not stopped by the events which the query system does not use.
		auto needs_record = [&](ChainNode const& node)
		{
			if (node.matcher == nullptr || !IsEventNameMatched(*node.matcher, event_name))
			{
				return false;
			}

			if (skip_dedup)
			{
				return true;
			}

			return std::find(node.event_ids.begin(), node.event_ids.end(), id) == node.event_ids.end();
		};

		bool has_change = false;
		{
			std::shared_lock lock(mutex);
			for (auto const& query : queries)
			{
				if (needs_record(query.node))
				{
					has_change = true;
					break;
				}

				for (auto const& node : query.parent_nodes)
				{
					if (needs_record(node))
					{
						has_change = true;
						break;
					}
				}
				if (has_change)
				{
					break;
				}

				for (auto const& node : query.child_nodes)
				{
					if (needs_record(node))
					{
						has_change = true;
						break;
					}
				}
				if (has_change)
				{
					break;
				}
			}
		}

		std::vector<std::pair<std::size_t, std::size_t>> visitor_calls;
		if (visitor)
		{
			visitor_calls.reserve(4);
		}

		auto add_node = [&](ChainNode& node, bool is_chain, std::size_t query_index, bool write)
		{
			// The element which matches any event carries no regular expression, so no name has to be matched
			// for it. Only the chain element collects the timing, the elements of the conditions only complete
			// the condition.
			if (node.matcher == nullptr)
			{
				result.is_matched = true;
				if (is_chain && IsStatisticKind(node.kind))
				{
					result.is_exported = true;
					if (visitor)
					{
						visitor_calls.emplace_back(query_index, 0);
					}
				}
				return;
			}

			// The whole name has to be matched, the same as the name of a thread.
			if (!IsEventNameMatched(*node.matcher, event_name))
			{
				return;
			}

			// The element resolves every id only once: an id which the element already carries is not added
			// again, and it is neither reported as matched nor exported again, so a name which is discovered
			// more than once (ex: the event of the CPU scope logger) is not exported more than once. The caller
			// which has already deduplicated the events skips the lookup, which is the price of the dedup.
			if (!skip_dedup)
			{
				if (std::find(node.event_ids.begin(), node.event_ids.end(), id) != node.event_ids.end())
				{
					result.is_marked = true;
					return;
				}
			}

			// The read pass never reaches this point for an id which has to be recorded, see needs_record() above.
			assert(write);
			if (write)
			{
				node.event_ids.push_back(id);
			}
			result.is_matched = true;

			// Only the chain element whose timing is collected exports the event, the elements of the P and the
			// C condition resolve the condition without exporting anything.
			if (is_chain && IsStatisticKind(node.kind))
			{
				result.is_exported = true;
				if (visitor)
				{
					visitor_calls.emplace_back(query_index, 0);
				}
			}
		};

		auto add_all = [&](bool write)
		{
			for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
			{
				auto& query = queries[query_index];
				add_node(query.node, true, query_index, write);
				for (auto& node : query.parent_nodes)
				{
					add_node(node, false, query_index, write);
				}
				for (auto& node : query.child_nodes)
				{
					add_node(node, false, query_index, write);
				}
			}
		};

		if (has_change)
		{
			std::unique_lock lock(mutex);
			add_all(true);
		}
		else {
			std::shared_lock lock(mutex);
			add_all(false);
		}

		// The visitor is called after the lock is released, so it may read the mapping again without a deadlock.
		if (visitor)
		{
			for (auto const& [query_index, node_index] : visitor_calls)
			{
				visitor(id, query_index, node_index);
			}
		}

		return result;
	}

	auto EventQueryMapping::AddEvent(EventID id, std::wstring_view event_name, ExportVisitorT visitor, bool skip_dedup) -> AddEventResult
	{
		// The matcher needs the name in UTF-8, the event spec carries it in wide characters. The scratch buffer is
		// shared by the callers which resolve a wide name at the same time, so it is guarded by its own lock.
		std::lock_guard name_lock(encoded_event_name_mutex);
		encoded_event_name.clear();
		Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(
			event_name,
			std::back_inserter(encoded_event_name)
		);
		return AddEvent(id, std::u8string_view{ encoded_event_name }, visitor, skip_dedup);
	}

	void EventQueryMapping::AddThread(ThreadID id, ThreadSystemID system_id, std::string_view thread_name)
	{
		if (!id)
		{
			return;
		}

		std::unique_lock lock(mutex);
		for (auto& query : queries)
		{
			// The query which carries no thread condition counts every thread, so it never keeps the ids
			// of the threads, IsThreadMatched() answers it without them.
			if (!query.thread_matcher)
			{
				continue;
			}

			// The whole name has to be matched, the same as the name of an event.
			if (re2::RE2::FullMatch(thread_name, *query.thread_matcher))
			{
				// The thread is kept with both of its ids, the stack tree carries the thread id and the events which
				// are not carried by the stack tree carry the system thread id.
				query.thread_ids.push_back(id);
				query.thread_system_ids.push_back(system_id);
			}
		}
	}

	bool EventQueryMapping::ForEachMatchedEvent(ThreadCPUEventView event_scope, MatchVisitorT visitor) const
	{
		// The walk needs a stack of the depth of the tree, a caller which walks many trees keeps its own one instead.
		std::vector<ThreadCPUEventView::EventStackEntry> find_stack(event_scope.max_depth + 1);
		return ForEachMatchedEvent(event_scope, find_stack, visitor);
	}

	bool EventQueryMapping::ForEachMatchedEvent(
		ThreadCPUEventView event_scope,
		std::span<ThreadCPUEventView::EventStackEntry> find_stack,
		MatchVisitorT visitor
	) const
	{
		// The walk reads the ids of every element, so it holds the read lock for the whole walk, which keeps an
		// AddEvent() which records a new id from changing the lists while the walk searches them.
		std::shared_lock lock(mutex);
		if (!visitor || queries.empty())
		{
			return false;
		}

		// The whole stack tree is the range which the time conditions are checked against first, a query
		// whose time ranges do not overlap the tree can not count any occurrence of it.
		auto tree_time_range = event_scope.GetTimeRange();
		if (!tree_time_range)
		{
			return false;
		}

		assert(find_stack.size() > event_scope.max_depth);

		bool is_chain_matched = false;

		for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
		{
			auto const& query = queries[query_index];

			// A query which carries no thread condition counts every thread, and a query which carries no
			// time range counts every occurrence, so the two conditions only filter the queries which
			// carry them.
			if (!IsThreadMatched(query, event_scope.thread_id))
			{
				continue;
			}

			// The tree can only carry an occurrence which the time conditions of the query accept when one of the
			// ranges overlaps it, which is checked for both of the brackets at once.
			if (!IsTreeTimeMatched(query, *tree_time_range))
			{
				continue;
			}

			if (!IsQueryResolvable(query))
			{
				continue;
			}

			auto const& main_node = query.node;
			bool is_merged = IsMergedKind(main_node.kind);
			ChainCache chain_cache;

			event_scope.ForEachEvent(
				main_node.GetEventIDs(),
				find_stack,
				[&](ThreadCPUEventView::EventView const& event_view, std::size_t valid_size, DurationSec exclude_time)
				{
					// The P and the C condition are only evaluated for an occurrence which the time condition selects.
					if (!IsTimeRangeMatched(query, event_view.time_range))
					{
						return true;
					}

					if (
						!query.parent_nodes.empty()
						&& !MatchParentChainCached(
							std::span<ThreadCPUEventView::EventStackEntry const>{ find_stack },
							valid_size,
							query.parent_nodes,
							event_view.depth,
							event_view.index_range,
							chain_cache
						)
						)
					{
						return true;
					}

					if (
						!query.child_nodes.empty()
						&& !MatchChildChainCached(event_scope, query.child_nodes, event_view, chain_cache)
						)
					{
						return true;
					}

					is_chain_matched = true;
					visitor(EventMatch{
						event_view,
						exclude_time,
						query_index,
						is_merged,
						std::span<ThreadCPUEventView::EventStackEntry const>{ find_stack.data(), valid_size }
					});
					return true;
				},
				true
			);
		}

		return is_chain_matched;
	}

	bool EventQueryMapping::IsQueryResolvable(Query const& query)
	{
		// An element whose regular expression matched no event never matches, so a query which carries such an
		// element can not match the tree at all. The element which matches any event carries no id, it is always
		// resolvable.
		auto is_resolvable = [](ChainNode const& node)
		{
			return !node.matcher || !node.event_ids.empty();
		};

		auto is_chain_resolvable = [&](std::pmr::vector<ChainNode> const& nodes)
		{
			for (auto const& node : nodes)
			{
				if (!is_resolvable(node))
				{
					return false;
				}
			}
			return true;
		};

		return is_resolvable(query.node)
			&& is_chain_resolvable(query.parent_nodes)
			&& is_chain_resolvable(query.child_nodes);
	}

	std::optional<std::size_t> EventQueryMapping::FindMatchedQuery(ThreadCPUEventView event_scope) const
	{
		std::shared_lock lock(mutex);
		return FindMatchedQueryUnlocked(event_scope);
	}

	std::optional<std::size_t> EventQueryMapping::FindMatchedQueryUnlocked(ThreadCPUEventView event_scope) const
	{
		if (queries.empty())
		{
			return std::nullopt;
		}

		// The whole stack tree is the range which the time conditions are checked against first, a query whose time
		// ranges do not overlap the tree can not match any occurrence of it.
		auto tree_time_range = event_scope.GetTimeRange();
		if (!tree_time_range)
		{
			return std::nullopt;
		}

		EventTreeCursor cursor{ event_scope };

		for (std::size_t query_index = 0; query_index < queries.size(); ++query_index)
		{
			auto const& query = queries[query_index];

			// A query which carries no thread condition counts every thread, and a query which carries no time range
			// counts every occurrence, so the two conditions only filter the queries which carry them.
			if (!IsThreadMatched(query, event_scope.thread_id))
			{
				continue;
			}

			// The tree can only carry an occurrence which the time conditions of the query accept when one of the
			// ranges overlaps it, which is checked for both of the brackets at once.
			if (!IsTreeTimeMatched(query, *tree_time_range))
			{
				continue;
			}

			if (!IsQueryResolvable(query))
			{
				continue;
			}

			// The walk stops at the first match instead of enumerating every match of the tree, which is what the
			// judge needs: the tree is kept by the query, the report does not read the matches.
			if (WalkQueryMatches(cursor, query, [](ThreadCPUEventView::EventView const&) { return MatchWalkAction::Stop; }))
			{
				return query_index;
			}
		}

		return std::nullopt;
	}

	bool EventQueryMapping::IsMatched(ThreadCPUEventView event_scope) const
	{
		return FindMatchedQuery(event_scope).has_value();
	}

	bool EventQueryMapping::IsTimeRangeMatched(Query const& query, Potato::Misc::IndexSpan<DurationSec> time_range)
	{
		// A query which carries no time condition counts every occurrence.
		if (query.time_ranges.empty())
		{
			return true;
		}

		for (auto const& slice : query.time_ranges)
		{
			switch (slice.kind)
			{
			case EventQuery::TimeRangeKind::Contained:
				// [begin, end]: the whole time range of the occurrence has to be inside the range.
				if (slice.range.IsContainsOrEqual(time_range))
				{
					return true;
				}
				break;
			case EventQuery::TimeRangeKind::Overlap:
				// (begin, end): an overlap is enough, so an occurrence which crosses the boundary of the range is
				// counted with its whole time.
				if (slice.range.IsOverlap(time_range))
				{
					return true;
				}
				break;
			}
		}

		return false;
	}

	bool EventQueryMapping::IsTreeTimeMatched(Query const& query, Potato::Misc::IndexSpan<DurationSec> tree_time_range)
	{
		if (query.time_ranges.empty())
		{
			return true;
		}

		for (auto const& slice : query.time_ranges)
		{
			if (slice.range.IsOverlap(tree_time_range))
			{
				return true;
			}
		}

		return false;
	}

	bool EventQueryMapping::IsTreeInsideTime(std::size_t query_index, Potato::Misc::IndexSpan<DurationSec> tree_time_range) const
	{
		std::shared_lock lock(mutex);
		return IsTreeInsideTimeUnlocked(query_index, tree_time_range);
	}

	bool EventQueryMapping::IsTreeInsideTimeUnlocked(std::size_t query_index, Potato::Misc::IndexSpan<DurationSec> tree_time_range) const
	{
		if (query_index >= queries.size())
		{
			return true;
		}

		auto const& query = queries[query_index];

		if (query.time_ranges.empty())
		{
			return true;
		}

		for (auto const& slice : query.time_ranges)
		{
			if (slice.kind == EventQuery::TimeRangeKind::Contained)
			{
				// [begin, end]: the whole tree has to be inside the range.
				if (slice.range.IsContainsOrEqual(tree_time_range))
				{
					return true;
				}
			}
			else {
				// (begin, end): the tree only has to overlap the range.
				if (slice.range.IsOverlap(tree_time_range))
				{
					return true;
				}
			}
		}

		return false;
	}

	bool EventQueryMapping::IsThreadMatched(ThreadID thread_id) const
	{
		std::shared_lock lock(mutex);
		for (auto const& query : queries)
		{
			if (IsThreadMatched(query, thread_id))
			{
				return true;
			}
		}

		return false;
	}

	bool EventQueryMapping::IsThreadMatched(ThreadSystemID thread_system_id) const
	{
		std::shared_lock lock(mutex);
		for (auto const& query : queries)
		{
			if (IsThreadMatched(query, thread_system_id))
			{
				return true;
			}
		}

		return false;
	}

	bool EventQueryMapping::IsTreeTimeMatched(Potato::Misc::IndexSpan<DurationSec> tree_time_range) const
	{
		std::shared_lock lock(mutex);
		for (auto const& query : queries)
		{
			if (IsTreeTimeMatched(query, tree_time_range))
			{
				return true;
			}
		}

		return false;
	}

	bool EventQueryMapping::IsThreadTimeMatched(ThreadID thread_id, Potato::Misc::IndexSpan<DurationSec> tree_time_range) const
	{
		// Only the thread and the time conditions are checked, so a tree which no query can count is dropped without
		// walking its events. Both of the conditions have to be matched by the same query.
		std::shared_lock lock(mutex);
		for (auto const& query : queries)
		{
			if (IsThreadMatched(query, thread_id) && IsTreeTimeMatched(query, tree_time_range))
			{
				return true;
			}
		}

		return false;
	}

	bool EventQueryMapping::IsThreadTimeMatched(ThreadCPUEventView event_scope) const
	{
		// A tree which carries no time range is not matched by the walk either.
		auto tree_time_range = event_scope.GetTimeRange();
		if (!tree_time_range)
		{
			return false;
		}

		return IsThreadTimeMatched(event_scope.thread_id, *tree_time_range);
	}

	bool EventQueryMapping::IsThreadMatched(Query const& query, ThreadID thread_id)
	{
		// A query which carries no thread condition counts every thread, so it keeps no thread id.
		if (!query.thread_matcher)
		{
			return true;
		}

		return std::find(query.thread_ids.begin(), query.thread_ids.end(), thread_id) != query.thread_ids.end();
	}

	bool EventQueryMapping::IsThreadMatched(Query const& query, ThreadSystemID thread_system_id)
	{
		// A query which carries no thread condition counts every thread, so it keeps no system thread id.
		if (!query.thread_matcher)
		{
			return true;
		}

		return std::find(query.thread_system_ids.begin(), query.thread_system_ids.end(), thread_system_id) != query.thread_system_ids.end();
	}

}
