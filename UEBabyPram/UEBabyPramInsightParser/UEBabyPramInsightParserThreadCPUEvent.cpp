module;
#include <cassert>

module UEBabyPramInsightParserThreadCPUEvent;

import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserContextSwitchEventList;
import std;
import Potato;

namespace UEBabyPram::InsightParser
{
	auto ThreadCPUEventView::FindFirstEventID(std::span<EventID const> event_ids, Potato::Misc::IndexSpan<> index_range) const -> FindResult
	{
		std::size_t end = std::min(index_range.End(), view.size());
		for (std::size_t index = index_range.Begin(); index < end; ++index)
		{
			auto& ref = view[index];
			if (ref.event_id)
			{
				if (
					event_ids.empty() || std::find(event_ids.begin(), event_ids.end(), ref.event_id) != event_ids.end()
					)
				{
					return FindResult{ ref.event_id, index, ref.depth, ref.time };
				}
			}
		}
		return {};
	}

	auto ThreadCPUEventView::FindFirstEventIDOrDepth(std::span<EventID const> event_ids, std::size_t target_depth, Potato::Misc::IndexSpan<> index_range) const -> FindResult
	{
		std::size_t end = std::min(index_range.End(), view.size());
		for (std::size_t index = index_range.Begin(); index < end; ++index)
		{
			auto& ref = view[index];
			if (ref.depth == target_depth)
			{
				return FindResult{ ref.event_id, index, ref.depth, ref.time };
			}
			if (ref.event_id)
			{
				if (
					event_ids.empty() || std::find(event_ids.begin(), event_ids.end(), ref.event_id) != event_ids.end()
					)
				{
					return FindResult{ ref.event_id, index, ref.depth, ref.time };
				}
			}
		}
		return {};
	}

	auto ThreadCPUEventView::FindFirstDepth(std::size_t depth, Potato::Misc::IndexSpan<> index_range) const -> FindResult
	{
		std::size_t end = std::min(index_range.End(), view.size());
		for (std::size_t index = index_range.Begin(); index < end; ++index)
		{
			auto& ref = view[index];
			if (depth == ref.depth)
			{
				return FindResult{ ref.event_id, index, ref.depth, ref.time };
			}
		}
		return {};
	}

	EventID ThreadCPUEventView::GetTopEvent() const {
		if (view.size() > 0)
		{
			return view[0].event_id;
		}
		return {};
	}

	auto ThreadCPUEventView::FindNextEvent(std::span<EventID const> event_id_span, Potato::Misc::IndexSpan<> index_range) const -> EventView
	{
		std::size_t edge = std::min(index_range.End(), view.size());

		auto first = FindFirstEventID(event_id_span, index_range);

		if (!first)
			return {};

		auto end = FindFirstDepth(first.depth, first.index_offset + 1);

		assert(end);

		return {
			first.event_id,
			{first.index_offset, end.index_offset + 1},
			{first.time_point, end.time_point},
			first.depth
		};
	}

	ThreadCPUEventView::EventView ThreadCPUEventView::FindChildEvent(std::span<EventID const> event_id_span, EventView parent_event) const
	{
		if (parent_event)
		{
			return FindNextEvent(event_id_span, { parent_event.index_range.Begin() + 1, parent_event .index_range.End()});
		}
		else {
			return FindNextEvent(event_id_span);
		}
	}

	ThreadCPUEventView::EventView ThreadCPUEventView::FindParentEvent(std::span<EventID const> event_id_span, EventView child_event) const
	{
		if (child_event && child_event.depth != 0)
		{
			assert(child_event.index_range.Begin() > 0);
			auto iterator = child_event.index_range.Begin();
			do {
				--iterator;
				auto cur = view[iterator];
				if (
					cur.event_id && cur.depth < child_event.depth
					&& (event_id_span.empty() || std::find(event_id_span.begin(), event_id_span.end(), cur.event_id) != event_id_span.end())
					)
				{
					auto find = FindFirstDepth(cur.depth, iterator + 1);
					assert(find);
					return EventView{
						cur.event_id,
						{iterator, find.index_offset},
						{cur.time, find.time_point},
						cur.depth
					};
				}
			} while (iterator > 0);
		}
		return {};
	}

