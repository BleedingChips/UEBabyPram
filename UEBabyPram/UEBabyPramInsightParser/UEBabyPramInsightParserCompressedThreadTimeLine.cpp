module;
#include <cassert>
#include <cstring>

module UEBabyPramInsightParserCompressedThreadTimeLine;

import UEBabyPramInsightParserCommon;
import std;

namespace UEBabyPram::InsightParser
{
	namespace
	{
		constexpr std::size_t block_unit_bytes = 4096 * sizeof(double);
		constexpr std::size_t block_overhead_bytes = 64;

		constexpr std::size_t GetEventBlockByteSize(std::size_t growth_factor)
		{
			return block_unit_bytes * growth_factor - block_overhead_bytes;
		}

		constexpr std::size_t GetOutputDataBlockByteSize(std::size_t growth_factor, std::size_t growth_scale)
		{
			return 1024 * sizeof(CompressedThreadEvent) * growth_factor * growth_scale - block_overhead_bytes;
		}

		constexpr std::size_t GetOutputControlBlockByteSize(std::size_t growth_factor)
		{
			return 512 * sizeof(CompressedThreadEventDescriptor) * growth_factor - block_overhead_bytes;
		}

		void CopyEventsWithTemp(
			CompressedThreadEvent* destination,
			CompressedThreadEvent const* source,
			std::size_t count,
			std::span<CompressedThreadEvent> temp_buffer
		)
		{
			if (count == 0 || destination == source)
			{
				return;
			}

			bool const overlaps =
				destination < source + count
				&& source < destination + count;
			if (!overlaps)
			{
				std::memcpy(destination, source, count * sizeof(CompressedThreadEvent));
				return;
			}

			if (temp_buffer.empty())
			{
				// The caller should provide the fixed temporary buffer when a copy can overlap. The
				// fallback keeps the block usable for a small caller which does not.
				std::memmove(destination, source, count * sizeof(CompressedThreadEvent));
				return;
			}

			std::size_t const chunk_size = temp_buffer.size();
			if (destination < source)
			{
				for (std::size_t offset = 0; offset < count; offset += chunk_size)
				{
					std::size_t const chunk = std::min(chunk_size, count - offset);
					std::memcpy(temp_buffer.data(), source + offset, chunk * sizeof(CompressedThreadEvent));
					std::memcpy(destination + offset, temp_buffer.data(), chunk * sizeof(CompressedThreadEvent));
				}
			}
			else
			{
				std::size_t remaining = count;
				while (remaining > 0)
				{
					std::size_t const chunk = std::min(chunk_size, remaining);
					std::size_t const offset = remaining - chunk;
					std::memcpy(temp_buffer.data(), source + offset, chunk * sizeof(CompressedThreadEvent));
					std::memcpy(destination + offset, temp_buffer.data(), chunk * sizeof(CompressedThreadEvent));
					remaining = offset;
				}
			}
		}
	}

	void CompressedThreadEventBatch::ApplyDescriptor(
		std::size_t descriptor_index,
		std::span<CompressedThreadEvent> temp_buffer
	) const
	{
		assert(descriptor_index < control_count);
		CompressedThreadEventDescriptor const& descriptor = control[descriptor_index];
		if (descriptor.kind != CompressedThreadEventDescriptorKind::Compressed || descriptor.event_count == 0)
		{
			return;
		}

		assert(descriptor.baseline_index < control_count);
		CompressedThreadEventDescriptor const& baseline = control[descriptor.baseline_index];
		assert(baseline.kind == CompressedThreadEventDescriptorKind::Baseline);

		std::size_t const destination_offset =
			static_cast<std::size_t>(baseline.data_offset) + static_cast<std::size_t>(descriptor.compressed_pointer);
		std::size_t const source_offset = descriptor.data_offset;
		assert(destination_offset + descriptor.event_count <= event_capacity);
		assert(source_offset + descriptor.event_count <= event_capacity);
		assert(
			source_offset
			>= static_cast<std::size_t>(baseline.data_offset)
				+ static_cast<std::size_t>(baseline.compressed_area_offset)
		);

		CopyEventsWithTemp(
			events + destination_offset,
			events + source_offset,
			descriptor.event_count,
			temp_buffer
		);
	}

