module;

#include <cassert>

export module UEBabyPramInsightFilterCompressedEventStatistic;

import UEBabyPramInsightFilterEventStatistic;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// Same event statistics as EventStatisticParser, but the call stacks come from CompressedThreadTimeLine.
	// The matching tasks consume the compressed batches and restore each tree before they hand the
	// occurrences to the same recording tasks which EventStatisticParser uses.
	struct CompressedEventStatisticParser : public EventStatisticParser
	{
		using Config = EventStatisticParser::Config;
		using EventStatisticParser::EventStatisticParser;

		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override;
		virtual void OnCompressedThreadEventBatch(CompressedThreadEventBatch batch) override;
		virtual void AsyncQueryMatchingFunction(
			QueryMatchingContext& walk_context,
			TaskLevel level,
			Potato::Task::Context& context,
			Potato::Task::Node::Parameter& param,
			Potato::Task::Node& self
		) override;

	protected:

		struct DecodedNode
		{
			EventID event_id;
			DurationSec begin_time = DurationSec::zero();
			DurationSec end_time = DurationSec::zero();
			std::uint32_t parent = std::numeric_limits<std::uint32_t>::max();
			std::vector<std::uint32_t> children;
		};

		// The compressed batches of one thread and the partial tree which they build. A matching task
		// owns the state while it processes the thread, so the batches of one thread stay in order.
		struct ThreadBatchState
		{
			explicit ThreadBatchState(ThreadID in_thread_id) : thread_id(in_thread_id) {}

			void AddPath(std::span<CompressedThreadEvent const> events, std::uint32_t pointer);
			void ResetTree();
			void BuildTree(ThreadCPUEvent& out) const;

			ThreadID thread_id;
			std::deque<CompressedThreadEventBatch> batches;
			bool processing = false;

			std::vector<DecodedNode> nodes;
			std::uint32_t root = std::numeric_limits<std::uint32_t>::max();
			std::vector<std::uint32_t> previous_path_nodes;
			std::vector<CompressedThreadEvent> previous_path_events;
			std::uint32_t previous_pointer = 0;
		};

		void ProcessCompressedBatch(
			ThreadBatchState& state,
			CompressedThreadEventBatch& batch,
			QueryMatchingContext& walk_context,
			ThreadCPUEvent& tree_storage
		);

		std::mutex compressed_batch_mutex;
		std::unordered_map<ThreadID, std::unique_ptr<ThreadBatchState>> compressed_batch_states;
		std::deque<ThreadBatchState*> ready_compressed_batch_states;
		alignas(64) std::atomic<std::size_t> pending_compressed_batch_count{ 0 };
	};
}
