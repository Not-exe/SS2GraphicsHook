#include "../SS2NeuralRendering.h"
// ContextHook/Present.inl
// Work at Present: [Display] settings (frame limit, VSync, VRR), debanding,
// the settings menu (F11) and reloading the INI after it changes.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// [Display] FrameLimit: frames per second Present is held to (0 = off).
// Steady frames at a cap are smoother than a higher rate that varies.
// VSync: 0 = automatic (on with VRR, the game's choice without), 1 = on,
// 2 = off.
static float g_displayFrameLimit = 0.0f;
static int g_displayVSync = 0;
static void DisplayLoadConfig()
{
    static unsigned loadedGeneration = UINT_MAX;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    loadedGeneration = g_configGeneration;
    const UINT fps = GetPrivateProfileIntW(L"Display", L"FrameLimit", 0, path.c_str());
    g_displayFrameLimit = fps >= 20u && fps <= 1000u ? static_cast<float>(fps) : 0.0f;
    g_displayVSync = static_cast<int>((std::min)(2u, static_cast<UINT>(
        GetPrivateProfileIntW(L"Display", L"VSync", 0, path.c_str()))));
}
float ContextHookFrameLimit()
{
    DisplayLoadConfig();
    return g_displayFrameLimit;
}
int ContextHookVSync()
{
    DisplayLoadConfig();
    return g_displayVSync;
}
// [Display] VRR: read when the swap chain is made (needs a game restart).
bool ContextHookVrrRequested()
{
    const std::wstring& path = HookIniPath();
    return GetPrivateProfileIntW(L"Display", L"VRR", 0, path.c_str()) != 0;
}

#include "../Debanding.h"
static Debanding g_debanding;
static DebandingConfig g_debandingConfig;
static void ApplyDebandingAtPresent(IDXGISwapChain* chain)
{
    static unsigned loadedGeneration=0;
    if(loadedGeneration!=g_configGeneration)
    {
        const auto path=HookIniPath();
        if(GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES)return;
        loadedGeneration=g_configGeneration;
        auto number=[&](const wchar_t* key,float fallback,float lo,float hi){
            wchar_t def[48]{},text[64]{};
            swprintf_s(def,_countof(def),L"%.6f",double(fallback));
            GetPrivateProfileStringW(L"Debanding",key,def,text,_countof(text),path.c_str());
            wchar_t* end=nullptr;double value=std::wcstod(text,&end);
            if(end==text || !std::isfinite(value))value=fallback;
            return float((std::max)(double(lo),(std::min)(double(hi),value)));
        };
        auto& cfg=g_debandingConfig;
        cfg.enabled=GetPrivateProfileIntW(L"Debanding",L"Enabled",0,path.c_str())!=0;
        cfg.strength=number(L"Strength",0.6f,0,1);
        cfg.threshold=number(L"Threshold",4,0.5f,16);
        cfg.darkThreshold=number(L"DarkThreshold",0.25f,0.01f,1);
        cfg.radius=number(L"RadiusPixels",4,1,12);
        cfg.dither=number(L"Dither",0.75f,0,2);
        cfg.debugView=(std::min)(2u,GetPrivateProfileIntW(L"Debanding",L"DebugView",0,path.c_str()));
    }
    if(!g_debandingConfig.enabled || !chain)return;
    ID3D11Texture2D* target=nullptr;
    if(FAILED(chain->GetBuffer(0,__uuidof(ID3D11Texture2D),reinterpret_cast<void**>(&target))) || !target)return;
    ID3D11Device* device=nullptr;target->GetDevice(&device);
    ID3D11DeviceContext* ctx=nullptr;if(device)device->GetImmediateContext(&ctx);
    bool success=false;
    if(ctx)
    {
        const bool previous=g_insideHookPass;g_insideHookPass=true;
        success=g_debanding.Execute(ctx,target,g_debandingConfig,&CompileHookShader,g_originalExecuteCommandList);
        g_insideHookPass=previous;
        ctx->Release();
    }
    if(device)device->Release();target->Release();
    static uint64_t calls=0;
    if(++calls<=4 || (!success && calls%600==0))
        ContextLog(std::string("[DEBAND] Present Success=")+std::to_string(success)+
            " DebugView="+std::to_string(g_debandingConfig.debugView)+" Status="+g_debanding.Error());
}

