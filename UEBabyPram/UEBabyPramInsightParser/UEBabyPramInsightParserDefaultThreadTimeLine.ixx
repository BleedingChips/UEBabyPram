module;

#include "UEBabyPramInsightParserInterface.h"

export module UEBabyPramInsightParserDefaultThreadTimeLine;

import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserThreadCPUEvent;
import std;

export namespace UEBabyPram::InsightParser
{
	struct DefaultThreadTimeLineReceiver
	{
		virtual ~DefaultThreadTimeLineReceiver() = default;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) = 0;
		virtual void OnMetaData(
			ThreadID thread_id,
			EventID event_id,
			uint32 meta_data_id,
			MetaDataFormat format,
			uint8 const* meta_data,
			std::size_t meta_data_len
		) {}
	};

	struct DefaultThreadTimeLine : public ThreadTimeLineInterface
	{
		DefaultThreadTimeLine(ThreadID thread_id, DefaultThreadTimeLineReceiver& receiver);
		virtual void AppendBeginEvent(double start_time, std::uint32_t event_id) override;
		virtual void AppendEndEvent(double end_time) override;
		virtual void Finish() override;
		virtual void AddMetaData(uint32 spec_id, uint32 meta_data_id, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len) override;
		ThreadID thread_id;
		std::optional<std::size_t> frame_id;
		std::size_t depth = 0;
		// The largest depth which an event of the tree which is being built has carried, it is reset when the tree is
		// completed and handed to the receiver as a ThreadCPUEvent.
		std::size_t max_depth = 0;
		// The tree which is being built. The receiver receives it as an lvalue reference, and a receiver which moves it
		// into its queue replaces it with a recycled tree, so the next tree still has a storage to fill.
		ThreadCPUEvent event;
		DurationSec last_time = DurationSec::zero();
		DefaultThreadTimeLineReceiver& receiver;
		~DefaultThreadTimeLine();
	};
}
