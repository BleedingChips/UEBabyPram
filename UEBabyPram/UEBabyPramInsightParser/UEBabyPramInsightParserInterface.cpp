
#include "Trace/Analyzer.h"
#include "Analysis/Engine.h"
#include "Analysis/StreamReader.h"
#include "TraceServices/AnalyzerFactories.h"
#include "Templates/UniquePtr.h"
#include "Trace\DataStream.h"
#include "TraceServices/Model/Threads.h"
#include "TraceServices/Model/TimingProfiler.h"
#include "Serialization/MemoryReader.h"
#include "CborReader.h"

#include "UEBabyPramInsightParserAnalysisInterface.h"
#include "UEBabyPramInsightParserCPUAnalysis.h"
#include "UEBabyPramInsightParserInterface.h"
#include "UEBabyPramInsightParserPlatformAnalysis.h"
#include "UEBabyPramInsightParserAnalysisContext.h"
#include "UEBabyPramInsightParserMemoryAnalysis.h"
#include "UEBabyPramInsightParserBookMarksAnalysis.h"
#include "UEBabyPramInsightParserLoadingAnalysis.h"
#include "UEBabyPramInsightParserMetaDataAnalysis.h"

namespace UEBabyPram::InsightParser
{

	struct BaseContextWrapperWrapper : public UE::Trace::FEnginContextWrapper
	{
		BaseContextWrapperWrapper(BaseContextWrapper& Wrapper) : Wrapper(Wrapper) {}
		BaseContextWrapper& Wrapper;
		virtual void SetAsyncThread(UE::Trace::FEngineContextWrapperAsyncFunctionT Function, void* Object)
		{
			Wrapper.AddAsyncFuntion(Function, Object);
		}
	};


	void ExecuteParser(DataResourceInterface& resource, BaseParser& parser, BaseContextWrapper& context_wrapper)
	{

		AnalysisContext ana_context{};

		CPUScopeAnalyzer cpu_analyzer{ parser, ana_context };

		FPlatformEventTraceAnalyzer platform_event_analyzer{ parser };
		FMemoryAnalyzer memory_analyze{ parser, ana_context };
		FBookmarksAnalyzer bool_mark_analyze{parser};
		FMetadataAnalysis meta_data_analyze{ parser };
		//TraceServices::FAsyncLoadingTraceAnalyzer loading_analyzer{ parser };
		//TSharedPtr<TraceServices::IAnalysisSession> Session = TraceServices::CreateAnalysisSession(0, nullptr, {});


		//TraceServices::FTimingProfilerProvider provider{*Session };
		//FSummarizeCpuProfilerProvider CpuProfilerProvider;
		//TSharedPtr<UE::Trace::IAnalyzer> CpuProfilerAnalyzer = TraceServices::CreateCpuProfilerAnalyzer(*Session, FTimingProfilerProvider, FTimingProfilerProvider);

		TArray<UE::Trace::IAnalyzer*> List = { &cpu_analyzer, &platform_event_analyzer, &memory_analyze, &bool_mark_analyze, &meta_data_analyze };
		UE::Trace::FMessageDelegate Delegate;

		BaseContextWrapperWrapper Wrapper{ context_wrapper };

		UE::Trace::FAnalysisEngine engine{ std::move(List), std::move(Delegate), Wrapper };

		engine.Begin();

		context_wrapper.StartAsync();

		UE::Trace::FStreamBuffer Buffer(4 << 20);
		while (true)
		{

			int32 BytesRead = Buffer.Fill([&](uint8* Out, uint32 Size)
				{
					return resource.Read(Out, Size);
				});

			if (BytesRead <= 0)
			{
				break;
			}

			if (!engine.OnData(Buffer))
			{
				break;
			}
		}

		engine.End();

		// The parser sets its own completion markers in AllAnalyzeDone and waits for its tasks to drain before the
		// task context is terminated. The parser also completes the remaining stack trees in AllAnalyzeDone, so the
		// task context must still be alive at that point.
		parser.AllAnalyzeDone();

		context_wrapper.FlushAndEndAsync();
		
	}

