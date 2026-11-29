// ContextHook/NativeDepthReplay.inl
// Replays depth-writing world draws into KEX's output-resolution depth so its
// SSAO sees exact geometry (the default when NativeDepthReconstruct=0).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// -------------------------------------------------------------------------
// Native full-resolution depth replay for KEX SSAO
// -------------------------------------------------------------------------
// The visible world is intentionally rasterized into the DLSS render-size
// color/depth pair.  KEX, however, performs its native lighting/SSAO setup by
// reading the ORIGINAL output-resolution D32 depth.  Upscaling the low-res D32
// can restore the effect, but it can never reproduce exact raster coverage and
// becomes visibly displaced around silhouettes when viewport jitter is active.
//
// Instead, duplicate only depth-writing world draws into the original D32 at
// output resolution.  We keep KEX's current VS/PS/material state (so alpha-test
// / clip behavior is preserved), bind no color RTV, remove the DLSS viewport
// jitter by converting the active low-res viewport back to output coordinates,
// issue the same draw once, then restore the low-res OM/viewport state before
// the real world pipeline continues.
//
// This costs an additional geometry/depth pass, but it gives KEX exactly the
// coordinate system its SSAO/depth pyramid was authored for and avoids any
// arbitrary pixel-offset calibration.

static ID3D11DepthStencilView* g_nativeFullResDepthReplayDSV = nullptr;
static ID3D11Texture2D* g_nativeFullResDepthReplaySource = nullptr;
static uint64_t g_nativeFullResDepthReplayFrame = UINT64_MAX;
static uint64_t g_nativeFullResDepthReplayClearFrame = UINT64_MAX;
static uint32_t g_nativeFullResDepthReplayCount = 0;
static thread_local bool g_insideNativeFullResDepthReplay = false;

static bool NativeFullResDepthReplayEnabled()
{
    static int cached = -1;
    if (cached >= 0)
        return cached != 0;

    // Reconstruction replaces the second geometry submission entirely.
    cached = !NativeDepthReconstructEnabled() && GetPrivateProfileIntW(
        L"DLSS.Features",
        L"NativeFullResDepthReplay",
        1,
        HookIniPath().c_str()) != 0 ? 1 : 0;

    ContextLog(std::string("*** NATIVE FULLRES DEPTH REPLAY Enabled=") +
        std::to_string(cached));
    return cached != 0;
}

static void ReleaseNativeFullResDepthReplayDSV()
{
    if (g_nativeFullResDepthReplayDSV)
    {
        g_nativeFullResDepthReplayDSV->Release();
        g_nativeFullResDepthReplayDSV = nullptr;
    }
    if (g_nativeFullResDepthReplaySource)
    {
        g_nativeFullResDepthReplaySource->Release();
        g_nativeFullResDepthReplaySource = nullptr;
    }
}

