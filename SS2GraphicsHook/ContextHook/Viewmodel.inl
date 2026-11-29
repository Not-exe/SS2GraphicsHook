// ContextHook/Viewmodel.inl
// The first-person weapon: tracked through the frame, drawn to its own layer
// and composited after upscaling; also the opaque-depth snapshot taken
// before transparent draws.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Set while the last projection KEX wrote is the first-person weapon's.
static bool g_viewmodelProjection = false;
static uint64_t g_viewmodelProjectionFrame = UINT64_MAX;

struct V19ViewmodelPhaseState
{
    uint64_t frame=UINT64_MAX;
    unsigned int originalWorldPairBinds=0;
    bool lateWorldPhase=false;
    bool sawDepthDisabledComposite=false;
    bool sawReadOnlyGeometry=false;
    bool sawViewmodelProjection=false;
    bool isolateDepthWritingGeometry=false;
    bool privateDepthCleared=false;
};
static V19ViewmodelPhaseState g_v19Viewmodel{};

// Diagnostic ([Logging] HitchLog=1): the first-person weapon is kept out of
// the world depth by recognising its projection late in the frame. A frame
// where that recognition fails draws the weapon into the world depth, which
// shows as seeing into the weapon and dark patches in the world. Such frames
// are written to SS2Hitch.log, beside the stutter lines.
struct ViewmodelDiag
{
    uint64_t frame = UINT64_MAX;
    UINT projections = 0, projectionsBeforeLate = 0;
    UINT isolated = 0, notIsolated = 0;
    // Every indexed draw made while the weapon projection is current, by
    // where it went: after the world was handed to the upscaler, onto the
    // tracked world targets, or anywhere else; and how many wrote depth.
    UINT drawsPost = 0, drawsWorld = 0, drawsOther = 0, drawsDepthWrite = 0;
    bool projectionCurrent = false;
};
static ViewmodelDiag g_vmDiag;
static bool HitchLogEnabled();

static void V19BeginFrame(uint64_t frame)
{
    if (g_v19Viewmodel.frame == frame) return;
    g_v19Viewmodel=V19ViewmodelPhaseState{};
    g_v19Viewmodel.frame=frame;
    g_viewmodelProjection=false;
    g_viewmodelProjectionFrame=UINT64_MAX;
    g_vmDiag=ViewmodelDiag{};
    g_vmDiag.frame=frame;
}

static void V19ObserveOMBind(UINT count,
    ID3D11RenderTargetView* const* requestedRTVs,
    ID3D11DepthStencilView* requestedDSV)
{
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);
    if (IsDLSSPostProcessFrame()) return;
    ID3D11RenderTargetView* requested0=
        requestedRTVs && count &&
        count!=D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL
            ? requestedRTVs[0] : nullptr;
    const bool originalPair=
        ViewUsesTexture2D(requested0,g_worldSceneColorTexture) &&
        ViewUsesTexture2D(requestedDSV,g_worldDepthTexture);
    if (!originalPair) return;
    ++g_v19Viewmodel.originalWorldPairBinds;
    // Rebinding the world targets must not clear an already drawn weapon.
    // Per-frame state is reset only by V19BeginFrame.
    if (g_v19Viewmodel.originalWorldPairBinds >= 2u &&
        !g_v19Viewmodel.lateWorldPhase)
    {
        g_v19Viewmodel.lateWorldPhase=true;
        ContextLogEvery("*** V19_VIEWMODEL_LATE_WORLD_PHASE Frame="+
            std::to_string(frame)+" PairBind="+
            std::to_string(g_v19Viewmodel.originalWorldPairBinds));
    }
}

static void V20ObserveProjectionWrite(const float* f, size_t count)
{
    if (!f || count < 16u) return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);
    // Diagnostic: note weapon projections wherever they occur in the frame.
    {
        const float da=f[10], db=f[14];
        if (std::fabs(f[11]+1.0f)<0.01f && std::fabs(f[15])<0.01f &&
            da < -1.0f && db < 0.0f && std::fabs(da+1.0f)>0.00001f &&
            !IsDLSSPostProcessFrame())
        {
            const float n=db/da, fr=db/(da+1.0f);
            const bool weapon = n > 0.02f && n < 0.5f && fr > 2.0f && fr < 100.0f;
            if (weapon)
            {
                ++g_vmDiag.projections;
                if (!g_v19Viewmodel.lateWorldPhase) ++g_vmDiag.projectionsBeforeLate;
            }
            g_vmDiag.projectionCurrent = weapon;
        }
    }
    // Projection writes can precede the second world-target bind.
    if (IsDLSSPostProcessFrame()) return;

    // KEX writes a distinct finite projection for the first-person model.
    // Captured values are approximately near=0.1 and far=20, versus the
    // long-range world projection. Derive the planes rather than matching
    // exact floats so this remains stable across FOV and resolution changes.
    const float a=f[10];
    const float b=f[14];
    const bool perspective=
        std::fabs(f[11]+1.0f)<0.01f && std::fabs(f[15])<0.01f &&
        a < -1.0f && b < 0.0f && std::fabs(a+1.0f)>0.00001f;
    // Any other projection ends the first-person weapon's draws.
    g_viewmodelProjection=false;
    if (!perspective) return;
    const float nearPlane=b/a;
    const float farPlane=b/(a+1.0f);
    if (nearPlane > 0.02f && nearPlane < 0.5f &&
        farPlane > 2.0f && farPlane < 100.0f)
    {
        g_viewmodelProjection=true;
        g_viewmodelProjectionFrame=frame;
        if (!g_v19Viewmodel.sawViewmodelProjection)
            ContextLogEvery("*** V20_VIEWMODEL_PROJECTION Frame="+
                std::to_string(frame)+" Near="+
                std::to_string(nearPlane)+" Far="+
                std::to_string(farPlane));
        g_v19Viewmodel.sawViewmodelProjection=true;
    }
}

