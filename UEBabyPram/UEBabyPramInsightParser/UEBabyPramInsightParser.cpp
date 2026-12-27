module;
#include <cassert>
module UEBabyPramInsightParser;

import UEBabyPramInsightParserCommon;
import UEBabyPramInsightParserThreadCPUEvent;

namespace UEBabyPram::InsightParser
{

	void ParserThreadTimeLine::AppendBeginEvent(double start_time, std::uint32_t event_id)
	{
		auto start_time_duration = DurationSec{ start_time };
		if (depth == 0)
		{
			// The parser may have replaced the tree with a recycled one of another thread, so the identity of this
			// timeline is restored at the beginning of every tree.
			event.Reset();
			event.thread_id = thread_id;
			event.system_thread_id = thread_system_id;
		}
		max_depth = std::max(max_depth, depth);
		event.events.emplace_back(
			EventID{ event_id },
			start_time_duration,
			depth
		);
		++depth;
		last_time = start_time_duration;
	}

	void ParserThreadTimeLine::AppendEndEvent(double end_time)
	{
		DurationSec current_time = DurationSec{ end_time };
		if (end_time == std::numeric_limits<double>::infinity())
		{
			current_time = last_time;
		}
		assert(depth > 0);
		if (depth > 0)
		{
			--depth;
		}
		event.events.emplace_back(
			EventID{},
			current_time,
			depth
		);
		last_time = current_time;
		if (depth == 0)
		{
			event.max_depth = max_depth;
			reference.OnCPUStackTree(event);
			// A parser which moved the tree into its queue has replaced it with a recycled tree, and a parser which
			// only read it leaves the tree here, so clearing it lets the next tree reuse the same storage either way.
			event.Reset();
			last_time = DurationSec::zero();
			max_depth = 0;
		}
	}

	ParserThreadTimeLine::~ParserThreadTimeLine()
	{
		assert(depth == 0);
	}

	std::wstring_view ParserInterface::CoverStringView(wchar_t const* ScopeName, std::size_t ScopeNameLen)
	{
		if (ScopeName != nullptr && ScopeNameLen > 0)
		{
			if (ScopeName[ScopeNameLen - 1] == 0)
			{
				return std::wstring_view{ ScopeName, ScopeNameLen - 1 };
			}
			return std::wstring_view{ ScopeName, ScopeNameLen };
		}
		return {};
	}

