#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "SS2FSR2Backend.h"
#include "SS2FSR2Math.h"
#include "third_party/FSR2/src/ffx-fsr2-api/ffx_fsr2.h"
#include "third_party/FSR2/src/ffx-fsr2-api/dx11/ffx_fsr2_dx11.h"
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")

// FSR 3.1 upscaler ported to D3D11 (namespace ss2fsr3); FSR 2.2 below is
// the fallback while its shaders compile and if it cannot run.
#include "SS2FSR3Upscaler.inl"

namespace ss2fsr2
{
namespace
{
    template<class T> void Release(T*& p) { if (p) { p->Release(); p = nullptr; } }
    using Clock = std::chrono::steady_clock;
    struct State
    {
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* recording = nullptr;
        ID3D11ComputeShader* fallbackCS = nullptr;
        ID3D11SamplerState* sampler = nullptr;
        FfxFsr2Context context{};
        std::vector<uint64_t> scratch; // Backend requires at least uint64 alignment.
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0, flags = 0;
        Settings settings{};
        bool contextOwned = false, ready = false, faulted = false, temporal = false;
        bool havePreviousCamera = false;
        float previousPosition[3]{}, previousView[16]{}, previousProjection[16]{};
        Clock::time_point lastTime{};
        std::string error;
        // FSR 3.1: available (resources made), used at least once, and
        // which version produced the last temporal frame.
        bool fsr3 = false, fsr3Used = false;
        int active = 2;
        Clock::time_point fsr3Since{};
    } g;

    void Log(const std::string& text)
    {
        if (g.settings.log) g.settings.log(text.c_str());
    }

    void FlushFsr3Log()
    {
        for (const auto& line : ss2fsr3::TakeLog()) Log(line);
    }

    void DropFsr3(const std::string& why)
    {
        FlushFsr3Log();
        Log("[FSR3] " + why + "; using FSR 2.2 instead.");
        ss2fsr3::Destroy();
        g.fsr3 = false;
    }

    void DestroyContext()
    {
        if (g.contextOwned) ffxFsr2ContextDestroy(&g.context);
        g.context = {};
        g.contextOwned = g.ready = false;
        g.scratch.clear();
        g.havePreviousCamera = false;
        g.lastTime = {};
    }

    void DiscardRecording()
    {
        if (!g.recording) return;
        ID3D11CommandList* discarded = nullptr;
        g.recording->FinishCommandList(FALSE, &discarded);
        Release(discarded);
        g.recording->ClearState();
    }

    bool Execute(ID3D11DeviceContext* immediate)
    {
        ID3D11CommandList* commands = nullptr;
        const HRESULT hr = g.recording->FinishCommandList(FALSE, &commands);
        if (FAILED(hr) || !commands) { Release(commands); return false; }
        // Isolated deferred context + restore=TRUE preserves every game stage,
        // including bindings temporarily removed by SRV/UAV hazard handling.
        immediate->ExecuteCommandList(commands, TRUE);
        Release(commands);
        return SUCCEEDED(g.device->GetDeviceRemovedReason());
    }

    bool Texture(ID3D11Texture2D* t, uint32_t w, uint32_t h, UINT bind,
        D3D11_TEXTURE2D_DESC& d)
    {
        if (!t) return false;
        t->GetDesc(&d);
        return d.Width == w && d.Height == h && d.SampleDesc.Count == 1 &&
            d.MipLevels == 1 && d.ArraySize == 1 && (d.BindFlags & bind) == bind;
    }

