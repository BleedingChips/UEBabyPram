module;

#include "UEBabyPramInsightParserInterface.h"

export module UEBabyPramInsightParserCompressedThreadTimeLine;

import UEBabyPramInsightParserCommon;
import std;

export namespace UEBabyPram::InsightParser
{
	// One event of a compressed call chain.
	//
	// The timeline keeps the active call path and the completed chains of the current tree in a single
	// block of events. A snapshot of the event queue is written into an output batch as a baseline
	// (the active path) and compressed data (the events after the pointer). A compressed block is
	// copied to the baseline at the pointer which its descriptor names, which restores the event
	// queue of that snapshot.
	struct CompressedThreadEvent
	{
		EventID event_id;
		std::uint32_t meta_data_index = std::numeric_limits<std::uint32_t>::max();
		DurationSec begin_time = DurationSec::zero();
		DurationSec end_time = DurationSec::zero();
		DurationSec exclude_time = DurationSec::zero();
	};

	static_assert(std::is_trivially_copyable_v<CompressedThreadEvent>);

	// The kind of one control descriptor: the baseline of a group, or one compressed block which restores
	// the snapshot of its baseline.
	enum class CompressedThreadEventDescriptorKind : std::uint16_t
	{
		Baseline,
		Compressed,
		// No-parent mode: one raw event chain without a baseline or compression.
		Raw,
	};

	// One descriptor of the control block.
	//
	// Baseline: data_offset is the offset of the baseline in the data block, event_count is the count
	// of the events of the whole queue which the baseline stores, compressed_pointer is the initial
	// compressed pointer, compressed_area_offset is the offset from the baseline data to the
	// compressed data area, and snapshot_event_count is the length of the whole event queue of the
	// snapshot.
	//
	// Compressed: data_offset is the offset of the compressed events in the data block, event_count
	// is their count, compressed_pointer is the offset in the baseline at which they have to be
	// copied, baseline_index is the control index of their baseline, and snapshot_event_count is the
	// length of the whole event queue of the snapshot.
	//
	// Raw: data_offset is the offset of the raw chain in the data block, event_count is the count of
	// the chain events, compressed_pointer is the pointer of the snapshot (0 marks the end of a
	// tree), and snapshot_event_count is the length of the whole event queue of the snapshot.
	struct CompressedThreadEventDescriptor
	{
		std::uint32_t data_offset = 0;
		std::uint32_t baseline_index = 0;
#ifndef NDEBUG
		std::uint32_t compressed_area_offset = 0;
#endif
		CompressedThreadEventDescriptorKind kind = CompressedThreadEventDescriptorKind::Baseline;
		std::uint16_t event_count = 0;
		std::uint16_t compressed_pointer = 0;
		std::uint16_t snapshot_event_count = 0;
	};

	#ifndef NDEBUG
	static_assert(sizeof(CompressedThreadEventDescriptor) == 20);
	#else
	static_assert(sizeof(CompressedThreadEventDescriptor) == 16);
	#endif

	// One completed output batch: the data block and the control block which describes its baselines
	// and compressed blocks.
	//
	// The batch owns both allocations. They are allocated from the thread-safe pool which the parser
	// returned for the batch, and the batch returns them to that pool when it is destroyed.
	struct CompressedThreadEventBatch
	{
		// The 8-byte members come first, then the 4-byte members, so the batch fits in 64 bytes without
		// padding on a 64-bit target.
		CompressedThreadEvent* events = nullptr;
		CompressedThreadEventDescriptor* control = nullptr;
		std::pmr::memory_resource* resource = nullptr;
		std::size_t event_bytes = 0;
		std::size_t control_bytes = 0;
		ThreadID thread_id;
		std::uint32_t event_capacity = 0;
		std::uint32_t control_count = 0;
		std::uint32_t control_capacity = 0;
		// The count of the batch transfers which the timeline has performed, including this one, and
		// the count of the trees which the timeline has completed before this batch is handed over.
		std::uint32_t transmission_count = 0;
		std::uint32_t completed_tree_count = 0;

		CompressedThreadEventBatch() = default;
		CompressedThreadEventBatch(CompressedThreadEventBatch const&) = delete;
		CompressedThreadEventBatch& operator=(CompressedThreadEventBatch const&) = delete;

		CompressedThreadEventBatch(CompressedThreadEventBatch&& other) noexcept
		{
			Take(other);
		}

		CompressedThreadEventBatch& operator=(CompressedThreadEventBatch&& other) noexcept
		{
			if (this != &other)
			{
				Reset();
				Take(other);
			}
			return *this;
		}

