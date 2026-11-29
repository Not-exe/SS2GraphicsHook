#pragma once
#include <d3d11.h>
#include <cstdint>
namespace ss2nr {
// Failure preserves the upscaler output. F11 changes reload on the next world frame.
bool Process(ID3D11DeviceContext*, ID3D11Texture2D* color,
    ID3D11ShaderResourceView* colorSRV,
    ID3D11ShaderResourceView* depth, ID3D11ShaderResourceView* motion,
    uint64_t frame, bool reset);
// Borrowed presentation views; null when NR did not produce this frame.
ID3D11Texture2D* GetOutputTexture();
ID3D11ShaderResourceView* GetOutputSRV();
ID3D11UnorderedAccessView* GetOutputUAV();
// Defer reading the INI until the next world frame; keep GPU resources resident.
void ReloadConfig();
void Shutdown();
}


