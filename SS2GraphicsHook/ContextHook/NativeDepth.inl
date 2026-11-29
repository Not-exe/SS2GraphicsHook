// ContextHook/NativeDepth.inl
// Rebuilds KEX's output-resolution depth from the render-size depth for the
// game's own SSAO ([DLSS.Features] NativeDepthReconstruct=1).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Frame whose world depth was last copied or rebuilt into KEX's native D32.
static uint64_t g_nativeDepthCopyFrame = UINT64_MAX;

struct DepthCopybackResources
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11DepthStencilState* depthState = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11DeviceContext* deferred = nullptr;
    bool initAttempted = false;
};
static DepthCopybackResources g_depthCopyback{};

static void ReleaseDepthCopybackResources()
{
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(g_depthCopyback.vs);
    drop(g_depthCopyback.ps);
    drop(g_depthCopyback.depthState);
    drop(g_depthCopyback.raster);
    drop(g_depthCopyback.constants);
    drop(g_depthCopyback.deferred);
    g_depthCopyback.initAttempted = false;
}


// Render a full-screen triangle that writes SV_Depth to the ORIGINAL D32_FLOAT
// depth resource. Recorded on a private deferred context and executed with
// RestoreContextState=TRUE, preserving the game's immediate pipeline state.
// Nearest point reconstruction is deliberately an A/B test: it cannot recover
// high-frequency geometry and is NOT a production-quality depth upscaler.
static bool NativeScreenSpacePhaseEnabled();

// True once the native D32 holds this frame's world depth, from either the
// geometry replay or the single-pass reconstruction.
static bool NativeDepthReadyForFrame(uint64_t frame)
{
    return NativeFullResDepthReplayReady(frame) ||
        (NativeDepthReconstructEnabled() &&
         g_nativeDepthCopyFrame == frame);
}

