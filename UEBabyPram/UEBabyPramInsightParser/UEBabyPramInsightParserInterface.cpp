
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

	void BaseParser::TestMetaData(MetaDataFormat format, uint8 const* meta_data, uint32 meta_data_len)
	{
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
