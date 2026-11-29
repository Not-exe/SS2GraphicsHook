// ContextHook/Translucency.inl
// The game's fog, glows and glass, lifted off before the shadow passes and
// put back after ([Translucency]; see TranslucentLayer.h).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// The game's fog, glows and glass, kept apart from the opaque world so the
// hook's shadows land under them ([Translucency]; see TranslucentLayer.h).
#include "../TranslucentLayer.h"
#include "../SurfaceDecalModels.h"
static TranslucentLayer g_translucent;
static TranslucentLayerConfig g_translucentConfig;
static void TranslucencyLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    auto& cfg = g_translucentConfig;
    cfg.enabled = GetPrivateProfileIntW(L"Translucency", L"Enabled", 1, path.c_str()) != 0;
    cfg.glass = GetPrivateProfileIntW(L"Translucency", L"Glass", 1, path.c_str()) != 0;
    cfg.debugView = (std::min)(4u, static_cast<UINT>(GetPrivateProfileIntW(
        L"Translucency", L"DebugView", 0, path.c_str())));
    {
        wchar_t text[64]{};
        GetPrivateProfileStringW(L"Translucency", L"HazeShadowFade", L"0",
            text, 64, path.c_str());
        wchar_t* end = nullptr;
        const double v = std::wcstod(text, &end);
        cfg.hazeShadowFade = (end != text && std::isfinite(v)) ?
            static_cast<float>((std::max)(0.0, (std::min)(v, 8.0))) : 0.0f;
    }
    ContextLog("[TRANSLUCENT] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " Glass=" + std::to_string(cfg.glass ? 1 : 0) +
        " DebugView=" + std::to_string(cfg.debugView) +
        " HazeShadowFade=" + std::to_string(cfg.hazeShadowFade));
}
// Smoke.inl: the game's particle sprites (smoke, haze, mist).
static bool SmokeIsParticle(ID3D11DeviceContext* context, bool checkTexture);
static bool TranslucencyHazeSprite(ID3D11DeviceContext* context)
{ return SmokeIsParticle(context, false); }
// Bounded pipeline-state samples for diagnosing misclassified game draws.
static void TranslucencyDrawDiagnostic(ID3D11DeviceContext* ctx)
{
    if (!SS2HookLoggingEnabled()) return;
    static std::unordered_set<std::string> seen;
    if (seen.size() >= 256) return;
    ID3D11BlendState* blend=nullptr; FLOAT factors[4]{}; UINT mask=0;
    ctx->OMGetBlendState(&blend,factors,&mask);
    if (!blend) return;
    D3D11_BLEND_DESC b{}; blend->GetDesc(&b); blend->Release();
    if (!b.RenderTarget[0].BlendEnable) return;
    ID3D11DepthStencilState* depth=nullptr; UINT ref=0;
    ctx->OMGetDepthStencilState(&depth,&ref);
    D3D11_DEPTH_STENCIL_DESC d{};
    d.DepthEnable=TRUE; d.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ALL; d.DepthFunc=D3D11_COMPARISON_LESS;
    if(depth){depth->GetDesc(&d);depth->Release();}
    ID3D11RasterizerState* raster=nullptr;ctx->RSGetState(&raster);
    D3D11_RASTERIZER_DESC r{};if(raster){raster->GetDesc(&r);raster->Release();}
    ID3D11PixelShader* ps=nullptr;ctx->PSGetShader(&ps,nullptr,nullptr);
    ID3D11ShaderResourceView* texture=nullptr;ctx->PSGetShaderResources(0,1,&texture);
    std::ostringstream line;
    const auto& rt=b.RenderTarget[0];
    const char* model=nullptr;
    PropModelAtDraw(ctx,&model);
    line << "[TRANSLUCENT_DRAW] Model=" << (model ? model : "unknown") << " PS=" << ps << " Texture=" << texture <<
        " Src=" << rt.SrcBlend << " Dst=" << rt.DestBlend << " Op=" << rt.BlendOp <<
        " Depth=" << d.DepthEnable << " Write=" << d.DepthWriteMask << " Func=" << d.DepthFunc <<
        " Bias=" << r.DepthBias << " Slope=" << r.SlopeScaledDepthBias <<
        " Particle=" << TranslucencyHazeSprite(ctx) <<
        " MaterialGlow=" << KexMaterialGlow::Glows(ctx, 0.5f);
    if(ps)ps->Release();if(texture)texture->Release();
    if(seen.insert(line.str()).second) ContextLog(line.str());
}

