// ContextHook/UpscalerGuides.inl
// Extra guidance for the upscaler (DLSS and FSR 2), from what the hook knows
// about the scene:
//
//  * The reactive mask (DLSS "bias current colour", FSR 2 "reactive"): where
//    the upscaler should trust this frame over its history. Besides the
//    first-person weapon (Viewmodel.inl) it now marks
//      - the game's haze, smoke, sparks, glows and glass, from the
//        translucent layer (TranslucentLayer.h): these have no motion
//        vectors, so the upscaler otherwise drags them across frames;
//      - surfaces lit by a lamp whose brightness just changed (flicker,
//        switching), from the level's lamp table and the lamps' live
//        brightness (MissionLights.inl): a lighting change without motion
//        is otherwise smoothed away over several frames.
//  * Motion vectors for moving objects (doors, lifts, fans, thrown and
//    knocked-over things). Each solid model draw's transform is compared
//    with the same object's last frame; when it moved, the draw is drawn a
//    second time with a small pixel shader that writes where each pixel was
//    last frame. That is merged into the camera motion vectors (only where
//    the object is still the visible surface) before the character vectors
//    are drawn on top.
//
// [DLSS.Features] ReactiveHaze, ReactiveFlicker (0 = off), GuideDebugView
// (1 = show the reactive mask). Object motion vectors are always on.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

struct UpscalerGuideConfig
{
    float haze = 0.6f;          // Reactive strength over haze and glows.
    float flicker = 0.8f;       // Reactive strength where lamps change.
    bool objectMotion = true;   // Motion vectors for moving objects.
    UINT maxMoving = 64;        // Moving draws redrawn per frame, at most.
};
static UpscalerGuideConfig g_guideConfig;

static void UpscalerGuidesLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    auto number = [&](const wchar_t* key, float fallback) {
        wchar_t text[64]{};
        wchar_t defaultText[32]{};
        swprintf_s(defaultText, _countof(defaultText), L"%g", fallback);
        GetPrivateProfileStringW(L"DLSS.Features", key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double v = std::wcstod(text, &end);
        return (end != text && std::isfinite(v)) ?
            static_cast<float>((std::max)(0.0, (std::min)(v, 1.0))) : fallback;
    };
    auto& cfg = g_guideConfig;
    cfg.haze = number(L"ReactiveHaze", 0.6f);
    cfg.flicker = number(L"ReactiveFlicker", 0.8f);
    // Motion vectors for moving objects are always on.
    cfg.objectMotion = true;
    ContextLog("[GUIDES] CONFIG ReactiveHaze=" + std::to_string(cfg.haze) +
        " ReactiveFlicker=" + std::to_string(cfg.flicker) +
        " ObjectMotionVectors=" + std::to_string(cfg.objectMotion ? 1 : 0));
}

// Row-vector 4x4 product: out = a * b.
static void GuideMultiply(const float a[16], const float b[16], float out[16])
{
    float r[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = sum;
        }
    std::memcpy(out, r, sizeof(r));
}

// This frame's camera view * projection (unjittered), or false.
static bool GuideViewProjection(float out[16], float camera[3])
{
    float projection[16]{}, view[16]{}, eye[3]{};
    if (!GetCurrentWorldCameraState(projection, view, eye, nullptr)) return false;
    GuideMultiply(view, projection, out);
    if (camera) std::memcpy(camera, eye, sizeof(eye));
    for (int i = 0; i < 16; ++i) if (!std::isfinite(out[i])) return false;
    return true;
}

