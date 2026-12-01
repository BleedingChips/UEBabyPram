module;

#include <cassert>
#include <re2/re2.h>

export module UEBabyPramInsightFilterEventFilter;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterGameThread;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// The event query which is built from the query text, the grammar is described by
	// GetFilterEbnf():
	//   chain_elem [ '&' condition ]*
	//   condition  := 'Time' '=' ( '[' TimePoint ',' TimePoint ']' | '(' TimePoint ',' TimePoint ')' )+
	//               | 'P' ':' chain
	//               | 'C' ':' chain
	//               | 'Thread' '=' '(' Regex ')'
	//               | 'Tracker' '=' '(' Regex ')'
	//   chain      := chain_elem ( '->' chain_elem )*
	//   chain_elem := '(' Regex ')' | '%' '(' Regex ')' | '%%' | '%'
	//
	// The query chain carries exactly one element. Every element of it counts the events which it matches:
	// (^Regex^) counts every matched event by its own name, % is the same as (^.*^), %(^Regex^) merges every
	// matched event into one statistic, and %% is the same as %(^.*^). The matching is recursive: the children
	// of a matched event are searched as well, so an event which is nested inside another matched event is
	// counted too. A child whose event id is the same as the id of its parent is not counted, but its children
	// are still searched, so a recursive call of the same event is not counted again while the events below it
	// are still reachable. An element which merges its events into one statistic counts a matched event as one
	// whole occurrence, so the subtree of that event is not searched after it: the merged time is never counted
	// again by the nested events.
	//
	// The pattern '.*' matches every name, so (^.*^) is read as %, %(^.*^) is read as %%, and neither carries
	// a regular expression.
	//
	// The P and C conditions take a chain: the matched event has to carry a matching parent (P) node or a
	// matching child (C) node. The elements of the chain are matched in the order of the call, the events which
	// are not a part of the chain may be between them, and the events which only complete the chain are never
	// counted. P looks at the ancestors of the matched event, C looks at its descendants; P and C may be given
	// together, and then both conditions have to be satisfied.
	//
	// The time condition is a list of ranges. [TimePoint, TimePoint] selects an occurrence only when the whole
	// time range of the occurrence is inside the range, (TimePoint, TimePoint) selects it when the time range of
	// the occurrence overlaps the range. The ranges of one condition may mix the two brackets. The parsers of
	// the memory channel read the time point of a snapshot instead of a range, so both brackets select the same
	// snapshots there.
	//
	// Every regular expression of the query, the ones of the chain elements and the ones of the Thread and the
	// Tracker conditions, matches the whole name, a partial match is not accepted.
	struct EventQuery
	{
		// One element of the event call chain.
		struct ChainElement
		{
			enum class Kind : std::uint8_t
			{
				// (^Regex^) or %: the event is matched and its timing is counted by its own name.
				QueryAndStatistic,
				// %(^Regex^) or %%: the event is matched and its timing is counted, and every event which the
				// element matches shares one statistic.
				QueryAndStatisticMerged,
				// An element of the P or the C condition: it only completes the condition, it is never counted.
				ConditionOnly,
			};
			Kind kind = Kind::QueryAndStatistic;

			// The regular expression of the event name, it is compiled from the text between the '^' delimiters
			// and matches the whole event name. It is empty when the element matches every event, which is the
			// % and the %% element.
			std::shared_ptr<re2::RE2> matcher;
		};

		// Which events a time range selects.
		enum class TimeRangeKind : std::uint8_t
		{
			// [TimePoint, TimePoint]: the whole time range of the occurrence has to be inside the range.
			Contained,
			// (TimePoint, TimePoint): the time range of the occurrence only has to overlap the range.
			Overlap,
		};

		// One range of the Time condition.
		struct TimeRange
		{
			Potato::Misc::IndexSpan<DurationSec> range;
			TimeRangeKind kind = TimeRangeKind::Overlap;
		};

		// The chain element which the query counts, it is the only element of the chain. The element is counted by the
		// parser which walks the stack tree.
		ChainElement chain;
		// The chain of the P condition: the matched event has to carry these events as its ancestors, in the order
		// of the call. It is empty when the query carries no P condition.
		std::vector<ChainElement> parent_chain;
		// The chain of the C condition: the matched event has to carry these events as its descendants, in the
		// order of the call. It is empty when the query carries no C condition.
		std::vector<ChainElement> child_chain;
		// The ranges of the Time condition, every one of them is applied with its own bracket, and the list is
		// empty when the query carries no time condition.
		std::vector<TimeRange> time_ranges;
		// The thread name matcher of the Thread condition, it matches the whole name of the thread. It is empty when
		// the query does not filter the thread.
		std::shared_ptr<re2::RE2> thread_matcher;
		// The tracker name matcher of the Tracker condition, it matches the whole name of the memory tracker. Only the
		// parsers of the memory channel read it, because a tracker is a spec of the LLM channel, and it is empty when
		// the query does not filter the tracker.
		std::shared_ptr<re2::RE2> tracker_matcher;
	};

	// Whether the element counts the events which it matches, which is the QueryAndStatistic and the
	// QueryAndStatisticMerged kind. The chain elements are exactly these kinds, the ConditionOnly kind is only
	// used by the elements of the P and the C conditions.
	constexpr bool IsStatisticChainElementKind(EventQuery::ChainElement::Kind kind)
	{
		return kind == EventQuery::ChainElement::Kind::QueryAndStatistic
			|| kind == EventQuery::ChainElement::Kind::QueryAndStatisticMerged;
	}

	// The conditions which a query carries. Every parser accepts the conditions which it reads and rejects the others,
	// so a query which the parser would only partly apply is reported as an error instead of being accepted with a
	// condition which silently does nothing.
	enum class QueryConditionFlag : std::uint8_t
	{
		Time = 1 << 0,
		Thread = 1 << 1,
		Tracker = 1 << 2,
		Parent = 1 << 3,
		Child = 1 << 4,
	};

	constexpr QueryConditionFlag operator|(QueryConditionFlag left, QueryConditionFlag right)
	{
		return static_cast<QueryConditionFlag>(
			static_cast<std::uint8_t>(left) | static_cast<std::uint8_t>(right)
		);
	}

	// Whether the flags carry the condition.
	constexpr bool HasQueryCondition(QueryConditionFlag flags, QueryConditionFlag condition)
	{
		return (static_cast<std::uint8_t>(flags) & static_cast<std::uint8_t>(condition)) != 0;
	}

	// Whether every condition of the second argument is a part of the first argument.
	constexpr bool IsQueryConditionAccepted(QueryConditionFlag accepted, QueryConditionFlag condition)
	{
		return (static_cast<std::uint8_t>(accepted) & static_cast<std::uint8_t>(condition))
			== static_cast<std::uint8_t>(condition);
	}

	// The conditions which the query carries.
	QueryConditionFlag GetQueryCondition(EventQuery const& query);

	// The error of a query which carries a condition which the parser does not read, empty when every condition of the
	// query is accepted. The message is human readable UTF-8 and it names the conditions which are not read, so the
	// caller reports it as it is.
	std::u8string CheckQueryCondition(EventQuery const& query, QueryConditionFlag accepted);

	// Build the event query from the text, the text is not owned by the query and the
	// regular expressions are compiled into the query. Returns std::u8string instead of the query
	// when the text is not acceptable, which means that it does not follow the grammar of
	// GetFilterEbnf(), or that one of its regular expressions is not accepted by re2. The message is
	// human readable UTF-8 and it names the part of the text which is not accepted, so the caller is
	// able to report it as it is. When the query is returned instead, its chain carries exactly one
	// element.
	std::variant<EventQuery, std::u8string> ParseEventQuery(std::u8string_view query);

	// The EBNF table of the event query grammar, it is built once and kept for the whole
	// process, so the temporary resources of the table are only kept in the process as well.
	Potato::EBNF::Ebnf const& GetFilterEbnf();
}
