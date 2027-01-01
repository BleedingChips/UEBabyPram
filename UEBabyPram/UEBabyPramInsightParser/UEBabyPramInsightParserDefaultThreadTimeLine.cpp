module;
#include <cassert>

module UEBabyPramInsightParserDefaultThreadTimeLine;

import UEBabyPramInsightParser;
import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserThreadCPUEvent;
import std;

namespace UEBabyPram::InsightParser
{
	DefaultThreadTimeLine::DefaultThreadTimeLine(ThreadID thread_id, DefaultThreadTimeLineReceiver& receiver)
		: thread_id(thread_id), event(thread_id, ThreadSystemID{}), receiver(receiver)
	{
	}

	void DefaultThreadTimeLine::AppendBeginEvent(double start_time, std::uint32_t event_id)
	{
		auto start_time_duration = DurationSec{ start_time };
		if (depth == 0)
		{
			// The receiver may have replaced the tree with a recycled one of another thread, so the identity of this
			// timeline is restored at the beginning of every tree.
			event.Reset();
			event.thread_id = thread_id;
		}
		max_depth = std::max(max_depth, depth);
		event.events.emplace_back(
			EventID{ event_id },
			start_time_duration,
			depth
		);
		++depth;
		last_time = start_time_duration;
	}

	void DefaultThreadTimeLine::AppendEndEvent(double end_time)
	{
		DurationSec current_time = DurationSec{ end_time };
		if (end_time == std::numeric_limits<double>::infinity())
		{
			current_time = last_time;
		}
		assert(depth > 0);
		if (depth > 0)
		{
			--depth;
		}
		event.events.emplace_back(
			EventID{},
			current_time,
			depth
		);
		last_time = current_time;
		if (depth == 0)
		{
			event.max_depth = max_depth;
			receiver.OnCPUStackTree(event);
			// A receiver which moved the tree into its queue has replaced it with a recycled tree, and a receiver
			// which only read it leaves the tree here, so clearing it lets the next tree reuse the same storage either
			// way.
			event.Reset();
			last_time = DurationSec::zero();
			max_depth = 0;
		}
	}

	void DefaultThreadTimeLine::Finish()
	{
		while (depth != 0 && !event.events.empty())
		{
			AppendEndEvent(last_time.count());
		}
	}

	void DefaultThreadTimeLine::AddMetaData(uint32 spec_id, uint32 meta_data_id, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len)
	{
		receiver.AddMetaData(
			thread_id,
			EventID{ spec_id },
			meta_data_id,
			MetaDataWrapper{ format, meta_data, meta_data_len }
		);
	}

	DefaultThreadTimeLine::~DefaultThreadTimeLine()
	{
		assert(depth == 0);
	}
}