	std::span<CompressedThreadEvent const> CompressedThreadEventBatch::GetRestoredEventQueue(
		std::size_t descriptor_index
	) const
	{
		assert(descriptor_index < control_count);
		CompressedThreadEventDescriptor const& descriptor = control[descriptor_index];
		if (descriptor.kind == CompressedThreadEventDescriptorKind::Raw)
		{
			assert(
				static_cast<std::size_t>(descriptor.data_offset) + descriptor.event_count
				<= event_capacity
			);
			return std::span<CompressedThreadEvent const>{
				events + descriptor.data_offset,
				descriptor.event_count
			};
		}
		if (descriptor.kind == CompressedThreadEventDescriptorKind::Baseline)
		{
			assert(
				static_cast<std::size_t>(descriptor.data_offset) + descriptor.snapshot_event_count
				<= event_capacity
			);
			return std::span<CompressedThreadEvent const>{
				events + descriptor.data_offset,
				descriptor.snapshot_event_count
			};
		}
		assert(descriptor.baseline_index < control_count);
		CompressedThreadEventDescriptor const& baseline = control[descriptor.baseline_index];
		assert(baseline.kind == CompressedThreadEventDescriptorKind::Baseline);
		assert(
			static_cast<std::size_t>(baseline.data_offset) + descriptor.snapshot_event_count
			<= event_capacity
		);
		return std::span<CompressedThreadEvent const>{
			events + baseline.data_offset,
			descriptor.snapshot_event_count
		};
	}

	CompressedThreadTimeLine::CompressedThreadTimeLine(
		ThreadID in_thread_id,
		CompressedThreadTimeLineReceiver& in_receiver,
		Config config
	)
		: thread_id(in_thread_id)
		, receiver(in_receiver)
		, growth_scale(std::max<std::uint32_t>(config.growth_scale, 1))
		, no_parent_mode(config.no_parent_mode)
		, flush_on_tree_end(config.flush_on_tree_end)
	{
		resource = receiver.GetCompressedThreadTimeLineLocalMemoryPool();
		assert(resource != nullptr);

		growth_factor = std::max<std::uint32_t>(config.initial_growth_factor, 1);
		event_block_bytes = GetEventBlockByteSize(growth_factor);
		event_capacity = static_cast<std::uint32_t>(event_block_bytes / sizeof(CompressedThreadEvent));
		event_buffer = static_cast<CompressedThreadEvent*>(
			resource->allocate(
				event_block_bytes,
				alignof(CompressedThreadEvent)
			)
		);
	}

	CompressedThreadTimeLine::~CompressedThreadTimeLine()
	{
		ReleaseBatch();
		if (event_buffer != nullptr)
		{
			resource->deallocate(
				event_buffer,
				event_block_bytes,
				alignof(CompressedThreadEvent)
			);
			event_buffer = nullptr;
			event_count = 0;
		}
	}

	void CompressedThreadTimeLine::GrowEventBuffer()
	{
		++growth_factor;
		std::size_t const new_block_bytes = GetEventBlockByteSize(growth_factor);
		std::uint32_t const new_capacity = static_cast<std::uint32_t>(
			new_block_bytes / sizeof(CompressedThreadEvent)
		);
		CompressedThreadEvent* new_buffer = static_cast<CompressedThreadEvent*>(
			resource->allocate(
				new_block_bytes,
				alignof(CompressedThreadEvent)
			)
		);

		// CompressedThreadEvent is plain data: the old buffer can be released without destroying the
		// events which are abandoned or copied to the new buffer.
		if (event_count != 0)
		{
			std::memcpy(
				new_buffer,
				event_buffer,
				static_cast<std::size_t>(event_count) * sizeof(CompressedThreadEvent)
			);
		}
		resource->deallocate(
			event_buffer,
			event_block_bytes,
			alignof(CompressedThreadEvent)
		);

		event_buffer = new_buffer;
		event_capacity = new_capacity;
		event_block_bytes = new_block_bytes;
	}

	void CompressedThreadTimeLine::ResetBatchState()
	{
		batch_event_used = 0;
		batch_data_growth_factor = 0;
		batch_control_growth_factor = 0;
		has_baseline = false;
		current_baseline_index = std::numeric_limits<std::uint32_t>::max();
		current_baseline_offset = 0;
		current_compressed_pointer = 0;
		current_compressed_area_start = 0;
		current_baseline_required_end = 0;
	}

