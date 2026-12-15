import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightFilterMemoryQuery;
import UEBabyPramInsightParser;
import Potato;
import std;

using namespace UEBabyPram::InsightFilter;
using namespace UEBabyPram::InsightParser;

namespace
{
	int failed = 0;

	void Check(bool condition, std::string_view message)
	{
		if (!condition)
		{
			++failed;
			std::cout << "FAILED: " << message << '\n';
		}
	}

	EventQuery Parse(std::u8string_view text)
	{
		auto result = ParseEventQuery(text);
		if (auto error = std::get_if<std::u8string>(&result))
		{
			++failed;
			std::cout << "FAILED: the query is not accepted: "
				<< std::string_view{ reinterpret_cast<char const*>(error->data()), error->size() } << '\n';
			return {};
		}
		return std::get<EventQuery>(std::move(result));
	}

	std::vector<std::size_t> Collect(
		EventQueryMapping const& mapping,
		ThreadCPUEventView scope,
		std::size_t query_index
	)
	{
		std::vector<std::size_t> ids;
		mapping.ForEachMatchedEvent(scope, [&](EventQueryMapping::EventMatch const& match) {
			if (match.query_index == query_index)
			{
				ids.push_back(match.event_view.event_id.id);
			}
		});
		return ids;
	}

	void CheckMatches(
		EventQueryMapping const& mapping,
		ThreadCPUEventView scope,
		std::size_t query_index,
		std::vector<std::size_t> expected,
		std::string_view message
	)
	{
		auto actual = Collect(mapping, scope, query_index);
		bool same = actual == expected;
		if (!same)
		{
			++failed;
			std::cout << "FAILED: " << message << " expected <";
			for (auto id : expected) { std::cout << id << ' '; }
			std::cout << "> actual <";
			for (auto id : actual) { std::cout << id << ' '; }
			std::cout << ">\n";
		}
	}
}