	bool BaseParser::TryReadFromMetaData(MetaDataFormat format, uint8 const* meta_data, std::size_t meta_data_len, char const* field_name, wchar_t const*& out_string, std::size_t& string_len)
	{
		if (meta_data == nullptr || field_name == nullptr)
			return false;

		switch (format)
		{
		case MetaDataFormat::EventData:
		{
			auto EventData = reinterpret_cast<UE::Trace::IAnalyzer::FEventData const*>(meta_data);
			FStringView view;
			if (EventData->GetString(field_name, view))
			{
				out_string = view.GetData();
				string_len = view.Len();
				return true;
			}
			break;
		}
		default:
			break;
		}
		return false;
	}

	template<class ValueType>
	struct MetaDataValueTypeMapping;

	template<>
	struct MetaDataValueTypeMapping<double>
	{
		static const MetaDataValueType Value = MetaDataValueType::Double;
	};

	template<>
	struct MetaDataValueTypeMapping<int64>
	{
		static const MetaDataValueType Value = MetaDataValueType::Int64;
	};

	template<>
	struct MetaDataValueTypeMapping<uint64>
	{
		static const MetaDataValueType Value = MetaDataValueType::UInt64;
	};

	template<class ValueType>
	bool ReadEventDataValue(
		UE::Trace::IAnalyzer::FEventData const& EventData,
		UE::Trace::IAnalyzer::FEventFieldInfo const& Info,
		uint32 Index,
		bool (*ForeachFunc) (void* Object, uint32 Index, char const* Name, uint32 NameLen, MetaDataValueType type, void const* DataPtr, uint32 ArrayLen),
		void* ForeachObject
	)
	{
		FAnsiStringView Name = Info.GetName();
		if (Info.IsArray())
		{
			auto Reader = EventData.GetArray<ValueType>(Info.GetName());
			return (*ForeachFunc)(ForeachObject, Index, Name.GetData(), Name.Len(), MetaDataValueTypeMapping<ValueType>::Value, Reader.GetData(), Reader.Num());
		}
		else {
			auto Value = EventData.GetValue<ValueType>(Info.GetName());
			return (*ForeachFunc)(ForeachObject, Index, Name.GetData(), Name.Len(), MetaDataValueTypeMapping<ValueType>::Value, &Value, 1);
		}
	}


