#pragma once

#include "CoreTypes.h"
#include "Trace/Analyzer.h"
#include "ProfilingDebugging/MiscTrace.h"

#include "UEBabyPramInsightParserInterface.h"
#include "UEBabyPramInsightParserAnalysisInterface.h"


namespace UEBabyPram::InsightParser
{
	class IAnalysisSession;
	class FMetadataProvider;

	class FMetadataAnalysis : public UE::Trace::IAnalyzer
	{
	public:
		FMetadataAnalysis(BaseParser& Parser);
		virtual ~FMetadataAnalysis() override;

		virtual void OnAnalysisBegin(const FOnAnalysisContext& Context) override;
		virtual void OnAnalysisEnd() override;
		virtual bool OnEvent(uint16 RouteId, EStyle Style, const FOnEventContext& Context) override;

	private:
		uint16 GetOrRegisterType(const FEventTypeInfo& EventInfo);

		enum EMetadataRouteIds
		{
			RouteId_ClearScope,
			RouteId_SaveStack,
			RouteId_RestoreStack,
			RouteId_Metascope,
		};

		BaseParser& Parser;

		/*
		IAnalysisSession& Session;
		FMetadataProvider* MetadataProvider;
		TMap<uint32, uint16> EncounteredMetadataTypes;
		*/
	};

} // namespace TraceServices
