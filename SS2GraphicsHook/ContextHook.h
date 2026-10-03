#pragma once

#include <d3d11.h>
#include <cstdint>

void HookDeviceContext(ID3D11DeviceContext* context);
void ContextHookSetFrame(uint64_t frame);