// Classify the projection actually bound to this draw. Buffer registration
// order and upload timing do not establish which camera the draw uses.
static void RefreshViewmodelProjection(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_insideHookPass || IsDLSSPostProcessFrame()) return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);
    ID3D11Buffer* buffer=nullptr;
    ctx->VSGetConstantBuffers(0,1,&buffer);
    const int id=FindConstantBuffer(buffer);
    static ID3D11Buffer* previous=nullptr;
    static uint64_t previousSequence=UINT64_MAX, previousFrame=UINT64_MAX;
    if (id >= 0 && g_constantBuffers[id].projectionDataValid)
    {
        const auto& info=g_constantBuffers[id];
        if (previous != buffer || previousSequence != info.mapWriteSequence ||
            previousFrame != frame)
        {
            V20ObserveProjectionWrite(info.projectionData,16);
            previous=buffer;
            previousSequence=info.mapWriteSequence;
            previousFrame=frame;
        }
    }
    else
    {
        previous=nullptr; previousFrame=UINT64_MAX;
        g_viewmodelProjection=false;
        g_vmDiag.projectionCurrent=false;
    }
    if (buffer) buffer->Release();
}

static void V19ObserveDrawPhase(ID3D11DeviceContext* ctx)
{
    if (!ctx) return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);
    if (IsDLSSPostProcessFrame() ||
        (!g_v19Viewmodel.lateWorldPhase &&
         !(g_viewmodelProjection && g_viewmodelProjectionFrame == frame))) return;
    ID3D11RenderTargetView* rtv=nullptr;
    ID3D11DepthStencilView* dsv=nullptr;
    ctx->OMGetRenderTargets(1,&rtv,&dsv);
    const bool lowPair=ViewUsesTexture2D(rtv,g_dlssWorldColorTexture) &&
        ViewUsesTexture2D(dsv,g_dlssWorldDepthTexture);
    const bool nativePair=
        NativeScreenSpacePhaseActive(frame) &&
        ViewUsesTexture2D(rtv,g_worldSceneColorTexture) &&
        ViewUsesTexture2D(dsv,g_worldDepthTexture);
    const bool trackedPair = lowPair || nativePair;
    ID3D11DepthStencilState* state=nullptr;
    UINT stencilRef=0;
    ctx->OMGetDepthStencilState(&state,&stencilRef);
    D3D11_DEPTH_STENCIL_DESC desc{};
    if (state) desc = DepthStencilStateDesc(state);
    else
    {
        desc.DepthEnable=TRUE;
        desc.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ALL;
        desc.DepthFunc=D3D11_COMPARISON_LESS;
    }
    // On some frames (mostly hitches) the native screen-space phase does not
    // begin, so KEX's depth-disabled composite is never seen on a tracked
    // pair and the weapon used to fall straight into the world depth. The
    // weapon projection on a depth-writing world draw in any phase is
    // enough on its own to know it is the weapon.
    const bool anyWorldPair = lowPair ||
        (ViewUsesTexture2D(rtv,g_worldSceneColorTexture) &&
         ViewUsesTexture2D(dsv,g_worldDepthTexture));
    if (anyWorldPair && g_viewmodelProjection &&
        g_viewmodelProjectionFrame == frame &&
        g_v19Viewmodel.sawViewmodelProjection &&
        desc.DepthEnable && desc.DepthWriteMask==D3D11_DEPTH_WRITE_MASK_ALL)
        g_v19Viewmodel.isolateDepthWritingGeometry=true;
    if (trackedPair)
    {
        if (!desc.DepthEnable)
            g_v19Viewmodel.sawDepthDisabledComposite=true;
        else if (g_v19Viewmodel.sawDepthDisabledComposite &&
                 desc.DepthWriteMask==D3D11_DEPTH_WRITE_MASK_ZERO)
            g_v19Viewmodel.sawReadOnlyGeometry=true;
        else if (g_v19Viewmodel.sawDepthDisabledComposite &&
                 g_v19Viewmodel.sawViewmodelProjection &&
                 desc.DepthWriteMask==D3D11_DEPTH_WRITE_MASK_ALL)
            g_v19Viewmodel.isolateDepthWritingGeometry=true;
    }
    if (state) state->Release();
    if (dsv) dsv->Release(); if (rtv) rtv->Release();
}