static bool CopyWorldDepthToNative(ID3D11DeviceContext* immediate, uint64_t frame)
{
    // Runtime escape hatch for A/B testing. NativeDepthRestore is the new
    // name; PostFXDepthRestore remains a compatibility fallback for existing
    // INI files from the earlier post-only experiment.
    static int enabled=-1;
    if (enabled < 0)
    {
        const int legacy=GetPrivateProfileIntW(
            L"DLSS.Features", L"PostFXDepthRestore", 1,
            HookIniPath().c_str());
        enabled=GetPrivateProfileIntW(
            L"DLSS.Features", L"NativeDepthRestore", legacy,
            HookIniPath().c_str()) != 0 ? 1 : 0;
        ContextLog(std::string("*** DLSS NATIVE DEPTH RESTORE Enabled=")+
            std::to_string(enabled));
    }
    if (!enabled) return false;

    // Prefer the exact full-resolution geometry replay when it is available.
    // Resampling the jittered DLSS depth is only a fallback; even a correct
    // point upscale cannot reproduce native raster coverage at silhouettes.
    if (NativeFullResDepthReplayReady(frame))
    {
        g_nativeDepthCopyFrame = frame;
        static uint64_t s_replayPreferredLogs = 0;
        if (++s_replayPreferredLogs <= 12 || (s_replayPreferredLogs % 600) == 0)
            ContextLog("*** DEPTH COPYBACK SKIPPED Frame=" +
                std::to_string(frame) +
                " Reason=NATIVE_FULLRES_DEPTH_REPLAY Replayed=" +
                std::to_string(NativeFullResDepthReplayCountForFrame(frame)));
        return true;
    }

    const bool lowResWorldReady =
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0;
    const bool postPhase = IsDLSSPostProcessFrame();

    if (!immediate || !g_worldDepthTexture || !g_dlssWorldDepthSRV ||
        !g_dlssWorldDepthTexture || (!lowResWorldReady && !postPhase))
        return false;
    if (g_nativeDepthCopyFrame == frame) return true;
    ID3D11Device* device=nullptr;
    immediate->GetDevice(&device);
    if (!device) return false;
    D3D11_TEXTURE2D_DESC dst{},src{};
    g_worldDepthTexture->GetDesc(&dst);
    g_dlssWorldDepthTexture->GetDesc(&src);
    if (dst.Width!=DLSSOutputWidth() || dst.Height!=DLSSOutputHeight() || dst.Format!=DXGI_FORMAT_R32_TYPELESS ||
        dst.SampleDesc.Count!=1 || (dst.BindFlags & D3D11_BIND_DEPTH_STENCIL)==0 ||
        src.Width!=DLSSRenderWidth() || src.Height!=DLSSRenderHeight() || src.Format!=DXGI_FORMAT_R32_TYPELESS)
    {
        ContextLog("*** DEPTH COPYBACK SKIP incompatible original/lowres D32 dimensions or format");
        device->Release(); return false;
    }
    auto& vs = g_depthCopyback.vs;
    auto& ps = g_depthCopyback.ps;
    auto& depthState = g_depthCopyback.depthState;
    auto& raster = g_depthCopyback.raster;
    auto& constants = g_depthCopyback.constants;
    auto& deferred = g_depthCopyback.deferred;
    auto& initAttempted = g_depthCopyback.initAttempted;
    if (!initAttempted)
    {
        initAttempted=true;
        HMODULE compiler=LoadLibraryW(L"d3dcompiler_47.dll");
        if (!compiler) { ContextLog("*** DEPTH COPYBACK ERROR d3dcompiler_47.dll unavailable"); }
        else
        {
            auto compile=reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler,"D3DCompile"));
            if (!compile) ContextLog("*** DEPTH COPYBACK ERROR D3DCompile export missing");
            else
            {
                const char* vsSource=R"HLSL(
struct VOut { float4 pos : SV_Position; };
VOut main(uint id : SV_VertexID) {
    VOut o;
    float2 p = id == 0 ? float2(-1,1) : id == 1 ? float2(3,1) : float2(-1,-3);
    o.pos=float4(p,0,1); return o;
})HLSL";
                const char* psSource=R"HLSL(
Texture2D<float> lowDepth : register(t0);
cbuffer DepthCopybackConstants : register(b0)
{
    float2 SourceSize;
    float2 DestinationSize;
    float2 SourceJitter;
    float PlaneReconstruct;
    float Padding;
};
float main(float4 p : SV_Position) : SV_Depth
{
    // SV_Position is already at destination pixel centers. Point reconstruction
    // is intentional: interpolating hardware depth across a silhouette invents
    // surfaces and creates AO halos. The world was rasterized through a
    // fractionally shifted low-resolution viewport, so sample that shifted
    // location to reconstruct depth in KEX's unjittered output coordinates.
    // SV_Position.xy is already expressed at destination pixel centers.
    // Mapping that continuous raster coordinate directly into source pixel
    // space is the correct center mapping.  Do not subtract/re-add 0.5 here:
    // at a non-integer SR ratio that introduces a constant fractional bias.
    // SourceJitter is the actual fractional low-res viewport origin, so the
    // same world point appears at scaledOutput + jitter in the source raster.
    float2 sourcePixel =
        p.xy * SourceSize / DestinationSize + SourceJitter;
    int2 maxXY = int2(SourceSize) - 1;
    int2 xy = clamp(int2(floor(sourcePixel)), int2(0, 0), maxXY);
    float center = lowDepth.Load(int3(xy, 0));
    if (PlaneReconstruct < 0.5 || center >= 0.999999)
        return center;

    // Hardware depth (z/w) is an affine function of screen position across a
    // planar surface. Extend the nearest sample along its own surface plane to
    // the exact destination position instead of repeating it: flat surfaces
    // then get the depth native rasterization would have produced, without
    // the stair steps of a point upscale. Per axis, use the one-sided
    // difference with the smaller magnitude so a silhouette never contributes
    // its depth jump to the slope.
    float left  = lowDepth.Load(int3(max(xy.x - 1, 0), xy.y, 0));
    float right = lowDepth.Load(int3(min(xy.x + 1, maxXY.x), xy.y, 0));
    float up    = lowDepth.Load(int3(xy.x, max(xy.y - 1, 0), 0));
    float down  = lowDepth.Load(int3(xy.x, min(xy.y + 1, maxXY.y), 0));
    float gl = center - left;
    float gr = right - center;
    float gu = center - up;
    float gd = down - center;
    float gx = abs(gl) < abs(gr) ? gl : gr;
    float gy = abs(gu) < abs(gd) ? gu : gd;
    // At the image border one neighbour is the clamped centre itself.
    if (xy.x == 0) gx = gr;
    if (xy.x == maxXY.x) gx = gl;
    if (xy.y == 0) gy = gd;
    if (xy.y == maxXY.y) gy = gu;
    float2 offset = clamp(sourcePixel - (float2(xy) + 0.5), -0.5, 0.5);
    return saturate(center + gx * offset.x + gy * offset.y);
})HLSL";
                ID3DBlob* vb=nullptr; ID3DBlob* pb=nullptr; ID3DBlob* err=nullptr;
                HRESULT hr=compile(vsSource,strlen(vsSource),nullptr,nullptr,nullptr,
                    "main","vs_5_0",0,0,&vb,&err);
                if (FAILED(hr) && err) ContextLog(std::string("*** DEPTH COPYBACK VS COMPILE ERROR ")+
                    std::string((const char*)err->GetBufferPointer(),err->GetBufferSize()));
                if (err) {err->Release();err=nullptr;}
                if (SUCCEEDED(hr)) hr=compile(psSource,strlen(psSource),nullptr,nullptr,nullptr,
                    "main","ps_5_0",0,0,&pb,&err);
                if (FAILED(hr) && err) ContextLog(std::string("*** DEPTH COPYBACK PS COMPILE ERROR ")+
                    std::string((const char*)err->GetBufferPointer(),err->GetBufferSize()));
                if (err) err->Release();
                if (SUCCEEDED(hr) && vb && pb)
                {
                    hr=device->CreateVertexShader(vb->GetBufferPointer(),vb->GetBufferSize(),nullptr,&vs);
                    if (SUCCEEDED(hr)) hr=device->CreatePixelShader(pb->GetBufferPointer(),pb->GetBufferSize(),nullptr,&ps);
                    D3D11_DEPTH_STENCIL_DESC dd{};
                    dd.DepthEnable=TRUE; dd.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ALL;
                    dd.DepthFunc=D3D11_COMPARISON_ALWAYS; dd.StencilEnable=FALSE;
                    if (SUCCEEDED(hr)) hr=device->CreateDepthStencilState(&dd,&depthState);
                    D3D11_RASTERIZER_DESC rd{};
                    rd.FillMode=D3D11_FILL_SOLID; rd.CullMode=D3D11_CULL_NONE;
                    rd.DepthClipEnable=TRUE; rd.ScissorEnable=FALSE;
                    if (SUCCEEDED(hr)) hr=device->CreateRasterizerState(&rd,&raster);
                    D3D11_BUFFER_DESC cbd{};
                    cbd.ByteWidth=32;
                    cbd.Usage=D3D11_USAGE_DYNAMIC;
                    cbd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
                    cbd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
                    if (SUCCEEDED(hr)) hr=device->CreateBuffer(&cbd,nullptr,&constants);
                    if (SUCCEEDED(hr)) hr=device->CreateDeferredContext(0,&deferred);
                    if (FAILED(hr)) ContextLog("*** DEPTH COPYBACK ERROR shader/state/buffer/deferred creation failed HRESULT="+
                        std::to_string(static_cast<unsigned int>(hr)));
                }
                if (vb) vb->Release(); if (pb) pb->Release();
            }
        }
        ContextLog(std::string("*** DEPTH COPYBACK INIT Ready=")+
            std::to_string(vs && ps && depthState && raster && constants && deferred));
    }
    if (!vs || !ps || !depthState || !raster || !constants || !deferred)
    { device->Release(); return false; }
    ID3D11DepthStencilView* dstDSV=nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
    vd.Format=DXGI_FORMAT_D32_FLOAT;
    vd.ViewDimension=D3D11_DSV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipSlice=0;
    HRESULT hr=device->CreateDepthStencilView(g_worldDepthTexture,&vd,&dstDSV);
    if (FAILED(hr) || !dstDSV)
    {
        ContextLog("*** DEPTH COPYBACK ERROR create original DSV HRESULT="+
            std::to_string(static_cast<unsigned int>(hr)));
        device->Release(); return false;
    }
    const bool reconstruct = NativeDepthReconstructEnabled();
    float jitterX=0.0f, jitterY=0.0f;
    // The native screen-space phase expects native depth in the SAME raster
    // phase as the low-resolution world (the geometry replay scales the
    // jittered low-res viewport by Output/Render, and the colour seed and AO
    // transfer are written against that convention). Reconstruction feeding
    // that phase must therefore not remove the jitter. The legacy fallback
    // keeps its original jitter-compensated mapping.
    const bool phaseLocked = reconstruct && NativeScreenSpacePhaseEnabled();
    if (!phaseLocked &&
        g_currentWorldJitter.valid && g_currentWorldJitter.frame==frame)
    {
        jitterX=g_currentWorldJitter.renderPixelsX;
        jitterY=g_currentWorldJitter.renderPixelsY;
    }
    struct DepthCopybackConstantsCPU
    {
        float sourceSize[2];
        float destinationSize[2];
        float sourceJitter[2];
        float padding[2];
    } cb = {
        { static_cast<float>(src.Width), static_cast<float>(src.Height) },
        { static_cast<float>(dst.Width), static_cast<float>(dst.Height) },
        { jitterX, jitterY },
        { reconstruct ? 1.0f : 0.0f, 0.0f }
    };
    deferred->ClearState();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr=deferred->Map(constants,0,D3D11_MAP_WRITE_DISCARD,0,&mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        ContextLog("*** DEPTH COPYBACK ERROR map constants HRESULT="+
            std::to_string(static_cast<unsigned int>(hr)));
        dstDSV->Release();
        device->Release();
        return false;
    }
    std::memcpy(mapped.pData,&cb,sizeof(cb));
    deferred->Unmap(constants,0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX=0;vp.TopLeftY=0;vp.Width=static_cast<float>(dst.Width);vp.Height=static_cast<float>(dst.Height);
    vp.MinDepth=0;vp.MaxDepth=1;
    deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred->IASetInputLayout(nullptr);
    deferred->VSSetShader(vs,nullptr,0);
    deferred->PSSetShader(ps,nullptr,0);
    deferred->GSSetShader(nullptr,nullptr,0);
    deferred->HSSetShader(nullptr,nullptr,0);
    deferred->DSSetShader(nullptr,nullptr,0);
    deferred->RSSetViewports(1,&vp);
    deferred->RSSetState(raster);
    deferred->OMSetDepthStencilState(depthState,0);
    deferred->OMSetRenderTargets(0,nullptr,dstDSV);
    deferred->PSSetConstantBuffers(0,1,&constants);
    ID3D11ShaderResourceView* input=g_dlssWorldDepthSRV;
    deferred->PSSetShaderResources(0,1,&input);
    deferred->Draw(3,0);
    ID3D11ShaderResourceView* nullInput=nullptr;
    deferred->PSSetShaderResources(0,1,&nullInput);
    deferred->OMSetRenderTargets(0,nullptr,nullptr);
    ID3D11CommandList* cmd=nullptr;
    hr=deferred->FinishCommandList(FALSE,&cmd);
    if (SUCCEEDED(hr) && cmd)
    {
        if (g_originalExecuteCommandList)
            g_originalExecuteCommandList(immediate,cmd,TRUE);
        else
            immediate->ExecuteCommandList(cmd,TRUE);
        // Mark the frame only after the restore has actually executed. If an
        // early attempt fails, the later post handoff is still allowed to retry.
        g_nativeDepthCopyFrame=frame;
        ContextLogEvery("*** DEPTH COPYBACK EXECUTED Frame="+std::to_string(frame)+
            " Phase="+std::string(postPhase ? "POST" : "EARLY")+
            " Source="+std::to_string(src.Width)+"x"+std::to_string(src.Height)+
            " Destination="+std::to_string(dst.Width)+"x"+std::to_string(dst.Height)+
            " Jitter={"+std::to_string(jitterX)+","+std::to_string(jitterY)+"}"+
            " Filter="+std::string(reconstruct ? "PLANE" : "POINT")+
            " PhaseLocked="+std::to_string(phaseLocked ? 1 : 0)+
            " StateRestore=TRUE OriginalDepth="+
            std::to_string(reinterpret_cast<uintptr_t>(g_worldDepthTexture)));
        cmd->Release();
    }
    else ContextLog("*** DEPTH COPYBACK ERROR FinishCommandList HRESULT="+
        std::to_string(static_cast<unsigned int>(hr)));
    dstDSV->Release();
    device->Release();
    return SUCCEEDED(hr);
}


