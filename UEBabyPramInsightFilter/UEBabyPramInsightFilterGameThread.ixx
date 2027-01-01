module;

export module UEBabyPramInsightFilterGameThread;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserDefaultThreadTimeLine;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{

	struct GameThreadParser : public Parser, public DefaultThreadTimeLineReceiver
	{
		struct Config
		{
			// How many of the longest frames are kept and analyzed in detail. The frames are buffered while the trace is
			// analyzed and the buffer is only sorted when it carries more than this count plus half of it (capped at
			// 200), so only the longest frames keep their events, and a frame which is not in this top list is dropped in
			// OnCPUStackTree(). The buffer is cut to this count when the analysis is done. Every frame still counts in the
			// total time, the frame count and the frame rate statistics.
			std::size_t max_record_frame = 10;
			std::size_t max_exclude_time_count = 30;
			// The path of the CSV file which the frames are written into instead of the text report, the file is
			// created and its previous content is emptied. Every analyzed frame is one row, ordered by the time,
			// so the file carries the whole timeline of the frames, while the text report only carries the longest
			// ones. The text report is not printed when the path is set.
			std::optional<std::filesystem::path> csv_path;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) override;
		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override;
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) override;
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) override;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) override;
		
		void ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration) override;
		virtual bool IsThreadRequired(ThreadID thread_id) const override;
		// The thread is only required when it is the game thread, which is the thread which the frames are recorded on.
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const override;
		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		virtual void Finish() override;
		// The tasks which analyze the kept frames, see Finish().
		virtual void OnTaskContext(Potato::Task::Context& context) override;
		bool PrintToLog(Potato::Log::LogPrinter& printer) override;
		GameThreadParser(Config config = {});
	
	protected:

		// The parse thread and the async tasks share the upstream resource through the synchronized shared_resource,
		// so every allocation path is serialized.
		std::pmr::synchronized_pool_resource resource;
		// The frame analysis runs on the tasks of the task context, so the memory which the tasks allocate is taken
		// from a synchronized pool: the frame record vectors are created and read by more than one thread.
		std::pmr::synchronized_pool_resource shared_resource;
		// The kept frames are analyzed on tasks which run beside the parse thread, so the context they are committed to
		// and the count of the tasks which fit into it are kept here.
		Potato::Task::Context* task_context = nullptr;
		std::size_t analysis_task_count = 1;
		// The streamed context switch events, every recorded frame reads the statistic of its own time range.
		ContextSwitchEventList context_switch_event_list;
		ContextSwitchStatisList context_switch_statis_list;
		EventSpecManager events_manager;
		ThreadManager thread_manager;

		struct FrameRecord
		{
			FrameRecord(ThreadCPUEventView view, std::pmr::memory_resource* resource = std::pmr::get_default_resource())
				: storage(view, resource) {}
			FrameRecord(FrameRecord&&) = default;
			FrameRecord& operator=(FrameRecord&&) = default;
			// The number of the frame in the analysis order, from 1. It is the number of the frame in the trace,
			// not the number of the frame in the sorted top list.
			std::size_t frame_index = 0;
			DurationSec duration = DurationSec::zero();
			Potato::Misc::IndexSpan<DurationSec> time_range;
			// The highest parent node of the frame, which is the root event of its stack tree.
			EventID top_event_id;
			// The entry which carries the context switch statistic of the frame, so the frame reads the time
			// which the game thread spent out of the CPU inside the frame.
			std::shared_ptr<ContextSwitchStatisEntry> context_switch_statis;
			// The events of the copied stack tree and the identity of its thread, the analysis of the frame converts it
			// back into a view of the whole tree (see ThreadCPUEvent).
			ThreadCPUEvent storage;
		};

		// One analyzed frame of the default mode, it is what the CSV report of the frames is written from: the summary
		// is taken before the records are sorted and cut to the longest ones, so the file carries every analyzed frame
		// in the order of the time, while the text report only carries the longest ones.
		struct FrameSummary
		{
			Potato::Misc::IndexSpan<DurationSec> time_range;
			DurationSec duration = DurationSec::zero();
			std::shared_ptr<ContextSwitchStatisEntry> context_switch_statis;
		};

		// Write the frames of the default mode into the CSV file of Config::csv_path, the file is created or emptied.
		// One row carries one frame, and the rows are ordered by the time, which is what the text report does not do:
		// it only reports the longest frames.
		bool WriteCSV() const;

		// The longest frames which are buffered, they are sorted from the longest to the shortest one when the buffer is
		// over its limit and when the analysis is done. A frame which is not in this top list is dropped in
		// OnCPUStackTree().
		std::pmr::vector<FrameRecord> event_records;
		// Every analyzed frame, in the order of the time, it is only filled when the CSV file is requested.
		std::pmr::vector<FrameSummary> frame_summaries;
		// The path of the CSV file of the frames, it is described by Config::csv_path.
		std::optional<std::filesystem::path> csv_path;
		std::size_t max_record_frame = 10;
		// The count of the buffered frames which triggers a sort and a trim: the frames are buffered until the buffer
		// carries max_record_frame plus the slack, which is half of max_record_frame capped at 200, and only a buffer
		// which is over it is sorted, so the sort is paid for once per slack kept frames instead of once per frame.
		std::size_t record_buffer_limit = 10;
		// The shortest duration of the buffered frames, 0 while the buffer has never been sorted: a frame which is
		// shorter than it can not be one of the longest frames, so it is dropped without copying its events.
		DurationSec min_record_duration = DurationSec::zero();
		std::size_t max_exclude_time_count = 30;
		std::array<std::size_t, 5> fps_frame_record = {0, 0, 0, 0, 0};
		InsightParser::DurationSec total_time = InsightParser::DurationSec::zero();
		Potato::Misc::IndexSpan<DurationSec> total_range;
		std::size_t total_count = 0;
		ThreadID game_thread_id;
		ThreadSystemID game_thread_system_id;

		struct CrossFrameEventRecord
		{
			std::u8string_view event_name;
			std::size_t count = 0;
			DurationSec durations = DurationSec::zero();
			DurationSec durations_without_context_switch = DurationSec::zero();
			Potato::Misc::IndexSpan<DurationSec> max_time_range;
			std::size_t from_frame_index = 0;
		};

		std::pmr::vector<CrossFrameEventRecord> longest_frame_records;
		std::pmr::vector<CrossFrameEventRecord> longest_frame_records_in_top;
	};
}
