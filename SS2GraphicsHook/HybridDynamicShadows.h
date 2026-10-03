#pragma once

// Header-only DX11 dynamic-caster shadow map. The hook supplies posed mesh
// buffers; only their depth is rendered from a stable world-space direction.
// The receiver/composite pass reads the existing camera depth and color.
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

class HybridDynamicShadows
{
public:
    using ExecuteCommandListFn = void (STDMETHODCALLTYPE*)(
        ID3D11DeviceContext*, ID3D11CommandList*, BOOL);

    ~HybridDynamicShadows() { Reset(); }

    // Vertex slot 0 must contain already-posed float3 POSITION at byte 0.
    // world is a row-vector, row-major world transform. Submit once per draw
    // per frame, after skinning has produced the posed vertex buffer.
    bool Submit(uint64_t frame, ID3D11Buffer* vertices, UINT stride,
        UINT vertexOffset, ID3D11Buffer* indices, DXGI_FORMAT indexFormat,
        UINT indexCount, UINT startIndex, INT baseVertex,
        const float world[16])
    {
        if (!vertices || !indices || !world || stride < 12 || !indexCount ||
            (indexFormat != DXGI_FORMAT_R16_UINT &&
             indexFormat != DXGI_FORMAT_R32_UINT)) return false;
        ID3D11Device* device = nullptr;
        vertices->GetDevice(&device);
        if (!device) return false;
        if (device_ && device_ != device) Reset();
        if (!device_) { device_ = device; device = nullptr; }
        if (device) device->Release();
        if (casterFrame_ != frame) { ClearCasters(); casterFrame_ = frame; }
        if (casters_.size() >= 64) return false;
        Caster c{};
        c.vertices = vertices; vertices->AddRef();
        c.indices = indices; indices->AddRef();
        c.stride = stride; c.vertexOffset = vertexOffset;
        c.indexFormat = indexFormat; c.indexCount = indexCount;
        c.startIndex = startIndex; c.baseVertex = baseVertex;
        std::memcpy(c.world, world, sizeof(c.world));
        casters_.push_back(c);
        return true;
    }

    bool HasCasters(uint64_t frame) const
    { return casterFrame_ == frame && !casters_.empty(); }
    void AdvanceFrame(uint64_t frame)
    {
        if (casterFrame_ != frame)
        { ClearCasters(); casterFrame_ = frame; }
    }
    const std::string& LastError() const { return error_; }
    ID3D11Texture2D* Output() const { return output_; }

