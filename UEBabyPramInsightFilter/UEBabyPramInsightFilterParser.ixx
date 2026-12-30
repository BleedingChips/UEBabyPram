module;

#include <cassert>
#include <re2/re2.h>

export module UEBabyPramInsightFilterParser;

import UEBabyPramInsightParser;
import Potato;
import std;

export namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;

	inline void CpuPause()
	{
		std::this_thread::yield();
	}
	
	struct Parser : public InsightParser::ParserInterface
	{
		virtual ~Parser() = default;
		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override { return nullptr; }
		virtual bool PrintToLog(Potato::Log::LogPrinter& printer) { return false; }
		virtual void OnTaskContext(Potato::Task::Context& context) {}
	};

	// One time range which has to read its context switch statistic. The statistic is accumulated when a
	// new query block of its thread has been written into the query area, or by the final forced query.
	// A range which has fallen before the retained blocks is abandoned with the fallback statistic, which
	// tells that no context switch time is known for it.
	struct ContextSwitchStatisEntry
	{
		ThreadSystemID thread_system_id;
		Potato::Misc::IndexSpan<DurationSec> time_range;
		ContextSwitchEventList::Statis statis;
		std::size_t thread_version = 0;
		bool updated = false;
	};

	// The list of the time ranges which still wait for their context switch statistic. Every entry is
	// marked when it is added, and an entry is only queried again while it is not updated. An entry which
	// is updated by a block signal, by being abandoned, or by the final forced query is dropped from the
	// pending list, so a range which is already answered is not walked again on the later signals.
	struct ContextSwitchStatisList
	{
		std::shared_ptr<ContextSwitchStatisEntry> Add(
			ContextSwitchEventList const& list,
			ThreadSystemID thread_system_id,
			Potato::Misc::IndexSpan<DurationSec> time_range,
			std::pmr::memory_resource* resource = std::pmr::get_default_resource()
		)
		{
			auto entry = std::allocate_shared<ContextSwitchStatisEntry>(
				std::pmr::polymorphic_allocator<ContextSwitchStatisEntry>{ resource }
			);
			entry->thread_system_id = thread_system_id;
			entry->time_range = time_range;

			std::lock_guard lock(mutex);
			UpdateEntry(list, *entry, false);
			if (!entry->updated)
			{
				pending.push_back(entry);
			}
			return entry;
		}

		void OnBlockSignal(
			ContextSwitchEventList const& list,
			ThreadSystemID thread_system_id
		)
		{
			std::lock_guard lock(mutex);

			std::size_t write_index = 0;
			for (std::size_t read_index = 0; read_index < pending.size(); ++read_index)
			{
				auto const& weak_entry = pending[read_index];
				auto entry = weak_entry.lock();
				if (!entry || entry->updated)
				{
					continue;
				}

				if (entry->thread_system_id == thread_system_id)
				{
					UpdateEntry(list, *entry, false);
					if (entry->updated)
					{
						continue;
					}
				}

				if (write_index != read_index)
				{
					pending[write_index] = weak_entry;
				}
				write_index += 1;
			}
			pending.resize(write_index);
		}

		void Settle(ContextSwitchEventList const& list)
		{
			std::lock_guard lock(mutex);

			for (auto const& weak_entry : pending)
			{
				auto entry = weak_entry.lock();
				if (!entry || entry->updated)
				{
					continue;
				}

				UpdateEntry(list, *entry, true);
			}
			pending.clear();
		}

	protected:

		static void UpdateEntry(ContextSwitchEventList const& list, ContextSwitchStatisEntry& entry, bool force)
		{
			auto result = list.QueryContextSwitchStatis(
				entry.thread_system_id,
				entry.time_range,
				entry.thread_version,
				force
			);
			entry.thread_version = result.thread_version;

			if (result.queried)
			{
				entry.statis = result.statis;
				entry.updated = true;
				return;
			}

			// The range is already before the retained blocks. It can never become queryable again, so it is
			// abandoned with the fallback statistic instead of being kept on the pending list.
			if (result.position == ContextSwitchEventList::QueryPosition::Left)
			{
				entry.statis = ContextSwitchEventList::Statis{ entry.time_range.Size(), 0 };
				entry.updated = true;
			}
		}

		std::mutex mutex;
		std::vector<std::weak_ptr<ContextSwitchStatisEntry>> pending;
	};

	// The limit of a buffered top-N list: the count which is reported plus a slack of half of that count capped at
	// 200, so the list is sorted once per slack kept items instead of once per item which is added to it.
	inline std::size_t GetTopNBufferLimit(std::size_t count)
	{
		return count + std::min(count / 2, std::size_t{ 200 });
	}

	// Create the threads which the tasks of an analysis run on, and return how many tasks fit into them: the threads
	// are created up to the count which the machine suggests, one core is left for the parse thread, and the count of
	// the tasks stays below the count of the threads minus one, so the stages of a parser fit into the machine at once.
	inline std::size_t PrepareTaskThreads(Potato::Task::Context& context)
	{
		std::size_t const suggest_thread_count = Potato::Task::Context::GetSuggestThreadCount();
		std::size_t const thread_count = std::clamp<std::size_t>(
			suggest_thread_count > 1 ? suggest_thread_count - 1 : 1,
			3,
			6
		);
		std::size_t const task_count = std::clamp<std::size_t>(thread_count - 2, 1, 4);

		// The command line creates one thread of the context before this is called, so only the others are created
		// here, and a context which refuses them keeps the tasks on the threads which it carries.
		context.CreateThreads(thread_count - 1);

		return task_count;
	}

	// The tasks which analyze the stack trees beside the thread which parses the trace.
	//
	// A parser which walks every stack tree costs the parse thread one walk per tree. This queue moves that walk to
	// the tasks: the parse thread moves the ThreadCPUEvent into the queue and replaces it with a recycled empty tree
	// for the DefaultThreadTimeLine, and a task analyzes the tree with the analyzer of the queue. A tree is moved only
	// when the parser asked for it (see Push), so the quick tests of the parser are what keeps the copy from being
	// paid for every tree.
	//
	// The queue runs one primary task and several secondary tasks: the primary commits itself again without a delay
	// after it consumed trees, so the pipeline is drained eagerly, and a secondary task waits a millisecond, so the
	// tasks which find nothing do not take the core which the parse thread needs. The analyzer is called with the
	// stored tree and with the slot of the task, which is what a parser uses for its own scratch and for the shard of
	// the statistics which the task owns.
	struct AsyncTreeQueue
	{
		// The analysis of one stored tree, which runs on one of the tasks (or on the parse thread when the analysis is
		// drained at its end). The slot is the index of the task between 0 and the count of the tasks minus one.
		using Analyzer = std::function<void(ThreadCPUEventView, std::size_t)>;

		AsyncTreeQueue() = default;
		AsyncTreeQueue(AsyncTreeQueue const&) = delete;
		AsyncTreeQueue& operator=(AsyncTreeQueue const&) = delete;

		// How many tasks the queue runs, which is also the count of the shards of the analyzer.
		std::size_t GetTaskCount() const { return task_count; }

		// The parse thread moves one tree into the queue and gets a recycled empty tree in the reference, so the
	// DefaultThreadTimeLine can fill it again for the next tree.
		void Push(ThreadCPUEvent& event);

		// Create the threads and the tasks of the task context and start the analysis, and analyze the trees which are
		// stored with the analyzer. The threads are created up to the count which the machine suggests, and the count
		// of the tasks stays below the count of the threads minus one.
		void Start(Potato::Task::Context& context, Analyzer analyzer);

		// Ask the tasks to finish, wait for them, and analyze what they left behind on this thread, so no tree is lost
		// when the task context stopped the tasks before they drained the queue.
		void StopAndWait();

	protected:

		void Run(std::size_t slot, bool is_primary, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self);
		// Take one stored tree, false when the queue is empty.
		bool Take(ThreadCPUEvent& storage);
		void Recycle(ThreadCPUEvent& storage);

		std::size_t task_count = 1;
		Analyzer analyzer;

		std::mutex queue_mutex;
		std::deque<ThreadCPUEvent> pending;
		std::deque<ThreadCPUEvent> reused;
		// The pending count is on its own cache line: the parse thread spins on it while the queue is full and
		// the analyzing tasks spin on it while the queue is empty.
		alignas(64) std::atomic<std::size_t> pending_count{ 0 };

		std::atomic_bool stop{ true };
		std::atomic<std::size_t> running_task_count{ 0 };

		Potato::Task::Context* task_context = nullptr;
		std::vector<Potato::Task::Node::Ptr> task_nodes;
	};

	// Sort a buffered top-N list from the longest item to the shortest one, drop the items beyond count and return the
	// duration of the shortest kept one, which is the shortest duration which a later item has to reach to enter the
	// buffer. The parse loop only calls it when the list is over its limit, so the sort is paid once per slack kept
	// items; the end of the analysis calls it once more to put the report in order and to cut the buffer exactly.
	template<typename ContainerT, typename DurationGetterT>
	DurationSec SortAndTrimTopN(ContainerT& items, std::size_t count, DurationGetterT get_duration)
	{
		assert(!items.empty());

		std::sort(items.begin(), items.end(), [&get_duration](auto const& left, auto const& right) {
			return get_duration(left) > get_duration(right);
		});

		if (items.size() > count)
		{
			items.erase(items.begin() + count, items.end());
		}

		if (items.empty())
		{
			return DurationSec::zero();
		}

		return get_duration(items.back());
	}

	constexpr auto LogCategory = Potato::TMP::TypeString("FilterLog");
	constexpr auto OutputCategory = Potato::TMP::TypeString("UEBabyPram::InsightFilter");

	template<Potato::TMP::TypeString formatter, typename ...Parameters>
	constexpr void OutputLog(Potato::Log::LogPrinter& printer, Parameters&& ...parameters)
	{
		Potato::Log::LogTo<formatter>(
			printer,
			std::forward<Parameters>(parameters)...
		);
	}

	// Report that the trace carries no Context Switch event, which every parser which reads the context switch
	// streamer tells its report: the Context Switch Time of every event is 0 and its Exclude Time WithOut
	// Context Switch Time is the same as its Exclude Time.
	inline void OutputNoContextSwitchEventNote(Potato::Log::LogPrinter& printer)
	{
		OutputLog<L"    (No Context Switch event: CS is 0 and ENCS equals E)">(
			printer
		);
	}

	// Append one field of a CSV file: a field which carries the delimiter, the quote or a line break is quoted, and
	// the quote inside it is doubled, which is what RFC 4180 requires, so an event name which carries a comma stays
	// one field.
	inline void AppendCSVField(std::u8string& line, std::u8string_view field)
	{
		bool is_quoted =
			field.find(u8',') != std::u8string_view::npos
			|| field.find(u8'"') != std::u8string_view::npos
			|| field.find(u8'\n') != std::u8string_view::npos
			|| field.find(u8'\r') != std::u8string_view::npos;

		if (!is_quoted)
		{
			line.append(field);
			return;
		}

		line.push_back(u8'"');
		for (char8_t character : field)
		{
			if (character == u8'"')
			{
				line.push_back(u8'"');
			}
			line.push_back(character);
		}
		line.push_back(u8'"');
	}

	// Write one row of a CSV file: the fields are separated by the delimiter of the file, and the row is closed by its
	// line break, so the caller only appends the fields in the column order of the row.
	struct CSVRowWriter
	{
		explicit CSVRowWriter(std::u8string& output)
			: output(output) {}

		// Append a text field, the field is quoted when it has to be.
		void Text(std::u8string_view field)
		{
			Separate();
			AppendCSVField(output, field);
		}

		// Append a count or an index field.
		void Integer(std::size_t value)
		{
			std::string text = std::format("{}", value);
			Text(std::u8string_view{ reinterpret_cast<char8_t const*>(text.data()), text.size() });
		}

		// Append a time field in milliseconds, the time is written with 6 decimals, so a duration of one nanosecond
		// keeps its precision.
		void Milliseconds(DurationSec value)
		{
			std::string text = std::format("{:.6f}", value.count() * 1000.0);
			Text(std::u8string_view{ reinterpret_cast<char8_t const*>(text.data()), text.size() });
		}

		// Append a time field in seconds, the time is written with 6 decimals, which is the precision of the time range
		// of a frame.
		void Seconds(DurationSec value)
		{
			std::string text = std::format("{:.6f}", value.count());
			Text(std::u8string_view{ reinterpret_cast<char8_t const*>(text.data()), text.size() });
		}

		// Append a frame rate field, it is written with 2 decimals like it is reported.
		void Fps(double value)
		{
			std::string text = std::format("{:.2f}", value);
			Text(std::u8string_view{ reinterpret_cast<char8_t const*>(text.data()), text.size() });
		}

		// Append a size field in bytes, the number is written without a unit so the column of a CSV file stays computable,
		// and the unit is the name of the column instead.
		void Bytes(int64 value)
		{
			std::string text = std::format("{}", value);
			Text(std::u8string_view{ reinterpret_cast<char8_t const*>(text.data()), text.size() });
		}

		// Append a number with 2 decimals, which is what a mean is written with.
		void Decimal(long double value)
		{
			std::string text = std::format("{:.2f}", static_cast<double>(value));
			Text(std::u8string_view{ reinterpret_cast<char8_t const*>(text.data()), text.size() });
		}

		// Close the row, the next row starts with the same writer.
		void EndLine()
		{
			output.push_back(u8'\n');
			has_field = false;
		}

	protected:

		void Separate()
		{
			if (has_field)
			{
				output.push_back(u8',');
			}

			has_field = true;
		}

		std::u8string& output;
		bool has_field = false;
	};

	// The text of a time point which the reports carry, in the format of the trace, "<minutes>m<seconds>s" with the seconds
	// written with 6 decimals, ex: 1m30.500000s. It is the same text as the one of the formatter of DisplayTimePoint, and it
	// is built here from the fundamental types, so a translation unit which resolves the formatter of that type ambiguously,
	// ex: because it imports the module of the parser twice, still prints the time of its report.
	inline std::wstring FormatTimePoint(DurationSec duration)
	{
		std::chrono::minutes minutes = std::chrono::duration_cast<std::chrono::minutes>(duration);
		DurationSec seconds = duration - minutes;

		return std::format(L"{}m{:.6f}s", minutes.count(), seconds.count());
	}


	// The text of a size in bytes with the unit which keeps the number readable: a size of one gibibyte or more is written
	// in GB, then MB, KB and B, and every unit is written with 2 decimals, ex: <9.42 GB>, <48.01 MB>, <512.00 KB>. The steps
	// are 1024, which is what the memory of a process is measured by, and the sign of the size is kept, so a tag which
	// reports a delta stays readable.
	inline std::u8string FormatByteSize(long double size_in_byte)
	{
		constexpr long double Step = 1024.0L;
		constexpr long double Kilobyte = Step;
		constexpr long double Megabyte = Step * Step;
		constexpr long double Gigabyte = Step * Step * Step;

		long double value = size_in_byte;
		long double magnitude = std::fabs(value);
		std::string_view unit = "B";

		if (magnitude >= Gigabyte)
		{
			value /= Gigabyte;
			unit = "GB";
		}
		else if (magnitude >= Megabyte)
		{
			value /= Megabyte;
			unit = "MB";
		}
		else if (magnitude >= Kilobyte)
		{
			value /= Kilobyte;
			unit = "KB";
		}

		std::string text = std::format("{:.2f} {}", static_cast<double>(value), unit);
		return std::u8string{ reinterpret_cast<char8_t const*>(text.data()), text.size() };
	}

	// The text of a slope, which is a size in bytes per second: the number is written with the unit of a size and the unit of
	// the second, ex: <1.43 MB/s>, and the sign is kept, because a tag which shrinks, or a time line which falls, has a
	// negative slope.
	inline std::wstring FormatSlope(double size_in_byte_per_second)
	{
		std::wstring text;
		Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(
			FormatByteSize(static_cast<long double>(size_in_byte_per_second)),
			std::back_inserter(text)
		);
		text += L"/s";
		return text;
	}

	// Print one line of a report: the text is formatted by the caller with std::format and handed to the printer, which is
	// what a report whose line carries many fields does, and the line break of the printer is appended here so the caller
	// never has to append it. It is the same output as OutputLog<L"{}">(printer, text), without the pattern formatter of
	// the log, which some translation units of this project resolve ambiguously for the string wrapper of a message.
	inline void PrintReportLine(Potato::Log::LogPrinter& printer, std::wstring_view text)
	{
		std::pmr::wstring message{ printer.GetSynchronizedPoolResource() };
		message.append(text);
		message.append(printer.EndLineString());
		printer.Print(Potato::Log::FormatedSystemTime{}, Potato::Log::LogLevel::Log, message);
	}

	// Check whether the event name is fully matched by the matcher, a partial match is not accepted.
	// The matcher needs the event name in UTF-8, the utf8_buffer is a scratch storage of the caller
	// which avoids an allocation per call.
	inline bool IsEventNameMatched(re2::RE2 const& matcher, std::wstring_view event_name, std::u8string& utf8_buffer)
	{
		utf8_buffer.clear();
		Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(
			event_name,
			std::back_inserter(utf8_buffer)
		);

		return re2::RE2::FullMatch(
			std::string_view{
				reinterpret_cast<char const*>(utf8_buffer.data()),
				utf8_buffer.size()
			},
			matcher
		);
	}

	// Check whether the event name is fully matched by the matcher, a partial match is not accepted.
	// The event name is already UTF-8, so it is matched in place without a copy and no scratch
	// storage is needed.
	inline bool IsEventNameMatched(re2::RE2 const& matcher, std::u8string_view event_name)
	{
		std::string_view name_view;
		if (!event_name.empty())
		{
			name_view = std::string_view{
				reinterpret_cast<char const*>(event_name.data()),
				event_name.size()
			};
		}

		return re2::RE2::FullMatch(name_view, matcher);
	}

	inline bool AsyncTreeQueue::Take(ThreadCPUEvent& storage)
	{
		std::lock_guard lock(queue_mutex);
		if (pending.empty())
		{
			return false;
		}

		storage = std::move(pending.front());
		pending.pop_front();
		pending_count.store(pending.size(), std::memory_order_release);
		return true;
	}

	inline void AsyncTreeQueue::Recycle(ThreadCPUEvent& storage)
	{
		std::lock_guard lock(queue_mutex);
		reused.push_back(std::move(storage));
	}

	inline void AsyncTreeQueue::Push(ThreadCPUEvent& event)
	{
	// The tree is moved into the queue, and the reference which the DefaultThreadTimeLine keeps is given a recycled
		// empty tree, so the timeline still has a storage to fill for the next tree without copying the events.
		std::size_t const pending_limit = 6 * task_count;
		while (
			pending_count.load(std::memory_order_acquire) >= pending_limit
			&& !stop.load(std::memory_order_acquire)
			&& running_task_count.load(std::memory_order_acquire) != 0
			)
		{
			CpuPause();
		}

		ThreadCPUEvent replacement;
		{
			std::lock_guard lock(queue_mutex);
			if (!reused.empty())
			{
				replacement = std::move(reused.back());
				reused.pop_back();
			}

			pending.push_back(std::move(event));
			pending_count.store(pending.size(), std::memory_order_release);
		}

		event = std::move(replacement);
	}

	inline void AsyncTreeQueue::Run(std::size_t slot, bool is_primary, Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& self)
	{
		// The queue is drained by the call which found it: the task only returns to the task system when nothing is
		// left, so a burst of trees is analyzed by one call instead of waking a task for every tree.
		bool has_consumed = false;
		for (;;)
		{
			ThreadCPUEvent storage;
			if (!Take(storage))
			{
				// The consumer spins for a bounded time before it yields the worker, so a tree which the parse
				// thread is about to publish does not wait for a full task reschedule.
				std::size_t spin_count = 0;
				while (
					pending_count.load(std::memory_order_acquire) == 0
					&& spin_count < 65536
					&& !stop.load(std::memory_order_acquire)
					)
				{
					CpuPause();
					spin_count += 1;
				}

				if (!Take(storage))
				{
					break;
				}
			}

			analyzer(ThreadCPUEventView(storage), slot);
			Recycle(storage);
			has_consumed = true;
		}

		// The analysis is done, so the task stops without committing itself again.
		if (stop)
		{
			running_task_count.fetch_sub(1);
			return;
		}

		// The primary task keeps the pipeline drained, and a secondary task waits a millisecond, so the tasks which
		// find nothing do not take the core which the parse thread needs.
		if (is_primary && has_consumed)
		{
			param.trigger_time.reset();
		}
		else {
			param.trigger_time = Potato::Task::TimeT::now() + std::chrono::microseconds{
				is_primary ? 1 : 10
			};
		}

		if (!context.Commit(self, param))
		{
			running_task_count.fetch_sub(1);
		}
	}

	inline void AsyncTreeQueue::Start(Potato::Task::Context& context, Analyzer in_analyzer)
	{
		analyzer = std::move(in_analyzer);
		task_context = &context;

		task_count = PrepareTaskThreads(context);

		stop = false;
		running_task_count = task_count;
		{
			std::lock_guard lock(queue_mutex);
			pending_count.store(pending.size(), std::memory_order_release);
		}

		task_nodes.clear();
		task_nodes.reserve(task_count);

		for (std::size_t slot = 0; slot < task_count; ++slot)
		{
			bool const is_primary = slot == 0;
			task_nodes.push_back(context.CreateLambdaNodeWithSelf(
				[this, slot, is_primary](Potato::Task::Context& context, Potato::Task::Node::Parameter& param, Potato::Task::Node& node) mutable
				{
					Run(slot, is_primary, context, param, node);
				}
			));
		}

		// A task which the context does not create or does not take never runs, so it is retired at once, otherwise
		// the end of the analysis would wait for a task which was never scheduled.
		for (auto& node : task_nodes)
		{
			if (!node || !context.Commit(*node))
			{
				running_task_count.fetch_sub(1);
			}
		}
	}

	inline void AsyncTreeQueue::StopAndWait()
	{
		// The tasks drain what they carry and stop, and this thread waits for all of them, because the analysis of the
		// parser reads what they wrote.
		stop = true;
		while (running_task_count.load() != 0)
		{
			std::this_thread::yield();
		}

		// The task context stops the tasks at the end of the trace as well, and a task which it stopped does not drain
		// the queue, so what is left is analyzed here, on this thread, with the scratch of the first slot.
		for (;;)
		{
			ThreadCPUEvent storage;
			if (!Take(storage))
			{
				break;
			}

			analyzer(ThreadCPUEventView(storage), 0);
			Recycle(storage);
		}
	}

	// Run the given chunks of an archive on the tasks of the context and wait for them, so a report which is built
	// from independent items is built by several tasks. The chunks are processed by this thread when the context is
	// absent or refuses a task, so the caller never waits for a chunk which was not scheduled.
	inline void RunParallelChunks(
		Potato::Task::Context* context,
		std::size_t task_count,
		std::size_t item_count,
		Potato::TMP::FunctionRef<void(std::size_t begin, std::size_t end)> run
	)
	{
		if (item_count == 0)
		{
			return;
		}

		if (context == nullptr)
		{
			run(0, item_count);
			return;
		}

		task_count = std::max<std::size_t>(std::min(task_count, item_count), 1);

		std::atomic<std::size_t> pending{ task_count };
		std::vector<Potato::Task::Node::Ptr> nodes;
		nodes.reserve(task_count);

		for (std::size_t index = 0; index < task_count; ++index)
		{
			std::size_t const begin = item_count * index / task_count;
			std::size_t const end = item_count * (index + 1) / task_count;

			nodes.push_back(context->CreateLambdaNodeWithSelf(
				[&run, &pending, begin, end](Potato::Task::Context&, Potato::Task::Node::Parameter&, Potato::Task::Node&)
				{
					run(begin, end);
					pending.fetch_sub(1);
				}
			));

			// A task which the context does not create or does not take is run here, so the chunk is never lost.
			if (!nodes.back() || !context->Commit(*nodes.back()))
			{
				run(begin, end);
				pending.fetch_sub(1);
			}
		}

		while (pending.load() != 0)
		{
			std::this_thread::yield();
		}
	}
}
