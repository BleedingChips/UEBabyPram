module;

#include <cassert>

module UEBabyPramInsightFilterCompressedEventStatistic;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterEventStatistic;
import UEBabyPramInsightFilterEventQuery;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;

	void CompressedEventStatisticParser::ThreadBatchState::AddPath(
		std::span<CompressedThreadEvent const> events,
		std::uint32_t pointer
	)
	{
		std::size_t const limit = std::min<std::size_t>(
			std::min<std::size_t>(previous_path_events.size(), events.size()),
			previous_pointer
		);
		std::size_t shared = 0;
		while (shared < limit)
		{
			if (
				previous_path_events[shared].event_id != events[shared].event_id
				|| previous_path_events[shared].begin_time != events[shared].begin_time
				)
			{
				break;
			}
			++shared;
		}

		std::vector<std::uint32_t> path;
		path.resize(events.size());
		for (std::size_t depth = 0; depth < shared; ++depth)
		{
			std::uint32_t const node_index = previous_path_nodes[depth];
			path[depth] = node_index;
			nodes[node_index].end_time = events[depth].end_time;
		}

		for (std::size_t depth = shared; depth < events.size(); ++depth)
		{
			CompressedThreadEvent const& event = events[depth];
			std::uint32_t const index = static_cast<std::uint32_t>(nodes.size());
			DecodedNode node;
			node.event_id = event.event_id;
			node.begin_time = event.begin_time;
			node.end_time = event.end_time;
			if (depth > 0)
			{
				node.parent = path[depth - 1];
				nodes[node.parent].children.push_back(index);
			}
			else
			{
				root = index;
			}
			nodes.push_back(std::move(node));
			path[depth] = index;
		}

		previous_path_nodes = std::move(path);
		previous_path_events.assign(events.begin(), events.end());
		previous_pointer = pointer;
	}

	void CompressedEventStatisticParser::ThreadBatchState::ResetTree()
	{
		nodes.clear();
		root = std::numeric_limits<std::uint32_t>::max();
		previous_path_nodes.clear();
		previous_path_events.clear();
		previous_pointer = 0;
	}

	void CompressedEventStatisticParser::ThreadBatchState::BuildTree(ThreadCPUEvent& out) const
	{
		out.Reset();
		out.thread_id = thread_id;
		if (root == std::numeric_limits<std::uint32_t>::max())
		{
			return;
		}

		out.events.reserve(nodes.size() * 2);
		struct Frame
		{
			std::uint32_t node = 0;
			std::uint32_t depth = 0;
			std::size_t child_index = 0;
		};
		std::vector<Frame> stack;
		stack.reserve(nodes.size());
		out.events.emplace_back(nodes[root].event_id, nodes[root].begin_time, 0);
		stack.push_back(Frame{ root, 0, 0 });

		while (!stack.empty())
		{
			Frame& frame = stack.back();
			DecodedNode const& node = nodes[frame.node];
			if (frame.child_index < node.children.size())
			{
				std::uint32_t const child_index = node.children[frame.child_index++];
				std::uint32_t const child_depth = frame.depth + 1;
				out.events.emplace_back(
					nodes[child_index].event_id,
					nodes[child_index].begin_time,
					child_depth
				);
				out.max_depth = std::max<std::size_t>(out.max_depth, child_depth);
				stack.push_back(Frame{ child_index, child_depth, 0 });
			}
			else
			{
				out.events.emplace_back(EventID{}, node.end_time, frame.depth);
				stack.pop_back();
			}
		}
	}

	std::unique_ptr<ThreadTimeLineInterface> CompressedEventStatisticParser::CreateThreadTimeLine(
		ThreadID thread_id
	)
	{
		return std::make_unique<CompressedThreadTimeLine>(thread_id, *this);
	}

	void CompressedEventStatisticParser::OnCompressedThreadEventBatch(CompressedThreadEventBatch batch)
	{
		if (!batch)
		{
			return;
		}

		std::size_t const max_pending_count =
			pending_event_queue_multiplier * matching_task_count;
		while (
			pending_compressed_batch_count.load(std::memory_order_acquire) >= max_pending_count
			&& running_matching_task_count.load(std::memory_order_acquire) != 0
			)
		{
			CpuPause();
		}

		std::lock_guard lock(compressed_batch_mutex);
		auto [ite, inserted] = compressed_batch_states.try_emplace(batch.thread_id, nullptr);
		if (inserted)
		{
			ite->second = std::make_unique<ThreadBatchState>(batch.thread_id);
		}
		ThreadBatchState* state = ite->second.get();
		if (!state->processing && state->batches.empty())
		{
			ready_compressed_batch_states.push_back(state);
		}
		state->batches.push_back(std::move(batch));
		pending_compressed_batch_count.fetch_add(1, std::memory_order_release);
	}

	void CompressedEventStatisticParser::ProcessCompressedBatch(
		ThreadBatchState& state,
		CompressedThreadEventBatch& batch,
		QueryMatchingContext& walk_context,
		ThreadCPUEvent& tree_storage
	)
	{
		std::array<
			CompressedThreadEvent,
			compressed_thread_event_decompress_temp_buffer_bytes / sizeof(CompressedThreadEvent)
		> temp_buffer;
		auto descriptors = batch.GetDescriptors();
		for (std::size_t index = 0; index < descriptors.size(); ++index)
		{
			CompressedThreadEventDescriptor const& descriptor = descriptors[index];
			if (descriptor.kind == CompressedThreadEventDescriptorKind::Compressed)
			{
				batch.ApplyDescriptor(index, temp_buffer);
			}
			auto restored = batch.GetRestoredEventQueue(index);
			state.AddPath(restored, descriptor.compressed_pointer);
			if (descriptor.compressed_pointer == 0)
			{
				state.BuildTree(tree_storage);
				ThreadCPUEventView event_scope = tree_storage;
				auto time_range = event_scope.GetTimeRange();
				if (
					time_range
					&& query_mapping.IsThreadTimeMatched(event_scope.thread_id, *time_range)
					)
				{
					auto emit_storage = [this](OccurrenceStorage& occurrence_storage)
					{
						PushOccurrenceStorage(std::move(occurrence_storage));
					};
					MatchEventStorage(tree_storage, walk_context, emit_storage);
				}
				state.ResetTree();
			}
		}
	}

	void CompressedEventStatisticParser::AsyncQueryMatchingFunction(
		QueryMatchingContext& walk_context,
		TaskLevel level,
		Potato::Task::Context& context,
		Potato::Task::Node::Parameter& param,
		Potato::Task::Node& self
	)
	{
		for (;;)
		{
			if (
				!stop_async.load(std::memory_order_acquire)
				&& pending_occurrence_count.load(std::memory_order_acquire)
					>= pending_occurrence_queue_multiplier * worker_thread_count
				&& running_recording_task_count.load(std::memory_order_acquire) != 0
				)
			{
				param.trigger_time.reset();
				if (!context.Commit(self, param))
				{
					RetireMatchingTask();
				}
				return;
			}

			ThreadBatchState* state = nullptr;
			{
				std::lock_guard lock(compressed_batch_mutex);
				if (ready_compressed_batch_states.empty())
				{
					break;
				}
				state = ready_compressed_batch_states.front();
				ready_compressed_batch_states.pop_front();
				state->processing = true;
			}

			ThreadCPUEvent tree_storage;
			for (;;)
			{
				CompressedThreadEventBatch batch;
				{
					std::lock_guard lock(compressed_batch_mutex);
					if (state->batches.empty())
					{
						break;
					}
					batch = std::move(state->batches.front());
					state->batches.pop_front();
					pending_compressed_batch_count.fetch_sub(1, std::memory_order_release);
				}
				ProcessCompressedBatch(*state, batch, walk_context, tree_storage);
			}

			{
				std::lock_guard lock(compressed_batch_mutex);
				state->processing = false;
				if (!state->batches.empty())
				{
					ready_compressed_batch_states.push_back(state);
				}
			}
		}

		if (stop_async)
		{
			if (pending_compressed_batch_count.load(std::memory_order_acquire) != 0)
			{
				param.trigger_time.reset();
				if (!context.Commit(self, param))
				{
					RetireMatchingTask();
				}
				return;
			}

			RetireMatchingTask();
			return;
		}

		if (level == TaskLevel::L0)
		{
			param.trigger_time.reset();
		}
		else
		{
			param.trigger_time = Potato::Task::TimeT::now() + std::chrono::microseconds{
				level == TaskLevel::L1 ? 100 : 10000
			};
		}

		if (!context.Commit(self, param))
		{
			RetireMatchingTask();
		}
	}
}
