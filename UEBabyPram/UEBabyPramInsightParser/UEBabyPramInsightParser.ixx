module;

#include <cassert>
#include "UEBabyPramInsightParserInterface.h"

export module UEBabyPramInsightParser;
import std;
import Potato;


export import UEBabyPramInsightParserCommon;
export import UEBabyPramInsightParserContextSwitchEventList;
export import UEBabyPramInsightParserEventSpecManager;
export import UEBabyPramInsightParserThreadCPUEvent;
export import UEBabyPramInsightParserGameFrameRecoder;
export import UEBabyPramInsightParserMemoryTagSnapView;

export namespace UEBabyPram::InsightParser
{
	using UEBabyPram::InsightParser::DataResourceInterface;
	using UEBabyPram::InsightParser::MetaDataFormat;
	using UEBabyPram::InsightParser::MetaDataSpaceType;
	using UEBabyPram::InsightParser::MetaDataValueType;


	struct DcomentWrapper : public UEBabyPram::InsightParser::DataResourceInterface
	{
		DcomentWrapper(Potato::Document::DocumentReader& reader) : reader(reader) {}
		virtual std::int32_t Read(void* out_data, std::uint32_t byte_size) override
		{
			return static_cast<std::int32_t>(reader.StreamRead(static_cast<std::byte*>(out_data), byte_size));
		}
	protected:
		Potato::Document::DocumentReader& reader;
	};

	struct ParserInterface;

	struct ParserThreadTimeLine : public ThreadTimeLineInterface
	{
		ParserThreadTimeLine(ThreadID thread_id, ThreadSystemID thread_system_id, ParserInterface& reference)
			: thread_id(thread_id), thread_system_id(thread_system_id), event(thread_id, thread_system_id), reference(reference) {}
		virtual void AppendBeginEvent(double start_time, std::uint32_t event_id) override;
		virtual void AppendEndEvent(double end_time) override;
		ThreadID thread_id;
		ThreadSystemID thread_system_id;
		std::optional<std::size_t> frame_id;
		std::size_t depth = 0;
		// The largest depth which an event of the tree which is being built has carried, it is reset when the tree is
		// completed and handed to the parser as a ThreadCPUEvent.
		std::size_t max_depth = 0;
		// The tree which is being built. The parser receives it as an lvalue reference, and a parser which moves it
		// into its queue replaces it with a recycled tree, so the next tree still has a storage to fill.
		ThreadCPUEvent event;
		DurationSec last_time = DurationSec::zero();
		ParserInterface& reference;
		~ParserThreadTimeLine();
	};


	struct ParserInterface;

	struct ContextWrapperInterface : private BaseContextWrapper
	{
		friend void ExecuteParser(DcomentWrapper& Resource, ParserInterface& Parser, ContextWrapperInterface& Wrapper);
	};

	struct MetaDataLayoutWrapper {
		
		using EnumFunction = Potato::TMP::FunctionRef<void(std::wstring_view, MetaDataSpaceType)>;

		bool Enum(EnumFunction func) const;
		
		operator bool() const { return data != nullptr; }
		MetaDataLayoutWrapper() = default;
		MetaDataLayoutWrapper(MetaDataLayoutWrapper const&) = default;
		MetaDataLayoutWrapper& operator=(MetaDataLayoutWrapper const&) = default;

	private:
		MetaDataLayoutWrapper(void const* data) : data(data) {}
		void const* data;

		friend struct ParserInterface;
	};

	struct MetaDataValueWrapper
	{
		MetaDataValueType value_type = MetaDataValueType::None;
		void const* data_ptr = nullptr;
		std::uint32_t element_len = 0;
		std::size_t array_count = 0;

		operator bool() const
		{
			return value_type != MetaDataValueType::None && value_type != MetaDataValueType::UnSupport;
		}

		std::span<double const> AsDouble() const;
		std::span<std::int64_t const> AsInt64() const;
		std::span<std::uint64_t const> AsUInt64() const;
		std::span<wchar_t const> AsString() const;
		std::span<std::uint8_t const> AsByteString() const;
		std::span<bool const> AsBool() const;
	};

	struct MetaDataWrapper
	{

