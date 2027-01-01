// Runtime checks of CompressedThreadTimeLine: the compressed snapshots of the event queue, the
// baseline and compressed data layout, the overlap-safe decompression through the temporary buffer,
// the linear growth of the local block, and the flush of a full output batch.

import std;
import UEBabyPramInsightParser;

using UEBabyPram::InsightParser::CompressedThreadEvent;
using UEBabyPram::InsightParser::CompressedThreadEventBatch;
using UEBabyPram::InsightParser::CompressedThreadEventDescriptor;
using UEBabyPram::InsightParser::CompressedThreadEventDescriptorKind;
using UEBabyPram::InsightParser::CompressedThreadTimeLine;
using UEBabyPram::InsightParser::CompressedThreadTimeLineReceiver;
using UEBabyPram::InsightParser::DurationSec;
using UEBabyPram::InsightParser::EventID;
using UEBabyPram::InsightParser::ThreadID;
using UEBabyPram::InsightParser::compressed_thread_event_decompress_temp_buffer_bytes;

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

	bool Near(double left, double right)
	{
		return std::abs(left - right) < 1e-9;
	}

	struct TestReceiver : CompressedThreadTimeLineReceiver
	{
		std::pmr::unsynchronized_pool_resource timeline_resource;
		std::pmr::synchronized_pool_resource block_resource;
		std::vector<CompressedThreadEventBatch> batches;

		virtual std::pmr::memory_resource* GetCompressedThreadTimeLineLocalMemoryPool() override
		{
			return &timeline_resource;
		}

		virtual std::pmr::memory_resource* GetCompressedThreadTimeLineOutputMemoryPool() override
		{
			return &block_resource;
		}

		virtual void OnCompressedThreadEventBatch(CompressedThreadEventBatch batch) override
		{
			batches.push_back(std::move(batch));
		}
	};

	// The snapshots which the descriptors of a batch restore. A baseline descriptor restores its whole
	// queue, and every compressed descriptor restores its snapshot after it has been applied.
	struct DecodedSnapshot
	{
		ThreadID thread_id;
		std::size_t pointer = 0;
		std::vector<CompressedThreadEvent> events;
	};

	std::vector<DecodedSnapshot> DecodeBatch(CompressedThreadEventBatch& batch)
	{
		std::vector<DecodedSnapshot> snapshots;
		std::array<CompressedThreadEvent, compressed_thread_event_decompress_temp_buffer_bytes / sizeof(CompressedThreadEvent)> temp_buffer;
		auto control = batch.GetDescriptors();
		for (std::size_t index = 0; index < control.size(); ++index)
		{
			auto const& descriptor = control[index];
			if (descriptor.kind == CompressedThreadEventDescriptorKind::Compressed)
			{
				batch.ApplyDescriptor(index, temp_buffer);
			}
			auto restored = batch.GetRestoredEventQueue(index);
			snapshots.push_back(DecodedSnapshot{
				batch.thread_id,
				descriptor.compressed_pointer,
				std::vector<CompressedThreadEvent>{ restored.begin(), restored.end() }
			});
		}
		return snapshots;
	}
}