static bool NativeScreenSpacePhaseActive(uint64_t frame);

// Single-submission mode keeps KEX's native D32 current by rebuilding it from
// the low-resolution depth whenever geometry has been drawn since the last
// rebuild and something is about to read it. The geometry replay kept the
// native depth populated continuously, so every reader saw this frame's
// depth no matter how it reached the texture. A rebuild tied to one PS bind
// would let earlier readers (compute/other-stage binds, copies, bindings
// that persist from the previous frame) sample the previous frame's depth.
static uint64_t g_nativeDepthReconstructFrame = UINT64_MAX;
static uint64_t g_nativeDepthReconstructDraws = 0;

static bool NativeDepthReconstructPending(uint64_t frame)
{
    return NativeDepthReconstructEnabled() &&
        !IsDLSSPostProcessFrame() &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        !(g_nativeDepthReconstructFrame == frame &&
          g_nativeDepthReconstructDraws == g_dlssLowResDrawCount);
}

static bool EnsureNativeDepthReconstructed(
    ID3D11DeviceContext* context,
    uint64_t frame,
    const char* trigger)
{
    static bool s_inside = false;
    if (s_inside || !context || !NativeDepthReconstructPending(frame) ||
        NativeScreenSpacePhaseActive(frame))
        return false;

    s_inside = true;
    const uint64_t draws = g_dlssLowResDrawCount;
    // Allow more than one rebuild per frame: geometry drawn after an earlier
    // rebuild must reach the native depth too.
    g_nativeDepthCopyFrame = UINT64_MAX;
    const bool rebuilt = CopyWorldDepthToNative(context, frame);
    if (rebuilt)
    {
        g_nativeDepthReconstructFrame = frame;
        g_nativeDepthReconstructDraws = draws;
    }
    s_inside = false;

    static uint64_t s_reconstructLogs = 0;
    if (++s_reconstructLogs <= 24 || (s_reconstructLogs % 600) == 0)
        ContextLog(std::string("*** NATIVE DEPTH RECONSTRUCT Frame=") +
            std::to_string(frame) + " Trigger=" + (trigger ? trigger : "?") +
            " WorldDraws=" + std::to_string(draws) + " Executed=" +
            std::to_string(rebuilt ? 1 : 0));
    return rebuilt;
}

// Rebuild before a shader stage binds KEX's original depth.
static void NativeDepthReconstructOnSRVBind(
    ID3D11DeviceContext* context,
    const char* stage,
    UINT count,
    ID3D11ShaderResourceView* const* views)
{
    if (!views || !g_worldDepthTexture)
        return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (!NativeDepthReconstructPending(frame))
        return;
    for (UINT i = 0; i < count; ++i)
    {
        if (ViewUsesTexture2D(views[i], g_worldDepthTexture))
        {
            EnsureNativeDepthReconstructed(context, frame, stage);
            return;
        }
    }
}
