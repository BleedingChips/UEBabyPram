
#include "Trace/Analyzer.h"
#include "Analysis/Engine.h"
#include "Analysis/StreamReader.h"
#include "TraceServices/AnalyzerFactories.h"
#include "Templates/UniquePtr.h"
#include "Trace\DataStream.h"
#include "TraceServices/Model/Threads.h"
#include "TraceServices/Model/TimingProfiler.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "CborReader.h"
#include "CborWriter.h"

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

	using MetaDataForeachFunction = bool (*)(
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
	);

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
		MetaDataForeachFunction ForeachFunc,
		void* ForeachObject
	)
	{
		FAnsiStringView Name = Info.GetName();
		uint32 const Stack = Index;
		if (Info.IsArray())
		{
			auto Reader = EventData.GetArray<ValueType>(Info.GetName());
			return (*ForeachFunc)(
				ForeachObject,
				&Stack,
				1,
				MetaDataValueType::ByteString,
				Name.GetData(),
				1,
				static_cast<uint32>(Name.Len()),
				MetaDataValueTypeMapping<ValueType>::Value,
				Reader.GetData(),
				static_cast<uint32>(sizeof(ValueType)),
				Reader.Num()
			);
		}
		else {
			auto Value = EventData.GetValue<ValueType>(Info.GetName());
			return (*ForeachFunc)(
				ForeachObject,
				&Stack,
				1,
				MetaDataValueType::ByteString,
				Name.GetData(),
				1,
				static_cast<uint32>(Name.Len()),
				MetaDataValueTypeMapping<ValueType>::Value,
				&Value,
				static_cast<uint32>(sizeof(ValueType)),
				1
			);
		}
	}

	enum class CborWalkResult : uint8
	{
		Continue,
		Stop,
		Error
	};

	struct CborMetaDataValue
	{
		MetaDataValueType type = MetaDataValueType::None;
		void const* data_ptr = nullptr;
		uint32 element_len = 0;
		uint32 array_len = 0;
		int64 int_value = 0;
		uint64 uint_value = 0;
		double double_value = 0.0;
		bool bool_value = false;
		FString wide_string;
	};

	void DecodeCborMetaDataValue(FCborContext const& Context, CborMetaDataValue& Value)
	{
		Value = CborMetaDataValue{};
		switch (Context.MajorType())
		{
		case ECborCode::Int:
			Value.int_value = Context.AsInt();
			Value.type = MetaDataValueType::Int64;
			Value.data_ptr = &Value.int_value;
			Value.element_len = static_cast<uint32>(sizeof(Value.int_value));
			Value.array_len = 1;
			break;
		case ECborCode::Uint:
			Value.uint_value = Context.AsUInt();
			Value.type = MetaDataValueType::UInt64;
			Value.data_ptr = &Value.uint_value;
			Value.element_len = static_cast<uint32>(sizeof(Value.uint_value));
			Value.array_len = 1;
			break;
		case ECborCode::TextString:
			Value.wide_string = Context.AsString();
			Value.type = MetaDataValueType::WideString;
			Value.data_ptr = *Value.wide_string;
			Value.element_len = static_cast<uint32>(sizeof(wchar_t));
			Value.array_len = static_cast<uint32>(Value.wide_string.Len());
			break;
		case ECborCode::ByteString:
		{
			TArrayView<const uint8> Bytes = Context.AsByteArray();
			Value.type = MetaDataValueType::ByteString;
			Value.data_ptr = Bytes.GetData();
			Value.element_len = 1;
			Value.array_len = static_cast<uint32>(Bytes.Num());
			break;
		}
		case ECborCode::Prim:
		{
			auto RawCode = Context.RawCode();
			if (RawCode == (ECborCode::Prim | ECborCode::Value_4Bytes))
			{
				Value.double_value = Context.AsFloat();
				Value.type = MetaDataValueType::Double;
				Value.data_ptr = &Value.double_value;
				Value.element_len = static_cast<uint32>(sizeof(Value.double_value));
				Value.array_len = 1;
			}
			else if (RawCode == (ECborCode::Prim | ECborCode::Value_8Bytes))
			{
				Value.double_value = Context.AsDouble();
				Value.type = MetaDataValueType::Double;
				Value.data_ptr = &Value.double_value;
				Value.element_len = static_cast<uint32>(sizeof(Value.double_value));
				Value.array_len = 1;
			}
			else if (RawCode == (ECborCode::Prim | ECborCode::True) || RawCode == (ECborCode::Prim | ECborCode::False))
			{
				Value.bool_value = Context.AsBool();
				Value.type = MetaDataValueType::Bool;
				Value.data_ptr = &Value.bool_value;
				Value.element_len = static_cast<uint32>(sizeof(Value.bool_value));
				Value.array_len = 1;
			}
			break;
		}
		default:
			break;
		}

		if (Value.type == MetaDataValueType::None)
		{
			Value.type = MetaDataValueType::UnSupport;
		}
	}

	CborWalkResult EmitCborMetaDataValue(
		FCborContext const& Context,
		CborMetaDataValue const& Key,
		TArray<uint32> const& Stack,
		MetaDataForeachFunction ForeachFunc,
		void* ForeachObject
	)
	{
		CborMetaDataValue Value;
		DecodeCborMetaDataValue(Context, Value);

		bool const Continue = (*ForeachFunc)(
			ForeachObject,
			Stack.GetData(),
			static_cast<uint32>(Stack.Num()),
			Key.type,
			Key.data_ptr,
			Key.element_len,
			Key.array_len,
			Value.type,
			Value.data_ptr,
			Value.element_len,
			Value.array_len
		);
		return Continue ? CborWalkResult::Continue : CborWalkResult::Stop;
	}

	CborWalkResult ProcessCborMetaDataValue(
		FCborReader& Reader,
		FCborContext const& Context,
		CborMetaDataValue const& Key,
		TArray<uint32>& Stack,
		MetaDataForeachFunction ForeachFunc,
		void* ForeachObject
	);

	CborWalkResult ProcessCborMap(
		FCborReader& Reader,
		FCborContext const& MapContext,
		TArray<uint32>& Stack,
		MetaDataForeachFunction ForeachFunc,
		void* ForeachObject
	)
	{
		bool const Finite = MapContext.IsFiniteContainer();
		uint64 const PairCount = Finite ? MapContext.AsLength() / 2 : 0;
		uint32 PairIndex = 0;

		while (true)
		{
			if (Finite && PairIndex >= PairCount)
			{
				break;
			}

			FCborContext KeyContext;
			if (!Reader.ReadNext(KeyContext))
			{
				return CborWalkResult::Error;
			}
			if (KeyContext.IsBreak())
			{
				return Finite ? CborWalkResult::Error : CborWalkResult::Continue;
			}

			CborMetaDataValue Key;
			if (KeyContext.IsContainer())
			{
				if (!Reader.SkipContainer(KeyContext.MajorType()))
				{
					return CborWalkResult::Error;
				}
				Key.type = MetaDataValueType::UnSupport;
			}
			else
			{
				DecodeCborMetaDataValue(KeyContext, Key);
			}

			FCborContext ValueContext;
			if (!Reader.ReadNext(ValueContext))
			{
				return CborWalkResult::Error;
			}
			if (ValueContext.IsBreak())
			{
				return CborWalkResult::Error;
			}

			Stack.Add(PairIndex);
			CborWalkResult const Result = ProcessCborMetaDataValue(
				Reader, ValueContext, Key, Stack, ForeachFunc, ForeachObject
			);
			Stack.Pop();
			if (Result != CborWalkResult::Continue)
			{
				return Result;
			}
			++PairIndex;
		}

		if (Finite)
		{
			FCborContext EndContext;
			if (!Reader.ReadNext(EndContext) || !EndContext.IsBreak())
			{
				return CborWalkResult::Error;
			}
		}
		return CborWalkResult::Continue;
	}

	CborWalkResult ProcessCborMetaDataValue(
		FCborReader& Reader,
		FCborContext const& Context,
		CborMetaDataValue const& Key,
		TArray<uint32>& Stack,
		MetaDataForeachFunction ForeachFunc,
		void* ForeachObject
	)
	{
		switch (Context.MajorType())
		{
		case ECborCode::Map:
			return ProcessCborMap(Reader, Context, Stack, ForeachFunc, ForeachObject);
		case ECborCode::Array:
		{
			bool const Continue = (*ForeachFunc)(
				ForeachObject,
				Stack.GetData(),
				static_cast<uint32>(Stack.Num()),
				Key.type,
				Key.data_ptr,
				Key.element_len,
				Key.array_len,
				MetaDataValueType::UnSupport,
				nullptr,
				0,
				0
			);
			if (!Continue)
			{
				return CborWalkResult::Stop;
			}
			if (!Reader.SkipContainer(ECborCode::Array))
			{
				return CborWalkResult::Error;
			}
			return CborWalkResult::Continue;
		}
		default:
			return EmitCborMetaDataValue(Context, Key, Stack, ForeachFunc, ForeachObject);
		}
	}


	bool BaseParser::ForeachMetaData(
		MetaDataFormat Format,
		uint8 const* Data,
		uint32 DataLen,
		MetaDataForeachFunction ForeachFunc,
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
					auto& Types = EventData.GetTypeInfo();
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
						{
							uint32 const Stack = Index;
							FAnsiStringView Name = Info->GetName();
							FAnsiStringView Value;
							EventData.GetString(Info->GetName(), Value);
							Continue = (*ForeachFunc)(
								ForeachObject,
								&Stack,
								1,
								MetaDataValueType::ByteString,
								Name.GetData(),
								1,
								static_cast<uint32>(Name.Len()),
								MetaDataValueType::ByteString,
								Value.GetData(),
								1,
								static_cast<uint32>(Value.Len())
							);
							break;
						}
						case UE::Trace::IAnalyzer::FEventFieldInfo::EType::WideString:
						{
							uint32 const Stack = Index;
							FAnsiStringView Name = Info->GetName();
							FWideStringView Value;
							EventData.GetString(Info->GetName(), Value);
							Continue = (*ForeachFunc)(
								ForeachObject,
								&Stack,
								1,
								MetaDataValueType::ByteString,
								Name.GetData(),
								1,
								static_cast<uint32>(Name.Len()),
								MetaDataValueType::WideString,
								Value.GetData(),
								static_cast<uint32>(sizeof(wchar_t)),
								static_cast<uint32>(Value.Len())
							);
							break;
						}
						default:
						{
							uint32 const Stack = Index;
							FAnsiStringView Name = Info->GetName();
							Continue = (*ForeachFunc)(
								ForeachObject,
								&Stack,
								1,
								MetaDataValueType::ByteString,
								Name.GetData(),
								1,
								static_cast<uint32>(Name.Len()),
								MetaDataValueType::UnSupport,
								nullptr,
								0,
								0
							);
							break;
						}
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
				TArray<uint32> Stack;
				CborMetaDataValue NoKey;
				bool Stopped = false;
				uint32 Index = 0;
				while (!Stopped && CborReader.ReadNext(CborContext))
				{
					if (CborContext.IsBreak())
					{
						break;
					}

					Stack.Reset();
					Stack.Add(Index);
					CborWalkResult const Result = ProcessCborMetaDataValue(
						CborReader, CborContext, NoKey, Stack, ForeachFunc, ForeachObject
					);
					if (Result == CborWalkResult::Error)
					{
						return false;
					}
					if (Result == CborWalkResult::Stop)
					{
						Stopped = true;
					}
					++Index;
				}

				if (CborReader.IsError())
				{
					return false;
				}
				return true;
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

	namespace
	{
		template<typename ValueType>
		void WriteMetaDataCborArray(
			FCborWriter& CborWriter,
			UE::Trace::IAnalyzer::TArrayReader<ValueType> const& Reader
		)
		{
			uint32 const Count = Reader.Num();
			if (Count == 0)
			{
				CborWriter.WriteNull();
				return;
			}

			CborWriter.WriteContainerStart(ECborCode::Array, Count);
			for (uint32 Index = 0; Index < Count; ++Index)
			{
				ValueType const Value = Reader[Index];
				CborWriter.WriteValue(Value);
			}
		}

		void WriteMetaDataCborValue(
			FCborWriter& CborWriter,
			UE::Trace::IAnalyzer::FEventData const& EventData,
			UE::Trace::IAnalyzer::FEventFieldInfo const& FieldInfo
		)
		{
			using EType = UE::Trace::IAnalyzer::FEventFieldInfo::EType;
			char const* const FieldName = FieldInfo.GetName();

			if (FieldInfo.GetType() == EType::AnsiString)
			{
				FAnsiStringView View;
				EventData.GetString(FieldName, View);
				CborWriter.WriteValue(reinterpret_cast<char const*>(View.GetData()), View.Len());
				return;
			}

			if (FieldInfo.GetType() == EType::WideString)
			{
				FString String;
				EventData.GetString(FieldName, String);
				CborWriter.WriteValue(String);
				return;
			}

			if (FieldInfo.IsArray())
			{
				switch (FieldInfo.GetType())
				{
				case EType::Integer:
					WriteMetaDataCborArray(CborWriter, EventData.GetArray<uint64>(FieldName));
					break;
				case EType::Float:
					WriteMetaDataCborArray(CborWriter, EventData.GetArray<double>(FieldName));
					break;
				default:
					CborWriter.WriteNull();
					break;
				}
				return;
			}

			if (FieldInfo.GetType() == EType::Integer)
			{
				if (FieldInfo.IsSigned())
				{
					CborWriter.WriteValue(EventData.GetValue<int64>(FieldName));
				}
				else
				{
					CborWriter.WriteValue(EventData.GetValue<uint64>(FieldName));
				}
				return;
			}

			if (FieldInfo.GetType() == EType::Float)
			{
				CborWriter.WriteValue(EventData.GetValue<double>(FieldName));
				return;
			}

			CborWriter.WriteNull();
		}
	}

	bool BaseParser::SerializeMetaData(
		MetaDataFormat Format,
		uint8 const* Data,
		uint32 DataLen,
		bool (*FieldFunction)(void* Object, MetaDataSpaceType Type, uint32 Index, char const*& Name, uint32& NameLen),
		void* FieldObject,
		void (*ResultFunction)(void* Object, uint8 const* data_ptr, uint32 data_len),
		void* ResultObject
	)
	{
		if (Data == nullptr || ResultFunction == nullptr)
		{
			return false;
		}

		switch (Format)
		{
		case MetaDataFormat::CborData:
			ResultFunction(ResultObject, Data, DataLen);
			return true;
		case MetaDataFormat::EventData:
			break;
		default:
			return false;
		}

		if (DataLen == 0)
		{
			return false;
		}

		auto const& EventData = *reinterpret_cast<UE::Trace::IAnalyzer::FEventData const*>(Data);

		if (FieldFunction == nullptr)
		{
			TArray<uint8> CborData;
			EventData.SerializeToCbor(CborData);
			ResultFunction(ResultObject, CborData.GetData(), static_cast<uint32>(CborData.Num()));
			return true;
		}

		auto const& TypeInfo = EventData.GetTypeInfo();
		uint32 const FieldCount = TypeInfo.GetFieldCount();

		TArray<uint8> CborData;
		{
			FMemoryWriter MemoryWriter(CborData, false, true);
			FCborWriter CborWriter(&MemoryWriter, ECborEndianness::StandardCompliant);

			TArray<char> NameBuffer;
			for (uint32 Index = 0; Index < FieldCount; ++Index)
			{
				char const* Name = nullptr;
				uint32 NameLen = 0;
				if (!FieldFunction(FieldObject, MetaDataSpaceType::Field, Index, Name, NameLen))
				{
					break;
				}
				if (Name == nullptr || NameLen == 0)
				{
					return false;
				}

				NameBuffer.Reset();
				NameBuffer.Append(Name, NameLen);
				NameBuffer.Add('\0');

				UE::Trace::IAnalyzer::FEventFieldInfo const* FieldInfo = nullptr;
				int32 const FieldIndex = TypeInfo.GetFieldIndex(NameBuffer.GetData());
				if (FieldIndex >= 0)
				{
					FieldInfo = TypeInfo.GetFieldInfo(static_cast<uint32>(FieldIndex));
				}
				if (FieldInfo == nullptr)
				{
					// The name may be a descriptive name which the EventData does not carry, so the field at the
					// same index is used as the fallback.
					FieldInfo = TypeInfo.GetFieldInfo(Index);
				}

				if (FieldInfo != nullptr)
				{
					WriteMetaDataCborValue(CborWriter, EventData, *FieldInfo);
				}
				else
				{
					CborWriter.WriteNull();
				}
			}
		}

		ResultFunction(ResultObject, CborData.GetData(), static_cast<uint32>(CborData.Num()));
		return true;
	}
}

//export import UEBabyPramInsightInterface;
