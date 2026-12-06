// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Containers/ContainersFwd.h"
#include "Trace/Analysis.h"
#include "Transport/TidPacketTransportContextWrapper.h"

class FMessageLog;

namespace UE {
namespace Trace {

class IAnalyzer;
class FStreamReader;

////////////////////////////////////////////////////////////////////////////////
class FAnalysisEngine
{
public:
						FAnalysisEngine(TArray<IAnalyzer*>&& Analyzers, FMessageDelegate&& InMessage, FEnginContextWrapper& context_wrapper);
						~FAnalysisEngine();
	void				Begin();
	void				End();
	bool				OnData(FStreamReader& Reader);
	FEngineContextWrapperAsyncFunctionT GetAsyncFunction();
private:
	class FImpl;
						FAnalysisEngine(const FAnalysisEngine&) = delete;
						FAnalysisEngine(const FAnalysisEngine&&) = delete;
	FAnalysisEngine		operator = (const FAnalysisEngine&) = delete;
	FAnalysisEngine		operator = (const FAnalysisEngine&&) = delete;
	FImpl*				Impl;
};

} // namespace Trace
} // namespace UE
