// ContextHook/Common.inl
// Logging (SS2GraphicsHook.log), the INI path, the frame counter and the
// config generation the settings menu bumps, plus small shared helpers.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// Logging
// ---------------------------------------------------------

static const std::wstring& HookIniPath();


static void ContextLogImpl(const std::string& message)
{
    SS2HookLog(message);
}

// For lines that would otherwise repeat every frame: the first 8, then one
// in 600.
#define ContextLogEvery(message) do { \
    static uint64_t s_logLines = 0; \
    if (SS2HookLoggingEnabled() && (++s_logLines <= 8 || s_logLines % 600 == 0)) \
        ContextLogImpl(message); \
} while (false)

// Avoid evaluating diagnostic string expressions when logging is off.
#define ContextLog(message) do { \
    if (SS2HookLoggingEnabled()) \
        ContextLogImpl(message); \
} while (false)

// ---------------------------------------------------------
// Native depth source for KEX's output-resolution SSAO chain.
//
// 0 (default): replay every depth-writing world draw into the native D32.
// 1: submit world geometry once (low resolution only) and rebuild the native
//    D32 from the low-resolution depth in a single full-screen pass when KEX
//    first reads it. [DLSS.Features] NativeDepthReconstruct=1
// ---------------------------------------------------------
// Bumped by the in-game settings menu after it writes the INI: loaders that
// compare against it read their section again on their next call.
static unsigned g_configGeneration = 1;

static bool NativeDepthReconstructEnabled()
{
    static const bool enabled = GetPrivateProfileIntW(
        L"DLSS.Features", L"NativeDepthReconstruct", 0,
        HookIniPath().c_str()) != 0;
    return enabled;
}

// ---------------------------------------------------------
// Frame tracking
// ---------------------------------------------------------

static std::atomic<uint64_t> g_frame{ 0 };
// Glow-mask draws skipped because the material is known not to glow, and
// draws whose material was unknown (decided on the GPU).
static std::atomic<uint64_t> g_glowSkipped{ 0 }, g_glowUnknown{ 0 };
// Counts the game's indexed draws, so per-draw answers (which level object a
// draw is, whether it is catalogued) are worked out once per draw.
static uint64_t g_drawSerial = 0;
// Blended (see-through) draws kept from casting item shadows.
static uint64_t g_itemSeeThroughSkipped = 0;

static std::wstring ResolveHookIniPath()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ResolveHookIniPath),
        &self);

    wchar_t modulePath[MAX_PATH]{};
    GetModuleFileNameW(self, modulePath, MAX_PATH);

    std::wstring path = modulePath;
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        path.resize(slash + 1);
    else
        path.clear();

    path += L"SS2DLSS.ini";
    return path;
}

// The module path cannot change while the DLL is loaded. Resolve it once;
// the actor-capture path asks for it on every captured caster draw.
static const std::wstring& HookIniPath()
{
    static const std::wstring path = ResolveHookIniPath();
    return path;
}

// ---------------------------------------------------------
// Cached descriptions of immutable pipeline-state objects
// ---------------------------------------------------------
// D3D11 state objects never change after creation, so GetDesc always returns
// the same bytes for the same object. The per-draw observers used to call
// GetDesc per draw; these caches answer from a pointer lookup instead. Each
// cached state holds a reference so a freed state's address cannot be reused
// for a different one. Draw observation happens on the render thread (the
// same assumption the observers themselves make), so no lock is taken.
static std::unordered_map<ID3D11BlendState*, D3D11_BLEND_DESC> g_blendStateDescCache;
static std::unordered_map<ID3D11DepthStencilState*, D3D11_DEPTH_STENCIL_DESC> g_depthStencilStateDescCache;

static void ClearStateDescCaches()
{
    for (auto& entry : g_blendStateDescCache) entry.first->Release();
    g_blendStateDescCache.clear();
    for (auto& entry : g_depthStencilStateDescCache) entry.first->Release();
    g_depthStencilStateDescCache.clear();
}

static const D3D11_BLEND_DESC& BlendStateDesc(ID3D11BlendState* state)
{
    auto& cache = g_blendStateDescCache;
    const auto it = cache.find(state);
    if (it != cache.end()) return it->second;
    if (cache.size() >= 256)
    {
        for (auto& entry : cache) entry.first->Release();
        cache.clear();
    }
    D3D11_BLEND_DESC desc{};
    state->GetDesc(&desc);
    state->AddRef();
    return cache.emplace(state, desc).first->second;
}
static const D3D11_DEPTH_STENCIL_DESC& DepthStencilStateDesc(
    ID3D11DepthStencilState* state)
{
    auto& cache = g_depthStencilStateDescCache;
    const auto it = cache.find(state);
    if (it != cache.end()) return it->second;
    if (cache.size() >= 256)
    {
        for (auto& entry : cache) entry.first->Release();
        cache.clear();
    }
    D3D11_DEPTH_STENCIL_DESC desc{};
    state->GetDesc(&desc);
    state->AddRef();
    return cache.emplace(state, desc).first->second;
}

