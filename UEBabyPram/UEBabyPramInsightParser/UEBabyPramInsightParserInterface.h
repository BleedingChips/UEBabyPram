#pragma once

#include "Trace/DataStream.h"

namespace UEBabyPram::InsightParser
{

	struct DataResourceInterface : public UE::Trace::IInDataStream
	{
		virtual int32 Read(void* Data, uint32 Size) = 0;
	};

	struct ThreadTimeLineInterface
	{
		virtual void AppendBeginEvent(double StartTime, uint32 TimerId) = 0;
		virtual void AppendEndEvent(double EndTime) = 0;
		virtual ~ThreadTimeLineInterface() = default;
	};

	enum class MetaDataFormat
	{
		CborData,
		EventData
	};

	enum class ParserRequireFlag : std::size_t
	{
		CPU_EVENT,
		EVENT_SPEC,
		CONTEXT_SWITCH,
		META_DATA,
		// The specs of the memory tracing of the LLM channel: the memory tags (TagsSpec), the trackers (TrackerSpec) and
		// the tag sets (TagSetSpec). A parser which only resolves the id of a memory tag to a name requires this one, and
		// nothing else, so the snapshots of the tags are not read for it.
		MEMORY_TAG,
		// The snapshots of the memory tags (TagValue): the time and the value which every tracker sampled for every tag
		// which it tracks. A parser which reports a value requires this one as well as MEMORY_TAG, because an id is only
		// resolvable to a name through the specs.
		MEMORY_VALUE,

		BOOK_MARKS_SPEC,
		BOOK_MARKS,

		LOADING,
	};

	struct BaseParser
	{
		static uint32 GetInvalidMetadataSpecId() { return (uint32)-1; }
		virtual void AddMetaDataLayout(uint32 space_id, uint8 const* data_context) {  }
		virtual bool IsThreadResuiredSystemId(uint32 thread_system_id) const { return true; }
		virtual bool IsThreadRequired(uint32 thread_id) const { return true; }
		virtual bool IsParserRequired(ParserRequireFlag mask) const { return true; }
		virtual void ContextSwitchEvent(uint32 thread_id, uint32 active_core, double active_start_time, double active_end_time) {}
		virtual void OnThreadDiscovered(uint32 thread_id, uint32 thread_system_id, char const* thread_name, std::size_t thread_name_len) {}
		virtual void OnCPUEventDiscovered(uint32 space_id, wchar_t const* event_name, std::size_t event_name_len, wchar_t const* file, std::size_t file_name_len, std::size_t line) { }
		virtual void OnCPUScopeEventDiscovered(uint32 space_id, char const* event_name, std::size_t event_name_len) { }
		virtual void OverrideCPUEventLocation(uint32 event_id, wchar_t const* file_name, std::size_t file_name_len) {}
		virtual void OverrideCPUEventName(uint32 event_id, wchar_t const* event_name, std::size_t event_name_len) {}
		virtual void OnMemoryTagsSpecId(int64 tag_id, int64 parent_id, int32 tag_set_id, char const* name, std::size_t name_count) {};
		virtual void OnMemoryTrackerSpec(int32 tracker_id, char const* name, std::size_t name_count) {};
		virtual void OnMemoryTagSetSpec(int32 tag_set_id, char const* name, std::size_t name_count) {};
		virtual void OnMemoryTagSnap(int32 tracker_id, double time, int64 const* tags, std::size_t tag_count, int64 const* sampled_value, std::size_t sampled_value_count) {}
		virtual void OnMemoryTagSnap(int32 tracker_id, double time, uint32 const* tags, std::size_t tag_count, int64 const* sampled_value, std::size_t sampled_value_count) {}
		virtual void OnBookMarksSpec(uint64 book_marks_id, int32 book_marks_line, char const* file_name, std::size_t file_name_len, wchar_t const* format_string, std::size_t format_string_len) {}
		virtual void OnBookMarks(uint64 book_marks_id, double time, uint8 const* data, std::size_t data_length, uint32 call_stack_id) {}
		virtual ThreadTimeLineInterface* GetThreadTimeLine(uint32 thread_id) = 0;
		//virtual void AddThread(uint32 thread_id, uint32 thread_system_id, char const* thread_name) = 0;
		virtual uint32 AddMetaData(uint32 SpecId, uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 thread_id) { return 0; }
		//virtual void SetMetadata(uint32 SpecId, uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 TimerId, uint32 ThreadId) {}
		static bool TryReadFromMetaData(MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, char const* field_name, wchar_t const*& out_string, std::size_t& string_len);
		virtual void AllAnalyzeDone() {};
		virtual void StartAsyncLoading(double time) {};
		virtual void SuspendAsyncLoading(double time) {};
		virtual void ResumeAsyncLoading(double time) {};
		virtual void OnPackageSummary(uint64 package, uint64 linker, char const* name_18, uint32 name_18_length, wchar_t const* name_32, uint32 name_32_length, uint32 total_header_size, uint32 import_count, uint32 export_count, int32 priority) {};
		virtual void OnNewLinker(uint64 linker) {}
		virtual void OnDestoryLinker(uint64 linker) {}
		virtual void OnClassInfo(uint64 class_info, char const* class_name, uint32 class_name_len, wchar_t const* class_name32, uint32 class_name32_len) {}
		virtual void OnBatchIssued(uint64 batch_id, double time) {}
		virtual void OnBatchResolved(uint64 batch_id, double time, uint64 total_size) {}
		
		enum class MetaDataSpaceType : uint32
		{
			Name,
			NameFormat,
			Format,
			Field,
		};
		
		static bool EnumMetaDataSpace(uint8 const* Data, void (*Function)(void*, wchar_t const*, uint32, MetaDataSpaceType), void *Object);
	};

	using AsyncFunctionT = bool(*)(void*);

	struct BaseContextWrapper
	{
		virtual void AddAsyncFuntion(AsyncFunctionT func, void* object) = 0;
		virtual void StartAsync() = 0;
		virtual void FlushAndEndAsync() = 0;
	};

	void ExecuteParser(DataResourceInterface& resource, BaseParser& parser, BaseContextWrapper& context_wrapper);
}


//export import UEBabyPramInsightInterface;