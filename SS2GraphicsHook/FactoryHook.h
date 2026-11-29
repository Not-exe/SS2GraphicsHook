#pragma once

#include <Windows.h>
#include <Unknwn.h>

void HookFactory(IUnknown* factory);
void FactorySuspendHooks();
void FactoryResumeHooks(IUnknown* newFactory = nullptr);