		MetaDataWrapper(MetaDataWrapper const&) = default;
		MetaDataWrapper(MetaDataFormat format, uint8 const* data, std::size_t meta_data_len)
			: format(format), data(data), meta_data_len(meta_data_len) {
		}
		MetaDataFormat FormatType() const { return format; }
		using MetaDataValueType = UEBabyPram::InsightParser::MetaDataValueType;

		bool ForeachValue(Potato::TMP::FunctionRef<bool(
			std::span<std::uint32_t const> stack,
			MetaDataValueWrapper key,
			MetaDataValueWrapper value
		)> func) const;

		// Serialize the metadata into CBOR and hand the result to ResultFunction, the same way as
		// BaseParser::SerializeMetaData does with the format, the data and the length of this wrapper.
		bool Serialize(
			bool (*FieldFunction)(void* Object, MetaDataSpaceType Type, uint32 Index, char const*& Name, uint32& NameLen),
			void* FieldObject,
			void (*ResultFunction)(void* Object, uint8 const* data_ptr, uint32 data_len),
			void* ResultObject
		) const;

	private:
		MetaDataFormat format; 
		uint8 const* data; 
		std::size_t meta_data_len;

		friend struct ParserInterface;
	};

	struct ParserInterface : private BaseParser
	{
		virtual bool IsParserRequired(ParserRequireFlag flag) const override { return false; }
		virtual void ContextSwitchEvent(ThreadSystemID thread_id, std::size_t core_name, Potato::Misc::IndexSpan<DurationSec> duration) {}
		virtual void OnThreadDiscovered(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name) {}
		virtual void OnCPUStackTree(ThreadCPUEvent& event) {}
		// Called when a CPU event spec ("CpuProfiler/EventSpec") is discovered.
		// Requires ParserRequireFlag::EVENT_SPEC, it is not called without that flag.
		// Note: the same event_name may correspond to multiple EventIDs (the same name can be
		// declared more than once), but the same EventID is reported only once.
		virtual void OnCPUEventDiscovered(EventID id, std::wstring_view event_name, std::wstring_view file_name, std::size_t file_line) {}
		// Called when a CPU scoped event (a "Cpu" logger scope) is discovered.
		// Requires ParserRequireFlag::META_DATA.
		// Note: contrary to OnCPUEventDiscovered, the same EventID shows up multiple times
		// (once per scope instance), so implementations must tolerate repeated ids.
		virtual void OnCPUScopeEventDiscovered(EventID id, std::u8string_view event_name) {}
		virtual	void AllAnalyzeDone() override;
		virtual bool IsThreadRequired(ThreadID thread_id) const { return true; }
		virtual bool IsThreadRequired(ThreadSystemID thread_system_id) const { return true; }
		virtual void OnMemoryTagSpecId(MemoryTagId tag_id, MemoryTagId parent_id, MemoryTagSetId tag_set_id, std::wstring_view tag_name) {}
		virtual void OnMemoryTrackerSpec(MemoryTrackerId tracker_id, std::wstring_view tracker_name) {}
		virtual void OnMemoryTagSetSpec(MemoryTagSetId tag_set_id, std::wstring_view tag_set_name) {}
		virtual void OnMemoryTagSnap(MemoryTagSnapView snap_view) {}
		virtual void OnBookMarksSpec(int64 book_marks_id, int32 book_marks_line, std::wstring_view file_name, std::wstring_view format_string) {}
		virtual void OnBookMarks(BookMarksId book_marks_id, DurationSec time, std::span<std::uint8_t const> data, std::uint32_t call_stack_id) {}
		// The asset loading callbacks: the raw BaseParser callbacks convert the ids and the names before they
		// forward here, so the parsers which analyze the loading work with the typed ids and string views.
		virtual void OnLoadingAsyncState(DurationSec time, LoadingAsyncState state) {}
		virtual void OnPackageSummary(AsyncPackageID package, LinkerID linker, std::wstring_view name, std::uint32_t total_header_size, std::uint32_t import_count, std::uint32_t export_count, std::int32_t priority) {}
		virtual void OnLoadingLinkerState(LinkerID linker, LoadingLinkerState state) {}
		virtual void OnDestoryLinker(LinkerID linker) {}
		virtual void OnLoadingClassInfo(ClassInfoID class_info, std::wstring_view class_name_32) {}
		virtual void OnLoadingBatchState(BatchID batch_id, DurationSec time, std::uint64_t total_size, LoadingBatchState state) {}
		virtual void OnBatchResolved(BatchID batch_id, DurationSec time, std::uint64_t total_size) {}
		static std::wstring_view CoverStringView(wchar_t const* ScopeName, std::size_t ScopeNameLen);
		virtual void OnMetaData(EventID event_id, std::uint32_t meta_data_id, MetaDataWrapper wrapper, ThreadID thread_id) {}
		struct CPUEventInfo
		{
			EventID id;
			std::wstring_view event_name;
			std::wstring_view file_name;
			std::size_t file_line;
		};

