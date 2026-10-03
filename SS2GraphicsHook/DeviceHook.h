#pragma once

#include <d3d11.h>
#include <cstdint>

void HookD3D11Device(ID3D11Device* device);

extern ID3D11Texture2D* g_candidateTexture;

bool DumpCandidateTexture(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    uint64_t frame
);