// Per-draw lazy D3D11 state snapshot so the multiple observers running on a
// single DrawIndexed/Draw call share one OMGetBlendState, OMGetDepthStencilState,
// IAGetVertexBuffers, VSGetConstantBuffers, and KEX placement lookup instead
// of repeating the same runtime queries and mutex locks per observer.
struct DrawBlendInfo
{
    bool hasState = false;
    bool blendEnable = false;
    D3D11_BLEND srcBlend = D3D11_BLEND_ONE;
    D3D11_BLEND destBlend = D3D11_BLEND_ZERO;
    D3D11_BLEND_OP blendOp = D3D11_BLEND_OP_ADD;
    UINT8 writeMask = D3D11_COLOR_WRITE_ENABLE_ALL;
};

struct DrawDepthInfo
{
    bool hasState = false;
    bool depthEnable = true;
    bool writesDepth = true; // Null depth-stencil state writes depth in D3D11.
    bool zeroWrite = false;
    D3D11_COMPARISON_FUNC depthFunc = D3D11_COMPARISON_LESS;
};

struct DrawVB0Info
{
    uintptr_t ptr = 0;
    UINT stride = 0;
    UINT offset = 0;
};

struct DrawPlacementInfo
{
    KexActorDrawIndex::BoundStatus status = KexActorDrawIndex::BoundStatus::Unbound;
    uint32_t drawIndex = UINT32_MAX;
    bool hasMatrix = false;
    float matrix[16]{};
    float alphaRef = 0.0f;
};

struct DrawStateCache
{
    ID3D11DeviceContext* context = nullptr;
    uint64_t serial = UINT64_MAX;
    bool hasBlend = false;
    bool hasDepth = false;
    bool hasVB0 = false;
    bool hasPlacement = false;
    bool fogVoted = false;
    bool hasVSCBs = false;
    DrawBlendInfo blend{};
    DrawDepthInfo depth{};
    DrawVB0Info vb0{};
    DrawPlacementInfo placement{};
    ID3D11Buffer* vsCBs[2]{}; // VS b1 (DarkNewParams) and b2 (DarkMaterial_Params)

    void Reset()
    {
        for (auto*& cb : vsCBs)
        {
            if (cb) { cb->Release(); cb = nullptr; }
        }
        context = nullptr;
        serial = UINT64_MAX;
        hasBlend = hasDepth = hasVB0 = hasPlacement = fogVoted = hasVSCBs = false;
    }

    bool ActiveFor(ID3D11DeviceContext* ctx) const
    {
        return ctx && context == ctx && serial == g_drawSerial;
    }
};

static thread_local DrawStateCache g_drawState;

struct ScopedDrawState
{
    bool owned = false;
    explicit ScopedDrawState(ID3D11DeviceContext* ctx)
    {
        if (ctx && !g_insideHookPass && !g_drawState.context)
        {
            ++g_drawSerial;
            g_drawState.Reset();
            g_drawState.context = ctx;
            g_drawState.serial = g_drawSerial;
            owned = true;
        }
    }
    ~ScopedDrawState()
    {
        if (owned) g_drawState.Reset();
    }
};

static const DrawBlendInfo& DrawStateBlend(ID3D11DeviceContext* ctx)
{
    static thread_local DrawBlendInfo fallback{};
    const bool cached = g_drawState.ActiveFor(ctx);
    if (cached && g_drawState.hasBlend) return g_drawState.blend;
    DrawBlendInfo& out = cached ? g_drawState.blend : fallback;
    out = DrawBlendInfo{};
    if (ctx)
    {
        ID3D11BlendState* state = nullptr;
        FLOAT factors[4]{};
        UINT mask = 0;
        ctx->OMGetBlendState(&state, factors, &mask);
        if (state)
        {
            const auto& rt = BlendStateDesc(state).RenderTarget[0];
            out.hasState = true;
            out.blendEnable = rt.BlendEnable != FALSE;
            out.srcBlend = rt.SrcBlend;
            out.destBlend = rt.DestBlend;
            out.blendOp = rt.BlendOp;
            out.writeMask = rt.RenderTargetWriteMask;
            state->Release();
        }
    }
    if (cached) g_drawState.hasBlend = true;
    return out;
}

static const DrawDepthInfo& DrawStateDepth(ID3D11DeviceContext* ctx)
{
    static thread_local DrawDepthInfo fallback{};
    const bool cached = g_drawState.ActiveFor(ctx);
    if (cached && g_drawState.hasDepth) return g_drawState.depth;
    DrawDepthInfo& out = cached ? g_drawState.depth : fallback;
    out = DrawDepthInfo{};
    if (ctx)
    {
        ID3D11DepthStencilState* state = nullptr;
        UINT ref = 0;
        ctx->OMGetDepthStencilState(&state, &ref);
        if (state)
        {
            const auto& dd = DepthStencilStateDesc(state);
            out.hasState = true;
            out.depthEnable = dd.DepthEnable != FALSE;
            out.writesDepth = out.depthEnable &&
                dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
            out.zeroWrite = out.depthEnable &&
                dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO;
            out.depthFunc = dd.DepthFunc;
            state->Release();
        }
    }
    if (cached) g_drawState.hasDepth = true;
    return out;
}