		struct ThreadInfo
		{
			ThreadID thread_id;
			ThreadSystemID thread_system_id;
			std::string_view thread_name;
		};

		virtual void OnMetaDataSpecDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper)  {}

		std::optional<CPUEventInfo> GetCPUEventInfo(EventID event_id) const;
		std::optional<ThreadInfo> GetThreadInfo(ThreadID thread_id) const;
		std::optional<ThreadInfo> GetThreadInfo(ThreadSystemID thread_system_id) const;

	private:

		virtual void OnBookMarks(uint64 book_marks_id, double time, uint8 const* data, std::size_t data_length, uint32 call_stack_id) override
		{
			OnBookMarks(BookMarksId{ book_marks_id }, DurationSec{ time }, std::span<std::uint8_t const>{ data, data_length }, call_stack_id);
		}

		virtual void OnLoadingAsyncState(double time, LoadingAsyncState state) override
		{
			OnLoadingAsyncState(DurationSec{ time }, state);
		}

		virtual void OnLoadingPackageSummary(uint64 package, uint64 linker, wchar_t const* name, uint32 name_len, uint32 total_header_size, uint32 import_count, uint32 export_count, int32 priority) override
		{
			OnPackageSummary(AsyncPackageID{ package }, LinkerID{ linker }, CoverStringView(name, name_len), total_header_size, import_count, export_count, priority);
		}

		virtual void OnLoadingLinkerState(uint64 linker, LoadingLinkerState state) override
		{
			OnLoadingLinkerState(LinkerID{ linker }, state);
		}

		virtual void OnLoadingClassInfo(uint64 class_info, wchar_t const* class_name, uint32 class_name_len) override
		{
			OnLoadingClassInfo(
				ClassInfoID{ class_info },
				CoverStringView(class_name, class_name_len)
			);
		}
		
		virtual void OnLoadingBatchState(uint64 batch_id, double time, uint64 total_size, LoadingBatchState state)
		{
			OnLoadingBatchState(BatchID{ batch_id }, DurationSec{ time }, total_size, state);
		}

		virtual void OnBookMarksSpec(uint64 book_marks_id, int32 book_marks_line, wchar_t const* file_name, std::size_t file_name_len, wchar_t const* format_string, std::size_t format_string_len) override
		{
			OnBookMarksSpec(static_cast<int64>(book_marks_id), book_marks_line, CoverStringView(file_name, file_name_len), CoverStringView(format_string, format_string_len));
		}
		
		virtual void OnCPUEventDiscovered(uint32_t space_id, wchar_t const* event_name, std::size_t event_name_len, wchar_t const* file, std::size_t file_name_len, std::size_t line) override
		{
			return OnCPUEventDiscovered(
				EventID{ space_id }, CoverStringView(event_name, event_name_len), CoverStringView(file, file_name_len), line
			);
		}

		virtual void OnCPUScopeEventDiscovered(uint32_t space_id, char const* event_name, std::size_t event_name_len) override
		{
			return OnCPUScopeEventDiscovered(
				EventID{ space_id }, std::u8string_view{ reinterpret_cast<char8_t const*>(event_name), event_name_len }
			);
		}

		virtual ParserThreadTimeLine* GetThreadTimeLine(uint32 thread_id) override;

		virtual void AddMetaDataLayout(uint32 event_id, uint8 const* data) override {
			OnMetaDataSpecDiscoved(EventID{ event_id }, MetaDataLayoutWrapper{ static_cast<void const*>(data) });
		}

