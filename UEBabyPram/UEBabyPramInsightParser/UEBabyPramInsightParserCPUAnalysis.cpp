

#include "Trace/Analyzer.h"
#include "Containers/UnrealString.h"
#include "Containers/StringConv.h"
#include "TraceServices/Utils.h"
#include "Common/Utils.h"
#include "Serialization/MemoryWriter.h"
#include "CborWriter.h"
#include "Serialization/MemoryReader.h"
#include "CborReader.h"
#include "Containers/ArrayView.h"

#include "UEBabyPramInsightParserCPUAnalysis.h"

namespace UEBabyPram::InsightParser
{

	CPUScopeAnalyzer::CPUScopeAnalyzer(BaseParser& Parser, AnalysisContext& Context)
		: Parser(Parser), AnaContext(Context)
	{
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	CPUScopeAnalyzer::~CPUScopeAnalyzer()
	{
		for (auto& KV : ThreadStatesMap)
		{
			FThreadState* ThreadState = KV.Value;
			delete ThreadState;
		}
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::OnAnalysisBegin(const FOnAnalysisContext& Context)
	{
		auto& Builder = Context.InterfaceBuilder;

		if (Parser.IsParserRequired(ParserRequireFlag::EVENT_SPEC))
		{
			Builder.RouteEvent(RouteId_EventSpec, "CpuProfiler", "EventSpec");
		}
		
		Builder.RouteEvent(RouteId_EndThread, "CpuProfiler", "EndThread");

		if (Parser.IsParserRequired(ParserRequireFlag::CPU_EVENT) || Parser.IsParserRequired(ParserRequireFlag::META_DATA))
		{
			Builder.RouteEvent(RouteId_EventBatchV3, "CpuProfiler", "EventBatchV3"); // added in UE 5.6
			Builder.RouteEvent(RouteId_EventBatchV2, "CpuProfiler", "EventBatchV2"); // backward compatibility, added in UE 5.1, removed in 5.6
			Builder.RouteEvent(RouteId_EventBatch, "CpuProfiler", "EventBatch"); // backward compatibility; removed in UE 5.1
			Builder.RouteEvent(RouteId_EndCapture, "CpuProfiler", "EndCapture"); // backward compatibility; removed in UE 5.1
		}

		if (Parser.IsParserRequired(ParserRequireFlag::META_DATA))
		{
			Builder.RouteEvent(RouteId_MetadataSpec, "CpuProfiler", "MetadataSpec");
			Builder.RouteEvent(RouteId_Metadata, "CpuProfiler", "Metadata");
		}

		// The scoped trace events are the source of OnCPUScopeEventDiscovered, which is a part of
		// the metadata interface, so the route is also required when only the metadata is asked for.
		if (
			Parser.IsParserRequired(ParserRequireFlag::CPU_EVENT)
			|| Parser.IsParserRequired(ParserRequireFlag::EVENT_SPEC)
			|| Parser.IsParserRequired(ParserRequireFlag::META_DATA)
			)
		{
			Builder.RouteLoggerEvents(RouteId_CpuScope, "Cpu", true); // scoped trace events
		}
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::OnAnalysisEnd()
	{

		for (auto& KV : ThreadStatesMap)
		{
			FThreadState& ThreadState = *KV.Value;

			if (ThreadState.LastCycle != ~0ull) // if EndThread is not received
			{
				DispatchRemainingPendingEvents(ThreadState);
				EndOpenEvents(ThreadState, std::numeric_limits<double>::infinity());
			}

			check(ThreadState.PendingEvents.Num() == 0); // no pending events
			check(ThreadState.ScopeStack.Num() == 0); // no open events
		}

		bool bPossibleOutputEventTypeIssue = false;
		ScopeNameToTimerIdMap.ValueSort([](const FTimerInfo& A, const FTimerInfo& B) { return A.Count > B.Count; });
		for (auto& KV : ScopeNameToTimerIdMap)
		{
			if (KV.Value.Count < 1000)
			{
				break;
			}
			bPossibleOutputEventTypeIssue = true;
		}
		// Clean-up...
		for (auto& KV : ThreadStatesMap)
		{
			FThreadState* ThreadState = KV.Value;
			delete ThreadState;
		}
		ThreadStatesMap.Reset();
		ThreadStatesMap.Shrink();
		SpecIdToTimerIdMap.Reset();
		SpecIdToTimerIdMap.Shrink();
		ScopeNameToTimerIdMap.Reset();
		ScopeNameToTimerIdMap.Shrink();
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	bool CPUScopeAnalyzer::OnEvent(uint16 RouteId, EStyle Style, const FOnEventContext& Context)
	{

		const auto& EventData = Context.EventData;

		switch (RouteId)
		{

		case RouteId_EventSpec:
		{
			OnEventSpec(Context);
			break;
		}

		case RouteId_EndThread:
		{
			const uint32 ThreadId = TraceServices::FTraceAnalyzerUtils::GetThreadIdField(Context);
			if (!Parser.IsThreadRequired(ThreadId))
			{
				return true;
			}
			FThreadState& ThreadState = GetOrAddThreadState(ThreadId, Context.ThreadInfo.GetName(), Context.ThreadInfo.GetSystemId());

			if (ThreadState.LastCycle == ~0ull)
			{
				// Ignore timing events received after EndThread.
				break;
			}

			{
				DispatchRemainingPendingEvents(ThreadState);
			}

			const uint64 Cycle = EventData.GetValue<uint64>("Cycle", ThreadState.LastCycle); // added in UE 5.4
			if (Cycle != 0)
			{
				ensure(Cycle >= ThreadState.LastCycle);
				double Timestamp = Context.EventTime.AsSeconds(Cycle);
				EndOpenEvents(ThreadState, Timestamp);
			}

			check(ThreadState.PendingEvents.Num() == 0); // no pending events
			check(ThreadState.ScopeStack.Num() == 0); // no open events

			ThreadState.LastCycle = ~0ull;
			break;
		}

		case RouteId_EventBatchV3:
		case RouteId_EventBatchV2: // backward compatibility
		{
			const uint32 ThreadId = Context.ThreadInfo.GetId();
			if (!Parser.IsThreadRequired(ThreadId))
			{
				return true;
			}
			auto ThreadName = Context.ThreadInfo.GetName();
			const uint32 ThreadSystemId = Context.ThreadInfo.GetSystemId();
			FThreadState& ThreadState = GetOrAddThreadState(ThreadId, ThreadName, ThreadSystemId);

			if (ThreadState.LastCycle == ~0ull)
			{
				// Ignore timing events received after EndThread.
				break;
			}

			TArrayView<const uint8> DataView = Context.EventData.GetArrayView<uint8>("Data");
			const uint32 BufferSize = DataView.Num();
			const uint8* BufferPtr = DataView.GetData();

			ProcessBufferV2(Context.EventTime, ThreadState, BufferPtr, BufferSize, RouteId == RouteId_EventBatchV3 ? 3 : 2);

			TotalEventSize += BufferSize;
			break;
		}

		case RouteId_EventBatch: // backward compatibility
		case RouteId_EndCapture: // backward compatibility
		{
			const uint32 ThreadId = TraceServices::FTraceAnalyzerUtils::GetThreadIdField(Context);
			if (!Parser.IsThreadRequired(ThreadId))
			{
				return true;
			}
			FThreadState& ThreadState = GetOrAddThreadState(ThreadId, Context.ThreadInfo.GetName(), Context.ThreadInfo.GetSystemId());

			if (ThreadState.LastCycle == ~0ull)
			{
				// Ignore timing events received after EndThread.
				break;
			}

			TArrayView<const uint8> DataView = TraceServices::FTraceAnalyzerUtils::LegacyAttachmentArray("Data", Context);
			const uint32 BufferSize = DataView.Num();
			const uint8* BufferPtr = DataView.GetData();

			ProcessBuffer(Context.EventTime, ThreadState, BufferPtr, BufferSize);

			if (RouteId == RouteId_EndCapture)
			{
				DispatchRemainingPendingEvents(ThreadState);
				if (ThreadState.LastCycle != 0)
				{
					double Timestamp = Context.EventTime.AsSeconds(ThreadState.LastCycle);
					EndOpenEvents(ThreadState, Timestamp);
				}
				ThreadState.LastCycle = ~0ull;
			}

			TotalEventSize += BufferSize;
			break;
		}

		case RouteId_CpuScope:
			if (Style == EStyle::EnterScope)
			{
				OnCpuScopeEnter(Context);
			}
			else
			{
				OnCpuScopeLeave(Context);
			}
			break;

		case RouteId_MetadataSpec:
			OnMetadataSpec(Context);
			break;

		case RouteId_Metadata:
		{
			const uint32 ThreadId = Context.ThreadInfo.GetId();
			uint32 MetadataId = Context.EventData.GetValue<uint32>("Id");
			uint32 SpecId = Context.EventData.GetValue<uint32>("SpecId");
			auto Metadata = EventData.GetArrayView<uint8>("Metadata");
			if (Metadata.Num() > 0)
			{
				Parser.AddMetaData(SpecId, MetadataId, MetaDataFormat::CborData,
					Metadata.GetData(),
					Metadata.NumBytes(),
					ThreadId
				);
			}

			/*
			uint32 TimerId = GetOrAddTimer(SpecId);

			if (ensure(Metadata.Num() > 0))
			{
				auto ThreadId = TraceServices::FTraceAnalyzerUtils::GetThreadIdField(Context);
				// We don't know if this Metadata trace event or a timing event with metadata arrive first, so handle both cases.
				const uint32* FoundMetadataTimerId = MetadataIdToTimerIdMap.Find(MetadataId);
				if (FoundMetadataTimerId == nullptr)
				{
					TimerId = Parser.AddMetaData(TimerId, 
						MetaDataFormat::CborData,
						Metadata.GetData(),
						Metadata.NumBytes(),
						ThreadId
					);
					MetadataIdToTimerIdMap.Add(MetadataId, TimerId);
				}
				else
				{
					// Replace the placeholder metadata added if we received a timing event with this metadata first.
					Parser.SetMetadata(
						*FoundMetadataTimerId,
						MetaDataFormat::CborData,
						Metadata.GetData(),
						Metadata.Num(),
						TimerId, 
						ThreadId
					);
				}
			}
			*/
			break;
		}

		} // switch (RouteId)

		return true;
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::ProcessBuffer(const FEventTime& EventTime, FThreadState& ThreadState, const uint8* BufferPtr, uint32 BufferSize)
	{

		uint64 LastCycle = ThreadState.LastCycle;

		check(EventTime.GetTimestamp() == 0);
		const uint64 BaseCycle = EventTime.AsCycle64();

		int32 RemainingPending = ThreadState.PendingEvents.Num();
		const FPendingEvent* PendingCursor = ThreadState.PendingEvents.GetData();

		const uint8* BufferEnd = BufferPtr + BufferSize;
		while (BufferPtr < BufferEnd)
		{
			uint64 DecodedCycle = TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr);
			uint64 ActualCycle = (DecodedCycle >> 1);

			// ActualCycle larger or equal to LastCycle means we have a new
			// base value.
			if (ActualCycle < LastCycle)
			{
				ActualCycle += LastCycle;
			}

			// If we late connect we will be joining the cycle stream mid-flow and
			// will have missed out on it's base timestamp. Reconstruct it here.
			if (ActualCycle < BaseCycle)
			{
				ActualCycle += BaseCycle;
			}

			// Dispatch pending events that are younger than the one we've just decoded.
			DispatchPendingEvents(LastCycle, ActualCycle, ThreadState, PendingCursor, RemainingPending, (DecodedCycle & 1ull) != 0);

			double ActualTime = EventTime.AsSeconds(ActualCycle);

			if (DecodedCycle & 1ull)
			{
				uint32 SpecId = IntCastChecked<uint32>(TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr));

				FEventScopeState& ScopeState = ThreadState.ScopeStack.AddDefaulted_GetRef();
				ScopeState.StartCycle = ActualCycle;
				ScopeState.EventTypeId = SpecId;

				ThreadState.Timeline->AppendBeginEvent(ActualTime, SpecId);
			}
			else
			{
				// If we receive mismatched end events ignore them for now.
				// This can happen for example because tracing connects to the store after events were traced. Those events can be lost.
				if (ThreadState.ScopeStack.Num() > 0)
				{
					ThreadState.ScopeStack.Pop();
					ThreadState.Timeline->AppendEndEvent(ActualTime);
				}
			}

			check(ActualCycle > 0);
			LastCycle = ActualCycle;
		}
		check(BufferPtr == BufferEnd);

		if (RemainingPending == 0)
		{
			//CPUPROFILER_DEBUG_LOGF(TEXT("[%u] MetaEvents: %d added\n"), ThreadState.ThreadId, ThreadState.PendingEvents.Num());
			ThreadState.PendingEvents.Reset();
		}
		else
		{
			const int32 NumEventsToRemove = ThreadState.PendingEvents.Num() - RemainingPending;
			ThreadState.PendingEvents.RemoveAt(0, NumEventsToRemove);
		}

		ThreadState.LastCycle = LastCycle;
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::ProcessBufferV2(const FEventTime& EventTime, FThreadState& ThreadState, const uint8* BufferPtr, uint32 BufferSize, int32 Version)
	{

		uint64 LastCycle = ThreadState.LastCycle;

		check(EventTime.GetTimestamp() == 0);
		const uint64 BaseCycle = EventTime.AsCycle64();

		int32 RemainingPending = ThreadState.PendingEvents.Num();
		const FPendingEvent* PendingCursor = ThreadState.PendingEvents.GetData();

		const uint8* BufferEnd = BufferPtr + BufferSize;
		while (BufferPtr < BufferEnd)
		{
			uint64 DecodedCycle = TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr);
			uint64 ActualCycle = (DecodedCycle >> 2);

			// ActualCycle larger or equal to LastCycle means we have a new
			// base value.
			if (ActualCycle < LastCycle)
			{
				ActualCycle += LastCycle;
			}

			// If we late connect we will be joining the cycle stream mid-flow and
			// will have missed out on it's base timestamp. Reconstruct it here.
			if (ActualCycle < BaseCycle)
			{
				ActualCycle += BaseCycle;
			}

			// Dispatch pending events that are younger than the one we've just decoded.
			DispatchPendingEvents(LastCycle, ActualCycle, ThreadState, PendingCursor, RemainingPending, (DecodedCycle & 1ull) != 0);

			double ActualTime = EventTime.AsSeconds(ActualCycle);

			if (DecodedCycle & 2ull)
			{
				constexpr uint32 CoroutineSpecId = (1u << 31u) - 1u;
				constexpr uint32 CoroutineUnknownSpecId = (1u << 31u) - 2u;

				if (DecodedCycle & 1ull)
				{
					uint64 CoroutineId = TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr);
					uint32 TimerScopeDepth = IntCastChecked<uint32>(TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr));

					FStringView CoroutineName = TEXT("Coroutine");
					AddCpuTimer(CoroutineId, TEXT("Coroutine"), nullptr, 0);
					// Begins a "CoroTask" scoped timer.
					{

						TArray<uint8> CborData;
						{
							CborData.Reserve(256);
							FMemoryWriter MemoryWriter(CborData, false, true);
							FCborWriter CborWriter(&MemoryWriter, ECborEndianness::StandardCompliant);
							CborWriter.WriteContainerStart(ECborCode::Map, 2); // 2 is the FieldCount
							CborWriter.WriteValue("Id", 2);
							CborWriter.WriteValue(CoroutineId);
							CborWriter.WriteValue("C", 1); // continuation?
							CborWriter.WriteValue(false);
						}

						Parser.AddMetaData(CoroutineTimerId, UINT32_MAX, MetaDataFormat::CborData, CborData.GetData(), CborData.Num(), ThreadState.ThreadId);

						FEventScopeState& ScopeState = ThreadState.ScopeStack.AddDefaulted_GetRef();
						ScopeState.StartCycle = ActualCycle;
						ScopeState.EventTypeId = CoroutineId;

						ThreadState.Timeline->AppendBeginEvent(ActualTime, CoroutineId);
					}

					// Begins the CPU scoped timers (suspended in previous coroutine execution).
					{
						FStringView CoroutineUnknowName = TEXT("Coroutine <unknown>");
						AddCpuTimer(CoroutineId, TEXT("Coroutine <unknown>"), nullptr, 0);

						//TODO: Restore the saved stack of CPU scoped timers for this CoroutineId.
						for (uint32 i = 0; i < TimerScopeDepth; ++i)
						{
							FEventScopeState& ScopeState = ThreadState.ScopeStack.AddDefaulted_GetRef();
							ScopeState.StartCycle = ActualCycle;
							ScopeState.EventTypeId = CoroutineUnknownTimerId;

							ThreadState.Timeline->AppendBeginEvent(ActualTime, CoroutineUnknownTimerId);
						}
					}
				}
				else
				{
					uint32 TimerScopeDepth = IntCastChecked<uint32>(TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr));

					if (TimerScopeDepth != 0)
					{
						//TODO: Save current stack of CPU scoped timers (using id from metadata of CoroTask timer?)

						// Ends (suspends) the CPU scoped timers.
						for (uint32 i = 0; i < TimerScopeDepth; ++i)
						{
							// If we receive mismatched end events ignore them for now.
							// This can happen for example because tracing connects to the store after events were traced. Those events can be lost.
							if (ThreadState.ScopeStack.Num() > 0)
							{
								ThreadState.ScopeStack.Pop();
								ThreadState.Timeline->AppendEndEvent(ActualTime);
							}
						}

						// Update the "continuation" (suspended or destroyed) metadata flag.
						if (ThreadState.ScopeStack.Num() > 0)
						{
							uint32 MetadataTimerId = ThreadState.ScopeStack.Top().EventTypeId;
							/*
							TArrayView<uint8> Metadata = AnaContext.GetEditableMetadata(MetadataTimerId);
							if (Metadata.Num() > 0)
							{
								// Change the last byte in metadata to "true".
								Metadata.GetData()[Metadata.Num() - 1] = (uint8)(ECborCode::Prim | ECborCode::True);
							}
							*/
						}
					}

					// Ends the "CoroTask" scoped timer.
					{
						// If we receive mismatched end events ignore them for now.
						// This can happen for example because tracing connects to the store after events were traced. Those events can be lost.
						if (ThreadState.ScopeStack.Num() > 0)
						{
							ThreadState.ScopeStack.Pop();
							ThreadState.Timeline->AppendEndEvent(ActualTime);
						}
					}
				}
			}
			else
			{
				if (DecodedCycle & 1ull)
				{
					uint32 SpecId = IntCastChecked<uint32>(TraceServices::FTraceAnalyzerUtils::Decode7bit(BufferPtr));
					if (Version == 3)
					{
						if (SpecId & 1u) // The last bit is set if this is a metadata id.
						{
							// Get the actual Metadata Id.
							uint32 MetadataId = SpecId >> 1;
							uint32* TimerIdPtr = MetadataIdToTimerIdMap.Find(MetadataId);
							if (TimerIdPtr == nullptr)
							{
								constexpr uint32 MetadataUnknownSpecId = (1u << 31u) - 3u;
								AddCpuTimer(MetadataUnknownSpecId, TEXT("Coroutine <unknown>"), nullptr, 0);

								// Add an empty placeholder metadata so we obtain a MetadataId to use as the TimerId. Will be replaced with the actual metadata if the metadata event arrives later.
								//TimerId = Parser.AddMetaData(MetadataUnknownTimerId, MetaDataFormat::CborData, nullptr, 0, ThreadState.ThreadId);
								//MetadataIdToTimerIdMap.Add(MetadataId, TimerId);
							}
							else
							{
								//TimerId = *TimerIdPtr;
							}
						}
						else
						{
							// Get the actual Spec Id.
							SpecId = SpecId >> 1;
						}
					}
					else
					{
					}

					FEventScopeState& ScopeState = ThreadState.ScopeStack.AddDefaulted_GetRef();
					ScopeState.StartCycle = ActualCycle;
					ScopeState.EventTypeId = SpecId;

					ThreadState.Timeline->AppendBeginEvent(ActualTime, SpecId);
				}
				else
				{
					// If we receive mismatched end events ignore them for now.
					// This can happen for example because tracing connects to the store after events were traced. Those events can be lost.
					if (ThreadState.ScopeStack.Num() > 0)
					{
						ThreadState.ScopeStack.Pop();
						ThreadState.Timeline->AppendEndEvent(ActualTime);
					}
				}
			}

			check(ActualCycle > 0);
			LastCycle = ActualCycle;
		}
		check(BufferPtr == BufferEnd);

		if (RemainingPending == 0)
		{
			//CPUPROFILER_DEBUG_LOGF(TEXT("[%u] MetaEvents: %d added\n"), ThreadState.ThreadId, ThreadState.PendingEvents.Num());
			ThreadState.PendingEvents.Reset();
		}
		else
		{
			const int32 NumEventsToRemove = ThreadState.PendingEvents.Num() - RemainingPending;
			ThreadState.PendingEvents.RemoveAt(0, NumEventsToRemove);
		}

		ThreadState.LastCycle = LastCycle;
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::DispatchPendingEvents(
		uint64& LastCycle,
		uint64 CurrentCycle,
		FThreadState& ThreadState,
		const FPendingEvent*& PendingCursor,
		int32& RemainingPending,
		bool bIsBeginEvent)
	{
		if (ThreadState.bShouldIgnorePendingEvents)
		{
			PendingCursor += RemainingPending;
			RemainingPending = 0;
			return;
		}

		for (; RemainingPending > 0; RemainingPending--, PendingCursor++)
		{
			bool bEnter = true;
			uint64 PendingCycle = PendingCursor->Cycle;
			if (int64(PendingCycle) < 0)
			{
				PendingCycle = ~PendingCycle;
				bEnter = false;
			}

			if ((PendingCycle > CurrentCycle) ||
				(PendingCycle == CurrentCycle && !bIsBeginEvent))
			{
				break;
			}

			if (PendingCycle < LastCycle)
			{
				// Time needs to increase monotonically.
				// We are not allowing pending events (with metadata) older than regular CPU timing events.
				// When this happens we further ignore all pending events on this thread.
				// The issue can occur in late connect trace sessions with trace protocol <= 6 (i.e. the scoped events have relative timestamps).
				ThreadState.bShouldIgnorePendingEvents = true;
				PendingCursor += RemainingPending;
				RemainingPending = 0;
				UE_LOG(LogTraceServices, Error, TEXT("[CpuProfiler] Detected non-monotonically increasing timestamp. Further CPU timing events with metadata are ignored on thread %u."), ThreadState.ThreadId);
				break;
			}

			// Update LastCycle in order to verify time (of following pending events) increases monotonically.
			LastCycle = PendingCycle;

			double PendingTime = PendingCursor->Time;

			if (bEnter)
			{
				ThreadState.Timeline->AppendBeginEvent(PendingTime, PendingCursor->TimerId);
			}
			else
			{
				ThreadState.Timeline->AppendEndEvent(PendingTime);
			}
		}

		ThreadState.LastCycle = LastCycle;
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::DispatchRemainingPendingEvents(FThreadState& ThreadState)
	{
		int32 RemainingPending = ThreadState.PendingEvents.Num();
		if (RemainingPending > 0)
		{
			uint64 LastCycle = ThreadState.LastCycle;
			const FPendingEvent* PendingCursor = ThreadState.PendingEvents.GetData();
			DispatchPendingEvents(LastCycle, ~0ull, ThreadState, PendingCursor, RemainingPending, true);
			check(RemainingPending == 0);
			ThreadState.PendingEvents.Reset();
		}
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::EndOpenEvents(FThreadState& ThreadState, double Timestamp)
	{
		while (ThreadState.ScopeStack.Num())
		{
			ThreadState.ScopeStack.Pop();
			ThreadState.Timeline->AppendEndEvent(Timestamp);
		}
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::OnCpuScopeEnter(const FOnEventContext& Context)
	{
		if (Context.EventTime.GetTimestamp() == 0)
		{
			return;
		}

		uint32 ThreadId = Context.ThreadInfo.GetId();
		FThreadState& ThreadState = GetOrAddThreadState(ThreadId, Context.ThreadInfo.GetName(), Context.ThreadInfo.GetSystemId());

		if (ThreadState.bShouldIgnorePendingEvents)
		{
			return;
		}

		uint32 SpecId = Context.EventData.GetTypeInfo().GetId();
		SpecId = ~SpecId; // to keep out of the way of normal spec IDs.
		FAnsiStringView NameStringView = Context.EventData.GetTypeInfo().GetName();
		Parser.OnCPUScopeEventDiscovered(SpecId, NameStringView.GetData(), NameStringView.Len());

		if (Parser.IsParserRequired(ParserRequireFlag::META_DATA))
		{
			Parser.AddMetaData(
				SpecId,
				0,
				MetaDataFormat::EventData,
				reinterpret_cast<uint8 const*>(&Context.EventData),
				Context.EventData.GetSize(),
				ThreadId
			);
		}
		/*
		uint32 TimerId;
		Parser
		if (const uint32* FoundTimerIdBySpecId = SpecIdToTimerIdMap.Find(SpecId))
		{
			TimerId = *FoundTimerIdBySpecId;
		}
		else
		{
			FString ScopeName;
			ScopeName += Context.EventData.GetTypeInfo().GetName();
			TimerId = DefineUniqueTimer(SpecId, *ScopeName, nullptr, 0);
		}

		TimerId = Parser.AddMetaData(
			SpecId,
			MetaDataFormat::EventData, 
			reinterpret_cast<uint8 const*>(&Context.EventData), 
			Context.EventData.GetSize(), 
			ThreadId
		);
		*/

		/*
		TArray<uint8> CborData;
		Context.EventData.SerializeToCbor(CborData);
		if (ensure(CborData.Num() > 0))
		{
			TimerId = AnaContext.AddMetadata(TimerId, MoveTemp(CborData), ThreadId);
		}
		*/

		uint64 Cycle = Context.EventTime.AsCycle64();
		double Time = Context.EventTime.AsSeconds();

		check(ThreadState.LastCycle <= Cycle);
		check(ThreadState.LastPendingEventTime <= Time);
		ThreadState.LastPendingEventTime = Time;

		ThreadState.PendingEvents.Add({ Cycle, Time, SpecId });
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::OnCpuScopeLeave(const FOnEventContext& Context)
	{
		if (Context.EventTime.GetTimestamp() == 0)
		{
			return;
		}

		uint32 ThreadId = Context.ThreadInfo.GetId();
		FThreadState& ThreadState = GetOrAddThreadState(ThreadId, Context.ThreadInfo.GetName(), Context.ThreadInfo.GetSystemId());

		if (ThreadState.bShouldIgnorePendingEvents)
		{
			return;
		}

		uint64 Cycle = Context.EventTime.AsCycle64();
		double Time = Context.EventTime.AsSeconds();

		check(ThreadState.LastCycle <= Cycle);
		check(ThreadState.LastPendingEventTime <= Time);
		ThreadState.LastPendingEventTime = Time;

		ThreadState.PendingEvents.Add({ ~Cycle, Time, 0 });
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::OnEventSpec(const FOnEventContext& Context)
	{
		const auto& EventData = Context.EventData;

		uint32 SpecId = EventData.GetValue<uint32>("Id");

		const TCHAR* TimerName = nullptr;
		FString Name;
		if (EventData.GetString("Name", Name))
		{
			TimerName = *Name;
		}
		else
		{
			uint8 CharSize = EventData.GetValue<uint8>("CharSize");
			if (CharSize == sizeof(ANSICHAR))
			{
				const ANSICHAR* AnsiName = reinterpret_cast<const ANSICHAR*>(EventData.GetAttachment());
				Name = StringCast<TCHAR>(AnsiName).Get();
				TimerName = *Name;
			}
			else if (CharSize == 0 || CharSize == sizeof(TCHAR)) // 0 for backwards compatibility
			{
				TimerName = reinterpret_cast<const TCHAR*>(EventData.GetAttachment());
			}
			else
			{
				Name = FString::Printf(TEXT("<invalid %u>"), SpecId);
				TimerName = *Name;
			}
		}

		if (TimerName[0] == 0)
		{
			Name = FString::Printf(TEXT("<noname %u>"), SpecId);
			TimerName = *Name;
		}

		FString File;
		uint32 Line = 0;
		if (EventData.GetString("File", File) && !File.IsEmpty())
		{
			Line = EventData.GetValue<uint32>("Line");
		}
		const TCHAR* FileName = !File.IsEmpty() ? *File : nullptr;
		AddCpuTimer(SpecId, TimerName, FileName, Line);
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::OnMetadataSpec(const FOnEventContext& Context)
	{
		const auto& EventData = Context.EventData;
		uint32 SpecId = EventData.GetValue<uint32>("Id");
		Parser.AddMetaDataLayout(SpecId, reinterpret_cast<uint8 const*>(&EventData));
		/*
		const auto& EventData = Context.EventData;

		uint32 SpecId = EventData.GetValue<uint32>("Id");

		FString Name, NameFormat;
		EventData.GetString("Name", Name);
		EventData.GetString("NameFormat", NameFormat);
		TArrayView<const uint8> FieldNames = EventData.GetArrayView<uint8>("FieldNames");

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
				else
				{
					Name = AnaContext.StoreString(TEXT("Unknown"));
				}
			}
		}

		FMetadataSpec Spec;
		if (!NameFormat.IsEmpty())
		{
			Spec.Format = AnaContext.StoreString(NameFormat);
		}

		if (FieldNames.Num() > 0)
		{
			FMemoryReaderView MemoryReader(FieldNames);
			FCborReader CborReader(&MemoryReader, ECborEndianness::StandardCompliant);
			FCborContext CborContext;

			while (CborReader.ReadNext(CborContext))
			{
				if (CborContext.MajorType() == ECborCode::TextString)
				{
					FString Field = CborContext.AsString();
					Spec.FieldNames.Add(AnaContext.StoreString(Field));
				}
			}
		}

		uint32 TimerId;
		if (const uint32* FoundTimerIdBySpecId = SpecIdToTimerIdMap.Find(SpecId))
		{
			TimerId = *FoundTimerIdBySpecId;

			SetTimerName(SpecId, TimerId, *Name);
		}
		else
		{
			TimerId = DefineUniqueTimer(SpecId, *Name, nullptr, 0);
		}

		if (Spec.FieldNames.Num() > 0 || Spec.Format != nullptr)
		{
			uint32 MetadataSpecId = Parser.AddMetadataSpec(MoveTemp(Spec));

			const ITimingProfilerProvider* TimingProfilerProvider = AnaContext.GetReadProvider();
			if (TimingProfilerProvider)
			{
				FTimingProfilerTimer PreviousTimer;
				TimingProfilerProvider->ReadTimers(
					[TimerId, &PreviousTimer]
					(const ITimingProfilerTimerReader& TimerReader)
					{
						const FTimingProfilerTimer* PreviousTimerPtr = TimerReader.GetTimer(TimerId);
						if (PreviousTimerPtr)
						{
							PreviousTimer = *PreviousTimerPtr;
						}
					});
				if (PreviousTimer.HasValidMetadataSpecId())
				{
					TimerId = AddCpuTimer(SpecId, *Name, PreviousTimer.File, PreviousTimer.Line);

					if (++NumTimerWarnings < NumMaxWarnings)
					{
						const FMetadataSpec* PreviousMetadataSpec = TimingProfilerProvider->GetMetadataSpec(PreviousTimer.MetadataSpecId);
						check(PreviousMetadataSpec);
						UE_LOG(LogTraceServices, Warning, TEXT("[CpuProfiler] MetadataSpec -- de-duplicated timer for SpecId %u -- old: %u (%s) metadata=\"%s\" (%d fields) --> new: %u (%s) metadata=\"%s\" (%d fields) !!!"),
							SpecId,
							PreviousTimer.Id, PreviousTimer.Name, PreviousMetadataSpec->Format, PreviousMetadataSpec->FieldNames.Num(),
							TimerId, *Name, Spec.Format, Spec.FieldNames.Num());
					}
				}
			}

			AnaContext.SetMetadataSpec(TimerId, MetadataSpecId);
		}
		*/
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	/*
	uint32 CPUScopeAnalyzer::GetOrAddTimer(uint32 SpecId)
	{
		if (const uint32* FoundTimerIdBySpecId = SpecIdToTimerIdMap.Find(SpecId))
		{
			return *FoundTimerIdBySpecId;
		}

		// Add a timer with an "unknown" name.
		// The "unknown" timers are not merged by name, because the actual name
		// might be updated when an EventSpec event is received (for this SpecId).
		return AddCpuTimer(SpecId, *FString::Printf(TEXT("<unknown %u>"), SpecId));
	}
	*/

	////////////////////////////////////////////////////////////////////////////////////////////////////

	void CPUScopeAnalyzer::AddCpuTimer(uint32 SpecId, const TCHAR* TimerName, const TCHAR* File, uint32 Line)
	{
		// Add a new CPU timer.
		FStringView TimerNameView(TimerName);
		FStringView FileNameView(File);
		Parser.OnCPUEventDiscovered(SpecId, TimerNameView.GetData(), TimerNameView.Len(), FileNameView.GetData(), FileNameView.Len(), Line);
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	/*
	uint32 CPUScopeAnalyzer::DefineMergedTimer(uint32 SpecId, const TCHAR* StoredTimerName, const TCHAR* File, uint32 Line)
	{
		// Expected: StoredTimerName is already a pointer in a string store.

		// The CPU scoped events (timers) can be merged by name.
		// If there are multiple timers defined in code with same name,
		// those will appear in Insights as a single timer.

		uint32 TimerId;

		// Check if a timer with same name was already defined.
		FTimerInfo* FoundTimerIdByName = ScopeNameToTimerIdMap.Find((uint64)StoredTimerName);
		if (FoundTimerIdByName)
		{
			// Yes, a timer with same name was already defined.
			++(FoundTimerIdByName->Count);

			// Check if SpecId is already mapped to timer.
			if (const uint32* FoundTimerIdBySpecId = SpecIdToTimerIdMap.Find(SpecId))
			{
				// Yes, SpecId was already mapped to a timer (ex. as an <unknown> timer).
				TimerId = *FoundTimerIdBySpecId;

				// Update name for mapped timer.
				SetTimerName(SpecId, TimerId, StoredTimerName);
				//Parser.SetTimerLocation(TimerId, File, Line);

				// In this case, we do not remap the SpecId to the previously defined timer with same name.
				// This is because the two timers are already used in timelines.
				// So we will continue to use separate timers, even if those have same name.
			}
			else
			{
				// Use the previously defined timer with same name.
				TimerId = FoundTimerIdByName->Id;

				// Map this SpecId to the previously defined timer with same name.
				SpecIdToTimerIdMap.Add(SpecId, TimerId);
			}

			return TimerId;
		}
		else // No, this is the first timer with this name.
		{
			// Create a new timer.
			TimerId = DefineUniqueTimer(SpecId, StoredTimerName, File, Line);

			// Map the name to the timer.
			ScopeNameToTimerIdMap.Add((uint64)StoredTimerName, { TimerId, 1 });
		}

		return TimerId;
	}
	*/

	////////////////////////////////////////////////////////////////////////////////////////////////////

	/*
	uint32 CPUScopeAnalyzer::DefineUniqueTimer(uint32 SpecId, const TCHAR* TimerName, const TCHAR* File, uint32 Line)
	{
		uint32 TimerId;

		// Check if SpecId is already mapped to timer.
		if (const uint32* FoundTimerIdBySpecId = SpecIdToTimerIdMap.Find(SpecId))
		{
			// Yes, SpecId was already mapped to a timer (ex. as an <unknown> timer).
			TimerId = *FoundTimerIdBySpecId;

			// Update name for the mapped timer.
			SetTimerName(SpecId, TimerId, TimerName);
			//AnaContext.SetTimerLocation(TimerId, File, Line);
		}
		else
		{
			// Define a new CPU timer.
			TimerId = AddCpuTimer(SpecId, TimerName, File, Line);
		}

		return TimerId;
	}
	*/

	////////////////////////////////////////////////////////////////////////////////////////////////////

	const TCHAR* CPUScopeAnalyzer::GetTimerName(uint32 TimerId) const
	{
		/*
		const TCHAR* TimerName = nullptr;
		const ITimingProfilerProvider* TimingProfilerProvider = AnaContext.GetReadProvider();
		if (TimingProfilerProvider)
		{
			TimingProfilerProvider->ReadTimers(
				[TimerId, &TimerName]
				(const ITimingProfilerTimerReader& TimerReader)
				{
					const FTimingProfilerTimer* Timer = TimerReader.GetTimer(TimerId);
					if (Timer)
					{
						TimerName = Timer->Name;
					}
				});
		}
		return TimerName;
		*/
		return nullptr;
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////

	/*
	void CPUScopeAnalyzer::SetTimerName(uint32 SpecId, uint32 TimerId, const TCHAR* TimerName)
	{
		//AnaContext.SetTimerName(TimerId, TimerName);
	}
	*/

	////////////////////////////////////////////////////////////////////////////////////////////////////

	CPUScopeAnalyzer::FThreadState& CPUScopeAnalyzer::GetOrAddThreadState(uint32 ThreadId, ANSICHAR const* ThreadName, uint32 ThreadSystemId)
	{
		FThreadState* ThreadState = ThreadStatesMap.FindRef(ThreadId);
		if (!ThreadState)
		{
			ThreadState = new FThreadState();
			ThreadState->ThreadId = ThreadId;
			ThreadState->Timeline = Parser.GetThreadTimeLine(ThreadId);
			if (ThreadState->Timeline == nullptr)
			{
				FAnsiStringView StringView{ ThreadName };
				Parser.OnThreadDiscovered(ThreadId, ThreadSystemId, StringView.GetData(), StringView.Len());
				ThreadState->Timeline = Parser.GetThreadTimeLine(ThreadId);
			}
			ThreadStatesMap.Add(ThreadId, ThreadState);

			// Just in case the rest of Insight's reporting/analysis doesn't know about
			// this thread, we'll explicitly add it. For fault tolerance.
			//Parser.OnThre(ThreadId, ThreadName, TPri_Normal);
		}
		return *ThreadState;
	}

	void CPUScopeAnalyzer::OnThreadInfo(const FThreadInfo& ThreadInfo)
	{
		FAnsiStringView ThreadName{ ThreadInfo.GetName()};
		Parser.OnThreadDiscovered(ThreadInfo.GetId(), ThreadInfo.GetSystemId(), ThreadName.GetData(), ThreadName.Len());
	}
}


//export import UEBabyPramInsightInterface;