// Transfer KEX SSAO while the low-res base is still opaque. Alpha-blended
// late surfaces/fog then blend over the occluded scene, rather than having
// their scattering multiplied by the SSAO factor at the final NGX handoff.
static uint64_t g_nativeAOBeforeTransparencyFrame = UINT64_MAX;
static void ResetNativeAOTransparencyBoundary()
{
    g_nativeAOBeforeTransparencyFrame=UINT64_MAX;
}
// Glass and other blended surfaces that write depth replace the depth of
// what is behind them. The screen-space shadows then took the glass for the
// wall behind it: shadows behind a glass case broke up into gaps. Keep the
// depth from before the first such surface, for the shadow passes.
static void SnapshotOpaqueDepth(ID3D11DeviceContext* ctx, uint64_t frame)
{
    if (!ctx || g_opaqueDepthFrame == frame || !g_dlssWorldDepthTexture ||
        !g_dlssWorldDepthSRV || !g_dlssWorldDepthDSV) return;
    D3D11_TEXTURE2D_DESC desc{};
    g_dlssWorldDepthTexture->GetDesc(&desc);
    if (g_opaqueDepthTexture)
    {
        D3D11_TEXTURE2D_DESC have{};
        g_opaqueDepthTexture->GetDesc(&have);
        if (have.Width != desc.Width || have.Height != desc.Height ||
            have.Format != desc.Format)
        {
            if (g_opaqueDepthSRV) { g_opaqueDepthSRV->Release(); g_opaqueDepthSRV = nullptr; }
            if (g_opaqueDepthDSV) { g_opaqueDepthDSV->Release(); g_opaqueDepthDSV = nullptr; }
            g_opaqueDepthTexture->Release();
            g_opaqueDepthTexture = nullptr;
        }
    }
    if (!g_opaqueDepthTexture)
    {
        ID3D11Device* device = nullptr;
        ctx->GetDevice(&device);
        if (!device) return;
        D3D11_TEXTURE2D_DESC copy = desc;
        copy.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
        copy.CPUAccessFlags = 0;
        copy.MiscFlags = 0;
        copy.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        g_dlssWorldDepthSRV->GetDesc(&srv);
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
        g_dlssWorldDepthDSV->GetDesc(&dsv);
        dsv.Flags = 0;
        const bool ok = SUCCEEDED(device->CreateTexture2D(&copy, nullptr,
                &g_opaqueDepthTexture)) && g_opaqueDepthTexture &&
            SUCCEEDED(device->CreateShaderResourceView(g_opaqueDepthTexture,
                &srv, &g_opaqueDepthSRV)) &&
            SUCCEEDED(device->CreateDepthStencilView(g_opaqueDepthTexture,
                &dsv, &g_opaqueDepthDSV));
        device->Release();
        if (!ok)
        {
            if (g_opaqueDepthSRV) { g_opaqueDepthSRV->Release(); g_opaqueDepthSRV = nullptr; }
            if (g_opaqueDepthDSV) { g_opaqueDepthDSV->Release(); g_opaqueDepthDSV = nullptr; }
            if (g_opaqueDepthTexture) { g_opaqueDepthTexture->Release(); g_opaqueDepthTexture = nullptr; }
            static bool logged = false;
            if (!logged) ContextLog("[ACTOR] Opaque depth copy could not be created.");
            logged = true;
            return;
        }
    }
    ctx->CopyResource(g_opaqueDepthTexture, g_dlssWorldDepthTexture);
    g_opaqueDepthFrame = frame;
    static uint64_t logs = 0;
    if (++logs <= 4 || logs % 3000 == 0)
        ContextLog("[ACTOR] Depth kept before see-through depth writers Frame=" +
            std::to_string(frame));
}
// The depth for shadow receivers: without glass when glass wrote depth.
static ID3D11ShaderResourceView* ShadowReceiverDepthSRV(uint64_t frame)
{
    return g_opaqueDepthFrame == frame && g_opaqueDepthSRV ?
        g_opaqueDepthSRV : g_dlssWorldDepthSRV;
}

static void PrepareNativeAOForTransparency(ID3D11DeviceContext* ctx,
    uint64_t frame)
{
    static const bool enabled = GetPrivateProfileIntW(
        L"DLSS.Features", L"NativeAOBeforeTransparency", 1,
        HookIniPath().c_str()) != 0;
    if (!enabled || !ctx || !NativeScreenSpacePhaseActive(frame) ||
        g_nativeAOBeforeTransparencyFrame == frame) return;
    // Do not close the native phase: later direct-lowres draw routing still
    // depends on it. Rebase both snapshots so the final transfer cannot apply
    // this already-transferred SSAO a second time.
    const bool transferred = TransferNativeScreenOcclusionToLowRes(ctx,
        g_worldSceneColorSRV, g_nativeScreenSeedSRV,
        g_nativeScreenLowBaseSRV, g_nativeScreenDepthSRV,
        g_dlssWorldDepthSRV, nullptr, g_dlssWorldColorRTV,
        DLSSOutputWidth(), DLSSOutputHeight(),
        DLSSRenderWidth(), DLSSRenderHeight(), frame);
    if (!transferred)
    {
        ContextLog("[SSAO] Pre-transparency transfer failed; retaining final transfer.");
        return;
    }
    ctx->CopyResource(g_nativeScreenSeedTexture,g_worldSceneColorTexture);
    ctx->CopyResource(g_nativeScreenLowBaseTexture,g_dlssWorldColorTexture);
    g_nativeAOBeforeTransparencyFrame=frame;
    static uint64_t count=0;
    if (++count<=8 || count%600==0)
        ContextLog("[SSAO] AO_BEFORE_TRANSPARENCY Frame="+std::to_string(frame));
}

// Current-frame viewmodel layer. Keep its color out of NGX history: world-only
// depth/camera vectors cannot represent the weapon's separate projection/pose.
static ID3D11Texture2D* g_vmLayerColor = nullptr;
static ID3D11RenderTargetView* g_vmLayerRTV = nullptr;
static ID3D11ShaderResourceView* g_vmLayerSRV = nullptr;
static ID3D11Texture2D* g_vmCompositeColor = nullptr;
static ID3D11UnorderedAccessView* g_vmCompositeUAV = nullptr;
static ID3D11ComputeShader* g_vmCompositeCS = nullptr;
static ID3D11Buffer* g_vmCompositeCB = nullptr;
static ID3D11DeviceContext* g_vmCompositeContext = nullptr;
static uint64_t g_vmLayerFrame = UINT64_MAX;
// Under water (set by the water pass): how far, in output pixels, the view
// wobbles. Applied to the upscaled world only, in the composite below, so
// the weapon and the HUD stay steady. 0 = not under water.
static float g_underwaterDistortion = 0.0f;
// Upscaler mask (DLSS "bias current colour", FSR 2 reactive): where the
// weapon is this frame and was last frame, slightly widened. The weapon
// itself never enters the upscaler's history, but anything of it that does
// reach the world image (a part drawn unrecognised during an animation)
// smeared behind it; there the upscaler is told to trust the new frame.
static ID3D11Texture2D* g_vmMask = nullptr;
static ID3D11UnorderedAccessView* g_vmMaskUAV = nullptr;
static ID3D11Texture2D* g_vmCoverage[2]{};
static ID3D11ShaderResourceView* g_vmCoverageSRV[2]{};
static ID3D11UnorderedAccessView* g_vmCoverageUAV[2]{};
static ID3D11ComputeShader* g_vmMaskCS = nullptr;
static ID3D11Buffer* g_vmMaskCB = nullptr;
static UINT g_vmCoverageIndex = 0;
static uint64_t g_vmMaskFrame = UINT64_MAX;
static bool g_vmMaskFailed = false;

