// ContextHook/RenderSizeWorld.inl
// Redirects the world pass into the upscaler's render-size color and depth
// targets (and a private weapon depth), with the jittered viewport.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// DLSS native low-resolution world-render redirection.
// KEX still owns its original output-resolution world textures/views. We
// redirect only the proven world pass into the NGX-selected render resolution.
// Post-processing and UI remain at output resolution.
// ---------------------------------------------------------
static UINT DLSSOutputWidth() { return ss2ngx::GetOutputWidth(); }
static UINT DLSSOutputHeight() { return ss2ngx::GetOutputHeight(); }
static UINT DLSSRenderWidth() { return ss2ngx::GetRenderWidth(); }
static UINT DLSSRenderHeight() { return ss2ngx::GetRenderHeight(); }
static UINT DLSSBloomWidth() { return (std::max)(1u, DLSSOutputWidth() / 2u); }
static UINT DLSSBloomHeight() { return (std::max)(1u, DLSSOutputHeight() / 2u); }

static ID3D11Texture2D* g_dlssWorldColorTexture = nullptr;
static ID3D11RenderTargetView* g_dlssWorldColorRTV = nullptr;
static ID3D11ShaderResourceView* g_dlssWorldColorSRV = nullptr;

static ID3D11Texture2D* g_dlssWorldDepthTexture = nullptr;
static ID3D11DepthStencilView* g_dlssWorldDepthDSV = nullptr;
static ID3D11ShaderResourceView* g_dlssWorldDepthSRV = nullptr;
static ID3D11Texture2D* g_viewmodelDepthTexture = nullptr;
static ID3D11DepthStencilView* g_viewmodelDepthDSV = nullptr;
static ID3D11ShaderResourceView* g_viewmodelDepthSRV = nullptr;
// The render-resolution world depth as it was before the first see-through
// surface that writes depth (glass cases, panes) was drawn this frame.
static ID3D11Texture2D* g_opaqueDepthTexture = nullptr;
static ID3D11ShaderResourceView* g_opaqueDepthSRV = nullptr;
static ID3D11DepthStencilView* g_opaqueDepthDSV = nullptr;
static uint64_t g_opaqueDepthFrame = UINT64_MAX;
static uint64_t g_viewmodelPrivateDepthFrame = UINT64_MAX;

static bool g_dlssLowResWorldTargetBound = false;
static bool g_dlssLowResWorldTargetsReady = false;
// Once KEX begins reading the finished world, all subsequent OM binds,
// clears and viewport changes must use the ORIGINAL KEX targets for this frame.
// Diagnostic: detect whether KEX unbinds the copied-back world SRV when it
// subsequently binds that same texture as an RTV, and inspect the next draw.
static uint64_t g_dlssPostProcessFrame = UINT64_MAX;
static bool IsDLSSPostProcessFrame()
{
    return g_dlssPostProcessFrame ==
        g_frame.load(std::memory_order_relaxed);
}
// Our own viewport calls must not pass through the world-viewport scaler twice.
static thread_local bool g_insideDLSSViewportSet = false;
static uint64_t g_dlssWorldPairCapturedFrame = UINT64_MAX;
static uint64_t g_dlssWorldInitializedFrame = UINT64_MAX;
static uint64_t g_dlssLowResDrawFrame = UINT64_MAX;
static uint64_t g_dlssLowResDrawCount = 0;
static uint64_t g_lastWorldDepthClearFrame = UINT64_MAX;
static FLOAT g_lastWorldDepthClearValue = 1.0f;
static uint64_t g_lastWorldColorClearFrame = UINT64_MAX;
static FLOAT g_lastWorldColorClearValue[4] = { 0.f, 0.f, 0.f, 1.f };

static D3D11_VIEWPORT
g_preLowResWorldViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
static UINT g_preLowResWorldViewportCount = 0;
static bool g_havePreLowResWorldViewports = false;

// Address of the resource behind a view, for identity comparison only.
// The view holds its resource alive, so the temporary reference added by
// GetResource can be dropped before comparing. A D3D11 texture or buffer
// exposes ID3D11Resource on the same interface pointer as its concrete type
// (single inheritance), so no QueryInterface is needed to compare identity.
// These tests run for every view on every bind and several times per draw.
static ID3D11Resource* ViewResourceIdentity(ID3D11View* view)
{
    if (!view)
        return nullptr;

    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);

    if (resource)
        resource->Release();

    return resource;
}