	std::size_t ThreadCPUEventView::ForEachEvent(
		std::span<EventID const> event_ids,
		std::span<EventStackEntry> stack,
		EventVisitor visitor,
		bool exclude_time) const
	{
		if (!visitor || stack.size() <= max_depth)
		{
			return 0;
		}

		std::size_t matched_count = 0;
		// The number of entries of the stack which belong to the path of the current entry: the begin of an event
		// raises it to the depth of the event plus one, the end marker lowers it to the depth of the event.
		std::size_t valid_size = 0;
		for (std::size_t index = 0; index < view.size(); ++index)
		{
			auto const& entry = view[index];
			if (entry.event_id)
			{
				// The begin of an event: its entry is the entry of its depth, and the entries above it are stale
				// until a later event of the same depth overwrites them.
				assert(entry.depth < stack.size());
				if (entry.depth >= stack.size())
				{
					break;
				}

				auto& target = stack[entry.depth];
				target.event_id = entry.event_id;
				target.index_offset = index;
				target.depth = entry.depth;
				target.time_point = entry.time;
				if (exclude_time)
				{
					// The last child of a new event has not ended before the event itself begins.
					target.last_child_end_time = entry.time;
					target.exclude_time = DurationSec::zero();
				}
				valid_size = entry.depth + 1;
				continue;
			}

			// The end marker of the event at the same depth: the begin of that event is still in the stack, and the
			// entries above it are the ancestors which remain valid after the pop.
			std::size_t depth = entry.depth;
			if (depth >= valid_size)
			{
				continue;
			}

			EventStackEntry begin = stack[depth];
			valid_size = depth;

			DurationSec duration = DurationSec::zero();
			if (exclude_time)
			{
				// Close the gap from the last child end time of this event to its own end.
				begin.exclude_time += entry.time - begin.last_child_end_time;

				// The popped event is a child of the parent which is now the last open event on the stack. The
				// parent excludes the gap from its last child end time to this child's begin and then remembers the
				// end of this child.
				if (depth > 0)
				{
					auto& parent = stack[depth - 1];
					parent.exclude_time += begin.time_point - parent.last_child_end_time;
					parent.last_child_end_time = entry.time;
				}

				duration = begin.exclude_time;
			}
			else {
				duration = entry.time - begin.time_point;
			}

			if (
				!event_ids.empty()
				&& std::find(event_ids.begin(), event_ids.end(), begin.event_id) == event_ids.end()
				)
			{
				continue;
			}

			++matched_count;
			EventView event_view{
				begin.event_id,
				{ begin.index_offset, index + 1 },
				{ begin.time_point, entry.time },
				depth
			};

			if (!visitor(event_view, valid_size, duration))
			{
				break;
			}
		}

		return matched_count;
	}

	auto ThreadCPUEventView::GetExcludeTime(EventView view) const -> std::optional<ExcludeTimeStatis>
	{
		if (view)
		{
			DurationSec start_point = view.time_range.Begin();

			DurationSec exclude_time = DurationSec::zero();

			std::size_t offset = view.index_range.Begin() + 1;
			while (true)
			{
				auto child_event = FindNextEvent({}, { offset, view.index_range.End() });

				if (!child_event)
				{
					assert(start_point <= view.time_range.End());
					exclude_time +=  Potato::Misc::IndexSpan<DurationSec>{ start_point, view.time_range.End() }.Size();
					return ExcludeTimeStatis{ exclude_time, exclude_time, 1 };
				}

				assert(start_point <= child_event.time_range.Begin());

				exclude_time += Potato::Misc::IndexSpan<DurationSec>{ start_point, child_event.time_range.Begin() }.Size();

				start_point = child_event.time_range.End();

				offset = child_event.index_range.End();
			}
		}
		return std::nullopt;
	}

	auto ThreadCPUEventView::GetExcludeTime(EventView view, ContextSwitchStatisProvider statis_provider) const -> std::optional<ExcludeTimeStatis>
	{
		if (view)
		{
			DurationSec start_point = view.time_range.Begin();

			DurationSec exclude_time = DurationSec::zero();
			DurationSec exclude_time_remove_context_switch = DurationSec::zero();
			std::size_t context_switch_count = 0;

			std::size_t offset = view.index_range.Begin() + 1;
			while (true)
			{
				auto child_event = FindNextEvent({}, { offset, view.index_range.End() });

				if (!child_event)
				{
					assert(start_point <= view.time_range.End());
					exclude_time += Potato::Misc::IndexSpan<DurationSec>{ start_point, view.time_range.End() }.Size();
					auto statis = statis_provider(Potato::Misc::IndexSpan<DurationSec>{ start_point, view.time_range.End() });
					assert(statis.removed_context_switch_time.count() >= 0.0);
					exclude_time_remove_context_switch += statis.removed_context_switch_time;
					context_switch_count += statis.switch_count;
					return ExcludeTimeStatis{ exclude_time, exclude_time_remove_context_switch, context_switch_count };
				}

				assert(start_point <= child_event.time_range.Begin());
				exclude_time += Potato::Misc::IndexSpan<DurationSec>{ start_point, child_event.time_range.Begin() }.Size();
				auto statis = statis_provider(Potato::Misc::IndexSpan<DurationSec>{ start_point, child_event.time_range.Begin() });
				assert(statis.removed_context_switch_time.count() >= 0.0);
				exclude_time_remove_context_switch += statis.removed_context_switch_time;
				context_switch_count += statis.switch_count;

				start_point = child_event.time_range.End();

				offset = child_event.index_range.End();
			}
		}
		return std::nullopt;
	}

	auto ThreadCPUEventView::GetExcludeTime(EventView view, ContextSwitchEventList const& list) const -> std::optional<ExcludeTimeStatis>
	{
		// The statis of a range is asked from the list, the walk of the ranges is the same as the walk with any
		// provider of the statis. The range of a caller is answered from the blocks which are still retained, so
		// the final query accumulates whatever the query area carries.
		return GetExcludeTime(view, [this, &list](Potato::Misc::IndexSpan<DurationSec> range) {
			auto result = list.QueryContextSwitchStatis(system_thread_id, range, 0, true);
			return ContextSwitchStatis{ result.statis.removed_context_switch_time, result.statis.switch_count };
		});
	}
}
