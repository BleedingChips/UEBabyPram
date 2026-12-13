module;

#include <cassert>

module UEBabyPramInsightParserContextSwitchStreamer;

import UEBabyPramInsightParserContextSwitchStreamer;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightParser
{
	ContextSwitchStreamer::ContextSwitchStreamer(Config config)
		: thread_streams(config.resource)
		, resource(config.resource)
		, max_block_count(config.max_block_count)
		, min_time_span(config.min_time_span)
	{
	}

	ContextSwitchStreamer::~ContextSwitchStreamer() = default;

	void ContextSwitchStreamer::AddContextSwitchEvent(ThreadSystemID thread_id, std::size_t active_core, Potato::Misc::IndexSpan<DurationSec> active_time)
	{
		// The event is counted, so a parser tells whether the trace carries the context switch channel at all.
		context_switch_event_count += 1;

		std::lock_guard lock(stream_mutex);

		auto& stream = GetOrCreateStream(thread_id);

		// The block which is being written is only empty after the whole stream is completed, so the block which the
		// events which follow belong to is created here.
		if (!stream.current_block)
		{
			stream.current_block = CreateBlock();
		}

		auto& block = *stream.current_block;
		assert(!block.IsFull());

		// The first event of every check point interval records the time which the interval begins at, so a time
		// inside the block is located by the check points instead of a scan from the first event of the block.
		if (block.event_count % EventBlock::check_point_event_interval == 0)
		{
			assert(block.check_point_count < EventBlock::check_point_capacity);
			block.check_points[block.check_point_count] = active_time.Begin();
			block.check_point_count += 1;
		}

		block.events[block.event_count] = Event{ active_core, active_time };
		block.event_count += 1;

		// The block is completed when it is full: it is given to the listeners, and the retention policy makes the
		// room for the events which follow.
		if (block.IsFull())
		{
			CompleteBlock(stream);
		}
	}

	auto ContextSwitchStreamer::AddListener(ThreadSystemID thread_id, Potato::Misc::IndexSpan<DurationSec> time_range) -> std::shared_ptr<Listener>
	{
		std::lock_guard lock(stream_mutex);

		auto listener = std::make_shared<Listener>(time_range, resource);

		auto& stream = GetOrCreateStream(thread_id);

		// The blocks which are already completed are given to the new listener as well, so a listener which is
		// created after the events which it is interested in are stored still collects them.
		for (auto& block : stream.blocks)
		{
			if (listener->time_range.IsOverlap(block->time_range))
			{
				listener->blocks.push_back(block);
			}
		}

		// The listener is held by the stream of the thread weakly, so it collects the blocks while the requester holds
		// its pointer, and the entries of the listeners which the requester dropped are removed by the prune below and
		// by the walk of the blocks.
		stream.listeners.push_back(listener);

		// The expired listeners are removed from the stream every listener_prune_interval additions, so the list does
		// not grow with the listeners which are never collected again: a parser creates a listener for every event
		// which it records, and most of them are dropped before the end of the analysis.
		stream.listener_add_count += 1;
		if (stream.listener_add_count % listener_prune_interval == 0)
		{
			PruneListeners(stream);
		}

		return listener;
	}

	void ContextSwitchStreamer::PruneListeners(ThreadStream& stream)
	{
		stream.listeners.erase(
			std::remove_if(
				stream.listeners.begin(),
				stream.listeners.end(),
				[](std::weak_ptr<Listener> const& listener) { return listener.expired(); }
			),
			stream.listeners.end()
		);
	}

	void ContextSwitchStreamer::Flush()
	{
		std::lock_guard lock(stream_mutex);

		for (auto& stream : thread_streams)
		{
			// The block which is being written is completed as well, so the events which are stored after the last
			// full block are given to the listeners as a completed block of the thread.
			if (stream.current_block && stream.current_block->event_count > 0)
			{
				CompleteBlock(stream);
			}

			// Every block of the thread is dropped, the blocks which a listener collected are kept by the listener,
			// and the blocks which no listener wants are destroyed here.
			stream.current_block.reset();
			stream.blocks.clear();
		}
	}

	auto ContextSwitchStreamer::GetOrCreateStream(ThreadSystemID thread_id) -> ThreadStream&
	{
		for (auto& stream : thread_streams)
		{
			if (stream.thread_system_id == thread_id)
			{
				return stream;
			}
		}

		return thread_streams.emplace_back(thread_id, resource);
	}

	auto ContextSwitchStreamer::CreateBlock() -> std::shared_ptr<EventBlock>
	{
		// The block is allocated out of the resource of the config, so the streamer keeps no memory of its own, and
		// the block is owned by a shared pointer, so a block which is given to a listener stays valid while it is
		// collected.
		return std::allocate_shared<EventBlock>(std::pmr::polymorphic_allocator<EventBlock>{ resource });
	}

	void ContextSwitchStreamer::CompleteBlock(ThreadStream& stream)
	{
		// The block which is being written is completed here, so the events which follow belong to a new block, which
		// is created by the next AddContextSwitchEvent().
		auto block = std::move(stream.current_block);
		assert(block && block->event_count > 0);

		CollectBlock(stream, block);

		// The completed block is kept by the thread, and the thread checks whether the earliest block of the blocks
		// which it keeps may be dropped, so both of the conditions of the retention policy are checked here.
		stream.blocks.push_back(block);

		while (stream.blocks.size() > max_block_count && GetRetainedTimeSpan(stream) > min_time_span)
		{
			// The earliest block is dropped, and a dropped block is never reused: the block which a listener
			// collected stays valid while the listener holds it, and the block which no listener wants is destroyed
			// here.
			stream.blocks.erase(stream.blocks.begin());
		}
	}

	void ContextSwitchStreamer::CollectBlock(ThreadStream& stream, std::shared_ptr<EventBlock> const& block)
	{
		// The time range of the block is the range from the beginning of its first event to the end of its last event,
		// which is what the listeners are checked against.
		block->time_range = Potato::Misc::IndexSpan<DurationSec>{
			block->events.front().active_time_range.Begin(),
			block->events[block->event_count - 1].active_time_range.End()
		};

		for (auto ite = stream.listeners.begin(); ite != stream.listeners.end(); )
		{
			// The listener is only held weakly, so a listener which its requester dropped is removed here: it can not
			// collect the block any more, and there is no reason to keep the entry.
			auto listener = ite->lock();
			if (!listener)
			{
				ite = stream.listeners.erase(ite);
				continue;
			}

			// The block overlaps the time span of the listener, so the listener collects it, and the block stays valid
			// while the listener holds it.
			if (listener->time_range.IsOverlap(block->time_range))
			{
				listener->blocks.push_back(block);
			}

			// The block is completed past the end of the time span of the listener, so none of the blocks which
			// follow can overlap the listener any more, and the listener is removed from the thread.
			if (block->time_range.End() > listener->time_range.End())
			{
				ite = stream.listeners.erase(ite);
				continue;
			}

			++ite;
		}
	}

	auto ContextSwitchStreamer::EventBlock::LocateFirstEventIndex(DurationSec point) const -> std::size_t
	{
		// The check points are the times which the intervals begin at, so the count of the check points which are
		// before the point is the interval which the scan has to start with. The point is compared with '<' instead
		// of '<=', because an event which ends exactly at the point still carries the context switch of the point:
		// such an event is before the point but it is kept by the scan.
		std::size_t begin = 0;
		std::size_t end = check_point_count;

		while (begin < end)
		{
			std::size_t middle = begin + (end - begin) / 2;
			if (check_points[middle] < point)
			{
				begin = middle + 1;
			}
			else {
				end = middle;
			}
		}

		return begin == 0 ? 0 : (begin - 1) * check_point_event_interval;
	}

	void ContextSwitchStreamer::Listener::BuildPrefixEntries() const
	{
		// The events of every collected block are flattened in the order of the stream, and the time which the events
		// before an event cover is recorded with it, so the time of a range is the difference of two of them.
		std::size_t event_count = 0;
		for (auto const& block : blocks)
		{
			event_count += block->event_count;
		}

		prefix_entries.clear();
		prefix_entries.reserve(event_count);

		DurationSec covered_time = DurationSec::zero();
		for (auto const& block : blocks)
		{
			for (std::size_t index = 0; index < block->event_count; ++index)
			{
				auto const& event = block->events[index];
				prefix_entries.push_back(PrefixEntry{ event.active_time_range, covered_time });
				covered_time += event.active_time_range.Size();
			}
		}
	}

	auto ContextSwitchStreamer::Listener::GetContextSwitchStatis(Potato::Misc::IndexSpan<DurationSec> time_range) const -> Statis
	{
		// The events of the blocks are only flattened once, when the first range is asked.
		std::call_once(prefix_once, [this]() { BuildPrefixEntries(); });

		// The first event whose range reaches the beginning of the range is the first one which can carry time of it:
		// the events are in the order of the stream, and the range of an event does not overlap the next one.
		auto const begin_ite = std::lower_bound(
			prefix_entries.begin(),
			prefix_entries.end(),
			time_range.Begin(),
			[](PrefixEntry const& entry, DurationSec begin)
			{
				return entry.event_time_range.End() < begin;
			}
		);

		// The events which begin after the end of the range can not carry time of it, so the scan stops at the first
		// one of them.
		auto const end_ite = std::upper_bound(
			begin_ite,
			prefix_entries.end(),
			time_range.End(),
			[](DurationSec end, PrefixEntry const& entry)
			{
				return end < entry.event_time_range.Begin();
			}
		);

		// A range which carries no collected context switch event is a range in which the thread was on the CPU, so
		// the time which it spent on the CPU is the whole range.
		if (begin_ite == end_ite)
		{
			return Statis{ time_range.Size(), 0 };
		}

		// The events between the two are inside the range, and the two at its ends are cut to it: an event which only
		// touches the boundary of the range adds no time, but it is a context switch of the range anyway.
		auto const& first = *begin_ite;
		auto const& last = *(end_ite - 1);

		DurationSec active_time = last.covered_time + last.event_time_range.Size() - first.covered_time;

		if (first.event_time_range.Begin() < time_range.Begin())
		{
			active_time -= time_range.Begin() - first.event_time_range.Begin();
		}

		if (last.event_time_range.End() > time_range.End())
		{
			active_time -= last.event_time_range.End() - time_range.End();
		}

		return Statis{ active_time, static_cast<std::size_t>(end_ite - begin_ite) };
	}

	auto ContextSwitchStreamer::GetRetainedTimeSpan(ThreadStream const& stream) const -> DurationSec
	{
		assert(!stream.blocks.empty());

		// The time of the kept blocks is the range from the beginning of the earliest block to the end of the newest
		// one, and the newest block is the one which is completed last.
		return Potato::Misc::IndexSpan<DurationSec>{
			stream.blocks.front()->time_range.Begin(),
			stream.blocks.back()->time_range.End()
		}.Size();
	}
}
