// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

namespace UE {
	namespace Trace {

		using FEngineContextWrapperAsyncFunctionT = bool(*)(void*);

		struct FEnginContextWrapper
		{
			virtual void SetAsyncThread(FEngineContextWrapperAsyncFunctionT Function, void* Object) = 0;
		};
	}
}