static void ReleaseViewmodelMask()
{
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(g_vmMaskUAV); drop(g_vmMask); drop(g_vmMaskCS); drop(g_vmMaskCB);
    for (int i = 0; i < 2; ++i)
    { drop(g_vmCoverageUAV[i]); drop(g_vmCoverageSRV[i]); drop(g_vmCoverage[i]); }
    g_vmMaskFrame = UINT64_MAX;
}

static void ReleaseViewmodelLayer()
{
    ReleaseViewmodelMask();
    if (g_vmCompositeContext) g_vmCompositeContext->Release();
    if (g_vmCompositeCB) g_vmCompositeCB->Release();
    if (g_vmCompositeCS) g_vmCompositeCS->Release();
    if (g_vmCompositeUAV) g_vmCompositeUAV->Release();
    if (g_vmCompositeColor) g_vmCompositeColor->Release();
    if (g_vmLayerSRV) g_vmLayerSRV->Release();
    if (g_vmLayerRTV) g_vmLayerRTV->Release();
    if (g_vmLayerColor) g_vmLayerColor->Release();
    g_vmCompositeContext=nullptr; g_vmCompositeCB=nullptr;
    g_vmCompositeCS=nullptr; g_vmCompositeUAV=nullptr;
    g_vmCompositeColor=nullptr; g_vmLayerSRV=nullptr;
    g_vmLayerRTV=nullptr; g_vmLayerColor=nullptr;
    g_vmLayerFrame=UINT64_MAX;
}

static bool EnsureViewmodelLayer(ID3D11DeviceContext* ctx)
{
    static const bool enabled = GetPrivateProfileIntW(
        L"DLSS.Features", L"ViewmodelAfterDLSS", 1,
        HookIniPath().c_str()) != 0;
    if (!enabled || !ctx || !g_dlssWorldColorTexture ||
        ss2ngx::GetDLSSMode()==ss2ngx::DLSSMode::Native) return false;
    if (g_vmCompositeContext) return true;
    ID3D11Device* dev=nullptr;
    ctx->GetDevice(&dev);
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC d{};
    g_dlssWorldColorTexture->GetDesc(&d);
    HRESULT hr=dev->CreateTexture2D(&d,nullptr,&g_vmLayerColor);
    if (SUCCEEDED(hr)) hr=dev->CreateRenderTargetView(g_vmLayerColor,nullptr,&g_vmLayerRTV);
    if (SUCCEEDED(hr)) hr=dev->CreateShaderResourceView(g_vmLayerColor,nullptr,&g_vmLayerSRV);
    d.Width=DLSSOutputWidth(); d.Height=DLSSOutputHeight();
    d.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
    if (SUCCEEDED(hr)) hr=dev->CreateTexture2D(&d,nullptr,&g_vmCompositeColor);
    if (SUCCEEDED(hr)) hr=dev->CreateUnorderedAccessView(g_vmCompositeColor,nullptr,&g_vmCompositeUAV);
    static const char shader[]=R"HLSL(
Texture2D<float4> World : register(t0);
Texture2D<float4> Viewmodel : register(t1);
Texture2D<float> CoverageDepth : register(t2);
RWTexture2D<float4> Result : register(u0);
// Jitter.xy: weapon jitter; z: 1 = a weapon was drawn this frame;
// w: under-water wobble in pixels. Wave.x: time in seconds.
cbuffer Settings : register(b0) { float4 Jitter; float4 Wave; };
float4 WorldAt(float2 at, uint ow, uint oh)
{
    at=clamp(at-0.5,float2(0,0),float2(ow-1,oh-1));
    int2 b=int2(floor(at));
    float2 f=at-float2(b);
    int2 b1=min(b+1,int2(ow-1,oh-1));
    float4 c00=World.Load(int3(b,0)), c10=World.Load(int3(int2(b1.x,b.y),0));
    float4 c01=World.Load(int3(int2(b.x,b1.y),0)), c11=World.Load(int3(b1,0));
    return lerp(lerp(c00,c10,f.x),lerp(c01,c11,f.x),f.y);
}
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint ow,oh,lw,lh;
    Result.GetDimensions(ow,oh);
    if (id.x>=ow || id.y>=oh) return;
    float4 world;
    if (Jitter.w>0.0)
    {
        // Under water: slow, overlapping waves bend the view a little.
        float2 uv=(float2(id.xy)+0.5)/float2(ow,oh);
        float t=Wave.x;
        float2 d=float2(sin(uv.y*23.0+t*1.7)+0.5*sin(uv.y*57.0-t*2.3),
                        cos(uv.x*19.0+t*1.3)+0.5*cos(uv.x*49.0+t*2.9))*(Jitter.w/1.5);
        world=WorldAt(float2(id.xy)+0.5+d,ow,oh);
    }
    else world=World.Load(int3(id.xy,0));
    if (Jitter.z<0.5) { Result[id.xy]=world; return; }
    Viewmodel.GetDimensions(lw,lh);
    // Undo the weapon viewport jitter during spatial upscaling. The samples
    // containing coverage are at unjittered position + applied raster jitter.
    float2 p=(float2(id.xy)+0.5)*float2(lw,lh)/float2(ow,oh)-0.5+Jitter.xy;
    int2 base=int2(floor(p));
    float2 f=frac(p);
    float3 color=0; float coverage=0;
    [unroll] for(int y=0;y<2;++y)
    [unroll] for(int x=0;x<2;++x)
    {
        int2 q=clamp(base+int2(x,y),int2(0,0),int2(lw-1,lh-1));
        float w=(x==0?1-f.x:f.x)*(y==0?1-f.y:f.y);
        float mask=CoverageDepth.Load(int3(q,0))<0.999999 ? 1.0:0.0;
        color+=Viewmodel.Load(int3(q,0)).rgb*(w*mask);
        coverage+=w*mask;
    }
    Result[id.xy]=float4(world.rgb*(1-coverage)+color,world.a);
}
)HLSL";
    ID3DBlob* blob=nullptr;
    if (SUCCEEDED(hr) && !CompileHookShader(dev,shader,"ViewmodelAfterDLSS",
            "main","cs_5_0",nullptr,&blob)) hr=E_FAIL;
    if (SUCCEEDED(hr)) hr=dev->CreateComputeShader(blob->GetBufferPointer(),
        blob->GetBufferSize(),nullptr,&g_vmCompositeCS);
    if (blob) blob->Release();
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth=32; cb.Usage=D3D11_USAGE_DEFAULT;
    cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(hr)) hr=dev->CreateBuffer(&cb,nullptr,&g_vmCompositeCB);
    if (SUCCEEDED(hr)) hr=dev->CreateDeferredContext(0,&g_vmCompositeContext);
    dev->Release();
    if (FAILED(hr))
    {
        ReleaseViewmodelLayer();
        static bool logged=false;
        if (!logged) ContextLog("[VIEWMODEL] Post-DLSS setup failed; retaining legacy draw path.");
        logged=true;
        return false;
    }
    ContextLog("[VIEWMODEL] Post-DLSS current-frame layer ready (spatial upscale).");
    return true;
}

