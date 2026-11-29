module;

#include <cassert>
#include <re2/re2.h>

module UEBabyPramInsightFilterEventFilter;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterGameThread;
import UEBabyPramInsightFilterEventSearch;
import UEBabyPramInsightFilterEventStatistic;
import UEBabyPramInsightFilterThreadSearch;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace
{
	// Query grammar:
	//   query      := chain_elem [ '&' condition ]*
	//   condition  := 'Time' '=' time_range+
	//               | 'P' ':' chain
	//               | 'C' ':' chain
	//               | 'Thread' '=' '(' CaretReg ')'
	//               | 'Tracker' '=' '(' CaretReg ')'
	//   chain      := chain_elem ( '->' chain_elem )*
	//   chain_elem := '(' CaretReg ')'    // count every matched event by its name
	//               | '%' '(' CaretReg ')' // merge every matched event into one statistic
	//               | '%%'                 // merge every event into one statistic
	//               | '%'                  // count every event by its name
	//   time_range := '[' TimePoint ',' TimePoint ']' // the occurrence has to be inside the range
	//               | '(' TimePoint ',' TimePoint ')' // the occurrence only has to overlap the range
	//   TimePoint  := Integer 'm' Decimal 's' | Decimal 's' | Integer 's'
	//               | Integer 'm' Integer 's'
	//
	// The pattern '.*' matches every event, so '(' '^.*^' ')' is read as '%', '%' '(' '^.*^' ')' is read
	// as '%%', and neither of the two carries a regular expression: the shortcuts are only about the
	// performance of the query, the selected events are the same.
	//
	// The query chain carries exactly one element, the chain of the P and the C condition may carry more of
	// them. The conditions may be written in any order after the element, every condition may be written at
	// most once, and a query which repeats one of them is rejected.
	//
	// The matching is recursive: the children of a matched event are searched, but a child whose event id is the
	// same as the id of its parent is not counted (its own children are still searched). An element which merges
	// the matched events into one statistic counts a matched event as one whole occurrence, so the subtree of
	// that event is skipped: the merged time of the match is never counted again by a nested event.
	//
	// The text of a CaretReg is '^pattern^': the two '^' which surround it are the delimiters of the
	// terminal, so the characters which the grammar of the query itself uses, ex: '[', ']', '(', ')',
	// '%' and '->', are parsed as a part of the pattern without any escape, while a '^' inside the
	// pattern has to be written as '\^', because the terminal does not accept a bare one.
	//
	// The payload of the terminal excludes the backslash and the caret, so the token always stops at the first
	// caret which is not escaped: without the exclusion of the caret the repeat would swallow every delimiter of
	// the query which follows the pattern, ex: the ')' and the '&' of a condition, and the whole query
	// would be read as one regular expression.
	//
	// The lexical terminals carry the masks CaretReg[1], Integer[2] and Decimal[3], the reduce masks are:
	// 1 Query, 2/3 QueryTail, 4/5/6/7/8 Condition, 9/10 Chain, 11/12/13/14 ChainElem,
	// 15/16 TimeRanges, 17/18 TimeRange, 19/20/21/22 TimePoint.
	static std::u8string_view ebnf_string = u8R"(
CaretReg := '\^(?:[^\\\^]|(?:\\.))*\^' : [1] ;
Integer  := '[0-9]+' : [2] ;
Decimal  := '[0-9]+\.[0-9]+' : [3] ;
$        := '\s+' ;

%%%%

$ := <Query> ;

<Query> := <ChainElem> <QueryTail> : [1] ;

<QueryTail> := : [2] ;
           := <Condition> <QueryTail> : [3] ;

<Condition> := '&' 'Time' '=' <TimeRanges> : [4] ;
           := '&' 'P' ':' <Chain> : [5] ;
           := '&' 'C' ':' <Chain> : [6] ;
           := '&' 'Thread' '=' '(' CaretReg ')' : [7] ;
           := '&' 'Tracker' '=' '(' CaretReg ')' : [8] ;

<Chain> := <ChainElem> : [9] ;
       := <Chain> '->' <ChainElem> : [10] ;

<ChainElem> := '(' CaretReg ')' : [11] ;
          := '%' '(' CaretReg ')' : [12] ;
          := '%%' : [13] ;
          := '%' : [14] ;

<TimeRanges> := <TimeRange> : [15] ;
            := <TimeRanges> <TimeRange> : [16] ;

<TimeRange> := '[' <TimePoint> ',' <TimePoint> ']' : [17] ;
          := '(' <TimePoint> ',' <TimePoint> ')' : [18] ;

<TimePoint> := Integer 'm' Decimal 's' : [19] ;
           := Decimal 's' : [20] ;
           := Integer 's' : [21] ;
           := Integer 'm' Integer 's' : [22] ;
)";

	using UEBabyPram::InsightFilter::EventQuery;
	using UEBabyPram::InsightParser::DurationSec;
	using Potato::Misc::IndexSpan;

	using TimeRange = EventQuery::TimeRange;

	// The partial query which the QueryTail builds, the conditions are applied to it when they are reduced.
	struct QueryTailData
	{
		// The time ranges of the Time condition, they are empty when the tail carries no time condition.
		std::vector<TimeRange> time_ranges;
		// The chain of the P condition, it is empty when the tail carries no P condition.
		std::vector<EventQuery::ChainElement> parent_chain;
		// The chain of the C condition, it is empty when the tail carries no C condition.
		std::vector<EventQuery::ChainElement> child_chain;
		std::shared_ptr<re2::RE2> thread_matcher;
		std::shared_ptr<re2::RE2> tracker_matcher;
	};

	// One condition which the tail reduces, it is applied to the QueryTailData of the tail below it.
	struct ConditionData
	{
		enum class Kind : std::uint8_t
		{
			Time,
			Parent,
			Child,
			Thread,
			Tracker,
		};

		Kind kind = Kind::Time;
		std::vector<TimeRange> time_ranges;
		std::vector<EventQuery::ChainElement> chain;
		std::shared_ptr<re2::RE2> matcher;
	};

	// Compile the regular expression which is carried by the CaretReg token, the token text
	// is "^pattern^" and the delimiters are stripped. Throws std::u8string, which is the message
	// which ParseEventQuery returns, when re2 does not accept the pattern.
	std::shared_ptr<re2::RE2> BuildMatcher(std::u8string_view token)
	{
		if (token.size() < 2)
		{
			std::u8string message = u8"the regular expression is not delimited by '^': ";
			message += token;
			throw message;
		}

		std::string_view pattern{ reinterpret_cast<char const*>(token.data()) + 1, token.size() - 2 };
		re2::RE2::Options options;
		// The error is returned by ParseEventQuery, re2 should not print it a second time.
		options.set_log_errors(false);
		auto matcher = std::make_shared<re2::RE2>(pattern, options);
		if (!matcher->ok())
		{
			std::u8string message = u8"the regular expression is not acceptable: ";
			// The message of re2 is ASCII, so the encoding never fails, and it usually names the
			// pattern itself, ex: "missing ): foo(".
			Potato::Encode::UnicodeEncoder<char, char8_t>::EncodeTo(
				std::string_view{ matcher->error() },
				std::back_inserter(message)
			);
			throw message;
		}
		return matcher;
	}

	// Whether the compiled pattern matches every name, which is the pattern '.*'. The query of such an
	// element is the same as the element which carries no regular expression at all, so the element is
	// turned into the element which matches any event and the matcher is dropped: the kind is matched
	// without running re2 for every event of the trace.
	bool IsMatchEveryName(re2::RE2 const& matcher)
	{
		return std::string_view{ matcher.pattern() } == ".*";
	}

	std::size_t BuildInteger(std::u8string_view token)
	{
		std::size_t value = 0;
		char const* begin = reinterpret_cast<char const*>(token.data());
		char const* end = begin + token.size();
		auto result = std::from_chars(begin, end, value);
		if (result.ec != std::errc{} || result.ptr != end)
		{
			std::u8string message = u8"the integer is not acceptable: ";
			message += token;
			throw message;
		}
		return value;
	}

	double BuildDecimal(std::u8string_view token)
	{
		double value = 0.0;
		char const* begin = reinterpret_cast<char const*>(token.data());
		char const* end = begin + token.size();
		auto result = std::from_chars(begin, end, value, std::chars_format::general);
		if (result.ec != std::errc{} || result.ptr != end)
		{
			std::u8string message = u8"the decimal is not acceptable: ";
			message += token;
			throw message;
		}
		return value;
	}

	DurationSec BuildDuration(std::size_t minutes, double seconds)
	{
		return DurationSec{ static_cast<double>(minutes) * 60.0 + seconds };
	}

	std::vector<TimeRange> BuildTimeRanges(TimeRange range)
	{
		std::vector<TimeRange> ranges;
		ranges.push_back(range);
		return ranges;
	}

	EventQuery::ChainElement BuildChainElement(EventQuery::ChainElement::Kind kind, std::shared_ptr<re2::RE2> matcher)
	{
		if (matcher && IsMatchEveryName(*matcher))
		{
			matcher.reset();
		}

		return EventQuery::ChainElement{ kind, std::move(matcher) };
	}

	// The element of the P and the C condition is only a part of the condition, so it is never counted even when it
	// was written with the syntax of a statistic element.
	std::vector<EventQuery::ChainElement> BuildConditionChain(std::vector<EventQuery::ChainElement> chain)
	{
		for (auto& element : chain)
		{
			element.kind = EventQuery::ChainElement::Kind::ConditionOnly;
		}
		return chain;
	}

	void ApplyCondition(QueryTailData& tail, ConditionData condition)
	{
		switch (condition.kind)
		{
		case ConditionData::Kind::Time:
			if (!tail.time_ranges.empty())
			{
				throw std::u8string{ u8"the query carries more than one Time condition" };
			}
			tail.time_ranges = std::move(condition.time_ranges);
			break;
		case ConditionData::Kind::Parent:
			if (!tail.parent_chain.empty())
			{
				throw std::u8string{ u8"the query carries more than one P condition" };
			}
			tail.parent_chain = BuildConditionChain(std::move(condition.chain));
			break;
		case ConditionData::Kind::Child:
			if (!tail.child_chain.empty())
			{
				throw std::u8string{ u8"the query carries more than one C condition" };
			}
			tail.child_chain = BuildConditionChain(std::move(condition.chain));
			break;
		case ConditionData::Kind::Thread:
			if (tail.thread_matcher)
			{
				throw std::u8string{ u8"the query carries more than one Thread condition" };
			}
			tail.thread_matcher = std::move(condition.matcher);
			break;
		case ConditionData::Kind::Tracker:
			if (tail.tracker_matcher)
			{
				throw std::u8string{ u8"the query carries more than one Tracker condition" };
			}
			tail.tracker_matcher = std::move(condition.matcher);
			break;
		}
	}
}