// Describes a resource when it is a buffer and returns it as a borrowed
// ID3D11Buffer (no reference added); returns null for textures.
static ID3D11Buffer* ResourceAsBuffer(
    ID3D11Resource* resource,
    D3D11_BUFFER_DESC* desc)
{
    if (!resource)
        return nullptr;

    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);

    if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
        return nullptr;

    ID3D11Buffer* buffer = static_cast<ID3D11Buffer*>(resource);
    buffer->GetDesc(desc);
    return buffer;
}

static bool ResourceIsBuffer(ID3D11Resource* resource)
{
    if (!resource)
        return false;

    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    return dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
}

static bool ViewUsesTexture2D(
    ID3D11View* view,
    ID3D11Texture2D* expectedTexture)
{
    if (!view || !expectedTexture)
        return false;

    return ViewResourceIdentity(view) == expectedTexture;
}


static void ReleaseViewmodelLayer();
static void ResetNativeAOTransparencyBoundary();

static void ReleaseDLSSLowResWorldTargets()
{
    ReleaseViewmodelLayer();
    ResetNativeAOTransparencyBoundary();
    if (g_opaqueDepthSRV) { g_opaqueDepthSRV->Release(); g_opaqueDepthSRV = nullptr; }
    if (g_opaqueDepthDSV) { g_opaqueDepthDSV->Release(); g_opaqueDepthDSV = nullptr; }
    if (g_opaqueDepthTexture) { g_opaqueDepthTexture->Release(); g_opaqueDepthTexture = nullptr; }
    g_opaqueDepthFrame = UINT64_MAX;
    if (g_viewmodelDepthSRV)
    {
        g_viewmodelDepthSRV->Release();
        g_viewmodelDepthSRV = nullptr;
    }
    if (g_viewmodelDepthDSV)
    {
        g_viewmodelDepthDSV->Release();
        g_viewmodelDepthDSV = nullptr;
    }

    if (g_viewmodelDepthTexture)
    {
        g_viewmodelDepthTexture->Release();
        g_viewmodelDepthTexture = nullptr;
    }

    if (g_dlssWorldDepthSRV)
    {
        g_dlssWorldDepthSRV->Release();
        g_dlssWorldDepthSRV = nullptr;
    }

    if (g_dlssWorldDepthDSV)
    {
        g_dlssWorldDepthDSV->Release();
        g_dlssWorldDepthDSV = nullptr;
    }

    if (g_dlssWorldDepthTexture)
    {
        g_dlssWorldDepthTexture->Release();
        g_dlssWorldDepthTexture = nullptr;
    }

    if (g_dlssWorldColorSRV)
    {
        g_dlssWorldColorSRV->Release();
        g_dlssWorldColorSRV = nullptr;
    }

    if (g_dlssWorldColorRTV)
    {
        g_dlssWorldColorRTV->Release();
        g_dlssWorldColorRTV = nullptr;
    }

    if (g_dlssWorldColorTexture)
    {
        g_dlssWorldColorTexture->Release();
        g_dlssWorldColorTexture = nullptr;
    }

    g_dlssLowResWorldTargetsReady = false;
    g_dlssLowResWorldTargetBound = false;
    g_dlssWorldInitializedFrame = UINT64_MAX;
}

// Set when the world kept being moved to the render-size targets but never
// reached the upscaler (see CheckWorldHandoff in Present.inl): the game then
// renders as normal instead of showing a black 3D view.
static bool g_worldRedirectDisabled = false;
// Last frame a world target bind was moved to the render-size targets.
static uint64_t g_worldRedirectFrame = UINT64_MAX;

