module;

#include <re2/re2.h>

module UEBabyPramInsightFilterMemoryQuery;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace InsightParser;

	bool IsMemoryTrackerMatched(EventQuery const& query, std::u8string_view tracker_name)
	{
		// The Tracker condition selects the tracker which produced the snapshot, and a query which carries no Tracker
		// condition selects every tracker. The Thread condition is not read by the parsers of the memory channel, and the
		// command line rejects a memory query which carries it instead of ignoring it.
		if (!query.tracker_matcher)
		{
			return true;
		}

		return IsEventNameMatched(*query.tracker_matcher, tracker_name);
	}

	bool IsMemoryTimePointMatched(EventQuery const& query, DurationSec time)
	{
		// The time point of a snapshot is a single point, so the boundary of a range is a part of it: the range covers the
		// points from its beginning to its end. Both brackets select the same snapshots, because a point is contained by a
		// range exactly when it overlaps it.
		if (query.time_ranges.empty())
		{
			return true;
		}

		for (auto const& slice : query.time_ranges)
		{
			if (slice.range.Begin() <= time && time <= slice.range.End())
			{
				return true;
			}
		}

		return false;
	}

	namespace
	{
		// Whether the element matches one segment of a tag name. The element without a regular expression matches every
		// segment.
		bool IsMemorySegmentMatched(EventQuery::ChainElement const& element, std::u8string_view segment)
		{
			return !element.matcher || IsEventNameMatched(*element.matcher, segment);
		}

		// Whether the segments which end at the parent of the matched segment carry the P chain, in the order of the
		// path. The element of the chain which is closest to the matched segment is its parent, and the elements above
		// it are the ancestors which follow it.
		bool MatchMemoryParentChain(
			std::span<std::u8string_view const> segments,
			std::size_t matched_index,
			std::vector<EventQuery::ChainElement> const& chain
		)
		{
			if (chain.size() > matched_index)
			{
				return false;
			}

			std::size_t begin = matched_index - chain.size();
			for (std::size_t index = 0; index < chain.size(); ++index)
			{
				if (!IsMemorySegmentMatched(chain[index], segments[begin + index]))
				{
					return false;
				}
			}
			return true;
		}

		// Whether the segments which begin at the child of the matched segment carry the C chain, in the order of the
		// path.
		bool MatchMemoryChildChain(
			std::span<std::u8string_view const> segments,
			std::size_t matched_index,
			std::vector<EventQuery::ChainElement> const& chain
		)
		{
			if (matched_index + 1 + chain.size() > segments.size())
			{
				return false;
			}

			std::size_t begin = matched_index + 1;
			for (std::size_t index = 0; index < chain.size(); ++index)
			{
				if (!IsMemorySegmentMatched(chain[index], segments[begin + index]))
				{
					return false;
				}
			}
			return true;
		}
	}

	bool IsMemoryTagNameMatched(EventQuery const& query, std::u8string_view tag_full_name)
	{
		if (query.chain.empty() || tag_full_name.empty())
		{
			return false;
		}

		// The segments of the tag name, the separator is '/', and every segment is matched on its own: the single
		// element of the chain matches any one of the segments, and the P and the C condition look at the segments
		// which are next to the matched one.
		std::vector<std::u8string_view> segments;
		std::size_t begin = 0;
		while (true)
		{
			std::size_t separator = tag_full_name.find(u8'/', begin);
			if (separator == std::u8string_view::npos)
			{
				segments.push_back(tag_full_name.substr(begin));
				break;
			}

			segments.push_back(tag_full_name.substr(begin, separator - begin));
			begin = separator + 1;
		}

		auto const& element = query.chain.front();
		for (std::size_t segment_index = 0; segment_index < segments.size(); ++segment_index)
		{
			if (!IsMemorySegmentMatched(element, segments[segment_index]))
			{
				continue;
			}

			if (!query.parent_chain.empty() && !MatchMemoryParentChain(segments, segment_index, query.parent_chain))
			{
				continue;
			}

			if (!query.child_chain.empty() && !MatchMemoryChildChain(segments, segment_index, query.child_chain))
			{
				continue;
			}

			return true;
		}

		return false;
	}
}
