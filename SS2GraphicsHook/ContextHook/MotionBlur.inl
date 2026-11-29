// ContextHook/MotionBlur.inl
// Character motion vectors for the upscaler and character motion blur
// ([MotionBlur]; see ActorVelocity.h and ActorMotionBlur.h).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

#include "../ActorVelocity.h"
static ActorVelocity g_actorVelocity;
#include "../ActorMotionBlur.h"
static ActorMotionBlur g_actorMotionBlur;
static ActorMotionBlurConfig g_actorMotionBlurConfig{};
static void ActorMotionBlurLoadConfig()
{
    static unsigned loadedGeneration = 0;
    if (loadedGeneration == g_configGeneration) return;
    const std::wstring& path = HookIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    loadedGeneration = g_configGeneration;
    const wchar_t* section = L"MotionBlur";
    auto number = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t defaultText[64]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.8g",
            static_cast<double>(fallback));
        wchar_t text[128]{};
        GetPrivateProfileStringW(section, key, defaultText, text,
            static_cast<DWORD>(_countof(text)), path.c_str());
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        const float result = end != text && std::isfinite(value) ?
            static_cast<float>(value) : fallback;
        return (std::max)(lo, (std::min)(hi, result));
    };
    auto& cfg = g_actorMotionBlurConfig;
    cfg.enabled = GetPrivateProfileIntW(section, L"Enabled", 0, path.c_str()) != 0;
    cfg.strength = number(L"Strength", 0.5f, 0.0f, 2.0f);
    cfg.maxPixels = number(L"MaxPixels", 32.0f, 1.0f, 32.0f);
    cfg.samples = (std::max)(4u, (std::min)(32u,
        GetPrivateProfileIntW(section, L"Samples", 12, path.c_str())));
    cfg.debugView = (std::min)(1u,
        GetPrivateProfileIntW(section, L"DebugView", 0, path.c_str()));
    ContextLog("[BLUR] CONFIG Enabled=" + std::to_string(cfg.enabled ? 1 : 0) +
        " Strength=" + std::to_string(cfg.strength) +
        " MaxPixels=" + std::to_string(cfg.maxPixels) +
        " Samples=" + std::to_string(cfg.samples));
}
// Overlays captured actor motion on the camera motion vectors that the
// upscaler is about to read. Call right after the camera vectors are made.
static void ActorVelocityWriteMotion(ID3D11DeviceContext* context,
    uint64_t frame)
{
    // Character motion vectors for the upscaler are always on.
    static const bool enabled = true;
    static const float maxPixels = static_cast<float>(GetPrivateProfileIntW(
        L"ActorShadows", L"MotionVectorMaxPixels", 256,
        HookIniPath().c_str()));
    // The pass also feeds the character motion blur, which needs it even
    // when the upscaler is not given character motion vectors.
    ActorMotionBlurLoadConfig();
    const bool blur = g_actorMotionBlurConfig.enabled;
    if ((!enabled && !blur) || !g_actorShadowConfig.enabled || !context) return;
    // Compiled at the first world frame, before any actor is on screen.
    if (!g_actorVelocity.Prepare(context, &CompileHookShader)) return;
    ActorVelocity::Batch batches[ActorVelocity::MaxBatches]{};
    UINT count = 0;
    const UINT available = g_actorShadows.CapturedBatchCount(frame);
    for (UINT i = 0; i < available && count < ActorVelocity::MaxBatches; ++i)
        if (g_actorShadows.CapturedBatch(i, &batches[count].buffer,
                &batches[count].count, &batches[count].actorKey))
            ++count;
    UINT width = 0, height = 0;
    if (g_cameraMotionTexture)
    {
        D3D11_TEXTURE2D_DESC desc{};
        g_cameraMotionTexture->GetDesc(&desc);
        width = desc.Width; height = desc.Height;
    }
    // The depth must be the image the motion vectors describe.
    if (g_dlssWorldDepthTexture)
    {
        D3D11_TEXTURE2D_DESC depthDesc{};
        g_dlssWorldDepthTexture->GetDesc(&depthDesc);
        if (depthDesc.Width != width || depthDesc.Height != height)
            width = height = 0;
    }
    float jitterX = 0.0f, jitterY = 0.0f;
    uint64_t jitterFrame = 0;
    if (!GetCurrentWorldJitter(&jitterX, &jitterY, &jitterFrame) ||
        jitterFrame != g_currentWorldCamera.frame)
        jitterX = jitterY = 0.0f;
    float viewProjection[16]{};
    bool haveCamera = false;
    if (blur)
    {
        float projection[16]{}, view[16]{}, camera[3]{};
        haveCamera = GetCurrentWorldCameraState(projection, view, camera, nullptr);
        for (int r = 0; haveCamera && r < 4; ++r)
            for (int c = 0; c < 4; ++c)
            {
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) sum += view[r * 4 + k] * projection[k * 4 + c];
                viewProjection[r * 4 + c] = sum;
            }
    }
    const bool drawn = g_actorVelocity.Render(context, frame, batches, count,
        enabled ? g_cameraMotionRTV : nullptr, g_dlssWorldDepthDSV, width, height,
        jitterX, jitterY, maxPixels, g_originalExecuteCommandList,
        haveCamera ? viewProjection : nullptr, blur && haveCamera);
    static uint64_t logs = 0;
    if (count && (++logs <= 12 || logs % 600 == 0))
        ContextLog("[ACTOR] MOTION Frame=" + std::to_string(frame) +
            " Batches=" + std::to_string(count) +
            " Drawn=" + std::to_string(g_actorVelocity.LastDrawn()) +
            " Unmatched=" + std::to_string(g_actorVelocity.LastUnmatched()) +
            " Applied=" + std::to_string(drawn ? 1 : 0) +
            " Error=" + g_actorVelocity.Error());
}

static void RunMotionBlurPass(ID3D11DeviceContext* context, uint64_t frame)
{
    // Character motion blur: the last change to the world image
    // before upscaling, so shadows and lighting are blurred with it.
    GpuProfiler::Mark(context, "MotionBlur");
    ActorMotionBlurLoadConfig();
    if (g_actorMotionBlurConfig.enabled && g_dlssWorldColorTexture &&
        g_dlssWorldColorSRV && g_dlssWorldDepthSRV)
    {
        ID3D11ShaderResourceView* objectMotion =
            g_actorVelocity.ObjectMotion(frame);
        float blurProjection[16]{}, blurView[16]{}, blurCamera[3]{};
        if (objectMotion && GetCurrentWorldCameraState(blurProjection,
                blurView, blurCamera, nullptr))
        {
            const bool blurred = g_actorMotionBlur.Execute(context,
                frame, g_dlssWorldColorTexture, g_dlssWorldColorSRV,
                g_dlssWorldDepthSRV, objectMotion, blurProjection,
                g_actorMotionBlurConfig, &CompileHookShader,
                g_originalExecuteCommandList);
            if (blurred)
                context->CopyResource(g_dlssWorldColorTexture,
                    g_actorMotionBlur.Output());
            static uint64_t blurLogs = 0;
            if (++blurLogs <= 8 || blurLogs % 600 == 0 || !blurred)
            {
                static uint64_t failures = 0;
                if (blurred || ++failures <= 8)
                    ContextLog("[BLUR] Frame=" + std::to_string(frame) +
                        " Applied=" + std::to_string(blurred ? 1 : 0) +
                        " Error=" + g_actorMotionBlur.Error());
            }
        }
    }
}