int main()
{
	// The synthetic stack tree:
	//   Root
	//     A
	//       A        the same id as its parent, so it is not counted, but its subtree is searched
	//         X
	//     B
	ThreadCPUEventEntry events[] = {
		{ EventID{ 1 }, DurationSec{ 0.0 }, 0 },
		{ EventID{ 2 }, DurationSec{ 1.0 }, 1 },
		{ EventID{ 2 }, DurationSec{ 2.0 }, 2 },
		{ EventID{ 4 }, DurationSec{ 2.5 }, 3 },
		{ EventID{}, DurationSec{ 2.6 }, 3 },
		{ EventID{}, DurationSec{ 3.0 }, 2 },
		{ EventID{}, DurationSec{ 4.0 }, 1 },
		{ EventID{ 3 }, DurationSec{ 4.0 }, 1 },
		{ EventID{}, DurationSec{ 5.0 }, 1 },
		{ EventID{}, DurationSec{ 6.0 }, 0 },
	};

	ThreadCPUEventView scope{
		ThreadID{ 1 },
		ThreadSystemID{ 1 },
		std::span<ThreadCPUEventEntry const>{ events },
		3
	};

	std::vector<std::u8string_view> query_texts{
		u8"(^A^)",
		u8"%",
		u8"(^X^)&P:(^Root^)",
		u8"(^X^)&P:(^Root^)->(^A^)",
		u8"(^X^)&P:(^A^)->(^Root^)",
		u8"(^Root^)&C:(^A^)->(^X^)",
		u8"(^Root^)&C:(^A^)->(^B^)",
		u8"(^Root^)&C:(^B^)",
		u8"(^A^)&Time=[1s,4s]",
		u8"(^A^)&Time=[1s,3s]",
		u8"(^A^)&Time=(1s,3s)",
		u8"(^A^)&Time=[1s,3s](0s,10s)",
		u8"%%",
		u8"(^A^)&P:%",
		u8"(^A^)&C:%",
		u8"(^Root|A^)",
		u8"%(^Root|A^)",
		u8"(^Root|A^)&C:(^X^)",
	};

	EventQueryMapping::Config config;
	for (auto text : query_texts)
	{
		config.queries.push_back(Parse(text));
	}

	EventQueryMapping mapping(std::move(config));
	mapping.AddEvent(EventID{ 1 }, std::u8string_view{ u8"Root" });
	mapping.AddEvent(EventID{ 2 }, std::u8string_view{ u8"A" });
	mapping.AddEvent(EventID{ 3 }, std::u8string_view{ u8"B" });
	mapping.AddEvent(EventID{ 4 }, std::u8string_view{ u8"X" });

	CheckMatches(mapping, scope, 0, { 2, 2 }, "(^A^) reports the recursive A calls separately");
	CheckMatches(mapping, scope, 1, { 4, 2, 2, 3, 1 }, "% reports every event, including the recursive A calls");
	CheckMatches(mapping, scope, 2, { 4 }, "P:(^Root^) selects the root ancestor");
	CheckMatches(mapping, scope, 3, { 4 }, "P:(^Root^)->(^A^) matches the ancestors in the call order");
	CheckMatches(mapping, scope, 4, {}, "P:(^A^)->(^Root^) is not the call order");
	CheckMatches(mapping, scope, 5, { 1 }, "C:(^A^)->(^X^) matches the descendants in the call order");
	CheckMatches(mapping, scope, 6, {}, "C:(^A^)->(^B^) requires B to be below A");
	CheckMatches(mapping, scope, 7, { 1 }, "C:(^B^) selects the root of B");
	CheckMatches(mapping, scope, 8, { 2, 2 }, "[1s,4s] contains both A calls");
	CheckMatches(mapping, scope, 9, { 2 }, "[1s,3s] only contains the inner A call");
	CheckMatches(mapping, scope, 10, { 2, 2 }, "(1s,3s) overlaps both A calls");
	CheckMatches(mapping, scope, 11, { 2, 2 }, "the ranges are applied with their own bracket");
	CheckMatches(mapping, scope, 12, { 4, 2, 2, 3, 1 }, "%% reports every match, the caller collapses the merged statistic");
	CheckMatches(mapping, scope, 13, { 2, 2 }, "P:% matches any ancestor");
	CheckMatches(mapping, scope, 14, { 2, 2 }, "C:% matches any descendant");
	CheckMatches(mapping, scope, 15, { 2, 2, 1 }, "(^Root|A^) reports the recursive matches separately");
	CheckMatches(mapping, scope, 16, { 2, 2, 1 }, "%(^Root|A^) reports every match, the caller collapses the merged statistic");
	CheckMatches(mapping, scope, 17, { 2, 2, 1 }, "the positive C result of A is reused for its ancestor Root");

	bool merged_flag_ok = true;
	std::size_t merged_match_count = 0;
	std::size_t non_merged_match_count = 0;
	mapping.ForEachMatchedEvent(scope, [&](EventQueryMapping::EventMatch const& match)
	{
		if (match.query_index == 12)
		{
			++merged_match_count;
			merged_flag_ok = merged_flag_ok && match.is_merged;
		}
		else if (match.query_index == 0)
		{
			++non_merged_match_count;
			merged_flag_ok = merged_flag_ok && !match.is_merged;
		}
	});
	Check(merged_flag_ok && merged_match_count > 0 && non_merged_match_count > 0, "EventMatch carries the merged kind of its query");

	// The one-pass walk of the whole tree reports the events in the order in which they end, and the number of
	// stack entries which remain valid after the pop is the depth of the event.
	std::array<ThreadCPUEventView::EventStackEntry, 4> find_stack;
	std::vector<std::size_t> for_each_ids;
	std::vector<std::size_t> for_each_depths;
	std::size_t for_each_count = scope.ForEachEvent(
		std::span<EventID const>{},
		find_stack,
		[&](ThreadCPUEventView::EventView const& event_view, std::size_t depth, DurationSec)
		{
			for_each_ids.push_back(event_view.event_id.id);
			for_each_depths.push_back(depth);
			return true;
		}
	);
	Check(for_each_count == 5, "ForEachEvent visits every event once");
	Check((for_each_ids == std::vector<std::size_t>{ 4, 2, 2, 3, 1 }), "ForEachEvent reports the events in the order in which they end");
	Check((for_each_depths == std::vector<std::size_t>{ 3, 2, 1, 1, 0 }), "ForEachEvent reports the depth of every event");

	// The exclude time variant accumulates the gaps between the direct children of the event on the stack: X is
	// 0.1, the inner A is 0.9, the outer A is 2.0, B is 1.0 and Root is 2.0.
	std::vector<DurationSec> for_each_exclude_times;
	std::size_t exclude_count = scope.ForEachEvent(
		std::span<EventID const>{},
		find_stack,
		[&](ThreadCPUEventView::EventView const&, std::size_t, DurationSec exclude_time)
		{
			for_each_exclude_times.push_back(exclude_time);
			return true;
		},
		true
	);
	Check(exclude_count == 5, "ForEachEvent visits every event once in the exclude time mode");
	std::vector<double> expected_exclude_times{ 0.1, 0.9, 2.0, 1.0, 2.0 };
	bool exclude_times_ok = for_each_exclude_times.size() == expected_exclude_times.size();
	for (std::size_t index = 0; exclude_times_ok && index < expected_exclude_times.size(); ++index)
	{
		exclude_times_ok = std::abs(for_each_exclude_times[index].count() - expected_exclude_times[index]) < 1.0e-9;
	}
	Check(exclude_times_ok, "ForEachEvent accumulates the exclude time on the stack");

	EventID only_a[] = { EventID{ 2 } };
	std::size_t only_a_count = scope.ForEachEvent(
		only_a,
		find_stack,
		[](ThreadCPUEventView::EventView const&, std::size_t, DurationSec) { return true; }
	);
	Check(only_a_count == 2, "ForEachEvent only visits the requested event ids");

	std::size_t stopped_count = scope.ForEachEvent(
		std::span<EventID const>{},
		find_stack,
		[](ThreadCPUEventView::EventView const&, std::size_t, DurationSec) { return false; }
	);
	Check(stopped_count == 1, "ForEachEvent stops at the first event when the visitor returns false");

	std::array<ThreadCPUEventView::EventStackEntry, 3> too_small_stack;
	std::size_t too_small_count = scope.ForEachEvent(
		std::span<EventID const>{},
		too_small_stack,
		[](ThreadCPUEventView::EventView const&, std::size_t, DurationSec) { return true; }
	);
	Check(too_small_count == 0, "ForEachEvent refuses a stack which is smaller than max_depth + 1");

	// The storage is the persistent version of the view: it copies the events of the tree, and it is converted back
	// into a view over the copies, so the view stays valid after the storage of the analysis is reused.
	ThreadCPUEvent storage{ scope };
	ThreadCPUEventView stored_scope = storage;
	Check(stored_scope.thread_id == scope.thread_id, "the storage keeps the thread id of the tree");
	Check(stored_scope.system_thread_id == scope.system_thread_id, "the storage keeps the system thread id of the tree");
	Check(stored_scope.max_depth == scope.max_depth, "the storage keeps the largest depth of the tree");
	Check(stored_scope.view.size() == scope.view.size(), "the storage copies every event of the tree");
	Check(
		stored_scope.view.front().event_id == scope.view.front().event_id
		&& stored_scope.view.back().event_id == scope.view.back().event_id
		&& stored_scope.view.back().time == scope.view.back().time,
		"the storage copies the events in the order of the call"
	);
	Check(
		stored_scope.GetTimeRange().has_value()
		&& scope.GetTimeRange().has_value()
		&& stored_scope.GetTimeRange()->Begin() == scope.GetTimeRange()->Begin()
		&& stored_scope.GetTimeRange()->End() == scope.GetTimeRange()->End(),
		"the stored view carries the time range of the tree"
	);
	Check(Collect(mapping, stored_scope, 1) == Collect(mapping, scope, 1), "the stored view matches the queries of the tree");

	// A storage which is kept is reused for the next tree instead of being created again.
	ThreadCPUEvent reused_storage;
	Check(reused_storage.events.empty(), "a default storage carries no event");
	reused_storage.Assign(scope);
	ThreadCPUEventView reused_scope = reused_storage;
	Check(reused_scope.view.size() == scope.view.size(), "Assign replaces the stored tree with the tree of the view");

	// The quick filters only check the thread and the time conditions of the queries, so a tree which no query can
	// count is dropped without walking its events.
	EventQueryMapping::Config thread_config;
	thread_config.queries.push_back(Parse(u8"(^A^)&Thread=(^Worker^)"));
	EventQueryMapping thread_mapping(std::move(thread_config));
	thread_mapping.AddThread(ThreadID{ 1 }, ThreadSystemID{ 1 }, "Worker");

	Check(thread_mapping.IsThreadMatched(ThreadID{ 1 }), "the thread condition matches the Worker thread");
	Check(!thread_mapping.IsThreadMatched(ThreadID{ 2 }), "the thread condition rejects every other thread");

	EventQueryMapping::Config time_config;
	time_config.queries.push_back(Parse(u8"(^A^)&Time=[0s,2s]"));
	EventQueryMapping time_mapping(std::move(time_config));

	auto time_span = [](double begin, double end)
	{
		return Potato::Misc::IndexSpan<DurationSec>{ DurationSec{ begin }, DurationSec{ end } };
	};

	Check(time_mapping.IsTreeTimeMatched(time_span(0.0, 1.0)), "the time condition matches the overlapping range");
	Check(!time_mapping.IsTreeTimeMatched(time_span(3.0, 5.0)), "the time condition rejects the other range");
	Check(time_mapping.IsThreadTimeMatched(ThreadID{ 9 }, time_span(0.0, 1.0)), "the time condition alone keeps the tree");
	Check(!time_mapping.IsThreadTimeMatched(ThreadID{ 9 }, time_span(3.0, 5.0)), "no query matches the thread and the range");

	// The overload with the stack tree reads the thread and the time range from it.
	ThreadCPUEventEntry late_events[] = {
		{ EventID{ 1 }, DurationSec{ 3.0 }, 0 },
		{ EventID{}, DurationSec{ 5.0 }, 0 },
	};
	ThreadCPUEventView late_scope{
		ThreadID{ 2 },
		ThreadSystemID{ 2 },
		std::span<ThreadCPUEventEntry const>{ late_events },
		1
	};

	Check(time_mapping.IsThreadTimeMatched(scope), "the tree overload reads the thread and the range of the tree");
	Check(!time_mapping.IsThreadTimeMatched(late_scope), "the tree overload rejects the tree which no query can count");


	// The memory tag name is matched segment by segment.
	auto matches_tag = [](std::u8string_view query, std::u8string_view tag)
	{
		auto event_query = Parse(query);
		return IsMemoryTagNameMatched(event_query, tag);
	};

	Check(matches_tag(u8"(^B^)", u8"A/B/C"), "the single element matches any segment");
	Check(!matches_tag(u8"(^D^)", u8"A/B/C"), "a segment which is not in the name is not matched");
	Check(matches_tag(u8"(^B^)&P:(^A^)", u8"A/B/C"), "P matches the parent segment");
	Check(matches_tag(u8"(^B^)&C:(^C^)", u8"A/B/C"), "C matches the child segment");
	Check(!matches_tag(u8"(^B^)&P:(^C^)", u8"A/B/C"), "P does not match a child segment");
	Check(!matches_tag(u8"(^B^)&C:(^A^)", u8"A/B/C"), "C does not match a parent segment");
	Check(matches_tag(u8"%&C:(^C^)", u8"A/B/C"), "% matches the segment which carries C");
	Check(!matches_tag(u8"%&C:(^C^)", u8"A/B"), "% needs a segment which carries C");
	Check(matches_tag(u8"(^C^)&P:(^A^)->(^B^)", u8"A/B/C/D"), "P matches the consecutive parent segments in order");
	Check(matches_tag(u8"(^B^)&C:(^C^)->(^D^)", u8"A/B/C/D"), "C matches the consecutive child segments in order");
	Check(!matches_tag(u8"(^B^)&C:(^D^)->(^C^)", u8"A/B/C/D"), "C requires the child segments in order");

	auto contained = Parse(u8"(^A^)&Time=[1s,2s]");
	Check(IsMemoryTimePointMatched(contained, DurationSec{ 1.5 }), "[1s,2s] contains 1.5s");
	Check(!IsMemoryTimePointMatched(contained, DurationSec{ 2.5 }), "[1s,2s] does not contain 2.5s");
	auto overlap = Parse(u8"(^A^)&Time=(1s,2s)");
	Check(IsMemoryTimePointMatched(overlap, DurationSec{ 1.5 }), "(1s,2s) contains 1.5s");

	if (failed != 0)
	{
		std::cout << failed << " check(s) failed\n";
		return 1;
	}

	std::cout << "QueryMatchTest Pass!\n";
	return 0;
}