static ID3D11Texture2D* CompositeViewmodelAfterDLSS(
    ID3D11DeviceContext* ctx,uint64_t frame)
{
    // The weapon layer, and under water the view's wobble, go on here;
    // with neither this frame there is nothing to do.
    const bool weapon=g_vmLayerFrame==frame && g_viewmodelPrivateDepthFrame==frame;
    if (!ctx || !g_vmCompositeContext || !ss2ngx::GetOutputSRV() ||
        (!weapon && g_underwaterDistortion<=0.01f)) return nullptr;
    float jitter[8]{};
    GetDLSSViewportJitterForFrame(frame,&jitter[0],&jitter[1]);
    jitter[2]=weapon ? 1.0f : 0.0f;
    jitter[3]=g_underwaterDistortion;
    jitter[4]=static_cast<float>(static_cast<double>(GetTickCount64()%3600000ull)*0.001);
    auto* dc=g_vmCompositeContext;
    dc->ClearState();
    dc->UpdateSubresource(g_vmCompositeCB,0,nullptr,jitter,0,0);
    dc->CSSetShader(g_vmCompositeCS,nullptr,0);
    ID3D11ShaderResourceView* srvs[]={ss2ngx::GetOutputSRV(),g_vmLayerSRV,g_viewmodelDepthSRV};
    dc->CSSetShaderResources(0,3,srvs);
    dc->CSSetUnorderedAccessViews(0,1,&g_vmCompositeUAV,nullptr);
    dc->CSSetConstantBuffers(0,1,&g_vmCompositeCB);
    dc->Dispatch((DLSSOutputWidth()+7)/8,(DLSSOutputHeight()+7)/8,1);
    dc->ClearState();
    ID3D11CommandList* commands=nullptr;
    const HRESULT hr=dc->FinishCommandList(FALSE,&commands);
    if (FAILED(hr) || !commands)
    {
        ContextLog("[VIEWMODEL] Post-DLSS command list failed.");
        return nullptr;
    }
    if (g_originalExecuteCommandList) g_originalExecuteCommandList(ctx,commands,TRUE);
    else ctx->ExecuteCommandList(commands,TRUE);
    commands->Release();
    static uint64_t count=0;
    if (++count<=8 || count%600==0)
        ContextLog("[VIEWMODEL] POST_DLSS_COMPOSITE Frame="+std::to_string(frame));
    return g_vmCompositeColor;
}

static bool EnsureViewmodelMask(ID3D11Device* dev)
{
    if (g_vmMaskFailed) return false;
    D3D11_TEXTURE2D_DESC world{};
    g_dlssWorldColorTexture->GetDesc(&world);
    if (g_vmMask)
    {
        D3D11_TEXTURE2D_DESC m{};
        g_vmMask->GetDesc(&m);
        if (m.Width == world.Width && m.Height == world.Height) return true;
        ReleaseViewmodelMask();
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = world.Width; d.Height = world.Height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = dev->CreateTexture2D(&d, nullptr, &g_vmMask);
    if (SUCCEEDED(hr)) hr = dev->CreateUnorderedAccessView(g_vmMask, nullptr, &g_vmMaskUAV);
    for (int i = 0; i < 2 && SUCCEEDED(hr); ++i)
    {
        hr = dev->CreateTexture2D(&d, nullptr, &g_vmCoverage[i]);
        if (SUCCEEDED(hr)) hr = dev->CreateShaderResourceView(g_vmCoverage[i], nullptr, &g_vmCoverageSRV[i]);
        if (SUCCEEDED(hr)) hr = dev->CreateUnorderedAccessView(g_vmCoverage[i], nullptr, &g_vmCoverageUAV[i]);
    }
    static const char shader[] = R"HLSL(
Texture2D<float> WeaponDepth : register(t0);
Texture2D<float> PreviousCoverage : register(t1);
RWTexture2D<float> Mask : register(u0);
RWTexture2D<float> Coverage : register(u1);
cbuffer Settings : register(b0) { uint HasWeapon; uint3 Pad; };
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    Mask.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    // This frame's weapon, widened by two texels (its edges and anything
    // drawn just outside it); last frame's coverage widened by two more.
    float current = 0.0, previous = 0.0;
    [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x)
    {
        int2 q = clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(w - 1, h - 1));
        if (HasWeapon != 0 && WeaponDepth.Load(int3(q, 0)) < 0.999999) current = 1.0;
        previous = max(previous, PreviousCoverage.Load(int3(q, 0)));
    }
    Coverage[id.xy] = current;
    Mask[id.xy] = max(current, previous);
}
)HLSL";
    ID3DBlob* blob = nullptr;
    if (SUCCEEDED(hr) && !CompileHookShader(dev, shader, "ViewmodelUpscalerMask",
            "main", "cs_5_0", nullptr, &blob)) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = dev->CreateComputeShader(blob->GetBufferPointer(),
        blob->GetBufferSize(), nullptr, &g_vmMaskCS);
    if (blob) blob->Release();
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 16; cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&cb, nullptr, &g_vmMaskCB);
    if (FAILED(hr))
    {
        ReleaseViewmodelMask();
        g_vmMaskFailed = true;
        ContextLog("[VIEWMODEL] Upscaler mask setup failed; continuing without it.");
        return false;
    }
    ContextLog("[VIEWMODEL] Upscaler weapon mask ready.");
    return true;
}