	void CompressedThreadTimeLine::ReleaseBatch()
	{
		batch.Reset();
		ResetBatchState();
	}

	void CompressedThreadTimeLine::FlushBatch()
	{
		if (batch.control_count != 0 && batch.events != nullptr && batch.control != nullptr)
		{
			++transmission_count;
			batch.transmission_count = transmission_count;
			batch.completed_tree_count = completed_tree_count;
			CompressedThreadEventBatch output = std::move(batch);
			batch = CompressedThreadEventBatch{};
			ResetBatchState();
			receiver.OnCompressedThreadEventBatch(std::move(output));
		}
		else
		{
			ReleaseBatch();
		}
	}

	void CompressedThreadTimeLine::GrowControlBlock(std::uint32_t required_entries)
	{
		if (
			static_cast<std::size_t>(batch.control_count) + required_entries
			<= batch.control_capacity
			)
		{
			return;
		}

		std::uint32_t n = batch_control_growth_factor + 1;
		for (;; ++n)
		{
			std::size_t const control_bytes = GetOutputControlBlockByteSize(n);
			if (
				control_bytes / sizeof(CompressedThreadEventDescriptor)
				>= static_cast<std::size_t>(batch.control_count) + required_entries
				)
			{
				break;
			}
		}

		std::size_t const new_control_bytes = GetOutputControlBlockByteSize(n);
		CompressedThreadEventDescriptor* new_control = static_cast<CompressedThreadEventDescriptor*>(
			batch.resource->allocate(new_control_bytes, alignof(CompressedThreadEventDescriptor))
		);
		if (batch.control_count != 0)
		{
			std::memcpy(
				new_control,
				batch.control,
				static_cast<std::size_t>(batch.control_count) * sizeof(CompressedThreadEventDescriptor)
			);
		}
		batch.resource->deallocate(
			batch.control,
			batch.control_bytes,
			alignof(CompressedThreadEventDescriptor)
		);

		batch.control = new_control;
		batch.control_bytes = new_control_bytes;
		batch.control_capacity = static_cast<std::uint32_t>(
			new_control_bytes / sizeof(CompressedThreadEventDescriptor)
		);
		batch_control_growth_factor = n;
	}

	void CompressedThreadTimeLine::AllocateBatch(
		std::uint32_t required_events,
		std::uint32_t required_control_entries
	)
	{
		ReleaseBatch();

		std::uint32_t n = 1;
		for (;; ++n)
		{
			std::size_t const data_bytes = GetOutputDataBlockByteSize(n, growth_scale);
			std::size_t const control_bytes = GetOutputControlBlockByteSize(n);
			if (
				data_bytes / sizeof(CompressedThreadEvent) >= required_events
				&& control_bytes / sizeof(CompressedThreadEventDescriptor) >= required_control_entries
			)
			{
				batch_data_growth_factor = n;
				batch_control_growth_factor = n;
				batch.thread_id = thread_id;
				batch.resource = receiver.GetCompressedThreadTimeLineOutputMemoryPool();
				assert(batch.resource != nullptr);
				batch.event_bytes = data_bytes;
				batch.event_capacity = static_cast<std::uint32_t>(
					data_bytes / sizeof(CompressedThreadEvent)
				);
				batch.events = static_cast<CompressedThreadEvent*>(
					batch.resource->allocate(data_bytes, alignof(CompressedThreadEvent))
				);
				batch.control_bytes = control_bytes;
				batch.control_capacity = static_cast<std::uint32_t>(
					control_bytes / sizeof(CompressedThreadEventDescriptor)
				);
				batch.control = static_cast<CompressedThreadEventDescriptor*>(
					batch.resource->allocate(control_bytes, alignof(CompressedThreadEventDescriptor))
				);
				batch.control_count = 0;
				return;
			}
		}
	}

