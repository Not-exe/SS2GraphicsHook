// ID3D11Device hooks. Resource, view and shader creation are timed for the
// hitch log ([Logging] HitchLog=1): the game creating resources while it
// streams in a new area is one of the things a stutter line can point at.
#include "DeviceHook.h"
#include "ContextHook.h"

#include <Windows.h>

namespace
{
using CreateTexture2D_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateBuffer_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using CreateShaderResourceView_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*,
    ID3D11ShaderResourceView**);
using CreateInputLayout_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T,
    ID3D11InputLayout**);
using CreateVertexShader_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
using CreatePixelShader_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using CreateComputeShader_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,
    const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);

CreateBuffer_t g_originalCreateBuffer = nullptr;
CreateTexture2D_t g_originalCreateTexture2D = nullptr;
CreateShaderResourceView_t g_originalCreateShaderResourceView = nullptr;
CreateInputLayout_t g_originalCreateInputLayout = nullptr;
CreateVertexShader_t g_originalCreateVertexShader = nullptr;
CreatePixelShader_t g_originalCreatePixelShader = nullptr;
CreateComputeShader_t g_originalCreateComputeShader = nullptr;

HRESULT STDMETHODCALLTYPE HookCreateBuffer(ID3D11Device* device,
    const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* data,
    ID3D11Buffer** buffer)
{
    const long long start = ContextHookHitchBegin();
    const HRESULT hr = g_originalCreateBuffer(device, desc, data, buffer);
    ContextHookHitchEnd(ContextHookHitchCreateOther, start);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateShaderResourceView(ID3D11Device* device,
    ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc,
    ID3D11ShaderResourceView** view)
{
    const long long start = ContextHookHitchBegin();
    const HRESULT hr = g_originalCreateShaderResourceView(device, resource,
        desc, view);
    ContextHookHitchEnd(ContextHookHitchCreateOther, start);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateInputLayout(ID3D11Device* device,
    const D3D11_INPUT_ELEMENT_DESC* elements, UINT count, const void* code,
    SIZE_T length, ID3D11InputLayout** layout)
{
    const long long start = ContextHookHitchBegin();
    const HRESULT hr = g_originalCreateInputLayout(device, elements, count,
        code, length, layout);
    ContextHookHitchEnd(ContextHookHitchCreateOther, start);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateTexture2D(ID3D11Device* device,
    const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* data,
    ID3D11Texture2D** texture)
{
    const long long start = ContextHookHitchBegin();
    const HRESULT hr = g_originalCreateTexture2D(device, desc, data, texture);
    ContextHookHitchEnd(ContextHookHitchCreateTexture, start);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateVertexShader(ID3D11Device* device,
    const void* code, SIZE_T length, ID3D11ClassLinkage* linkage,
    ID3D11VertexShader** out)
{
    const long long start = ContextHookHitchBegin();
    const HRESULT hr = g_originalCreateVertexShader(device, code, length,
        linkage, out);
    ContextHookHitchEnd(ContextHookHitchCreateShader, start);
    if (SUCCEEDED(hr)) ContextHookOnShaderCreated(code, length, false);
    if (SUCCEEDED(hr) && out && *out)
        ContextHookOnVertexShaderCreated(*out, code, length);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreatePixelShader(ID3D11Device* device,
    const void* code, SIZE_T length, ID3D11ClassLinkage* linkage,
    ID3D11PixelShader** out)
{
    const long long start = ContextHookHitchBegin();
    // The level shader is swapped for the rebuild with smoother light maps;
    // should that fail to create, the game's own is created as usual.
    ID3DBlob* replacement = nullptr;
    HRESULT hr = E_FAIL;
    if (ContextHookReplacePixelShader(device, code, length, &replacement) && replacement)
        hr = g_originalCreatePixelShader(device, replacement->GetBufferPointer(),
            replacement->GetBufferSize(), linkage, out);
    if (replacement) replacement->Release();
    if (FAILED(hr))
        hr = g_originalCreatePixelShader(device, code, length, linkage, out);
    ContextHookHitchEnd(ContextHookHitchCreateShader, start);
    if (SUCCEEDED(hr)) ContextHookOnShaderCreated(code, length, true);
    if (SUCCEEDED(hr) && out && *out)
        ContextHookOnPixelShaderCreated(*out, code, length);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateComputeShader(ID3D11Device* device,
    const void* code, SIZE_T length, ID3D11ClassLinkage* linkage,
    ID3D11ComputeShader** out)
{
    const long long start = ContextHookHitchBegin();
    const HRESULT hr = g_originalCreateComputeShader(device, code, length,
        linkage, out);
    ContextHookHitchEnd(ContextHookHitchCreateShader, start);
    return hr;
}

// Replaces one vtable entry, remembering the original the first time.
template<class Fn>
void Patch(void** vtable, size_t index, void* hook, Fn& original)
{
    void** target = &vtable[index];
    if (*target == hook) return;
    if (!original) original = reinterpret_cast<Fn>(*target);
    DWORD previous = 0;
    if (!VirtualProtect(target, sizeof(void*), PAGE_EXECUTE_READWRITE, &previous))
        return;
    InterlockedExchangePointer(target, hook);
    DWORD ignored = 0;
    VirtualProtect(target, sizeof(void*), previous, &ignored);
}
} // namespace

void HookD3D11Device(ID3D11Device* device)
{
    if (!device) return;
    void** vtable = *reinterpret_cast<void***>(device);
    // ID3D11Device: 3 CreateBuffer, 5 CreateTexture2D,
    // 7 CreateShaderResourceView, 11 CreateInputLayout, 12 CreateVertexShader,
    // 15 CreatePixelShader, 18 CreateComputeShader.
    Patch(vtable, 3, reinterpret_cast<void*>(&HookCreateBuffer),
        g_originalCreateBuffer);
    Patch(vtable, 7, reinterpret_cast<void*>(&HookCreateShaderResourceView),
        g_originalCreateShaderResourceView);
    Patch(vtable, 11, reinterpret_cast<void*>(&HookCreateInputLayout),
        g_originalCreateInputLayout);
    Patch(vtable, 5, reinterpret_cast<void*>(&HookCreateTexture2D),
        g_originalCreateTexture2D);
    Patch(vtable, 12, reinterpret_cast<void*>(&HookCreateVertexShader),
        g_originalCreateVertexShader);
    Patch(vtable, 15, reinterpret_cast<void*>(&HookCreatePixelShader),
        g_originalCreatePixelShader);
    Patch(vtable, 18, reinterpret_cast<void*>(&HookCreateComputeShader),
        g_originalCreateComputeShader);
}
