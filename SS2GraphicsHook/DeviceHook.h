#pragma once

#include <d3d11.h>

// Hooks texture and shader creation on the game's device (timed for the
// hitch log).
void HookD3D11Device(ID3D11Device* device);