// Once per frame just before the upscaler runs.
static void BuildViewmodelUpscalerMask(ID3D11DeviceContext* ctx, uint64_t frame)
{
    static const bool enabled = GetPrivateProfileIntW(L"DLSS.Features",
        L"ViewmodelUpscalerMask", 1, HookIniPath().c_str()) != 0;
    if (!enabled || !ctx || !g_vmCompositeContext || !g_dlssWorldColorTexture ||
        !g_viewmodelDepthSRV || g_vmMaskFrame == frame) return;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    if (!dev) return;
    const bool ready = EnsureViewmodelMask(dev);
    dev->Release();
    if (!ready) return;
    const UINT current = g_vmCoverageIndex ^ 1u;
    const UINT settings[4] = {
        g_viewmodelPrivateDepthFrame == frame ? 1u : 0u, 0u, 0u, 0u };
    D3D11_TEXTURE2D_DESC d{};
    g_vmMask->GetDesc(&d);
    auto* dc = g_vmCompositeContext;
    dc->ClearState();
    dc->UpdateSubresource(g_vmMaskCB, 0, nullptr, settings, 0, 0);
    dc->CSSetShader(g_vmMaskCS, nullptr, 0);
    ID3D11ShaderResourceView* srvs[] = { g_viewmodelDepthSRV,
        g_vmCoverageSRV[g_vmCoverageIndex] };
    dc->CSSetShaderResources(0, 2, srvs);
    ID3D11UnorderedAccessView* uavs[] = { g_vmMaskUAV, g_vmCoverageUAV[current] };
    dc->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    dc->CSSetConstantBuffers(0, 1, &g_vmMaskCB);
    dc->Dispatch((d.Width + 7) / 8, (d.Height + 7) / 8, 1);
    dc->ClearState();
    ID3D11CommandList* commands = nullptr;
    if (FAILED(dc->FinishCommandList(FALSE, &commands)) || !commands) return;
    if (g_originalExecuteCommandList) g_originalExecuteCommandList(ctx, commands, TRUE);
    else ctx->ExecuteCommandList(commands, TRUE);
    commands->Release();
    g_vmCoverageIndex = current;
    g_vmMaskFrame = frame;
}

// The combined mask (weapon, haze, changing lamps) when one was built this
// frame (UpscalerGuides.inl).
static ID3D11Texture2D* UpscalerGuideMask(uint64_t frame);

// Exported to the upscaler bridge (ContextHookExports.h).
ID3D11Texture2D* GetUpscalerReactiveMask()
{
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (ID3D11Texture2D* combined = UpscalerGuideMask(frame)) return combined;
    return g_vmMaskFrame == frame ? g_vmMask : nullptr;
}

struct V19ViewmodelDrawScope
{
    bool active=false;
    bool redirectedToLowRes=false;
    bool updatePreservedBase=false;
    bool viewmodel=false;
    bool separateViewmodel=false;
    ID3D11RenderTargetView* rtv=nullptr;
    ID3D11DepthStencilView* originalDSV=nullptr;
    UINT viewportCount=0;
    D3D11_VIEWPORT viewports[
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
};

// A prior weapon draw does not turn subsequent world fog into a weapon.
static bool WorldTranslucencyDrawEligible(const V19ViewmodelDrawScope& scope)
{
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    return !g_insideHookPass && !IsDLSSPostProcessFrame() &&
        g_dlssWorldColorTexture && !scope.viewmodel &&
        !(g_viewmodelProjection && g_viewmodelProjectionFrame == frame);
}

// Keep opaque geometry submitted after the first glass draw in receiver depth.
// The live world depth already contains glass, so copying it again is unsafe.
template<class Draw>
static void UpdateOpaqueReceiverDepth(ID3D11DeviceContext* ctx,
    const V19ViewmodelDrawScope& scope, Draw draw)
{
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (!ctx || g_insideHookPass || IsDLSSPostProcessFrame() ||
        g_opaqueDepthFrame != frame || !g_opaqueDepthDSV ||
        !g_originalOMSetRenderTargets || scope.viewmodel ||
        (g_viewmodelProjection && g_viewmodelProjectionFrame == frame)) return;

    if (!DrawStateIsSolid(ctx)) return;

    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    if (ViewUsesTexture2D(rtvs[0], g_dlssWorldColorTexture) &&
        ViewUsesTexture2D(dsv, g_dlssWorldDepthTexture))
    {
        // Preserve shaders, viewport, sample coverage and depth state. The
        // material's pixel shader still performs its original alpha test.
        g_originalOMSetRenderTargets(ctx, 0, nullptr, g_opaqueDepthDSV);
        draw();
        g_originalOMSetRenderTargets(ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT,
            rtvs, dsv);
    }
    for (auto* rtv : rtvs) if (rtv) rtv->Release();
    if (dsv) dsv->Release();
}

static void V30SetDirectLowResViewport(ID3D11DeviceContext* ctx,
    V19ViewmodelDrawScope& scope)
{
    if (!ctx || !g_originalRSSetViewports)
        return;

    scope.viewportCount =
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetViewports(&scope.viewportCount, scope.viewports);

    float jitterX=0.0f, jitterY=0.0f;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    GetDLSSViewportJitterForFrame(frame,&jitterX,&jitterY);

    D3D11_VIEWPORT low{};
    low.TopLeftX=jitterX;
    low.TopLeftY=jitterY;
    low.Width=static_cast<float>(DLSSRenderWidth());
    low.Height=static_cast<float>(DLSSRenderHeight());
    low.MinDepth=0.0f;
    low.MaxDepth=1.0f;
    g_originalRSSetViewports(ctx,1,&low);
}

static V19ViewmodelDrawScope V19BeforeIndexedDraw(ID3D11DeviceContext* ctx)
{
    V19ViewmodelDrawScope scope{};
    if (!ctx || !g_originalOMSetRenderTargets ||
        IsDLSSPostProcessFrame()) return scope;

    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);