	bool BaseParser::ForeachMetaData(
		MetaDataFormat Format,
		uint8 const* Data,
		uint32 DataLen,
		bool (*ForeachFunc) (void* Object, uint32 Index, char const* Name, uint32 NameLen, MetaDataValueType type, void const* DataPtr, uint32 ArrayLen),
		void* ForeachObject
	)
	{
		if (Data != nullptr && DataLen != 0 && ForeachFunc != nullptr)
		{
			switch (Format)
			{
			case MetaDataFormat::EventData:
				{
					auto& EventData = *reinterpret_cast<UE::Trace::IAnalyzer::FEventData const*>(Data);
					auto Types = EventData.GetTypeInfo();
					uint32 Index = 0;
					while (true)
					{
						auto Info = Types.GetFieldInfo(Index);
						if (Info == nullptr)
							break;
						auto Handle = Types.GetFieldHandleUnchecked(Index);
						void const* TargetData = EventData.GetValueRaw(Handle);
						bool Continue = true;
						switch (Info->GetType())
						{
						case UE::Trace::IAnalyzer::FEventFieldInfo::EType::Float:
						{
							Continue = ReadEventDataValue<double>(EventData, *Info, Index, ForeachFunc, ForeachObject);
							break;
						}
						case UE::Trace::IAnalyzer::FEventFieldInfo::EType::Integer:
						{
							if (Info->IsSigned())
							{
								Continue = ReadEventDataValue<int64>(EventData, *Info, Index, ForeachFunc, ForeachObject);
							}
							else {
								Continue = ReadEventDataValue<uint64>(EventData, *Info, Index, ForeachFunc, ForeachObject);
							}
							break;
						}
						case UE::Trace::IAnalyzer::FEventFieldInfo::EType::AnsiString:
						case UE::Trace::IAnalyzer::FEventFieldInfo::EType::WideString:
						{
							FAnsiStringView Name = Info->GetName();
							FString String;
							EventData.GetString(Info->GetName(), String);
							FStringView StringView = String;
							Continue = (*ForeachFunc)(ForeachObject, Index, Name.GetData(), Name.Len(), MetaDataValueType::WideString, StringView.GetData(), StringView.Len());
							break;
						}
						default:
							Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::UnSupport, nullptr, 0);
							break;
						}
						if (!Continue)
							break;
						++Index;
					}
					return true;
				}
			case MetaDataFormat::CborData:
			{
				FMemoryReaderView MemoryReader(TArrayView<uint8 const>{Data, static_cast<int>(DataLen)});
				FCborReader CborReader(&MemoryReader, ECborEndianness::StandardCompliant);
				FCborContext CborContext;
				bool Continue = true;
				uint32 Index = 0;
				while (CborReader.ReadNext(CborContext) && Continue)
				{
					auto MajorType = CborContext.MajorType();
					switch (MajorType)
					{
					case ECborCode::Int:
					{
						auto Value = CborContext.AsInt();
						Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::Int64, &Value, 1);
						break;
					}
					case ECborCode::Uint:
					{
						auto Value = CborContext.AsUInt();
						Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::UInt64, &Value, 1);
						break;
					}
					case ECborCode::TextString:
					{
						auto String = CborContext.AsString();
						FStringView StringView = String;
						Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::WideString, StringView.GetData(), StringView.Len());
						break;
					}
					case ECborCode::Prim:
					{
						auto RawCode = CborContext.RawCode();
						if (RawCode == (ECborCode::Prim | ECborCode::Value_4Bytes))
						{
							double Value = CborContext.AsFloat();
							Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::Double, &Value, 1);
							break;
						}
						else if (RawCode == (ECborCode::Prim | ECborCode::Value_8Bytes))
						{
							double Value = CborContext.AsDouble();
							Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::Double, &Value, 1);
						}
						else if (RawCode == (ECborCode::Prim | ECborCode::True) || RawCode == (ECborCode::Prim | ECborCode::False))
						{
							bool Value = CborContext.AsBool();
							Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::Bool, &Value, 1);
						}
						else{
							Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::UnSupport, nullptr, 0);
						}
						break;
					}
					default:
						Continue = (*ForeachFunc)(ForeachObject, Index, nullptr, 0, MetaDataValueType::UnSupport, nullptr, 0);
						break;
					}
					Index += 1;
				}
			}
			}
			return true;
		}
		return false;
	}


	/*
	bool EnumMetaData(
		MetaDataFormat Format,
		uint8 const* Data,
		uint32 DataLen,
		uint32 Index,
		void (*OutputFunction) (void* Object, char const* Name, uint32 NameLen, void const* Data, uint32 DataLen),
		void* OutputObject,
		uint8 const*& NextData,
		uint32& NextLen,
		uint32& NextIndex
	)
	{
		if (Data != nullptr && DataLen != 0)
		{
			switch (Format)
			{
			case MetaDataFormat::EventData:
			{
				auto& EventData = *reinterpret_cast<UE::Trace::IAnalyzer::FEventData const*>(Data);
				auto Types = EventData.GetTypeInfo();
				auto Info = Types.GetFieldInfo(Index);
				if (Info != nullptr)
				{
					FAnsiStringView Name = Info->GetName();
					auto Handle = Types.GetFieldHandleUnchecked(Index);
					void const* TargetData = EventData.GetValueRaw(Handle);
					{
						auto TempData = Data;
						NextData = TempData;
						auto TempDataLen = DataLen;
						NextLen = TempDataLen;
						auto TempIndex = Index;
						NextIndex = TempIndex + 1;
					}
					(*OutputFunction)(OutputObject, Name.GetData(), Name.Len(), TargetData, Info->GetSize());
					return true;
				}
				else {
					auto TempData = Data;
					NextData = TempData;
					auto TempDataLen = DataLen;
					NextLen = TempDataLen;
					auto TempIndex = Index;
					NextIndex = TempIndex;
					return false;
				}
				break;
			}
				
			}
		}
		return false;
	}
	*/

	/*
	bool BaseParser::FormatMetaData(
		bool(*MetaDataLayout)(void* Object, MetaDataSpaceType Type, uint32 Index, wchar_t const*& OutString, uint32& OutStringLen),
		void* MetaDataLayoutObject,
		MetaDataFormat Format,
		uint8 const* Data,
		uint32 DataLen,
		void (*OutputFunction) (void* Object, wchar_t const* OutString, uint32 OutStringLen),
		void* OutputObject
	)
	{
		if (MetaDataLayout != nullptr && Data != nullptr && DataLen != 0 && OutputFunction != nullptr)
		{
			FStringView FormatString;
			{
				wchar_t const* FormatStringPtr = nullptr;
				uint32 FormatStringLen = 0;
				if ((*MetaDataLayout)(MetaDataLayoutObject, MetaDataSpaceType::Format, 0, FormatStringPtr, FormatStringLen))
				{
					FormatString = { FormatStringPtr, static_cast<int32>(FormatStringLen) };
				}
			}
			if (FormatString.IsEmpty())
				return false;
			FStringFormatOrderedArguments Arguments;
			switch (Format)
			{
			case MetaDataFormat::CborData:
				break;
			case MetaDataFormat::EventData:
				break;
			default:
				return false;
			}
			FString FormatStringS;
			FormatStringS.Append(FormatString);
			//FString::FmtCharType
			auto Formated = FString::Printf(FormatStringS, Arguments);
		}
		return false;
	}

	
	void BaseParser::TestMetaData(MetaDataFormat format, uint8 const* meta_data, uint32 meta_data_len)
	{
		FString Str;
		FStringFormatNamedArguments;
		Str.
		if (format == MetaDataFormat::CborData)
		{
			FMemoryReaderView MemoryReader(TArrayView<uint8 const>{meta_data, static_cast<int>(meta_data_len)});
			FCborReader CborReader(&MemoryReader, ECborEndianness::StandardCompliant);
			FCborContext CborContext;
			while (CborReader.ReadNext(CborContext))
			{
				auto MajorType = CborContext.MajorType();
				switch (MajorType)
				{
					case ECborCode::TextString:
					{
						FString Field = CborContext.AsString();
						wchar_t const* FieldData = *Field;
						volatile int i = 0;
						break;
					}
				}
				volatile int i2 = 0;
			}
			volatile int i = 0;
		}
		
		
	}
	*/

	bool BaseParser::EnumMetaDataSpace(uint8 const* Data, void (*Function)(void*, wchar_t const*, uint32, MetaDataSpaceType), void* Object)
	{
		if (Data == nullptr || Function == nullptr)
		{
			return false;
		}

		auto& EventData = *reinterpret_cast<UE::Trace::IAnalyzer::FEventData const*>(Data);

		FString Name;
		FString NameFormat;
		EventData.GetString("Name", Name);
		EventData.GetString("NameFormat", NameFormat);
		TArrayView<const uint8> FieldNames = EventData.GetArrayView<uint8>("FieldNames");

		FStringView NameView = Name;
		FStringView NameFormatView = NameFormat;

		(*Function)(Object, NameView.GetData(), NameView.Len(), MetaDataSpaceType::Name);
		(*Function)(Object, NameFormatView.GetData(), NameFormatView.Len(), MetaDataSpaceType::NameFormat);

		if (Name.Compare(NameFormat) == 0)
		{
			Name.Empty();
		}

		int Index = 0;
		while (Index < NameFormat.Len() && Index < Name.Len())
		{
			if (Name[Index] != NameFormat[Index])
			{
				break;
			}

			++Index;
		}

		if (Index > 1)
		{
			NameFormat.MidInline(Index);
		}

		if (Name.IsEmpty())
		{
			const FString Separators = TEXT("% (=");
			Index = 0;
			bool bIsInFormatSpecifier = false;
			while (Index < NameFormat.Len())
			{
				int32 SpecIndex = -1;
				if (Separators.FindChar(NameFormat[Index], SpecIndex))
				{
					Name = NameFormat.Left(Index);
					NameFormat.MidInline(Index);
					break;
				}

				++Index;
			}

			if (Name.IsEmpty())
			{
				if (!NameFormat.IsEmpty())
				{
					Name = NameFormat;
					NameFormat.Empty();
				}
			}
		}

		NameFormatView = NameFormat;

		(*Function)(Object, NameFormatView.GetData(), NameFormatView.Len(), MetaDataSpaceType::Format);


		if (FieldNames.Num() > 0)
		{
			FMemoryReaderView MemoryReader(FieldNames);
			FCborReader CborReader(&MemoryReader, ECborEndianness::StandardCompliant);
			FCborContext CborContext;

			FString Field;
			while (CborReader.ReadNext(CborContext))
			{
				if (CborContext.MajorType() == ECborCode::TextString)
				{
					Field.Empty();
					Field = CborContext.AsString();
					FStringView FieldView = Field;
					(*Function)(Object, FieldView.GetData(), FieldView.Len(), MetaDataSpaceType::Field);
				}
			}
		}
		else {
			(*Function)(Object, nullptr, 0, MetaDataSpaceType::Field);
		}

		return true;
	}
}

//export import UEBabyPramInsightInterface;