int main()
{
	TestReceiver receiver;
	CompressedThreadTimeLine timeline(ThreadID{ 7 }, receiver);

	// root(0..5) with child1(1..2) and child2(3..4): child1 is recorded when child2 begins, and root
	// together with child2 is recorded when root ends.
	timeline.AppendBeginEvent(0.0, 10);
	timeline.AppendBeginEvent(1.0, 11);
	timeline.AppendEndEvent(2.0);
	timeline.AppendBeginEvent(3.0, 12);
	timeline.AppendEndEvent(4.0);
	timeline.AppendEndEvent(5.0);
	timeline.Finish();

	Check(receiver.batches.size() == 1, "the completed snapshots are flushed as one batch");
	if (receiver.batches.size() == 1)
	{
		CompressedThreadEventBatch& batch = receiver.batches[0];
		Check(batch.thread_id == ThreadID{ 7 }, "the batch carries the thread id of the timeline");
		Check(batch.transmission_count == 1, "the batch carries the first transmission count");
		Check(batch.completed_tree_count == 1, "the batch carries the completed tree count");
		auto control = batch.GetDescriptors();
		Check(control.size() == 2, "two snapshots need one baseline and one compressed descriptor");
		if (control.size() == 2)
		{
			Check(control[0].kind == CompressedThreadEventDescriptorKind::Baseline, "the first entry is the baseline");
			Check(control[0].event_count == 2, "the baseline stores the whole queue");
			Check(control[0].compressed_pointer == 1, "the baseline starts with the active pointer");
#ifndef NDEBUG
			Check(control[0].compressed_area_offset == 3, "the compressed area starts after the baseline and its gap");
#endif
			Check(control[1].kind == CompressedThreadEventDescriptorKind::Compressed, "the second snapshot is compressed data");
			Check(control[1].compressed_pointer == 0, "the root end restores from the first event");
			Check(control[1].snapshot_event_count == 2, "the second snapshot has two events");
		}

		auto snapshots = DecodeBatch(batch);
		Check(snapshots.size() == 2, "both snapshots are decoded");
		if (snapshots.size() == 2)
		{
			Check(snapshots[0].pointer == 1, "the first snapshot keeps its active pointer");
			Check(snapshots[0].events.size() == 2, "the first snapshot restores two events");
			if (snapshots[0].events.size() == 2)
			{
				auto const& root = snapshots[0].events[0];
				auto const& child1 = snapshots[0].events[1];
				Check(root.event_id == EventID{ 10 }, "the first snapshot starts with the root");
				Check(child1.event_id == EventID{ 11 }, "the first snapshot ends with child1");
				Check(Near(child1.begin_time.count(), 1.0), "child1 keeps its begin time");
				Check(Near(child1.end_time.count(), 2.0), "child1 keeps its end time");
				Check(Near(child1.exclude_time.count(), 1.0), "a leaf excludes its whole duration");
			}
			Check(snapshots[1].pointer == 0, "the second snapshot keeps its active pointer");
			Check(snapshots[1].events.size() == 2, "the second snapshot restores two events");
			if (snapshots[1].events.size() == 2)
			{
				auto const& root = snapshots[1].events[0];
				auto const& child2 = snapshots[1].events[1];
				Check(root.event_id == EventID{ 10 }, "the second snapshot starts with the root");
				Check(child2.event_id == EventID{ 12 }, "the second snapshot ends with child2");
				Check(Near(root.end_time.count(), 5.0), "the root keeps its end time");
				Check(Near(root.exclude_time.count(), 3.0), "the root excludes its children and the gaps");
				Check(Near(child2.exclude_time.count(), 1.0), "child2 excludes its whole duration");
			}
		}
	}
	Check(timeline.GetTransmissionCount() == 1, "the timeline counts the first transmission");
	Check(timeline.GetCompletedTreeCount() == 1, "the timeline counts the completed tree");

	// The first snapshot stores the whole queue as the baseline. The second snapshot grows the queue,
	// so copying its compressed tail to the baseline overlaps the compressed data itself.
	receiver.batches.clear();
	{
		CompressedThreadTimeLine overlap_timeline(ThreadID{ 8 }, receiver);
		overlap_timeline.AppendBeginEvent(10.0, 20);
		overlap_timeline.AppendBeginEvent(11.0, 21);
		overlap_timeline.AppendEndEvent(12.0);
		overlap_timeline.AppendBeginEvent(13.0, 22);
		overlap_timeline.AppendBeginEvent(14.0, 23);
		overlap_timeline.AppendBeginEvent(15.0, 24);
		overlap_timeline.AppendEndEvent(16.0);
		overlap_timeline.AppendEndEvent(17.0);
		overlap_timeline.AppendEndEvent(18.0);
		overlap_timeline.AppendEndEvent(19.0);
		overlap_timeline.Finish();
	}
	Check(receiver.batches.size() == 1, "the overlapping snapshot is flushed as one batch");
	if (receiver.batches.size() == 1)
	{
		auto snapshots = DecodeBatch(receiver.batches[0]);
		Check(snapshots.size() == 2, "the overlapping batch holds two snapshots");
		if (snapshots.size() == 2)
		{
			Check(snapshots[0].events.size() == 2, "the baseline snapshot restores two events");
			if (snapshots[0].events.size() == 2)
			{
				Check(snapshots[0].events[0].event_id == EventID{ 20 }, "the overlapping snapshot starts with the root");
				Check(snapshots[0].events[1].event_id == EventID{ 21 }, "the overlapping snapshot ends with the child");
			}
			Check(snapshots[1].events.size() == 4, "the overlapping compressed snapshot restores four events");
			if (snapshots[1].events.size() == 4)
			{
				Check(snapshots[1].events[0].event_id == EventID{ 20 }, "the compressed snapshot starts with the root");
				Check(snapshots[1].events[1].event_id == EventID{ 22 }, "the compressed snapshot keeps its second child");
				Check(snapshots[1].events[2].event_id == EventID{ 23 }, "the compressed snapshot keeps its grandchild");
				Check(snapshots[1].events[3].event_id == EventID{ 24 }, "the compressed snapshot ends with its leaf");
			}
		}
	}

	// The local block grows linearly: N = 1 provides (4096 * sizeof(double) - 64) / sizeof(Event) =
	// 1022 events, N = 2 provides 2046 events, and 2048 nested events need N = 3.
	receiver.batches.clear();
	constexpr std::size_t nested_event_count = 2048;
	{
		CompressedThreadTimeLine grown_timeline(ThreadID{ 9 }, receiver);
		for (std::size_t index = 0; index < nested_event_count; ++index)
		{
			grown_timeline.AppendBeginEvent(static_cast<double>(index), static_cast<std::uint32_t>(1000 + index));
		}
		for (std::size_t index = 0; index < nested_event_count; ++index)
		{
			grown_timeline.AppendEndEvent(static_cast<double>(nested_event_count + index));
		}
		grown_timeline.Finish();
	}
	Check(receiver.batches.size() == 1, "the grown chain is flushed as one batch");
	if (receiver.batches.size() == 1)
	{
		auto snapshots = DecodeBatch(receiver.batches[0]);
		Check(snapshots.size() == 1, "the grown chain restores one snapshot");
		if (snapshots.size() == 1)
		{
			Check(snapshots[0].events.size() == nested_event_count, "the grown chain keeps every event");
			if (snapshots[0].events.size() == nested_event_count)
			{
				Check(snapshots[0].events.front().event_id == EventID{ 1000 }, "the grown chain starts with the root");
				Check(snapshots[0].events.back().event_id == EventID{ 1000 + nested_event_count - 1 }, "the grown chain ends with the leaf");
			}
		}
	}

	// The control block holds all 300 descriptors in one batch, so the batch is only handed to the
	// parser when the trace ends.
	receiver.batches.clear();
	{
		CompressedThreadTimeLine batched_timeline(ThreadID{ 10 }, receiver);
		constexpr std::size_t child_count = 300;
		batched_timeline.AppendBeginEvent(0.0, 2000);
		for (std::size_t index = 0; index < child_count; ++index)
		{
			batched_timeline.AppendBeginEvent(1.0 + static_cast<double>(index), static_cast<std::uint32_t>(2001 + index));
			batched_timeline.AppendEndEvent(1.5 + static_cast<double>(index));
		}
		batched_timeline.AppendEndEvent(1000.0);
		batched_timeline.Finish();
		Check(batched_timeline.GetTransmissionCount() == 1, "the grown control block is sent once");
		Check(batched_timeline.GetCompletedTreeCount() == 1, "the batched tree is counted once");
	}
	Check(receiver.batches.size() == 1, "a grown control block keeps the batch together");
	if (receiver.batches.size() == 1)
	{
		Check(receiver.batches[0].GetDescriptors().size() == 300, "the grown control block keeps every descriptor");
		Check(receiver.batches[0].control_capacity >= 300, "the control block grew beyond its first capacity");
		Check(receiver.batches[0].transmission_count == 1, "the grown batch carries its transmission count");
	}
	std::size_t decoded_snapshot_count = 0;
	for (CompressedThreadEventBatch& batch : receiver.batches)
	{
		decoded_snapshot_count += DecodeBatch(batch).size();
	}
	Check(decoded_snapshot_count == 300, "every sibling snapshot and the root end snapshot are preserved");

	// Each actual transmission increments the transmission count, and each completed tree increments
	// the tree count, including across separate Finish calls.
	receiver.batches.clear();
	{
		CompressedThreadTimeLine counted_timeline(ThreadID{ 11 }, receiver);
		counted_timeline.AppendBeginEvent(0.0, 3000);
		counted_timeline.AppendEndEvent(1.0);
		counted_timeline.Finish();
		counted_timeline.AppendBeginEvent(2.0, 3001);
		counted_timeline.AppendEndEvent(3.0);
		counted_timeline.Finish();
		Check(counted_timeline.GetTransmissionCount() == 2, "each transmission is counted");
		Check(counted_timeline.GetCompletedTreeCount() == 2, "each completed tree is counted");
	}
	Check(receiver.batches.size() == 2, "the two finishes produce two batches");
	if (receiver.batches.size() == 2)
	{
		Check(receiver.batches[0].transmission_count == 1, "the first batch carries transmission 1");
		Check(receiver.batches[0].completed_tree_count == 1, "the first batch carries tree 1");
		Check(receiver.batches[1].transmission_count == 2, "the second batch carries transmission 2");
		Check(receiver.batches[1].completed_tree_count == 2, "the second batch carries tree 2");
	}

	if (FailureCount == 0)
	{
		std::println("All {} checks passed.", CheckCount);
		return 0;
	}
	std::println("{} of {} checks failed.", FailureCount, CheckCount);
	return 1;
}
