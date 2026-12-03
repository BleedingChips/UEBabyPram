// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

namespace UE {
	namespace Trace {
		struct FEnginContextWrapper
		{
			virtual void SetAsyncThread(void(*AsyncThread)(void*), void* Object) = 0;
		};
	}
}