    bool Render(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color, ID3D11ShaderResourceView* colorSRV,
        ID3D11ShaderResourceView* worldDepth,
        ID3D11ShaderResourceView* weaponDepth,
        const float view[16], const float projection[16],
        const float camera[3], const float direction[3],
        float jitterX, float jitterY, float strength,
        ExecuteCommandListFn executeOriginal)
    {
        if (!HasCasters(frame) || !immediate || !color || !colorSRV ||
            !worldDepth || !view || !projection || !camera || !direction)
            return false;
        ID3D11Device* device = nullptr;
        immediate->GetDevice(&device);
        if (!device) return false;
        if (device_ && device_ != device)
        { device->Release(); error_ = "Caster/device mismatch"; return false; }
        if (!device_) { device_ = device; device = nullptr; }
        if (device) device->Release();
        D3D11_TEXTURE2D_DESC desc{}; color->GetDesc(&desc);
        if (desc.SampleDesc.Count != 1 || !EnsureGPU(desc)) return false;

        using namespace DirectX;
        const XMMATRIX V = XMLoadFloat4x4(
            reinterpret_cast<const XMFLOAT4X4*>(view));
        const XMMATRIX P = XMLoadFloat4x4(
            reinterpret_cast<const XMFLOAT4X4*>(projection));
        XMFLOAT4X4 inverse{};
        XMVECTOR det{};
        XMStoreFloat4x4(&inverse, XMMatrixInverse(&det, XMMatrixMultiply(V, P)));
        XMVECTOR dir = XMVector3Normalize(XMVectorSet(
            direction[0], direction[1], direction[2], 0));
        XMVECTOR center = XMVectorSet(camera[0], camera[1], camera[2], 1);
        XMVECTOR up = XMVectorSet(0, 1, 0, 0);
        if (std::abs(XMVectorGetX(XMVector3Dot(dir, up))) > 0.96f)
            up = XMVectorSet(0, 0, 1, 0);
        const XMMATRIX lightV = XMMatrixLookAtLH(
            XMVectorSubtract(center, XMVectorScale(dir, 24.0f)), center, up);
        const XMMATRIX lightP = XMMatrixOrthographicLH(40.0f, 40.0f, 0.1f, 60.0f);
        XMFLOAT4X4 light{};
        XMStoreFloat4x4(&light, XMMatrixMultiply(lightV, lightP));
        // Quantize projected translation to one shadow texel during pans.
        light._41 = std::round(light._41 * 512.0f) / 512.0f;
        light._42 = std::round(light._42 * 512.0f) / 512.0f;

        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
        dc->ClearDepthStencilView(shadowDSV_, D3D11_CLEAR_DEPTH, 1.0f, 0);
        D3D11_VIEWPORT shadowVP{};
        shadowVP.Width = shadowVP.Height = 1024.0f;
        shadowVP.MaxDepth = 1.0f;
        dc->RSSetViewports(1, &shadowVP);
        dc->RSSetState(raster_);
        dc->OMSetDepthStencilState(depthWrite_, 0);
        dc->OMSetRenderTargets(0, nullptr, shadowDSV_);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->IASetInputLayout(layout_);
        dc->VSSetShader(casterVS_, nullptr, 0);
        dc->PSSetShader(casterPS_, nullptr, 0);
        dc->VSSetConstantBuffers(0, 1, &casterCB_);
        for (const Caster& c : casters_)
        {
            CasterConstants cb{};
            std::memcpy(cb.world, c.world, sizeof(cb.world));
            std::memcpy(cb.lightVP, &light, sizeof(cb.lightVP));
            if (!WriteCB(dc, casterCB_, &cb, sizeof(cb)))
            { dc->ClearState(); return false; }
            dc->IASetVertexBuffers(0, 1, &c.vertices,
                &c.stride, &c.vertexOffset);
            dc->IASetIndexBuffer(c.indices, c.indexFormat, 0);
            dc->DrawIndexed(c.indexCount, c.startIndex, c.baseVertex);
        }
        dc->OMSetRenderTargets(0, nullptr, nullptr);
        dc->ClearState();

        CompositeConstants cb{};
        std::memcpy(cb.inverseViewProjection, &inverse,
            sizeof(cb.inverseViewProjection));
        std::memcpy(cb.lightVP, &light, sizeof(cb.lightVP));
        cb.width = static_cast<float>(desc.Width);
        cb.height = static_cast<float>(desc.Height);
        cb.jitterX = jitterX; cb.jitterY = jitterY;
        cb.strength = (std::max)(0.0f, (std::min)(strength, 1.0f));
        cb.hasWeapon = weaponDepth ? 1.0f : 0.0f;
        if (!WriteCB(dc, compositeCB_, &cb, sizeof(cb)))
        { dc->ClearState(); return false; }
        D3D11_VIEWPORT vp{};
        vp.Width = cb.width; vp.Height = cb.height; vp.MaxDepth = 1.0f;
        dc->RSSetViewports(1, &vp);
        dc->RSSetState(raster_);
        dc->OMSetDepthStencilState(depthOff_, 0);
        dc->OMSetRenderTargets(1, &outputRTV_, nullptr);
        dc->IASetInputLayout(nullptr);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->VSSetShader(fullVS_, nullptr, 0);
        dc->PSSetShader(compositePS_, nullptr, 0);
        dc->PSSetConstantBuffers(0, 1, &compositeCB_);
        ID3D11ShaderResourceView* inputs[4] =
            {colorSRV, worldDepth, weaponDepth, shadowSRV_};
        dc->PSSetShaderResources(0, 4, inputs);
        dc->PSSetSamplers(0, 1, &comparison_);
        dc->Draw(3, 0);
        ID3D11ShaderResourceView* empty[4]{};
        dc->PSSetShaderResources(0, 4, empty);
        dc->OMSetRenderTargets(0, nullptr, nullptr);
        ID3D11CommandList* list = nullptr;
        const HRESULT hr = dc->FinishCommandList(FALSE, &list);
        if (FAILED(hr) || !list)
        { error_ = "FinishCommandList failed"; return false; }
        if (executeOriginal) executeOriginal(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        return true;
    }

    void Reset()
    {
        ClearCasters(); casterFrame_ = UINT64_MAX;
        ReleaseGPU();
        if (device_) { device_->Release(); device_ = nullptr; }
    }

private:
    struct Caster
    {
        ID3D11Buffer* vertices = nullptr;
        ID3D11Buffer* indices = nullptr;
        UINT stride = 0, vertexOffset = 0, indexCount = 0, startIndex = 0;
        INT baseVertex = 0;
        DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
        float world[16]{};
    };
    struct alignas(16) CasterConstants
    { float world[16]; float lightVP[16]; };
    struct alignas(16) CompositeConstants
    {
        float inverseViewProjection[16];
        float lightVP[16];
        float width, height, jitterX, jitterY;
        float strength, hasWeapon, padding[2];
    };
    static_assert(sizeof(CasterConstants) == 128, "Caster CB size");
    static_assert(sizeof(CompositeConstants) == 160, "Composite CB size");

    void ClearCasters()
    {
        for (Caster& c : casters_)
        { c.vertices->Release(); c.indices->Release(); }
        casters_.clear();
    }
    template<class T> static void Drop(T*& p)
    { if (p) { p->Release(); p = nullptr; } }
    void ReleaseGPU()
    {
        Drop(outputRTV_); Drop(output_); Drop(shadowSRV_);
        Drop(shadowDSV_); Drop(shadowDepth_);
        Drop(comparison_); Drop(raster_); Drop(depthWrite_); Drop(depthOff_);
        Drop(layout_); Drop(casterVS_); Drop(casterPS_);
        Drop(fullVS_); Drop(compositePS_); Drop(casterCB_);
        Drop(compositeCB_); Drop(deferred_);
        width_ = height_ = 0;
    }
    static bool WriteCB(ID3D11DeviceContext* dc, ID3D11Buffer* cb,
        const void* source, size_t bytes)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dc->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData) return false;
        std::memcpy(mapped.pData, source, bytes);
        dc->Unmap(cb, 0);
        return true;
    }
    bool Compile(const char* source, const char* entry, const char* target,
        ID3DBlob** blob)
    {
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!compiler) { error_ = "d3dcompiler_47.dll missing"; return false; }
        using Fn = HRESULT (WINAPI*)(LPCVOID, SIZE_T, LPCSTR,
            const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR,
            UINT, UINT, ID3DBlob**, ID3DBlob**);
        Fn fn = reinterpret_cast<Fn>(GetProcAddress(compiler, "D3DCompile"));
        ID3DBlob* errors = nullptr;
        HRESULT hr = fn ? fn(source, std::strlen(source), "HybridShadows",
            nullptr, nullptr, entry, target,
            D3DCOMPILE_ENABLE_STRICTNESS, 0, blob, &errors) : E_FAIL;
        if (FAILED(hr))
            error_ = errors ? std::string(static_cast<const char*>(
                errors->GetBufferPointer()), errors->GetBufferSize())
                : "D3DCompile failed";
        Drop(errors); FreeLibrary(compiler);
        return SUCCEEDED(hr) && *blob;
    }
    bool EnsureGPU(const D3D11_TEXTURE2D_DESC& source)
    {
        if (output_ && width_ == source.Width && height_ == source.Height &&
            format_ == source.Format) return true;
        // Retain shaders and deferred context on resize; only targets change.
        Drop(outputRTV_); Drop(output_);
        if (!deferred_)
        {
            if (FAILED(device_->CreateDeferredContext(0, &deferred_)))
            { error_ = "CreateDeferredContext failed"; return false; }
        }
        if (!casterVS_ && !CreatePipeline())
        { ReleaseGPU(); return false; }
        D3D11_TEXTURE2D_DESC out{};
        out.Width = source.Width; out.Height = source.Height;
        out.MipLevels = out.ArraySize = 1;
        out.Format = source.Format; out.SampleDesc.Count = 1;
        out.Usage = D3D11_USAGE_DEFAULT;
        out.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device_->CreateTexture2D(&out, nullptr, &output_)) ||
            FAILED(device_->CreateRenderTargetView(output_, nullptr,
                &outputRTV_)))
        { error_ = "Output target creation failed";
          Drop(outputRTV_); Drop(output_); return false; }
        width_ = source.Width; height_ = source.Height; format_ = source.Format;
        return true;
    }
    bool CreatePipeline();

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    std::vector<Caster> casters_;
    uint64_t casterFrame_ = UINT64_MAX;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    std::string error_;
    ID3D11Texture2D *shadowDepth_ = nullptr, *output_ = nullptr;
    ID3D11DepthStencilView* shadowDSV_ = nullptr;
    ID3D11ShaderResourceView* shadowSRV_ = nullptr;
    ID3D11RenderTargetView* outputRTV_ = nullptr;
    ID3D11VertexShader *casterVS_ = nullptr, *fullVS_ = nullptr;
    ID3D11PixelShader *casterPS_ = nullptr, *compositePS_ = nullptr;
    ID3D11InputLayout* layout_ = nullptr;
    ID3D11Buffer *casterCB_ = nullptr, *compositeCB_ = nullptr;
    ID3D11DepthStencilState *depthWrite_ = nullptr, *depthOff_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11SamplerState* comparison_ = nullptr;
};