		~CompressedThreadEventBatch()
		{
			Reset();
		}

		std::span<CompressedThreadEvent const> GetEventStorage() const
		{
			return std::span<CompressedThreadEvent const>{ events, event_capacity };
		}

		std::span<CompressedThreadEventDescriptor const> GetDescriptors() const
		{
			return std::span<CompressedThreadEventDescriptor const>{ control, control_count };
		}

		// Apply the compressed descriptor at descriptor_index to its baseline in the data block. The
		// source and the destination may overlap; the caller supplies the external temporary buffer
		// which is used to copy the compressed events in chunks when they do.
		void ApplyDescriptor(std::size_t descriptor_index, std::span<CompressedThreadEvent> temp_buffer) const;

		// The event queue represented by the descriptor at descriptor_index. A baseline descriptor
		// returns the whole queue which the baseline stores, a raw descriptor returns its raw chain,
		// and a compressed descriptor has to be applied first. The returned span stays valid until
		// another descriptor is applied.
		std::span<CompressedThreadEvent const> GetRestoredEventQueue(std::size_t descriptor_index) const;

		operator bool() const { return events != nullptr && control != nullptr && control_count != 0; }

		void Reset()
		{
			if (events != nullptr)
			{
				resource->deallocate(events, event_bytes, alignof(CompressedThreadEvent));
				events = nullptr;
			}
			if (control != nullptr)
			{
				resource->deallocate(control, control_bytes, alignof(CompressedThreadEventDescriptor));
				control = nullptr;
			}
			event_capacity = 0;
			event_bytes = 0;
			control_count = 0;
			control_capacity = 0;
			control_bytes = 0;
			resource = nullptr;
			transmission_count = 0;
			completed_tree_count = 0;
		}

	protected:

		void Take(CompressedThreadEventBatch& other)
		{
			thread_id = other.thread_id;
			events = other.events;
			event_capacity = other.event_capacity;
			event_bytes = other.event_bytes;
			control = other.control;
			control_count = other.control_count;
			control_capacity = other.control_capacity;
			control_bytes = other.control_bytes;
			resource = other.resource;
			transmission_count = other.transmission_count;
			completed_tree_count = other.completed_tree_count;

			other.thread_id = ThreadID{};
			other.events = nullptr;
			other.event_capacity = 0;
			other.event_bytes = 0;
			other.control = nullptr;
			other.control_count = 0;
			other.control_capacity = 0;
			other.control_bytes = 0;
			other.resource = nullptr;
			other.transmission_count = 0;
			other.completed_tree_count = 0;
		}
	};

	static_assert(sizeof(CompressedThreadEventBatch) == 64);

	// The temporary buffer which ApplyDescriptor() uses is fixed-size and external to the block.
	inline constexpr std::size_t compressed_thread_event_decompress_temp_buffer_bytes = 4096;

	// The parser side of CompressedThreadTimeLine.
	struct CompressedThreadTimeLineReceiver
	{
		virtual ~CompressedThreadTimeLineReceiver() = default;

		// The pool of the block which the timeline fills while it builds the trees. Only the parse
		// thread accesses it, so it does not need to be thread safe.
		virtual std::pmr::memory_resource* GetCompressedThreadTimeLineLocalMemoryPool() = 0;

		// The pool of a completed output block which is handed to the parser. The parser may consume the
		// block on another thread and may return its memory from that thread, so the pool has to be
		// thread safe. A new pool is requested for every output block.
		virtual std::pmr::memory_resource* GetCompressedThreadTimeLineOutputMemoryPool() = 0;

		// Take one completed output batch: its data block and the control block which describes the
		// baselines and compressed data.
		virtual void OnCompressedThreadEventBatch(CompressedThreadEventBatch batch) = 0;
	};