// Called BEFORE incrementing ContextHook's g_frame at Present. This captures
// the just-rendered backbuffer and arms the next complete frame on an F9 EDGE.
// Every feature reads its INI section again on its next use.
static void HookRequestConfigReload()
{
    if (SS2HookLoggingEnabled())
        LogPropDiagnostics(g_frame.load(std::memory_order_relaxed),
            "BeforeSettingsChange");
    ++g_configGeneration;
    ss2nr::ReloadConfig();
    g_screenSpaceGIConfigLoaded = false;
    g_muzzleFlashConfigLoaded = false;
    g_itemShadowConfigLoaded = false;
    g_actorShadowConfig.loaded = false;
    // Read them again now. Some loaders only run from particular draws
    // (the character shadow settings from human and mutant meshes), so
    // waiting for their next call left a change unapplied wherever those
    // meshes were not in view.
    ActorShadowLoadConfig();
    ScreenSpaceGILoadConfig();
    MuzzleFlashLoadConfig();
    ActorMotionBlurLoadConfig();
    ItemShadowLoadConfig();
    WaterLoadConfig();
    SmokeLoadConfig();
    VolumetricLoadConfig();
    TextureFilteringLoadConfig();
    static bool s_hotSwapping = false;
    if (!s_hotSwapping && ss2ngx::IsInitialized())
    {
        s_hotSwapping = true;
        if (ss2ngx::ReloadUpscalingConfig(&ContextHookPrepareUpscalerHotSwap))
        {
            ContextLog("[UPSCALING] Live switch applied: " +
                std::string(ss2ngx::GetActiveModeName()) +
                " Render=" + std::to_string(DLSSRenderWidth()) + "x" +
                std::to_string(DLSSRenderHeight()) +
                " Output=" + std::to_string(DLSSOutputWidth()) + "x" +
                std::to_string(DLSSOutputHeight()));
        }
        s_hotSwapping = false;
    }
    static uint64_t reloads = 0;
    if (++reloads <= 20 || reloads % 100 == 0)
        ContextLog("[MENU] Settings changed; reloading configuration (" +
            std::to_string(reloads) + ")");
}

static SettingsOverlay::Menu g_settingsMenu;
static void SettingsMenuAtPresent(IDXGISwapChain* chain)
{
    const bool previous = g_insideHookPass;
    g_insideHookPass = true;
    if (g_settingsMenu.IsOpen())
    {
        const LONG shaders = MutantScreenShadows::ShaderState();
        const char* shaderText = shaders == 1 ? "Shaders: compiling..." :
            shaders == 2 ? "Shaders: ready" : shaders == 3 ? "Shaders: FAILED" :
            "Shaders: waiting";
        bool lightsReady = true;
        const std::string lights = MissionLightsStatus(&lightsReady);
        bool resolutionMismatch = false;
        if (chain)
        {
            DXGI_SWAP_CHAIN_DESC desc{};
            if (SUCCEEDED(chain->GetDesc(&desc)) && desc.BufferDesc.Width &&
                (desc.BufferDesc.Width != DLSSOutputWidth() ||
                 desc.BufferDesc.Height != DLSSOutputHeight()))
                resolutionMismatch = true;
        }
        std::string status = std::string(shaderText) + "   " + lights;
        if (resolutionMismatch) status += "   Resolution changed (restart required)";
        g_settingsMenu.SetStatus(status, shaders != 2 || !lightsReady || resolutionMismatch);
    }
    g_settingsMenu.Present(chain, HookIniPath(), &CompileHookShader,
        g_originalExecuteCommandList, &HookRequestConfigReload);
    g_insideHookPass = previous;
}