namespace UEBabyPram::InsightFilter
{
	Potato::EBNF::Ebnf const& GetFilterEbnf()
	{
		static Potato::EBNF::Ebnf const ebnf{ ebnf_string };
		return ebnf;
	}

	std::variant<EventQuery, std::u8string> ParseEventQuery(std::u8string_view query)
	{
		using namespace Potato::EBNF;

		try
		{
			EbnfProcessor processor;

			auto handle_symbol = [&](SymbolInfo symbol, std::size_t user_mask) -> std::any
			{
				std::u8string_view token = symbol.TokenIndex.Slice(query);
				switch (user_mask)
				{
				case 1:
					return BuildMatcher(token);
				case 2:
					return BuildInteger(token);
				case 3:
					return BuildDecimal(token);
				default:
					return {};
				}
			};

			auto handle_reduce = [](SymbolInfo, ReduceProduction production) -> std::any
			{
				switch (production.UserMask)
				{
				case 1:
				{
					// The chain of the query carries exactly one element, the element carries the statistic of the
					// query.
					EventQuery result;
					result.chain.push_back(production[0].Consume<EventQuery::ChainElement>());
					QueryTailData tail = production[1].Consume<QueryTailData>();
					result.time_ranges = std::move(tail.time_ranges);
					result.parent_chain = std::move(tail.parent_chain);
					result.child_chain = std::move(tail.child_chain);
					// The conditions are a part of the query as well: without them the query would silently count
					// every thread and every tracker, which is what a query without the condition means.
					result.thread_matcher = std::move(tail.thread_matcher);
					result.tracker_matcher = std::move(tail.tracker_matcher);
					return result;
				}
				case 2:
					return QueryTailData{};
				case 3:
				{
					// The conditions may be written in any order, so the condition is applied to the tail which
					// follows it.
					ConditionData condition = production[0].Consume<ConditionData>();
					QueryTailData tail = production[1].Consume<QueryTailData>();
					ApplyCondition(tail, std::move(condition));
					return tail;
				}
				case 4:
				{
					ConditionData condition;
					condition.kind = ConditionData::Kind::Time;
					condition.time_ranges = production[3].Consume<std::vector<TimeRange>>();
					return condition;
				}
				case 5:
				{
					ConditionData condition;
					condition.kind = ConditionData::Kind::Parent;
					condition.chain = production[3].Consume<std::vector<EventQuery::ChainElement>>();
					return condition;
				}
				case 6:
				{
					ConditionData condition;
					condition.kind = ConditionData::Kind::Child;
					condition.chain = production[3].Consume<std::vector<EventQuery::ChainElement>>();
					return condition;
				}
				case 7:
				case 8:
				{
					// The Thread condition and the Tracker condition carry their regular expression at the same place,
					// the pattern between the parentheses.
					ConditionData condition;
					condition.kind = production.UserMask == 7 ? ConditionData::Kind::Thread : ConditionData::Kind::Tracker;
					condition.matcher = production[4].Consume<std::shared_ptr<re2::RE2>>();
					return condition;
				}
				case 9:
				{
					std::vector<EventQuery::ChainElement> chain;
					chain.push_back(production[0].Consume<EventQuery::ChainElement>());
					return chain;
				}
				case 10:
				{
					auto chain = production[0].Consume<std::vector<EventQuery::ChainElement>>();
					chain.push_back(production[2].Consume<EventQuery::ChainElement>());
					return chain;
				}
				case 11:
				{
					// (^Regex^): every matched event is counted by its own name.
					auto matcher = production[1].Consume<std::shared_ptr<re2::RE2>>();
					return BuildChainElement(EventQuery::ChainElement::Kind::QueryAndStatistic, std::move(matcher));
				}
				case 12:
				{
					// %(^Regex^): every matched event is merged into one statistic.
					auto matcher = production[2].Consume<std::shared_ptr<re2::RE2>>();
					return BuildChainElement(EventQuery::ChainElement::Kind::QueryAndStatisticMerged, std::move(matcher));
				}
				case 13:
				{
					// %% matches every event and merges the timing of all of them into one statistic, which is the
					// shortcut of %(^.*^).
					return BuildChainElement(EventQuery::ChainElement::Kind::QueryAndStatisticMerged, std::shared_ptr<re2::RE2>{});
				}
				case 14:
				{
					// % matches every event, it is the shortcut of (^.*^).
					return BuildChainElement(EventQuery::ChainElement::Kind::QueryAndStatistic, std::shared_ptr<re2::RE2>{});
				}
				case 15:
					return BuildTimeRanges(production[0].Consume<TimeRange>());
				case 16:
				{
					auto ranges = production[0].Consume<std::vector<TimeRange>>();
					ranges.push_back(production[1].Consume<TimeRange>());
					return ranges;
				}
				case 17:
				case 18:
				{
					// The bracket decides whether the whole occurrence has to be inside the range or whether an
					// overlap is enough.
					DurationSec begin = production[1].Consume<DurationSec>();
					DurationSec end = production[3].Consume<DurationSec>();
					EventQuery::TimeRangeKind kind = production.UserMask == 17
						? EventQuery::TimeRangeKind::Contained
						: EventQuery::TimeRangeKind::Overlap;
					return TimeRange{ IndexSpan<DurationSec>{ begin, end }, kind };
				}
				case 19:
					return BuildDuration(production[0].Consume<std::size_t>(), production[2].Consume<double>());
				case 20:
					return DurationSec{ production[0].Consume<double>() };
				case 21:
					return DurationSec{ static_cast<double>(production[0].Consume<std::size_t>()) };
				case 22:
					return BuildDuration(production[0].Consume<std::size_t>(), static_cast<double>(production[2].Consume<std::size_t>()));
				default:
					return {};
				}
			};

			processor.SetObserverTable(GetFilterEbnf(), handle_symbol, handle_reduce);

			if (!Process(processor, query))
			{
				std::u8string message = u8"the query does not follow the grammar which GetFilterEbnf() describes";
				// The processor stops at the text which it is not able to accept and reports the
				// position where it stopped, so the rest of the text is the offending part. The
				// position is clamped, it points to the end of the text when the text ended too
				// early.
				std::size_t position = std::min(processor.GetRequireTokenIndex(), query.size());
				if (position < query.size())
				{
					message += u8", the text from here is not accepted: <";
					message += query.substr(position);
					message += u8">";
				}
				else if (query.empty())
				{
					message += u8", the query is empty";
				}
				else {
					message += u8", the text ended too early";
				}
				return message;
			}

			return processor.GetData<EventQuery>();
		}
		catch (std::u8string error)
		{
			return error;
		}
		catch (std::exception const& error)
		{
			// The query is built with std::any, so a failed type cast (std::bad_any_cast) is the
			// only expected standard exception here, it means that the text is not acceptable.
			std::u8string message = u8"the query is not acceptable: ";
			Potato::Encode::UnicodeEncoder<char, char8_t>::EncodeTo(
				std::string_view{ error.what() },
				std::back_inserter(message)
			);
			return message;
		}
	}