	void CompressedThreadTimeLine::RecordRawEventChain()
	{
		std::uint32_t const active_length = pointer;
		std::uint32_t const queue_length = event_count;
		std::uint32_t const tail_length = queue_length - active_length;
		assert(queue_length <= std::numeric_limits<std::uint16_t>::max());
		if (tail_length == 0)
		{
			return;
		}

		for (;;)
		{
			if (batch.events == nullptr)
			{
				AllocateBatch(tail_length, 1);
			}
			if (
				static_cast<std::size_t>(batch_event_used) + tail_length
				> batch.event_capacity
				)
			{
				FlushBatch();
				continue;
			}
			break;
		}

		GrowControlBlock(1);

		std::uint32_t const source_offset = batch_event_used;
		batch.control[batch.control_count++] = CompressedThreadEventDescriptor{
			.data_offset = source_offset,
			.baseline_index = 0,
#ifndef NDEBUG
			.compressed_area_offset = 0,
#endif
			.kind = CompressedThreadEventDescriptorKind::Raw,
			.event_count = static_cast<std::uint16_t>(tail_length),
			.compressed_pointer = static_cast<std::uint16_t>(active_length),
			.snapshot_event_count = static_cast<std::uint16_t>(queue_length)
		};
		std::memcpy(
			batch.events + source_offset,
			event_buffer + active_length,
			static_cast<std::size_t>(tail_length) * sizeof(CompressedThreadEvent)
		);
		batch_event_used = source_offset + tail_length;
	}

	void CompressedThreadTimeLine::RecordCurrentEventQueue()
	{
		if (no_parent_mode)
		{
			RecordRawEventChain();
			return;
		}

		std::size_t const active_length = pointer;
		std::size_t const queue_length = event_count;
		std::size_t const tail_length = queue_length - active_length;
		assert(queue_length <= std::numeric_limits<std::uint16_t>::max());
		// The baseline stores the whole event queue [0, event_count). The compressed area starts after
		// the baseline, offset by max(pointer, event_count / 2) events from the end of the baseline.
		std::size_t const compressed_area_gap =
			std::max(active_length, queue_length / 2);
		std::size_t const compressed_area_offset =
			queue_length + compressed_area_gap;
		// The output block must at least be able to hold twice the current event queue (the active
		// path) and the whole baseline queue.
		std::size_t const required_new_baseline_events =
			std::max(active_length * 2, queue_length);

		for (;;)
		{
			bool const create_new_baseline =
				!has_baseline
				|| active_length >= current_compressed_pointer;

			if (create_new_baseline)
			{
				std::size_t const base_offset = has_baseline
					? std::max(batch_event_used, current_baseline_required_end)
					: 0;
				std::size_t const data_end = base_offset + queue_length;

				if (has_baseline && data_end > batch.event_capacity)
				{
					FlushBatch();
					continue;
				}

				if (!has_baseline)
				{
					AllocateBatch(
						static_cast<std::uint32_t>(required_new_baseline_events),
						1
					);
				}
				else
				{
					GrowControlBlock(1);
				}

				// Recompute the placement after the allocation of a fresh batch.
				std::size_t const actual_base_offset = has_baseline
					? std::max(batch_event_used, current_baseline_required_end)
					: 0;

				std::size_t const baseline_index = batch.control_count;
				batch.control[batch.control_count++] = CompressedThreadEventDescriptor{
					.data_offset = static_cast<std::uint32_t>(actual_base_offset),
					.baseline_index = static_cast<std::uint32_t>(baseline_index),
#ifndef NDEBUG
					.compressed_area_offset = static_cast<std::uint32_t>(compressed_area_offset),
#endif
					.kind = CompressedThreadEventDescriptorKind::Baseline,
					.event_count = static_cast<std::uint16_t>(queue_length),
					.compressed_pointer = static_cast<std::uint16_t>(active_length),
					.snapshot_event_count = static_cast<std::uint16_t>(queue_length)
				};
				if (queue_length != 0)
				{
					std::memcpy(
						batch.events + actual_base_offset,
						event_buffer,
						queue_length * sizeof(CompressedThreadEvent)
					);
				}

				has_baseline = true;
				current_baseline_index = static_cast<std::uint32_t>(baseline_index);
				current_baseline_offset = static_cast<std::uint32_t>(actual_base_offset);
				current_compressed_pointer = static_cast<std::uint32_t>(active_length);
				current_compressed_area_start = static_cast<std::uint32_t>(
					actual_base_offset + compressed_area_offset
				);
				current_baseline_required_end = static_cast<std::uint32_t>(
					actual_base_offset + queue_length
				);
				batch_event_used = static_cast<std::uint32_t>(
					std::max<std::size_t>(batch_event_used, actual_base_offset + queue_length)
				);
				return;
			}

			// The active path is shorter than the compressed pointer. Record the new events after the
			// pointer as a compressed block and move the compressed pointer to the current pointer.
			std::size_t const source_offset = std::max(
				std::max<std::size_t>(
					static_cast<std::size_t>(batch_event_used),
					static_cast<std::size_t>(current_baseline_required_end)
				),
				static_cast<std::size_t>(current_compressed_area_start)
			);
			std::size_t const data_end = std::max(
				source_offset + tail_length,
				current_baseline_offset + queue_length
			);

			if (data_end > batch.event_capacity)
			{
				FlushBatch();
				continue;
			}
			GrowControlBlock(1);

			batch.control[batch.control_count++] = CompressedThreadEventDescriptor{
				.data_offset = static_cast<std::uint32_t>(source_offset),
				.baseline_index = static_cast<std::uint32_t>(current_baseline_index),
#ifndef NDEBUG
				.compressed_area_offset = 0,
#endif
				.kind = CompressedThreadEventDescriptorKind::Compressed,
				.event_count = static_cast<std::uint16_t>(tail_length),
				.compressed_pointer = static_cast<std::uint16_t>(active_length),
				.snapshot_event_count = static_cast<std::uint16_t>(queue_length)
			};
			if (tail_length != 0)
			{
				std::memcpy(
					batch.events + source_offset,
					event_buffer + active_length,
					tail_length * sizeof(CompressedThreadEvent)
				);
			}

			current_compressed_pointer = static_cast<std::uint32_t>(active_length);
			current_baseline_required_end = static_cast<std::uint32_t>(
				std::max<std::size_t>(
					current_baseline_required_end,
					static_cast<std::size_t>(current_baseline_offset) + queue_length
				)
			);
			batch_event_used = static_cast<std::uint32_t>(
				std::max<std::size_t>(batch_event_used, source_offset + tail_length)
			);
			return;
		}
	}