// Safety net. The world is drawn into the render-size targets and only
// reaches the screen when the game's post-processing first reads it (the
// hand-off in HookPSSetShaderResources). If a game version or setting skips
// that read, every frame would show a black 3D view under the HUD; after two
// seconds of that, stop moving the world and let the game render as normal.
static UINT g_worldHandoffMissed = 0;

static void CheckWorldHandoff()
{
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_worldRedirectDisabled) return;
    if (g_dlssPostProcessFrame == frame) { g_worldHandoffMissed = 0; return; }
    if (g_worldRedirectFrame != frame) return;
    if (++g_worldHandoffMissed < 120) return;
    g_worldRedirectDisabled = true;
    ContextLog("[WORLD] The world was redirected for 120 frames without reaching"
        " the upscaler; rendering the game normally from now on (hook world"
        " effects off). Please report this with SS2GraphicsHook.log.");
}

void ContextHookOnPresent(IDXGISwapChain* chain,uint64_t nextFrame)
{
    CheckWorldHandoff();
    // Every 5 seconds or so: why object draws did or did not become prop
    // shadow casters (for tracking props that cast only after a toggle).
    if (SS2HookLoggingEnabled() && g_actorShadowConfig.enabled &&
        nextFrame % 300 == 0)
        LogPropDiagnostics(nextFrame, "Periodic");
    ApplyDebandingAtPresent(chain);
    AnimLightsReport(g_frame.load(std::memory_order_relaxed));
    {
        // [SHADOWFX] every 30 seconds: glowing-surface marks and
        // alpha-tested casters so far.
        static uint64_t reported = 0;
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        if (SS2HookLoggingEnabled() && frame >= reported + 1800)
        {
            reported = frame;
            ContextLog("[SHADOWFX] Frame=" + std::to_string(frame) +
                " GlowMask=" + std::to_string(g_actorShadows.GlowEnabled() ? 1 : 0) +
                " GlowMarks=" + std::to_string(g_actorShadows.GlowMarks()) +
                " AlphaShaders=" + std::to_string(g_actorShadows.AlphaShadersReady() ? 1 : 0) +
                " AlphaCasters=" + std::to_string(g_actorShadows.AlphaCasters()) +
                " GlowSkipped=" + std::to_string(g_glowSkipped.load()) +
                " GlowUnknown=" + std::to_string(g_glowUnknown.load()) +
                " MapSlotsDrawn=" + std::to_string(g_actorShadows.SlotsDrawn()) +
                " MapSlotsReused=" + std::to_string(g_actorShadows.SlotsReused()) +
                " SmoothNormalShader=" + std::to_string(g_actorShadows.SmoothNormalShaderReady() ? 1 : 0) +
                " NormalVS=" + std::to_string(MutantScreenShadows::NormalShaderCount()) +
                " SmoothNormalDraws=" + std::to_string(g_actorShadows.NormalMarks()));
        }
    }
    SettingsMenuAtPresent(chain);
    // Catch any swap chain size change that bypassed ResizeBuffers/ResizeBuffers1.
    if (chain)
    {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(chain->GetDesc(&desc)) &&
            desc.BufferDesc.Width >= 640 && desc.BufferDesc.Height >= 480 &&
            ss2ngx::IsInitialized() &&
            (desc.BufferDesc.Width != DLSSOutputWidth() ||
             desc.BufferDesc.Height != DLSSOutputHeight()))
        {
            static UINT s_lastAttemptW = 0, s_lastAttemptH = 0;
            if (desc.BufferDesc.Width != s_lastAttemptW ||
                desc.BufferDesc.Height != s_lastAttemptH)
            {
                s_lastAttemptW = desc.BufferDesc.Width;
                s_lastAttemptH = desc.BufferDesc.Height;
                ContextHookOnBeforeResize(chain);
                ContextHookOnAfterResize(chain, desc.BufferDesc.Width, desc.BufferDesc.Height);
            }
        }
    }
}