	QueryConditionFlag GetQueryCondition(EventQuery const& query)
	{
		QueryConditionFlag condition = static_cast<QueryConditionFlag>(0);

		if (!query.time_ranges.empty())
		{
			condition = condition | QueryConditionFlag::Time;
		}

		if (query.thread_matcher)
		{
			condition = condition | QueryConditionFlag::Thread;
		}

		if (query.tracker_matcher)
		{
			condition = condition | QueryConditionFlag::Tracker;
		}

		if (!query.parent_chain.empty())
		{
			condition = condition | QueryConditionFlag::Parent;
		}

		if (!query.child_chain.empty())
		{
			condition = condition | QueryConditionFlag::Child;
		}

		return condition;
	}

	std::u8string CheckQueryCondition(EventQuery const& query, QueryConditionFlag accepted)
	{
		QueryConditionFlag condition = GetQueryCondition(query);
		std::u8string rejected;

		auto reject = [&rejected, condition, accepted](QueryConditionFlag flag, std::u8string_view name) {
			if (!HasQueryCondition(condition, flag) || IsQueryConditionAccepted(accepted, flag))
			{
				return;
			}

			if (!rejected.empty())
			{
				rejected += u8", ";
			}
			rejected += name;
		};

		reject(QueryConditionFlag::Time, u8"Time");
		reject(QueryConditionFlag::Thread, u8"Thread");
		reject(QueryConditionFlag::Tracker, u8"Tracker");
		reject(QueryConditionFlag::Parent, u8"P");
		reject(QueryConditionFlag::Child, u8"C");

		if (rejected.empty())
		{
			return {};
		}

		std::u8string message = u8"the condition <";
		message += rejected;
		message += u8"> is not read by this mode, so the query is rejected instead of the condition being ignored";
		return message;
	}
}