// ---------------------------------------------------------
// Moving-object motion vectors
// ---------------------------------------------------------
struct ObjectMotionState
{
    struct Entry { uint64_t mesh; float matrix[16]; };
    std::vector<Entry> current, previous;
    std::unordered_multimap<uint64_t, size_t> previousByMesh;
    uint64_t frame = UINT64_MAX, previousFrame = UINT64_MAX;
    float vp[16]{}, inverseVP[16]{}, previousVP[16]{};
    bool vpValid = false, previousVPValid = false;
    // Where each moving object's pixels were last frame (RG, render pixels)
    // and the depth they were drawn at (0 = no moving object here).
    ID3D11Device* device = nullptr;
    ID3D11Texture2D* motion = nullptr;
    ID3D11RenderTargetView* motionRTV = nullptr;
    ID3D11ShaderResourceView* motionSRV = nullptr;
    ID3D11Texture2D* depth = nullptr;
    ID3D11RenderTargetView* depthRTV = nullptr;
    ID3D11ShaderResourceView* depthSRV = nullptr;
    UINT width = 0, height = 0;
    ID3D11PixelShader* drawPS = nullptr;
    ID3D11Buffer* drawCB = nullptr;
    ID3D11DepthStencilState* drawDepth = nullptr;
    ID3D11VertexShader* mergeVS = nullptr;
    ID3D11PixelShader* mergePS = nullptr;
    ID3D11BlendState* mergeBlend = nullptr;
    ID3D11DeviceContext* deferred = nullptr;
    bool failed = false;
    uint64_t clearedFrame = UINT64_MAX;
    UINT moving = 0, movingShown = 0;
    uint64_t movingFrame = UINT64_MAX;
};
static ObjectMotionState g_objectMotion;

static void ObjectMotionRelease()
{
    auto& s = g_objectMotion;
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(s.motionRTV); drop(s.motionSRV); drop(s.motion);
    drop(s.depthRTV); drop(s.depthSRV); drop(s.depth);
    drop(s.drawPS); drop(s.drawCB); drop(s.drawDepth);
    drop(s.mergeVS); drop(s.mergePS); drop(s.mergeBlend); drop(s.deferred);
    drop(s.device);
    s.width = s.height = 0;
}

struct alignas(16) ObjectMotionConstants
{
    float toPrevious[16];   // this frame's clip -> last frame's clip
    float viewport[4];      // top-left x, y (the jitter), width, height
};

static bool ObjectMotionEnsure(ID3D11DeviceContext* context)
{
    auto& s = g_objectMotion;
    if (s.failed || !g_dlssWorldColorTexture) return false;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return false;
    if (device != s.device) { ObjectMotionRelease(); s.device = device; }
    else device->Release();
    D3D11_TEXTURE2D_DESC world{};
    g_dlssWorldColorTexture->GetDesc(&world);
    if (s.motion && s.width == world.Width && s.height == world.Height) return true;
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(s.motionRTV); drop(s.motionSRV); drop(s.motion);
    drop(s.depthRTV); drop(s.depthSRV); drop(s.depth);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = world.Width; d.Height = world.Height;
    d.MipLevels = d.ArraySize = 1;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    HRESULT hr = s.device->CreateTexture2D(&d, nullptr, &s.motion);
    if (SUCCEEDED(hr)) hr = s.device->CreateRenderTargetView(s.motion, nullptr, &s.motionRTV);
    if (SUCCEEDED(hr)) hr = s.device->CreateShaderResourceView(s.motion, nullptr, &s.motionSRV);
    d.Format = DXGI_FORMAT_R32_FLOAT;
    if (SUCCEEDED(hr)) hr = s.device->CreateTexture2D(&d, nullptr, &s.depth);
    if (SUCCEEDED(hr)) hr = s.device->CreateRenderTargetView(s.depth, nullptr, &s.depthRTV);
    if (SUCCEEDED(hr)) hr = s.device->CreateShaderResourceView(s.depth, nullptr, &s.depthSRV);
    if (SUCCEEDED(hr) && !s.drawPS)
    {
        static const char source[] = R"HLSL(
cbuffer ObjectMotionCB : register(b13)
{
    row_major float4x4 ToPrevious;
    float4 Viewport; // jitter x, y; width, height
};
struct Out { float2 motion : SV_Target0; float depth : SV_Target1; };
// Drawn with the game's own vertex shader: where this pixel of a moving
// object was last frame. Previous pixel minus current, render pixels,
// without jitter (the camera vectors' convention).
Out DrawPS(float4 position : SV_Position)
{
    float2 pixel = position.xy - Viewport.xy;
    float2 ndc = float2(pixel.x / Viewport.z * 2.0 - 1.0,
                        1.0 - pixel.y / Viewport.w * 2.0);
    float4 before = mul(float4(ndc, position.z, 1.0), ToPrevious);
    if (before.w <= 1.0e-5) discard;
    float2 then = before.xy / before.w;
    Out o;
    o.motion = float2((then.x - ndc.x) * 0.5 * Viewport.z,
                      (ndc.y - then.y) * 0.5 * Viewport.w);
    o.depth = position.z;
    return o;
}
float4 MergeVS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
Texture2D<float2> ObjectMotion : register(t0);
Texture2D<float> ObjectDepth : register(t1);
Texture2D<float> SceneDepth : register(t2);
// Only where the moving object is still what is seen: anything drawn in
// front of it later keeps the camera's vectors.
float2 MergePS(float4 position : SV_Position) : SV_Target
{
    int3 p = int3(position.xy, 0);
    float drawn = ObjectDepth.Load(p);
    if (drawn <= 0.0) discard;
    if (abs(SceneDepth.Load(p) - drawn) > 2.0e-5) discard;
    return ObjectMotion.Load(p);
}
)HLSL";
        ID3DBlob* blob = nullptr;
        if (!CompileHookShader(s.device, source, "ObjectMotion", "DrawPS",
                "ps_5_0", nullptr, &blob) || !blob) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = s.device->CreatePixelShader(blob->GetBufferPointer(),
            blob->GetBufferSize(), nullptr, &s.drawPS);
        if (blob) { blob->Release(); blob = nullptr; }
        if (SUCCEEDED(hr) && (!CompileHookShader(s.device, source, "ObjectMotion",
                "MergeVS", "vs_5_0", nullptr, &blob) || !blob)) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = s.device->CreateVertexShader(blob->GetBufferPointer(),
            blob->GetBufferSize(), nullptr, &s.mergeVS);
        if (blob) { blob->Release(); blob = nullptr; }
        if (SUCCEEDED(hr) && (!CompileHookShader(s.device, source, "ObjectMotion",
                "MergePS", "ps_5_0", nullptr, &blob) || !blob)) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = s.device->CreatePixelShader(blob->GetBufferPointer(),
            blob->GetBufferSize(), nullptr, &s.mergePS);
        if (blob) blob->Release();
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(ObjectMotionConstants);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (SUCCEEDED(hr)) hr = s.device->CreateBuffer(&cb, nullptr, &s.drawCB);
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = TRUE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        if (SUCCEEDED(hr)) hr = s.device->CreateDepthStencilState(&ds, &s.drawDepth);
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask =
            D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
        if (SUCCEEDED(hr)) hr = s.device->CreateBlendState(&bd, &s.mergeBlend);
        if (SUCCEEDED(hr)) hr = s.device->CreateDeferredContext(0, &s.deferred);
    }
    if (FAILED(hr))
    {
        ObjectMotionRelease();
        s.failed = true;
        ContextLog("[GUIDES] Object motion setup failed; camera vectors only.");
        return false;
    }
    s.width = world.Width; s.height = world.Height;
    return true;
}

