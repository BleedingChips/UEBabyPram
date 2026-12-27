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
		CPU_EVENT = 0,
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


		MAX,
	};


	enum class LoadingAsyncState : uint8
	{
		Started = 0,
		Suspended,
		Resumed,
		Max,
	};
	enum class LoadingLinkerState : uint8
	{
		New = 0,
		Destroyed,
		Max,
	};
	enum class LoadingBatchState : uint8
	{
		Issued = 0,
		Resolved,
		Max,
	};

	enum class MetaDataSpaceType : uint32
	{
		Name,
		NameFormat,
		Format,
		Field,
	};

	enum class MetaDataValueType : uint8
	{
		Int64 = 0,
		UInt64,
		Double,
		WideString,
		ByteString,
		Bool,
		None,
		UnSupport,
	};

	struct BaseParser
	{
		using LoadingAsyncState = UEBabyPram::InsightParser::LoadingAsyncState;
		using LoadingLinkerState = UEBabyPram::InsightParser::LoadingLinkerState;
		using LoadingBatchState = UEBabyPram::InsightParser::LoadingBatchState;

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
		virtual void OnMemoryTagsSpecId(int64 tag_id, int64 parent_id, int32 tag_set_id, wchar_t const* name, std::size_t name_count) {};
		virtual void OnMemoryTrackerSpec(int32 tracker_id, wchar_t const* name, std::size_t name_count) {};
		virtual void OnMemoryTagSetSpec(int32 tag_set_id, wchar_t const* name, std::size_t name_count) {};
		virtual void OnMemoryTagSnap(int32 tracker_id, double time, int64 const* tags, uint32 const* tags32, std::size_t tag_count, int64 const* sampled_value, std::size_t sampled_value_count) {}
		virtual void OnBookMarksSpec(uint64 book_marks_id, int32 book_marks_line, wchar_t const* file_name, std::size_t file_name_len, wchar_t const* format_string, std::size_t format_string_len) {}
		virtual void OnBookMarks(uint64 book_marks_id, double time, uint8 const* data, std::size_t data_length, uint32 call_stack_id) {}
		virtual ThreadTimeLineInterface* GetThreadTimeLine(uint32 thread_id) = 0;
		//virtual void AddThread(uint32 thread_id, uint32 thread_system_id, char const* thread_name) = 0;
		virtual void AddMetaData(uint32 SpecId, uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 thread_id) { }
		//virtual void SetMetadata(uint32 SpecId, uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 TimerId, uint32 ThreadId) {}
		static bool TryReadFromMetaData(MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, char const* field_name, wchar_t const*& out_string, std::size_t& string_len);
		static void TestMetaData(MetaDataFormat format, uint8 const* meta_data, uint32 meta_data_len);
		virtual void AllAnalyzeDone() {};
		virtual void OnLoadingAsyncState(double time, LoadingAsyncState state) {}
		virtual void OnLoadingLinkerState(uint64 linker, LoadingLinkerState state) {}
		virtual void OnLoadingPackageSummary(uint64 package, uint64 linker, wchar_t const* name, uint32 name_length, uint32 total_header_size, uint32 import_count, uint32 export_count, int32 priority) {};
		virtual void OnLoadingClassInfo(uint64 class_info, wchar_t const* name, uint32 name_len) {}
		virtual void OnLoadingBatchState(uint64 batch_id, double time, uint64 total_size, LoadingBatchState state) {}
		
		static bool EnumMetaDataSpace(uint8 const* Data, void (*Function)(void*, wchar_t const*, uint32, MetaDataSpaceType), void *Object);

		static bool ForeachMetaData(
			MetaDataFormat Format,
			uint8 const* Data,
			uint32 DataLen,
			bool (*ForeachFunc) (
				void* Object,
				uint32 const* Stack,
				uint32 StackLen,
				MetaDataValueType KeyType,
				void const* KeyPtr,
				uint32 KeyElementLen,
				uint32 KeyArrayLen,
				MetaDataValueType Type,
				void const* DataPtr,
				uint32 ElementLen,
				uint32 ArrayLen
			),
			void* ForeachObject
		);

		// Serialize the metadata into the CBOR format. When Format is CborData, the data is handed to ResultFunction
		// as it is. When Format is EventData and FieldFunction is null, the FEventData serializes itself. Otherwise
		// FieldFunction supplies the field names in order and the values are read in the same order from the
		// FEventData and written as ordered CBOR items manually. FieldFunction returns false when there is no field
		// at the index.
		static bool SerializeMetaData(
			MetaDataFormat Format,
			uint8 const* Data,
			uint32 DataLen,
			bool (*FieldFunction)(void* Object, MetaDataSpaceType Type, uint32 Index, char const*& Name, uint32& NameLen),
			void* FieldObject,
			void (*ResultFunction)(void* Object, uint8 const* data_ptr, uint32 data_len),
			void* ResultObject
		);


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