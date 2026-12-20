// Runtime checks of the versioned query of GameFrameRecoder: the input blocks, the per-thread version,
// the position of a time point relative to the retained frames, the retention policy and the forced query.

import std;
import UEBabyPramInsightParser;

using UEBabyPram::InsightParser::DurationSec;
using UEBabyPram::InsightParser::EventID;
using UEBabyPram::InsightParser::GameFrameRecoder;
using UEBabyPram::InsightParser::ThreadCPUEventEntry;
using UEBabyPram::InsightParser::ThreadCPUEventView;
using UEBabyPram::InsightParser::ThreadID;
using UEBabyPram::InsightParser::ThreadSystemID;

namespace
{
	std::size_t FailureCount = 0;
	std::size_t CheckCount = 0;

	void Check(bool condition, std::string_view what)
	{
		++CheckCount;
		if (!condition)
		{
			std::println("FAILED: {}", what);
			++FailureCount;
		}
	}

	// Add one complete block of frames whose ranges are consecutive ten milliseconds. The block covers
	// [base, base + 128 * 0.01] and the returned value is the query area version.
	std::size_t AddBlock(GameFrameRecoder& recoder, std::size_t block_index)
	{
		std::size_t version = 0;
		for (std::size_t index = 0; index < GameFrameRecoder::frame_block_capacity; ++index)
		{
			std::size_t const frame_index = block_index * GameFrameRecoder::frame_block_capacity + index;
			DurationSec const begin{ static_cast<double>(frame_index) * 0.01 };
			DurationSec const end{ begin.count() + 0.01 };
			ThreadCPUEventEntry entries[] = {
				{ EventID{ 100 }, begin, 0 },
				{ EventID{}, end, 0 }
			};
			ThreadCPUEventView view{
				ThreadID{ 1 },
				ThreadSystemID{ 10 },
				std::span<ThreadCPUEventEntry const>{ entries },
				0
			};
			version = recoder.OnCPUStackTree(view);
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
	GameFrameRecoder::Config config;
	config.max_query_block_count = 3;
	config.min_query_time_span = DurationSec{ 1 };
	config.max_cache_block_count = 10;
	GameFrameRecoder recoder{ config };
	recoder.RecordThread(ThreadID{ 1 }, ThreadSystemID{ 10 }, "GameThread");
	recoder.RecordEvent(EventID{ 100 }, std::u8string_view{ u8"Frame" });

	ThreadSystemID const game_thread{ 10 };

	// No frame block has arrived yet, so the point is still in the future.
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 0.055 }, 0, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Right, "an empty query area places a point on the right");
		Check(!result.queried, "an empty query area does not answer without a forced query");
	}

	// The first block covers frames 0..127, with frame 5 covering [0.05, 0.06]. The point is answered,
	// and the version it reports is the version which a later query has to pass to avoid scanning again.
	std::size_t const first_version = AddBlock(recoder, 0);
	Check(first_version == 1, "the first block makes the global version 1");
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 0.055 }, 0, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Middle, "the point is inside the first block");
		Check(result.queried, "the first block answers the point");
		Check(result.thread_version == 1, "the thread version is the count of its blocks");
		Check(result.frame && result.frame->frame_index == 5, "the point is carried by frame 5");
		Check(result.frame && Near(result.frame->time_range.Begin().count(), 0.05), "frame 5 begins at 0.05");
	}
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 0.055 }, 1, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Middle, "the point is still in the middle");
		Check(!result.queried, "a known version does not walk the retained frames again");
	}

	// A point after the first block is still pending and becomes answerable when the next block arrives.
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 1.505 }, 0, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Right, "the point is after the first block");
		Check(!result.queried, "a future point is not answered without force");
	}

	std::size_t const second_version = AddBlock(recoder, 1);
	Check(second_version == 2, "the second block makes the global version 2");
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 1.505 }, first_version, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Middle, "the point is inside the second block");
		Check(result.queried, "the new block answers the point with the old known version");
		Check(result.frame && result.frame->frame_index == 150, "the point is carried by frame 150");
	}

	// After four blocks the retention policy drops the earliest block. A point before the retained time
	// range is abandoned without force, and a forced query answers it with no frame.
	AddBlock(recoder, 2);
	AddBlock(recoder, 3);
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 0.055 }, 0, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Left, "the old point is before the retained blocks");
		Check(!result.queried, "an old point is not answered without force");
	}
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 0.055 }, 0, true);
		Check(result.position == GameFrameRecoder::QueryPosition::Left, "the forced query still reports the old position");
		Check(result.queried, "a forced query answers even when the point is old");
		Check(!result.frame, "an abandoned point carries no frame");
	}

	// A point after the whole flushed trace is answered by the forced query without a frame.
	{
		auto result = recoder.QueryFrame(game_thread, DurationSec{ 6.0 }, 0, true);
		Check(result.position == GameFrameRecoder::QueryPosition::Right, "the point is after the last frame");
		Check(result.queried, "a forced query answers a point after the trace");
		Check(!result.frame, "a point after the trace carries no frame");
	}

	// Another thread has no frame blocks of its own.
	{
		auto result = recoder.QueryFrame(ThreadSystemID{ 11 }, DurationSec{ 0.055 }, 0, false);
		Check(result.position == GameFrameRecoder::QueryPosition::Right, "another thread has no retained frames");
		Check(!result.queried, "another thread is not answered by the frames of the game thread");
	}

	if (FailureCount != 0)
	{
		std::println("{} check(s), {} failure(s)", CheckCount, FailureCount);
		return 1;
	}
	std::println("{} check(s), 0 failure(s)", CheckCount);
	return 0;
}