    bool CreateContext(uint32_t flags)
    {
        DestroyContext();
        const size_t bytes = ffxFsr2GetScratchMemorySizeDX11();
        g.scratch.assign((bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
        FfxFsr2ContextDescription desc{};
        desc.device = ffxGetDeviceDX11(g.device);
        desc.maxRenderSize = {g.rw, g.rh};
        desc.displaySize = {g.ow, g.oh};
        desc.flags = flags;
        auto code = ffxFsr2GetInterfaceDX11(&desc.callbacks, g.device,
            g.scratch.data(), g.scratch.size() * sizeof(uint64_t));
        if (code != FFX_OK) { g.error = "FSR2 DX11 interface creation failed"; return false; }
        // Valid interface/size arguments ensure fsr2Create initializes ownership
        // before GPU allocation; destroy partial allocations on failure too.
        g.contextOwned = true;
        code = ffxFsr2ContextCreate(&g.context, &desc);
        if (code != FFX_OK)
        {
            g.error = "FSR2 context creation failed: " + std::to_string(code);
            DestroyContext();
            return false;
        }
        g.flags = flags;
        g.ready = true;
        return true;
    }
}

bool Initialize(ID3D11Device* device, uint32_t rw, uint32_t rh,
    uint32_t ow, uint32_t oh, const Settings& settings)
{
    Shutdown();
    if (!device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
        !rw || !rh || rw > ow || rh > oh) return false;
    g.device = device;
    g.device->AddRef();
    g.rw = rw; g.rh = rh; g.ow = ow; g.oh = oh;
    g.settings = settings;
    if (FAILED(device->CreateDeferredContext(0, &g.recording)))
    { Shutdown(); g.error = "FSR2 deferred context creation failed"; return false; }

    const char source[] =
        "Texture2D<float4> Source:register(t0);"
        "RWTexture2D<float4> Target:register(u0);"
        "SamplerState LinearClamp:register(s0);"
        "[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID){"
        "uint w,h;Target.GetDimensions(w,h);if(id.x>=w||id.y>=h)return;"
        "Target[id.xy]=Source.SampleLevel(LinearClamp,(float2(id.xy)+0.5)/float2(w,h),0);}";
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(source, sizeof(source) - 1, "SS2FSR2Fallback",
        nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    Release(errors);
    if (SUCCEEDED(hr)) hr = device->CreateComputeShader(blob->GetBufferPointer(),
        blob->GetBufferSize(), nullptr, &g.fallbackCS);
    Release(blob);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (SUCCEEDED(hr)) hr = device->CreateSamplerState(&sd, &g.sampler);
    if (FAILED(hr)) { Shutdown(); g.error = "FSR2 spatial fallback setup failed"; return false; }
    if (settings.version >= 3)
    {
        bool created = false;
        try { created = ss2fsr3::Create(device, rw, rh, ow, oh, settings.shaderCacheDirectory); }
        catch (...) { created = false; }
        if (created)
        {
            g.fsr3 = true;
            g.fsr3Since = Clock::now();
            Log("[FSR3] FSR 3.1.6 upscaler (DX11 port) set up; shaders load on the first frame.");
        }
        else DropFsr3(std::string("FSR 3.1 cannot run here: ") + ss2fsr3::Failure());
    }
    return true;
}

void Shutdown()
{
    DiscardRecording();
    DestroyContext();
    ss2fsr3::Destroy();
    g.fsr3 = g.fsr3Used = false;
    g.active = 2;
    Release(g.fallbackCS); Release(g.sampler);
    Release(g.recording); Release(g.device);
    g.faulted = g.temporal = false;
    g.error.clear();
}

bool SpatialFallback(ID3D11DeviceContext* immediate, ID3D11Texture2D* color,
    ID3D11Texture2D* output)
{
    g.temporal = false;
    g.havePreviousCamera = false;
    if (!immediate || !g.recording || !g.fallbackCS) return false;
    D3D11_TEXTURE2D_DESC c{}, o{};
    if (!Texture(color, g.rw, g.rh, D3D11_BIND_SHADER_RESOURCE, c) ||
        !Texture(output, g.ow, g.oh, D3D11_BIND_UNORDERED_ACCESS, o) || color == output) return false;
    DiscardRecording();
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    HRESULT hr = g.device->CreateShaderResourceView(color, nullptr, &srv);
    if (SUCCEEDED(hr)) hr = g.device->CreateUnorderedAccessView(output, nullptr, &uav);
    bool ok = false;
    if (SUCCEEDED(hr))
    {
        g.recording->CSSetShader(g.fallbackCS, nullptr, 0);
        g.recording->CSSetShaderResources(0, 1, &srv);
        g.recording->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        g.recording->CSSetSamplers(0, 1, &g.sampler);
        g.recording->Dispatch((g.ow + 7) / 8, (g.oh + 7) / 8, 1);
        ok = Execute(immediate);
    }
    Release(srv); Release(uav);
    return ok;
}

bool Dispatch(ID3D11DeviceContext* immediate, ID3D11Texture2D* color,
    ID3D11Texture2D* depth, ID3D11Texture2D* motion, ID3D11Texture2D* output,
    const float* projection, const float* position, const float* view,
    float jitterX, float jitterY, bool reset, ID3D11Texture2D* reactive)
{
    g.temporal = false;
    if (!immediate || !g.recording) return false;
    if (g.faulted && !g.fsr3) return SpatialFallback(immediate, color, output);
    bool poseFinite = position && view;
    if (poseFinite)
    {
        for (int i = 0; i < 3; ++i) poseFinite = poseFinite && std::isfinite(position[i]);
        for (int i = 0; i < 16; ++i) poseFinite = poseFinite && std::isfinite(view[i]);
    }
    Camera camera;
    D3D11_TEXTURE2D_DESC c{}, d{}, m{}, o{};
    if (!DecodeCamera(projection, camera) || !poseFinite ||
        !std::isfinite(jitterX) || !std::isfinite(jitterY) ||
        !Texture(color, g.rw, g.rh, D3D11_BIND_SHADER_RESOURCE, c) ||
        !Texture(depth, g.rw, g.rh, D3D11_BIND_SHADER_RESOURCE, d) ||
        !Texture(motion, g.rw, g.rh, D3D11_BIND_SHADER_RESOURCE, m) ||
        !Texture(output, g.ow, g.oh, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, o))
    {
        g.error = "Missing/invalid temporal input or perspective camera";
        return SpatialFallback(immediate, color, output);
    }
    // These are the formats produced by ContextHook. Reject unsupported color
    // encodings instead of silently treating an sRGB or BGRA view as linear RGBA.
    if ((c.Format != DXGI_FORMAT_R8G8B8A8_UNORM && c.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        o.Format != c.Format ||
        (d.Format != DXGI_FORMAT_R32_TYPELESS && d.Format != DXGI_FORMAT_R32_FLOAT) ||
        (m.Format != DXGI_FORMAT_R32G32_FLOAT && m.Format != DXGI_FORMAT_R16G16_FLOAT))
    {
        g.error = "Unsupported FSR2 input texture format";
        return SpatialFallback(immediate, color, output);
    }
    const auto now = Clock::now();
    float milliseconds = g.havePreviousCamera ?
        std::chrono::duration<float, std::milli>(now - g.lastTime).count() : 16.6667f;
    reset = reset || !g.havePreviousCamera || milliseconds > 250.0f;
    if (g.havePreviousCamera)
    {
        float distance2 = 0, forwardDot = 0;
        for (int i = 0; i < 3; ++i)
        {
            const float delta = position[i] - g.previousPosition[i];
            distance2 += delta * delta;
            forwardDot += view[i * 4 + 2] * g.previousView[i * 4 + 2];
        }
        reset = reset || distance2 > 625.0f || forwardDot < 0.5f;
        reset = reset || std::fabs(projection[5] - g.previousProjection[5]) > 0.1f;
    }
    uint32_t flags = g.settings.autoExposure ? FFX_FSR2_ENABLE_AUTO_EXPOSURE : 0;
    if (camera.reversed) flags |= FFX_FSR2_ENABLE_DEPTH_INVERTED;
    if (camera.infinite) flags |= FFX_FSR2_ENABLE_DEPTH_INFINITE;
    if (c.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) flags |= FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE;
    // Motion vectors are previous-minus-current in render pixels, without jitter.
    // Do NOT enable display-resolution vectors or jitter cancellation.
    const auto finishTemporal = [&](int version) {
        std::memcpy(g.previousPosition, position, sizeof(g.previousPosition));
        std::memcpy(g.previousView, view, sizeof(g.previousView));
        std::memcpy(g.previousProjection, projection, sizeof(g.previousProjection));
        g.lastTime = now;
        g.havePreviousCamera = true;
        g.temporal = true;
        g.active = version;
        g.error.clear();
        return true;
    };
    if (g.fsr3)
    {
        ss2fsr3::Frame f;
        f.color = color; f.depth = depth; f.motion = motion; f.output = output;
        f.colorFormat = c.Format; f.depthFormat = d.Format; f.motionFormat = m.Format;
        f.outputFormat = o.Format;
        D3D11_TEXTURE2D_DESC r{};
        if (reactive && Texture(reactive, g.rw, g.rh, D3D11_BIND_SHADER_RESOURCE, r) &&
            r.Format == DXGI_FORMAT_R8_UNORM)
        { f.reactive = reactive; f.reactiveFormat = r.Format; }
        f.jitterX = jitterX; f.jitterY = jitterY;
        f.frameTimeMs = (std::max)(0.1f, (std::min)(milliseconds, 250.0f));
        f.cameraNear = camera.nearPlane; f.cameraFar = camera.farPlane;
        f.fovY = camera.verticalFov;
        f.viewSpaceToMeters = g.settings.viewSpaceToMeters;
        f.sharpness = g.settings.sharpness;
        f.reset = reset || !g.fsr3Used;
        f.hdr = c.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        f.inverted = camera.reversed; f.infinite = camera.infinite;
        f.autoExposure = g.settings.autoExposure;
        ss2fsr3::Result result = ss2fsr3::Result::Failed;
        try { result = ss2fsr3::Dispatch(g.recording, f); }
        catch (...) { result = ss2fsr3::Result::Failed; }
        FlushFsr3Log();
        if (result == ss2fsr3::Result::Dispatched)
        {
            if (Execute(immediate))
            {
                if (!g.fsr3Used)
                    Log("[FSR3] Upscaling with FSR 3.1 (" + std::to_string(g.rw) + "x" +
                        std::to_string(g.rh) + " -> " + std::to_string(g.ow) + "x" + std::to_string(g.oh) + ").");
                g.fsr3Used = true;
                if (g.contextOwned) DestroyContext();   // FSR 2.2 was only standing in
                return finishTemporal(3);
            }
            DiscardRecording();
            DropFsr3("FSR 3.1 command submission failed");
            reset = true;
        }
        else if (result == ss2fsr3::Result::Failed)
        {
            DiscardRecording();
            DropFsr3(std::string("FSR 3.1 stopped: ") + ss2fsr3::Failure());
            reset = true;
        }
        else
        {
            DiscardRecording();
            // Shaders still compiling: a plain upscale for the first moment
            // (often all it takes when they come from the cache), then FSR 2.2.
            if (g.faulted || (!g.contextOwned && now - g.fsr3Since < std::chrono::milliseconds(1500)))
            {
                g.error = "FSR 3.1 shaders loading";
                return SpatialFallback(immediate, color, output);
            }
        }
    }
    if (g.faulted) return SpatialFallback(immediate, color, output);
    try
    {
        if (!g.ready || g.flags != flags)
        {
            if (!CreateContext(flags))
            {
                g.faulted = true;
                return SpatialFallback(immediate, color, output);
            }
            reset = true;
        }
        FfxFsr2DispatchDescription desc{};
        desc.commandList = reinterpret_cast<FfxCommandList>(g.recording);
        desc.color = ffxGetResourceDX11(&g.context, color, L"SS2 color");
        desc.depth = ffxGetResourceDX11(&g.context, depth, L"SS2 depth");
        desc.motionVectors = ffxGetResourceDX11(&g.context, motion, L"SS2 motion");
        desc.output = ffxGetResourceDX11(&g.context, output, L"SS2 output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
        desc.jitterOffset = {jitterX, jitterY};
        desc.motionVectorScale = {1.0f, 1.0f};
        desc.renderSize = {g.rw, g.rh};
        desc.enableSharpening = g.settings.sharpness > 0;
        desc.sharpness = g.settings.sharpness;
        desc.frameTimeDelta = (std::max)(0.1f, (std::min)(milliseconds, 250.0f));
        desc.preExposure = 1.0f;
        desc.reset = reset;
        desc.cameraNear = camera.nearPlane;
        desc.cameraFar = camera.farPlane;
        desc.cameraFovAngleVertical = camera.verticalFov;
        desc.viewSpaceToMetersFactor = g.settings.viewSpaceToMeters;
        // The weapon mask is the reactive input: FSR 2 takes the current
        // frame there instead of blending in history. The transparency and
        // composition mask stays null.
        if (reactive)
            desc.reactive = ffxGetResourceDX11(&g.context, reactive, L"SS2 reactive");
        const auto code = ffxFsr2ContextDispatch(&g.context, &desc);
        if (code != FFX_OK || !Execute(immediate))
        {
            g.error = "FSR2 dispatch/command submission failed: " + std::to_string(code);
            DiscardRecording(); DestroyContext(); g.faulted = true;
            return SpatialFallback(immediate, color, output);
        }
    }
    catch (...)
    {
        // AMD's DX11 backend throws on D3D allocation/Map failures. Never let
        // those exceptions escape through the game's hooked COM entry points.
        g.error = "FSR2 backend allocation or D3D operation failed";
        DiscardRecording(); DestroyContext(); g.faulted = true;
        return SpatialFallback(immediate, color, output);
    }
    return finishTemporal(2);
}

const char* Error() { return g.error.c_str(); }
bool LastDispatchWasTemporal() { return g.temporal; }
int ActiveVersion() { return g.active; }
}