	// A thread timeline which writes the call tree of the thread as compressed snapshots of the event
	// queue.
	//
	// The local event block stores the active call path and the completed chain which waits to be
	// handed to the parser. The active path is events [0, pointer), and the events in
	// [pointer, event_count) are the completed chain. A snapshot of the queue is recorded whenever the
	// queue has to be passed to the parser.
	//
	// A snapshot is stored in the output batch by the rules:
	// - Without a baseline, or when the current pointer is not smaller than the compressed pointer,
	//   a new baseline is created after the data of the previous baseline group. The whole event queue
	//   [0, event_count) is copied to the baseline, the compressed data area starts max(pointer,
	//   event_count / 2) events after the end of the baseline, and the pointer becomes the compressed
	//   pointer.
	// - When the current pointer is smaller than the compressed pointer, the events after the pointer
	//   are copied to the compressed area and the compressed pointer is changed to the current pointer.
	//
	// The output batch accepts the snapshots of one tree. When the tree is complete, the batch is
	// forced to the parser and a new batch is started. A full data block may also end the batch. The
	// control block grows linearly when it cannot hold the next descriptor, so it does not end the
	// batch.
	//
	// Every actual transfer to the parser increments the transmission count, and every completed tree
	// increments the completed tree count. Both counts are carried by the batch which is handed over.
	struct CompressedThreadTimeLine : public ThreadTimeLineInterface
	{
		struct Config
		{
			// The first value of N, the coefficient of the local block size. The size of the local
			// block is 4096 * sizeof(double) * N - 64 bytes, and N grows by one every time the events
			// exceed the capacity which the block provides.
			std::uint32_t initial_growth_factor = 1;
			// K, the growth scale of the output data block, 1 by default. Its byte size is
			// 1024 * sizeof(CompressedThreadEvent) * N * K - 64.
			std::uint32_t growth_scale = 1;
			// No-parent mode: every recorded chain is written raw as [pointer, event_count), without
			// baselines or compressed data.
			bool no_parent_mode = false;
			// Whether completing a whole tree forces the output batch to be sent to the parser. It is
			// disabled by default, so the batch keeps accumulating until the data block is full or
			// Finish() is called.
			bool flush_on_tree_end = false;
		};

		CompressedThreadTimeLine(
			ThreadID thread_id,
			CompressedThreadTimeLineReceiver& receiver,
			Config config = {}
		);
		CompressedThreadTimeLine(CompressedThreadTimeLine const&) = delete;
		CompressedThreadTimeLine& operator=(CompressedThreadTimeLine const&) = delete;
		~CompressedThreadTimeLine();

		virtual void AppendBeginEvent(double start_time, std::uint32_t event_id) override;
		virtual void AppendEndEvent(double end_time) override;
		virtual void Finish() override;

		ThreadID GetThreadID() const { return thread_id; }
		std::uint32_t GetLocalGrowthFactor() const { return growth_factor; }
		std::uint32_t GetTransmissionCount() const { return transmission_count; }
		std::uint32_t GetCompletedTreeCount() const { return completed_tree_count; }

	protected:

		void GrowEventBuffer();
		void GrowControlBlock(std::uint32_t required_entries);
		void RecordRawEventChain();
		// Record the active path and the completed chain of the current event queue into the output
		// batch. The batch is handed to the parser and recreated when it cannot hold the snapshot.
		void RecordCurrentEventQueue();
		void AllocateBatch(std::uint32_t required_events, std::uint32_t required_control_entries);
		void FlushBatch();
		void ReleaseBatch();
		void ResetBatchState();

		ThreadID thread_id;
		CompressedThreadTimeLineReceiver& receiver;
		std::pmr::memory_resource* resource = nullptr;
		CompressedThreadEvent* event_buffer = nullptr;
		std::size_t event_block_bytes = 0;
		std::uint32_t event_capacity = 0;
		std::uint32_t growth_factor = 1;
		// The events in [0, pointer) are the active call path, and the events in [pointer, event_count)
		// are the completed chain which waits to be handed to the parser.
		std::uint32_t pointer = 0;
		std::uint32_t event_count = 0;
		DurationSec last_time = DurationSec::zero();

		std::uint32_t growth_scale = 1;
		bool no_parent_mode = false;
		bool flush_on_tree_end = false;
		CompressedThreadEventBatch batch;
		std::uint32_t batch_event_used = 0;
		std::uint32_t batch_data_growth_factor = 0;
		std::uint32_t batch_control_growth_factor = 0;
		bool has_baseline = false;
		std::uint32_t current_baseline_index = std::numeric_limits<std::uint32_t>::max();
		std::uint32_t current_baseline_offset = 0;
		// The compressed pointer of the current baseline: where the compressed data is copied to.
		std::uint32_t current_compressed_pointer = 0;
		// The absolute offset in the data block where the compressed area of the current baseline
		// starts. It is the end of the baseline plus max(pointer, queue_length / 2) events.
		std::uint32_t current_compressed_area_start = 0;
		// The largest event offset which the restored snapshots of the current baseline can write to.
		// The source of a later compressed block is placed after it, so an earlier decompression can
		// not overwrite the compressed data of a later one.
		std::uint32_t current_baseline_required_end = 0;
		std::uint32_t transmission_count = 0;
		std::uint32_t completed_tree_count = 0;
	};
}