    // All eligible routes require either viewmodel isolation or the late
    // native read-only phase. Skip COM state queries for ordinary world draws.
    if (!g_v19Viewmodel.isolateDepthWritingGeometry &&
        !(g_v19Viewmodel.lateWorldPhase &&
          g_v19Viewmodel.sawDepthDisabledComposite &&
          NativeScreenSpacePhaseActive(frame))) return scope;

    ctx->OMGetRenderTargets(1,&scope.rtv,&scope.originalDSV);
    const bool lowPair=
        ViewUsesTexture2D(scope.rtv,g_dlssWorldColorTexture) &&
        ViewUsesTexture2D(scope.originalDSV,g_dlssWorldDepthTexture);
    const bool nativePair=
        NativeScreenSpacePhaseActive(frame) &&
        ViewUsesTexture2D(scope.rtv,g_worldSceneColorTexture) &&
        ViewUsesTexture2D(scope.originalDSV,g_worldDepthTexture);

    const DrawDepthInfo& depthInfo = DrawStateDepth(ctx);

    // Once KEX enters its late world phase, read-only depth-tested geometry is
    // primarily decals/late surfaces.  During the native SSAO phase these
    // would otherwise be rasterized at output resolution and then reconstructed
    // back to low resolution, producing jitter-dependent edge flicker. Draw
    // them directly in the original DLSS render space instead.
    // Test switch: 0 leaves late read-only surfaces on KEX's own target.
    static const bool lateDirectLowRes = GetPrivateProfileIntW(
        L"DLSS.Features", L"LateSurfaceDirectLowRes", 1,
        HookIniPath().c_str()) != 0;
    // Once the weapon has started, only draws made with the weapon's own
    // projection are the weapon. Particles and other effects the game draws
    // after it (smoke, mist) used to be sent to the weapon's layer too,
    // where they only showed over the weapon itself: on frames where they
    // came after the weapon they vanished, which made smoke flicker.
    const bool weaponDraw =
        g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_viewmodelProjection &&
        g_viewmodelProjectionFrame == frame;
    bool lateReadOnlySurface=
        lateDirectLowRes &&
        nativePair &&
        g_v19Viewmodel.lateWorldPhase &&
        g_v19Viewmodel.sawDepthDisabledComposite &&
        depthInfo.zeroWrite &&
        !weaponDraw;
    // Blended world objects that also write depth (the spinning branch
    // emblems, for one) are drawn in the same late phase, before the
    // first-person weapon. Left on KEX's native target they only reach the
    // image through the ambient-occlusion transfer, which is not meant to
    // carry new surfaces and drops parts of them. Route them like the
    // read-only surfaces, writing the low-res world depth.
    const bool lateBlendedDepthCandidate=
        lateDirectLowRes &&
        nativePair &&
        g_v19Viewmodel.lateWorldPhase &&
        g_v19Viewmodel.sawDepthDisabledComposite &&
        depthInfo.writesDepth &&
        !weaponDraw;

    // Fog can disable depth testing (for example when inside its volume).
    // It still belongs on the same world target used by the shadow captures.
    const bool lateDepthDisabledCandidate = lateDirectLowRes && nativePair &&
        g_v19Viewmodel.lateWorldPhase && g_v19Viewmodel.sawDepthDisabledComposite &&
        !depthInfo.depthEnable && !weaponDraw;

    if (lateReadOnlySurface || lateBlendedDepthCandidate || lateDepthDisabledCandidate)
    {
        const DrawBlendInfo& blendInfo = DrawStateBlend(ctx);
        const bool alphaOver = blendInfo.blendEnable &&
            blendInfo.blendOp == D3D11_BLEND_OP_ADD &&
            blendInfo.destBlend == D3D11_BLEND_INV_SRC_ALPHA &&
            (blendInfo.srcBlend == D3D11_BLEND_SRC_ALPHA ||
             blendInfo.srcBlend == D3D11_BLEND_ONE);
        if (lateBlendedDepthCandidate && blendInfo.blendEnable)
        {
            SnapshotOpaqueDepth(ctx, frame); // Low-res depth is not bound yet.
            lateReadOnlySurface=true; // Same routing from here on.
        }
        if (lateDepthDisabledCandidate && blendInfo.blendEnable &&
            blendInfo.blendOp == D3D11_BLEND_OP_ADD &&
            (alphaOver || blendInfo.destBlend == D3D11_BLEND_ONE))
            lateReadOnlySurface=true;
        if (lateReadOnlySurface && alphaOver)
            PrepareNativeAOForTransparency(ctx,frame);
    }

    // The weapon on KEX's own world pair while the native screen-space phase
    // did not begin this frame: it still goes to the separate weapon layer.
    const bool nativeFallback=
        !nativePair && weaponDraw &&
        ViewUsesTexture2D(scope.rtv,g_worldSceneColorTexture) &&
        ViewUsesTexture2D(scope.originalDSV,g_worldDepthTexture);
    const bool nativeViewmodel=
        (nativePair || nativeFallback) && weaponDraw;

    const bool lowViewmodel=
        lowPair && weaponDraw;
    if ((nativePair || lowPair) && !nativeViewmodel && !lowViewmodel &&
        g_vmDiag.frame == frame && g_vmDiag.projectionCurrent &&
        depthInfo.hasState && depthInfo.writesDepth)
        ++g_vmDiag.notIsolated;