static bool TranslucencyIsModelLighting(ID3D11DeviceContext* context)
{
    // CPU material copies distinguish lit surfaces from emissive/glow ones.
    // Unknown materials retain the existing fallback capture behavior.
    return KexMaterialGlow::Glows(context, 0.5f) == 0;
}

template<class DrawFn>
static void TranslucencyCapture(ID3D11DeviceContext* context, DrawFn draw)
{
    TranslucencyLoadConfig();
    if (!g_translucentConfig.enabled || !g_dlssWorldColorTexture ||
        !g_originalOMSetRenderTargetsAndUAVs) return;
    // Only blended draws enter the translucent layer: skip opaque draws
    // before querying vertex buffers, model placement, or TranslucentLayer.
    if (!DrawStateBlend(context).blendEnable) return;
    const char* model = nullptr;
    // KEX leaves a model's draw-index buffers bound when it switches to
    // particle shaders. The hydro2 capture has blood at event 1230 followed
    // by fog at 1248 with the same stale draw index (16). Particle shaders
    // do not read that index; looking up its model would reject the fog as
    // another blood decal, depending on the camera's sorted draw order.
    if (!TranslucencyHazeSprite(context) &&
        PropModelAtDraw(context, &model) && SurfaceDecalModels::Matches(model))
    {
        // A named surface decal must stay with its floor/wall in every pass.
        // Depth proximity cannot identify offset meshes reliably, and each
        // material may submit different blended passes for the same decal.
        if (SS2HookLoggingEnabled())
        {
            static std::unordered_set<std::string> reported;
            if (reported.insert(model).second)
                ContextLog(std::string("[TRANSLUCENT_DECAL] Kept as shadow receiver Model=") + model);
        }
        return;
    }
    TranslucencyDrawDiagnostic(context);
    g_translucent.Capture(context, g_frame.load(std::memory_order_relaxed),
        g_dlssWorldColorTexture, g_translucentConfig.glass,
        g_originalOMSetRenderTargetsAndUAVs, draw, &TranslucencyHazeSprite,
        &TranslucencyIsModelLighting);
}

static void RunTranslucentLift(ID3D11DeviceContext* context, uint64_t frame)
{
    // The game's fog, glows and glass come off the world image here
    // and go back on after the shadow passes, so shadows land under
    // them, not on top.
    GpuProfiler::Mark(context, "TranslucentLift");
    TranslucencyLoadConfig();
    if (g_translucentConfig.enabled && g_dlssWorldColorTexture &&
        g_dlssWorldColorSRV)
    {
        float projection[16]{}, view[16]{}, camera[3]{};
        const bool cameraReady = GetCurrentWorldCameraState(projection, view, camera, nullptr);
        g_translucent.SetReceiverDepth(cameraReady ? ShadowReceiverDepthSRV(frame) : nullptr,
            cameraReady ? projection[10] : 0.0f, cameraReady ? projection[14] : 0.0f);
        const bool lifted = g_translucent.Lift(context, frame,
            g_dlssWorldColorTexture, g_dlssWorldColorSRV,
            g_translucentConfig, &CompileHookShader,
            g_originalExecuteCommandList);
        static uint64_t liftLogs = 0;
        if (++liftLogs <= 8 || liftLogs % 600 == 0)
            ContextLog("[TRANSLUCENT] Frame=" + std::to_string(frame) +
                " Draws=" + std::to_string(g_translucent.DrawsForFrame(frame)) +
                " Glass=" + std::to_string(g_translucent.GlassForFrame(frame)) +
                " DepthGlows=" + std::to_string(g_translucent.GlowsForFrame(frame)) +
                " HazeSprites=" + std::to_string(g_translucent.HazeForFrame(frame)) +
                " NoDepthTest=" + std::to_string(g_translucent.UntestedForFrame(frame)) +
                " Lifted=" + std::to_string(lifted ? 1 : 0) +
                " Skipped=[blend " + std::to_string(g_translucent.Rejected()[0]) +
                " noDepth " + std::to_string(g_translucent.Rejected()[1]) +
                " depthWrite " + std::to_string(g_translucent.Rejected()[2]) +
                " buffers " + std::to_string(g_translucent.Rejected()[3]) +
                " noShader " + std::to_string(g_translucent.Rejected()[4]) + "]" +
                " Error=" + g_translucent.Error());
    }
}

static void RunTranslucentRestore(ID3D11DeviceContext* context, uint64_t frame)
{
    // The translucent layer goes back on before water and smoke, which
    // composite their own see-through surfaces.
    if (g_translucent.Lifted(frame))
        g_translucent.Restore(context, frame, g_dlssWorldColorTexture,
            g_dlssWorldColorSRV, g_translucentConfig, &CompileHookShader,
            g_originalExecuteCommandList);
}
