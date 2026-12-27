module;

#include <re2/re2.h>

export module UEBabyPramInsightFilterEventQuery;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// The query system which is built from the event queries of the analysis, it turns every query
	// into the ids which it matches, so the stack tree is searched by ids instead of by names.
	//
	// One EventQuery carries one chain element, and the regular expression of the element is resolved
	// into the ids of the events whose name it matches. The element matches the events of the stack tree
	// recursively: a matched event is counted, and its children are searched as well, so an event which is
	// nested inside another matched event is counted too. A child whose event id is the same as the id of
	// its parent is not counted, but its own children are still searched, so a recursive call of the same
	// event is not counted again while the events below it are still reachable. An element which merges its
	// events into one statistic counts the match as one whole occurrence, so the subtree of that match is not
	// searched: the merged time is never counted again by the nested events.
	//
	// The P and the C condition of the query are resolved the same way: the chain of the condition is a
	// sequence of events, and the event which the chain element matches only counts when it carries the
	// chain as its ancestors (P) or as its descendants (C). The events which only complete a condition are
	// never counted, and the events which are not a part of the chain may be between the elements of it.
	//
	// The thread condition of a query is resolved the same way, its regular expression is resolved
	// into the ids of the threads whose name it matches, so the parser looks the thread of the stack
	// tree up in the query instead of matching its name again, and a query which carries no thread
	// condition counts every thread. The time ranges of a query filter the occurrences themselves, every
	// range is applied with its own bracket: a [begin, end] range counts an occurrence only when the whole
	// occurrence is inside it, a (begin, end) range counts it when the occurrence overlaps it. The events
	// which only complete a condition are not filtered by the time, and a query which carries no time range
	// counts every occurrence.
	//
	// Every chain element counts its occurrences, the elements of the P and the C condition never count, so
	// the same event name is counted independently by two queries.
	class EventQueryMapping
	{
	public:
		struct Config
		{
			// The queries of the analysis, every one of them is built by ParseEventQuery, they are
			// taken over by the query system.
			std::vector<EventQuery> queries;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		// One element of the call chain of a query, its regular expression is resolved into the ids of
		// the events whose name it matches.
		struct ChainNode
		{
			ChainNode(std::pmr::memory_resource* resource)
				: event_ids(resource) {}

			EventQuery::ChainElement::Kind kind = EventQuery::ChainElement::Kind::QueryAndStatistic;
			// The regular expression of the element, it is the one which the query is built with. It
			// is empty when the element matches any event.
			std::shared_ptr<re2::RE2> matcher;
			// The ids of the events whose name is fully matched by the regular expression, they are
			// appended when the events are discovered, so the order is the discovery order. The element
			// which only completes a condition keeps them as well, they are what the condition is matched
			// by, and an element whose list stays empty never matches. The element which matches any event
			// carries no id and matches every event, GetEventIDs() answers it with an empty span instead of
			// this list.
			std::pmr::vector<EventID> event_ids;

			// Whether the element matches every event, which is the element without a regular expression.
			bool IsAny() const
			{
				return matcher == nullptr;
			}

			// The ids which the element is matched by, empty when the element matches any event.
			std::span<EventID const> GetEventIDs() const
			{
				if (matcher == nullptr)
				{
					return {};
				}
				return std::span<EventID const>{ event_ids };
			}
		};

		// The query system of one EventQuery.
		struct Query
		{
			Query(std::pmr::memory_resource* resource)
				: node(resource), parent_nodes(resource), child_nodes(resource), thread_ids(resource), thread_system_ids(resource), time_ranges(resource) {}

			// The chain element of the query, it is the only element of the chain.
			ChainNode node;
			// The chain of the P condition, it is empty when the query carries no P condition.
			std::pmr::vector<ChainNode> parent_nodes;
			// The chain of the C condition, it is empty when the query carries no C condition.
			std::pmr::vector<ChainNode> child_nodes;
			// The regular expression of the thread condition, it is empty when the query does not
			// filter the thread, and such a query counts every thread.
			std::shared_ptr<re2::RE2> thread_matcher;
			// The ids of the threads whose name is fully matched by the thread matcher, it is only
			// filled for the query which carries the thread condition.
			std::pmr::vector<ThreadID> thread_ids;
			// The system ids of the same threads, the thread is known by both of them: the stack tree carries the
			// thread id, and the events which are not carried by the stack tree, ex: the context switch event, carry
			// the system thread id.
			std::pmr::vector<ThreadSystemID> thread_system_ids;
			// The ranges of the time condition of the query, every one of them carries its own bracket, and the
			// list is empty when the query carries no time condition.
			std::pmr::vector<EventQuery::TimeRange> time_ranges;
		};

		EventQueryMapping(Config config = {});

		// What one discovered event is by the queries: whether the name of the event is matched by the regular expression
		// of any chain element of any query, and whether the event is exported, which needs the statistic element of a
		// query to match it.
		struct AddEventResult
		{
			// Whether the name is matched by the regular expression of any chain element of any query.
			bool is_matched = false;
			// Whether the event is exported by the chain element of the query which counts its timing.
			bool is_exported = false;
			// Whether the id was already marked by a matched element before this call, which is why it is neither added
			// to that element again nor reported by the two flags above.
			bool is_marked = false;
		};

		// The visitor of the exported matches of one event: the event, the query and the chain element which exports
		// it. The chain carries one element, so its index is always 0.
		using ExportVisitorT = Potato::TMP::FunctionRef<void(EventID id, std::size_t query_index, std::size_t node_index)>;

		// Resolve one discovered event against the chain of every query. It has to be called once per
		// event before the stack tree which carries it is analyzed, an event which carries no name is
		// never resolved. The name of an event spec is wide and the name of the event of the CPU scope
		// logger is UTF-8, the wide name is converted into the scratch storage of the query system.
		// The visitor, which may be empty, is called for every exported match of the event.
		// An element only resolves an id once: an id which the element already carries is not added to it again, and
		// neither the result nor the visitor reports it again, so an element exports a name which is discovered more
		// than once (ex: the event of the CPU scope logger) only once.
		//
		// The element which matches any event carries no id and matches every event: it exports every event which is
		// resolved, without a regular expression and without keeping the ids, so the caller is the one which has to
		// resolve an event once (the parsers do it with the event manager).
		//
		// skip_dedup skips the lookup of the id in the elements which it already matched, which is a linear search per
		// element and is the price of the dedup above. It is a promise of the caller that every id is resolved once
		// (ex: because the event manager has already deduplicated it), so the id is appended to every matched element
		// as it is.
		//
		// The mapping guards its ids internally: an event which no element records does not change the mapping, so it
		// returns without taking the write lock and the walks keep their read lock, while an event which has to be
		// appended takes the write lock. Every method which reads the event or the thread ids takes the read lock.
		AddEventResult AddEvent(EventID id, std::wstring_view event_name, ExportVisitorT visitor = {}, bool skip_dedup = false);
		AddEventResult AddEvent(EventID id, std::u8string_view event_name, ExportVisitorT visitor = {}, bool skip_dedup = false);
		// Resolve one discovered thread against the thread condition of every query, the query which
		// carries no thread condition ignores it, it counts every thread. The thread is kept with both of its ids,
		// because the stack tree carries the thread id and the events which are not carried by the stack tree
		// carry the system thread id.
		void AddThread(ThreadID id, ThreadSystemID system_id, std::string_view thread_name);

		// The queries are immutable after construction except for the event and thread ids which AddEvent() and
		// AddThread() append, so the metadata of the queries is read without a lock. A caller which reads the ids must
		// use the locked methods above, or only do so after the analysis stopped mutating the mapping.
		std::span<Query const> GetQueries() const { return queries; }

		// Whether any query counts the occurrences which happened on the thread. A query which carries no
		// thread condition counts every thread, so it is only false when every query carries a thread
		// condition which the thread is not matched by, and such a thread carries no event which has to
		// be counted.
		bool IsThreadMatched(ThreadID thread_id) const;
		bool IsThreadMatched(ThreadSystemID thread_system_id) const;

		// Whether any query can count an occurrence of a stack tree in the time range: only the time condition of the
		// queries is checked, against the whole tree, which is the check which the walk does before it searches the
		// events. True is returned when at least one query matches.
		bool IsTreeTimeMatched(Potato::Misc::IndexSpan<DurationSec> tree_time_range) const;

		// Whether any query can count an occurrence of a stack tree of the thread in the time range. Only the thread
		// condition and the time condition of the queries are checked, no event of the tree is looked up, so a caller
		// drops a tree which no query can count without the walk. True is returned when at least one query matches
		// both of the conditions itself.
		bool IsThreadTimeMatched(ThreadID thread_id, Potato::Misc::IndexSpan<DurationSec> tree_time_range) const;
		// The same with the thread and the time range read from the stack tree, false when it carries no time range.
		bool IsThreadTimeMatched(ThreadCPUEventView event_scope) const;

		// One event of the stack tree which completes a query and which the chain element of the query counts, the
		// event and the element which counts it.
		struct EventMatch
		{
			// The matched event, the view carries its whole subtree and its time range.
			ThreadCPUEventView::EventView event_view;
			// The exclude time of the matched event, computed by the one-pass walk of ForEachMatchedEvent().
			DurationSec exclude_time = DurationSec::zero();
			// The index of the query which the event belongs to, see GetQueries().
			std::size_t query_index = 0;
			// Whether the chain element merges every event which it matches into one statistic. The mapping does
			// not skip the subtree of a merged match, the caller collapses the nested matches of the same query
			// with this flag.
			bool is_merged = false;
			// The EventStackEntry of the ancestors of the matched event, from the root to its parent, so the count of
			// the entries is the depth of the event. The matched event itself is not a part of the span, its own result
			// is the event_view above. The span points into the find_stack of the walk, so it is only valid while the
			// visitor is running.
			std::span<ThreadCPUEventView::EventStackEntry const> find_stack;
		};

		// The visitor of the matches, the match is only valid while the visitor is running, so it must
		// not be stored by the visitor. EventMatch::is_merged tells whether the query merges every event which
		// it matches into one statistic; the mapping reports the nested matches either way and the caller
		// collapses the ones of a merged query.
		using MatchVisitorT = Potato::TMP::FunctionRef<void(EventMatch const&)>;

		// Visit every event of the stack tree which has to be counted: the event matches the chain element of a
		// query, the child-node rule and the P and the C condition of that query are satisfied, and the thread
		// condition and the time ranges of that query are matched. The events are visited in the order in which
		// they end, which is the postorder of the one-pass walk of ThreadCPUEventView; the mapping neither sorts
		// the matches nor deduplicates them.
		//
		// The events of a query are enumerated by a depth first walk of the stack tree: a matched event counts, and
		// its children are searched as well, so an event which is nested inside another matched event is reported
		// too, including a child which carries the same event id as its parent. The mapping does not deduplicate
		// the events; a merged element reports every nested match with EventMatch::is_merged set and its caller
		// closes them into the outer one, while a non-merged element counts every match directly.
		//
		// The time condition is checked first, and the P and the C condition are only evaluated for an event which
		// the time condition selected. The P chain is matched against the EventStackEntry stack of the walk and the
		// number of its valid entries, so no parent event is looked up. The results of the P and the C chain are
		// cached while the walk moves up the tree: a parent chain which did not match stays false for every
		// ancestor, and a child chain which matched stays true for every ancestor. A cache entry is reused only
		// while the event contains the event whose result it carries and its depth is smaller.
		//
		// The EventStackEntry stack is provided by the caller: it has to carry at least event_scope.max_depth + 1
		// entries, and it is filled by the walk, so a caller which walks many trees keeps it as a cache and resizes it
		// for every tree. The walk only reads the mapping, so several trees may be walked at once with one stack each.
		// The overload without the stack creates one for the call. The walk asks ForEachEvent() for the exclude time,
		// so EventMatch::exclude_time carries it without another walk over the subtree of the event.
		//
		// True is returned when a chain element of a query matched at least one event whose time, P and C
		// conditions are satisfied, false when no query matched an event.
		bool ForEachMatchedEvent(
			ThreadCPUEventView event_scope,
			std::span<ThreadCPUEventView::EventStackEntry> find_stack,
			MatchVisitorT visitor
		) const;
		// The same walk with a stack which is created for the call.
		bool ForEachMatchedEvent(ThreadCPUEventView event_scope, MatchVisitorT visitor) const;

		// Whether the stack tree satisfies the queries, which is the question of whether a tree is kept by a query: the
		// thread condition and the time ranges of a query are matched, and its chain element matches at least one event
		// whose P and C conditions are satisfied.
		//
		// The walk stops at the first match instead of enumerating every match of the tree, which is what
		// ForEachMatchedEvent() does, and the matches are never exported. It is what makes the judge cheaper than the
		// walk of ForEachMatchedEvent() on a tree which satisfies the query, and it is the answer which a parser needs
		// when it only keeps the tree or drops it.
		bool IsMatched(ThreadCPUEventView event_scope) const;

		// The index of the query which the stack tree satisfies (see GetQueries()), std::nullopt when no query is
		// satisfied by the tree. It is judged the same way as IsMatched(), with the same walk which stops at the first
		// match, and the index is what a caller keeps the tree by: the report of a tree is limited by the time
		// ranges of the query which kept it.
		std::optional<std::size_t> FindMatchedQuery(ThreadCPUEventView event_scope) const;

		// Acquire one read lock of the mapping and match trees under it, so a batch of stack trees only takes the
		// read lock once. The unlocked methods below require that the caller holds the read lock.
		using ReadLock = std::shared_lock<std::shared_mutex>;
		ReadLock AcquireReadLock() const { return ReadLock(mutex); }
		std::optional<std::size_t> FindMatchedQueryUnlocked(ThreadCPUEventView event_scope) const;
		bool IsTreeInsideTimeUnlocked(std::size_t query_index, Potato::Misc::IndexSpan<DurationSec> tree_time_range) const;

		// Whether the whole stack tree satisfies the time condition of the query, which is the condition of the
		// parsers which report a whole tree instead of the occurrences: such a parser selects the tree itself with
		// the time condition, so a [begin, end] range keeps the tree only when the range contains it, while a
		// (begin, end) range keeps the trees which it overlaps. A query which carries no time condition accepts
		// every tree.
		bool IsTreeInsideTime(std::size_t query_index, Potato::Misc::IndexSpan<DurationSec> tree_time_range) const;

	protected:

		// Whether the query counts the occurrences which happened on the thread, a query which carries no
		// thread condition counts them all.
		static bool IsThreadMatched(Query const& query, ThreadID thread_id);
		static bool IsThreadMatched(Query const& query, ThreadSystemID thread_system_id);

		// Whether the time range of a counted occurrence is selected by the time condition of the query: every range
		// is applied with its own bracket, and a query which carries no time condition selects every occurrence.
		static bool IsTimeRangeMatched(Query const& query, Potato::Misc::IndexSpan<DurationSec> time_range);

		// Whether a stack tree can carry an occurrence which the time condition of the query selects, which is what the
		// search of the matches of the query is skipped by. A tree which overlaps none of the ranges can not carry such
		// an occurrence whichever bracket the ranges carry, because an occurrence which a range contains is a part of
		// the range and of the tree, so the check is the same for both brackets.
		static bool IsTreeTimeMatched(Query const& query, Potato::Misc::IndexSpan<DurationSec> tree_time_range);

		// Whether every element of the query which carries a regular expression resolved at least one id. An element
		// whose list is empty can never match, so the query can not match the tree at all.
		static bool IsQueryResolvable(Query const& query);

		// The mapping is written by the thread which discovers the events and the threads, and it is read by the
		// tasks which walk the stack trees. AddEvent() only takes the write lock when it actually appends an id, so
		// an event which no element records does not stop the readers, and every read method takes the read lock.
		mutable std::shared_mutex mutex;
		// The wide name of an event is encoded into this scratch buffer, the guard is only needed when two callers
		// resolve a wide name at the same time.
		std::mutex encoded_event_name_mutex;
		std::pmr::unsynchronized_pool_resource resource;
		std::pmr::vector<Query> queries;
		// The matcher needs the event name in UTF-8, the scratch buffer avoids an allocation per event.
		std::u8string encoded_event_name;
	};
}