    if (!lateReadOnlySurface && !nativeViewmodel && !lowViewmodel)
    {
        if (scope.rtv) scope.rtv->Release();
        if (scope.originalDSV) scope.originalDSV->Release();
        scope.rtv=nullptr;
        scope.originalDSV=nullptr;
        return scope;
    }

    // Viewmodel writes use a separate D32 so world SSAO/depth can never hide
    // the weapon. Late read-only surfaces use the normal low-res world depth.
    ID3D11DepthStencilView* targetDSV=g_dlssWorldDepthDSV;
    if (nativeViewmodel || lowViewmodel)
    {
        if (!g_viewmodelDepthDSV)
        {
            if (scope.rtv) scope.rtv->Release();
            if (scope.originalDSV) scope.originalDSV->Release();
            scope.rtv=nullptr;
            scope.originalDSV=nullptr;
            return scope;
        }

        if (!g_v19Viewmodel.privateDepthCleared)
        {
            ctx->ClearDepthStencilView(g_viewmodelDepthDSV,
                D3D11_CLEAR_DEPTH,1.0f,0);
            g_v19Viewmodel.privateDepthCleared=true;
            g_viewmodelPrivateDepthFrame=frame;
            ContextLogEvery("*** V30_VIEWMODEL_PRIVATE_DEPTH_BEGIN Frame="+
                std::to_string(frame)+
                " WorldOrdinal="+std::to_string(g_dlssLowResDrawCount));
        }
        targetDSV=g_viewmodelDepthDSV;
        scope.viewmodel=true;
        ++g_vmDiag.isolated;
    }

    // Only divert when all composite resources are ready. Keep the existing
    // private depth/self-occlusion and classified KEX draw timing.
    const bool layerReady = scope.viewmodel && EnsureViewmodelLayer(ctx);
    if (scope.viewmodel && !g_v19Viewmodel.sawDepthDisabledComposite &&
        HitchLogEnabled())
    {
        static uint64_t s_noted = UINT64_MAX;
        if (s_noted != frame)
        {
            s_noted = frame;
            HitchProbe::Note("Frame=" + std::to_string(frame) +
                " VIEWMODEL Fallback isolation (no composite seen)" +
                " OnNativePair=" + std::to_string(nativeFallback ? 1 : 0) +
                " LayerReady=" + std::to_string(layerReady ? 1 : 0));
        }
    }
    if (nativeFallback && !layerReady)
    {
        // No output-size route to the private depth; leave the draw as is.
        if (scope.rtv) scope.rtv->Release();
        if (scope.originalDSV) scope.originalDSV->Release();
        scope=V19ViewmodelDrawScope{};
        return scope;
    }
    if (layerReady)
    {
        if (g_vmLayerFrame != frame)
        {
            // Unbind the source before copying. The background initializes
            // blend destinations; only private-depth covered pixels composite.
            g_originalOMSetRenderTargets(ctx,0,nullptr,nullptr);
            ctx->CopyResource(g_vmLayerColor,g_dlssWorldColorTexture);
            g_vmLayerFrame=frame;
        }
        V30SetDirectLowResViewport(ctx,scope);
        g_originalOMSetRenderTargets(ctx,1,&g_vmLayerRTV,targetDSV);
        scope.redirectedToLowRes=true;
        scope.separateViewmodel=true;
    }
    else if (nativePair)
    {
        if (!g_dlssWorldColorRTV || !targetDSV)
        {
            if (scope.rtv) scope.rtv->Release();
            if (scope.originalDSV) scope.originalDSV->Release();
            scope.rtv=nullptr;
            scope.originalDSV=nullptr;
            return scope;
        }

        V30SetDirectLowResViewport(ctx,scope);
        g_originalOMSetRenderTargets(ctx,1,&g_dlssWorldColorRTV,targetDSV);
        scope.redirectedToLowRes=true;
    }
    else
    {
        // Legacy low-res viewmodel isolation path.
        g_originalOMSetRenderTargets(ctx,1,&scope.rtv,targetDSV);
    }

    scope.active=true;
    scope.updatePreservedBase=
        !scope.separateViewmodel &&
        NativeScreenSpacePhaseActive(frame) &&
        g_nativeScreenLowBaseTexture &&
        g_dlssWorldColorTexture;

    static uint64_t s_v30RedirectLogs=0;
    if (++s_v30RedirectLogs<=24 || (s_v30RedirectLogs%600)==0)
    {
        ContextLog("*** V30 LATE COLOR DIRECT LOWRES Frame="+
            std::to_string(frame)+
            " Mode="+
            std::string(scope.viewmodel ? "VIEWMODEL" : "READONLY_SURFACE")+
            " NativePair="+std::to_string(nativePair?1:0));
    }
    return scope;
}

static void V19AfterIndexedDraw(ID3D11DeviceContext* ctx,
    V19ViewmodelDrawScope& scope)
{
    if (scope.active && ctx && g_originalOMSetRenderTargets)
    {
        // Restore KEX's native OM/viewport first so the low-res color is no
        // longer bound as an RTV when it becomes the CopyResource source.
        g_originalOMSetRenderTargets(ctx,1,&scope.rtv,scope.originalDSV);

        if (scope.redirectedToLowRes &&
            scope.viewportCount>0 &&
            g_originalRSSetViewports)
        {
            g_originalRSSetViewports(
                ctx,scope.viewportCount,scope.viewports);
        }

        // Preserve the newly rendered low-res decal/viewmodel in the exact
        // low-res base used by the native AO transfer. This avoids reconstructing
        // these high-frequency surfaces from the native jittered image.
        if (scope.updatePreservedBase &&
            g_nativeScreenLowBaseTexture &&
            g_dlssWorldColorTexture)
        {
            ctx->CopyResource(
                g_nativeScreenLowBaseTexture,
                g_dlssWorldColorTexture);
        }
    }
    if (scope.originalDSV) scope.originalDSV->Release();
    if (scope.rtv) scope.rtv->Release();
    scope=V19ViewmodelDrawScope{};
}