// From the draw hook, after each solid world model draw (not the weapon,
// not a profiled character: those have their own vectors). When
// haveKnownMatrix is true, knownMatrix is the draw's already-resolved model
// matrix (or null if the draw has none), skipping redundant D3D/mutex lookups.
template<class DrawFn>
static void ObjectMotionObserveDraw(ID3D11DeviceContext* context,
    UINT indexCount, UINT startIndex, INT baseVertex, DrawFn draw,
    bool haveKnownMatrix = false, const float* knownMatrix = nullptr)
{
    UpscalerGuidesLoadConfig();
    if (!g_guideConfig.objectMotion || !context || !g_dlssWorldColorTexture ||
        !g_originalOMSetRenderTargetsAndUAVs) return;
    auto& s = g_objectMotion;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (s.frame != frame)
    {
        // A new frame: this frame's objects become last frame's.
        s.previous.swap(s.current);
        s.current.clear();
        s.previousByMesh.clear();
        for (size_t i = 0; i < s.previous.size(); ++i)
            s.previousByMesh.emplace(s.previous[i].mesh, i);
        s.previousFrame = s.frame;
        std::memcpy(s.previousVP, s.vp, sizeof(s.vp));
        s.previousVPValid = s.vpValid;
        s.vpValid = GuideViewProjection(s.vp, nullptr) &&
            InvertMatrix4x4(s.vp, s.inverseVP);
        s.frame = frame;
        if (s.movingFrame != frame)
        {
            s.movingShown = s.moving;
            s.moving = 0;
            s.movingFrame = frame;
        }
    }
    if (haveKnownMatrix && !knownMatrix) return;
    // Solid draws only: no blending, writing depth, onto the world image.
    if (!DrawStateIsSolid(context)) return;
    float matrix[16]{};
    if (haveKnownMatrix)
    {
        std::memcpy(matrix, knownMatrix, sizeof(matrix));
    }
    else
    {
        const DrawPlacementInfo& placement = DrawStatePlacement(context, frame);
        if (!placement.hasMatrix) return;
        std::memcpy(matrix, placement.matrix, sizeof(matrix));
    }
    const uint64_t mesh = (static_cast<uint64_t>(indexCount) << 40) ^
        (static_cast<uint64_t>(startIndex) << 16) ^
        static_cast<uint64_t>(static_cast<uint32_t>(baseVertex));
    if (s.current.size() < 8192)
    {
        ObjectMotionState::Entry e{ mesh, {} };
        std::memcpy(e.matrix, matrix, sizeof(matrix));
        s.current.push_back(e);
    }
    if (!s.vpValid || !s.previousVPValid || s.previousFrame == UINT64_MAX ||
        frame <= s.previousFrame || frame - s.previousFrame > 2 ||
        s.moving >= g_guideConfig.maxMoving)
        return;
    // The same object last frame: same mesh, nearest position (within 4
    // units: anything faster is a different object or a teleport).
    const float* before = nullptr;
    float best = 16.0f;
    const auto range = s.previousByMesh.equal_range(mesh);
    for (auto it = range.first; it != range.second; ++it)
    {
        const float* m = s.previous[it->second].matrix;
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a)
        { const float d = m[12 + a] - matrix[12 + a]; d2 += d * d; }
        if (d2 < best) { best = d2; before = m; }
    }
    if (!before) return;
    float change = 0.0f;
    for (int i = 0; i < 16; ++i)
        change = (std::max)(change, std::fabs(before[i] - matrix[i]));
    if (change < 1.0e-4f) return;   // did not move
    // This frame's clip -> world -> object -> last frame's world -> clip.
    float inverseModel[16]{};
    if (!InvertMatrix4x4(matrix, inverseModel)) return;
    ObjectMotionConstants cb{};
    float t[16];
    GuideMultiply(s.inverseVP, inverseModel, t);
    GuideMultiply(t, before, t);
    GuideMultiply(t, s.previousVP, cb.toPrevious);
    D3D11_VIEWPORT viewport{};
    UINT viewportCount = 1;
    context->RSGetViewports(&viewportCount, &viewport);
    if (!viewportCount || viewport.Width < 1.0f || viewport.Height < 1.0f) return;
    cb.viewport[0] = viewport.TopLeftX; cb.viewport[1] = viewport.TopLeftY;
    cb.viewport[2] = viewport.Width; cb.viewport[3] = viewport.Height;
    // Onto the world image, with its depth buffer bound.
    ID3D11RenderTargetView* oldRTVs[8]{};
    ID3D11DepthStencilView* oldDSV = nullptr;
    context->OMGetRenderTargets(8, oldRTVs, &oldDSV);
    auto releaseTargets = [&]() {
        for (auto& v : oldRTVs) if (v) { v->Release(); v = nullptr; }
        if (oldDSV) { oldDSV->Release(); oldDSV = nullptr; }
    };
    bool onWorld = false;
    if (oldRTVs[0] && oldDSV)
    {
        ID3D11Resource* r = nullptr;
        oldRTVs[0]->GetResource(&r);
        onWorld = r == g_dlssWorldColorTexture;
        if (r) r->Release();
    }
    if (!onWorld || !ObjectMotionEnsure(context)) { releaseTargets(); return; }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(s.drawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
        !mapped.pData) { releaseTargets(); return; }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    context->Unmap(s.drawCB, 0);
    if (s.clearedFrame != frame)
    {
        const FLOAT zero[4]{};
        context->ClearRenderTargetView(s.motionRTV, zero);
        context->ClearRenderTargetView(s.depthRTV, zero);
        s.clearedFrame = frame;
    }
    // Save what the redraw changes.
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* instances[256]{};
    UINT instanceCount = 256;
    context->PSGetShader(&ps, instances, &instanceCount);
    ID3D11Buffer* oldCB = nullptr;
    context->PSGetConstantBuffers(13, 1, &oldCB);
    ID3D11DepthStencilState* oldDepth = nullptr;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&oldDepth, &stencilRef);
    ID3D11BlendState* oldBlend = nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&oldBlend, blendFactor, &sampleMask);

    ID3D11RenderTargetView* targets[2] = { s.motionRTV, s.depthRTV };
    g_originalOMSetRenderTargetsAndUAVs(context, 2, targets, oldDSV, 0,
        D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
    context->PSSetShader(s.drawPS, nullptr, 0);
    context->PSSetConstantBuffers(13, 1, &s.drawCB);
    context->OMSetDepthStencilState(s.drawDepth, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    draw();
    ++s.moving;

    context->OMSetBlendState(oldBlend, blendFactor, sampleMask);
    context->OMSetDepthStencilState(oldDepth, stencilRef);
    context->PSSetConstantBuffers(13, 1, &oldCB);
    context->PSSetShader(ps, instanceCount ? instances : nullptr, instanceCount);
    UINT count = 0;
    for (UINT i = 0; i < 8; ++i) if (oldRTVs[i]) count = i + 1;
    g_originalOMSetRenderTargetsAndUAVs(context, count, oldRTVs, oldDSV, 0,
        D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
    if (ps) ps->Release();
    for (UINT i = 0; i < instanceCount; ++i) if (instances[i]) instances[i]->Release();
    if (oldCB) oldCB->Release();
    if (oldDepth) oldDepth->Release();
    if (oldBlend) oldBlend->Release();
    releaseTargets();
}

// Right after the camera motion vectors are made, before the characters'.
static void ObjectMotionMerge(ID3D11DeviceContext* context, uint64_t frame)
{
    auto& s = g_objectMotion;
    if (!context || s.clearedFrame != frame || !s.deferred || !s.mergePS ||
        !g_cameraMotionRTV || !g_dlssWorldDepthSRV) return;
    D3D11_TEXTURE2D_DESC motionDesc{};
    if (!g_cameraMotionTexture) return;
    g_cameraMotionTexture->GetDesc(&motionDesc);
    if (motionDesc.Width != s.width || motionDesc.Height != s.height) return;
    auto* dc = s.deferred;
    dc->ClearState();
    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(s.width);
    viewport.Height = static_cast<float>(s.height);
    viewport.MaxDepth = 1.0f;
    dc->RSSetViewports(1, &viewport);
    dc->OMSetRenderTargets(1, &g_cameraMotionRTV, nullptr);
    dc->OMSetBlendState(s.mergeBlend, nullptr, 0xffffffffu);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(s.mergeVS, nullptr, 0);
    dc->PSSetShader(s.mergePS, nullptr, 0);
    ID3D11ShaderResourceView* inputs[3] = { s.motionSRV, s.depthSRV, g_dlssWorldDepthSRV };
    dc->PSSetShaderResources(0, 3, inputs);
    dc->Draw(3, 0);
    dc->ClearState();
    ID3D11CommandList* list = nullptr;
    if (FAILED(dc->FinishCommandList(FALSE, &list)) || !list) return;
    if (g_originalExecuteCommandList) g_originalExecuteCommandList(context, list, TRUE);
    else context->ExecuteCommandList(list, TRUE);
    list->Release();
    static uint64_t logs = 0;
    if (++logs <= 8 || logs % 600 == 0)
        ContextLog("[GUIDES] OBJECTMOTION Frame=" + std::to_string(frame) +
            " MovingDraws=" + std::to_string(s.moving));
}

// ---------------------------------------------------------
// Reactive mask: weapon + haze + changing lamps
// ---------------------------------------------------------
struct GuideMaskState
{
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* deferred = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11Texture2D* mask = nullptr;
    ID3D11UnorderedAccessView* maskUAV = nullptr;
    ID3D11ShaderResourceView* weaponSRV = nullptr;   // view of g_vmMask
    ID3D11Texture2D* weaponSource = nullptr;
    UINT width = 0, height = 0;
    uint64_t frame = UINT64_MAX;
    bool failed = false;
    UINT lastLamps = 0;
};
static GuideMaskState g_guideMask;
enum : UINT { kGuideLamps = 16 };
struct alignas(16) GuideMaskConstants
{
    float inverseVP[16];
    float size[2];
    float haze, flicker;
    UINT hasWeapon, hasLayer, lampCount, pad;
    float lamps[kGuideLamps][4];   // xyz position (engine), w activity
    float light[kGuideLamps][4];   // x luminance
};

static void GuideMaskRelease()
{
    auto& s = g_guideMask;
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(s.maskUAV); drop(s.mask); drop(s.weaponSRV); drop(s.cs); drop(s.cb);
    drop(s.deferred); drop(s.device);
    s.weaponSource = nullptr;
    s.width = s.height = 0;
}

static bool GuideMaskEnsure(ID3D11DeviceContext* context)
{
    auto& s = g_guideMask;
    if (s.failed || !g_dlssWorldColorTexture) return false;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return false;
    if (device != s.device) { GuideMaskRelease(); s.device = device; }
    else device->Release();
    D3D11_TEXTURE2D_DESC world{};
    g_dlssWorldColorTexture->GetDesc(&world);
    HRESULT hr = S_OK;
    if (!s.cs)
    {
        static const char source[] = R"HLSL(
Texture2D<float> WeaponMask : register(t0);
Texture2D<float4> Layer : register(t1);   // rgb added, a = what still shows
Texture2D<float4> Scene : register(t2);
Texture2D<float> Depth : register(t3);
RWTexture2D<unorm float> Mask : register(u0);
cbuffer Guide : register(b0)
{
    row_major float4x4 InverseVP;
    float2 Size;
    float Haze;
    float Flicker;
    uint HasWeapon, HasLayer, LampCount, Pad;
    float4 Lamps[16];
    float4 Light[16];
};
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= (uint2)Size)) return;
    int3 p = int3(id.xy, 0);
    float m = HasWeapon != 0 ? WeaponMask.Load(p) : 0.0;
    const float3 lw = float3(0.2126, 0.7152, 0.0722);
    // Haze, smoke, glows, glass: how much of the pixel they cover, or how
    // much of its light they add.
    if (HasLayer != 0 && Haze > 0.0)
    {
        float4 layer = Layer.Load(p);
        float cover = saturate(1.0 - layer.a);
        float added = dot(max(layer.rgb, 0.0), lw);
        float share = added / max(dot(Scene.Load(p).rgb, lw), 1.0e-3);
        m = max(m, saturate(max(cover, share)) * Haze);
    }
    // Lamps whose brightness just changed: their light on this surface,
    // by the game's model falloff (brightness / distance).
    if (LampCount != 0 && Flicker > 0.0)
    {
        float z = Depth.Load(p);
        if (z > 0.000001 && z < 0.999999)
        {
            float2 ndc = (float2(id.xy) + 0.5) / Size * float2(2.0, -2.0) + float2(-1.0, 1.0);
            float4 w = mul(float4(ndc, z, 1.0), InverseVP);
            float3 world = w.xyz / w.w;
            float f = 0.0;
            [loop] for (uint i = 0; i < LampCount; ++i)
            {
                float d = length(world - Lamps[i].xyz);
                float lit = Light[i].x / max(d, 1.0);
                f = max(f, saturate(Lamps[i].w * 4.0) * saturate(lit * 0.5));
            }
            m = max(m, f * Flicker);
        }
    }
    Mask[id.xy] = m;
}
)HLSL";
        ID3DBlob* blob = nullptr;
        if (!CompileHookShader(s.device, source, "UpscalerGuideMask", "main",
                "cs_5_0", nullptr, &blob) || !blob) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = s.device->CreateComputeShader(blob->GetBufferPointer(),
            blob->GetBufferSize(), nullptr, &s.cs);
        if (blob) blob->Release();
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(GuideMaskConstants);
        cb.Usage = D3D11_USAGE_DEFAULT;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (SUCCEEDED(hr)) hr = s.device->CreateBuffer(&cb, nullptr, &s.cb);
        if (SUCCEEDED(hr)) hr = s.device->CreateDeferredContext(0, &s.deferred);
    }
    if (SUCCEEDED(hr) && (!s.mask || s.width != world.Width || s.height != world.Height))
    {
        if (s.maskUAV) { s.maskUAV->Release(); s.maskUAV = nullptr; }
        if (s.mask) { s.mask->Release(); s.mask = nullptr; }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = world.Width; d.Height = world.Height;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        hr = s.device->CreateTexture2D(&d, nullptr, &s.mask);
        if (SUCCEEDED(hr)) hr = s.device->CreateUnorderedAccessView(s.mask, nullptr, &s.maskUAV);
        if (SUCCEEDED(hr)) { s.width = world.Width; s.height = world.Height; }
    }
    if (FAILED(hr))
    {
        GuideMaskRelease();
        s.failed = true;
        ContextLog("[GUIDES] Reactive mask setup failed; weapon mask only.");
        return false;
    }
    return true;
}

