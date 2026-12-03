// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "TransportContextWrapper.h"
#include "TidPacketTransport.h"


namespace UE {
namespace Trace {

	////////////////////////////////////////////////////////////////////////////////
	class FTidPacketTransportContextWrapper
		: public FTidPacketTransport
	{
	public:
		FTidPacketTransportContextWrapper(FEnginContextWrapper& Wrapper) {}
		virtual ~FTidPacketTransportContextWrapper();
	};

	class FTidPacketTransportSyncContextWrapper
		: public FTidPacketTransportContextWrapper
	{
	public:
		FTidPacketTransportSyncContextWrapper(FEnginContextWrapper& Wrapper) : FTidPacketTransportContextWrapper(Wrapper){ Synced = 0; }
		virtual ~FTidPacketTransportSyncContextWrapper();
	};
}
}