	void CompressedThreadTimeLine::AppendBeginEvent(double start_time, std::uint32_t event_id)
	{
		DurationSec const begin_time{ start_time };

		if (pointer < event_count)
		{
			// The pointer points into the completed chain which was left behind when the previous child
			// ended. Record the active path and the completed chain for the parser, then reuse its slots
			// for the new child.
			RecordCurrentEventQueue();
			event_count = pointer;
		}

		if (pointer == event_capacity)
		{
			GrowEventBuffer();
		}

		CompressedThreadEvent& event = event_buffer[pointer];
		event.event_id = EventID{ event_id };
		event.meta_data_index = std::numeric_limits<std::uint32_t>::max();
		event.begin_time = begin_time;
		event.end_time = begin_time;
		event.exclude_time = DurationSec::zero();

		if (pointer > 0)
		{
			CompressedThreadEvent& parent = event_buffer[pointer - 1];
			parent.exclude_time += begin_time - parent.end_time;
		}

		++pointer;
		event_count = pointer;
		last_time = begin_time;
	}

	void CompressedThreadTimeLine::AppendEndEvent(double end_time)
	{
		if (pointer == 0)
		{
			return;
		}

		DurationSec current_time{ end_time };
		if (end_time == std::numeric_limits<double>::infinity())
		{
			current_time = last_time;
		}

		CompressedThreadEvent& event = event_buffer[pointer - 1];
		event.exclude_time += current_time - event.end_time;
		event.end_time = current_time;

		if (pointer > 1)
		{
			CompressedThreadEvent& parent = event_buffer[pointer - 2];
			parent.end_time = current_time;
		}

		--pointer;
		last_time = current_time;

		if (pointer == 0)
		{
			// The root has ended, so the whole tree (the root together with the last completed chain)
			// is complete.
			++completed_tree_count;
			RecordCurrentEventQueue();
			event_count = 0;
			if (flush_on_tree_end)
			{
				FlushBatch();
			}
		}
	}

	void CompressedThreadTimeLine::Finish()
	{
		while (pointer != 0)
		{
			AppendEndEvent(last_time.count());
		}
		FlushBatch();
	}
}