inline bool HybridDynamicShadows::CreatePipeline()
{
    static const char* casterSource = R"HLSL(
cbuffer CasterCB : register(b0)
{
    row_major float4x4 World;
    row_major float4x4 LightVP;
};
struct In { float3 position : POSITION; };
float4 VS(In input) : SV_Position
{
    return mul(mul(float4(input.position, 1.0), World), LightVP);
}
float4 PS() : SV_Target { return 0.0; }
)HLSL";
    static const char* compositeSource = R"HLSL(
Texture2D<float4> Color : register(t0);
Texture2D<float> CameraDepth : register(t1);
Texture2D<float> WeaponDepth : register(t2);
Texture2D<float> ShadowDepth : register(t3);
SamplerComparisonState CompareShadow : register(s0);
cbuffer CompositeCB : register(b0)
{
    row_major float4x4 InverseViewProjection;
    row_major float4x4 LightVP;
    float2 Size;
    float2 Jitter;
    float Strength;
    float HasWeapon;
    float2 Padding;
};
float4 VS(uint vertexID : SV_VertexID) : SV_Position
{
    float2 p = float2(vertexID == 2 ? 3.0 : -1.0,
                      vertexID == 1 ? 3.0 : -1.0);
    return float4(p, 0.0, 1.0);
}
float4 PS(float4 position : SV_Position) : SV_Target
{
    int2 pixel = int2(position.xy);
    float4 color = Color.Load(int3(pixel, 0));
    if (HasWeapon > 0.5 && WeaponDepth.Load(int3(pixel, 0)) < 0.999999)
        return color;
    float z = CameraDepth.Load(int3(pixel, 0));
    if (z <= 0.000001 || z >= 0.999999) return color;
    float2 raster = float2(pixel) + 0.5 - Jitter;
    float2 ndc = float2(raster.x / Size.x * 2.0 - 1.0,
        1.0 - raster.y / Size.y * 2.0);
    float4 world = mul(float4(ndc, z, 1.0), InverseViewProjection);
    if (abs(world.w) < 0.000001) return color;
    world /= world.w;
    float4 light = mul(world, LightVP);
    if (light.w <= 0.0) return color;
    float3 lightNdc = light.xyz / light.w;
    float2 uv = float2(lightNdc.x * 0.5 + 0.5,
        0.5 - lightNdc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) ||
        lightNdc.z <= 0.0 || lightNdc.z >= 1.0) return color;
    float visibility = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            visibility += ShadowDepth.SampleCmpLevelZero(CompareShadow,
                uv + float2(x, y) / 1024.0, lightNdc.z - 0.0015);
    visibility /= 9.0;
    // The room already has baked illumination. Avoid multiplying very dark
    // baked regions a second time; retain the game's color and AO details.
    float lit = saturate((dot(color.rgb,
        float3(0.2126, 0.7152, 0.0722)) - 0.08) * 2.0);
    float shade = 1.0 - (1.0 - visibility) * Strength * lit;
    return float4(color.rgb * shade, color.a);
}
)HLSL";

    ID3DBlob *casterCode = nullptr, *fullCode = nullptr, *pixelCode = nullptr;
    ID3DBlob* casterPixelCode = nullptr;
    bool ok = Compile(casterSource, "VS", "vs_5_0", &casterCode) &&
        Compile(casterSource, "PS", "ps_5_0", &casterPixelCode) &&
        Compile(compositeSource, "VS", "vs_5_0", &fullCode) &&
        Compile(compositeSource, "PS", "ps_5_0", &pixelCode);
    HRESULT hr = ok ? S_OK : E_FAIL;
    if (ok) hr = device_->CreateVertexShader(casterCode->GetBufferPointer(),
        casterCode->GetBufferSize(), nullptr, &casterVS_);
    if (SUCCEEDED(hr)) hr = device_->CreatePixelShader(
        casterPixelCode->GetBufferPointer(), casterPixelCode->GetBufferSize(),
        nullptr, &casterPS_);
    if (SUCCEEDED(hr)) hr = device_->CreateVertexShader(
        fullCode->GetBufferPointer(), fullCode->GetBufferSize(),
        nullptr, &fullVS_);
    if (SUCCEEDED(hr)) hr = device_->CreatePixelShader(
        pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(),
        nullptr, &compositePS_);
    D3D11_INPUT_ELEMENT_DESC input[] =
    { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,
        0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    if (SUCCEEDED(hr)) hr = device_->CreateInputLayout(input, 1,
        casterCode->GetBufferPointer(), casterCode->GetBufferSize(), &layout_);
    Drop(casterCode); Drop(casterPixelCode); Drop(fullCode); Drop(pixelCode);

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(CasterConstants);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (SUCCEEDED(hr)) hr = device_->CreateBuffer(&cbd, nullptr, &casterCB_);
    cbd.ByteWidth = sizeof(CompositeConstants);
    if (SUCCEEDED(hr)) hr = device_->CreateBuffer(&cbd, nullptr, &compositeCB_);

    D3D11_TEXTURE2D_DESC depth{};
    depth.Width = depth.Height = 1024;
    depth.MipLevels = depth.ArraySize = 1;
    depth.Format = DXGI_FORMAT_R32_TYPELESS;
    depth.SampleDesc.Count = 1;
    depth.Usage = D3D11_USAGE_DEFAULT;
    depth.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(&depth, nullptr,
        &shadowDepth_);
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    if (SUCCEEDED(hr)) hr = device_->CreateDepthStencilView(shadowDepth_,
        &dsv, &shadowDSV_);
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(shadowDepth_,
        &srv, &shadowSRV_);

    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    if (SUCCEEDED(hr)) hr = device_->CreateRasterizerState(&rs, &raster_);
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    if (SUCCEEDED(hr)) hr = device_->CreateDepthStencilState(&ds, &depthWrite_);
    ds.DepthEnable = FALSE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (SUCCEEDED(hr)) hr = device_->CreateDepthStencilState(&ds, &depthOff_);
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW =
        D3D11_TEXTURE_ADDRESS_BORDER;
    sampler.BorderColor[0] = sampler.BorderColor[1] =
        sampler.BorderColor[2] = sampler.BorderColor[3] = 1.0f;
    sampler.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    if (SUCCEEDED(hr)) hr = device_->CreateSamplerState(&sampler, &comparison_);
    if (FAILED(hr))
    { error_ = "Hybrid pipeline resource creation failed"; return false; }
    return true;
}