// Once a frame, just before the upscaler, after the weapon mask.
static void BuildUpscalerGuideMask(ID3D11DeviceContext* context, uint64_t frame)
{
    UpscalerGuidesLoadConfig();
    auto& s = g_guideMask;
    if (!context || s.frame == frame) return;
    const bool layer = g_guideConfig.haze > 0.0f && g_translucent.LayerSRV(frame);
    // Lamps whose brightness changed lately, nearest and strongest first.
    float lamps[kGuideLamps][4]{}, light[kGuideLamps][4]{};
    float camera[3]{}, vp[16]{}, inverse[16]{};
    const bool haveCamera = GuideViewProjection(vp, camera) && InvertMatrix4x4(vp, inverse);
    UINT lampCount = 0;
    if (g_guideConfig.flicker > 0.0f && haveCamera)
    {
        MissionLightsUpdate(frame);
        MissionLampsUpdate(context, frame);
        lampCount = MissionFlickerLamps(camera, lamps, light, kGuideLamps);
    }
    s.lastLamps = lampCount;
    const bool weapon = g_vmMaskFrame == frame && g_vmMask;
    if (!layer && !lampCount) return;   // the weapon mask alone is enough
    if (!GuideMaskEnsure(context)) return;
    if (weapon && s.weaponSource != g_vmMask)
    {
        if (s.weaponSRV) { s.weaponSRV->Release(); s.weaponSRV = nullptr; }
        s.weaponSource = nullptr;
        if (SUCCEEDED(s.device->CreateShaderResourceView(g_vmMask, nullptr, &s.weaponSRV)))
            s.weaponSource = g_vmMask;
    }
    GuideMaskConstants cb{};
    std::memcpy(cb.inverseVP, inverse, sizeof(inverse));
    cb.size[0] = static_cast<float>(s.width);
    cb.size[1] = static_cast<float>(s.height);
    cb.haze = g_guideConfig.haze;
    cb.flicker = g_guideConfig.flicker;
    cb.hasWeapon = weapon && s.weaponSRV ? 1u : 0u;
    cb.hasLayer = layer ? 1u : 0u;
    cb.lampCount = lampCount;
    std::memcpy(cb.lamps, lamps, sizeof(lamps));
    std::memcpy(cb.light, light, sizeof(light));
    auto* dc = s.deferred;
    dc->ClearState();
    dc->UpdateSubresource(s.cb, 0, nullptr, &cb, 0, 0);
    dc->CSSetShader(s.cs, nullptr, 0);
    dc->CSSetConstantBuffers(0, 1, &s.cb);
    ID3D11ShaderResourceView* inputs[4] = {
        cb.hasWeapon ? s.weaponSRV : nullptr,
        layer ? g_translucent.LayerSRV(frame) : nullptr,
        g_dlssWorldColorSRV,
        lampCount ? ShadowReceiverDepthSRV(frame) : nullptr };
    dc->CSSetShaderResources(0, 4, inputs);
    dc->CSSetUnorderedAccessViews(0, 1, &s.maskUAV, nullptr);
    dc->Dispatch((s.width + 7) / 8, (s.height + 7) / 8, 1);
    dc->ClearState();
    ID3D11CommandList* list = nullptr;
    if (FAILED(dc->FinishCommandList(FALSE, &list)) || !list) return;
    if (g_originalExecuteCommandList) g_originalExecuteCommandList(context, list, TRUE);
    else context->ExecuteCommandList(list, TRUE);
    list->Release();
    s.frame = frame;
    static uint64_t logs = 0;
    if (++logs <= 8 || logs % 600 == 0)
        ContextLog("[GUIDES] MASK Frame=" + std::to_string(frame) +
            " Weapon=" + std::to_string(cb.hasWeapon) +
            " Haze=" + std::to_string(cb.hasLayer) +
            " ChangingLamps=" + std::to_string(lampCount));
}

// The mask built this frame (GetUpscalerReactiveMask prefers it).
static ID3D11Texture2D* UpscalerGuideMask(uint64_t frame)
{
    return g_guideMask.frame == frame ? g_guideMask.mask : nullptr;
}