static bool EnsureNativeFullResDepthReplayDSV(ID3D11DeviceContext* context)
{
    if (!context || !g_worldDepthTexture)
        return false;

    if (g_nativeFullResDepthReplayDSV &&
        g_nativeFullResDepthReplaySource == g_worldDepthTexture)
        return true;

    ReleaseNativeFullResDepthReplayDSV();

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
        return false;

    D3D11_TEXTURE2D_DESC td{};
    g_worldDepthTexture->GetDesc(&td);
    if (td.Width != DLSSOutputWidth() ||
        td.Height != DLSSOutputHeight() ||
        td.Format != DXGI_FORMAT_R32_TYPELESS ||
        td.SampleDesc.Count != 1 ||
        (td.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0)
    {
        device->Release();
        return false;
    }

    D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
    vd.Format = DXGI_FORMAT_D32_FLOAT;
    vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipSlice = 0;

    const HRESULT hr = device->CreateDepthStencilView(
        g_worldDepthTexture, &vd, &g_nativeFullResDepthReplayDSV);
    device->Release();

    if (FAILED(hr) || !g_nativeFullResDepthReplayDSV)
    {
        ContextLog("*** NATIVE FULLRES DEPTH REPLAY DSV ERROR HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        ReleaseNativeFullResDepthReplayDSV();
        return false;
    }

    g_nativeFullResDepthReplaySource = g_worldDepthTexture;
    g_nativeFullResDepthReplaySource->AddRef();
    return true;
}

static bool NativeFullResDepthReplayReady(uint64_t frame)
{
    return NativeFullResDepthReplayEnabled() &&
        g_nativeFullResDepthReplayFrame == frame &&
        g_nativeFullResDepthReplayClearFrame == frame &&
        g_nativeFullResDepthReplayCount > 0;
}

static uint32_t NativeFullResDepthReplayCountForFrame(uint64_t frame)
{
    return g_nativeFullResDepthReplayFrame == frame
        ? g_nativeFullResDepthReplayCount
        : 0u;
}

struct NativeFullResDepthReplayScope
{
    bool active = false;
    ID3D11RenderTargetView* lowRTV = nullptr;
    ID3D11DepthStencilView* lowDSV = nullptr;
    UINT viewportCount = 0;
    D3D11_VIEWPORT lowViewports[
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
};

static NativeFullResDepthReplayScope BeginNativeFullResDepthReplay(
    ID3D11DeviceContext* context,
    const char* drawKind)
{
    NativeFullResDepthReplayScope scope{};

    if (!context ||
        !NativeFullResDepthReplayEnabled() ||
        g_insideNativeFullResDepthReplay ||
        g_insideHookPass ||
        !g_dlssLowResWorldTargetBound ||
        IsDLSSPostProcessFrame() ||
        g_v19Viewmodel.isolateDepthWritingGeometry ||
        !g_originalOMSetRenderTargets ||
        !g_originalRSSetViewports ||
        !g_originalClearDepthStencilView)
    {
        return scope;
    }

    // The actual low-resolution RTV+DSV pair and depth-write checks below
    // are the authoritative geometry-pass test.
    //
    // Replay only the proven low-resolution world color/depth pair.  This
    // automatically excludes the later lighting, AO, post, and viewmodel
    // targets even though they occur in the same Present frame.
    context->OMGetRenderTargets(1, &scope.lowRTV, &scope.lowDSV);
    const bool lowPair =
        ViewUsesTexture2D(scope.lowRTV, g_dlssWorldColorTexture) &&
        ViewUsesTexture2D(scope.lowDSV, g_dlssWorldDepthTexture);
    if (!lowPair)
    {
        if (scope.lowDSV) scope.lowDSV->Release();
        if (scope.lowRTV) scope.lowRTV->Release();
        scope.lowDSV = nullptr;
        scope.lowRTV = nullptr;
        return scope;
    }

    // Native depth only changes on depth-writing geometry draws.  Do not
    // duplicate lighting/fullscreen work that merely happens while the world
    // pair is still bound.
    ID3D11DepthStencilState* depthState = nullptr;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&depthState, &stencilRef);
    bool writesDepth = true; // Null state means the D3D11 default: depth write ON.
    if (depthState)
    {
        D3D11_DEPTH_STENCIL_DESC dd{};
        depthState->GetDesc(&dd);
        writesDepth = dd.DepthEnable &&
            dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
        depthState->Release();
    }
    if (!writesDepth)
    {
        scope.lowDSV->Release();
        scope.lowRTV->Release();
        scope.lowDSV = nullptr;
        scope.lowRTV = nullptr;
        return scope;
    }

    if (!EnsureNativeFullResDepthReplayDSV(context))
    {
        scope.lowDSV->Release();
        scope.lowRTV->Release();
        scope.lowDSV = nullptr;
        scope.lowRTV = nullptr;
        return scope;
    }

    scope.viewportCount =
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&scope.viewportCount, scope.lowViewports);
    if (scope.viewportCount == 0)
    {
        scope.lowDSV->Release();
        scope.lowRTV->Release();
        scope.lowDSV = nullptr;
        scope.lowRTV = nullptr;
        return scope;
    }

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    if (g_nativeFullResDepthReplayFrame != frame)
    {
        g_nativeFullResDepthReplayFrame = frame;
        g_nativeFullResDepthReplayCount = 0;
    }

    if (g_nativeFullResDepthReplayClearFrame != frame)
    {
        const float clearDepth =
            g_lastWorldDepthClearFrame == frame
                ? g_lastWorldDepthClearValue
                : 1.0f;

        // Bypass HookClearDepthStencilView: that hook intentionally redirects
        // the game's clear into the low-resolution DSV.
        g_originalClearDepthStencilView(
            context,
            g_nativeFullResDepthReplayDSV,
            D3D11_CLEAR_DEPTH,
            clearDepth,
            0);
        g_nativeFullResDepthReplayClearFrame = frame;
    }

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    GetDLSSViewportJitterForFrame(frame, &jitterX, &jitterY);

    const float scaleX =
        static_cast<float>(DLSSRenderWidth()) /
        static_cast<float>(DLSSOutputWidth());
    const float scaleY =
        static_cast<float>(DLSSRenderHeight()) /
        static_cast<float>(DLSSOutputHeight());

    D3D11_VIEWPORT fullViewports[
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};

    for (UINT i = 0; i < scope.viewportCount; ++i)
    {
        fullViewports[i] = scope.lowViewports[i];
        // Preserve the low-resolution raster phase in output-pixel units.
        // The native screen-space phase seeds its full-resolution color by
        // upscaling the jittered low-resolution world, so its companion native
        // depth must carry the same output-equivalent sub-pixel shift.
        if (NativeScreenSpacePhaseEnabled())
        {
            fullViewports[i].TopLeftX =
                scope.lowViewports[i].TopLeftX / scaleX;
            fullViewports[i].TopLeftY =
                scope.lowViewports[i].TopLeftY / scaleY;
        }
        else
        {
            fullViewports[i].TopLeftX =
                (scope.lowViewports[i].TopLeftX - jitterX) / scaleX;
            fullViewports[i].TopLeftY =
                (scope.lowViewports[i].TopLeftY - jitterY) / scaleY;
        }
        fullViewports[i].Width = scope.lowViewports[i].Width / scaleX;
        fullViewports[i].Height = scope.lowViewports[i].Height / scaleY;
    }

    g_insideNativeFullResDepthReplay = true;
    g_originalOMSetRenderTargets(
        context, 0, nullptr, g_nativeFullResDepthReplayDSV);
    g_originalRSSetViewports(
        context, scope.viewportCount, fullViewports);
    scope.active = true;

    static uint64_t s_beginLogs = 0;
    if (++s_beginLogs <= 8 || (s_beginLogs % 2400) == 0)
    {
        std::ostringstream ss;
        ss << "*** NATIVE FULLRES DEPTH REPLAY DRAW"
           << " Frame=" << frame
           << " Draw=" << (drawKind ? drawKind : "?")
           << " Number=" << (g_nativeFullResDepthReplayCount + 1)
           << " LowVP={" << scope.lowViewports[0].TopLeftX << ","
           << scope.lowViewports[0].TopLeftY << ","
           << scope.lowViewports[0].Width << "x"
           << scope.lowViewports[0].Height << "}"
           << " FullVP={" << fullViewports[0].TopLeftX << ","
           << fullViewports[0].TopLeftY << ","
           << fullViewports[0].Width << "x"
           << fullViewports[0].Height << "}"
           << " Jitter={" << jitterX << "," << jitterY << "}";
        ContextLog(ss.str());
    }

    return scope;
}

static void EndNativeFullResDepthReplay(
    ID3D11DeviceContext* context,
    NativeFullResDepthReplayScope& scope,
    bool drawExecuted)
{
    if (scope.active && context)
    {
        // Restore the low-resolution world pair and its exact jittered viewport
        // before returning to KEX.  No shader/material/input state was changed.
        g_originalOMSetRenderTargets(
            context, 1, &scope.lowRTV, scope.lowDSV);
        g_originalRSSetViewports(
            context, scope.viewportCount, scope.lowViewports);

        if (drawExecuted)
            ++g_nativeFullResDepthReplayCount;
    }

    g_insideNativeFullResDepthReplay = false;

    if (scope.lowDSV) scope.lowDSV->Release();
    if (scope.lowRTV) scope.lowRTV->Release();
    scope = NativeFullResDepthReplayScope{};
}

struct NativeDepthViewportFixState
{
    bool changed = false;
    D3D11_VIEWPORT previous{};
};

static bool NativeAOPyramidViewportFixEnabled()
{
    // The hybrid native screen-space phase restores KEX's own viewport
    // conventions.  The old V8 override must never be stacked on top of it.
    if (NativeScreenSpacePhaseEnabled())
        return false;

    static int cached = -1;
    if (cached >= 0)
        return cached != 0;

    cached = GetPrivateProfileIntW(
        L"DLSS.Features",
        L"NativeAOPyramidViewportFix",
        0,
        HookIniPath().c_str()) != 0 ? 1 : 0;

    ContextLog(std::string("*** NATIVE AO PYRAMID VIEWPORT FIX Enabled=") +
        std::to_string(cached));
    return cached != 0;
}

// Historical diagnostic only.  Native full-resolution captures prove that
// KEX intentionally runs the first depth/normal pyramid draw with a
// 2560x1440 viewport while RTV0 is 1280x720 and the scissor is 1280x720.
// Changing that viewport alters KEX's coordinate convention and displaces AO.
// Keep this experiment disabled by default; the production fix is the exact
// full-resolution geometry depth replay above.
static NativeDepthViewportFixState
MaybeCorrectNativeDepthConsumerViewport(
    ID3D11DeviceContext* context,
    const char* drawKind)
{
    NativeDepthViewportFixState state{};

    if (!context ||
        !NativeAOPyramidViewportFixEnabled() ||
        IsDLSSPostProcessFrame() ||
        !g_worldDepthTexture)
    {
        return state;
    }

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // Only operate after this frame's redirected world geometry exists.
    if (g_dlssWorldPairCapturedFrame != frame ||
        g_dlssLowResDrawFrame != frame ||
        g_dlssLowResDrawCount == 0)
    {
        return state;
    }

    ID3D11ShaderResourceView* ps0 = nullptr;
    context->PSGetShaderResources(0, 1, &ps0);
    const bool usesOriginalDepth =
        ps0 && ViewUsesTexture2D(ps0, g_worldDepthTexture);
    if (ps0)
        ps0->Release();

    if (!usesOriginalDepth)
        return state;

    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return state;

    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);

    ID3D11Texture2D* texture = nullptr;
    if (resource)
    {
        resource->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&texture));
        resource->Release();
    }

    D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
    rtv->GetDesc(&viewDesc);
    rtv->Release();

    if (!texture)
        return state;

    D3D11_TEXTURE2D_DESC textureDesc{};
    texture->GetDesc(&textureDesc);
    texture->Release();

    UINT mipSlice = 0;
    switch (viewDesc.ViewDimension)
    {
    case D3D11_RTV_DIMENSION_TEXTURE2D:
        mipSlice = viewDesc.Texture2D.MipSlice;
        break;
    case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
        mipSlice = viewDesc.Texture2DArray.MipSlice;
        break;
    default:
        // The known KEX depth-pyramid targets are non-MSAA Texture2D/array.
        return state;
    }

    const UINT targetWidth =
        (std::max)(1u, textureDesc.Width >> mipSlice);
    const UINT targetHeight =
        (std::max)(1u, textureDesc.Height >> mipSlice);

    // The observed KEX depth-pyramid resource is R16_FLOAT (format 54).
    // Restrict the repair to that chain so bloom/color downsample targets are
    // never affected by this SSAO-specific correction.
    if (textureDesc.Format != DXGI_FORMAT_R16_FLOAT)
        return state;

    // Do not touch the full-resolution world target or any tiny utility
    // texture that does not share the output aspect ratio.
    if (targetWidth >= DLSSOutputWidth() ||
        targetHeight >= DLSSOutputHeight() ||
        targetWidth < 64u ||
        targetHeight < 64u)
    {
        return state;
    }

    const float targetAspect =
        static_cast<float>(targetWidth) /
        static_cast<float>(targetHeight);
    const float outputAspect =
        static_cast<float>(DLSSOutputWidth()) /
        static_cast<float>(DLSSOutputHeight());

    if (std::fabs(targetAspect - outputAspect) > 0.02f)
        return state;

    UINT viewportCount = 1;
    D3D11_VIEWPORT viewport{};
    context->RSGetViewports(&viewportCount, &viewport);
    if (viewportCount != 1)
        return state;

    // The broken state is characteristically output-sized (or otherwise
    // larger than the actual target).  Correcting only that mismatch avoids
    // altering later 640x360 / 320x180 pyramid passes that KEX already sets.
    if (viewport.Width <= static_cast<float>(targetWidth) + 0.5f &&
        viewport.Height <= static_cast<float>(targetHeight) + 0.5f)
    {
        return state;
    }

    state.previous = viewport;

    D3D11_VIEWPORT corrected = viewport;
    corrected.TopLeftX = 0.0f;
    corrected.TopLeftY = 0.0f;
    corrected.Width = static_cast<float>(targetWidth);
    corrected.Height = static_cast<float>(targetHeight);

    g_originalRSSetViewports(context, 1, &corrected);
    state.changed = true;

    static uint64_t s_fixLogCount = 0;
    ++s_fixLogCount;
    if (s_fixLogCount <= 16 || (s_fixLogCount % 600) == 0)
    {
        std::ostringstream ss;
        ss << "*** NATIVE AO VIEWPORT CORRECTED"
           << " Frame=" << frame
           << " Draw=" << (drawKind ? drawKind : "?")
           << " Old={" << viewport.TopLeftX << ","
           << viewport.TopLeftY << ","
           << viewport.Width << "x" << viewport.Height << "}"
           << " New={0,0,"
           << targetWidth << "x" << targetHeight << "}"
           << " Mip=" << mipSlice
           << " Format=" << static_cast<unsigned int>(textureDesc.Format);
        ContextLog(ss.str());
    }

    return state;
}

static void RestoreNativeDepthConsumerViewport(
    ID3D11DeviceContext* context,
    const NativeDepthViewportFixState& state)
{
    if (context && state.changed)
        g_originalRSSetViewports(context, 1, &state.previous);
}