		//virtual void SetMetadataSpec(uint32 event_id, uint32 metadata_space_id) override {}
		virtual bool IsThreadRequired(uint32 thread_id) const override { return IsThreadRequired(ThreadID(thread_id)); }
		virtual bool IsThreadResuiredSystemId(uint32 thread_system_id) const override { return IsThreadRequired(ThreadSystemID{thread_system_id}); }
		virtual void AddMetaData(uint32 event_id, uint32 MetaDataID, MetaDataFormat format, uint8 const* data, std::size_t meta_data_len, uint32 thread_id) override
		{
			OnMetaData(EventID{ event_id }, MetaDataID, MetaDataWrapper{ format, data, meta_data_len }, ThreadID{thread_id});
		}
		//virtual void SetMetadata(uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 TimerId, uint32 ThreadId) override;
		virtual void ContextSwitchEvent(uint32 thread_id, uint32 active_core, double active_start_time, double active_end_time) override {
			return ContextSwitchEvent(ThreadSystemID{ thread_id }, active_core, Potato::Misc::IndexSpan<DurationSec>{DurationSec{ active_start_time }, DurationSec{ active_end_time }});
		}

		virtual void OnThreadDiscovered(uint32 thread_id, uint32 thread_system_id, char const* thread_name, std::size_t thread_name_len) override;
		virtual void OnMemoryTagsSpecId(int64 tag_id, int64 parent_id, int32 tag_set_id, wchar_t const* name, std::size_t name_count) override
		{
			return OnMemoryTagSpecId(MemoryTagId{ tag_id }, MemoryTagId{ parent_id }, MemoryTagSetId{tag_set_id}, CoverStringView(name, name_count));
		}
		virtual void OnMemoryTrackerSpec(int32 tracker_id, wchar_t const* name, std::size_t name_count) override 
		{
			return OnMemoryTrackerSpec(MemoryTrackerId{tracker_id}, CoverStringView(name, name_count));
		};
		virtual void OnMemoryTagSnap(int32 tracker_id, double time, int64 const* tags, uint32 const* tags32, std::size_t tag_count, int64 const* sampled_value, std::size_t sampled_value_count)
		{
			if (tags != nullptr)
			{
				MemoryTagSnapView view{
					MemoryTrackerId{tracker_id},
					DurationSec{time},
					std::span<std::int64_t const>{tags, tag_count},
					std::span<int64 const>{sampled_value, sampled_value_count}
				};
				return OnMemoryTagSnap(view);
			}
			else {
				MemoryTagSnapView view{
					MemoryTrackerId{tracker_id},
					DurationSec{time},
					std::span<std::uint32_t const>{tags32, tag_count},
					std::span<int64 const>{sampled_value, sampled_value_count}
				};
				return OnMemoryTagSnap(view);
			}
		};
		
		struct TimeLineTuple
		{
			ThreadID thread_id;
			ThreadSystemID thread_system_id;
			std::string thread_name;
			std::unique_ptr<ParserThreadTimeLine> time_line;
		};

		std::vector<TimeLineTuple> thread_timelines;

		struct CPUEvent
		{
			EventID id;
			std::wstring event_name;
			std::wstring file_name;
			std::size_t file_line;
		};

		std::unordered_map<EventID, CPUEvent> events;
		
		std::vector<CPUEvent> time_infos;
		std::vector<EventID> frame_event_id;

		//virtual void AddThread(uint32 thread_id, char const* thread_name);
		friend void ExecuteParser(DcomentWrapper& Resource, ParserInterface& Parser, ContextWrapperInterface& Wrapper);
	};

	void ExecuteParser(DcomentWrapper& Resource, ParserInterface& Parser, ContextWrapperInterface& Wrapper)
	{
		// The resource is already a wrapper of the document reader, so it is given to the engine as it is: a
		// caller which has to observe the reads of the input, ex: to report their progress, passes a subclass
		// of DcomentWrapper which overrides Read().
		ExecuteParser(Resource, static_cast<BaseParser&>(Parser), static_cast<BaseContextWrapper&>(Wrapper));
	}
}


//export import UEBabyPramInsightInterface;