static bool DrawStateIsSolid(ID3D11DeviceContext* ctx)
{
    return !DrawStateBlend(ctx).blendEnable && DrawStateDepth(ctx).writesDepth;
}

static const DrawVB0Info& DrawStateVB0(ID3D11DeviceContext* ctx)
{
    static thread_local DrawVB0Info fallback{};
    const bool cached = g_drawState.ActiveFor(ctx);
    if (cached && g_drawState.hasVB0) return g_drawState.vb0;
    DrawVB0Info& out = cached ? g_drawState.vb0 : fallback;
    out = DrawVB0Info{};
    if (ctx)
    {
        ID3D11Buffer* vb = nullptr;
        ctx->IAGetVertexBuffers(0, 1, &vb, &out.stride, &out.offset);
        out.ptr = reinterpret_cast<uintptr_t>(vb);
        if (vb) vb->Release();
    }
    if (cached) g_drawState.hasVB0 = true;
    return out;
}

static void DrawStateEnsureVSCBs(ID3D11DeviceContext* ctx)
{
    if (!g_drawState.ActiveFor(ctx) || g_drawState.hasVSCBs) return;
    ctx->VSGetConstantBuffers(1, 2, g_drawState.vsCBs);
    g_drawState.hasVSCBs = true;
}

static ID3D11Buffer* DrawStateMaterialCB(ID3D11DeviceContext* ctx)
{
    if (!g_drawState.ActiveFor(ctx)) return nullptr;
    DrawStateEnsureVSCBs(ctx);
    return g_drawState.vsCBs[1];
}

static const DrawPlacementInfo& DrawStatePlacement(ID3D11DeviceContext* ctx,
    uint64_t frame, UINT indexCount = 0, bool voteFog = false)
{
    static thread_local DrawPlacementInfo fallback{};
    if (g_drawState.ActiveFor(ctx))
    {
        if (!g_drawState.hasPlacement || (voteFog && !g_drawState.fogVoted))
        {
            DrawStateEnsureVSCBs(ctx);
            auto& p = g_drawState.placement;
            if (voteFog && !g_drawState.fogVoted)
            {
                p.drawIndex = UINT32_MAX;
                p.status = KexActorDrawIndex::SnapshotAndVote(ctx,
                    g_drawState.vsCBs[0], frame, indexCount, &p.drawIndex);
                g_drawState.fogVoted = true;
            }
            else if (!g_drawState.hasPlacement)
            {
                p.drawIndex = UINT32_MAX;
                p.status = KexActorDrawIndex::GetBoundStatusForBuffer(
                    g_drawState.vsCBs[0], frame, &p.drawIndex);
            }
            if (!g_drawState.hasPlacement)
            {
                p.hasMatrix = false;
                p.alphaRef = 0.0f;
                if (p.status == KexActorDrawIndex::BoundStatus::Ready)
                    p.hasMatrix = KexMutantDrawLights::GetBoundDrawInfo(ctx,
                        frame, p.drawIndex, &p.alphaRef, p.matrix);
                g_drawState.hasPlacement = true;
            }
        }
        return g_drawState.placement;
    }
    fallback = DrawPlacementInfo{};
    if (ctx)
    {
        fallback.status = KexActorDrawIndex::GetBoundStatus(ctx, frame,
            &fallback.drawIndex);
        if (fallback.status == KexActorDrawIndex::BoundStatus::Ready)
            fallback.hasMatrix = KexMutantDrawLights::GetBoundDrawInfo(ctx,
                frame, fallback.drawIndex, &fallback.alphaRef, fallback.matrix);
    }
    return fallback;
}

// 4x4 matrix inverse (row-major), for the passes that unproject depth.
static bool InvertMatrix4x4(const float matrix[16], float inverse[16])
{
    double a[4][8]{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
        {
            a[r][c] = matrix[r * 4 + c];
            a[r][c + 4] = r == c ? 1.0 : 0.0;
        }
    for (int column = 0; column < 4; ++column)
    {
        int pivot = column;
        for (int r = column + 1; r < 4; ++r)
            if (std::abs(a[r][column]) > std::abs(a[pivot][column])) pivot = r;
        if (std::abs(a[pivot][column]) < 1.0e-12) return false;
        for (int c = 0; c < 8; ++c) std::swap(a[column][c], a[pivot][c]);
        const double factor = a[column][column];
        for (int c = 0; c < 8; ++c) a[column][c] /= factor;
        for (int r = 0; r < 4; ++r)
        {
            if (r == column) continue;
            const double scale = a[r][column];
            for (int c = 0; c < 8; ++c) a[r][c] -= scale * a[column][c];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            inverse[r * 4 + c] = static_cast<float>(a[r][c + 4]);
    return true;
}
