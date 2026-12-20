// Runtime checks of the versioned query of ContextSwitchEventList: the retained blocks, the per-thread
// version, the position of a range relative to the retained time range, and the forced final query.

import std;
import UEBabyPramInsightParser;
import Potato;

using UEBabyPram::InsightParser::ContextSwitchEventList;
using UEBabyPram::InsightParser::DurationSec;
using UEBabyPram::InsightParser::ThreadSystemID;
using Potato::Misc::IndexSpan;

namespace
{
	std::size_t FailureCount = 0;
	std::size_t CheckCount = 0;

	void Check(bool condition, std::string_view what)
	{
		++CheckCount;
		if (!condition)
		{
			++FailureCount;
			std::println("FAILED: {}", what);
		}
	}

	// Add one complete block of events whose ranges are consecutive milliseconds. The block covers
	// [base, base + event_block_capacity * 0.001] and the returned value is the query area version.
	std::size_t AddBlock(ContextSwitchEventList& list, ThreadSystemID thread_id, std::size_t block_index)
	{
		DurationSec const base{ static_cast<double>(block_index) * static_cast<double>(ContextSwitchEventList::event_block_capacity) * 0.001 };
		std::size_t version = 0;
		for (std::size_t index = 0; index < ContextSwitchEventList::event_block_capacity; ++index)
		{
			DurationSec const begin{ base.count() + static_cast<double>(index) * 0.001 };
			DurationSec const end{ begin.count() + 0.001 };
			version = list.AddContextSwitchEvent(thread_id, 0, IndexSpan<DurationSec>{ begin, end });
		}
		return version;
	}

	bool Near(double left, double right)
	{
		return std::abs(left - right) < 1e-9;
	}
}

int main()
{
	ContextSwitchEventList list;
	ThreadSystemID const thread_id{ 1 };
	IndexSpan<DurationSec> const first_range{ DurationSec{ 0.0 }, DurationSec{ 0.0025 } };

	// No block has arrived yet, so the range is still in the future.
	{
		auto result = list.QueryContextSwitchStatis(thread_id, first_range, 0, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Right, "an empty query area places a range on the right");
		Check(!result.queried, "an empty query area does not answer without a forced query");
	}

	// The first block covers [0, 16.384]. The range ends inside it and is answered, and the version it reports
	// is the version which a later query has to pass to avoid walking the same blocks again.
	std::size_t const first_version = AddBlock(list, thread_id, 0);
	Check(first_version == 1, "the first block makes the global version 1");
	{
		auto result = list.QueryContextSwitchStatis(thread_id, first_range, 0, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Middle, "the range ends inside the first block");
		Check(result.queried, "the first block answers the range");
		Check(result.thread_version == 1, "the thread version is the count of its blocks");
		Check(Near(result.statis.removed_context_switch_time.count(), 0.0025), "the active time is clipped to the range");
		Check(result.statis.switch_count == 3, "the range overlaps three events");
	}

	{
		auto result = list.QueryContextSwitchStatis(thread_id, first_range, 1, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Middle, "the range is still in the middle");
		Check(!result.queried, "a known version does not walk the blocks again");
	}

	// A range which ends after the retained blocks is still pending. It becomes answerable when the next
	// block is written, and the version from the first block lets the query notice the new block.
	IndexSpan<DurationSec> const future_range{ DurationSec{ 17.0005 }, DurationSec{ 17.4995 } };
	{
		auto result = list.QueryContextSwitchStatis(thread_id, future_range, 0, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Right, "the range ends after the first block");
		Check(!result.queried, "a range in the future is not answered without force");
	}

	std::size_t const second_version = AddBlock(list, thread_id, 1);
	Check(second_version == 2, "the second block makes the global version 2");
	{
		auto result = list.QueryContextSwitchStatis(thread_id, future_range, first_version, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Middle, "the range ends inside the second block");
		Check(result.queried, "the new block answers the range with the old known version");
		Check(result.statis.switch_count == 500, "the half second range overlaps 500 events");
	}

	// After four blocks the retention policy drops the earliest block. A range before the retained time
	// range is abandoned with the fallback statistic unless the query is forced.
	AddBlock(list, thread_id, 2);
	AddBlock(list, thread_id, 3);
	IndexSpan<DurationSec> const old_range{ DurationSec{ 0.0 }, DurationSec{ 0.1 } };
	{
		auto result = list.QueryContextSwitchStatis(thread_id, old_range, 0, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Left, "the old range is before the retained blocks");
		Check(!result.queried, "an old range is not answered without force");
	}
	{
		auto result = list.QueryContextSwitchStatis(thread_id, old_range, 0, true);
		Check(result.position == ContextSwitchEventList::QueryPosition::Left, "the forced query still reports the old position");
		Check(result.queried, "a forced query answers even when the range is old");
		Check(Near(result.statis.removed_context_switch_time.count(), 0.1), "an abandoned range falls back to its whole time");
		Check(result.statis.switch_count == 0, "an abandoned range has no context switch");
	}

	// Another thread has no blocks of its own, so its range is still on the right and is not answered.
	{
		auto result = list.QueryContextSwitchStatis(ThreadSystemID{ 2 }, first_range, 0, false);
		Check(result.position == ContextSwitchEventList::QueryPosition::Right, "another thread has no retained blocks");
		Check(!result.queried, "another thread is not answered by the blocks of the first thread");
	}

	if (FailureCount != 0)
	{
		std::println("{} check(s), {} failure(s)", CheckCount, FailureCount);
		return 1;
	}
	std::println("{} check(s), 0 failure(s)", CheckCount);
	return 0;
}