	ParserThreadTimeLine* ParserInterface::GetThreadTimeLine(uint32 thread_id)
	{
		auto ite = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_id.id == thread_id;
			});
		if (ite != thread_timelines.end())
		{
			if (ite->time_line)
				return ite->time_line.get();
			ite->time_line = std::unique_ptr<ParserThreadTimeLine>(new ParserThreadTimeLine{ ite->thread_id, ite->thread_system_id, *this });
			if (ite->time_line)
				return ite->time_line.get();
		}

		return nullptr;
	}

	/*
	void ParserInterface::AddThread(uint32 thread_id, char const* thread_name)
	{
		std::string_view thread_name_str;
		if (thread_name != nullptr)
		{
			thread_name_str = std::string_view(thread_name);
		}
		auto new_timeline = std::unique_ptr<ParserThreadTimeLine>(new ParserThreadTimeLine{ thread_id, *this });
		auto ite = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_id == thread_id;
			});
		if (ite != thread_timelines.end())
		{
			ite->thread_name = thread_name_str;
		}
		else {
			thread_timelines.emplace_back(TimeLineTuple{ thread_id, std::string{thread_name_str}, std::move(new_timeline) });
		}
		OnThreadDiscovered(thread_id, thread_name_str);
	}
	*/

	/*
	uint32 ParserInterface::OnCPUEventDiscovered(wchar_t const* event_name, std::size_t event_name_len, wchar_t const* file, std::size_t file_name_len, std::size_t line)
	{
		auto cur_event_name = CoverStringView(event_name, event_name_len);
		auto cur_file_name = CoverStringView(file, file_name_len);
		auto event_id = time_infos.size();
		time_infos.emplace_back(
			EventID{ event_id },
			std::wstring{ cur_event_name },
			std::wstring{ cur_file_name },
			line
		);
		if (cur_event_name == L"Frame")
		{
			frame_event_id.push_back(event_id);
		}
		OnCPUEventDiscovered(EventID{ event_id }, cur_event_name, cur_file_name, line);
		return static_cast<uint32>(event_id);
	}
	*/

	auto ParserInterface::GetCPUEventInfo(EventID event_id) const -> std::optional<ParserInterface::CPUEventInfo>
	{
		if (event_id.id < time_infos.size())
		{
			auto& ref = time_infos[event_id.id];
			return CPUEventInfo{ ref.id, ref.event_name, ref.file_name, ref.file_line };
		}
		return std::nullopt;
	}

	
	auto ParserInterface::GetThreadInfo(ThreadID thread_id) const -> std::optional<ThreadInfo>
	{
		auto find = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_id == thread_id;
			});
		if (find != thread_timelines.end())
		{
			return ThreadInfo{ find->thread_id, find->thread_system_id, find->thread_name };
		}
		return std::nullopt;
	}

	auto ParserInterface::GetThreadInfo(ThreadSystemID thread_id) const->std::optional<ThreadInfo>
	{
		auto find = std::find_if(thread_timelines.begin(), thread_timelines.end(), [thread_id](const auto& timeline) {
			return timeline.thread_system_id == thread_id;
			});
		if (find != thread_timelines.end())
		{
			return ThreadInfo{ find->thread_id, find->thread_system_id, find->thread_name };
		}
		return std::nullopt;
	}

	bool MetaDataLayoutWrapper::Enum(EnumFunction info_func) const
	{
		return BaseParser::EnumMetaDataSpace(reinterpret_cast<uint8 const*>(data), [](void* Object, wchar_t const* String, uint32 Len, MetaDataSpaceType Type) {
			(*static_cast<Potato::TMP::FunctionRef<void(std::wstring_view, MetaDataSpaceType)>*>(Object))(std::wstring_view{ String, Len }, Type);
			}, &info_func
		);
	}

	bool MetaDataWrapper::Serialize(
		bool (*FieldFunction)(void* Object, MetaDataSpaceType Type, uint32 Index, char const*& Name, uint32& NameLen),
		void* FieldObject,
		void (*ResultFunction)(void* Object, uint8 const* data_ptr, uint32 data_len),
		void* ResultObject
	) const
	{
		return BaseParser::SerializeMetaData(
			format,
			data,
			static_cast<uint32>(meta_data_len),
			FieldFunction,
			FieldObject,
			ResultFunction,
			ResultObject
		);
	}

	bool MetaDataWrapper::ForeachValue(Potato::TMP::FunctionRef<bool(
		std::span<std::uint32_t const> stack,
		MetaDataValueWrapper key,
		MetaDataValueWrapper value
	)> func) const
	{
		return BaseParser::ForeachMetaData(
			format,
			data,
			meta_data_len,
			[](
				void* Object,
				uint32 const* Stack,
				uint32 StackLen,
				MetaDataValueType KeyType,
				void const* KeyPtr,
				uint32 KeyElementLen,
				uint32 KeyArrayLen,
				MetaDataValueType type,
				void const* DataPtr,
				uint32 ElementLen,
				uint32 ArrayLen
			) -> bool {
				return (*static_cast<Potato::TMP::FunctionRef<bool(
					std::span<std::uint32_t const> stack,
					MetaDataValueWrapper key,
					MetaDataValueWrapper value
				)>*>(Object))(
					std::span<std::uint32_t const>{ Stack, StackLen },
					MetaDataValueWrapper{ KeyType, KeyPtr, KeyElementLen, KeyArrayLen },
					MetaDataValueWrapper{ type, DataPtr, ElementLen, ArrayLen }
				);
			},
			&func
		);
	}

	std::span<double const> MetaDataValueWrapper::AsDouble() const
	{
		if (value_type == InsightParser::MetaDataValueType::Double)
		{
			return std::span(static_cast<double const*>(data_ptr), array_count);
		}
		return {};
	}
	std::span<std::int64_t const> MetaDataValueWrapper::AsInt64() const
	{
		if (value_type == InsightParser::MetaDataValueType::Int64)
		{
			return std::span(static_cast<std::int64_t const*>(data_ptr), array_count);
		}
		return {};
	}
	std::span<std::uint64_t const> MetaDataValueWrapper::AsUInt64() const
	{
		if (value_type == InsightParser::MetaDataValueType::UInt64)
		{
			return std::span(static_cast<std::uint64_t const*>(data_ptr), array_count);
		}
		return {};
	}
	std::span<wchar_t const> MetaDataValueWrapper::AsString() const
	{
		if (value_type == InsightParser::MetaDataValueType::WideString)
		{
			return std::span(static_cast<wchar_t const*>(data_ptr), array_count);
		}
		return {};
	}

	std::span<std::uint8_t const> MetaDataValueWrapper::AsByteString() const
	{
		if (value_type == InsightParser::MetaDataValueType::ByteString)
		{
			return std::span(static_cast<std::uint8_t const*>(data_ptr), array_count);
		}
		return {};
	}

	std::span<bool const> MetaDataValueWrapper::AsBool() const
	{
		if (value_type == InsightParser::MetaDataValueType::Bool)
		{
			return std::span(static_cast<bool const*>(data_ptr), array_count);
		}
		return {};
	}

	/*
	void ParserInterface::SetMetadata(uint32 MetaDataId, MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, uint32 TimerId, uint32 ThreadId)
	{
		AddMetaData(TimerId, format, meta_data, meta_data_len, ThreadId);
	}


	uint32 ParserInterface::AddMetaData(uint32 event_id, MetaDataFormat format, uint8 const* data, std::size_t meta_data_len, uint32 thread_id)
	{
		return 0;

		if (thread_id == 1)
		{
			volatile int ui = 0;
		}
		if (data != nullptr && meta_data_len != 0)
		{
			if (std::find(frame_event_id.begin(), frame_event_id.end(), event_id) != frame_event_id.end())
			{
				wchar_t const* frame_count = nullptr;
				std::size_t frame_count_len = 0;
				if (BaseParser::TryReadFromMetaData(format, data, meta_data_len, "Name", frame_count, frame_count_len) && frame_count != nullptr)
				{
					std::wstring_view frame_count_string = { frame_count, frame_count_len };
					std::size_t frame_count_num = 0;
					auto info = Potato::Format::DirectDeformat(frame_count_string, frame_count_num);
					if (info)
					{
						auto find = std::find_if(
							thread_timelines.begin(),
							thread_timelines.end(),
							[=](TimeLineTuple const& tuple) {
								return tuple.thread_id == thread_id;
							}
						);
						if (find != thread_timelines.end())
						{
							find->time_line->frame_count = frame_count_num;
						}
					}
				}
			}
		}
		return event_id;
	}
	*/

	void ParserInterface::OnThreadDiscovered(uint32 thread_id, uint32 thread_system_id, char const* thread_name, std::size_t thread_name_len)
	{
		std::string_view thread_name_view{ thread_name, thread_name_len };
		thread_timelines.emplace_back(
			ThreadID{ thread_id },
			ThreadSystemID{ thread_system_id },
			std::string{ thread_name, thread_name_len },
			std::unique_ptr<ParserThreadTimeLine>{}
		);
		OnThreadDiscovered(ThreadID{ thread_id }, ThreadSystemID{ thread_system_id }, thread_name_view);
	}

	void ParserInterface::AllAnalyzeDone()
	{
		for (auto& ite : thread_timelines)
		{
			if (ite.time_line)
			{
				while (ite.time_line->depth != 0 && ite.time_line->event.events.size() > 0)
				{
					ite.time_line->AppendEndEvent(
						ite.time_line->last_time.count()
					);
				}
			}
		}
	}

}