static bool EnsureDLSSLowResWorldTargets(
    ID3D11DeviceContext* context)
{
    if (!context ||
        !g_worldSceneColorTexture ||
        !g_worldDepthTexture)
    {
        return false;
    }

    if (g_worldRedirectDisabled)
    {
        if (g_dlssLowResWorldTargetsReady)
            ReleaseDLSSLowResWorldTargets();
        return false;
    }

    // Only move the world to the render-size targets while an upscaler is
    // ready to bring it back. Without one (it failed to start, or no
    // DLSS/FSR 2 on this PC) the game renders as it normally would; the
    // hook's world effects then stay off instead of the 3D view going black.
    if (!ss2ngx::IsFeatureReady())
    {
        static bool s_logged = false;
        if (!s_logged)
        {
            ContextLog("[UPSCALING] No upscaler ready; the world renders at"
                " the game's own resolution without the hook's world effects.");
            s_logged = true;
        }
        if (g_dlssLowResWorldTargetsReady)
            ReleaseDLSSLowResWorldTargets();
        return false;
    }

    if (g_dlssLowResWorldTargetsReady &&
        g_dlssWorldColorTexture &&
        g_dlssWorldDepthTexture)
    {
        D3D11_TEXTURE2D_DESC currentColor{};
        D3D11_TEXTURE2D_DESC currentDepth{};
        g_dlssWorldColorTexture->GetDesc(&currentColor);
        g_dlssWorldDepthTexture->GetDesc(&currentDepth);
        if (currentColor.Width == DLSSRenderWidth() &&
            currentColor.Height == DLSSRenderHeight() &&
            currentDepth.Width == DLSSRenderWidth() &&
            currentDepth.Height == DLSSRenderHeight())
            return true;

        ContextLog("*** DLSS WORLD TARGET SIZE CHANGED Old=" +
            std::to_string(currentColor.Width) + "x" +
            std::to_string(currentColor.Height) + " New=" +
            std::to_string(DLSSRenderWidth()) + "x" +
            std::to_string(DLSSRenderHeight()) + " Output=" +
            std::to_string(DLSSOutputWidth()) + "x" +
            std::to_string(DLSSOutputHeight()));
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);

    if (!device)
        return false;

    ReleaseDLSSLowResWorldTargets();

    D3D11_TEXTURE2D_DESC sourceColorDesc{};
    D3D11_TEXTURE2D_DESC sourceDepthDesc{};

    g_worldSceneColorTexture->GetDesc(&sourceColorDesc);
    g_worldDepthTexture->GetDesc(&sourceDepthDesc);

    D3D11_TEXTURE2D_DESC colorDesc{};
    colorDesc.Width = DLSSRenderWidth();
    colorDesc.Height = DLSSRenderHeight();
    colorDesc.MipLevels = 1;
    colorDesc.ArraySize = 1;
    colorDesc.Format = sourceColorDesc.Format;
    colorDesc.SampleDesc.Count = 1;
    colorDesc.SampleDesc.Quality = 0;
    colorDesc.Usage = D3D11_USAGE_DEFAULT;
    colorDesc.BindFlags =
        D3D11_BIND_RENDER_TARGET |
        D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr =
        device->CreateTexture2D(
            &colorDesc,
            nullptr,
            &g_dlssWorldColorTexture);

    if (FAILED(hr) || !g_dlssWorldColorTexture)
    {
        ContextLog("*** DLSS LOWRES COLOR CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    hr =
        device->CreateRenderTargetView(
            g_dlssWorldColorTexture,
            nullptr,
            &g_dlssWorldColorRTV);

    if (FAILED(hr) || !g_dlssWorldColorRTV)
    {
        ContextLog("*** DLSS LOWRES RTV CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    hr =
        device->CreateShaderResourceView(
            g_dlssWorldColorTexture,
            nullptr,
            &g_dlssWorldColorSRV);

    if (FAILED(hr) || !g_dlssWorldColorSRV)
    {
        ContextLog("*** DLSS LOWRES COLOR SRV CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    D3D11_TEXTURE2D_DESC depthDesc{};
    depthDesc.Width = DLSSRenderWidth();
    depthDesc.Height = DLSSRenderHeight();
    depthDesc.MipLevels = 1;
    depthDesc.ArraySize = 1;
    depthDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    depthDesc.SampleDesc.Count = 1;
    depthDesc.SampleDesc.Quality = 0;
    depthDesc.Usage = D3D11_USAGE_DEFAULT;
    depthDesc.BindFlags =
        D3D11_BIND_DEPTH_STENCIL |
        D3D11_BIND_SHADER_RESOURCE;

    hr =
        device->CreateTexture2D(
            &depthDesc,
            nullptr,
            &g_dlssWorldDepthTexture);

    if (FAILED(hr) || !g_dlssWorldDepthTexture)
    {
        ContextLog("*** DLSS LOWRES DEPTH CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Texture2D.MipSlice = 0;

    hr =
        device->CreateDepthStencilView(
            g_dlssWorldDepthTexture,
            &dsvDesc,
            &g_dlssWorldDepthDSV);

    if (FAILED(hr) || !g_dlssWorldDepthDSV)
    {
        ContextLog("*** DLSS LOWRES DSV CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    // The first-person weapon is rendered at the end of KEX's late world
    // phase. Give that mesh its own D32 surface so it cannot intersect the
    // already-populated environment depth, while its submeshes still depth
    // test against one another.
    hr = device->CreateTexture2D(
        &depthDesc,
        nullptr,
        &g_viewmodelDepthTexture);

    if (FAILED(hr) || !g_viewmodelDepthTexture)
    {
        ContextLog("*** VIEWMODEL DEPTH TEXTURE CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    hr = device->CreateDepthStencilView(
        g_viewmodelDepthTexture,
        &dsvDesc,
        &g_viewmodelDepthDSV);

    if (FAILED(hr) || !g_viewmodelDepthDSV)
    {
        ContextLog("*** VIEWMODEL DSV CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC depthSrvDesc{};
    depthSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    depthSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    depthSrvDesc.Texture2D.MostDetailedMip = 0;
    depthSrvDesc.Texture2D.MipLevels = 1;

    hr = device->CreateShaderResourceView(
        g_viewmodelDepthTexture, &depthSrvDesc, &g_viewmodelDepthSRV);
    if (FAILED(hr) || !g_viewmodelDepthSRV)
    {
        ContextLog("*** VIEWMODEL DEPTH SRV CREATE FAILED");
        device->Release();
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    hr =
        device->CreateShaderResourceView(
            g_dlssWorldDepthTexture,
            &depthSrvDesc,
            &g_dlssWorldDepthSRV);

    device->Release();

    if (FAILED(hr) || !g_dlssWorldDepthSRV)
    {
        ContextLog("*** DLSS LOWRES DEPTH SRV CREATE FAILED");
        ReleaseDLSSLowResWorldTargets();
        return false;
    }

    g_dlssLowResWorldTargetsReady = true;

    std::ostringstream ss;
    ss
        << "*** DLSS LOWRES WORLD TARGETS CREATED"
        << " Render="
        << DLSSRenderWidth()
        << "x"
        << DLSSRenderHeight()
        << " ColorFmt="
        << static_cast<int>(sourceColorDesc.Format)
        << " DepthFmt="
        << static_cast<int>(DXGI_FORMAT_R32_TYPELESS);

    ContextLog(ss.str());

    return true;
}

static void SavePreLowResViewport(
    ID3D11DeviceContext* context)
{
    if (!context || g_havePreLowResWorldViewports)
        return;

    UINT count =
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

    context->RSGetViewports(
        &count,
        g_preLowResWorldViewports);

    if (count > 0)
    {
        g_preLowResWorldViewportCount = count;
        g_havePreLowResWorldViewports = true;
    }
}

// V26: temporal jitter is applied at the D3D11 viewport rather than by
// mutating KEX's shared projection constant buffer.  This keeps KEX lighting
// and shadow calculations in their native camera space while still jittering
// the rasterized DLSS input.
static bool GetDLSSViewportJitterForFrame(
    uint64_t frame,
    float* outJitterX,
    float* outJitterY);

static void ForceDLSSLowResViewport(
    ID3D11DeviceContext* context)
{
    if (!context)
        return;

    SavePreLowResViewport(context);

    D3D11_VIEWPORT viewport{};

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    const uint64_t jitterFrame =
        g_frame.load(std::memory_order_relaxed);
    GetDLSSViewportJitterForFrame(
        jitterFrame, &jitterX, &jitterY);

    // Fractional D3D11 viewport origins provide the DLSS sub-pixel sample
    // offset without changing KEX's projection matrix.  Positive X/Y here
    // are screen-space right/down, matching our motion-vector convention.
    viewport.TopLeftX = jitterX;
    viewport.TopLeftY = jitterY;
    viewport.Width =
        static_cast<float>(DLSSRenderWidth());
    viewport.Height =
        static_cast<float>(DLSSRenderHeight());
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;

    g_insideDLSSViewportSet = true;
    context->RSSetViewports(1, &viewport);
    g_insideDLSSViewportSet = false;
}

static void RestorePreLowResViewport(
    ID3D11DeviceContext* context)
{
    if (!context ||
        !g_havePreLowResWorldViewports ||
        g_preLowResWorldViewportCount == 0)
    {
        return;
    }

    g_insideDLSSViewportSet = true;
    context->RSSetViewports(
        g_preLowResWorldViewportCount,
        g_preLowResWorldViewports);
    g_insideDLSSViewportSet = false;

    g_preLowResWorldViewportCount = 0;
    g_havePreLowResWorldViewports = false;
}

static void ActivateDLSSLowResWorldPass(
    ID3D11DeviceContext* context)
{
    if (!context || IsDLSSPostProcessFrame() ||
        !EnsureDLSSLowResWorldTargets(context))
    {
        return;
    }

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // The game cleared its original full-resolution D32/RTV before we
    // discovered the world pair on the first Draw. Reproduce that clear
    // on the replacements or undefined D32 values can reject all geometry.
    // This is also needed every subsequent frame if a clear wasn't
    // redirected into the low-resolution view earlier in the frame.
    if (g_dlssWorldInitializedFrame != frame)
    {
        const FLOAT* color = g_lastWorldColorClearValue;
        const FLOAT depth =
            g_lastWorldDepthClearFrame == frame
                ? g_lastWorldDepthClearValue
                : 1.0f;

        context->ClearRenderTargetView(g_dlssWorldColorRTV, color);
        context->ClearDepthStencilView(
            g_dlssWorldDepthDSV,
            D3D11_CLEAR_DEPTH,
            depth,
            0);

        g_dlssWorldInitializedFrame = frame;
        g_dlssLowResDrawFrame = frame;
        g_dlssLowResDrawCount = 0;

        static unsigned int s_loggedClears = 0;
        if (s_loggedClears++ < 5)
        {
            std::ostringstream ss;
            ss << "*** DLSS LOWRES INITIAL CLEAR Frame=" << frame
               << " Depth=" << depth
               << " Color={" << color[0] << "," << color[1]
               << "," << color[2] << "," << color[3] << "}";
            ContextLog(ss.str());
        }
    }

    ID3D11RenderTargetView* rtv =
        g_dlssWorldColorRTV;

    g_dlssLowResWorldTargetBound = true;

    context->OMSetRenderTargets(
        1,
        &rtv,
        g_dlssWorldDepthDSV);

    ForceDLSSLowResViewport(context);

    static uint64_t lastLoggedFrame = UINT64_MAX;

    if (lastLoggedFrame != frame)
    {
        if (g_dlssLowResDrawCount == 0)
            ContextLogEvery("*** DLSS FORENSIC MODE=NATIVE_LOWRES Render="+
                std::to_string(DLSSRenderWidth())+"x"+
                std::to_string(DLSSRenderHeight())+" Output="+
                std::to_string(DLSSOutputWidth())+"x"+
                std::to_string(DLSSOutputHeight())+
                " SkipIndexed=0 StateProbes=1 OverlayBufferReadback=1");
        ContextLogEvery(
            "*** DLSS LOWRES WORLD PASS ACTIVE Frame=" +
            std::to_string(frame) +
            " Render=" +
            std::to_string(DLSSRenderWidth()) +
            "x" +
            std::to_string(DLSSRenderHeight()));

        lastLoggedFrame = frame;
    }
}


// KEX allocates/rebinds a different full-resolution world-color texture on
// alternating frames. Capture its *current RTV/DSV pair at the OM binding*,
// before our substitution or the first draw changes the active RTV.
static bool CaptureDLSSWorldPairAtOM(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* rtv,
    ID3D11DepthStencilView* dsv,
    const char* via)
{
    if (!context || !rtv || !dsv || IsDLSSPostProcessFrame())
        return false;

    ID3D11Resource* cr = nullptr;
    ID3D11Resource* dr = nullptr;
    rtv->GetResource(&cr);
    dsv->GetResource(&dr);
    ID3D11Texture2D* ct = nullptr;
    ID3D11Texture2D* dt = nullptr;
    if (cr) { cr->QueryInterface(__uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&ct)); cr->Release(); }
    if (dr) { dr->QueryInterface(__uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&dt)); dr->Release(); }
    // At DLAA the private world pair has the same dimensions and format as
    // KEX's original pair. OMGetRenderTargets at FIRST_DRAW sees the private
    // pair after our OM redirection; accepting it here replaces the original
    // world-depth identity. Native SSAO then reads/replays the wrong texture.
    // Compare resource identity before the format/size signature.
    const bool privatePair =
        (ct && ct == g_dlssWorldColorTexture) ||
        (dt && dt == g_dlssWorldDepthTexture);
    if (privatePair)
    {
        static uint64_t s_lastPrivateRejectFrame = UINT64_MAX;
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        if (s_lastPrivateRejectFrame != frame &&
            (s_lastPrivateRejectFrame == UINT64_MAX || frame < 16 ||
             frame % 120 == 0))
        {
            ContextLog(std::string("*** DLSS WORLD PAIR REJECTED PRIVATE Frame=") +
                std::to_string(frame) + " Via=" + (via ? via : "?") +
                " ColorPrivate=" +
                std::to_string(ct == g_dlssWorldColorTexture ? 1 : 0) +
                " DepthPrivate=" +
                std::to_string(dt == g_dlssWorldDepthTexture ? 1 : 0));
        }
        s_lastPrivateRejectFrame = frame;
        if (ct) ct->Release();
        if (dt) dt->Release();
        return false;
    }
    bool match = false;
    if (ct && dt)
    {
        D3D11_TEXTURE2D_DESC c{}, d{};
        ct->GetDesc(&c);
        dt->GetDesc(&d);
        if (c.Width == DLSSOutputWidth() && c.Height == DLSSOutputHeight() &&
            c.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
            c.SampleDesc.Count > 1 &&
            d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight())
        {
            static uint64_t s_msaaWarnFrame = UINT64_MAX;
            const uint64_t frame = g_frame.load(std::memory_order_relaxed);
            if (s_msaaWarnFrame == UINT64_MAX || frame > s_msaaWarnFrame + 600)
            {
                s_msaaWarnFrame = frame;
                ContextLog("[WORLD] MSAA world target detected (SampleCount=" +
                    std::to_string(c.SampleDesc.Count) +
                    "); bypassing upscaler and hook world effects while MSAA is enabled.");
            }
        }
        match = c.Width == DLSSOutputWidth() && c.Height == DLSSOutputHeight() &&
            c.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
            c.SampleDesc.Count == 1 &&
            (c.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) ==
                (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) &&
            d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight() &&
            d.Format == DXGI_FORMAT_R32_TYPELESS &&
            d.SampleDesc.Count == 1 &&
            (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
        if (match)
        {
            const uint64_t frame = g_frame.load(std::memory_order_relaxed);
            const bool changed = g_worldSceneColorTexture != ct ||
                                 g_worldDepthTexture != dt;
            // The original capture logic owns reference lifetime and SRV
            // rebuilding. Reuse it only after validating the WHOLE pair.
            static uint64_t s_lastPairLogFrame = UINT64_MAX;
            if (changed || s_lastPairLogFrame != frame)
            {
                ContextLogEvery(std::string("*** DLSS WORLD PAIR TRACK Frame=") +
                    std::to_string(frame) + " Via=" + via +
                    " Changed=" + std::to_string(changed ? 1 : 0) +
                    " Color=" + std::to_string(reinterpret_cast<uintptr_t>(ct)) +
                    " Depth=" + std::to_string(reinterpret_cast<uintptr_t>(dt)));
                s_lastPairLogFrame = frame;
            }
            if (changed)
            {
                ContextLog(std::string("*** DLSS WORLD PAIR SWITCH Frame=") +
                    std::to_string(frame) + " Via=" + via +
                    " OldColor=" + std::to_string(reinterpret_cast<uintptr_t>(g_worldSceneColorTexture)) +
                    " NewColor=" + std::to_string(reinterpret_cast<uintptr_t>(ct)) +
                    " OldDepth=" + std::to_string(reinterpret_cast<uintptr_t>(g_worldDepthTexture)) +
                    " NewDepth=" + std::to_string(reinterpret_cast<uintptr_t>(dt)));
            }
        }
    }
    if (ct) ct->Release();
    if (dt) dt->Release();
    if (!match) return false;

    // This function is declared below; avoid the previous first-draw-only
    // camera CB write-count gate. The RTV+DSV signature is more precise.
    return true;
}

static void CaptureWorldDepthTargetFromViews(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* rtv,
    ID3D11DepthStencilView* dsv)
{
    if (!context || !rtv || !dsv)
        return;
    // Also defend the capture itself if a future call site skips the paired
    // identity check. The render/output size alone cannot distinguish them
    // in DLAA.
    if (ViewUsesTexture2D(rtv, g_dlssWorldColorTexture) ||
        ViewUsesTexture2D(dsv, g_dlssWorldDepthTexture))
        return;
    g_dlssWorldPairCapturedFrame = g_frame.load(std::memory_order_relaxed);

    // -----------------------------
    // Capture main scene color.
    // -----------------------------
    if (rtv)
    {
        ID3D11Resource* colorResource = nullptr;
        rtv->GetResource(&colorResource);

        ID3D11Texture2D* colorTexture = nullptr;

        if (colorResource)
        {
            colorResource->QueryInterface(
                __uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&colorTexture)
            );

            colorResource->Release();
        }

        if (colorTexture)
        {
            D3D11_TEXTURE2D_DESC colorDesc{};
            colorTexture->GetDesc(&colorDesc);

            // A 2560x1440 RTV is NOT necessarily KEX world color. In the
            // broken native build this broad test accepted DXGI's actual
            // backbuffer (BindFlags=0x20) on frame two, replacing our world
            // color identity and preventing later world->DLSS handoffs.
            // KEX's real world-color resource is also an SRV (BindFlags=0x28).
            const bool hasWorldDimensions =
                colorDesc.Width == DLSSOutputWidth() &&
                colorDesc.Height == DLSSOutputHeight() &&
                colorDesc.SampleDesc.Count == 1 &&
                colorDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
            const bool isWorldColor =
                hasWorldDimensions &&
                (colorDesc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0 &&
                (colorDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;

            if (hasWorldDimensions && !isWorldColor &&
                (colorDesc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0)
            {
                static unsigned int s_rejectedNonSRVWorldCandidates = 0;
                if (s_rejectedNonSRVWorldCandidates++ < 12)
                {
                    std::ostringstream ss;
                    ss << "*** DLSS WORLD CAPTURE REJECTED NON-SRV RTV"
                       << " Frame=" << g_frame.load(std::memory_order_relaxed)
                       << " Resource=" << colorTexture
                       << " BindFlags=0x" << std::hex << colorDesc.BindFlags
                       << std::dec
                       << " Reason=not-a-world-color-SRV";
                    ContextLog(ss.str());
                }
            }

            if (isWorldColor)
            {
                if (g_worldSceneColorTexture != colorTexture)
                {
                    if (g_worldSceneColorSRV)
                    {
                        g_worldSceneColorSRV->Release();
                        g_worldSceneColorSRV = nullptr;
                    }

                    if (g_sceneColorSRVSourceTexture)
                    {
                        g_sceneColorSRVSourceTexture->Release();
                        g_sceneColorSRVSourceTexture = nullptr;
                    }

                    if (g_worldSceneColorTexture)
                    {
                        g_worldSceneColorTexture->Release();
                        g_worldSceneColorTexture = nullptr;
                    }

                    g_worldSceneColorTexture = colorTexture;
                    colorTexture = nullptr;

                    if ((colorDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0)
                    {
                        ID3D11Device* device = nullptr;
                        g_worldSceneColorTexture->GetDevice(&device);

                        if (device)
                        {
                            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                            srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                            srvDesc.Texture2D.MostDetailedMip = 0;
                            srvDesc.Texture2D.MipLevels = 1;

                            if (SUCCEEDED(
                                device->CreateShaderResourceView(
                                    g_worldSceneColorTexture,
                                    &srvDesc,
                                    &g_worldSceneColorSRV
                                )) &&
                                g_worldSceneColorSRV)
                            {
                                g_sceneColorSRVSourceTexture =
                                    g_worldSceneColorTexture;

                                g_sceneColorSRVSourceTexture->AddRef();
                            }

                            device->Release();
                        }
                    }

                    ContextLog(
                        "*** WORLD SCENE COLOR CAPTURED"
                    );
                }
            }

            if (colorTexture)
                colorTexture->Release();
        }
    }

    // -----------------------------
    // Capture main scene D32 depth.
    // -----------------------------
    if (dsv)
    {
        ID3D11Resource* depthResource = nullptr;
        dsv->GetResource(&depthResource);

        ID3D11Texture2D* depthTexture = nullptr;

        if (depthResource)
        {
            depthResource->QueryInterface(
                __uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&depthTexture)
            );

            depthResource->Release();
        }

        if (depthTexture)
        {
            D3D11_TEXTURE2D_DESC depthDesc{};
            depthTexture->GetDesc(&depthDesc);

            const bool isWorldDepth =
                depthDesc.Width == DLSSOutputWidth() &&
                depthDesc.Height == DLSSOutputHeight() &&
                depthDesc.Format == DXGI_FORMAT_R32_TYPELESS &&
                depthDesc.SampleDesc.Count == 1 &&
                (depthDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;

            if (isWorldDepth)
            {
                if (g_worldDepthTexture != depthTexture)
                {
                    if (g_worldDepthTexture)
                    {
                        g_worldDepthTexture->Release();
                        g_worldDepthTexture = nullptr;
                    }

                    if (g_worldDepthStaging)
                    {
                        g_worldDepthStaging->Release();
                        g_worldDepthStaging = nullptr;
                    }

                    g_worldDepthTexture = depthTexture;
                    depthTexture = nullptr;

                    ContextLog(
                        "*** WORLD D32 DEPTH CAPTURED"
                    );
                }
            }

            if (depthTexture)
                depthTexture->Release();
        }
    }


}

static void CaptureWorldDepthTarget(
    ID3D11DeviceContext* context)
{
    if (!context || !g_activeProjection.valid ||
        g_activeProjection.writeInFrame != 6)
        return;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(1, &rtv, &dsv);
    // Never recapture a replacement low-res view or an unrelated render pass.
    if (CaptureDLSSWorldPairAtOM(context, rtv, dsv, "FIRST_DRAW"))
        CaptureWorldDepthTargetFromViews(context, rtv, dsv);
    if (g_worldSceneColorTexture && g_worldDepthTexture &&
        !IsDLSSPostProcessFrame() &&
        g_dlssWorldPairCapturedFrame == g_frame.load(std::memory_order_relaxed))
        ActivateDLSSLowResWorldPass(context);
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();
}

static void RecordActiveProjectionDraw(
    ID3D11DeviceContext* context,
    bool /*indexed*/,
    bool /*instanced*/,
    uint64_t /*elementCount*/)
{
    if (!context ||
        !g_activeProjection.valid)
    {
        return;
    }

    ++g_activeProjection.drawCalls;

    // The first draw immediately after the exact CB0 Write=6 camera
    // update is the point at which the main world color/depth pair is bound.
    if (g_activeProjection.drawCalls == 1)
    {
        CaptureWorldDepthTarget(
            context
        );
    }

    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_dlssLowResWorldTargetBound && g_dlssLowResDrawFrame == frame)
        ++g_dlssLowResDrawCount;
}




static ID3D11RenderTargetView* g_currentRTV0 = nullptr;
static ID3D11DepthStencilView* g_currentDSV = nullptr;

static void UpdateCurrentRenderTargets(
    UINT numViews,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV)
{
    g_currentRTV0 =
        (numViews > 0 && ppRTVs)
        ? ppRTVs[0]
        : nullptr;

    g_currentDSV = pDSV;
}


static int FindConstantBuffer(ID3D11Buffer* buffer);

struct ActiveMappedCB
{
    ID3D11Buffer* buffer = nullptr;
    void* mappedPtr = nullptr;
    UINT subresource = 0;
    D3D11_MAP mapType = D3D11_MAP_READ;
    UINT mapFlags = 0;
};

static std::unordered_map<ID3D11Resource*, ActiveMappedCB>
g_activeMappedConstantBuffers;
