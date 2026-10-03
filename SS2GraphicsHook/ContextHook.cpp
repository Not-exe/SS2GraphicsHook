/*
    System Shock 2: 25th Anniversary Remaster
    Clean D3D11 world-resource / camera-motion capture for Streamline.

    Proven KEX world pass:
      - CB0 VS b0, write #6
      - Projection floats 0..15
      - World->view floats 16..31
      - Camera position floats 208..210
      - 2560x1440 R8G8B8A8_UNORM scene color
      - 2560x1440 R32_TYPELESS / D32_FLOAT scene depth
      - Generated R32G32_FLOAT camera motion
        convention: previous pixel - current pixel

    The D3D11 runtime repeatedly restores Draw-family vtable entries,
    so the existing near-draw re-arm logic is intentionally preserved.
*/

// Restore the redirected low-resolution world depth into KEX's original
// output-resolution D32 resource before native full-resolution depth consumers
// run. KEX reconstructs a full-resolution screen-space auxiliary/normal buffer
// during the world-lighting phase, before the later NGX/post handoff; restoring
// only at post time is therefore too late for native SSAO.
#define SS2_DEPTH_COPYBACK_EXPERIMENT 1
#define SS2_V13_BLOOM_MODE 0 // V14 bloom fix: no black SRV substitution
// Bloom/world synchronization repair. V17 first replays KEX's own captured
// extraction when the engine omits it. The generated V15 bloom remains an
// emergency fallback only; black substitution is the final safety path.
#define SS2_BLOOM_GENERATE_UNSYNCED_FALLBACK 1
#define SS2_BLOOM_SUPPRESS_UNSYNCED 1
#define SS2_BLOOM_SYNC_LOG_EVERY_COMPOSITE 1
// V16 retains the post-copyback pipeline in memory and writes it only when
// KEX reaches the final composite without a current-frame bloom extraction.
// The previous synchronized frame is emitted beside the missed frame.
#define SS2_BLOOM_PIPELINE_TRACE 0
// Replay KEX's captured original bright-pass draw immediately before its
// first blur pass when the engine omitted extraction for the current frame.
#define SS2_BLOOM_REPLAY_KEX_EXTRACTION 1
// One-frame F9 diagnostic for the first-person weapon/environment depth pass.
// This is read-only tracing and does not change KEX depth behavior.
#define SS2_VIEWMODEL_DEPTH_TRACE 1
// Isolate KEX's final first-person mesh phase from environment depth while
// retaining a private depth buffer for correct weapon/hand self-occlusion.
#define SS2_VIEWMODEL_DEPTH_ISOLATION 1
#include "ContextHook.h"
#include <d3d11_4.h>
#include "DeviceHook.h"
#include "SS2NGXDLSSBridge.h"
#include "bend_sss_cpu.h"
#include "HybridDynamicShadows.h"
#include "MutantScreenShadows.h"
#include "ActorRoomLightAdapter.h"
#include "ActorOffscreenPoseProbe.h"
#include "HookLogConfig.h"
#include "PPMCaptureConfig.h"

#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <cstring>
#include <cstdlib> // V12: parse bounded post-pass stage index
#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "AnimatedDrawProbe.h"
#include "DrawIsolationProbe.h"
#include "ObjectIsolationProbe.h"
#include "ActorMeshProfiles.h"
#include "MutantLightProbe.h"

// Forward declaration used by the camera-motion constant builder below.
bool GetCurrentWorldJitter(float* outJitterX, float* outJitterY, uint64_t* outFrame);

// Full-resolution native-depth replay used to keep KEX SSAO in its original
// raster space while the visible world renders at DLSS input resolution.
static bool NativeFullResDepthReplayReady(uint64_t frame);
static uint32_t NativeFullResDepthReplayCountForFrame(uint64_t frame);

static bool g_candidateBoundAsOMUAV = false;
static int g_candidateOMUAVSlot = -1;
static bool g_candidateBoundAsRTV = false;
static int g_candidateRTVSlot = -1;
static bool g_candidateBoundAsCSUAV = false;
static int g_candidateCSUAVSlot = -1;

// Internal deferred draw used by the screen-space shadow composite.
// Bypass the game-draw diagnostics when this flag is set.
static thread_local bool g_insideSSSRecording = false;

// Additional Present-boundary diagnostic; definitions below the existing probe.
static void V9CaptureLightROI(ID3D11DeviceContext*, ID3D11Texture2D*, const char*);
static bool V9BloomBefore(ID3D11DeviceContext*, ID3D11Texture2D**);
static void V11CaptureLightingProducer(ID3D11DeviceContext*);
static void TraceRemainingDraw(ID3D11DeviceContext*, const char*, UINT, UINT);
static void TraceRemainingDispatch(ID3D11DeviceContext*, const char*);
static void TraceRemainingCommandList(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
static void TraceRemainingUAVBind(ID3D11DeviceContext*, const char*, UINT,
    UINT, ID3D11UnorderedAccessView* const*);
static void V16BloomTraceBegin(uint64_t);
static void V16BloomTraceDraw(ID3D11DeviceContext*, const char*,
    UINT64, UINT64, INT64, UINT64);
static void V16BloomTraceDispatch(ID3D11DeviceContext*, UINT, UINT, UINT);
static void V16BloomTraceMarker(const char*);
static void V16BloomTraceComposite(bool);
static void V17RememberCurrentWorldSRV(uint64_t,UINT,UINT,
    ID3D11ShaderResourceView* const*);
static bool V11CaptureThisFrame();
static void V18TraceDraw(ID3D11DeviceContext*, const char*,
    UINT64, UINT64, INT64, UINT64);
static void V18TraceOMBind(const char*, UINT,
    ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
    ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
static void V19ObserveOMBind(UINT, ID3D11RenderTargetView* const*,
    ID3D11DepthStencilView*);
static void V20ObserveProjectionWrite(const float*, size_t);

// Screen-space shadow output is generated later at the world->post boundary.
static ID3D11Texture2D* SSSGetOutputTextureForFrame(uint64_t frame);
static ID3D11ShaderResourceView* SSSGetOutputSRVForFrame(uint64_t frame);

static uint64_t g_drawIndexedCount = 0;
static uint64_t g_drawCount = 0;
static uint64_t g_drawIndexedInstancedCount = 0;
static uint64_t g_drawInstancedCount = 0;

// ---------------------------------------------------------
// Logging
// ---------------------------------------------------------

static std::wstring SSSGetIniPath();

static bool SS2SSSFileLoggingEnabled()
{
    static const bool enabled = GetPrivateProfileIntW(
        L"Logging", L"SS2SSS", 0, SSSGetIniPath().c_str()) != 0;
    return enabled;
}

static bool SS2ConstantBufferDumpsEnabled()
{
    static const bool enabled = GetPrivateProfileIntW(
        L"Capture", L"WriteConstantBuffers", 0,
        SSSGetIniPath().c_str()) != 0;
    return enabled;
}

static void ContextLogImpl(const std::string& message)
{
    const bool sssMessage = message.compare(0, 5, "[SSS]") == 0;
    const bool generalLogging = SS2HookLoggingEnabled();
    const bool sssLogging = sssMessage && SS2SSSFileLoggingEnabled();
    if (!generalLogging && !sssLogging) return;
    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ContextLogImpl),
        &self
    );

    wchar_t modulePath[MAX_PATH]{};

    GetModuleFileNameW(
        self,
        modulePath,
        MAX_PATH
    );

    std::wstring path = modulePath;

    size_t slash = path.find_last_of(L"\\/");

    if (slash != std::wstring::npos)
        path.resize(slash + 1);

    if (sssLogging)
    {
        std::ofstream sssLog(path + L"SS2SSS.log", std::ios::app);
        if (sssLog) sssLog << message << std::endl;
        OutputDebugStringA((message + "\n").c_str());
    }

    if (!generalLogging) return;

    path += L"SS2GraphicsHook.log";

    std::ofstream log(path, std::ios::app);

    if (log)
        log << message << std::endl;
}

// Avoid evaluating diagnostic string expressions when both log sinks are off.
// ContextLogImpl still filters the SSS-only sink by message prefix.
#define ContextLog(message) do { \
    if (SS2HookLoggingEnabled() || SS2SSSFileLoggingEnabled()) \
        ContextLogImpl(message); \
} while (false)

// ---------------------------------------------------------
// Frame tracking
// ---------------------------------------------------------

static std::atomic<uint64_t> g_frame{ 0 };
static std::atomic<uint64_t> g_sssHandoffCount{ 0 };

void ContextHookSetFrame(uint64_t frame)
{
    g_frame.store(frame, std::memory_order_relaxed);
    static uint32_t presentCalls = 0;
    if (++presentCalls == 240 &&
        g_sssHandoffCount.load(std::memory_order_relaxed) == 0)
        ContextLog("[SSS] V36: 240 Present frames without world->post handoff; shadows cannot run on this render path");
}

static const char* FormatName(DXGI_FORMAT format);

// ---------------------------------------------------------
// Full-resolution renderable texture inspection
// ---------------------------------------------------------

static constexpr UINT kInspectWidth = 2560;
static constexpr UINT kInspectHeight = 1440;
static constexpr size_t kMaxFullResTextures = 32;
static constexpr int kMaxDumpsPerTexture = 3;
static constexpr uint64_t kDumpFrameSpacing = 30;

struct FullResTextureInfo
{
    ID3D11Texture2D* texture = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    int id = -1;
    int dumpCount = 0;
    uint64_t lastDumpFrame = 0;
};

static FullResTextureInfo g_fullResTextures[kMaxFullResTextures]{};
static size_t g_fullResTextureCount = 0;

static bool IsInspectableFullResTexture(
    const D3D11_TEXTURE2D_DESC& desc)
{
    if (desc.Width != kInspectWidth ||
        desc.Height != kInspectHeight)
    {
        return false;
    }

    if (desc.SampleDesc.Count != 1)
        return false;

    // We are interested in textures that can participate in rendering.
    if ((desc.BindFlags &
        (D3D11_BIND_RENDER_TARGET |
            D3D11_BIND_UNORDERED_ACCESS)) == 0)
    {
        return false;
    }

    return true;
}

static int FindFullResTexture(
    ID3D11Texture2D* texture)
{
    if (!texture)
        return -1;

    for (size_t i = 0; i < g_fullResTextureCount; ++i)
    {
        if (g_fullResTextures[i].texture == texture)
            return static_cast<int>(i);
    }

    return -1;
}

static int RegisterFullResTexture(
    ID3D11Texture2D* texture,
    const char* discoveredAs)
{
    if (!texture)
        return -1;

    int existing = FindFullResTexture(texture);
    if (existing >= 0)
        return existing;

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);

    if (!IsInspectableFullResTexture(desc))
        return -1;

    if (g_fullResTextureCount >= kMaxFullResTextures)
        return -1;

    const size_t index = g_fullResTextureCount++;
    FullResTextureInfo& info = g_fullResTextures[index];

    texture->AddRef();

    info.texture = texture;
    info.desc = desc;
    info.id = static_cast<int>(index);
    info.dumpCount = 0;
    info.lastDumpFrame = 0;

    std::ostringstream ss;
    ss << "*** FULLRES[" << info.id << "] REGISTERED"
        << " via=" << (discoveredAs ? discoveredAs : "unknown")
        << " Texture=" << texture
        << " Size=" << desc.Width << "x" << desc.Height
        << " Format=" << FormatName(desc.Format)
        << "(" << static_cast<int>(desc.Format) << ")"
        << " Bind=0x" << std::hex << std::uppercase
        << desc.BindFlags;

    ContextLog(ss.str());

    return info.id;
}

static int RegisterFullResTextureFromView(
    ID3D11View* view,
    const char* discoveredAs)
{
    if (!view)
        return -1;

    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);

    if (!resource)
        return -1;

    ID3D11Texture2D* texture = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture)
    );

    resource->Release();

    if (FAILED(hr) || !texture)
        return -1;

    const int id =
        RegisterFullResTexture(texture, discoveredAs);

    texture->Release();
    return id;
}

static bool DumpFullResTexture(
    ID3D11DeviceContext* context,
    FullResTextureInfo& info,
    const char* reason)
{
    if (!SS2PPMCaptureEnabled()) return false;
    if (!context || !info.texture)
    {
        ContextLog("*** FULLRES dump failed: null context/texture ***");
        return false;
    }

    if (info.dumpCount >= kMaxDumpsPerTexture)
        return false;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    if (info.lastDumpFrame != 0 &&
        frame - info.lastDumpFrame < kDumpFrameSpacing)
    {
        return false;
    }

    const DXGI_FORMAT format = info.desc.Format;

    const bool supported =
        format == DXGI_FORMAT_R8G8B8A8_UNORM ||
        format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        format == DXGI_FORMAT_R8G8B8A8_SNORM ||
        format == DXGI_FORMAT_B8G8R8A8_UNORM;

    if (!supported)
    {
        if (info.dumpCount == 0)
        {
            ContextLog(
                "*** FULLRES[" +
                std::to_string(info.id) +
                "] dump skipped: unsupported PPM format " +
                std::to_string(static_cast<int>(format))
            );

            // Mark unsupported resources so we do not spam this line.
            info.dumpCount = kMaxDumpsPerTexture;
        }

        return false;
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);

    if (!device)
    {
        ContextLog(
            "*** FULLRES[" +
            std::to_string(info.id) +
            "] dump failed: context->GetDevice returned NULL"
        );
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = info.desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;

    ID3D11Texture2D* staging = nullptr;

    HRESULT hr = device->CreateTexture2D(
        &stagingDesc,
        nullptr,
        &staging
    );

    if (FAILED(hr) || !staging)
    {
        std::ostringstream ss;
        ss << "*** FULLRES[" << info.id
            << "] dump failed: CreateTexture2D staging HRESULT=0x"
            << std::hex << std::uppercase
            << static_cast<unsigned long>(hr);
        ContextLog(ss.str());

        device->Release();
        return false;
    }

    context->CopyResource(staging, info.texture);

    D3D11_MAPPED_SUBRESOURCE mapped{};

    hr = context->Map(
        staging,
        0,
        D3D11_MAP_READ,
        0,
        &mapped
    );

    if (FAILED(hr))
    {
        std::ostringstream ss;
        ss << "*** FULLRES[" << info.id
            << "] dump failed: Map HRESULT=0x"
            << std::hex << std::uppercase
            << static_cast<unsigned long>(hr);
        ContextLog(ss.str());

        staging->Release();
        device->Release();
        return false;
    }

    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&DumpFullResTexture),
        &self
    );

    wchar_t modulePath[MAX_PATH]{};

    GetModuleFileNameW(
        self,
        modulePath,
        MAX_PATH
    );

    std::wstring path = modulePath;
    const size_t slash = path.find_last_of(L"\\/");

    if (slash != std::wstring::npos)
        path.resize(slash + 1);

    std::wostringstream filename;
    filename
        << L"fullres_"
        << std::setw(2)
        << std::setfill(L'0')
        << info.id
        << L"_fmt"
        << static_cast<int>(format)
        << L"_dump"
        << info.dumpCount
        << L"_frame"
        << frame
        << L".ppm";

    path += filename.str();

    std::ofstream out(
        path,
        std::ios::binary
    );

    bool success = false;

    if (!out)
    {
        ContextLog(
            "*** FULLRES[" +
            std::to_string(info.id) +
            "] dump failed: could not open output PPM file"
        );
    }

    if (out)
    {
        out
            << "P6\n"
            << info.desc.Width
            << " "
            << info.desc.Height
            << "\n255\n";

        for (UINT y = 0; y < info.desc.Height; ++y)
        {
            const unsigned char* row =
                static_cast<const unsigned char*>(mapped.pData) +
                static_cast<size_t>(y) * mapped.RowPitch;

            for (UINT x = 0; x < info.desc.Width; ++x)
            {
                const unsigned char* px =
                    row + static_cast<size_t>(x) * 4;

                unsigned char rgb[3]{};

                if (format == DXGI_FORMAT_R8G8B8A8_SNORM)
                {
                    rgb[0] = static_cast<unsigned char>(
                        static_cast<int>(
                            static_cast<signed char>(px[0])
                            ) + 128
                        );

                    rgb[1] = static_cast<unsigned char>(
                        static_cast<int>(
                            static_cast<signed char>(px[1])
                            ) + 128
                        );

                    rgb[2] = static_cast<unsigned char>(
                        static_cast<int>(
                            static_cast<signed char>(px[2])
                            ) + 128
                        );
                }
                else if (format == DXGI_FORMAT_B8G8R8A8_UNORM)
                {
                    rgb[0] = px[2];
                    rgb[1] = px[1];
                    rgb[2] = px[0];
                }
                else
                {
                    rgb[0] = px[0];
                    rgb[1] = px[1];
                    rgb[2] = px[2];
                }

                out.write(
                    reinterpret_cast<const char*>(rgb),
                    3
                );
            }
        }

        success = true;
    }

    context->Unmap(staging, 0);
    staging->Release();
    device->Release();

    if (success)
    {
        info.lastDumpFrame = frame;
        ++info.dumpCount;

        ContextLog(
            "*** FULLRES[" +
            std::to_string(info.id) +
            "] DUMPED after " +
            (reason ? reason : "unknown") +
            " Frame=" +
            std::to_string(frame)
        );
    }

    return success;
}

static void DumpCurrentlyBoundGraphicsFullResTextures(
    ID3D11DeviceContext* context,
    const char* reason)
{
    if (!context)
        return;

    ID3D11RenderTargetView*
        rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};

    ID3D11UnorderedAccessView*
        uavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};

    context->OMGetRenderTargetsAndUnorderedAccessViews(
        D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT,
        rtvs,
        nullptr,
        0,
        D3D11_PS_CS_UAV_REGISTER_COUNT,
        uavs
    );

    for (UINT i = 0;
        i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
        ++i)
    {
        if (rtvs[i])
        {
            const int id =
                RegisterFullResTextureFromView(
                    rtvs[i],
                    "OM RTV"
                );

            if (id >= 0)
                DumpFullResTexture(
                    context,
                    g_fullResTextures[id],
                    reason
                );

            rtvs[i]->Release();
        }
    }

    for (UINT i = 0;
        i < D3D11_PS_CS_UAV_REGISTER_COUNT;
        ++i)
    {
        if (uavs[i])
        {
            const int id =
                RegisterFullResTextureFromView(
                    uavs[i],
                    "OM UAV"
                );

            if (id >= 0)
                DumpFullResTexture(
                    context,
                    g_fullResTextures[id],
                    reason
                );

            uavs[i]->Release();
        }
    }
}

static void DumpFullResSRVViews(
    ID3D11DeviceContext* context,
    const char* stage,
    UINT StartSlot,
    UINT NumViews,
    ID3D11ShaderResourceView* const* ppViews)
{
    if (!context || !ppViews)
        return;

    for (UINT i = 0; i < NumViews; ++i)
    {
        ID3D11ShaderResourceView* view = ppViews[i];

        if (!view)
            continue;

        const int id =
            RegisterFullResTextureFromView(
                view,
                stage
            );

        if (id < 0)
            continue;

        ContextLog(
            "*** FULLRES[" +
            std::to_string(id) +
            "] bound as " +
            stage +
            " SRV Slot=" +
            std::to_string(StartSlot + i) +
            " Frame=" +
            std::to_string(
                g_frame.load(std::memory_order_relaxed)
            )
        );

        if (SS2PPMCaptureEnabled() && !DumpFullResTexture(
            context,
            g_fullResTextures[id],
            stage))
        {
            FullResTextureInfo& info =
                g_fullResTextures[id];

            if (info.dumpCount < kMaxDumpsPerTexture)
            {
                ContextLog(
                    "*** FULLRES[" +
                    std::to_string(id) +
                    "] dump attempt did not produce a file"
                );
            }
        }
    }
}

static void DumpCurrentlyBoundComputeFullResTextures(
    ID3D11DeviceContext* context,
    const char* reason)
{
    if (!context)
        return;

    ID3D11UnorderedAccessView*
        uavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};

    context->CSGetUnorderedAccessViews(
        0,
        D3D11_PS_CS_UAV_REGISTER_COUNT,
        uavs
    );

    for (UINT i = 0;
        i < D3D11_PS_CS_UAV_REGISTER_COUNT;
        ++i)
    {
        if (!uavs[i])
            continue;

        const int id =
            RegisterFullResTextureFromView(
                uavs[i],
                "CS UAV"
            );

        if (id >= 0)
            DumpFullResTexture(
                context,
                g_fullResTextures[id],
                reason
            );

        uavs[i]->Release();
    }
}

// ---------------------------------------------------------
// Constant-buffer / camera-matrix discovery
// ---------------------------------------------------------

static constexpr size_t kMaxTrackedConstantBuffers = 48;
static constexpr int kMaxCBDumpsPerBuffer = 3;
static constexpr uint64_t kCBDumpFrameSpacing = 30;
static constexpr UINT kMinInterestingCBSize = 64;
static constexpr UINT kMaxInterestingCBSize = 4096;

struct ConstantBufferInfo
{
    ID3D11Buffer* buffer = nullptr;
    D3D11_BUFFER_DESC desc{};
    int id = -1;
    int dumpCount = 0;
    uint64_t lastDumpFrame = 0;

    // Map/Unmap tracing: preserve every write instead of overwriting
    // files that occur in the same frame.
    uint64_t mapWriteSequence = 0;
    uint64_t mapFrame = UINT64_MAX;
    uint32_t mapWritesThisFrame = 0;
};

static ConstantBufferInfo
g_constantBuffers[kMaxTrackedConstantBuffers]{};

static size_t g_constantBufferCount = 0;

struct ActiveProjectionState
{
    bool valid = false;
    uint64_t serial = 0;
    uint64_t lastLoggedDrawSerial = 0;

    float A = 0.0f;
    float B = 0.0f;
    float C = 0.0f;
    float D = 0.0f;

    float nearAbs = 0.0f;
    float farAbs = 0.0f;

    float xScale = 0.0f;
    float yScale = 0.0f;

    uint64_t frame = 0;
    uint32_t writeInFrame = 0;
    uint64_t sequence = 0;

    // Draw-epoch diagnostics: counts every draw executed while this
    // projection remains active, until CB0 switches to another matrix.
    uint64_t drawCalls = 0;
    uint64_t drawIndexedCalls = 0;
    uint64_t drawNonIndexedCalls = 0;
    uint64_t drawInstancedCalls = 0;
    uint64_t totalElements = 0;

    ID3D11VertexShader* firstVS = nullptr;
    ID3D11PixelShader* firstPS = nullptr;
    ID3D11DepthStencilState* firstDepthState = nullptr;
    UINT firstStencilRef = 0;
};

static ActiveProjectionState g_activeProjection{};
static uint64_t g_projectionSerialCounter = 0;

static void ReleaseActiveProjectionCapturedState()
{
    if (g_activeProjection.firstVS)
    {
        g_activeProjection.firstVS->Release();
        g_activeProjection.firstVS = nullptr;
    }

    if (g_activeProjection.firstPS)
    {
        g_activeProjection.firstPS->Release();
        g_activeProjection.firstPS = nullptr;
    }

    if (g_activeProjection.firstDepthState)
    {
        g_activeProjection.firstDepthState->Release();
        g_activeProjection.firstDepthState = nullptr;
    }

    g_activeProjection.firstStencilRef = 0;
}

static void LogActiveProjectionEpochSummary()
{
    // Production build: projection epoch statistics disabled.
}



static ID3D11Texture2D* g_worldDepthTexture = nullptr;
static ID3D11Texture2D* g_worldDepthStaging = nullptr;

// Borrowed by the Streamline bridge through the accessors at the end
// of this file. These globals own one reference each.
static ID3D11Texture2D* g_worldSceneColorTexture = nullptr;
static ID3D11ShaderResourceView* g_worldSceneColorSRV = nullptr;
static ID3D11Texture2D* g_sceneColorSRVSourceTexture = nullptr;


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
static uint64_t g_viewmodelPrivateDepthFrame = UINT64_MAX;

static bool g_dlssLowResWorldTargetBound = false;
static bool g_dlssLowResWorldTargetsReady = false;
// Once KEX begins reading the finished world, all subsequent OM binds,
// clears and viewport changes must use the ORIGINAL KEX targets for this frame.
// Diagnostic: detect whether KEX unbinds the copied-back world SRV when it
// subsequently binds that same texture as an RTV, and inspect the next draw.
static uint64_t g_postBindProbeFrame = UINT64_MAX;
static unsigned int g_postBindProbeCount = 0;
static unsigned int g_postBindProbeDraws = 0;
static bool g_postBindProbePending = false;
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

static bool ViewUsesTexture2D(
    ID3D11View* view,
    ID3D11Texture2D* expectedTexture)
{
    if (!view || !expectedTexture)
        return false;

    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);

    if (!resource)
        return false;

    ID3D11Texture2D* texture = nullptr;
    const HRESULT hr =
        resource->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&texture));

    resource->Release();

    if (FAILED(hr) || !texture)
        return false;

    const bool match = texture == expectedTexture;
    texture->Release();
    return match;
}

// Snapshot the shader binding immediately after KEX rebinds the original
// world-color RTV. D3D11 normally unbinds an overlapping SRV at that moment.
static void ProbePostHandoffOMBinding(
    ID3D11DeviceContext* context,
    const char* via)
{
    if (!context || !IsDLSSPostProcessFrame() ||
        !g_worldSceneColorTexture)
        return;

    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_postBindProbeFrame != frame)
    {
        g_postBindProbeFrame = frame;
        g_postBindProbeCount = 0;
        g_postBindProbeDraws = 0;
    }
    if (g_postBindProbeCount >= 3)
        return;
    ++g_postBindProbeCount;

    ID3D11RenderTargetView* boundRTV = nullptr;
    ID3D11DepthStencilView* boundDSV = nullptr;
    context->OMGetRenderTargets(1, &boundRTV, &boundDSV);
    const bool worldRTV = ViewUsesTexture2D(boundRTV, g_worldSceneColorTexture);

    ID3D11ShaderResourceView* ps[8]{};
    context->PSGetShaderResources(0, 8, ps);
    std::ostringstream ss;
    ss << "*** DLSS POST OM STATE Frame=" << frame
       << " Via=" << via
       << " RTV=" << boundRTV
       << " OriginalWorldRTV=" << (worldRTV ? 1 : 0)
       << " OriginalDepthDSV=" << (ViewUsesTexture2D(boundDSV, g_worldDepthTexture) ? 1 : 0);
    for (unsigned int i=0; i<8; ++i)
    {
        ss << " PS" << i << "=" << ps[i];
        if (ps[i] && ViewUsesTexture2D(ps[i], g_worldSceneColorTexture))
            ss << "(WORLD)";
    }
    ContextLog(ss.str());

    for (auto*& v : ps) if (v) { v->Release(); v=nullptr; }
    if (boundRTV) boundRTV->Release();
    if (boundDSV) boundDSV->Release();
    if (worldRTV) g_postBindProbePending = true;
}

static void ReleaseViewmodelLayer();
static void ResetNativeAOTransparencyBoundary();

static void ReleaseDLSSLowResWorldTargets()
{
    ReleaseViewmodelLayer();
    ResetNativeAOTransparencyBoundary();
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

static bool EnsureDLSSLowResWorldTargets(
    ID3D11DeviceContext* context)
{
    if (!context ||
        !g_worldSceneColorTexture ||
        !g_worldDepthTexture)
    {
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
        const FLOAT* color =
            g_lastWorldColorClearFrame == frame
                ? g_lastWorldColorClearValue
                : g_lastWorldColorClearValue;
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
            ContextLog("*** DLSS FORENSIC MODE=NATIVE_LOWRES Render="+
                std::to_string(DLSSRenderWidth())+"x"+
                std::to_string(DLSSRenderHeight())+" Output="+
                std::to_string(DLSSOutputWidth())+"x"+
                std::to_string(DLSSOutputHeight())+
                " SkipIndexed=0 StateProbes=1 OverlayBufferReadback=1");
        ContextLog(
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
                ContextLog(std::string("*** DLSS WORLD PAIR TRACK Frame=") +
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



static std::atomic<uint64_t> g_heartbeatDrawCount{ 0 };
static std::atomic<uint64_t> g_heartbeatDrawIndexedCount{ 0 };
static std::atomic<uint64_t> g_heartbeatDrawInstancedCount{ 0 };
static std::atomic<uint64_t> g_heartbeatDrawIndexedInstancedCount{ 0 };
static std::atomic<uint64_t> g_heartbeatDrawAutoCount{ 0 };
static std::atomic<uint64_t> g_heartbeatDrawIndexedIndirectCount{ 0 };
static std::atomic<uint64_t> g_heartbeatDrawIndirectCount{ 0 };

static void LogDrawHookHeartbeat(
    const char* /*hookName*/,
    std::atomic<uint64_t>& counter)
{
    counter.fetch_add(
        1,
        std::memory_order_relaxed
    );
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

static bool IsFullResolutionD24Target(
    ID3D11DepthStencilView* dsv)
{
    if (!dsv)
        return false;

    ID3D11Resource* resource = nullptr;
    dsv->GetResource(&resource);

    if (!resource)
        return false;

    ID3D11Texture2D* texture = nullptr;

    const HRESULT hr =
        resource->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&texture)
        );

    resource->Release();

    if (FAILED(hr) || !texture)
        return false;

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    texture->Release();

    return
        desc.Width == DLSSOutputWidth() &&
        desc.Height == DLSSOutputHeight() &&
        desc.Format == DXGI_FORMAT_R24G8_TYPELESS;
}

static void LogDrawProjectionCorrelation(
    ID3D11DeviceContext* /*context*/,
    const char* /*drawName*/)
{
    // Production build: draw/projection correlation logging disabled.
}



static int FindConstantBuffer(ID3D11Buffer* buffer);
static bool LooksFiniteFloat(float value);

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

static int FindTrackedConstantBufferByResource(
    ID3D11Resource* resource)
{
    if (!resource)
        return -1;

    ID3D11Buffer* buffer = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Buffer),
        reinterpret_cast<void**>(&buffer)
    );

    if (FAILED(hr) || !buffer)
        return -1;

    const int id = FindConstantBuffer(buffer);
    buffer->Release();
    return id;
}



// ---------------------------------------------------------
// Projection / D24 depth-constant discovery
// ---------------------------------------------------------
// For a perspective projection, hardware depth is produced by
//
//     depth = clipZ / clipW
//
// and the Z/W part of a 4x4 projection can always be written as
//
//     depth = (A*z + B) / (C*z + D)
//
// For the usual D3D perspective matrix D is 0 and C is +/-1, so
// only A and B are really needed.  We log all four terms so this
// also catches reversed-Z, right-handed matrices, and less common forms.

static std::unordered_set<uint64_t> g_seenProjectionCandidates;

static uint64_t HashProjectionCandidate(
    int cbId,
    size_t floatBase,
    const float* m)
{
    uint64_t h = 1469598103934665603ull;

    auto mix = [&](const void* ptr, size_t bytes)
        {
            const unsigned char* p =
                reinterpret_cast<const unsigned char*>(ptr);

            for (size_t i = 0; i < bytes; ++i)
            {
                h ^= static_cast<uint64_t>(p[i]);
                h *= 1099511628211ull;
            }
        };

    mix(&cbId, sizeof(cbId));
    mix(&floatBase, sizeof(floatBase));
    mix(m, 16 * sizeof(float));
    return h;
}

static bool IsNearZero(float v, float eps = 1.0e-4f)
{
    return std::isfinite(v) && std::fabs(v) <= eps;
}

static bool IsNearAbsOne(float v, float eps = 0.02f)
{
    return std::isfinite(v) &&
        std::fabs(std::fabs(v) - 1.0f) <= eps;
}

static bool SolveDepthEndpoint(
    float A,
    float B,
    float C,
    float D,
    float depth,
    float& outZ)
{
    // depth = (A*z + B) / (C*z + D)
    // z = (B - depth*D) / (depth*C - A)
    const float denom = depth * C - A;

    if (!std::isfinite(denom) ||
        std::fabs(denom) < 1.0e-8f)
    {
        return false;
    }

    outZ = (B - depth * D) / denom;
    return std::isfinite(outZ);
}

static void LogDepthInterpretation(
    std::ostringstream& ss,
    const char* name,
    float A,
    float B,
    float C,
    float D)
{
    float z0 = 0.0f;
    float z1 = 0.0f;

    const bool have0 =
        SolveDepthEndpoint(A, B, C, D, 0.0f, z0);

    const bool have1 =
        SolveDepthEndpoint(A, B, C, D, 1.0f, z1);

    ss << " " << name
        << "{A=" << A
        << ",B=" << B
        << ",C=" << C
        << ",D=" << D;

    if (have0)
        ss << ",z@D0=" << z0;
    else
        ss << ",z@D0=INF";

    if (have1)
        ss << ",z@D1=" << z1;
    else
        ss << ",z@D1=INF";

    if (have0 && have1 &&
        z0 > 0.0f && z1 > 0.0f)
    {
        const float nearGuess = (std::min)(z0, z1);
        const float farGuess = (std::max)(z0, z1);

        ss << ",near~" << nearGuess
            << ",far~" << farGuess
            << ",reversed=" << (z0 > z1 ? 1 : 0);
    }

    ss << "}";
}

static bool LooksLikePerspectiveProjection(
    const float* m,
    float& outScore)
{
    outScore = 0.0f;

    if (!m)
        return false;

    for (int i = 0; i < 16; ++i)
    {
        if (!std::isfinite(m[i]))
            return false;
    }

    // Projection matrices should have meaningful X/Y scales.
    if (std::fabs(m[0]) < 0.05f ||
        std::fabs(m[0]) > 20.0f ||
        std::fabs(m[5]) < 0.05f ||
        std::fabs(m[5]) > 20.0f)
    {
        return false;
    }

    outScore += 2.0f;

    // Perspective matrices normally have m33 == 0.
    if (IsNearZero(m[15], 0.001f))
        outScore += 2.0f;
    else
        return false;

    // Depending on storage/mul convention, the perspective +/-1 is
    // usually m23 or m32.
    const bool p23 = IsNearAbsOne(m[11]);
    const bool p32 = IsNearAbsOne(m[14]);

    if (p23 || p32)
        outScore += 3.0f;
    else
        return false;

    // A pure projection is sparse outside its diagonal and Z/W block.
    const int sparseIndices[] =
    {
        1, 2, 3,
        4, 6, 7,
        8, 9,
        12, 13
    };

    int nearZeroCount = 0;

    for (int index : sparseIndices)
    {
        if (IsNearZero(m[index], 0.002f))
            ++nearZeroCount;
    }

    if (nearZeroCount >= 8)
        outScore += 2.0f;
    else if (nearZeroCount >= 6)
        outScore += 1.0f;
    else
        return false;

    // m22 normally carries the main depth coefficient.
    if (std::fabs(m[10]) > 1.0e-6f &&
        std::fabs(m[10]) < 100000.0f)
    {
        outScore += 1.0f;
    }

    return outScore >= 8.0f;
}

static void ScanProjectionDepthConstants(
    ConstantBufferInfo& info,
    const void* data,
    const char* reason,
    uint64_t frame,
    uint64_t sequence,
    uint32_t writeInFrame)
{
    if (!data || info.desc.ByteWidth < 64)
        return;

    const float* values =
        reinterpret_cast<const float*>(data);

    const size_t floatCount =
        info.desc.ByteWidth / sizeof(float);

    // Scan every float offset, not just float4 boundaries.  This catches
    // matrices embedded after scalar parameters as well as packed cbuffers.
    for (size_t base = 0;
        base + 15 < floatCount;
        ++base)
    {
        const float* m = values + base;
        float score = 0.0f;

        if (!LooksLikePerspectiveProjection(m, score))
            continue;

        const uint64_t sig =
            HashProjectionCandidate(info.id, base, m);

        // The projection normally stays constant for many frames. Log each
        // unique matrix only once; an FOV/resolution/depth-mode change creates
        // a new signature and will be logged again.
        if (!g_seenProjectionCandidates.insert(sig).second)
            continue;

        std::ostringstream ss;
        ss << std::fixed << std::setprecision(8);

        ss << "*** PROJECTION DEPTH CANDIDATE"
            << " CB[" << info.id << "]"
            << " Reason=" << (reason ? reason : "unknown")
            << " Frame=" << frame
            << " Write=" << writeInFrame
            << " Seq=" << sequence
            << " FloatBase=" << base
            << " Score=" << score
            << " XScale=" << m[0]
            << " YScale=" << m[5]
            << " ZWraw={m22=" << m[10]
            << ",m23=" << m[11]
            << ",m32=" << m[14]
            << ",m33=" << m[15] << "}";

        // Column-vector interpretation:
        // clipZ = m22*z + m23
        // clipW = m32*z + m33
        LogDepthInterpretation(
            ss,
            "COL",
            m[10], m[11], m[14], m[15]
        );

        // Row-vector interpretation:
        // clipZ = z*m22 + m32
        // clipW = z*m23 + m33
        LogDepthInterpretation(
            ss,
            "ROW",
            m[10], m[14], m[11], m[15]
        );

        ContextLog(ss.str());

        std::ostringstream rows;
        rows << std::fixed << std::setprecision(8)
            << "*** PROJECTION MATRIX CB[" << info.id << "]"
            << " Base=" << base << " : ";

        for (int r = 0; r < 4; ++r)
        {
            rows << "[";
            for (int c = 0; c < 4; ++c)
            {
                rows << m[r * 4 + c];
                if (c != 3) rows << ",";
            }
            rows << "]";
            if (r != 3) rows << " ";
        }

        ContextLog(rows.str());
    }
}

static bool IsLikelyMatrixBlock(const float* m, float& outScore)
{
    outScore = 0.0f;
    if (!m)
        return false;

    int finiteCount = 0;
    int nonZeroCount = 0;
    int nearOneCount = 0;
    int offDiagNonZero = 0;

    for (int i = 0; i < 16; ++i)
    {
        const float v = m[i];

        if (!std::isfinite(v))
            return false;

        ++finiteCount;

        if (std::fabs(v) > 1.0e-5f)
            ++nonZeroCount;

        if (std::fabs(std::fabs(v) - 1.0f) < 1.0e-3f)
            ++nearOneCount;

        const int row = i / 4;
        const int col = i % 4;

        if (row != col &&
            std::fabs(v) > 1.0e-4f)
        {
            ++offDiagNonZero;
        }
    }

    // Reject almost-empty blocks and the simple identity/color pattern
    // already observed in CB[1].
    if (finiteCount != 16 || nonZeroCount < 5)
        return false;

    const bool exactIdentityLike =
        std::fabs(m[0] - 1.0f) < 1.0e-4f &&
        std::fabs(m[5] - 1.0f) < 1.0e-4f &&
        std::fabs(m[10] - 1.0f) < 1.0e-4f &&
        std::fabs(m[1]) < 1.0e-5f &&
        std::fabs(m[2]) < 1.0e-5f &&
        std::fabs(m[4]) < 1.0e-5f &&
        std::fabs(m[6]) < 1.0e-5f &&
        std::fabs(m[8]) < 1.0e-5f &&
        std::fabs(m[9]) < 1.0e-5f;

    if (exactIdentityLike && offDiagNonZero <= 3)
        return false;

    // Rotation-ish row lengths. This also accepts view-projection matrices
    // because they tend to have substantial, coherent values in these rows.
    auto rowLen3 = [&](int r)
        {
            const float x = m[r * 4 + 0];
            const float y = m[r * 4 + 1];
            const float z = m[r * 4 + 2];
            return std::sqrt(x * x + y * y + z * z);
        };

    const float r0 = rowLen3(0);
    const float r1 = rowLen3(1);
    const float r2 = rowLen3(2);

    if (r0 > 0.05f && r0 < 10.0f) outScore += 1.0f;
    if (r1 > 0.05f && r1 < 10.0f) outScore += 1.0f;
    if (r2 > 0.05f && r2 < 10.0f) outScore += 1.0f;

    if (offDiagNonZero >= 2) outScore += 2.0f;
    if (offDiagNonZero >= 4) outScore += 1.0f;

    if (nonZeroCount >= 8) outScore += 1.0f;
    if (nearOneCount <= 8) outScore += 0.5f;

    // Perspective-style matrices often have a characteristic +/-1 in a
    // non-diagonal slot or non-trivial final row/column.
    if (std::fabs(std::fabs(m[11]) - 1.0f) < 0.01f ||
        std::fabs(std::fabs(m[14]) - 1.0f) < 0.01f ||
        std::fabs(m[12]) > 1.0e-4f ||
        std::fabs(m[13]) > 1.0e-4f ||
        std::fabs(m[14]) > 1.0e-4f)
    {
        outScore += 1.0f;
    }

    return outScore >= 4.0f;
}

static uint64_t HashBytesFNV1a(const void* data, size_t size)
{
    const unsigned char* bytes =
        reinterpret_cast<const unsigned char*>(data);

    uint64_t hash = 1469598103934665603ull;

    for (size_t i = 0; i < size; ++i)
    {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= 1099511628211ull;
    }

    return hash;
}



struct WorldCameraState
{
    bool valid = false;
    uint64_t frame = 0;
    uint64_t sequence = 0;

    float projection[16]{};
    float view[16]{};

    float cameraPos[3]{};
    float right[3]{};
    float up[3]{};
    float forward[3]{};
};

static WorldCameraState g_currentWorldCamera{};
static WorldCameraState g_previousWorldCamera{};


struct WorldJitterState
{
    bool valid = false;
    uint64_t frame = 0;

    // Jitter expressed in output/native raster pixels.
    float outputPixelsX = 0.0f;
    float outputPixelsY = 0.0f;

    // Jitter expressed in render-resolution pixels for NGX InJitterOffsetX/Y.
    float renderPixelsX = 0.0f;
    float renderPixelsY = 0.0f;

    // NDC offsets encoded into the projection matrix.
    float projectionNdcX = 0.0f;
    float projectionNdcY = 0.0f;

    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
};

static WorldJitterState g_currentWorldJitter{};
static WorldJitterState g_previousWorldJitter{};

static float HaltonSequence(uint32_t index, uint32_t base)
{
    float result = 0.0f;
    float fraction = 1.0f / static_cast<float>(base);

    while (index > 0)
    {
        result += fraction * static_cast<float>(index % base);
        index /= base;
        fraction /= static_cast<float>(base);
    }

    return result;
}

static void GetJitterOutputDimensions(
    uint32_t& outWidth,
    uint32_t& outHeight)
{
    outWidth = DLSSOutputWidth();
    outHeight = DLSSOutputHeight();

    if (g_worldSceneColorTexture)
    {
        D3D11_TEXTURE2D_DESC desc{};
        g_worldSceneColorTexture->GetDesc(&desc);

        if (desc.Width > 0 && desc.Height > 0)
        {
            outWidth = desc.Width;
            outHeight = desc.Height;
        }
    }
}

static void GetJitterRenderDimensions(
    uint32_t /*outputWidth*/,
    uint32_t /*outputHeight*/,
    uint32_t& renderWidth,
    uint32_t& renderHeight)
{
    // Use the exact dimensions returned by NGX for the selected INI mode.
    renderWidth = DLSSRenderWidth();
    renderHeight = DLSSRenderHeight();
}

static void UpdateWorldJitterForFrame(uint64_t frame)
{
    if (g_currentWorldJitter.valid &&
        g_currentWorldJitter.frame == frame)
    {
        return;
    }

    if (g_currentWorldJitter.valid &&
        g_currentWorldJitter.frame != frame)
    {
        g_previousWorldJitter = g_currentWorldJitter;
    }

    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    GetJitterOutputDimensions(outputWidth, outputHeight);

    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    GetJitterRenderDimensions(
        outputWidth,
        outputHeight,
        renderWidth,
        renderHeight);

    if (renderWidth == 0 || renderHeight == 0 ||
        outputWidth == 0 || outputHeight == 0)
    {
        g_currentWorldJitter = {};
        return;
    }

    // NVIDIA specifies jitter in *render-target pixel space*, with each
    // component remaining within [-0.5,+0.5].  The previous integration
    // generated output-pixel jitter and then shrank it by render/output,
    // which under-jittered SR modes.
    //
    // NVIDIA also recommends increasing the phase count with the square of
    // the upscale ratio.  Using the 2-D area ratio handles non-square ratios:
    //   phases = 8 * (outputW/renderW) * (outputH/renderH)
    const double pixelAreaRatio =
        (static_cast<double>(outputWidth) /
            static_cast<double>(renderWidth)) *
        (static_cast<double>(outputHeight) /
            static_cast<double>(renderHeight));

    const uint32_t phaseCount =
        (std::max)(8u, static_cast<uint32_t>(
            std::ceil(8.0 * pixelAreaRatio)));

    // Advance by rendered-world samples, not by Present frame number.  KEX can
    // skip/reuse Present frame IDs for world updates; indexing Halton directly
    // from g_frame can otherwise skip phases and collapse the sampling pattern.
    static uint64_t s_jitterSampleSerial = 0;
    const uint32_t sampleIndex =
        static_cast<uint32_t>(s_jitterSampleSerial % phaseCount) + 1u;
    ++s_jitterSampleSerial;

    const float renderJitterX =
        HaltonSequence(sampleIndex, 2u) - 0.5f;

    const float renderJitterY =
        HaltonSequence(sampleIndex, 3u) - 0.5f;

    WorldJitterState next{};
    next.valid = true;
    next.frame = frame;
    next.outputWidth = outputWidth;
    next.outputHeight = outputHeight;
    next.renderWidth = renderWidth;
    next.renderHeight = renderHeight;

    next.renderPixelsX = renderJitterX;
    next.renderPixelsY = renderJitterY;

    // Output-equivalent values are retained only for diagnostics.
    next.outputPixelsX =
        renderJitterX *
        (static_cast<float>(outputWidth) /
            static_cast<float>(renderWidth));

    next.outputPixelsY =
        renderJitterY *
        (static_cast<float>(outputHeight) /
            static_cast<float>(renderHeight));

    // These describe the equivalent NDC shift.  V26 does NOT write them into
    // the KEX projection matrix; the shift is applied through the viewport.
    next.projectionNdcX =
        (2.0f * renderJitterX) /
        static_cast<float>(renderWidth);

    next.projectionNdcY =
        (-2.0f * renderJitterY) /
        static_cast<float>(renderHeight);

    g_currentWorldJitter = next;

    static std::atomic<uint64_t> s_jitterLogCount{ 0 };
    const uint64_t logIndex =
        s_jitterLogCount.fetch_add(
            1,
            std::memory_order_relaxed) + 1;

    if (logIndex <= 16 || (logIndex % 600) == 0)
    {
        std::ostringstream ss;
        ss
            << "*** DLSS VIEWPORT JITTER"
            << " Frame=" << frame
            << " Serial=" << (s_jitterSampleSerial - 1)
            << " Phase=" << sampleIndex << "/" << phaseCount
            << " Render={"
            << std::fixed << std::setprecision(4)
            << next.renderPixelsX << ","
            << next.renderPixelsY << "}"
            << " OutputEquivalent={"
            << next.outputPixelsX << ","
            << next.outputPixelsY << "}"
            << " NDCEquivalent={"
            << next.projectionNdcX << ","
            << next.projectionNdcY << "}"
            << " OutputSize="
            << next.outputWidth << "x" << next.outputHeight
            << " RenderSize="
            << next.renderWidth << "x" << next.renderHeight;

        ContextLog(ss.str());
    }
}

static bool DLSSProjectionJitterEnabled()
{
    // Native mode has no temporal NGX reconstruction. Keep the world's
    // raster and shadow/depth sampling at stable pixel centers.
    if (ss2ngx::GetDLSSMode() == ss2ngx::DLSSMode::Native)
        return false;
    // Compatibility INI name retained from V25.  In V26 this toggle controls
    // DLSS temporal jitter, but the jitter is applied through the D3D11
    // viewport rather than by modifying KEX's projection matrix.
    static int cached = -1;
    if (cached >= 0)
        return cached != 0;

    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&DLSSProjectionJitterEnabled),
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

    wchar_t value[32]{};
    GetPrivateProfileStringW(
        L"DLSS.Features", L"ProjectionJitter", L"true",
        value, static_cast<DWORD>(_countof(value)), path.c_str());

    std::wstring textValue = value;
    std::transform(textValue.begin(), textValue.end(), textValue.begin(),
        [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

    cached = (textValue == L"0" || textValue == L"false" ||
              textValue == L"off" || textValue == L"no") ? 0 : 1;

    ContextLog(std::string("*** DLSS TEMPORAL CONFIG ProjectionJitter=") +
        (cached ? "1" : "0") +
        " Method=VIEWPORT RenderPixelSpace=1 RatioAwarePhases=1");
    return cached != 0;
}

static bool GetDLSSViewportJitterForFrame(
    uint64_t frame,
    float* outJitterX,
    float* outJitterY)
{
    if (outJitterX) *outJitterX = 0.0f;
    if (outJitterY) *outJitterY = 0.0f;

    if (!DLSSProjectionJitterEnabled())
        return false;

    UpdateWorldJitterForFrame(frame);

    if (!g_currentWorldJitter.valid ||
        g_currentWorldJitter.frame != frame)
    {
        return false;
    }

    if (outJitterX)
        *outJitterX = g_currentWorldJitter.renderPixelsX;
    if (outJitterY)
        *outJitterY = g_currentWorldJitter.renderPixelsY;

    return true;
}


static bool MaybeApplyProjectionJitter(
    float* values,
    size_t floatCount,
    uint64_t frame,
    uint64_t /*sequence*/,
    uint32_t writeInFrame)
{
    if (!values ||
        floatCount < 213 ||
        writeInFrame != 6)
    {
        return false;
    }

    if (!DLSSProjectionJitterEnabled())
        return false;

    const bool isMainWorldProjection =
        std::isfinite(values[0]) &&
        std::isfinite(values[5]) &&
        std::isfinite(values[10]) &&
        std::isfinite(values[11]) &&
        std::isfinite(values[14]) &&
        std::isfinite(values[15]) &&
        std::fabs(values[0] - 0.75000012f) < 0.001f &&
        std::fabs(values[5] - 1.33333337f) < 0.001f &&
        std::fabs(values[10] - (-1.00035954f)) < 0.001f &&
        std::fabs(values[11] - (-1.0f)) < 0.001f &&
        std::fabs(values[14] - (-0.18406615f)) < 0.001f &&
        std::fabs(values[15]) < 0.001f;

    if (!isMainWorldProjection)
        return false;

    UpdateWorldJitterForFrame(frame);

    // V26 deliberately leaves the shared KEX projection matrix untouched.
    // The same sub-pixel offset is applied later to the low-resolution D3D11
    // viewport.  This prevents KEX lighting/shadow code that reuses this
    // constant buffer from observing a temporally moving camera projection.
    return false;
}


static void CaptureWorldCameraState(
    const float* values,
    size_t floatCount,
    uint64_t frame,
    uint64_t sequence,
    uint32_t writeInFrame)
{
    if (!values ||
        floatCount < 213 ||
        writeInFrame != 6)
    {
        return;
    }

    // Reject startup/UI write-6 snapshots. The real 3D world projection
    // has the canonical KEX perspective signature discovered earlier.
    const bool worldProjection =
        std::fabs(values[0] - 0.75000012f) < 0.001f &&
        std::fabs(values[5] - 1.33333337f) < 0.001f &&
        std::fabs(values[10] - (-1.00035954f)) < 0.001f &&
        std::fabs(values[11] - (-1.0f)) < 0.001f &&
        std::fabs(values[14] - (-0.18406615f)) < 0.001f &&
        std::fabs(values[15]) < 0.001f;

    if (!worldProjection)
        return;

    WorldCameraState next{};
    next.valid = true;
    next.frame = frame;
    next.sequence = sequence;

    for (int i = 0; i < 16; ++i)
    {
        next.projection[i] = values[i];
        next.view[i] = values[16 + i];
    }

    // CB0 floats 208..210 are a direct camera-position copy.
    next.cameraPos[0] = values[208];
    next.cameraPos[1] = values[209];
    next.cameraPos[2] = values[210];

    // Row-vector world->view matrix:
    //
    // x_view = dot(world-eye, column0)
    // y_view = dot(world-eye, column1)
    // z_view = dot(world-eye, column2)
    //
    // Projection uses negative view-space Z forward, therefore:
    // right   = column0
    // up      = column1
    // forward = -column2
    next.right[0] = next.view[0];
    next.right[1] = next.view[4];
    next.right[2] = next.view[8];

    next.up[0] = next.view[1];
    next.up[1] = next.view[5];
    next.up[2] = next.view[9];

    next.forward[0] = -next.view[2];
    next.forward[1] = -next.view[6];
    next.forward[2] = -next.view[10];

    // Independently recover eye position from the affine view matrix.
    // For row-vector convention:
    //   t = -eye * R
    //   eye = -t * R^T
    const float tx = next.view[12];
    const float ty = next.view[13];
    const float tz = next.view[14];

    const float recoveredX =
        -(tx * next.view[0] +
            ty * next.view[1] +
            tz * next.view[2]);

    const float recoveredY =
        -(tx * next.view[4] +
            ty * next.view[5] +
            tz * next.view[6]);

    const float recoveredZ =
        -(tx * next.view[8] +
            ty * next.view[9] +
            tz * next.view[10]);

    const float errorX =
        recoveredX - next.cameraPos[0];

    const float errorY =
        recoveredY - next.cameraPos[1];

    const float errorZ =
        recoveredZ - next.cameraPos[2];

    const float positionError =
        std::sqrt(
            errorX * errorX +
            errorY * errorY +
            errorZ * errorZ
        );

    if (g_currentWorldCamera.valid &&
        g_currentWorldCamera.frame != frame)
    {
        g_previousWorldCamera =
            g_currentWorldCamera;
    }

    g_currentWorldCamera = next;

    // First few captures, then every 120th frame.
    static std::atomic<uint64_t>
        s_cameraCaptureCount{ 0 };

    const uint64_t captureIndex =
        s_cameraCaptureCount.fetch_add(
            1,
            std::memory_order_relaxed
        ) + 1;

    if (false)
    {
        std::ostringstream log;
        log
            << "*** WORLD CAMERA CAPTURED"
            << " Capture=" << captureIndex
            << " Frame=" << frame
            << " Seq=" << sequence
            << " Pos={"
            << std::fixed
            << std::setprecision(6)
            << next.cameraPos[0] << ","
            << next.cameraPos[1] << ","
            << next.cameraPos[2] << "}"
            << " RecoveredPos={"
            << recoveredX << ","
            << recoveredY << ","
            << recoveredZ << "}"
            << " PositionError="
            << positionError
            << " Right={"
            << next.right[0] << ","
            << next.right[1] << ","
            << next.right[2] << "}"
            << " Up={"
            << next.up[0] << ","
            << next.up[1] << ","
            << next.up[2] << "}"
            << " Forward={"
            << next.forward[0] << ","
            << next.forward[1] << ","
            << next.forward[2] << "}";

        ContextLog(log.str());
    }

    if (g_previousWorldCamera.valid &&
        g_previousWorldCamera.frame !=
        g_currentWorldCamera.frame)
    {
        const float dx =
            g_currentWorldCamera.cameraPos[0] -
            g_previousWorldCamera.cameraPos[0];

        const float dy =
            g_currentWorldCamera.cameraPos[1] -
            g_previousWorldCamera.cameraPos[1];

        const float dz =
            g_currentWorldCamera.cameraPos[2] -
            g_previousWorldCamera.cameraPos[2];

        const float translationDelta =
            std::sqrt(
                dx * dx +
                dy * dy +
                dz * dz
            );

        float forwardDot =
            g_currentWorldCamera.forward[0] *
            g_previousWorldCamera.forward[0] +
            g_currentWorldCamera.forward[1] *
            g_previousWorldCamera.forward[1] +
            g_currentWorldCamera.forward[2] *
            g_previousWorldCamera.forward[2];

        forwardDot =
            (std::max)(
                -1.0f,
                (std::min)(
                    1.0f,
                    forwardDot
                    )
                );

        const float rotationDeltaRadians =
            std::acos(forwardDot);

        if (false)
        {
            std::ostringstream deltaLog;
            deltaLog
                << "*** WORLD CAMERA DELTA"
                << " Frame=" << frame
                << " PrevFrame="
                << g_previousWorldCamera.frame
                << " Translation="
                << std::fixed
                << std::setprecision(6)
                << translationDelta
                << " ForwardAngleRad="
                << rotationDeltaRadians;

            ContextLog(deltaLog.str());
        }
    }
}


static bool EnsureWorldDepthStaging(
    ID3D11Device* device)
{
    if (!device ||
        !g_worldDepthTexture)
    {
        return false;
    }

    D3D11_TEXTURE2D_DESC sourceDesc{};
    g_worldDepthTexture->GetDesc(
        &sourceDesc
    );

    if (g_worldDepthStaging)
    {
        D3D11_TEXTURE2D_DESC stagingDesc{};
        g_worldDepthStaging->GetDesc(
            &stagingDesc
        );

        if (stagingDesc.Width == sourceDesc.Width &&
            stagingDesc.Height == sourceDesc.Height &&
            stagingDesc.Format == sourceDesc.Format)
        {
            return true;
        }

        g_worldDepthStaging->Release();
        g_worldDepthStaging = nullptr;
    }

    D3D11_TEXTURE2D_DESC stagingDesc =
        sourceDesc;

    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags =
        D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;

    HRESULT hr =
        device->CreateTexture2D(
            &stagingDesc,
            nullptr,
            &g_worldDepthStaging
        );

    if (FAILED(hr) ||
        !g_worldDepthStaging)
    {
        std::ostringstream log;
        log
            << "*** MOTION SANITY STAGING CREATE FAILED"
            << " HRESULT=0x"
            << std::hex
            << static_cast<unsigned long>(hr)
            << std::dec;

        ContextLog(log.str());
        return false;
    }

    ContextLog(
        "*** MOTION SANITY STAGING CREATED"
    );

    return true;
}

static void RunSparseCameraMotionSanityProbe(
    ID3D11Device* /*device*/,
    ID3D11DeviceContext* /*context*/)
{
    // Production build: CPU depth readback/reprojection validation disabled.
}



// ---------------------------------------------------------
// Full-resolution camera motion-vector generation
// ---------------------------------------------------------
static ID3D11ShaderResourceView* g_worldDepthSRV = nullptr;
static ID3D11ComputeShader* g_cameraMotionCS = nullptr;
static ID3D11Buffer* g_cameraMotionCB = nullptr;
static ID3D11Texture2D* g_cameraMotionTexture = nullptr;
static ID3D11UnorderedAccessView* g_cameraMotionUAV = nullptr;
static ID3D11ShaderResourceView* g_cameraMotionSRV = nullptr;
static ID3D11Texture2D* g_cameraMotionStaging = nullptr;
static ID3D11Texture2D* g_depthSRVSourceTexture = nullptr;

struct CameraMotionConstants
{
    float currentCameraPos[4];
    float currentRow0[4];
    float currentRow1[4];
    float currentRow2[4];

    float previousCol0[4];
    float previousCol1[4];
    float previousCol2[4];

    float currentDepthParams[4]; // A, B, C, D
    float currentProjectionScale[4]; // m00, m11, width, height
    // Actual projection jitter applied to the current input image, expressed
    // in render-resolution pixels. Motion vectors themselves remain unjittered.
    float currentJitterPixels[4]; // x, y, 0, 0

    float previousProjX[4];
    float previousProjY[4];
    float previousProjW[4];
};

using D3DCompileFn = HRESULT(WINAPI*)(
    LPCVOID,
    SIZE_T,
    LPCSTR,
    const D3D_SHADER_MACRO*,
    ID3DInclude*,
    LPCSTR,
    LPCSTR,
    UINT,
    UINT,
    ID3DBlob**,
    ID3DBlob**);

static void ReleaseCameraMotionDepthSRV()
{
    if (g_worldDepthSRV)
    {
        g_worldDepthSRV->Release();
        g_worldDepthSRV = nullptr;
    }

    if (g_depthSRVSourceTexture)
    {
        g_depthSRVSourceTexture->Release();
        g_depthSRVSourceTexture = nullptr;
    }
}

static bool EnsureWorldDepthSRV(
    ID3D11Device* device)
{
    ID3D11Texture2D* depthSource =
        g_dlssWorldDepthTexture
        ? g_dlssWorldDepthTexture
        : g_worldDepthTexture;

    if (!device || !depthSource)
        return false;

    if (g_worldDepthSRV &&
        g_depthSRVSourceTexture == depthSource)
    {
        return true;
    }

    ReleaseCameraMotionDepthSRV();

    D3D11_TEXTURE2D_DESC desc{};
    depthSource->GetDesc(&desc);

    if (desc.Format != DXGI_FORMAT_R32_TYPELESS ||
        (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
    {
        ContextLog("*** GPU MOTION DEPTH SRV REJECTED");
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    HRESULT hr = device->CreateShaderResourceView(
        depthSource,
        &srvDesc,
        &g_worldDepthSRV);

    if (FAILED(hr) || !g_worldDepthSRV)
    {
        std::ostringstream log;
        log << "*** GPU MOTION DEPTH SRV CREATE FAILED HRESULT=0x"
            << std::hex << static_cast<unsigned long>(hr) << std::dec;
        ContextLog(log.str());
        return false;
    }

    g_depthSRVSourceTexture = depthSource;
    g_depthSRVSourceTexture->AddRef();

    ContextLog("*** GPU MOTION DEPTH SRV CREATED Format=R32_FLOAT");
    return true;
}

static bool EnsureCameraMotionShader(
    ID3D11Device* device)
{
    if (g_cameraMotionCS && g_cameraMotionCB)
        return true;

    if (!device)
        return false;

    static const char* shaderSource = R"HLSL(
Texture2D<float> DepthTexture : register(t0);
RWTexture2D<float2> MotionTexture : register(u0);

cbuffer MotionConstants : register(b0)
{
    float4 CurrentCameraPos;
    float4 CurrentRow0;
    float4 CurrentRow1;
    float4 CurrentRow2;

    float4 PreviousCol0;
    float4 PreviousCol1;
    float4 PreviousCol2;

    float4 CurrentDepthParams;      // A B C D
    float4 CurrentProjectionScale;  // m00 m11 width height
    float4 CurrentJitterPixels;     // current raster jitter in render pixels

    float4 PreviousProjX;
    float4 PreviousProjY;
    float4 PreviousProjW;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width = (uint)CurrentProjectionScale.z;
    uint height = (uint)CurrentProjectionScale.w;

    if (id.x >= width || id.y >= height)
        return;

    float depth = DepthTexture.Load(int3(id.xy, 0));

    // The cleared sky/far plane is not actual scene geometry.
    if (depth < 0.0 || depth >= 0.999999)
    {
        MotionTexture[id.xy] = float2(0.0, 0.0);
        return;
    }

    float A = CurrentDepthParams.x;
    float B = CurrentDepthParams.y;
    float C = CurrentDepthParams.z;
    float D = CurrentDepthParams.w;

    float denominator = depth * C - A;

    if (abs(denominator) < 1.0e-8)
    {
        MotionTexture[id.xy] = float2(0.0, 0.0);
        return;
    }

    float viewZ = (B - depth * D) / denominator;

    float2 pixel = float2(id.xy);
    float2 invSize = 1.0 / CurrentProjectionScale.zw;

    // The depth/color image was rasterized with projection jitter, but DLSS
    // receives that jitter separately. Therefore motion vectors must describe
    // camera/surface motion without baking the jitter delta into the vector.
    // A geometry sample rendered at pixel P with jitter J corresponds to the
    // unjittered raster coordinate P-J. Reconstruct from that coordinate.
    float2 currentUnjitteredPixel = pixel - CurrentJitterPixels.xy;

    float2 ndc;
    ndc.x = (currentUnjitteredPixel.x + 0.5) * invSize.x * 2.0 - 1.0;
    ndc.y = 1.0 - (currentUnjitteredPixel.y + 0.5) * invSize.y * 2.0;

    float viewX = -ndc.x * viewZ / CurrentProjectionScale.x;
    float viewY = -ndc.y * viewZ / CurrentProjectionScale.y;
    float3 viewPos = float3(viewX, viewY, viewZ);

    // Invert the current rigid row-vector world->view transform.
    float3 worldPos;
    worldPos.x = CurrentCameraPos.x + dot(viewPos, CurrentRow0.xyz);
    worldPos.y = CurrentCameraPos.y + dot(viewPos, CurrentRow1.xyz);
    worldPos.z = CurrentCameraPos.z + dot(viewPos, CurrentRow2.xyz);

    // World -> previous view using columns of previous row-vector view matrix.
    float3 previousView;
    previousView.x = dot(worldPos, PreviousCol0.xyz) + PreviousCol0.w;
    previousView.y = dot(worldPos, PreviousCol1.xyz) + PreviousCol1.w;
    previousView.z = dot(worldPos, PreviousCol2.xyz) + PreviousCol2.w;

    float4 previousView4 = float4(previousView, 1.0);
    float previousClipX = dot(previousView4, PreviousProjX);
    float previousClipY = dot(previousView4, PreviousProjY);
    float previousClipW = dot(previousView4, PreviousProjW);

    if (abs(previousClipW) < 1.0e-8)
    {
        MotionTexture[id.xy] = float2(0.0, 0.0);
        return;
    }

    float2 previousNdc = float2(
        previousClipX / previousClipW,
        previousClipY / previousClipW);

    float2 previousPixel;
    previousPixel.x = (previousNdc.x * 0.5 + 0.5) * width - 0.5;
    previousPixel.y = (1.0 - (previousNdc.y * 0.5 + 0.5)) * height - 0.5;

    // DLSS convention used by this bridge: previous unjittered pixel position
    // minus current unjittered pixel position. Jitter is supplied independently
    // through InJitterOffsetX/Y, so a static camera produces zero motion even
    // while the Halton jitter sequence advances.
    MotionTexture[id.xy] = previousPixel - currentUnjitteredPixel;
}
)HLSL";

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler)
        compiler = LoadLibraryW(L"d3dcompiler_46.dll");
    if (!compiler)
        compiler = LoadLibraryW(L"d3dcompiler_43.dll");

    if (!compiler)
    {
        ContextLog("*** GPU MOTION D3DCOMPILER NOT FOUND");
        return false;
    }

    auto compileFn = reinterpret_cast<D3DCompileFn>(
        GetProcAddress(compiler, "D3DCompile"));

    if (!compileFn)
    {
        ContextLog("*** GPU MOTION D3DCompile EXPORT NOT FOUND");
        FreeLibrary(compiler);
        return false;
    }

    ID3DBlob* shaderBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;

    HRESULT compileHr = compileFn(
        shaderSource,
        std::strlen(shaderSource),
        "SS2CameraMotionCS",
        nullptr,
        nullptr,
        "main",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &shaderBlob,
        &errorBlob);

    if (FAILED(compileHr) || !shaderBlob)
    {
        std::ostringstream log;
        log << "*** GPU MOTION SHADER COMPILE FAILED HRESULT=0x"
            << std::hex << static_cast<unsigned long>(compileHr) << std::dec;

        if (errorBlob && errorBlob->GetBufferPointer())
        {
            log << " Error="
                << static_cast<const char*>(errorBlob->GetBufferPointer());
        }

        ContextLog(log.str());

        if (errorBlob) errorBlob->Release();
        if (shaderBlob) shaderBlob->Release();
        FreeLibrary(compiler);
        return false;
    }

    if (errorBlob)
        errorBlob->Release();

    HRESULT shaderHr = device->CreateComputeShader(
        shaderBlob->GetBufferPointer(),
        shaderBlob->GetBufferSize(),
        nullptr,
        &g_cameraMotionCS);

    shaderBlob->Release();
    FreeLibrary(compiler);

    if (FAILED(shaderHr) || !g_cameraMotionCS)
    {
        ContextLog("*** GPU MOTION COMPUTE SHADER CREATE FAILED");
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(CameraMotionConstants);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    HRESULT cbHr = device->CreateBuffer(
        &cbDesc,
        nullptr,
        &g_cameraMotionCB);

    if (FAILED(cbHr) || !g_cameraMotionCB)
    {
        ContextLog("*** GPU MOTION CONSTANT BUFFER CREATE FAILED");
        return false;
    }

    ContextLog("*** GPU MOTION COMPUTE SHADER CREATED");
    return true;
}

static bool EnsureCameraMotionTexture(
    ID3D11Device* device,
    UINT width,
    UINT height)
{
    if (!device || width == 0 || height == 0)
        return false;

    if (g_cameraMotionTexture)
    {
        D3D11_TEXTURE2D_DESC existing{};
        g_cameraMotionTexture->GetDesc(&existing);
        if (existing.Width == width && existing.Height == height)
            return true;
    }

    if (g_cameraMotionStaging) { g_cameraMotionStaging->Release(); g_cameraMotionStaging = nullptr; }
    if (g_cameraMotionSRV) { g_cameraMotionSRV->Release(); g_cameraMotionSRV = nullptr; }
    if (g_cameraMotionUAV) { g_cameraMotionUAV->Release(); g_cameraMotionUAV = nullptr; }
    if (g_cameraMotionTexture) { g_cameraMotionTexture->Release(); g_cameraMotionTexture = nullptr; }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32G32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &g_cameraMotionTexture);
    if (FAILED(hr) || !g_cameraMotionTexture)
        return false;

    hr = device->CreateUnorderedAccessView(g_cameraMotionTexture, nullptr, &g_cameraMotionUAV);
    if (FAILED(hr) || !g_cameraMotionUAV)
        return false;

    hr = device->CreateShaderResourceView(g_cameraMotionTexture, nullptr, &g_cameraMotionSRV);
    if (FAILED(hr) || !g_cameraMotionSRV)
        return false;

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    hr = device->CreateTexture2D(&stagingDesc, nullptr, &g_cameraMotionStaging);
    if (FAILED(hr) || !g_cameraMotionStaging)
        return false;

    std::ostringstream log;
    log << "*** GPU MOTION TEXTURE CREATED Size="
        << width << "x" << height
        << " Format=R32G32_FLOAT";
    ContextLog(log.str());
    return true;
}

static void FillCameraMotionConstants(
    CameraMotionConstants& cb,
    UINT width,
    UINT height)
{
    std::memset(&cb, 0, sizeof(cb));

    cb.currentCameraPos[0] = g_currentWorldCamera.cameraPos[0];
    cb.currentCameraPos[1] = g_currentWorldCamera.cameraPos[1];
    cb.currentCameraPos[2] = g_currentWorldCamera.cameraPos[2];
    cb.currentCameraPos[3] = 1.0f;

    const float* cv = g_currentWorldCamera.view;
    cb.currentRow0[0] = cv[0]; cb.currentRow0[1] = cv[1]; cb.currentRow0[2] = cv[2];
    cb.currentRow1[0] = cv[4]; cb.currentRow1[1] = cv[5]; cb.currentRow1[2] = cv[6];
    cb.currentRow2[0] = cv[8]; cb.currentRow2[1] = cv[9]; cb.currentRow2[2] = cv[10];

    const float* pv = g_previousWorldCamera.view;
    cb.previousCol0[0] = pv[0]; cb.previousCol0[1] = pv[4]; cb.previousCol0[2] = pv[8]; cb.previousCol0[3] = pv[12];
    cb.previousCol1[0] = pv[1]; cb.previousCol1[1] = pv[5]; cb.previousCol1[2] = pv[9]; cb.previousCol1[3] = pv[13];
    cb.previousCol2[0] = pv[2]; cb.previousCol2[1] = pv[6]; cb.previousCol2[2] = pv[10]; cb.previousCol2[3] = pv[14];

    const float* cp = g_currentWorldCamera.projection;
    cb.currentDepthParams[0] = cp[10];
    cb.currentDepthParams[1] = cp[14];
    cb.currentDepthParams[2] = cp[11];
    cb.currentDepthParams[3] = cp[15];
    cb.currentProjectionScale[0] = cp[0];
    cb.currentProjectionScale[1] = cp[5];
    cb.currentProjectionScale[2] = static_cast<float>(width);
    cb.currentProjectionScale[3] = static_cast<float>(height);

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    uint64_t jitterFrame = 0;
    if (GetCurrentWorldJitter(&jitterX, &jitterY, &jitterFrame) &&
        jitterFrame == g_currentWorldCamera.frame)
    {
        cb.currentJitterPixels[0] = jitterX;
        cb.currentJitterPixels[1] = jitterY;
    }
    cb.currentJitterPixels[2] = 0.0f;
    cb.currentJitterPixels[3] = 0.0f;

    const float* pp = g_previousWorldCamera.projection;
    cb.previousProjX[0] = pp[0]; cb.previousProjX[1] = pp[4]; cb.previousProjX[2] = pp[8]; cb.previousProjX[3] = pp[12];
    cb.previousProjY[0] = pp[1]; cb.previousProjY[1] = pp[5]; cb.previousProjY[2] = pp[9]; cb.previousProjY[3] = pp[13];
    cb.previousProjW[0] = pp[3]; cb.previousProjW[1] = pp[7]; cb.previousProjW[2] = pp[11]; cb.previousProjW[3] = pp[15];
}

static void LogGpuMotionSamples(
    ID3D11DeviceContext* /*context*/,
    UINT /*width*/,
    UINT /*height*/)
{
    // Production build: GPU motion readback validation disabled.
}


static void GenerateFullResolutionCameraMotion(
    ID3D11Device* device,
    ID3D11DeviceContext* context)
{
    ID3D11Texture2D* motionDepth =
        g_dlssWorldDepthTexture
        ? g_dlssWorldDepthTexture
        : g_worldDepthTexture;

    if (!device || !context || !motionDepth)
    {
        static bool s_loggedMissingBaseInputs = false;

        if (!s_loggedMissingBaseInputs)
        {
            std::ostringstream ss;
            ss
                << "*** GPU MOTION EARLY GATE"
                << " Device=" << device
                << " Context=" << context
                << " Depth=" << motionDepth;

            ContextLog(ss.str());
            s_loggedMissingBaseInputs = true;
        }

        return;
    }

    D3D11_TEXTURE2D_DESC depthDesc{};
    motionDepth->GetDesc(&depthDesc);

    // Always create the render-resolution motion resource as soon as the
    // low-res depth target exists. This allows the first/reset frame to feed
    // a valid zero-motion texture to NGX even before a previous camera exists.
    if (!EnsureCameraMotionTexture(
            device,
            depthDesc.Width,
            depthDesc.Height))
    {
        static bool s_loggedTextureFailure = false;

        if (!s_loggedTextureFailure)
        {
            std::ostringstream ss;
            ss
                << "*** GPU MOTION TEXTURE ENSURE FAILED"
                << " Size="
                << depthDesc.Width
                << "x"
                << depthDesc.Height;

            ContextLog(ss.str());
            s_loggedTextureFailure = true;
        }

        return;
    }

    const uint64_t currentFrame =
        g_currentWorldCamera.valid
            ? g_currentWorldCamera.frame
            : g_frame.load(std::memory_order_relaxed);

    static uint64_t lastGeneratedFrame =
        UINT64_MAX;

    if (lastGeneratedFrame == currentFrame)
        return;

    const bool haveCameraPair =
        g_currentWorldCamera.valid &&
        g_previousWorldCamera.valid &&
        g_currentWorldCamera.frame !=
            g_previousWorldCamera.frame;

    if (!haveCameraPair)
    {
        // DLSS expects a valid MV resource even on reset/first-frame paths.
        // Zero motion is the correct fallback until two distinct camera
        // snapshots are available.
        const FLOAT zeroMotion[4] =
        {
            0.0f,
            0.0f,
            0.0f,
            0.0f
        };

        context->ClearUnorderedAccessViewFloat(
            g_cameraMotionUAV,
            zeroMotion);

        lastGeneratedFrame =
            currentFrame;

        static uint64_t s_zeroFallbackCount = 0;
        ++s_zeroFallbackCount;

        if (s_zeroFallbackCount <= 10 ||
            (s_zeroFallbackCount % 600) == 0)
        {
            std::ostringstream ss;
            ss
                << "*** GPU CAMERA MOTION ZERO FALLBACK"
                << " Frame=" << currentFrame
                << " CurrentValid="
                << (g_currentWorldCamera.valid ? 1 : 0)
                << " PreviousValid="
                << (g_previousWorldCamera.valid ? 1 : 0)
                << " CurrentCameraFrame="
                << (g_currentWorldCamera.valid
                    ? g_currentWorldCamera.frame
                    : 0)
                << " PreviousCameraFrame="
                << (g_previousWorldCamera.valid
                    ? g_previousWorldCamera.frame
                    : 0)
                << " Texture="
                << g_cameraMotionTexture
                << " Size="
                << depthDesc.Width
                << "x"
                << depthDesc.Height;

            ContextLog(ss.str());
        }

        return;
    }

    if (!EnsureWorldDepthSRV(device))
    {
        static bool s_loggedDepthSRVFailure = false;

        if (!s_loggedDepthSRVFailure)
        {
            ContextLog(
                "*** GPU MOTION GENERATION BLOCKED: depth SRV unavailable");
            s_loggedDepthSRVFailure = true;
        }

        return;
    }

    if (!EnsureCameraMotionShader(device))
    {
        static bool s_loggedShaderFailure = false;

        if (!s_loggedShaderFailure)
        {
            ContextLog(
                "*** GPU MOTION GENERATION BLOCKED: compute shader unavailable");
            s_loggedShaderFailure = true;
        }

        return;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};

    HRESULT mapHr =
        context->Map(
            g_cameraMotionCB,
            0,
            D3D11_MAP_WRITE_DISCARD,
            0,
            &mapped);

    if (FAILED(mapHr) ||
        !mapped.pData)
    {
        static bool s_loggedMapFailure = false;

        if (!s_loggedMapFailure)
        {
            std::ostringstream ss;
            ss
                << "*** GPU MOTION CONSTANT BUFFER MAP FAILED"
                << " HRESULT=0x"
                << std::hex
                << static_cast<unsigned long>(mapHr);

            ContextLog(ss.str());
            s_loggedMapFailure = true;
        }

        return;
    }

    CameraMotionConstants constants{};

    FillCameraMotionConstants(
        constants,
        depthDesc.Width,
        depthDesc.Height);

    std::memcpy(
        mapped.pData,
        &constants,
        sizeof(constants));

    context->Unmap(
        g_cameraMotionCB,
        0);

    // Preserve the small set of CS state we touch.
    ID3D11ComputeShader* oldCS = nullptr;
    ID3D11ShaderResourceView* oldSRV = nullptr;
    ID3D11UnorderedAccessView* oldUAV = nullptr;
    ID3D11Buffer* oldCB = nullptr;

    context->CSGetShader(
        &oldCS,
        nullptr,
        nullptr);

    context->CSGetShaderResources(
        0,
        1,
        &oldSRV);

    context->CSGetUnorderedAccessViews(
        0,
        1,
        &oldUAV);

    context->CSGetConstantBuffers(
        0,
        1,
        &oldCB);

    context->CSSetShader(
        g_cameraMotionCS,
        nullptr,
        0);

    context->CSSetShaderResources(
        0,
        1,
        &g_worldDepthSRV);

    context->CSSetUnorderedAccessViews(
        0,
        1,
        &g_cameraMotionUAV,
        nullptr);

    context->CSSetConstantBuffers(
        0,
        1,
        &g_cameraMotionCB);

    const UINT groupsX =
        (depthDesc.Width + 7) / 8;

    const UINT groupsY =
        (depthDesc.Height + 7) / 8;

    context->Dispatch(
        groupsX,
        groupsY,
        1);

    ID3D11ShaderResourceView* nullSRV = nullptr;
    ID3D11UnorderedAccessView* nullUAV = nullptr;
    ID3D11Buffer* nullCB = nullptr;

    context->CSSetShaderResources(
        0,
        1,
        &nullSRV);

    context->CSSetUnorderedAccessViews(
        0,
        1,
        &nullUAV,
        nullptr);

    context->CSSetConstantBuffers(
        0,
        1,
        &nullCB);

    context->CSSetShader(
        oldCS,
        nullptr,
        0);

    context->CSSetShaderResources(
        0,
        1,
        &oldSRV);

    context->CSSetUnorderedAccessViews(
        0,
        1,
        &oldUAV,
        nullptr);

    context->CSSetConstantBuffers(
        0,
        1,
        &oldCB);

    if (oldCS)
        oldCS->Release();

    if (oldSRV)
        oldSRV->Release();

    if (oldUAV)
        oldUAV->Release();

    if (oldCB)
        oldCB->Release();

    lastGeneratedFrame =
        g_currentWorldCamera.frame;

    static uint64_t generationCount = 0;
    ++generationCount;

    if (generationCount <= 10 ||
        (generationCount % 600) == 0)
    {
        std::ostringstream log;
        log
            << "*** GPU CAMERA MOTION GENERATED"
            << " Count=" << generationCount
            << " Frame="
            << g_currentWorldCamera.frame
            << " PreviousFrame="
            << g_previousWorldCamera.frame
            << " Texture="
            << g_cameraMotionTexture
            << " SRV="
            << g_cameraMotionSRV
            << " Size="
            << depthDesc.Width
            << "x"
            << depthDesc.Height;

        float logJitterX = 0.0f;
        float logJitterY = 0.0f;
        uint64_t logJitterFrame = 0;
        if (GetCurrentWorldJitter(&logJitterX, &logJitterY, &logJitterFrame) &&
            logJitterFrame == g_currentWorldCamera.frame)
        {
            log << " RemovedJitter={"
                << std::fixed << std::setprecision(4)
                << logJitterX << "," << logJitterY << "}";
        }
        else
        {
            log << " RemovedJitter={0,0}";
        }

        ContextLog(log.str());
    }

    LogGpuMotionSamples(
        context,
        depthDesc.Width,
        depthDesc.Height);
}

// Exposes the generated motion texture for the future Streamline/DLSS bridge.
ID3D11ShaderResourceView* GetGeneratedCameraMotionSRV()
{
    return g_cameraMotionSRV;
}

ID3D11Texture2D* GetGeneratedCameraMotionTexture()
{
    return g_cameraMotionTexture;
}


ID3D11Texture2D* GetWorldDepthTexture()
{
    return g_worldDepthTexture;
}

ID3D11ShaderResourceView* GetWorldDepthSRV()
{
    return g_worldDepthSRV;
}

ID3D11Texture2D* GetWorldSceneColorTexture()
{
    return g_worldSceneColorTexture;
}

ID3D11ShaderResourceView* GetWorldSceneColorSRV()
{
    return g_worldSceneColorSRV;
}


ID3D11Texture2D* GetDLSSWorldColorTexture()
{
    // Always expose KEX's original low-resolution world color here.
    // Optional post effects (such as Bend SSS) are handed explicitly to
    // the NGX bridge for one evaluation so disabling them is a true no-op.
    return g_dlssWorldColorTexture;
}

ID3D11ShaderResourceView* GetDLSSWorldColorSRV()
{
    return g_dlssWorldColorSRV;
}

ID3D11Texture2D* GetDLSSWorldDepthTexture()
{
    return g_dlssWorldDepthTexture;
}

ID3D11ShaderResourceView* GetDLSSWorldDepthSRV()
{
    return g_dlssWorldDepthSRV;
}


bool GetCurrentWorldCameraState(
    float outProjection[16],
    float outView[16],
    float outCameraPos[3],
    uint64_t* outFrame)
{
    if (!g_currentWorldCamera.valid)
        return false;

    if (outProjection)
        std::memcpy(
            outProjection,
            g_currentWorldCamera.projection,
            sizeof(g_currentWorldCamera.projection)
        );

    if (outView)
        std::memcpy(
            outView,
            g_currentWorldCamera.view,
            sizeof(g_currentWorldCamera.view)
        );

    if (outCameraPos)
        std::memcpy(
            outCameraPos,
            g_currentWorldCamera.cameraPos,
            sizeof(g_currentWorldCamera.cameraPos)
        );

    if (outFrame)
        *outFrame = g_currentWorldCamera.frame;

    return true;
}

bool GetPreviousWorldCameraState(
    float outProjection[16],
    float outView[16],
    float outCameraPos[3],
    uint64_t* outFrame)
{
    if (!g_previousWorldCamera.valid)
        return false;

    if (outProjection)
        std::memcpy(
            outProjection,
            g_previousWorldCamera.projection,
            sizeof(g_previousWorldCamera.projection)
        );

    if (outView)
        std::memcpy(
            outView,
            g_previousWorldCamera.view,
            sizeof(g_previousWorldCamera.view)
        );

    if (outCameraPos)
        std::memcpy(
            outCameraPos,
            g_previousWorldCamera.cameraPos,
            sizeof(g_previousWorldCamera.cameraPos)
        );

    if (outFrame)
        *outFrame = g_previousWorldCamera.frame;

    return true;
}

bool GetCurrentWorldJitter(
    float* outJitterX,
    float* outJitterY,
    uint64_t* outFrame)
{
    if (!DLSSProjectionJitterEnabled() ||
        !g_currentWorldJitter.valid)
        return false;

    if (outJitterX)
        *outJitterX = g_currentWorldJitter.renderPixelsX;

    if (outJitterY)
        *outJitterY = g_currentWorldJitter.renderPixelsY;

    if (outFrame)
        *outFrame = g_currentWorldJitter.frame;

    return true;
}


bool IsWorldFrameReadyForStreamline()
{
    return
        g_worldSceneColorTexture != nullptr &&
        g_worldDepthTexture != nullptr &&
        g_worldDepthSRV != nullptr &&
        g_cameraMotionTexture != nullptr &&
        g_cameraMotionSRV != nullptr &&
        g_currentWorldCamera.valid &&
        g_previousWorldCamera.valid;
}

static void LogCB0WorldPassCameraSearch(
    const float* values,
    size_t floatCount,
    uint64_t frame,
    uint64_t sequence,
    uint32_t writeInFrame)
{
    CaptureWorldCameraState(
        values,
        floatCount,
        frame,
        sequence,
        writeInFrame
    );
}


static bool WriteConstantBufferSnapshotFromCPU(
    ConstantBufferInfo& info,
    const void* data,
    const char* /*reason*/,
    uint64_t frame,
    uint64_t sequence,
    uint32_t writeInFrame)
{
    if (!data ||
        !info.buffer ||
        info.id != 0)
    {
        return false;
    }

    const float* values =
        reinterpret_cast<const float*>(data);

    const size_t floatCount =
        info.desc.ByteWidth / sizeof(float);

    if (floatCount < 213)
        return false;

    // Exact KEX main-world perspective signature discovered from the
    // projection/draw correlation work.
    const bool isMainWorldProjection =
        writeInFrame == 6 &&
        std::isfinite(values[0]) &&
        std::isfinite(values[5]) &&
        std::isfinite(values[10]) &&
        std::isfinite(values[11]) &&
        std::isfinite(values[14]) &&
        std::isfinite(values[15]) &&
        std::fabs(values[0] - 0.75000012f) < 0.001f &&
        std::fabs(values[5] - 1.33333337f) < 0.001f &&
        std::fabs(values[10] - (-1.00035954f)) < 0.001f &&
        std::fabs(values[11] - (-1.0f)) < 0.001f &&
        std::fabs(values[14] - (-0.18406615f)) < 0.001f &&
        std::fabs(values[15]) < 0.001f;

    if (!isMainWorldProjection)
        return false;

    // Capture current/previous camera pose from this exact world pass.
    CaptureWorldCameraState(
        values,
        floatCount,
        frame,
        sequence,
        writeInFrame
    );

    // Arm the first world draw in this frame so it captures the exact
    // scene color + D32 depth resources.
    ReleaseActiveProjectionCapturedState();

    g_activeProjection = {};
    g_activeProjection.valid = true;
    g_activeProjection.serial =
        ++g_projectionSerialCounter;

    g_activeProjection.A = values[10];
    g_activeProjection.B = values[14];
    g_activeProjection.C = values[11];
    g_activeProjection.D = values[15];

    g_activeProjection.nearAbs = 0.18399999f;
    g_activeProjection.farAbs = 511.95581055f;
    g_activeProjection.xScale = values[0];
    g_activeProjection.yScale = values[5];

    g_activeProjection.frame = frame;
    g_activeProjection.writeInFrame = writeInFrame;
    g_activeProjection.sequence = sequence;
    g_activeProjection.drawCalls = 0;

    return true;
}



static int FindConstantBuffer(
    ID3D11Buffer* buffer)
{
    if (!buffer)
        return -1;

    for (size_t i = 0; i < g_constantBufferCount; ++i)
    {
        if (g_constantBuffers[i].buffer == buffer)
            return static_cast<int>(i);
    }

    return -1;
}

static int RegisterConstantBuffer(
    ID3D11Buffer* buffer,
    const char* stage,
    UINT slot)
{
    if (!buffer)
        return -1;

    int existing = FindConstantBuffer(buffer);
    if (existing >= 0)
        return existing;

    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);

    if ((desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) == 0)
        return -1;

    if (desc.ByteWidth < kMinInterestingCBSize ||
        desc.ByteWidth > kMaxInterestingCBSize)
    {
        return -1;
    }

    if (g_constantBufferCount >= kMaxTrackedConstantBuffers)
        return -1;

    const size_t index = g_constantBufferCount++;
    ConstantBufferInfo& info = g_constantBuffers[index];

    buffer->AddRef();

    info.buffer = buffer;
    info.desc = desc;
    info.id = static_cast<int>(index);
    info.dumpCount = 0;
    info.lastDumpFrame = 0;
    info.mapWriteSequence = 0;
    info.mapFrame = UINT64_MAX;
    info.mapWritesThisFrame = 0;

    std::ostringstream ss;
    ss
        << "*** CB[" << info.id << "] REGISTERED"
        << " Stage=" << (stage ? stage : "?")
        << " Slot=" << slot
        << " Buffer=" << buffer
        << " Bytes=" << desc.ByteWidth
        << " Usage=" << static_cast<int>(desc.Usage)
        << " CPU=0x" << std::hex << std::uppercase
        << desc.CPUAccessFlags
        << " Bind=0x" << desc.BindFlags;

    ContextLog(ss.str());

    return info.id;
}

static bool LooksFiniteFloat(float value)
{
    return std::isfinite(value) &&
        std::fabs(value) < 1000000.0f;
}

static bool DumpConstantBuffer(
    ID3D11DeviceContext* context,
    ConstantBufferInfo& info,
    const char* stage,
    UINT slot)
{
    if (!SS2ConstantBufferDumpsEnabled()) return false;
    if (!context || !info.buffer)
        return false;

    if (info.dumpCount >= kMaxCBDumpsPerBuffer)
        return false;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    if (info.lastDumpFrame != 0 &&
        frame - info.lastDumpFrame < kCBDumpFrameSpacing)
    {
        return false;
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);

    if (!device)
        return false;

    D3D11_BUFFER_DESC stagingDesc = info.desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;
    stagingDesc.StructureByteStride = 0;

    ID3D11Buffer* staging = nullptr;

    HRESULT hr = device->CreateBuffer(
        &stagingDesc,
        nullptr,
        &staging
    );

    if (FAILED(hr) || !staging)
    {
        std::ostringstream ss;
        ss
            << "*** CB[" << info.id
            << "] staging CreateBuffer failed HRESULT=0x"
            << std::hex << std::uppercase
            << static_cast<unsigned long>(hr);

        ContextLog(ss.str());
        device->Release();
        return false;
    }

    context->CopyResource(
        staging,
        info.buffer
    );

    D3D11_MAPPED_SUBRESOURCE mapped{};

    hr = context->Map(
        staging,
        0,
        D3D11_MAP_READ,
        0,
        &mapped
    );

    if (FAILED(hr) || !mapped.pData)
    {
        std::ostringstream ss;
        ss
            << "*** CB[" << info.id
            << "] staging Map failed HRESULT=0x"
            << std::hex << std::uppercase
            << static_cast<unsigned long>(hr);

        ContextLog(ss.str());

        staging->Release();
        device->Release();
        return false;
    }

    HMODULE self = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&DumpConstantBuffer),
        &self
    );

    wchar_t modulePath[MAX_PATH]{};

    GetModuleFileNameW(
        self,
        modulePath,
        MAX_PATH
    );

    std::wstring directory = modulePath;
    const size_t slash =
        directory.find_last_of(L"\\/");

    if (slash != std::wstring::npos)
        directory.resize(slash + 1);

    std::wostringstream name;

    name
        << L"cb_"
        << std::setw(2)
        << std::setfill(L'0')
        << info.id
        << L"_"
        << (stage ? stage : "UNK")
        << L"_b"
        << slot
        << L"_dump"
        << info.dumpCount
        << L"_frame"
        << frame
        << L".txt";

    directory += name.str();

    std::ofstream out(directory);

    bool success = false;

    if (out)
    {
        out
            << "ConstantBufferID=" << info.id << "\n"
            << "Stage=" << (stage ? stage : "?") << "\n"
            << "Slot=" << slot << "\n"
            << "Frame=" << frame << "\n"
            << "ByteWidth=" << info.desc.ByteWidth << "\n"
            << "FloatCount=" << (info.desc.ByteWidth / sizeof(float))
            << "\n\n";

        const float* values =
            reinterpret_cast<const float*>(mapped.pData);

        const size_t floatCount =
            info.desc.ByteWidth / sizeof(float);

        out << std::fixed << std::setprecision(7);

        for (size_t i = 0; i < floatCount; ++i)
        {
            if ((i % 4) == 0)
            {
                out
                    << "\nfloat4[" << (i / 4)
                    << "] = ";
            }

            float value = values[i];

            if (LooksFiniteFloat(value))
                out << value;
            else
                out << "NONFINITE";

            if ((i % 4) != 3 &&
                i + 1 < floatCount)
            {
                out << ", ";
            }
        }

        out << "\n\n";

        // Also show every 16-float block as a possible 4x4 matrix.
        for (size_t base = 0;
            base + 15 < floatCount;
            base += 16)
        {
            out
                << "MatrixCandidate @ float "
                << base
                << ":\n";

            for (size_t row = 0; row < 4; ++row)
            {
                out << "  ";

                for (size_t col = 0; col < 4; ++col)
                {
                    const float value =
                        values[base + row * 4 + col];

                    if (LooksFiniteFloat(value))
                        out << std::setw(13) << value;
                    else
                        out << std::setw(13) << "NONFINITE";

                    if (col != 3)
                        out << " ";
                }

                out << "\n";
            }

            out << "\n";
        }

        success = true;
    }
    else
    {
        ContextLog(
            "*** CB[" +
            std::to_string(info.id) +
            "] could not open dump file"
        );
    }

    context->Unmap(staging, 0);
    staging->Release();
    device->Release();

    if (success)
    {
        info.lastDumpFrame = frame;
        ++info.dumpCount;

        ContextLog(
            "*** CB[" +
            std::to_string(info.id) +
            "] DUMPED Stage=" +
            (stage ? stage : "?") +
            " Slot=" +
            std::to_string(slot) +
            " Frame=" +
            std::to_string(frame)
        );
    }

    return success;
}

static void InspectConstantBuffers(
    ID3D11DeviceContext* context,
    const char* stage,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    if (!context || !ppConstantBuffers)
        return;

    for (UINT i = 0; i < NumBuffers; ++i)
    {
        ID3D11Buffer* buffer =
            ppConstantBuffers[i];

        if (!buffer)
            continue;

        const UINT slot =
            StartSlot + i;

        const int id =
            RegisterConstantBuffer(
                buffer,
                stage,
                slot
            );

        if (id < 0)
            continue;

        DumpConstantBuffer(
            context,
            g_constantBuffers[id],
            stage,
            slot
        );
    }
}

using Map_t =
HRESULT(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    ID3D11Resource* pResource,
    UINT Subresource,
    D3D11_MAP MapType,
    UINT MapFlags,
    D3D11_MAPPED_SUBRESOURCE* pMappedResource
    );

static Map_t g_originalMap = nullptr;

using Unmap_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    ID3D11Resource* pResource,
    UINT Subresource
    );

static Unmap_t g_originalUnmap = nullptr;

using SetConstantBuffers_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers
    );

static SetConstantBuffers_t
g_originalVSSetConstantBuffers = nullptr;

static SetConstantBuffers_t
g_originalPSSetConstantBuffers = nullptr;

static SetConstantBuffers_t
g_originalGSSetConstantBuffers = nullptr;

static SetConstantBuffers_t
g_originalHSSetConstantBuffers = nullptr;

static SetConstantBuffers_t
g_originalDSSetConstantBuffers = nullptr;

static SetConstantBuffers_t
g_originalCSSetConstantBuffers = nullptr;

static HRESULT STDMETHODCALLTYPE HookMap(
    ID3D11DeviceContext* context,
    ID3D11Resource* pResource,
    UINT Subresource,
    D3D11_MAP MapType,
    UINT MapFlags,
    D3D11_MAPPED_SUBRESOURCE* pMappedResource)
{
    HRESULT hr = g_originalMap(
        context,
        pResource,
        Subresource,
        MapType,
        MapFlags,
        pMappedResource
    );

    if (FAILED(hr) ||
        !pResource ||
        !pMappedResource ||
        !pMappedResource->pData)
    {
        return hr;
    }

    AnimatedDrawProbe::OnMap(pResource, MapType, pMappedResource->pData);
    if (!g_insideSSSRecording)
    {
        KexActorDrawIndex::OnMap(pResource, MapType, pMappedResource);
        KexMutantDrawLights::OnMap(pResource, MapType, pMappedResource);
        ActorOffscreenPoseProbe::OnMap(pResource,MapType,pMappedResource);
    }

    int id =
        FindTrackedConstantBufferByResource(pResource);

    // A dynamic constant buffer is often mapped before its first bind.
    // Register it directly from the resource so we do not miss its first
    // useful projection update.
    if (id < 0)
    {
        ID3D11Buffer* buffer = nullptr;

        if (SUCCEEDED(pResource->QueryInterface(
            __uuidof(ID3D11Buffer),
            reinterpret_cast<void**>(&buffer))) &&
            buffer)
        {
            id = RegisterConstantBuffer(
                buffer,
                "MAP",
                0xFFFFFFFFu
            );

            buffer->Release();
        }
    }

    if (id < 0)
        return hr;

    const bool writeMap =
        MapType == D3D11_MAP_WRITE ||
        MapType == D3D11_MAP_WRITE_DISCARD ||
        MapType == D3D11_MAP_WRITE_NO_OVERWRITE ||
        MapType == D3D11_MAP_READ_WRITE;

    if (!writeMap)
        return hr;

    ActiveMappedCB active{};
    active.buffer = g_constantBuffers[id].buffer;
    active.mappedPtr = pMappedResource->pData;
    active.subresource = Subresource;
    active.mapType = MapType;
    active.mapFlags = MapFlags;

    g_activeMappedConstantBuffers[pResource] = active;

    if (id >= 2)
    {
        ContextLog(
            "*** CB[" +
            std::to_string(id) +
            "] MAP write"
            " Frame=" +
            std::to_string(
                g_frame.load(std::memory_order_relaxed)
            ) +
            " Type=" +
            std::to_string(static_cast<int>(MapType))
        );
    }

    return hr;
}

static void RepairImmediateDrawHooksIfNeeded(
    ID3D11DeviceContext* context,
    const char* reason);

static void STDMETHODCALLTYPE HookUnmap(
    ID3D11DeviceContext* context,
    ID3D11Resource* pResource,
    UINT Subresource)
{
    // Inspect CPU-visible writes before the runtime invalidates the map.
    AnimatedDrawProbe::OnUnmap(pResource);
    if (!g_insideSSSRecording)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        KexActorDrawIndex::OnUnmap(pResource, frame);
        KexMutantDrawLights::OnUnmap(pResource, frame);
        ActorOffscreenPoseProbe::OnUnmap(pResource,frame);
    }
    auto it =
        g_activeMappedConstantBuffers.find(pResource);

    if (it != g_activeMappedConstantBuffers.end())
    {
        const int id =
            FindTrackedConstantBufferByResource(pResource);

        if (id >= 0 &&
            it->second.mappedPtr)
        {
            const uint64_t frame =
                g_frame.load(std::memory_order_relaxed);

            ConstantBufferInfo& info =
                g_constantBuffers[id];

            if (info.mapFrame != frame)
            {
                info.mapFrame = frame;
                info.mapWritesThisFrame = 0;
            }

            const uint32_t writeInFrame =
                info.mapWritesThisFrame++;

            const uint64_t sequence =
                info.mapWriteSequence++;

            if (id == 0 && info.desc.ByteWidth >= sizeof(float) * 16u)
                V20ObserveProjectionWrite(
                    reinterpret_cast<const float*>(it->second.mappedPtr),
                    info.desc.ByteWidth / sizeof(float));

#if SS2_VIEWMODEL_DEPTH_TRACE
            // Capture the transform/update epochs surrounding the late
            // first-person draw. Limit the one-frame trace so pathological
            // update traffic cannot create an unbounded log.
            if (V11CaptureThisFrame() && info.desc.ByteWidth >= 64u)
            {
                static uint64_t s_v18CBFrame = UINT64_MAX;
                static unsigned int s_v18CBWrites = 0;
                if (s_v18CBFrame != frame)
                {
                    s_v18CBFrame = frame;
                    s_v18CBWrites = 0;
                    ContextLog("*** V18_VIEWMODEL_DEPTH_TRACE_BEGIN Frame=" +
                        std::to_string(frame));
                }
                if (s_v18CBWrites++ < 256u)
                {
                    const float* f = reinterpret_cast<const float*>(
                        it->second.mappedPtr);
                    std::ostringstream trace;
                    trace << "*** V18_CB_WRITE Frame=" << frame
                          << " Number=" << s_v18CBWrites
                          << " CB=" << id
                          << " Buffer=" << info.buffer
                          << " Bytes=" << info.desc.ByteWidth
                          << " WriteInFrame=" << writeInFrame
                          << " Sequence=" << sequence
                          << " F0_15={";
                    for (unsigned int i = 0; i < 16; ++i)
                    {
                        if (i) trace << ',';
                        trace << f[i];
                    }
                    trace << '}';
                    ContextLog(trace.str());
                }
            }
#endif

            // Capture the camera/projection BEFORE modifying the game's mapped
            // constant buffer. DLSS expects camera motion and jitter to be two
            // separate signals; storing the jittered matrix here caused our
            // generated MVs to disagree with InJitterOffsetX/Y.
            WriteConstantBufferSnapshotFromCPU(
                info,
                it->second.mappedPtr,
                "Unmap",
                frame,
                sequence,
                writeInFrame
            );

            if (info.desc.ByteWidth >= sizeof(float) * 213u)
            {
                MaybeApplyProjectionJitter(
                    reinterpret_cast<float*>(it->second.mappedPtr),
                    info.desc.ByteWidth / sizeof(float),
                    frame,
                    sequence,
                    writeInFrame);
            }
        }

        g_activeMappedConstantBuffers.erase(it);
    }

    g_originalUnmap(
        context,
        pResource,
        Subresource
    );

    // The D3D11 runtime restores Draw-family vtable slots repeatedly.
    // Re-arm immediately after resource updates, especially CB0 Unmap.
    RepairImmediateDrawHooksIfNeeded(
        context,
        "AfterUnmap"
    );
}

static void STDMETHODCALLTYPE HookVSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    g_originalVSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "VS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookPSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    g_originalPSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "PS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookGSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    g_originalGSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "GS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookHSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    g_originalHSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "HS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookDSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    g_originalDSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "DS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

static void STDMETHODCALLTYPE HookCSSetConstantBuffers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumBuffers,
    ID3D11Buffer* const* ppConstantBuffers)
{
    g_originalCSSetConstantBuffers(
        context,
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );

    InspectConstantBuffers(
        context,
        "CS",
        StartSlot,
        NumBuffers,
        ppConstantBuffers
    );
}

// ---------------------------------------------------------
// Candidate helper
// ---------------------------------------------------------

static bool ViewUsesCandidate(ID3D11View* view)
{
    if (!view || !g_candidateTexture)
        return false;

    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);

    if (!resource)
        return false;

    ID3D11Texture2D* texture = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture)
    );

    resource->Release();

    if (FAILED(hr) || !texture)
        return false;

    bool match = texture == g_candidateTexture;
    texture->Release();

    return match;
}


static bool ViewUsesWorldSceneColor(ID3D11View* view)
{
    if (!view || !g_worldSceneColorTexture)
        return false;

    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);

    if (!resource)
        return false;

    ID3D11Texture2D* texture = nullptr;

    const HRESULT hr =
        resource->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&texture)
        );

    resource->Release();

    if (FAILED(hr) || !texture)
        return false;

    const bool match =
        texture == g_worldSceneColorTexture;

    texture->Release();
    return match;
}

static bool ResourceIsCandidate(ID3D11Resource* resource)
{
    if (!resource || !g_candidateTexture)
        return false;

    ID3D11Texture2D* texture = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture)
    );

    if (FAILED(hr) || !texture)
        return false;

    const bool match = (texture == g_candidateTexture);
    texture->Release();
    return match;
}

// ---------------------------------------------------------
// DXGI format names
// ---------------------------------------------------------

static const char* FormatName(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_UNKNOWN:
        return "UNKNOWN";

    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return "R8G8B8A8_UNORM";

    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return "R8G8B8A8_UNORM_SRGB";

    case DXGI_FORMAT_R8G8B8A8_SNORM:
        return "R8G8B8A8_SNORM";

    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return "B8G8R8A8_UNORM";

    case DXGI_FORMAT_R16_FLOAT:
        return "R16_FLOAT";

    case DXGI_FORMAT_R16G16_FLOAT:
        return "R16G16_FLOAT";

    case DXGI_FORMAT_R16G16_SNORM:
        return "R16G16_SNORM";

    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return "R16G16B16A16_FLOAT";

    case DXGI_FORMAT_R32_FLOAT:
        return "R32_FLOAT";

    case DXGI_FORMAT_R32G32_FLOAT:
        return "R32G32_FLOAT";

    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return "R32G32B32A32_FLOAT";

    case DXGI_FORMAT_R24G8_TYPELESS:
        return "R24G8_TYPELESS";

    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return "D24_UNORM_S8_UINT";

    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return "R24_UNORM_X8_TYPELESS";

    case DXGI_FORMAT_R32_TYPELESS:
        return "R32_TYPELESS";

    case DXGI_FORMAT_D32_FLOAT:
        return "D32_FLOAT";

    case DXGI_FORMAT_R11G11B10_FLOAT:
        return "R11G11B10_FLOAT";

    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return "R10G10B10A2_UNORM";

    case DXGI_FORMAT_R8G8_UNORM:
        return "R8G8_UNORM";

    case DXGI_FORMAT_R8G8_SNORM:
        return "R8G8_SNORM";

    default:
        return "OTHER";
    }
}

// ---------------------------------------------------------
// Resource description helpers
// ---------------------------------------------------------

static std::string DescribeRTV(
    ID3D11RenderTargetView* rtv,
    UINT slot)
{
    std::ostringstream ss;
    ss << "RTV[" << slot << "] ";

    if (!rtv)
    {
        ss << "NULL";
        return ss.str();
    }

    D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
    rtv->GetDesc(&viewDesc);

    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);

    if (!resource)
    {
        ss << "resource=NULL";
        return ss.str();
    }

    ID3D11Texture2D* texture = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture)
    );

    if (FAILED(hr) || !texture)
    {
        ss << "not Texture2D";
        resource->Release();
        return ss.str();
    }

    if (texture == g_candidateTexture)
        ss << "*** CANDIDATE *** ";

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);

    ss
        << "Texture=" << texture
        << " "
        << desc.Width << "x" << desc.Height
        << " ResourceFormat="
        << FormatName(desc.Format)
        << "(" << static_cast<int>(desc.Format) << ")"
        << " ViewFormat="
        << FormatName(viewDesc.Format)
        << "(" << static_cast<int>(viewDesc.Format) << ")"
        << " Mips=" << desc.MipLevels
        << " Samples=" << desc.SampleDesc.Count
        << " Bind=0x"
        << std::hex << std::uppercase
        << desc.BindFlags;

    texture->Release();
    resource->Release();

    return ss.str();
}

static std::string DescribeDSV(
    ID3D11DepthStencilView* dsv)
{
    std::ostringstream ss;
    ss << "DSV ";

    if (!dsv)
    {
        ss << "NULL";
        return ss.str();
    }

    D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
    dsv->GetDesc(&viewDesc);

    ID3D11Resource* resource = nullptr;
    dsv->GetResource(&resource);

    if (!resource)
    {
        ss << "resource=NULL";
        return ss.str();
    }

    ID3D11Texture2D* texture = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture)
    );

    if (FAILED(hr) || !texture)
    {
        ss << "not Texture2D";
        resource->Release();
        return ss.str();
    }

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);

    ss
        << "Texture=" << texture
        << " "
        << desc.Width << "x" << desc.Height
        << " ResourceFormat="
        << FormatName(desc.Format)
        << "(" << static_cast<int>(desc.Format) << ")"
        << " ViewFormat="
        << FormatName(viewDesc.Format)
        << "(" << static_cast<int>(viewDesc.Format) << ")"
        << " Samples=" << desc.SampleDesc.Count
        << " Bind=0x"
        << std::hex << std::uppercase
        << desc.BindFlags;

    texture->Release();
    resource->Release();

    return ss.str();
}

static std::string DescribeUAV(
    ID3D11UnorderedAccessView* uav,
    UINT slot)
{
    std::ostringstream ss;
    ss << "UAV[" << slot << "] ";

    if (!uav)
    {
        ss << "NULL";
        return ss.str();
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
    uav->GetDesc(&viewDesc);

    ID3D11Resource* resource = nullptr;
    uav->GetResource(&resource);

    if (!resource)
    {
        ss << "resource=NULL";
        return ss.str();
    }

    ID3D11Texture2D* texture = nullptr;

    HRESULT hr = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture)
    );

    if (SUCCEEDED(hr) && texture)
    {
        if (texture == g_candidateTexture)
            ss << "*** CANDIDATE *** ";

        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);

        ss
            << "Texture=" << texture
            << " "
            << desc.Width << "x" << desc.Height
            << " ResourceFormat="
            << FormatName(desc.Format)
            << "(" << static_cast<int>(desc.Format) << ")"
            << " ViewFormat="
            << FormatName(viewDesc.Format)
            << "(" << static_cast<int>(viewDesc.Format) << ")"
            << " Mips=" << desc.MipLevels
            << " Samples=" << desc.SampleDesc.Count
            << " Bind=0x"
            << std::hex << std::uppercase
            << desc.BindFlags;

        texture->Release();
    }
    else
    {
        ss << "not Texture2D";
    }

    resource->Release();
    return ss.str();
}

// ---------------------------------------------------------
// Function typedefs / originals
// ---------------------------------------------------------

using OMSetRenderTargets_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT NumViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView
    );

static OMSetRenderTargets_t
g_originalOMSetRenderTargets = nullptr;

using OMSetRenderTargetsAndUAVs_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT NumRTVs,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV,
    UINT UAVStartSlot,
    UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts
    );

static OMSetRenderTargetsAndUAVs_t
g_originalOMSetRenderTargetsAndUAVs = nullptr;

using PSSetShaderResources_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumViews,
    ID3D11ShaderResourceView* const* ppShaderResourceViews
    );

static PSSetShaderResources_t
g_originalPSSetShaderResources = nullptr;

using CSSetUnorderedAccessViews_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts
    );

static CSSetUnorderedAccessViews_t
g_originalCSSetUnorderedAccessViews = nullptr;

using DrawIndexed_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT IndexCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation
    );

static DrawIndexed_t
g_originalDrawIndexed = nullptr;


using Draw_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT VertexCount,
    UINT StartVertexLocation
    );

static Draw_t
g_originalDraw = nullptr;

using DrawIndexedInstanced_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT IndexCountPerInstance,
    UINT InstanceCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation,
    UINT StartInstanceLocation
    );

static DrawIndexedInstanced_t
g_originalDrawIndexedInstanced = nullptr;


using DrawInstanced_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT VertexCountPerInstance,
    UINT InstanceCount,
    UINT StartVertexLocation,
    UINT StartInstanceLocation
    );

static DrawInstanced_t
g_originalDrawInstanced = nullptr;

using DrawAuto_t =
void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
static DrawAuto_t g_originalDrawAuto = nullptr;

using DrawIndexedInstancedIndirect_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Buffer*,
    UINT
    );
static DrawIndexedInstancedIndirect_t
g_originalDrawIndexedInstancedIndirect = nullptr;

using DrawInstancedIndirect_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Buffer*,
    UINT
    );
static DrawInstancedIndirect_t
g_originalDrawInstancedIndirect = nullptr;


// ---------------------------------------------------------
// Deferred-context diagnostics.
// Keep these originals separate from the immediate-context
// originals above. Immediate and deferred contexts may use
// different D3D11 runtime implementations.
// ---------------------------------------------------------

using CreateDeferredContext_t =
HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device* device,
    UINT ContextFlags,
    ID3D11DeviceContext** ppDeferredContext
    );

static CreateDeferredContext_t
g_originalCreateDeferredContext = nullptr;

static Draw_t
g_deferredOriginalDraw = nullptr;

static DrawIndexed_t
g_deferredOriginalDrawIndexed = nullptr;

static DrawInstanced_t
g_deferredOriginalDrawInstanced = nullptr;

static DrawIndexedInstanced_t
g_deferredOriginalDrawIndexedInstanced = nullptr;

static DrawAuto_t
g_deferredOriginalDrawAuto = nullptr;

static DrawIndexedInstancedIndirect_t
g_deferredOriginalDrawIndexedInstancedIndirect = nullptr;

static DrawInstancedIndirect_t
g_deferredOriginalDrawInstancedIndirect = nullptr;

static void** g_deferredContextVtable = nullptr;
static std::atomic<uint64_t> g_deferredContextCreateCount{ 0 };

struct AltContextVtableHooks
{
    bool used = false;
    void** vtable = nullptr;
    const char* interfaceName = nullptr;

    Draw_t draw = nullptr;
    DrawIndexed_t drawIndexed = nullptr;
    DrawInstanced_t drawInstanced = nullptr;
    DrawIndexedInstanced_t drawIndexedInstanced = nullptr;
    DrawAuto_t drawAuto = nullptr;
    DrawIndexedInstancedIndirect_t drawIndexedInstancedIndirect = nullptr;
    DrawInstancedIndirect_t drawInstancedIndirect = nullptr;
};

static AltContextVtableHooks g_altContextHooks[8]{};
static void** g_baseImmediateContextVtable = nullptr;

static std::atomic<bool> g_immediateContextHooksInstalled{ false };


static AltContextVtableHooks* FindAltContextHooks(
    ID3D11DeviceContext* context)
{
    if (!context)
        return nullptr;

    void** vtable =
        *reinterpret_cast<void***>(context);

    for (auto& entry : g_altContextHooks)
    {
        if (entry.used &&
            entry.vtable == vtable)
        {
            return &entry;
        }
    }

    return nullptr;
}




using Dispatch_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT, UINT, UINT
    );
static Dispatch_t g_originalDispatch = nullptr;

using DispatchIndirect_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Buffer*,
    UINT
    );
static DispatchIndirect_t
g_originalDispatchIndirect = nullptr;

using CopySubresourceRegion_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    UINT, UINT, UINT, UINT,
    ID3D11Resource*,
    UINT,
    const D3D11_BOX*
    );
static CopySubresourceRegion_t
g_originalCopySubresourceRegion = nullptr;

using CopyResource_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    ID3D11Resource*
    );
static CopyResource_t g_originalCopyResource = nullptr;

using UpdateSubresource_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    UINT,
    const D3D11_BOX*,
    const void*,
    UINT,
    UINT
    );
static UpdateSubresource_t g_originalUpdateSubresource = nullptr;

using ClearRenderTargetView_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11RenderTargetView*,
    const FLOAT[4]
    );
static ClearRenderTargetView_t
g_originalClearRenderTargetView = nullptr;


using ClearDepthStencilView_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11DepthStencilView*,
    UINT,
    FLOAT,
    UINT8
    );
static ClearDepthStencilView_t
g_originalClearDepthStencilView = nullptr;

using RSSetViewports_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT,
    const D3D11_VIEWPORT*
    );
static RSSetViewports_t
g_originalRSSetViewports = nullptr;

using ClearUnorderedAccessViewUint_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11UnorderedAccessView*,
    const UINT[4]
    );
static ClearUnorderedAccessViewUint_t
g_originalClearUnorderedAccessViewUint = nullptr;

using ClearUnorderedAccessViewFloat_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11UnorderedAccessView*,
    const FLOAT[4]
    );
static ClearUnorderedAccessViewFloat_t
g_originalClearUnorderedAccessViewFloat = nullptr;

using ResolveSubresource_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    UINT,
    ID3D11Resource*,
    UINT,
    DXGI_FORMAT
    );
static ResolveSubresource_t
g_originalResolveSubresource = nullptr;

using SetShaderResources_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT,
    UINT,
    ID3D11ShaderResourceView* const*
    );

static SetShaderResources_t g_originalVSSetShaderResources = nullptr;
static SetShaderResources_t g_originalGSSetShaderResources = nullptr;
static SetShaderResources_t g_originalHSSetShaderResources = nullptr;
static SetShaderResources_t g_originalDSSetShaderResources = nullptr;
static SetShaderResources_t g_originalCSSetShaderResources = nullptr;

using ExecuteCommandList_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    ID3D11CommandList* pCommandList,
    BOOL RestoreContextState
    );

static ExecuteCommandList_t
g_originalExecuteCommandList = nullptr;

// ---------------------------------------------------------
// Bend Studio screen-space shadows (DX11 / FXC adaptation)
// ---------------------------------------------------------
// bend_sss_cpu.h retains Bend's Apache-2.0 code with a float-literal warning fix.
// The GPU algorithm below is adapted from Bend's bend_sss_gpu.h for
// shader model 5.0: wave intrinsics are intentionally replaced by a
// per-thread early-out after the required group barrier.

struct SSSConfig
{
    bool enabled = false;
    bool localLighting = true;
    int localSamples = 16;
    float localRadiusPixels = 5.0f;
    float localDepthBias = 0.05f;
    float localThickness = 0.20f;
    float contactStrength = 0.30f;
    bool pointShadows = false;
    bool autoPointShadows = true;
    float autoLightThreshold = 0.38f;
    float autoRadiusFraction = 0.85f;
    float autoStability = 0.90f;
    bool temporalShadows = true;
    float temporalWeight = 0.80f;
    float temporalDepthThreshold = 0.35f;
    int pointSamples = 32;
    float pointBias = 0.04f;
    float pointThickness = 1.25f;
    float pointStrength = 0.85f;
    float pointLightWorld[4][4]{}; // xyz and radius in world units
    int pointLightCount = 0;
    float lightDirection[3] = { -0.35f, -0.85f, -0.40f };
    int sampleCount = 60;
    int hardShadowSamples = 4;
    int fadeOutSamples = 8;
    float surfaceThickness = 0.005f;
    float bilinearThreshold = 0.02f;
    float shadowContrast = 4.0f;
    float strength = 0.65f;
    float ambientFloor = 0.35f;
    bool ignoreEdgePixels = false;
    bool usePrecisionOffset = false;
    bool bilinearSamplingOffsetMode = false;
    bool useEarlyOut = true;

    // Do not let SSAO/contact attenuation darken emissive surfaces.
    // The mask is derived from the unshadowed scene color.  Peak channel is
    // used rather than luminance so saturated red/green/blue emitters are
    // protected as well as white fixtures.
    bool protectEmissives = true;
    float emissiveThreshold = 0.78f;
    float emissiveSoftness = 0.17f;
    bool protectTransparentWorld = true;

    // 0 = normal composite
    // 1 = raw contact occlusion (white shadow on black)
    // 2 = temporally resolved contact occlusion
    // 3 = transparent world coverage
    int debugView = 0;
};

struct alignas(16) SSSRaymarchConstants
{
    float lightCoordinate[4];
    int waveOffset[2];
    float farDepthValue;
    float nearDepthValue;

    float invDepthTextureSize[2];
    float surfaceThickness;
    float bilinearThreshold;

    float shadowContrast;
    uint32_t ignoreEdgePixels;
    uint32_t usePrecisionOffset;
    uint32_t bilinearSamplingOffsetMode;

    uint32_t useEarlyOut;
    uint32_t debugOutputEdgeMask;
    uint32_t debugOutputThreadIndex;
    uint32_t debugOutputWaveIndex;
};

struct alignas(16) SSSCompositeConstants
{
    float strength;
    float ambientFloor;
    float debugView;
    float maskViewmodel;

    float protectEmissives;
    float emissiveThreshold;
    float emissiveSoftness;
    float protectTransparentWorld;
};

struct alignas(16) SSSLocalConstants
{
    float size[2];
    float traceRadius;
    float depthBias;
    float projectionZ[4]; // p[10], p[11], p[14], p[15], row-vector projection
    float thickness;
    uint32_t samples;
    float pointBias;
    float pointThickness;
    float pointStrength;
    uint32_t pointSamples;
    uint32_t pointCount;
    uint32_t autoCount;
    float pointLights[4][4]; // projected pixel xy, depth, screen radius
};

struct alignas(16) SSSAutoConstants
{
    float size[2];
    float threshold;
    float radius;
    float stability;
    uint32_t hasHistory;
    float jitterDelta[2];
    uint32_t maskViewmodel;
    float padding[3];
};

struct alignas(16) SSSTemporalConstants
{
    float size[2];
    float jitterDelta[2];
    float projectionZ[4];
    float historyWeight;
    float depthThreshold;
    uint32_t hasHistory;
    uint32_t autoEnabled;
};

static_assert(sizeof(SSSRaymarchConstants) == 80, "SSS raymarch constant buffer layout mismatch");
static_assert(sizeof(SSSCompositeConstants) == 32, "SSS composite constant buffer layout mismatch");
static_assert(sizeof(SSSLocalConstants) == 128, "SSS local constant buffer layout mismatch");
static_assert(sizeof(SSSAutoConstants) == 48, "SSS auto light CB layout mismatch");
static_assert(sizeof(SSSTemporalConstants) == 48, "SSS temporal CB layout mismatch");

static SSSConfig g_sssConfig{};
static HybridDynamicShadows g_hybridDynamicShadows{};
static MutantScreenShadows g_actorShadows{};

// Material-major grouping for the newly identified 50,644-byte human/corpse
// mesh. KEX submits all instances of material A, then material B, then C:
//   A = 144  indices @ StartIndex 0
//   B = 1260 indices @ StartIndex 144
//   C = 4068 indices @ StartIndex 1404
//
// Each range therefore needs its own per-frame occurrence counter. The same
// occurrence slot across A/B/C is treated as one shadow caster.
struct HumanShadowGrouping
{
    uint64_t frame = UINT64_MAX;
    UINT rangeA = 0;
    UINT rangeB = 0;
    UINT rangeC = 0;

    void BeginFrame(uint64_t f)
    {
        if (frame == f)
            return;

        frame = f;
        rangeA = 0;
        rangeB = 0;
        rangeC = 0;
    }

    bool GetInstanceSlot(
        UINT indexCount,
        UINT startIndex,
        UINT& outSlot)
    {
        if (indexCount == 144 && startIndex == 0)
        {
            outSlot = rangeA++;
            return true;
        }

        if (indexCount == 1260 && startIndex == 144)
        {
            outSlot = rangeB++;
            return true;
        }

        if (indexCount == 4068 && startIndex == 1404)
        {
            outSlot = rangeC++;
            return true;
        }

        return false;
    }
};

static HumanShadowGrouping g_humanShadowGrouping{};
struct ActorShadowConfig
{
    bool enabled = false;
    bool loaded = false;
    UINT debugMask = 0;
    UINT shadowMapResolution = 512;
    float distance = 64.0f;
    float primaryMaxDistance = 64.0f;
    float secondaryMaxDistance = 12.0f;
    float thickness = 0.045f;
    float strength = 0.82f;
    float stepLength = 0.040f;
    float softRadius = 1.0f;
    float casterExpandRadius = 0.60f;
    float gapFillRadius = 1.0f;
    float gapFillStrength = 0.45f;
    float depthSigma = 0.0010f;
    float endFade = 0.20f;

    // Post-filter controls for the geometry shadow map.
    float shadowGamma = 0.68f;
    float filterRadius = 2.0f;
    float artifactReject = 0.07f;
    UINT lightRiseFrames = 3;
    UINT lightFadeFrames = 8;
    float lightBrightnessReference = 4.0f;
    float secondaryMinLightRatio = 0.55f;
    UINT missingLightHoldFrames = 2;
    bool floorSeparation = true;
    UINT floorBlockerSteps = 12, floorUpAxis = 2;
    float floorSeparationBias = 0.12f;
    UINT occluderSteps = 0;
    float occluderRadius = 0.38f;
    float receiverLightRelief = 0.65f;
    UINT sourceIsolation = 0;
    UINT offscreenHoldFrames = 180;

    // Compatibility values for the unchanged Composite signature; the
    // geometry map does not trace screen-space rays or use a fixed direction.
    float screenStepPixels = 0.75f;
    UINT maxSteps = 512;
    float direction[3] = { -0.35f, -0.25f, -0.90f };
};
static ActorShadowConfig g_actorShadowConfig{};

// An actor adapter calls this on the render thread, while the posed mesh
// buffers and world transform for the current world frame are available.
// Buffer references are retained until the next frame. Static room meshes
// and the first-person viewmodel must not be submitted.
extern "C" __declspec(dllexport) BOOL STDMETHODCALLTYPE SS2HybridSubmitCaster(
    ID3D11Buffer* posedVertices, UINT stride, UINT vertexOffset,
    ID3D11Buffer* indices, DXGI_FORMAT indexFormat,
    UINT indexCount, UINT startIndex, INT baseVertex,
    const float world[16])
{
    const bool accepted = g_hybridDynamicShadows.Submit(
        g_frame.load(std::memory_order_relaxed),
        posedVertices, stride, vertexOffset, indices, indexFormat,
        indexCount, startIndex, baseVertex, world);
    static uint64_t s_submissions = 0;
    if (accepted && (++s_submissions <= 8 || s_submissions % 600 == 0))
        ContextLog("[HYBRID] Posed caster submitted Frame=" +
            std::to_string(g_frame.load(std::memory_order_relaxed)) +
            " Indices=" + std::to_string(indexCount));
    return accepted ? TRUE : FALSE;
}
static bool g_sssConfigLoaded = false;
static bool g_sssInitAttempted = false;
static bool g_sssReady = false;
static uint64_t g_sssOutputFrame = UINT64_MAX;
static uint64_t g_sssExecutionCount = 0;

static ID3D11Device* g_sssDevice = nullptr;
static ID3D11DeviceContext* g_sssDeferred = nullptr;
static ID3D11ComputeShader* g_sssRaymarchCS = nullptr;
static ID3D11ComputeShader* g_sssLocalCS = nullptr;
static ID3D11ComputeShader* g_sssAutoCS = nullptr;
static ID3D11ComputeShader* g_sssTemporalCS = nullptr;
static ID3D11VertexShader* g_sssCompositeVS = nullptr;
static ID3D11PixelShader* g_sssCompositePS = nullptr;
static ID3D11Buffer* g_sssRaymarchCB = nullptr;
static ID3D11Buffer* g_sssLocalCB = nullptr;
static ID3D11Buffer* g_sssAutoCB = nullptr;
static ID3D11Buffer* g_sssTemporalCB = nullptr;
static ID3D11Buffer* g_sssAutoLights = nullptr;
static ID3D11Buffer* g_sssAutoHistory = nullptr;
static ID3D11ShaderResourceView* g_sssAutoHistorySRV = nullptr;
static bool g_sssAutoHistoryValid = false;
static uint64_t g_sssAutoHistoryFrame = UINT64_MAX;
static ID3D11ShaderResourceView* g_sssAutoSRV = nullptr;
static ID3D11UnorderedAccessView* g_sssAutoUAV = nullptr;
static ID3D11Buffer* g_sssAutoStaging = nullptr;
static ID3D11SamplerState* g_sssLinearClampSampler = nullptr;
static ID3D11Buffer* g_sssCompositeCB = nullptr;
static ID3D11SamplerState* g_sssPointBorderSampler = nullptr;
static ID3D11RasterizerState* g_sssRasterizer = nullptr;
static ID3D11DepthStencilState* g_sssDepthDisabled = nullptr;

static ID3D11Texture2D* g_sssShadowTexture = nullptr;
static ID3D11ShaderResourceView* g_sssShadowSRV = nullptr;
static ID3D11UnorderedAccessView* g_sssShadowUAV = nullptr;
static ID3D11Texture2D* g_sssResolvedTexture = nullptr;
static ID3D11ShaderResourceView* g_sssResolvedSRV = nullptr;
static ID3D11UnorderedAccessView* g_sssResolvedUAV = nullptr;
static ID3D11Texture2D* g_sssMaskHistory = nullptr;
static ID3D11ShaderResourceView* g_sssMaskHistorySRV = nullptr;
static ID3D11Texture2D* g_sssDepthHistory = nullptr;
static ID3D11ShaderResourceView* g_sssDepthHistorySRV = nullptr;
static bool g_sssMaskHistoryValid = false;
static uint64_t g_sssMaskHistoryFrame = UINT64_MAX;

static ID3D11Texture2D* g_sssColorTexture = nullptr;
static ID3D11ShaderResourceView* g_sssColorSRV = nullptr;
static ID3D11RenderTargetView* g_sssColorRTV = nullptr;

static std::wstring SSSGetIniPath()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&SSSGetIniPath),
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

static std::string SSSPathUtf8(const std::wstring& path)
{
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, path.c_str(),
        static_cast<int>(path.size()), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string result(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(),
        static_cast<int>(path.size()), &result[0], bytes, nullptr, nullptr);
    return result;
}

static float SSSReadFloat(
    const wchar_t* key,
    float fallback)
{
    wchar_t fallbackText[64]{};
    swprintf_s(fallbackText, _countof(fallbackText), L"%.8g", static_cast<double>(fallback));

    wchar_t text[128]{};
    const std::wstring path = SSSGetIniPath();
    GetPrivateProfileStringW(
        L"ScreenSpaceShadows",
        key,
        fallbackText,
        text,
        static_cast<DWORD>(_countof(text)),
        path.c_str());

    wchar_t* end = nullptr;
    const double value = std::wcstod(text, &end);
    if (!end || end == text || !std::isfinite(value))
        return fallback;

    return static_cast<float>(value);
}

static int SSSReadInt(
    const wchar_t* key,
    int fallback)
{
    return GetPrivateProfileIntW(
        L"ScreenSpaceShadows",
        key,
        fallback,
        SSSGetIniPath().c_str());
}

static bool SSSReadBool(
    const wchar_t* key,
    bool fallback)
{
    return SSSReadInt(key, fallback ? 1 : 0) != 0;
}

static void ActorShadowLoadConfig()
{
    if (g_actorShadowConfig.loaded) return;
    const std::wstring path = SSSGetIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_actorShadowConfig.loaded = true;
    const wchar_t* section = L"ActorShadows";
    g_actorShadowConfig.enabled = GetPrivateProfileIntW(
        section, L"Enabled", 1, path.c_str()) != 0;
    const UINT requestedShadowMapResolution = GetPrivateProfileIntW(
        section, L"ShadowMapResolution", 512u, path.c_str());
    g_actorShadows.ConfigureShadowMapResolution(requestedShadowMapResolution);
    g_actorShadowConfig.shadowMapResolution = g_actorShadows.ShadowMapResolution();
    if (requestedShadowMapResolution != g_actorShadowConfig.shadowMapResolution)
        ContextLog("[ACTOR] Invalid ShadowMapResolution=" +
            std::to_string(requestedShadowMapResolution) +
            "; using 512. Valid: 256, 512, 1024, 2048.");
    g_actorShadowConfig.debugMask = (std::min)(5u,
        GetPrivateProfileIntW(section, L"DebugMask", 0, path.c_str()));
    auto number = [&](const wchar_t* key, float fallback)
    {
        wchar_t defaultText[32]{};
        swprintf_s(defaultText, _countof(defaultText), L"%.6g",
            static_cast<double>(fallback));
        wchar_t value[64]{};
        GetPrivateProfileStringW(section, key, defaultText, value,
            static_cast<DWORD>(_countof(value)), path.c_str());
        wchar_t* end = nullptr;
        const float result = std::wcstof(value, &end);
        return end && end != value && std::isfinite(result) ? result : fallback;
    };
    g_actorShadowConfig.distance = (std::max)(0.25f,
        (std::min)(120.0f, number(L"MaxDistance", 64.0f)));
    g_actorShadowConfig.primaryMaxDistance = (std::max)(0.25f,
        (std::min)(120.0f, number(L"PrimaryMaxDistance",
            (std::min)(g_actorShadowConfig.distance, 64.0f))));
    g_actorShadowConfig.secondaryMaxDistance = (std::max)(0.25f,
        (std::min)(120.0f, number(L"SecondaryMaxDistance",
            g_actorShadowConfig.distance)));
    g_actorShadowConfig.strength = (std::max)(0.0f,
        (std::min)(1.0f, number(L"Strength", 0.82f)));
    g_actorShadowConfig.softRadius = (std::max)(0.0f,
        (std::min)(4.0f, number(L"SoftRadiusPixels", 1.0f)));
    g_actorShadowConfig.gapFillRadius = (std::max)(0.0f,
        (std::min)(2.0f, number(L"GapFillRadiusPixels", 1.0f)));
    g_actorShadowConfig.gapFillStrength = (std::max)(0.0f,
        (std::min)(1.0f, number(L"GapFillStrength", 0.45f)));
    g_actorShadowConfig.depthSigma = (std::max)(0.00002f,
        (std::min)(0.02f, number(L"DepthSigma", 0.0010f)));
    g_actorShadowConfig.shadowGamma = (std::max)(0.35f,
        (std::min)(1.5f, number(L"ShadowGamma", 0.68f)));
    g_actorShadowConfig.filterRadius = (std::max)(0.5f,
        (std::min)(2.0f, number(L"FilterRadiusPixels", 2.0f)));
    g_actorShadowConfig.artifactReject = (std::max)(0.0f,
        (std::min)(0.45f, number(L"ArtifactReject", 0.07f)));
    g_actorShadowConfig.lightRiseFrames =
        (std::max)(1u, (std::min)(30u, GetPrivateProfileIntW(section,
            L"LightRiseFrames", GetPrivateProfileIntW(section,
                L"LightSwitchConfirmFrames", 3u, path.c_str()),
            path.c_str())));
    g_actorShadowConfig.lightFadeFrames =
        (std::max)(1u, (std::min)(60u, GetPrivateProfileIntW(section,
            L"LightFadeFrames", GetPrivateProfileIntW(section,
                L"LightTransitionFrames", 8u, path.c_str()),
            path.c_str())));
    g_actorShadowConfig.lightBrightnessReference =
        (std::max)(0.1f, (std::min)(32.0f,
            number(L"LightBrightnessReference", 4.0f)));
    g_actorShadowConfig.secondaryMinLightRatio =
        (std::max)(0.0f, (std::min)(0.95f,
            number(L"SecondaryMinLightRatio", 0.55f)));
    g_actorShadowConfig.missingLightHoldFrames =
        (std::min)(4u, GetPrivateProfileIntW(section,
            L"MissingLightHoldFrames", 2u, path.c_str()));
    g_actorShadowConfig.occluderSteps =
        (std::min)(20u, GetPrivateProfileIntW(section,
            L"OccluderSteps", 0u, path.c_str()));
    g_actorShadowConfig.occluderRadius = (std::max)(0.08f,
        (std::min)(0.8f, number(L"OccluderRadius", 0.38f)));
    g_actorShadowConfig.receiverLightRelief = (std::max)(0.0f,
        (std::min)(1.0f, number(L"ReceiverLightRelief", 0.65f)));
    const UINT rawSourceIsolation = GetPrivateProfileIntW(section,
        L"SourceIsolation", 0u, path.c_str());
    g_actorShadowConfig.sourceIsolation =
        rawSourceIsolation <= 2u ? rawSourceIsolation : 0u;
    g_actorShadowConfig.offscreenHoldFrames = (std::min)(600u,
        GetPrivateProfileIntW(section, L"OffscreenHoldFrames", 180u,
            path.c_str()));
    g_actorShadows.ConfigureOffscreenHold(
        g_actorShadowConfig.offscreenHoldFrames);
    g_actorShadowConfig.floorSeparation = GetPrivateProfileIntW(section,
        L"FloorSeparation", 1u, path.c_str()) != 0;
    g_actorShadowConfig.floorBlockerSteps = (std::max)(4u, (std::min)(20u,
        GetPrivateProfileIntW(section,L"FloorBlockerSteps",12u,path.c_str())));
    g_actorShadowConfig.floorUpAxis = (std::min)(2u,
        GetPrivateProfileIntW(section,L"FloorUpAxis",2u,path.c_str()));
    g_actorShadowConfig.floorSeparationBias = (std::max)(0.03f,
        (std::min)(0.5f,number(L"FloorSeparationBias",0.12f)));
    g_actorShadows.ConfigureFloorSeparation(g_actorShadowConfig.floorSeparation,
        g_actorShadowConfig.floorBlockerSteps,g_actorShadowConfig.floorSeparationBias,
        g_actorShadowConfig.floorUpAxis);
    g_actorShadows.ConfigureReceiverOcclusion(
        g_actorShadowConfig.occluderSteps,
        g_actorShadowConfig.occluderRadius,
        g_actorShadowConfig.receiverLightRelief);
    g_actorShadows.ConfigureSourceIsolation(
        g_actorShadowConfig.sourceIsolation);
    g_actorShadows.ConfigureSourceDistances(
        g_actorShadowConfig.primaryMaxDistance,
        g_actorShadowConfig.secondaryMaxDistance);
    g_actorShadows.ConfigureSecondaryLightRatio(
        g_actorShadowConfig.secondaryMinLightRatio);
    g_actorShadows.ConfigureLightTransitions(
        g_actorShadowConfig.lightRiseFrames,
        g_actorShadowConfig.lightFadeFrames,
        g_actorShadowConfig.missingLightHoldFrames,
        g_actorShadowConfig.lightBrightnessReference);
    ContextLog("[ACTOR] Room-light geometry shadows " +
        std::string(g_actorShadowConfig.enabled ? "enabled" : "disabled") +
        " ShadowMapResolution=" + std::to_string(g_actorShadowConfig.shadowMapResolution) +
        " MaxDistance=" + std::to_string(g_actorShadowConfig.distance) +
        " PrimaryMaxDistance=" + std::to_string(g_actorShadowConfig.primaryMaxDistance) +
        " SecondaryMaxDistance=" + std::to_string(g_actorShadowConfig.secondaryMaxDistance) +
        " Strength=" + std::to_string(g_actorShadowConfig.strength) +
        " Gamma=" + std::to_string(g_actorShadowConfig.shadowGamma) +
        " FilterRadius=" + std::to_string(g_actorShadowConfig.filterRadius) +
        " FloorSeparation=" + std::to_string(g_actorShadowConfig.floorSeparation) +
        " FloorBlockerSteps=" + std::to_string(g_actorShadowConfig.floorBlockerSteps) +
        " FloorUpAxis=" + std::to_string(g_actorShadowConfig.floorUpAxis) +
        " FloorSeparationBias=" + std::to_string(g_actorShadowConfig.floorSeparationBias) +
        " OccluderSteps=" + std::to_string(g_actorShadowConfig.occluderSteps) +
        " OccluderRadius=" + std::to_string(g_actorShadowConfig.occluderRadius) +
        " ReceiverLightRelief=" + std::to_string(g_actorShadowConfig.receiverLightRelief) +
        " DebugMask=" + std::to_string(g_actorShadowConfig.debugMask) +
        " SourceIsolation=" + std::to_string(g_actorShadowConfig.sourceIsolation) +
        " OffscreenHoldFrames=" + std::to_string(g_actorShadowConfig.offscreenHoldFrames) +
        " Rise=" + std::to_string(g_actorShadowConfig.lightRiseFrames) +
        " Fade=" + std::to_string(g_actorShadowConfig.lightFadeFrames) +
        " BrightnessReference=" + std::to_string(g_actorShadowConfig.lightBrightnessReference) +
        " SecondaryMinLightRatio=" + std::to_string(g_actorShadowConfig.secondaryMinLightRatio) +
        " MissingHold=" + std::to_string(g_actorShadowConfig.missingLightHoldFrames));
}

static void SSSLoadConfig()
{
    if (g_sssConfigLoaded)
        return;

    const std::wstring iniPath = SSSGetIniPath();
    const bool iniExists = GetFileAttributesW(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!iniExists)
    {
        static bool loggedMissing = false;
        if (!loggedMissing)
        {
            ContextLog("[SSS] Config missing beside dxgi.dll; retrying at world handoff");
            loggedMissing = true;
        }
        return;
    }
    g_sssConfigLoaded = true;
    ContextLog(std::string("[SSS] Config file ") +
        "found: " +
        SSSPathUtf8(iniPath));

    g_sssConfig.enabled = SSSReadBool(L"Enabled", false);
    // Contact depth shading is the only configurable screen-space path.
    g_sssConfig.localLighting = true;
    g_sssConfig.pointShadows = false;
    g_sssConfig.autoPointShadows = false;
    g_sssConfig.localSamples = (std::max)(8, (std::min)(32, SSSReadInt(L"ContactSamples", 16)));
    g_sssConfig.localRadiusPixels = (std::max)(2.0f, (std::min)(64.0f, SSSReadFloat(L"ContactRadiusPixels", 5.0f)));
    g_sssConfig.localDepthBias = (std::max)(0.0001f, SSSReadFloat(L"ContactDepthBias", 0.05f));
    g_sssConfig.localThickness = (std::max)(0.01f, SSSReadFloat(L"ContactThickness", 0.20f));
    g_sssConfig.contactStrength = (std::max)(0.0f, (std::min)(1.0f,
        SSSReadFloat(L"ContactStrength", 0.30f)));
    g_sssConfig.temporalShadows = SSSReadBool(L"TemporalShadows", true);
    g_sssConfig.temporalWeight = (std::max)(0.0f, (std::min)(0.95f, SSSReadFloat(L"TemporalWeight", 0.80f)));
    g_sssConfig.temporalDepthThreshold = (std::max)(0.01f, SSSReadFloat(L"TemporalDepthThreshold", 0.35f));
    g_sssConfig.ambientFloor = (std::max)(0.0f, (std::min)(1.0f, SSSReadFloat(L"AmbientFloor", 0.35f)));
    g_sssConfig.protectEmissives =
        SSSReadBool(L"ProtectEmissives", true);
    g_sssConfig.emissiveThreshold =
        (std::max)(0.0f, (std::min)(1.0f,
            SSSReadFloat(L"EmissiveThreshold", 0.78f)));
    g_sssConfig.emissiveSoftness =
        (std::max)(0.001f, (std::min)(0.50f,
            SSSReadFloat(L"EmissiveSoftness", 0.17f)));
    g_sssConfig.protectTransparentWorld =
        SSSReadBool(L"ProtectTransparentWorld", true);

    g_sssConfig.debugView = (std::max)(0, (std::min)(6,
        SSSReadInt(L"DebugView", 0)));

    std::ostringstream ss;
    ss << "[SSS] CONFIG"
       << " Enabled=" << (g_sssConfig.enabled ? 1 : 0)
       << " Mode=Contact"
       << " Samples=" << g_sssConfig.localSamples
       << " Radius=" << g_sssConfig.localRadiusPixels
       << " Bias=" << g_sssConfig.localDepthBias
       << " Thickness=" << g_sssConfig.localThickness
       << " Strength=" << g_sssConfig.contactStrength
       << " Temporal=" << (g_sssConfig.temporalShadows ? 1 : 0)
       << " AmbientFloor=" << g_sssConfig.ambientFloor
       << " ProtectEmissives=" << (g_sssConfig.protectEmissives ? 1 : 0)
       << " EmissiveThreshold=" << g_sssConfig.emissiveThreshold
       << " EmissiveSoftness=" << g_sssConfig.emissiveSoftness
       << " ProtectTransparentWorld=" <<
            (g_sssConfig.protectTransparentWorld ? 1 : 0)
       << " DebugView=" << g_sssConfig.debugView;
    ContextLog(ss.str());
}

static void SSSReleaseSizeDependentResources()
{
    if (g_sssDepthHistorySRV) { g_sssDepthHistorySRV->Release(); g_sssDepthHistorySRV = nullptr; }
    if (g_sssDepthHistory) { g_sssDepthHistory->Release(); g_sssDepthHistory = nullptr; }
    if (g_sssMaskHistorySRV) { g_sssMaskHistorySRV->Release(); g_sssMaskHistorySRV = nullptr; }
    if (g_sssMaskHistory) { g_sssMaskHistory->Release(); g_sssMaskHistory = nullptr; }
    if (g_sssResolvedUAV) { g_sssResolvedUAV->Release(); g_sssResolvedUAV = nullptr; }
    if (g_sssResolvedSRV) { g_sssResolvedSRV->Release(); g_sssResolvedSRV = nullptr; }
    if (g_sssResolvedTexture) { g_sssResolvedTexture->Release(); g_sssResolvedTexture = nullptr; }
    g_sssMaskHistoryValid = false;
    g_sssMaskHistoryFrame = UINT64_MAX;
    g_sssAutoHistoryValid = false;
    g_sssAutoHistoryFrame = UINT64_MAX;
    if (g_sssColorRTV) { g_sssColorRTV->Release(); g_sssColorRTV = nullptr; }
    if (g_sssColorSRV) { g_sssColorSRV->Release(); g_sssColorSRV = nullptr; }
    if (g_sssColorTexture) { g_sssColorTexture->Release(); g_sssColorTexture = nullptr; }

    if (g_sssShadowUAV) { g_sssShadowUAV->Release(); g_sssShadowUAV = nullptr; }
    if (g_sssShadowSRV) { g_sssShadowSRV->Release(); g_sssShadowSRV = nullptr; }
    if (g_sssShadowTexture) { g_sssShadowTexture->Release(); g_sssShadowTexture = nullptr; }

    g_sssOutputFrame = UINT64_MAX;
}

static bool SSSCompileShader(
    ID3D11Device* device,
    const char* source,
    const char* sourceName,
    const char* entry,
    const char* target,
    const D3D_SHADER_MACRO* macros,
    ID3DBlob** outBlob)
{
    if (!device || !source || !entry || !target || !outBlob)
        return false;

    *outBlob = nullptr;

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_46.dll");
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_43.dll");
    if (!compiler)
    {
        ContextLog("[SSS] D3DCompiler not found");
        return false;
    }

    auto compileFn = reinterpret_cast<D3DCompileFn>(
        GetProcAddress(compiler, "D3DCompile"));

    if (!compileFn)
    {
        FreeLibrary(compiler);
        ContextLog("[SSS] D3DCompile export not found");
        return false;
    }

    ID3DBlob* errors = nullptr;
    const HRESULT hr = compileFn(
        source,
        std::strlen(source),
        sourceName,
        macros,
        nullptr,
        entry,
        target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        outBlob,
        &errors);

    if (FAILED(hr) || !*outBlob)
    {
        std::ostringstream ss;
        ss << "[SSS] Shader compile failed"
           << " Source=" << sourceName
           << " Entry=" << entry
           << " Target=" << target
           << " HRESULT=0x" << std::hex
           << static_cast<unsigned long>(hr) << std::dec;
        if (errors && errors->GetBufferPointer())
            ss << " Error=" << static_cast<const char*>(errors->GetBufferPointer());
        ContextLog(ss.str());
    }

    if (errors) errors->Release();
    FreeLibrary(compiler);
    return SUCCEEDED(hr) && *outBlob;
}

#include "ScreenSpaceGI.h"

static ScreenSpaceGI g_screenSpaceGI;
static ScreenSpaceGIConfig g_screenSpaceGIConfig{};
static bool g_screenSpaceGIConfigLoaded = false;

static float ScreenSpaceGIReadFloat(const wchar_t* key, float fallback)
{
    wchar_t defaultText[64]{};
    swprintf_s(defaultText, _countof(defaultText), L"%.8g",
        static_cast<double>(fallback));
    wchar_t valueText[128]{};
    GetPrivateProfileStringW(L"ScreenSpaceGI", key, defaultText,
        valueText, static_cast<DWORD>(_countof(valueText)),
        SSSGetIniPath().c_str());
    wchar_t* end = nullptr;
    const double value = std::wcstod(valueText, &end);
    return end != valueText && std::isfinite(value) ?
        static_cast<float>(value) : fallback;
}

static void ScreenSpaceGILoadConfig()
{
    if (g_screenSpaceGIConfigLoaded) return;
    const std::wstring path = SSSGetIniPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_screenSpaceGIConfigLoaded = true;
    auto giInt = [&](const wchar_t* key, UINT fallback) -> UINT {
        return GetPrivateProfileIntW(L"ScreenSpaceGI", key, fallback, path.c_str());
    };
    auto bounded = [&](const wchar_t* key, float fallback, float lo, float hi) {
        return (std::max)(lo, (std::min)(hi, ScreenSpaceGIReadFloat(key, fallback)));
    };
    auto boundedInt = [&](const wchar_t* key, UINT fallback, UINT lo, UINT hi) -> UINT {
        const UINT value = giInt(key, fallback);
        return value < lo ? lo : (value > hi ? hi : value);
    };
    g_screenSpaceGIConfig.enabled = giInt(L"Enabled", 0u) != 0u;
    g_screenSpaceGIConfig.strength = bounded(L"Strength", 0.35f, 0.0f, 1.0f);
    g_screenSpaceGIConfig.maxDistance = bounded(L"MaxDistance", 8.0f, 0.25f, 32.0f);
    g_screenSpaceGIConfig.thickness = bounded(L"Thickness", 0.18f, 0.01f, 1.0f);
    g_screenSpaceGIConfig.normalBias = bounded(L"NormalBias", 0.08f, 0.001f, 0.4f);
    g_screenSpaceGIConfig.maxRadiance = bounded(L"MaxRadiance", 0.85f, 0.05f, 4.0f);
    g_screenSpaceGIConfig.rays = boundedInt(L"Rays", 8u, 1u, 64u);
    g_screenSpaceGIConfig.steps = boundedInt(L"Steps", 32u, 4u, 128u);
    g_screenSpaceGIConfig.bounces = boundedInt(L"Bounces", 1u, 1u, 8u);
    g_screenSpaceGIConfig.bounceDecay = bounded(L"BounceDecay", 0.5f, 0.0f, 0.95f);
    g_screenSpaceGIConfig.debugView = boundedInt(L"DebugView", 0u, 0u, 4u);
    if (g_screenSpaceGIConfig.enabled)
        ContextLog("[SSGI] Screen-space ray tracing enabled Rays=" +
            std::to_string(g_screenSpaceGIConfig.rays) + " Steps=" +
            std::to_string(g_screenSpaceGIConfig.steps) + " Strength=" +
            std::to_string(g_screenSpaceGIConfig.strength) + " Bounces=" +
            std::to_string(g_screenSpaceGIConfig.bounces) + " BounceDecay=" +
            std::to_string(g_screenSpaceGIConfig.bounceDecay));
}

// Mark pixels covered by blended, depth-tested world geometry. The world
// depth behind a glass pane is opaque-room depth, so it cannot identify the
// foreground pane during the later contact composite. Replay only the
// geometry into a private mask, never into the game color/depth targets.
class SSSTransparentCoverage
{
public:
    ~SSSTransparentCoverage() { Reset(); }
    ID3D11ShaderResourceView* ForFrame(uint64_t frame) const
    { return frame_ == frame && draws_ ? srv_ : nullptr; }
    UINT DrawsForFrame(uint64_t frame) const
    { return frame_ == frame ? draws_ : 0; }
    std::string DiagnosticsForFrame(uint64_t frame) const
    {
        std::ostringstream ss;
        ss << " Candidates=" << (statsFrame_ == frame ? candidates_ : 0)
           << " OffWorldTarget=" << (statsFrame_ == frame ? offTarget_ : 0)
           << " NonBlended=" << (statsFrame_ == frame ? nonBlended_ : 0)
           << " RejectedBlend=" << (statsFrame_ == frame ? otherBlend_ : 0)
           << " NoDepthView=" << (statsFrame_ == frame ? noDepthView_ : 0)
           << " NoDepthTest=" << (statsFrame_ == frame ? noDepthTest_ : 0)
           << " DepthWrites=" << (statsFrame_ == frame ? depthWrites_ : 0)
           << " UnsafeReplay=" << (statsFrame_ == frame ? unsafeReplay_ : 0)
           << " NoPixelShader=" << (statsFrame_ == frame ? noPixelShader_ : 0)
           << " SetupFailed=" << (statsFrame_ == frame ? setupFailed_ : 0);
        if (statsFrame_ == frame)
        {
            ss << " BlendPairs=";
            for (UINT i = 0; i < blendPairCount_; ++i)
            {
                if (i) ss << ",";
                ss << static_cast<UINT>(blendPairs_[i].src) << "/"
                   << static_cast<UINT>(blendPairs_[i].dst) << ":"
                   << blendPairs_[i].count;
            }
        }
        return ss.str();
    }

    template<class DrawFn>
    void Capture(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, DrawFn draw)
    {
        if (!context || !worldColor ||
            !g_originalOMSetRenderTargetsAndUAVs)
            return;
        if (statsFrame_ != frame)
        {
            statsFrame_ = frame;
            candidates_ = offTarget_ = nonBlended_ = otherBlend_ =
                noDepthView_ =
                noDepthTest_ = depthWrites_ = unsafeReplay_ = noPixelShader_ =
                setupFailed_ = 0;
            blendPairCount_ = 0;
        }
        ++candidates_;
        // Test the actual output binding. The cached world-target flag can
        // lag a render-target change made by an unhooked binding path.
        ID3D11RenderTargetView* oldRTVs[8]{};
        ID3D11DepthStencilView* oldDSV = nullptr;
        context->OMGetRenderTargets(8, oldRTVs, &oldDSV);
        if (!oldRTVs[0] || !ViewUsesTexture2D(oldRTVs[0], worldColor))
        {
            ++offTarget_;
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV);
            return;
        }
        ID3D11BlendState* blend = nullptr;
        FLOAT factors[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&blend, factors, &sampleMask);
        D3D11_BLEND_DESC blendDesc{};
        if (blend) blend->GetDesc(&blendDesc);
        const bool blended = blend && blendDesc.RenderTarget[0].BlendEnable &&
            (blendDesc.RenderTarget[0].RenderTargetWriteMask &
                D3D11_COLOR_WRITE_ENABLE_RED);
        if (!blended)
        {
            ++nonBlended_;
            Drop(blend);
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV);
            return;
        }
        const auto& rtBlend = blendDesc.RenderTarget[0];
        UINT blendPair = 0;
        for (; blendPair < blendPairCount_; ++blendPair)
            if (blendPairs_[blendPair].src == rtBlend.SrcBlend &&
                blendPairs_[blendPair].dst == rtBlend.DestBlend)
                break;
        if (blendPair == blendPairCount_ && blendPairCount_ < 8)
        {
            blendPairs_[blendPair].src = rtBlend.SrcBlend;
            blendPairs_[blendPair].dst = rtBlend.DestBlend;
            blendPairs_[blendPair].count = 0;
            ++blendPairCount_;
        }
        if (blendPair < blendPairCount_)
            ++blendPairs_[blendPair].count;
        // DLAA keeps more screen-space lighting draws on the world target
        // than Quality. Additive/other blends made the raw mask light up on
        // fixtures and opaque surfaces. Only ordinary source-alpha blending
        // describes the pane coverage intended for this mask.
        if (blendDesc.RenderTarget[0].SrcBlend != D3D11_BLEND_SRC_ALPHA ||
            blendDesc.RenderTarget[0].DestBlend != D3D11_BLEND_INV_SRC_ALPHA)
        {
            ++otherBlend_;
            Drop(blend);
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV);
            return;
        }

        ID3D11DepthStencilState* originalDepth = nullptr;
        UINT stencilRef = 0;
        context->OMGetDepthStencilState(&originalDepth, &stencilRef);
        D3D11_DEPTH_STENCIL_DESC depthDesc{};
        if (originalDepth) originalDepth->GetDesc(&depthDesc);
        else
        {
            // A null D3D11 depth state enables depth testing and writes.
            depthDesc.DepthEnable = TRUE;
            depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        }
        if (!oldDSV)
        {
            ++noDepthView_;
            Drop(originalDepth); Drop(blend);
            for (auto& rtv : oldRTVs) Drop(rtv);
            return;
        }
        if (!depthDesc.DepthEnable)
        {
            ++noDepthTest_;
            Drop(originalDepth); Drop(blend);
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV);
            return;
        }
        if (depthDesc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO)
            ++depthWrites_;
        // Diagnostic views isolate the two depth classes while retaining the
        // original pixel shader and its alpha test. No normal frame changes.
        if ((g_sssConfig.debugView == 5 &&
             depthDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) ||
            (g_sssConfig.debugView == 6 &&
             depthDesc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO))
        {
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV); Drop(originalDepth); Drop(blend);
            return;
        }
        // Do not replay a draw that writes stream output or relies on a
        // geometry shader; the diagnostic mask must not mutate game buffers.
        ID3D11GeometryShader* originalGS = nullptr;
        ID3D11ClassInstance* gsInstances[256]{};
        UINT gsCount = 256;
        context->GSGetShader(&originalGS, gsInstances, &gsCount);
        ID3D11Buffer* soTargets[4]{};
        context->SOGetTargets(4, soTargets);
        bool streamConflict = originalGS != nullptr;
        for (auto* target : soTargets) streamConflict |= target != nullptr;
        Drop(originalGS);
        for (UINT i=0; i<gsCount; ++i) Drop(gsInstances[i]);
        for (auto& target : soTargets) Drop(target);
        // An unchanged pixel shader can write OM UAVs. Do not execute it a
        // second time if any such UAV is actually bound. The tracked candidate
        // flag alone is stale across Present and is deliberately not used.
        ID3D11UnorderedAccessView* omUAVs[8]{};
        context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr,
            nullptr, 0, 8, omUAVs);
        for (auto& uav : omUAVs)
        {
            streamConflict |= uav != nullptr;
            Drop(uav);
        }
        if (streamConflict)
        {
            ++unsafeReplay_;
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV); Drop(originalDepth); Drop(blend);
            return;
        }
        if (!Ensure(context, worldColor))
        {
            ++setupFailed_;
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV); Drop(originalDepth); Drop(blend);
            return;
        }
        if (frame_ != frame)
        {
            frame_ = frame;
            draws_ = 0;
            const FLOAT clear[4]{};
            context->ClearRenderTargetView(rtv_, clear);
        }

        ID3D11PixelShader* oldPS = nullptr;
        ID3D11ClassInstance* instances[256]{};
        UINT instanceCount = 256;
        context->PSGetShader(&oldPS, instances, &instanceCount);
        if (!oldPS)
        {
            ++noPixelShader_;
            for (UINT i=0; i<instanceCount; ++i) Drop(instances[i]);
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV); Drop(originalDepth); Drop(blend);
            return;
        }
        // Keep the game's pixel shader: its alpha tests and texture samples
        // decide which fragments are actually visible. Writing solid white
        // here filled the entire polygons of grates, decals and foliage.
        // Keep OM UAV bindings intact across both target changes.
        g_originalOMSetRenderTargetsAndUAVs(context, 1, &rtv_, oldDSV,
            0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        context->OMSetBlendState(alphaMaskBlend_, nullptr, 0xffffffffu);
        context->OMSetDepthStencilState(readDepth_, 0);
        draw();
        context->OMSetDepthStencilState(originalDepth, stencilRef);
        context->OMSetBlendState(blend, factors, sampleMask);
        UINT rtvCount = 0;
        for (UINT i = 0; i < 8; ++i)
            if (oldRTVs[i]) rtvCount = i + 1;
        g_originalOMSetRenderTargetsAndUAVs(context, rtvCount, oldRTVs,
            oldDSV, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS,
            nullptr, nullptr);
        ++draws_;
        for (UINT i=0; i<instanceCount; ++i) Drop(instances[i]);
        Drop(oldPS);
        for (auto& rtv : oldRTVs) Drop(rtv);
        Drop(oldDSV); Drop(originalDepth); Drop(blend);
    }

private:
    template<class T> static void Drop(T*& p)
    { if (p) { p->Release(); p = nullptr; } }
    void Reset()
    {
        Drop(srv_); Drop(rtv_); Drop(texture_);
        Drop(alphaMaskBlend_); Drop(readDepth_); Drop(device_);
        width_ = height_ = 0;
        frame_ = UINT64_MAX;
        draws_ = 0;
    }
    bool Ensure(ID3D11DeviceContext* context, ID3D11Texture2D* worldColor)
    {
        ID3D11Device* current = nullptr;
        context->GetDevice(&current);
        if (!current) return false;
        if (device_ && device_ != current) Reset();
        if (!device_) { device_ = current; current = nullptr; }
        Drop(current);
        if (!alphaMaskBlend_)
        {
            D3D11_BLEND_DESC mask{};
            auto& rt = mask.RenderTarget[0];
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D11_BLEND_ZERO;
            rt.DestBlend = D3D11_BLEND_ONE;
            rt.BlendOp = D3D11_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D11_BLEND_ONE;
            rt.DestBlendAlpha = D3D11_BLEND_ONE;
            rt.BlendOpAlpha = D3D11_BLEND_OP_MAX;
            rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
            if (FAILED(device_->CreateBlendState(&mask,
                &alphaMaskBlend_))) return false;
        }
        if (!readDepth_)
        {
            D3D11_DEPTH_STENCIL_DESC depth{};
            depth.DepthEnable = TRUE;
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
            if (FAILED(device_->CreateDepthStencilState(&depth,
                &readDepth_))) return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        worldColor->GetDesc(&desc);
        if (texture_ && width_ == desc.Width && height_ == desc.Height)
            return true;
        Drop(srv_); Drop(rtv_); Drop(texture_);
        frame_ = UINT64_MAX;
        draws_ = 0;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET |
            D3D11_BIND_SHADER_RESOURCE;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        if (desc.SampleDesc.Count != 1 ||
            FAILED(device_->CreateTexture2D(&desc, nullptr, &texture_)) ||
            FAILED(device_->CreateRenderTargetView(texture_, nullptr, &rtv_)) ||
            FAILED(device_->CreateShaderResourceView(texture_, nullptr, &srv_)))
        { Drop(srv_); Drop(rtv_); Drop(texture_); return false; }
        width_ = desc.Width;
        height_ = desc.Height;
        return true;
    }
    ID3D11Device* device_ = nullptr;
    ID3D11Texture2D* texture_ = nullptr;
    ID3D11RenderTargetView* rtv_ = nullptr;
    ID3D11ShaderResourceView* srv_ = nullptr;
    ID3D11BlendState* alphaMaskBlend_ = nullptr;
    ID3D11DepthStencilState* readDepth_ = nullptr;
    UINT width_ = 0, height_ = 0, draws_ = 0;
    uint64_t frame_ = UINT64_MAX;
    uint64_t statsFrame_ = UINT64_MAX;
    UINT candidates_ = 0, offTarget_ = 0, nonBlended_ = 0;
    UINT otherBlend_ = 0;
    UINT noDepthView_ = 0, noDepthTest_ = 0, depthWrites_ = 0;
    UINT unsafeReplay_ = 0;
    UINT noPixelShader_ = 0, setupFailed_ = 0;
    struct BlendPair
    {
        D3D11_BLEND src = D3D11_BLEND_ZERO;
        D3D11_BLEND dst = D3D11_BLEND_ZERO;
        UINT count = 0;
    };
    BlendPair blendPairs_[8]{};
    UINT blendPairCount_ = 0;
};
static SSSTransparentCoverage g_sssTransparentCoverage{};

static const char* kSSSRaymarchShader = R"HLSL(
// Bend Studio screen-space shadows, Apache-2.0.
// DX11/FXC adaptation for SS2GraphicsHook. Wave intrinsics are not used.
Texture2D<float> DepthTexture : register(t0);
RWTexture2D<float> OutputTexture : register(u0);
SamplerState PointBorderSampler : register(s0);

cbuffer SSSConstants : register(b0)
{
    float4 LightCoordinate;
    int2 WaveOffset;
    float FarDepthValue;
    float NearDepthValue;

    float2 InvDepthTextureSize;
    float SurfaceThickness;
    float BilinearThreshold;

    float ShadowContrast;
    uint IgnoreEdgePixels;
    uint UsePrecisionOffset;
    uint BilinearSamplingOffsetMode;

    uint UseEarlyOut;
    uint DebugOutputEdgeMask;
    uint DebugOutputThreadIndex;
    uint DebugOutputWaveIndex;
};

#define READ_COUNT (SAMPLE_COUNT / WAVE_SIZE + 2)
groupshared float DepthData[READ_COUNT * WAVE_SIZE];

void ComputeWavefrontExtents(
    int3 groupID,
    uint groupThreadID,
    out float2 outDeltaXY,
    out float2 outPixelXY,
    out float outPixelDistance,
    out bool outMajorAxisX)
{
    int2 xy = groupID.yz * WAVE_SIZE + WaveOffset.xy;

    float2 lightXY = floor(LightCoordinate.xy) + 0.5;
    float2 lightFraction = LightCoordinate.xy - lightXY;
    bool reverseDirection = LightCoordinate.w > 0.0f;

    int2 signXY = sign(xy);
    bool horizontal = abs(xy.x + signXY.y) < abs(xy.y - signXY.x);

    int2 axis;
    axis.x = horizontal ? (+signXY.y) : 0;
    axis.y = horizontal ? 0 : (-signXY.x);

    xy = axis * (int)groupID.x + xy;
    float2 xyf = (float2)xy;

    bool xAxisMajor = abs(xyf.x) > abs(xyf.y);
    float majorAxis = xAxisMajor ? xyf.x : xyf.y;
    float majorAxisStart = abs(majorAxis);
    float majorAxisEnd = abs(majorAxis) - (float)WAVE_SIZE;

    float lightFrac = xAxisMajor ? lightFraction.x : lightFraction.y;
    lightFrac = majorAxis > 0 ? -lightFrac : lightFrac;

    float2 startXY = xyf + lightXY;
    float denominator = majorAxisStart + lightFrac;
    float ratio = abs(denominator) > 1.0e-6f
        ? (majorAxisEnd + lightFrac) / denominator
        : 0.0f;
    float2 endXY = lerp(LightCoordinate.xy, startXY, ratio);
    float2 xyDelta = startXY - endXY;

    float threadStep =
        (float)(groupThreadID ^ (uint)(reverseDirection ? 0 : (WAVE_SIZE - 1)));

    float2 pixelXY = lerp(startXY, endXY, threadStep / (float)WAVE_SIZE);
    float pixelDistance = majorAxisStart - threadStep + lightFrac;

    outPixelXY = pixelXY;
    outPixelDistance = pixelDistance;
    outDeltaXY = xyDelta;
    outMajorAxisX = xAxisMajor;
}

bool EarlyOutPixel(float depth)
{
    return depth >= 0.999999f || depth <= 0.000001f;
}

[numthreads(WAVE_SIZE, 1, 1)]
void main(uint3 groupID3 : SV_GroupID, uint3 groupThreadID3 : SV_GroupThreadID)
{
    int3 groupID = (int3)groupID3;
    uint groupThreadID = groupThreadID3.x;

    float2 xyDelta;
    float2 pixelXY;
    float pixelDistance;
    bool xAxisMajor;

    ComputeWavefrontExtents(
        groupID,
        groupThreadID,
        xyDelta,
        pixelXY,
        pixelDistance,
        xAxisMajor);

    float samplingDepth[READ_COUNT];
    float shadowingDepth[READ_COUNT];
    float depthThicknessScale[READ_COUNT];
    float sampleDistance[READ_COUNT];

    const float direction = -LightCoordinate.w;
    const float zSign = NearDepthValue > FarDepthValue ? -1.0f : 1.0f;

    bool isEdge = false;
    bool skipPixel = false;
    float2 writeXY = floor(pixelXY);

    [unroll]
    for (int i = 0; i < READ_COUNT; ++i)
    {
        float2 readXY = floor(pixelXY);
        float minorAxis = xAxisMajor ? pixelXY.y : pixelXY.x;
        const float edgeSkip = 1.0e20f;

        float bilinear = frac(minorAxis) - 0.5f;
        readXY += 0.5f;

        float bias = bilinear > 0.0f ? 1.0f : -1.0f;
        float2 offsetXY = float2(
            xAxisMajor ? 0.0f : bias,
            xAxisMajor ? bias : 0.0f);

        float2 depths;
        depths.x = DepthTexture.SampleLevel(
            PointBorderSampler,
            readXY * InvDepthTextureSize,
            0.0f);
        depths.y = DepthTexture.SampleLevel(
            PointBorderSampler,
            (readXY + offsetXY) * InvDepthTextureSize,
            0.0f);

        depthThicknessScale[i] =
            max(abs(FarDepthValue - depths.x), 1.0e-5f);

        bool usePointFilter =
            abs(depths.x - depths.y) >
            depthThicknessScale[i] * BilinearThreshold;

        if (i == 0)
        {
            isEdge = usePointFilter;
            if (UseEarlyOut != 0)
                skipPixel = EarlyOutPixel(depths.x);
        }

        if (BilinearSamplingOffsetMode != 0)
        {
            bilinear = usePointFilter ? 0.0f : bilinear;
            samplingDepth[i] = lerp(depths.x, depths.y, abs(bilinear));
            shadowingDepth[i] =
                (IgnoreEdgePixels != 0 && usePointFilter)
                ? edgeSkip
                : samplingDepth[i];
        }
        else
        {
            samplingDepth[i] = depths.x;
            float edgeDepth =
                IgnoreEdgePixels != 0 ? edgeSkip : depths.x;
            float shadowDepth =
                depths.x + abs(depths.x - depths.y) * zSign;
            shadowingDepth[i] =
                usePointFilter ? edgeDepth : shadowDepth;
        }

        sampleDistance[i] =
            pixelDistance + (WAVE_SIZE * i) * direction;
        pixelXY += xyDelta * direction;
    }

    [unroll]
    for (int i = 0; i < READ_COUNT; ++i)
    {
        float denominator = sampleDistance[i];
        float storedDepth =
            abs(denominator) > 1.0e-6f
            ? (shadowingDepth[i] - LightCoordinate.z) / denominator
            : 1.0e10f;

        if (i != 0)
            storedDepth = sampleDistance[i] > 0.0f ? storedDepth : 1.0e10f;

        DepthData[i * WAVE_SIZE + groupThreadID] = storedDepth;
    }

    GroupMemoryBarrierWithGroupSync();

    // DX11 adaptation: all threads reach the group barrier before any
    // per-thread early out. Bend's wave-wide optimization requires SM6.
    if (skipPixel)
        return;

    int2 outputSize = int2(
        max(1.0f, round(1.0f / InvDepthTextureSize.x)),
        max(1.0f, round(1.0f / InvDepthTextureSize.y)));
    int2 writePixel = (int2)writeXY;
    if (writePixel.x < 0 || writePixel.y < 0 ||
        writePixel.x >= outputSize.x || writePixel.y >= outputSize.y)
    {
        return;
    }

    float startDepth = samplingDepth[0];

    if (UsePrecisionOffset != 0)
        startDepth = lerp(startDepth, FarDepthValue, -1.0f / 65535.0f);

    if (abs(sampleDistance[0]) < 1.0e-6f)
        return;

    startDepth =
        (startDepth - LightCoordinate.z) /
        sampleDistance[0];

    int sampleIndex = groupThreadID + 1;
    float4 shadowValue = 1.0f;
    float hardShadow = 1.0f;

    float thickness = max(SurfaceThickness, 1.0e-5f);
    float depthScale =
        min(sampleDistance[0] + direction, 1.0f / thickness) *
        sampleDistance[0] /
        depthThicknessScale[0];

    startDepth = startDepth * depthScale - zSign;

    [unroll]
    for (int i = 0; i < HARD_SHADOW_SAMPLES; ++i)
    {
        float depthDelta =
            abs(startDepth - DepthData[sampleIndex + i] * depthScale);
        hardShadow = min(hardShadow, depthDelta);
    }

    [unroll]
    for (int i = HARD_SHADOW_SAMPLES;
         i < SAMPLE_COUNT - FADE_OUT_SAMPLES;
         ++i)
    {
        float depthDelta =
            abs(startDepth - DepthData[sampleIndex + i] * depthScale);
        shadowValue[i & 3] = min(shadowValue[i & 3], depthDelta);
    }

    [unroll]
    for (int i = SAMPLE_COUNT - FADE_OUT_SAMPLES;
         i < SAMPLE_COUNT;
         ++i)
    {
        float depthDelta =
            abs(startDepth - DepthData[sampleIndex + i] * depthScale);
        float fadeOut =
            (float)(i + 1 - (SAMPLE_COUNT - FADE_OUT_SAMPLES)) /
            (float)(FADE_OUT_SAMPLES + 1) * 0.75f;
        shadowValue[i & 3] =
            min(shadowValue[i & 3], depthDelta + fadeOut);
    }

    shadowValue =
        saturate(shadowValue * ShadowContrast + (1.0f - ShadowContrast));
    hardShadow =
        saturate(hardShadow * ShadowContrast + (1.0f - ShadowContrast));

    float result = dot(shadowValue, 0.25f);
    result = min(hardShadow, result);

    if (DebugOutputEdgeMask != 0)
        result = isEdge ? 1.0f : 0.0f;
    if (DebugOutputThreadIndex != 0)
        result = groupThreadID / (float)WAVE_SIZE;
    if (DebugOutputWaveIndex != 0)
        result = frac(groupID.x / (float)WAVE_SIZE);

    OutputTexture[writePixel] = result;
}
)HLSL";

// Pick one broad bright fixture once per frame. Screen graphics may be
// emitters, but cannot cast: the ray shader tests geometry from depth only.
static const char* kSSSAutoLightShader = R"HLSL(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
StructuredBuffer<float4> PreviousLights : register(t2);
Texture2D<float2> CameraMotion : register(t3);
Texture2D<float> ViewmodelDepth : register(t4);
RWStructuredBuffer<float4> LightOutput : register(u0);
cbuffer AutoConstants : register(b0)
{
    float2 Size;
    float Threshold;
    float Radius;
    float Stability;
    uint HasHistory;
    float2 JitterDelta;
    uint MaskViewmodel;
    float3 Padding;
};
float4 Stabilize(float4 candidate)
{
    if (candidate.w <= 0.0) return candidate;
    if (HasHistory == 0)
    {
        candidate.w *= 0.30;
        return candidate;
    }
    int2 p = clamp(int2(candidate.xy), int2(0, 0), int2(Size) - 1);
    float2 motion = CameraMotion.Load(int3(p, 0));
    float2 previousPixel = candidate.xy + motion + JitterDelta;
    float bestDistance = max(32.0, Size.x * 0.12);
    float4 matched = 0.0;
    [unroll] for (int i = 0; i < 1; ++i)
    {
        float4 old = PreviousLights[i];
        float separation = length(previousPixel - old.xy);
        if (old.w > 0.0 && separation < bestDistance &&
            abs(old.z - candidate.z) < 0.15)
        {
            bestDistance = separation;
            matched = old;
        }
    }
    if (matched.w > 0.0)
    {
        candidate.xy = lerp(candidate.xy,
            matched.xy - motion - JitterDelta, Stability);
        candidate.w = lerp(candidate.w, matched.w, 0.75);
    }
    else candidate.w *= 0.30;
    return candidate;
}
[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    LightOutput[0] = float4(0, 0, 1, 0);
    LightOutput[1] = float4(0, 0, 1, 0);
    float bestScore = 0.0, trackedScore = 0.0;
    float4 bestLight = 0.0, trackedLight = 0.0;
    [loop] for (int y = 0; y < 14; ++y)
    {
        [loop] for (int x = 0; x < 24; ++x)
        {
            float score = 0.0;
            float2 center = 0.0;
            float depth = 0.0;
            uint coverage = 0;
            [unroll] for (int j = 0; j < 3; ++j)
            {
                [unroll] for (int i = 0; i < 3; ++i)
                {
                    float2 uv = (float2(x, y) +
                        (float2(i, j) + 0.5) / 3.0) / float2(24, 14);
                    int2 pixel = min(int2(uv * Size), int2(Size) - 1);
                    if (MaskViewmodel != 0 &&
                        ViewmodelDepth.Load(int3(pixel, 0)) < 0.999999)
                        continue;
                    float z = SceneDepth.Load(int3(pixel, 0));
                    if (z <= 0.000001 || z >= 0.999999) continue;
                    float3 rgb = max(SceneColor.Load(int3(pixel, 0)).rgb, 0.0);
                    float luminance = dot(rgb, float3(0.2126, 0.7152, 0.0722));
                    float energy = max(0.0, luminance - Threshold);
                    if (energy <= 0.0) continue;
                    energy *= energy;
                    score += energy;
                    center += (float2(pixel) + 0.5) * energy;
                    depth += z * energy;
                    ++coverage;
                }
            }
            if (score < 0.01) continue;
            float4 candidate = float4(center / score, depth / score, Radius);
            // A broad fixture wins over isolated text or a single glint.
            score *= coverage >= 2 ? 1.0 : 0.2;
            score *= 1.0 + 0.25 * (1.0 - (float)y / 14.0);
            // Retain a visible fixture through small exposure/camera changes.
            // Compare in the previous raster, accounting for viewport jitter.
            if (HasHistory != 0 && PreviousLights[0].w > 0.0)
            {
                int2 q = clamp(int2(candidate.xy), int2(0, 0), int2(Size) - 1);
                float2 previous = candidate.xy +
                    CameraMotion.Load(int3(q, 0)) + JitterDelta;
                if (length(previous - PreviousLights[0].xy) <
                        max(24.0, Size.x * 0.05) &&
                    abs(candidate.z - PreviousLights[0].z) < 0.05)
                {
                    if (score > trackedScore)
                    {
                        trackedScore = score;
                        trackedLight = candidate;
                    }
                }
            }
            if (score > bestScore)
            {
                bestScore = score;
                bestLight = candidate;
            }
        }
    }
    // As long as the tracked fixture is still visible, a brighter monitor,
    // muzzle flash, or exposure change cannot steal the shadow direction.
    if (trackedScore > 0.01) bestLight = trackedLight;
    if (bestScore > 0.01) LightOutput[0] = Stabilize(bestLight);
}
)HLSL";

// Depth-only contact occlusion. Hardware depth is affine across a projected
// planar surface, so predict each neighboring sample's depth from the local
// plane and count only geometry protruding toward the camera. The colors and
// glyphs on a flat monitor therefore cannot become shadow casters.
static const char* kSSSLocalShader = R"HLSL(
Texture2D<float> DepthTexture : register(t0);
StructuredBuffer<float4> AutoLights : register(t1);
RWTexture2D<float> OutputTexture : register(u0);

cbuffer LocalConstants : register(b0)
{
    float2 Size;
    float TraceRadius;
    float DepthBias;
    float4 ProjectionZ;
    float Thickness;
    uint Samples;
    float PointBias;
    float PointThickness;
    float PointStrength;
    uint PointSamples;
    uint PointCount;
    uint AutoCount;
    float4 PointLights[4];
};

float ViewDistance(float z)
{
    float denominator = z * ProjectionZ.y - ProjectionZ.x;
    if (abs(denominator) < 1.0e-6) return 1.0e6;
    return abs((ProjectionZ.z - z * ProjectionZ.w) / denominator);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    int2 bounds = int2(Size);
    if (any(p >= bounds)) return;
    OutputTexture[p] = 1.0;

    float z = DepthTexture.Load(int3(p, 0));
    if (z <= 0.000001 || z >= 0.999999) return;
    float distance = ViewDistance(z);
    if (distance >= 1.0e5) return;

    int2 left = max(p - int2(1, 0), int2(0, 0));
    int2 right = min(p + int2(1, 0), bounds - 1);
    int2 above = max(p - int2(0, 1), int2(0, 0));
    int2 below = min(p + int2(0, 1), bounds - 1);
    float zl = DepthTexture.Load(int3(left, 0));
    float zr = DepthTexture.Load(int3(right, 0));
    float za = DepthTexture.Load(int3(above, 0));
    float zb = DepthTexture.Load(int3(below, 0));
    // Pick the less discontinuous derivative at silhouettes. On a flat
    // floor, this extrapolates through the character's nearby pixels.
    float dx = abs(zr - z) < abs(z - zl) ? zr - z : z - zl;
    float dy = abs(zb - z) < abs(z - za) ? zb - z : z - za;

    static const float2 directions[8] = {
        float2(1, 0), float2(0.707107, 0.707107),
        float2(0, 1), float2(-0.707107, 0.707107),
        float2(-1, 0), float2(-0.707107, -0.707107),
        float2(0, -1), float2(0.707107, -0.707107)
    };
    float directionalHits[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    uint rings = max(1u, (Samples + 7u) / 8u);
    [loop] for (uint i = 0; i < Samples; ++i)
    {
        uint directionIndex = i % 8u;
        float t = (float)(i / 8u + 1u) / (float)rings;
        int2 offset = int2(round(directions[directionIndex] * TraceRadius * t));
        int2 q = p + offset;
        if (any(q < 0) || any(q >= bounds)) continue;
        float qz = DepthTexture.Load(int3(q, 0));
        if (qz <= 0.000001 || qz >= 0.999999) continue;
        float planeZ = saturate(z + dx * offset.x + dy * offset.y);
        float gap = ViewDistance(planeZ) - ViewDistance(qz);

        // V48 contact restore:
        // Keep the V35 local-plane rejection, but do not require the blocker
        // to live inside a razor-thin gap band. Small feet/props often land
        // just outside Thickness after DLSS render-resolution changes.
        float maxGap = max(Thickness * 1.50, DepthBias + 0.05);
        if (gap > 0.0 && gap < maxGap)
        {
            float edgeWidth = max(0.015, Thickness * 0.20);
            float enter = smoothstep(DepthBias, DepthBias + edgeWidth, gap);
            float leave = 1.0 - smoothstep(Thickness, maxGap, gap);
            float hit = enter * leave;

            // Preserve nearby rings more strongly. A contact shadow is often
            // represented by only one or two valid directions at a silhouette.
            directionalHits[directionIndex] = max(
                directionalHits[directionIndex],
                hit * (1.0 - 0.55 * t));
        }
    }

    float directionalSum = 0.0;
    float peakHit = 0.0;
    [unroll] for (uint d = 0; d < 8; ++d)
    {
        directionalSum += directionalHits[d];
        peakHit = max(peakHit, directionalHits[d]);
    }

    // The previous /8 * 2.5 normalization made a valid one-direction
    // contact nearly white. Give the strongest nearby blocker meaningful
    // weight, while the average still thickens multi-direction contacts.
    float occlusion = saturate(
        peakHit * 0.85 +
        (directionalSum / 8.0) * 1.35);

    // A smooth curved wall can diverge from a locally fitted depth plane.
    // Retain the later curved-wall protection, but cap it at 35% reduction.
    // The old 80% suppression could erase real small-object contacts.
    if (zl > 0.000001 && zl < 0.999999 &&
        zr > 0.000001 && zr < 0.999999 &&
        za > 0.000001 && za < 0.999999 &&
        zb > 0.000001 && zb < 0.999999)
    {
        float dl = ViewDistance(zl), dr = ViewDistance(zr);
        float da = ViewDistance(za), db = ViewDistance(zb);
        float nearestStep = max(max(abs(dl - distance), abs(dr - distance)),
            max(abs(da - distance), abs(db - distance)));
        float continuity = 1.0 - smoothstep(
            0.04 + distance * 0.002, 0.18 + distance * 0.008,
            nearestStep);
        float curvature = abs(dl + dr - 2.0 * distance) +
            abs(da + db - 2.0 * distance);
        float curvedSurface = continuity *
            saturate(curvature * (6.0 + distance * 0.1));
        occlusion *= 1.0 - 0.35 * curvedSurface;
    }

    float visibility = 1.0 - occlusion;

    // Select one nearby configured emitter. The projected segment from the
    // receiver to that light is the actual cast-shadow direction; color
    // patterns on monitors do not influence it.
    float4 chosenLight = 0.0;
    float bestFalloff = 0.0;
    [loop] for (int light = 0; light < 6; ++light)
    {
        if (light >= (int)(PointCount + AutoCount)) break;
        float4 source = 0.0;
        if (light < (int)PointCount)
            source = PointLights[light];
        else
            source = AutoLights[light - (int)PointCount];
        if (source.w <= 0.0) continue;
        float falloff = saturate(1.0 - length(source.xy - float2(p)) /
            max(source.w, 1.0));
        if (falloff > bestFalloff)
        {
            bestFalloff = falloff;
            chosenLight = source;
        }
    }
    if (bestFalloff > 0.08)
    {
        float4 light = chosenLight;
        float2 ray = light.xy - float2(p);
        float rayLength = length(ray);
        float blocked = 0.0;
        if (rayLength > 4.0)
        {
            // Keep roughly six pixels between taps on long rays. A fixed
            // sixteen-tap ray skipped whole leaves and character limbs.
            uint steps = min(64u, max(PointSamples,
                (uint)ceil(rayLength / 6.0)));
            [loop] for (uint step = 1; step <= steps; ++step)
            {
                float t = (float)step / (float)(steps + 1u);
                // The emitting fixture's own housing is not a caster.
                if (t > 0.88) break;
                int2 q = p + int2(round(ray * t));
                if (any(q < 0) || any(q >= bounds)) break;
                float qz = DepthTexture.Load(int3(q, 0));
                if (qz <= 0.000001 || qz >= 0.999999) continue;
                // Hardware depth is affine along a projected 3D line.
                float expected = lerp(z, light.z, t);
                float gap = ViewDistance(expected) - ViewDistance(qz);
                if (gap > PointBias && gap < PointThickness)
                    blocked = max(blocked, saturate((t - 0.02) * 16.0));
            }
        }
        visibility *= 1.0 - blocked * PointStrength * bestFalloff;
    }
    OutputTexture[p] = saturate(visibility);
}
)HLSL";

// Edge-aware spatial smoothing followed by motion-reprojected, clamped
// history. Reject a history pixel on depth changes to avoid character trails.
static const char* kSSSTemporalShader = R"HLSL(
Texture2D<float> RawMask : register(t0);
Texture2D<float> PreviousMask : register(t1);
Texture2D<float> CurrentDepth : register(t2);
Texture2D<float> PreviousDepth : register(t3);
Texture2D<float2> CameraMotion : register(t4);
StructuredBuffer<float4> CurrentLights : register(t5);
StructuredBuffer<float4> PreviousLights : register(t6);
RWTexture2D<float> ResolvedMask : register(u0);
SamplerState LinearClamp : register(s0);
cbuffer TemporalConstants : register(b0)
{
    float2 Size;
    float2 JitterDelta;
    float4 ProjectionZ;
    float HistoryWeight;
    float DepthThreshold;
    uint HasHistory;
    uint AutoEnabled;
};
float DistanceFromDepth(float z)
{
    float denominator = z * ProjectionZ.y - ProjectionZ.x;
    if (abs(denominator) < 1.0e-6) return 1.0e6;
    return abs((ProjectionZ.z - z * ProjectionZ.w) / denominator);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    int2 bounds = int2(Size);
    if (any(p >= bounds)) return;
    float z = CurrentDepth.Load(int3(p, 0));
    float raw = RawMask.Load(int3(p, 0));
    if (z <= 0.000001 || z >= 0.999999)
    {
        ResolvedMask[p] = raw;
        return;
    }
    float distance = DistanceFromDepth(z);
    float sum = 0.0, total = 0.0;
    float low = 1.0, high = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
    {
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            int2 q = clamp(p + int2(x, y), int2(0, 0), bounds - 1);
            float qz = CurrentDepth.Load(int3(q, 0));
            if (qz <= 0.000001 || qz >= 0.999999) continue;
            if (abs(DistanceFromDepth(qz) - distance) >
                DepthThreshold + distance * 0.02) continue;
            float value = RawMask.Load(int3(q, 0));
            float weight = (x == 0 && y == 0) ? 2.0 : 1.0;
            sum += value * weight;
            total += weight;
            low = min(low, value);
            high = max(high, value);
        }
    }
    float resolved = sum / max(total, 1.0);
    bool historySafe = HasHistory != 0;
    if (historySafe && AutoEnabled != 0)
    {
        float4 currentLight = CurrentLights[0];
        float4 oldLight = PreviousLights[0];
        if (currentLight.w <= 0.0 || oldLight.w <= 0.0)
            historySafe = currentLight.w <= 0.0 && oldLight.w <= 0.0;
        else
        {
            int2 lightPixel = clamp(int2(currentLight.xy), int2(0, 0), bounds - 1);
            float2 prior = currentLight.xy +
                CameraMotion.Load(int3(lightPixel, 0)) + JitterDelta;
            historySafe = length(prior - oldLight.xy) <
                max(40.0, Size.x * 0.04) &&
                abs(currentLight.z - oldLight.z) < 0.08;
        }
    }
    if (historySafe)
    {
        float2 previousPixel = float2(p) + CameraMotion.Load(int3(p, 0)) + JitterDelta;
        if (all(previousPixel >= 0.0) && all(previousPixel < Size - 1.0))
        {
            int2 prevNearest = int2(round(previousPixel));
            float prevZ = PreviousDepth.Load(int3(prevNearest, 0));
            if (prevZ > 0.000001 && prevZ < 0.999999 &&
                abs(DistanceFromDepth(prevZ) - distance) <
                    DepthThreshold + distance * 0.05)
            {
                float2 uv = (previousPixel + 0.5) / Size;
                float oldValue = PreviousMask.SampleLevel(LinearClamp, uv, 0);
                oldValue = clamp(oldValue, low - 0.04, high + 0.04);
                resolved = lerp(resolved, oldValue, saturate(HistoryWeight));
            }
        }
    }
    ResolvedMask[p] = saturate(resolved);
}
)HLSL";

static const char* kSSSCompositeVS = R"HLSL(
struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut main(uint vertexID : SV_VertexID)
{
    VSOut o;
    float2 p;
    p.x = (vertexID == 2) ? 3.0f : -1.0f;
    p.y = (vertexID == 1) ? 3.0f : -1.0f;
    o.position = float4(p, 0.0f, 1.0f);
    o.uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
    return o;
}
)HLSL";

static const char* kSSSCompositePS = R"HLSL(
Texture2D<float4> ColorTexture : register(t0);
Texture2D<float> ShadowTexture : register(t1);
Texture2D<float> ViewmodelDepth : register(t2);
Texture2D<float4> TransparentCoverage : register(t3);

cbuffer CompositeConstants : register(b0)
{
    float Strength;
    float AmbientFloor;
    float DebugView;
    float MaskViewmodel;

    float ProtectEmissives;
    float EmissiveThreshold;
    float EmissiveSoftness;
    float ProtectTransparentWorld;
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    int2 pixel = int2(position.xy);
    float4 color = ColorTexture.Load(int3(pixel, 0));
    float rawGlass = (ProtectTransparentWorld > 0.5 || DebugView > 2.5) ?
        TransparentCoverage.Load(int3(pixel, 0)).a : 0.0;
    float glass = rawGlass;
    // Some depth-writing blended materials output alpha=1. They are not
    // translucent panes and must not disable contact over the whole scene.
    glass *= saturate((1.0f - glass) * 8.0f);
    if (MaskViewmodel > 0.5 &&
        ViewmodelDepth.Load(int3(pixel, 0)) < 0.999999)
        return color;
    float shadow = saturate(ShadowTexture.Load(int3(pixel, 0)));

    if (DebugView > 3.5f)
        return float4(rawGlass, rawGlass, rawGlass, 1.0f);
    if (DebugView > 2.5f)
    {
        float coverage = saturate(glass * 2.0f);
        return float4(coverage, coverage, coverage, 1.0f);
    }
    if (DebugView > 0.5f)
    {
        // Contact textures store VISIBILITY: 1 = lit, 0 = occluded.
        // Display occlusion instead so debug is intuitive:
        // black = no contact, white = strong contact shadow.
        float occlusion = 1.0f - shadow;
        return float4(occlusion, occlusion, occlusion, 1.0f);
    }

    float contact = max(shadow, saturate(AmbientFloor));
    float attenuation = lerp(1.0f, contact, saturate(Strength));
    // The opaque depth belongs to the scene behind a blended pane. Avoid
    // applying that room's contact value over the foreground glass color.
    attenuation = lerp(attenuation, 1.0f, saturate(glass));

    // Emissive-safe contact/AO composite.  Use peak channel so highly
    // saturated emitters are protected too.  Only the emissive pixels are
    // protected; the fixture housing and surrounding wall still receive AO.
    if (ProtectEmissives > 0.5)
    {
        float peak = max(color.r, max(color.g, color.b));
        float emissiveMask = smoothstep(
            EmissiveThreshold,
            min(1.0f, EmissiveThreshold + EmissiveSoftness),
            peak);

        attenuation = lerp(attenuation, 1.0f, emissiveMask);
    }

    return float4(color.rgb * attenuation, color.a);
}
)HLSL";

static bool SSSEnsureAutoLights(ID3D11Device* device)
{
    if (!g_sssConfig.localLighting || !g_sssConfig.pointShadows ||
        !g_sssConfig.autoPointShadows)
        return true;

    ID3DBlob* blob = nullptr;
    if (!SSSCompileShader(device, kSSSAutoLightShader, "SSSAutoLights",
            "main", "cs_5_0", nullptr, &blob))
        return false;
    HRESULT hr = device->CreateComputeShader(blob->GetBufferPointer(),
        blob->GetBufferSize(), nullptr, &g_sssAutoCS);
    blob->Release();
    if (FAILED(hr) || !g_sssAutoCS) return false;

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(SSSAutoConstants);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device->CreateBuffer(&cb, nullptr, &g_sssAutoCB);
    if (FAILED(hr) || !g_sssAutoCB) return false;

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(float) * 4 * 2;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    desc.StructureByteStride = sizeof(float) * 4;
    hr = device->CreateBuffer(&desc, nullptr, &g_sssAutoLights);
    if (FAILED(hr) || !g_sssAutoLights) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = 2;
    hr = device->CreateShaderResourceView(g_sssAutoLights, &srv, &g_sssAutoSRV);
    if (FAILED(hr) || !g_sssAutoSRV) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = 0;
    uav.Buffer.NumElements = 2;
    hr = device->CreateUnorderedAccessView(g_sssAutoLights, &uav, &g_sssAutoUAV);
    if (FAILED(hr) || !g_sssAutoUAV) return false;

    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    hr = device->CreateBuffer(&desc, nullptr, &g_sssAutoHistory);
    if (FAILED(hr) || !g_sssAutoHistory) return false;
    hr = device->CreateShaderResourceView(g_sssAutoHistory, &srv,
        &g_sssAutoHistorySRV);
    if (FAILED(hr) || !g_sssAutoHistorySRV) return false;
    g_sssAutoHistoryValid = false;
    g_sssAutoHistoryFrame = UINT64_MAX;

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.StructureByteStride = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = device->CreateBuffer(&desc, nullptr, &g_sssAutoStaging);
    if (FAILED(hr) || !g_sssAutoStaging) return false;
    ContextLog("[SSS] AUTO LIGHT extractor and structured buffer initialized");
    return true;
}

static bool SSSEnsureTemporalShader(ID3D11Device* device)
{
    if (!g_sssConfig.localLighting || !g_sssConfig.temporalShadows)
        return true;
    ID3DBlob* blob = nullptr;
    if (!SSSCompileShader(device, kSSSTemporalShader, "SSSTemporalResolve",
            "main", "cs_5_0", nullptr, &blob))
        return false;
    HRESULT hr = device->CreateComputeShader(blob->GetBufferPointer(),
        blob->GetBufferSize(), nullptr, &g_sssTemporalCS);
    blob->Release();
    if (FAILED(hr) || !g_sssTemporalCS) return false;

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(SSSTemporalConstants);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device->CreateBuffer(&cb, nullptr, &g_sssTemporalCB);
    if (FAILED(hr) || !g_sssTemporalCB) return false;

    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device->CreateSamplerState(&sampler, &g_sssLinearClampSampler);
    if (FAILED(hr) || !g_sssLinearClampSampler) return false;
    ContextLog("[SSS] Temporal depth-aware resolve initialized");
    return true;
}

static bool SSSEnsureShadersAndState(ID3D11Device* device)
{
    SSSLoadConfig();

    if (!g_sssConfig.enabled)
        return false;

    if (g_sssReady && g_sssDevice == device)
        return true;

    if (g_sssInitAttempted && !g_sssReady)
        return false;

    g_sssInitAttempted = true;

    if (!device)
        return false;

    g_sssDevice = device;
    g_sssDevice->AddRef();

    HRESULT hr = device->CreateDeferredContext(0, &g_sssDeferred);
    if (FAILED(hr) || !g_sssDeferred)
    {
        ContextLog("[SSS] CreateDeferredContext failed");
        return false;
    }

    std::string sampleCount = std::to_string(g_sssConfig.sampleCount);
    std::string hardCount = std::to_string(g_sssConfig.hardShadowSamples);
    std::string fadeCount = std::to_string(g_sssConfig.fadeOutSamples);

    D3D_SHADER_MACRO macros[] =
    {
        { "WAVE_SIZE", "64" },
        { "SAMPLE_COUNT", sampleCount.c_str() },
        { "HARD_SHADOW_SAMPLES", hardCount.c_str() },
        { "FADE_OUT_SAMPLES", fadeCount.c_str() },
        { nullptr, nullptr }
    };

    ID3DBlob* csBlob = nullptr;
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;

    if (!SSSCompileShader(
            device,
            g_sssConfig.localLighting ? kSSSLocalShader : kSSSRaymarchShader,
            g_sssConfig.localLighting ? "SSSDepthContact" : "BendSSS_DX11",
            "main",
            "cs_5_0",
            g_sssConfig.localLighting ? nullptr : macros,
            &csBlob) ||
        !SSSCompileShader(
            device,
            kSSSCompositeVS,
            "SSSCompositeVS",
            "main",
            "vs_5_0",
            nullptr,
            &vsBlob) ||
        !SSSCompileShader(
            device,
            kSSSCompositePS,
            "SSSCompositePS",
            "main",
            "ps_5_0",
            nullptr,
            &psBlob))
    {
        if (csBlob) csBlob->Release();
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
        return false;
    }

    hr = device->CreateComputeShader(
        csBlob->GetBufferPointer(),
        csBlob->GetBufferSize(),
        nullptr,
        g_sssConfig.localLighting ? &g_sssLocalCS : &g_sssRaymarchCS);

    if (SUCCEEDED(hr))
        hr = device->CreateVertexShader(
            vsBlob->GetBufferPointer(),
            vsBlob->GetBufferSize(),
            nullptr,
            &g_sssCompositeVS);

    if (SUCCEEDED(hr))
        hr = device->CreatePixelShader(
            psBlob->GetBufferPointer(),
            psBlob->GetBufferSize(),
            nullptr,
            &g_sssCompositePS);

    csBlob->Release();
    vsBlob->Release();
    psBlob->Release();

    if (FAILED(hr) ||
        !(g_sssConfig.localLighting ? g_sssLocalCS : g_sssRaymarchCS) ||
        !g_sssCompositeVS ||
        !g_sssCompositePS)
    {
        ContextLog("[SSS] Shader object creation failed");
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = g_sssConfig.localLighting
        ? sizeof(SSSLocalConstants) : sizeof(SSSRaymarchConstants);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = device->CreateBuffer(&cbDesc, nullptr,
        g_sssConfig.localLighting ? &g_sssLocalCB : &g_sssRaymarchCB);
    if (FAILED(hr) || !(g_sssConfig.localLighting ? g_sssLocalCB : g_sssRaymarchCB))
        return false;

    cbDesc.ByteWidth = sizeof(SSSCompositeConstants);
    hr = device->CreateBuffer(&cbDesc, nullptr, &g_sssCompositeCB);
    if (FAILED(hr) || !g_sssCompositeCB)
        return false;

    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
    sampler.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
    sampler.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
    sampler.BorderColor[0] = 1.0f;
    sampler.BorderColor[1] = 1.0f;
    sampler.BorderColor[2] = 1.0f;
    sampler.BorderColor[3] = 1.0f;
    sampler.MinLOD = 0.0f;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;

    hr = device->CreateSamplerState(&sampler, &g_sssPointBorderSampler);
    if (FAILED(hr) || !g_sssPointBorderSampler)
        return false;

    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    hr = device->CreateRasterizerState(&raster, &g_sssRasterizer);
    if (FAILED(hr) || !g_sssRasterizer)
        return false;

    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = FALSE;
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    depth.StencilEnable = FALSE;
    hr = device->CreateDepthStencilState(&depth, &g_sssDepthDisabled);
    if (FAILED(hr) || !g_sssDepthDisabled)
        return false;

    if (!SSSEnsureAutoLights(device))
    {
        ContextLog("[SSS] AUTO LIGHT initialization failed; contact shadows remain active");
        g_sssConfig.autoPointShadows = false;
    }
    if (!SSSEnsureTemporalShader(device))
    {
        ContextLog("[SSS] Temporal shader initialization failed; using raw mask");
        g_sssConfig.temporalShadows = false;
    }

    g_sssReady = true;

    ContextLog(
        g_sssConfig.localLighting
            ? "[SSS] Indoor depth-contact shadow shader initialized"
            : "[SSS] Bend Studio screen-space shadow shader initialized for D3D11/SM5.0");

    return true;
}

static bool SSSEnsureTargets(
    ID3D11Device* device,
    ID3D11Texture2D* sourceColor,
    ID3D11Texture2D* sourceDepth)
{
    if (!device || !sourceColor || !sourceDepth)
        return false;

    D3D11_TEXTURE2D_DESC src{};
    sourceColor->GetDesc(&src);

    if (src.Width == 0 || src.Height == 0 || src.SampleDesc.Count != 1)
        return false;

    if (g_sssShadowTexture && g_sssColorTexture)
    {
        D3D11_TEXTURE2D_DESC shadowDesc{};
        D3D11_TEXTURE2D_DESC colorDesc{};
        g_sssShadowTexture->GetDesc(&shadowDesc);
        g_sssColorTexture->GetDesc(&colorDesc);

        if (shadowDesc.Width == src.Width &&
            shadowDesc.Height == src.Height &&
            colorDesc.Width == src.Width &&
            colorDesc.Height == src.Height &&
            colorDesc.Format == src.Format &&
            (!g_sssConfig.temporalShadows ||
                (g_sssResolvedTexture && g_sssMaskHistory && g_sssDepthHistory)))
        {
            return true;
        }
    }

    SSSReleaseSizeDependentResources();

    D3D11_TEXTURE2D_DESC shadow{};
    shadow.Width = src.Width;
    shadow.Height = src.Height;
    shadow.MipLevels = 1;
    shadow.ArraySize = 1;
    shadow.Format = DXGI_FORMAT_R32_FLOAT;
    shadow.SampleDesc.Count = 1;
    shadow.Usage = D3D11_USAGE_DEFAULT;
    shadow.BindFlags =
        D3D11_BIND_SHADER_RESOURCE |
        D3D11_BIND_UNORDERED_ACCESS;

    HRESULT hr = device->CreateTexture2D(
        &shadow,
        nullptr,
        &g_sssShadowTexture);

    if (SUCCEEDED(hr))
        hr = device->CreateShaderResourceView(
            g_sssShadowTexture,
            nullptr,
            &g_sssShadowSRV);

    if (SUCCEEDED(hr))
        hr = device->CreateUnorderedAccessView(
            g_sssShadowTexture,
            nullptr,
            &g_sssShadowUAV);

    if (FAILED(hr) ||
        !g_sssShadowTexture ||
        !g_sssShadowSRV ||
        !g_sssShadowUAV)
    {
        ContextLog("[SSS] Shadow-mask resource creation failed");
        SSSReleaseSizeDependentResources();
        return false;
    }

    D3D11_TEXTURE2D_DESC color{};
    color.Width = src.Width;
    color.Height = src.Height;
    color.MipLevels = 1;
    color.ArraySize = 1;
    color.Format = src.Format;
    color.SampleDesc.Count = 1;
    color.Usage = D3D11_USAGE_DEFAULT;
    color.BindFlags =
        D3D11_BIND_RENDER_TARGET |
        D3D11_BIND_SHADER_RESOURCE;

    hr = device->CreateTexture2D(
        &color,
        nullptr,
        &g_sssColorTexture);

    if (SUCCEEDED(hr))
        hr = device->CreateShaderResourceView(
            g_sssColorTexture,
            nullptr,
            &g_sssColorSRV);

    if (SUCCEEDED(hr))
        hr = device->CreateRenderTargetView(
            g_sssColorTexture,
            nullptr,
            &g_sssColorRTV);

    if (FAILED(hr) ||
        !g_sssColorTexture ||
        !g_sssColorSRV ||
        !g_sssColorRTV)
    {
        ContextLog("[SSS] Composite-color resource creation failed");
        SSSReleaseSizeDependentResources();
        return false;
    }

    if (g_sssConfig.localLighting && g_sssConfig.temporalShadows)
    {
        D3D11_TEXTURE2D_DESC mask = shadow;
        hr = device->CreateTexture2D(&mask, nullptr, &g_sssResolvedTexture);
        if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(
            g_sssResolvedTexture, nullptr, &g_sssResolvedSRV);
        if (SUCCEEDED(hr)) hr = device->CreateUnorderedAccessView(
            g_sssResolvedTexture, nullptr, &g_sssResolvedUAV);
        mask.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(hr)) hr = device->CreateTexture2D(
            &mask, nullptr, &g_sssMaskHistory);
        if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(
            g_sssMaskHistory, nullptr, &g_sssMaskHistorySRV);

        D3D11_TEXTURE2D_DESC depthHistory{};
        sourceDepth->GetDesc(&depthHistory);
        depthHistory.Usage = D3D11_USAGE_DEFAULT;
        depthHistory.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        depthHistory.CPUAccessFlags = depthHistory.MiscFlags = 0;
        if (SUCCEEDED(hr)) hr = device->CreateTexture2D(
            &depthHistory, nullptr, &g_sssDepthHistory);
        D3D11_SHADER_RESOURCE_VIEW_DESC depthView{};
        depthView.Format = DXGI_FORMAT_R32_FLOAT;
        depthView.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        depthView.Texture2D.MipLevels = 1;
        if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(
            g_sssDepthHistory, &depthView, &g_sssDepthHistorySRV);
        if (FAILED(hr) || !g_sssResolvedSRV || !g_sssResolvedUAV ||
            !g_sssMaskHistorySRV || !g_sssDepthHistorySRV)
        {
            ContextLog("[SSS] Temporal target creation failed; falling back to raw mask");
            g_sssConfig.temporalShadows = false;
            SSSReleaseSizeDependentResources();
            return false;
        }
    }

    std::ostringstream ss;
    ss << "[SSS] Targets created Size="
       << src.Width << "x" << src.Height
       << " DLSSRender=" << DLSSRenderWidth() << "x" << DLSSRenderHeight()
       << " Output=" << DLSSOutputWidth() << "x" << DLSSOutputHeight()
       << " ColorFmt=" << static_cast<unsigned int>(src.Format)
       << " ShadowFmt=R32_FLOAT";
    ContextLog(ss.str());

    return true;
}

static void SSSProjectDirectionalLight(
    const float view[16],
    const float projection[16],
    float outClip[4])
{
    const float x = g_sssConfig.lightDirection[0];
    const float y = g_sssConfig.lightDirection[1];
    const float z = g_sssConfig.lightDirection[2];

    // KEX uses row vectors. Directional light uses w=0, so camera
    // translation is intentionally ignored.
    const float vx = x * view[0] + y * view[4] + z * view[8];
    const float vy = x * view[1] + y * view[5] + z * view[9];
    const float vz = x * view[2] + y * view[6] + z * view[10];
    const float vw = x * view[3] + y * view[7] + z * view[11];

    outClip[0] = vx * projection[0] + vy * projection[4] + vz * projection[8] + vw * projection[12];
    outClip[1] = vx * projection[1] + vy * projection[5] + vz * projection[9] + vw * projection[13];
    outClip[2] = vx * projection[2] + vy * projection[6] + vz * projection[10] + vw * projection[14];
    outClip[3] = vx * projection[3] + vy * projection[7] + vz * projection[11] + vw * projection[15];
}

static bool SSSInvertMatrix(const float matrix[16], float inverse[16])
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

static void SSSProbePointLight(
    ID3D11Device* device, ID3D11DeviceContext* context,
    ID3D11Texture2D* depthTexture, const D3D11_TEXTURE2D_DESC& depthDesc,
    const float projection[16], const float view[16], const float camera[3])
{
    static bool wasDown = false;
    const bool down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    const bool pressed = down && !wasDown;
    wasDown = down;
    if (!pressed || !g_sssConfig.localLighting || !g_sssConfig.pointShadows) return;

    D3D11_TEXTURE2D_DESC stagingDesc = depthDesc;
    stagingDesc.Width = stagingDesc.Height = 1;
    stagingDesc.MipLevels = stagingDesc.ArraySize = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = stagingDesc.MiscFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging)) || !staging)
    {
        ContextLog("[SSS] F10 depth probe staging creation failed");
        return;
    }
    const UINT x = depthDesc.Width / 2, y = depthDesc.Height / 2;
    D3D11_BOX box{ x, y, 0, x + 1, y + 1, 1 };
    context->CopySubresourceRegion(staging, 0, 0, 0, 0, depthTexture, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    float depth = 1.0f;
    if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData)
    {
        std::memcpy(&depth, mapped.pData, sizeof(depth));
        context->Unmap(staging, 0);
    }
    staging->Release();
    if (!(depth > 0.000001f && depth < 0.999999f))
    {
        ContextLog("[SSS] F10 probe found no world depth at screen center");
        return;
    }
    float invProjection[16]{}, invView[16]{};
    if (!SSSInvertMatrix(projection, invProjection) || !SSSInvertMatrix(view, invView))
    {
        ContextLog("[SSS] F10 camera-matrix inversion failed");
        return;
    }
    const float clip[4] =
    {
        2.0f * (static_cast<float>(x) + 0.5f) / depthDesc.Width - 1.0f,
        1.0f - 2.0f * (static_cast<float>(y) + 0.5f) / depthDesc.Height,
        depth, 1.0f
    };
    float viewPoint[4]{}, world[4]{};
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            viewPoint[c] += clip[r] * invProjection[r * 4 + c];
    if (std::abs(viewPoint[3]) < 1.0e-8f) return;
    for (float& v : viewPoint) v /= viewPoint[3];
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            world[c] += viewPoint[r] * invView[r * 4 + c];
    if (std::abs(world[3]) < 1.0e-8f) return;
    for (float& v : world) v /= world[3];
    // Move an emitting screen slightly into the room, off its wall plane.
    float towardCamera[3] =
    { camera[0] - world[0], camera[1] - world[1], camera[2] - world[2] };
    const float length = std::sqrt(towardCamera[0] * towardCamera[0] +
        towardCamera[1] * towardCamera[1] + towardCamera[2] * towardCamera[2]);
    if (length > 1.0e-6f)
        for (int i = 0; i < 3; ++i)
            world[i] += towardCamera[i] / length * 0.5f;
    for (int i = 0; i < 3; ++i)
        g_sssConfig.pointLightWorld[0][i] = world[i];
    g_sssConfig.pointLightWorld[0][3] = 5.0f;
    g_sssConfig.pointLightCount = (std::max)(1, g_sssConfig.pointLightCount);
    std::ostringstream log;
    log << "[SSS] F10 POINT LIGHT slot=0 PointLight0X=" << world[0]
        << " PointLight0Y=" << world[1] << " PointLight0Z=" << world[2]
        << " PointLight0Radius=5 depth=" << depth;
    ContextLog(log.str());
}

static bool SSSProjectPointLight(const float point[4], const float view[16],
    const float projection[16], UINT width, UINT height, float outLight[4])
{
    const float world[4] = { point[0], point[1], point[2], 1.0f };
    float camera[4]{}, clip[4]{};
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            camera[c] += world[r] * view[r * 4 + c];
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            clip[c] += camera[r] * projection[r * 4 + c];
    if (!(clip[3] > 0.001f)) return false;
    outLight[0] = (clip[0] / clip[3] * 0.5f + 0.5f) * width;
    outLight[1] = (0.5f - clip[1] / clip[3] * 0.5f) * height;
    outLight[2] = clip[2] / clip[3];
    outLight[3] = (std::max)(24.0f, (std::min)(
        static_cast<float>((std::max)(width, height)),
        point[3] * std::abs(projection[0]) * width * 0.5f /
            (std::max)(std::abs(clip[3]), 0.001f)));
    return std::isfinite(outLight[0]) && std::isfinite(outLight[1]) &&
        outLight[2] >= 0.0f && outLight[2] <= 1.0f;
}

static bool SSSExecute(
    ID3D11DeviceContext* immediate,
    ID3D11Texture2D* sourceColor,
    ID3D11ShaderResourceView* sourceColorSRV,
    ID3D11Texture2D* sourceDepth,
    ID3D11ShaderResourceView* sourceDepthSRV,
    ID3D11ShaderResourceView* viewmodelDepthSRV,
    const float projection[16],
    const float view[16],
    const float camera[3],
    uint64_t frame)
{
    SSSLoadConfig();

    if (!g_sssConfig.enabled ||
        !immediate ||
        !sourceColor ||
        !sourceColorSRV ||
        !sourceDepth ||
        !sourceDepthSRV ||
        !projection ||
        !view ||
        !camera)
    {
        return false;
    }

    ID3D11Device* device = nullptr;
    immediate->GetDevice(&device);
    if (!device)
        return false;

    const bool ready =
        SSSEnsureShadersAndState(device) &&
        SSSEnsureTargets(device, sourceColor, sourceDepth);

    if (!ready)
    {
        static bool s_loggedSSSInitFailure = false;
        if (!s_loggedSSSInitFailure)
        {
            std::ostringstream ss;
            ss << "[SSS] BLOCKED: shader/state/target initialization failed"
               << " InitAttempted=" << (g_sssInitAttempted ? 1 : 0)
               << " Ready=" << (g_sssReady ? 1 : 0)
               << " Deferred=" << g_sssDeferred
               << " RaymarchCS=" << g_sssRaymarchCS
               << " LocalCS=" << g_sssLocalCS
               << " CompositePS=" << g_sssCompositePS
               << " ShadowUAV=" << g_sssShadowUAV
               << " ColorRTV=" << g_sssColorRTV;
            ContextLog(ss.str());
            s_loggedSSSInitFailure = true;
        }
        device->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC colorDesc{};
    D3D11_TEXTURE2D_DESC depthDesc{};
    sourceColor->GetDesc(&colorDesc);
    sourceDepth->GetDesc(&depthDesc);

    if (colorDesc.Width != depthDesc.Width ||
        colorDesc.Height != depthDesc.Height)
    {
        static bool s_loggedMismatch = false;
        if (!s_loggedMismatch)
        {
            ContextLog("[SSS] Color/depth size mismatch; skipping screen-space shadows");
            s_loggedMismatch = true;
        }
        device->Release();
        return false;
    }

    ID3D11ShaderResourceView* motionSRV = GetGeneratedCameraMotionSRV();
    ID3D11Texture2D* motionTexture = GetGeneratedCameraMotionTexture();
    D3D11_TEXTURE2D_DESC motionDesc{};
    if (motionTexture) motionTexture->GetDesc(&motionDesc);
    if (!motionSRV || motionDesc.Width != colorDesc.Width ||
        motionDesc.Height != colorDesc.Height)
        motionSRV = nullptr;
    const bool validMotionHistory = motionSRV &&
        g_currentWorldCamera.valid && g_previousWorldCamera.valid &&
        g_currentWorldCamera.frame != g_previousWorldCamera.frame;
    float jitterDelta[2]{};
    if (g_currentWorldJitter.valid && g_previousWorldJitter.valid &&
        g_currentWorldJitter.frame != g_previousWorldJitter.frame)
    {
        jitterDelta[0] = g_previousWorldJitter.renderPixelsX -
            g_currentWorldJitter.renderPixelsX;
        jitterDelta[1] = g_previousWorldJitter.renderPixelsY -
            g_currentWorldJitter.renderPixelsY;
    }

    SSSProbePointLight(device, immediate, sourceDepth, depthDesc,
        projection, view, camera);

    float lightClip[4]{};
    Bend::DispatchList dispatchList{};
    if (!g_sssConfig.localLighting)
    {
    SSSProjectDirectionalLight(view, projection, lightClip);

    int viewportSize[2] =
    {
        static_cast<int>(colorDesc.Width),
        static_cast<int>(colorDesc.Height)
    };
    int minBounds[2] = { 0, 0 };
    int maxBounds[2] =
    {
        static_cast<int>(colorDesc.Width),
        static_cast<int>(colorDesc.Height)
    };

    dispatchList = Bend::BuildDispatchList(
            lightClip,
            viewportSize,
            minBounds,
            maxBounds,
            false,
            64);

    if (dispatchList.DispatchCount <= 0)
    {
        static uint64_t s_lastNoDispatchFrame = UINT64_MAX;
        if (s_lastNoDispatchFrame != frame)
        {
            std::ostringstream ss;
            ss << "[SSS] No Bend dispatches generated"
               << " Frame=" << frame
               << " LightClip={"
               << lightClip[0] << ","
               << lightClip[1] << ","
               << lightClip[2] << ","
               << lightClip[3] << "}";
            ContextLog(ss.str());
            s_lastNoDispatchFrame = frame;
        }
        device->Release();
        return false;
    }
    }

    ID3D11DeviceContext* dc = g_sssDeferred;
    dc->ClearState();

    const FLOAT white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    dc->ClearUnorderedAccessViewFloat(g_sssShadowUAV, white);

    if (g_sssConfig.localLighting && g_sssConfig.pointShadows &&
        g_sssConfig.autoPointShadows)
    {
        SSSAutoConstants autoCB{};
        autoCB.size[0] = static_cast<float>(colorDesc.Width);
        autoCB.size[1] = static_cast<float>(colorDesc.Height);
        autoCB.threshold = g_sssConfig.autoLightThreshold;
        autoCB.radius = autoCB.size[1] * g_sssConfig.autoRadiusFraction;
        autoCB.stability = g_sssConfig.autoStability;
        autoCB.hasHistory = (g_sssAutoHistoryValid && validMotionHistory &&
            frame > g_sssAutoHistoryFrame &&
            frame - g_sssAutoHistoryFrame <= 3) ? 1u : 0u;
        autoCB.jitterDelta[0] = jitterDelta[0];
        autoCB.jitterDelta[1] = jitterDelta[1];
        autoCB.maskViewmodel = viewmodelDepthSRV ? 1u : 0u;
        D3D11_MAPPED_SUBRESOURCE mappedAuto{};
        if (FAILED(dc->Map(g_sssAutoCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedAuto)) ||
            !mappedAuto.pData)
        {
            ContextLog("[SSS] AUTO LIGHT constant-buffer map failed");
            dc->ClearState();
            device->Release();
            return false;
        }
        std::memcpy(mappedAuto.pData, &autoCB, sizeof(autoCB));
        dc->Unmap(g_sssAutoCB, 0);
        ID3D11ShaderResourceView* inputs[5] =
        { sourceColorSRV, sourceDepthSRV, g_sssAutoHistorySRV,
          motionSRV, viewmodelDepthSRV };
        dc->CSSetShader(g_sssAutoCS, nullptr, 0);
        dc->CSSetShaderResources(0, 5, inputs);
        dc->CSSetUnorderedAccessViews(0, 1, &g_sssAutoUAV, nullptr);
        dc->CSSetConstantBuffers(0, 1, &g_sssAutoCB);
        dc->Dispatch(1, 1, 1);
        ID3D11ShaderResourceView* emptySRVs[5] =
        { nullptr, nullptr, nullptr, nullptr, nullptr };
        ID3D11UnorderedAccessView* emptyUAV = nullptr;
        dc->CSSetShaderResources(0, 5, emptySRVs);
        dc->CSSetUnorderedAccessViews(0, 1, &emptyUAV, nullptr);
    }

    dc->CSSetShader(g_sssConfig.localLighting ? g_sssLocalCS : g_sssRaymarchCS, nullptr, 0);
    ID3D11ShaderResourceView* shadowInputs[2] =
    {
        sourceDepthSRV,
        g_sssConfig.autoPointShadows ? g_sssAutoSRV : nullptr
    };
    dc->CSSetShaderResources(0, g_sssConfig.localLighting ? 2 : 1, shadowInputs);
    dc->CSSetUnorderedAccessViews(0, 1, &g_sssShadowUAV, nullptr);
    dc->CSSetSamplers(0, 1, &g_sssPointBorderSampler);
    ID3D11Buffer* computeCB = g_sssConfig.localLighting ? g_sssLocalCB : g_sssRaymarchCB;
    dc->CSSetConstantBuffers(0, 1, &computeCB);

    if (g_sssConfig.localLighting)
    {
        SSSLocalConstants cb{};
        cb.size[0] = static_cast<float>(colorDesc.Width);
        cb.size[1] = static_cast<float>(colorDesc.Height);
        cb.traceRadius = g_sssConfig.localRadiusPixels;
        cb.projectionZ[0] = projection[10];
        cb.projectionZ[1] = projection[11];
        cb.projectionZ[2] = projection[14];
        cb.projectionZ[3] = projection[15];
        cb.depthBias = g_sssConfig.localDepthBias;
        cb.thickness = g_sssConfig.localThickness;
        cb.samples = static_cast<uint32_t>(g_sssConfig.localSamples);
        cb.pointBias = g_sssConfig.pointBias;
        cb.pointThickness = g_sssConfig.pointThickness;
        cb.pointStrength = g_sssConfig.pointStrength;
        cb.pointSamples = static_cast<uint32_t>(g_sssConfig.pointSamples);
        cb.autoCount = (g_sssConfig.pointShadows && g_sssConfig.autoPointShadows) ? 1u : 0u;
        if (g_sssConfig.pointShadows)
        {
            for (int i = 0; i < g_sssConfig.pointLightCount; ++i)
            {
                float projected[4]{};
                if (SSSProjectPointLight(g_sssConfig.pointLightWorld[i],
                    view, projection, colorDesc.Width, colorDesc.Height, projected))
                {
                    std::memcpy(cb.pointLights[cb.pointCount], projected, sizeof(projected));
                    ++cb.pointCount;
                }
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dc->Map(g_sssLocalCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
        {
            ContextLog("[SSS] Local constant-buffer map failed");
            dc->ClearState();
            device->Release();
            return false;
        }
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        dc->Unmap(g_sssLocalCB, 0);
        dc->Dispatch((colorDesc.Width + 7) / 8, (colorDesc.Height + 7) / 8, 1);
    }
    else
    {

    for (int i = 0; i < dispatchList.DispatchCount; ++i)
    {
        SSSRaymarchConstants cb{};
        std::memcpy(
            cb.lightCoordinate,
            dispatchList.LightCoordinate_Shader,
            sizeof(cb.lightCoordinate));
        cb.waveOffset[0] = dispatchList.Dispatch[i].WaveOffset_Shader[0];
        cb.waveOffset[1] = dispatchList.Dispatch[i].WaveOffset_Shader[1];

        // KEX depth convention discovered by the existing motion/DLSS path:
        // 0 at near plane, 1 at far/cleared sky.
        cb.farDepthValue = 1.0f;
        cb.nearDepthValue = 0.0f;
        cb.invDepthTextureSize[0] = 1.0f / static_cast<float>(colorDesc.Width);
        cb.invDepthTextureSize[1] = 1.0f / static_cast<float>(colorDesc.Height);
        cb.surfaceThickness = g_sssConfig.surfaceThickness;
        cb.bilinearThreshold = g_sssConfig.bilinearThreshold;
        cb.shadowContrast = g_sssConfig.shadowContrast;
        cb.ignoreEdgePixels = g_sssConfig.ignoreEdgePixels ? 1u : 0u;
        cb.usePrecisionOffset = g_sssConfig.usePrecisionOffset ? 1u : 0u;
        cb.bilinearSamplingOffsetMode = g_sssConfig.bilinearSamplingOffsetMode ? 1u : 0u;
        cb.useEarlyOut = g_sssConfig.useEarlyOut ? 1u : 0u;
        cb.debugOutputEdgeMask = 0u;
        cb.debugOutputThreadIndex = 0u;
        cb.debugOutputWaveIndex = 0u;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT mapHr = dc->Map(
            g_sssRaymarchCB,
            0,
            D3D11_MAP_WRITE_DISCARD,
            0,
            &mapped);

        if (FAILED(mapHr) || !mapped.pData)
        {
            ContextLog("[SSS] Raymarch constant-buffer map failed");
            dc->ClearState();
            device->Release();
            return false;
        }

        std::memcpy(mapped.pData, &cb, sizeof(cb));
        dc->Unmap(g_sssRaymarchCB, 0);

        dc->Dispatch(
            dispatchList.Dispatch[i].WaveCount[0],
            dispatchList.Dispatch[i].WaveCount[1],
            dispatchList.Dispatch[i].WaveCount[2]);
    }

    }

    ID3D11ShaderResourceView* nullSRVs[5] =
    { nullptr, nullptr, nullptr, nullptr, nullptr };
    ID3D11UnorderedAccessView* nullUAV = nullptr;
    ID3D11Buffer* nullCB = nullptr;
    ID3D11SamplerState* nullSampler = nullptr;
    dc->CSSetShaderResources(0, 5, nullSRVs);
    dc->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
    dc->CSSetConstantBuffers(0, 1, &nullCB);
    dc->CSSetSamplers(0, 1, &nullSampler);
    dc->CSSetShader(nullptr, nullptr, 0);

    if (g_sssConfig.localLighting && g_sssConfig.temporalShadows)
    {
        SSSTemporalConstants cb{};
        cb.size[0] = static_cast<float>(colorDesc.Width);
        cb.size[1] = static_cast<float>(colorDesc.Height);
        cb.jitterDelta[0] = jitterDelta[0];
        cb.jitterDelta[1] = jitterDelta[1];
        cb.projectionZ[0] = projection[10];
        cb.projectionZ[1] = projection[11];
        cb.projectionZ[2] = projection[14];
        cb.projectionZ[3] = projection[15];
        cb.historyWeight = g_sssConfig.temporalWeight;
        cb.depthThreshold = g_sssConfig.temporalDepthThreshold;
        cb.autoEnabled = (g_sssConfig.pointShadows &&
            g_sssConfig.autoPointShadows) ? 1u : 0u;
        cb.hasHistory = (validMotionHistory && g_sssMaskHistoryValid &&
            frame > g_sssMaskHistoryFrame &&
            frame - g_sssMaskHistoryFrame <= 3) ? 1u : 0u;
        D3D11_MAPPED_SUBRESOURCE mappedTemporal{};
        if (FAILED(dc->Map(g_sssTemporalCB, 0, D3D11_MAP_WRITE_DISCARD, 0,
                &mappedTemporal)) || !mappedTemporal.pData)
        {
            ContextLog("[SSS] Temporal constant-buffer map failed");
            dc->ClearState();
            device->Release();
            return false;
        }
        std::memcpy(mappedTemporal.pData, &cb, sizeof(cb));
        dc->Unmap(g_sssTemporalCB, 0);
        ID3D11ShaderResourceView* resolveInputs[7] =
        {
            g_sssShadowSRV, g_sssMaskHistorySRV,
            sourceDepthSRV, g_sssDepthHistorySRV, motionSRV,
            g_sssAutoSRV, g_sssAutoHistorySRV
        };
        dc->CSSetShader(g_sssTemporalCS, nullptr, 0);
        dc->CSSetShaderResources(0, 7, resolveInputs);
        dc->CSSetUnorderedAccessViews(0, 1, &g_sssResolvedUAV, nullptr);
        dc->CSSetSamplers(0, 1, &g_sssLinearClampSampler);
        dc->CSSetConstantBuffers(0, 1, &g_sssTemporalCB);
        dc->Dispatch((colorDesc.Width + 7) / 8,
            (colorDesc.Height + 7) / 8, 1);
        ID3D11ShaderResourceView* nullResolveSRVs[7] =
        { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
        dc->CSSetShaderResources(0, 7, nullResolveSRVs);
        dc->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
        dc->CSSetSamplers(0, 1, &nullSampler);
        dc->CSSetConstantBuffers(0, 1, &nullCB);
        dc->CSSetShader(nullptr, nullptr, 0);
    }

    SSSCompositeConstants composite{};
    composite.strength = g_sssConfig.localLighting
        ? g_sssConfig.contactStrength : g_sssConfig.strength;
    composite.ambientFloor = g_sssConfig.ambientFloor;
    composite.debugView = static_cast<float>(g_sssConfig.debugView);
    composite.maskViewmodel = viewmodelDepthSRV ? 1.0f : 0.0f;
    composite.protectEmissives = g_sssConfig.protectEmissives ? 1.0f : 0.0f;
    composite.emissiveThreshold = g_sssConfig.emissiveThreshold;
    composite.emissiveSoftness = g_sssConfig.emissiveSoftness;
    ID3D11ShaderResourceView* transparentCoverage =
        (g_sssConfig.protectTransparentWorld ||
         g_sssConfig.debugView >= 3) ?
            g_sssTransparentCoverage.ForFrame(frame) : nullptr;
    composite.protectTransparentWorld =
        transparentCoverage && g_sssConfig.protectTransparentWorld ?
            1.0f : 0.0f;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT compositeMapHr = dc->Map(
        g_sssCompositeCB,
        0,
        D3D11_MAP_WRITE_DISCARD,
        0,
        &mapped);

    if (FAILED(compositeMapHr) || !mapped.pData)
    {
        ContextLog("[SSS] Composite constant-buffer map failed");
        dc->ClearState();
        device->Release();
        return false;
    }

    std::memcpy(mapped.pData, &composite, sizeof(composite));
    dc->Unmap(g_sssCompositeCB, 0);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(colorDesc.Width);
    vp.Height = static_cast<float>(colorDesc.Height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->IASetInputLayout(nullptr);
    dc->VSSetShader(g_sssCompositeVS, nullptr, 0);
    dc->PSSetShader(g_sssCompositePS, nullptr, 0);
    dc->RSSetState(g_sssRasterizer);
    dc->RSSetViewports(1, &vp);
    dc->OMSetDepthStencilState(g_sssDepthDisabled, 0);
    dc->OMSetRenderTargets(1, &g_sssColorRTV, nullptr);
    dc->PSSetConstantBuffers(0, 1, &g_sssCompositeCB);

    // DebugView=1 deliberately bypasses temporal history and shows the raw
    // contact compute output. DebugView=2 shows the resolved temporal mask.
    const bool useResolvedContact =
        g_sssConfig.localLighting &&
        g_sssConfig.temporalShadows &&
        g_sssConfig.debugView != 1;

    ID3D11ShaderResourceView* compositeSRVs[4] =
    {
        sourceColorSRV,
        useResolvedContact ? g_sssResolvedSRV : g_sssShadowSRV,
        viewmodelDepthSRV, transparentCoverage
    };
    dc->PSSetShaderResources(0, 4, compositeSRVs);
    g_insideSSSRecording = true;
    dc->Draw(3, 0);
    g_insideSSSRecording = false;

    ID3D11ShaderResourceView* nullPS[4]{};
    dc->PSSetShaderResources(0, 4, nullPS);
    dc->PSSetConstantBuffers(0, 1, &nullCB);
    dc->OMSetRenderTargets(0, nullptr, nullptr);

    ID3D11CommandList* commandList = nullptr;
    const HRESULT finishHr =
        dc->FinishCommandList(FALSE, &commandList);

    if (FAILED(finishHr) || !commandList)
    {
        std::ostringstream ss;
        ss << "[SSS] FinishCommandList failed HRESULT=0x"
           << std::hex << static_cast<unsigned long>(finishHr) << std::dec;
        ContextLog(ss.str());
        device->Release();
        return false;
    }

    if (g_originalExecuteCommandList)
        g_originalExecuteCommandList(immediate, commandList, TRUE);
    else
        immediate->ExecuteCommandList(commandList, TRUE);

    commandList->Release();
    if (g_sssConfig.localLighting && g_sssConfig.autoPointShadows &&
        g_sssAutoLights && g_sssAutoStaging &&
        (g_sssExecutionCount < 4 || (g_sssExecutionCount % 600) == 0))
    {
        immediate->CopyResource(g_sssAutoStaging, g_sssAutoLights);
        D3D11_MAPPED_SUBRESOURCE readback{};
        if (SUCCEEDED(immediate->Map(g_sssAutoStaging, 0, D3D11_MAP_READ, 0, &readback)) &&
            readback.pData)
        {
            const float* values = static_cast<const float*>(readback.pData);
            std::ostringstream ss;
            ss << "[SSS] AUTO LIGHTS Frame=" << frame
               << " A={" << values[0] << "," << values[1] << ","
               << values[2] << "," << values[3] << "}"
               << " B={" << values[4] << "," << values[5] << ","
               << values[6] << "," << values[7] << "}";
            immediate->Unmap(g_sssAutoStaging, 0);
            ContextLog(ss.str());
        }
        else ContextLog("[SSS] AUTO LIGHT readback failed");
    }
    if (g_sssConfig.localLighting && g_sssConfig.autoPointShadows &&
        g_sssAutoLights && g_sssAutoHistory)
    {
        immediate->CopyResource(g_sssAutoHistory, g_sssAutoLights);
        g_sssAutoHistoryValid = true;
        g_sssAutoHistoryFrame = frame;
    }
    if (g_sssConfig.localLighting && g_sssConfig.temporalShadows &&
        g_sssMaskHistory && g_sssDepthHistory && g_sssResolvedTexture)
    {
        immediate->CopyResource(g_sssMaskHistory, g_sssResolvedTexture);
        immediate->CopyResource(g_sssDepthHistory, sourceDepth);
        g_sssMaskHistoryValid = true;
        g_sssMaskHistoryFrame = frame;
    }
    device->Release();

    g_sssOutputFrame = frame;
    ++g_sssExecutionCount;

    if (g_sssExecutionCount <= 10 ||
        (g_sssExecutionCount % (g_sssConfig.debugView >= 3 ? 120 : 600)) == 0)
    {
        std::ostringstream ss;
        ss << "[SSS] ACTIVE"
           << " Frame=" << frame
           << " Mode=Contact"
           << " Dispatches=1"
           << " Size=" << colorDesc.Width << "x" << colorDesc.Height
           << " DLSSRender=" << DLSSRenderWidth() << "x" << DLSSRenderHeight()
           << " Output=" << DLSSOutputWidth() << "x" << DLSSOutputHeight()
           << " Samples=" << g_sssConfig.localSamples
           << " ContactRadius=" << g_sssConfig.localRadiusPixels
           << " ContactBias=" << g_sssConfig.localDepthBias
           << " ContactThickness=" << g_sssConfig.localThickness
           << " Temporal=" << (g_sssConfig.temporalShadows ? 1 : 0)
           << " Strength=" << g_sssConfig.contactStrength
           << " TransparentDraws=" <<
                g_sssTransparentCoverage.DrawsForFrame(frame)
           << " DebugCaptureOnly=" <<
                (!g_sssConfig.protectTransparentWorld &&
                 g_sssConfig.debugView >= 3 ? 1 : 0)
           << g_sssTransparentCoverage.DiagnosticsForFrame(frame)
           << " DebugView=" << g_sssConfig.debugView;
        ContextLog(ss.str());
    }

    return true;
}

static ID3D11Texture2D* SSSGetOutputTextureForFrame(uint64_t frame)
{
    if (g_sssOutputFrame == frame && g_sssColorTexture)
        return g_sssColorTexture;
    return nullptr;
}

static ID3D11ShaderResourceView* SSSGetOutputSRVForFrame(uint64_t frame)
{
    if (g_sssOutputFrame == frame && g_sssColorSRV)
        return g_sssColorSRV;
    return nullptr;
}

static bool SSSIsEnabled()
{
    SSSLoadConfig();
    return g_sssConfig.enabled;
}


// ---------------------------------------------------------
// Deduplication
// ---------------------------------------------------------

static uint64_t g_lastLoggedFrame =
(std::numeric_limits<uint64_t>::max)();

static std::string g_lastSignature;

// ---------------------------------------------------------
// Hooks
// ---------------------------------------------------------

static void TryDumpCandidateAfterDraw(
    ID3D11DeviceContext* context,
    const char* drawType)
{
    if (!g_candidateTexture ||
        (!g_candidateBoundAsOMUAV && !g_candidateBoundAsRTV))
    {
        return;
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);

    if (!device)
        return;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    bool dumped =
        DumpCandidateTexture(
            device,
            context,
            frame
        );

    if (dumped)
    {
        ContextLog(
            std::string(
                "*** CANDIDATE DUMPED AFTER "
            ) +
            drawType +
            " Frame=" +
            std::to_string(frame) +
            " OMUAVSlot=" +
            std::to_string(g_candidateOMUAVSlot)
        );
    }

    device->Release();
}


// ---------------------------------------------------------
// DLSS low-resolution world dependency inventory.
// Diagnostic only. Identifies every resource KEX writes while the low-res
// world pass is active, and resolves post-process SRV slots 2/3.
// ---------------------------------------------------------
static std::string DescribeDLSSResourceView(
    ID3D11View* view)
{
    if (!view)
        return "NULL";

    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);

    if (!resource)
        return "Resource=NULL";

    D3D11_RESOURCE_DIMENSION dimension =
        D3D11_RESOURCE_DIMENSION_UNKNOWN;

    resource->GetType(&dimension);

    std::ostringstream ss;
    ss << "View=" << view
       << " Resource=" << resource
       << " Dimension=" << static_cast<int>(dimension);

    ID3D11Texture2D* tex2D = nullptr;

    if (SUCCEEDED(
            resource->QueryInterface(
                __uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&tex2D))) &&
        tex2D)
    {
        D3D11_TEXTURE2D_DESC desc{};
        tex2D->GetDesc(&desc);

        ss << " Tex2D="
           << desc.Width << "x" << desc.Height
           << " Format=" << static_cast<int>(desc.Format)
           << " Bind=0x" << std::hex << std::uppercase
           << desc.BindFlags << std::dec
           << " Mips=" << desc.MipLevels
           << " Samples=" << desc.SampleDesc.Count
           << " IsWorldColor="
           << (tex2D == g_worldSceneColorTexture ? 1 : 0)
           << " IsOriginalDepth="
           << (tex2D == g_worldDepthTexture ? 1 : 0)
           << " IsLowResColor="
           << (tex2D == g_dlssWorldColorTexture ? 1 : 0)
           << " IsLowResDepth="
           << (tex2D == g_dlssWorldDepthTexture ? 1 : 0);

        tex2D->Release();
    }
    else
    {
        ID3D11Texture3D* tex3D = nullptr;

        if (SUCCEEDED(
                resource->QueryInterface(
                    __uuidof(ID3D11Texture3D),
                    reinterpret_cast<void**>(&tex3D))) &&
            tex3D)
        {
            D3D11_TEXTURE3D_DESC desc{};
            tex3D->GetDesc(&desc);

            ss << " Tex3D="
               << desc.Width << "x"
               << desc.Height << "x"
               << desc.Depth
               << " Format=" << static_cast<int>(desc.Format)
               << " Bind=0x" << std::hex << std::uppercase
               << desc.BindFlags << std::dec;

            tex3D->Release();
        }
        else
        {
            ID3D11Buffer* buffer = nullptr;

            if (SUCCEEDED(
                    resource->QueryInterface(
                        __uuidof(ID3D11Buffer),
                        reinterpret_cast<void**>(&buffer))) &&
                buffer)
            {
                D3D11_BUFFER_DESC desc{};
                buffer->GetDesc(&desc);

                ss << " BufferBytes="
                   << desc.ByteWidth
                   << " Bind=0x"
                   << std::hex << std::uppercase
                   << desc.BindFlags << std::dec
                   << " Misc=0x"
                   << std::hex << std::uppercase
                   << desc.MiscFlags << std::dec;

                buffer->Release();
            }
        }
    }

    resource->Release();
    return ss.str();
}

static bool ShouldInventoryDLSSWorldFrame(
    uint64_t frame)
{
    static uint64_t s_inventoryFrame =
        UINT64_MAX;

    if (s_inventoryFrame == UINT64_MAX &&
        g_dlssLowResWorldTargetsReady)
    {
        s_inventoryFrame = frame;
    }

    return frame == s_inventoryFrame;
}

static void LogDLSSWorldWriteSet(
    uint64_t frame,
    const char* source,
    UINT numRTVs,
    ID3D11RenderTargetView* const* rtvs,
    ID3D11DepthStencilView* dsv,
    UINT uavStart,
    UINT numUAVs,
    ID3D11UnorderedAccessView* const* uavs)
{
    if (!SS2HookLoggingEnabled()) return;

    if (!ShouldInventoryDLSSWorldFrame(frame))
        return;

    static std::unordered_set<std::string>
        s_seen;

    std::ostringstream signature;
    signature << (source ? source : "unknown");

    if (rtvs)
    {
        for (UINT i = 0; i < numRTVs; ++i)
            signature << "|R" << i << "=" << rtvs[i];
    }

    signature << "|D=" << dsv;

    if (uavs)
    {
        for (UINT i = 0; i < numUAVs; ++i)
            signature << "|U" << (uavStart + i)
                      << "=" << uavs[i];
    }

    if (!s_seen.insert(signature.str()).second)
        return;

    ContextLog(
        "*** DLSS WORLD WRITE SET Frame=" +
        std::to_string(frame) +
        " Via=" +
        (source ? source : "unknown"));

    if (rtvs)
    {
        for (UINT i = 0; i < numRTVs; ++i)
        {
            ContextLog(
                "    RTV[" +
                std::to_string(i) +
                "] " +
                DescribeDLSSResourceView(
                    rtvs[i]));
        }
    }

    ContextLog(
        "    DSV " +
        DescribeDLSSResourceView(
            dsv));

    if (uavs &&
        numUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
    {
        for (UINT i = 0; i < numUAVs; ++i)
        {
            ContextLog(
                "    UAV[" +
                std::to_string(uavStart + i) +
                "] " +
                DescribeDLSSResourceView(
                    uavs[i]));
        }
    }
}

static void LogDLSSCompositionAuxInputs(
    ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!SS2HookLoggingEnabled()) return;

    static uint64_t s_loggedFrame =
        UINT64_MAX;

    if (!context ||
        s_loggedFrame == frame)
    {
        return;
    }

    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(
        1,
        &rtv,
        nullptr);

    if (!rtv)
        return;

    ID3D11Resource* rtvResource = nullptr;
    rtv->GetResource(&rtvResource);
    rtv->Release();

    ID3D11Texture2D* rtvTexture = nullptr;

    if (rtvResource)
    {
        rtvResource->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(
                &rtvTexture));

        rtvResource->Release();
    }

    if (!rtvTexture)
        return;

    D3D11_TEXTURE2D_DESC rtvDesc{};
    rtvTexture->GetDesc(&rtvDesc);
    rtvTexture->Release();

    if (rtvDesc.Width != DLSSOutputWidth() ||
        rtvDesc.Height != DLSSOutputHeight())
    {
        return;
    }

    ID3D11ShaderResourceView*
        views[4]{};

    context->PSGetShaderResources(
        0,
        4,
        views);

    if (!views[0] ||
        !ViewUsesTexture2D(
            views[0],
            g_worldSceneColorTexture))
    {
        for (auto*& v : views)
            if (v) v->Release();

        return;
    }

    s_loggedFrame = frame;

    ContextLog(
        "*** DLSS COMPOSITION AUX INPUTS Frame=" +
        std::to_string(frame));

    for (UINT slot = 0;
        slot < 4;
        ++slot)
    {
        ContextLog(
            "    PS[" +
            std::to_string(slot) +
            "] " +
            DescribeDLSSResourceView(
                views[slot]));

        if (views[slot])
            views[slot]->Release();
    }

    ContextLog(
        "    KnownWorldDepthSRV=" +
        DescribeDLSSResourceView(
            g_worldDepthSRV));

    ContextLog(
        "    KnownLowResDepthSRV=" +
        DescribeDLSSResourceView(
            g_dlssWorldDepthSRV));
}


// DEPTH-CONSUMER / COPYBACK A/B. Both variants preserve the working color path.
// This probe tracks concrete D3D11 view resources, not just 2560x1440 sizes.
static uint64_t g_depthProbeLastCopyFrame = UINT64_MAX;
static uint64_t g_depthProbeDrawFrame = UINT64_MAX;
static unsigned int g_depthProbeDrawCount = 0;

static void DepthProbeSRVBind(const char* stage, UINT start, UINT count,
    ID3D11ShaderResourceView* const* views)
{
    if (!views || !g_worldDepthTexture) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    static unsigned int logged = 0;
    for (UINT i = 0; i < count; ++i)
    {
        const bool original = ViewUsesTexture2D(views[i], g_worldDepthTexture);
        const bool low = ViewUsesTexture2D(views[i], g_dlssWorldDepthTexture);
        if (!(original || low)) continue;
        if (logged++ < 160 || (logged % 600) == 0)
        {
            std::ostringstream s;
            s << "*** DEPTH CONSUMER SRV Frame=" << frame
              << " Stage=" << stage << " Slot=" << (start+i)
              << " Original=" << original << " LowRes=" << low
              << " View=" << views[i] << " OriginalTex=" << g_worldDepthTexture
              << " LowTex=" << g_dlssWorldDepthTexture
              << " Mode=" << (SS2_DEPTH_COPYBACK_EXPERIMENT ? "COPYBACK" : "CONTROL");
            ContextLog(s.str());
        }
    }
}

static void DepthProbeDSVBind(const char* via, ID3D11DepthStencilView* requested,
    ID3D11DepthStencilView* actual)
{
    if (!g_worldDepthTexture) return;
    const bool originalRequest = ViewUsesTexture2D(requested, g_worldDepthTexture);
    const bool lowRequest = ViewUsesTexture2D(requested, g_dlssWorldDepthTexture);
    const bool originalActual = ViewUsesTexture2D(actual, g_worldDepthTexture);
    const bool lowActual = ViewUsesTexture2D(actual, g_dlssWorldDepthTexture);
    if (!(originalRequest || lowRequest || originalActual || lowActual)) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    static uint64_t priorFrame = UINT64_MAX;
    static unsigned int perFrame = 0;
    if (frame != priorFrame) { priorFrame=frame; perFrame=0; }
    if (perFrame++ >= 14 && (perFrame % 120) != 0) return;
    std::ostringstream s;
    s << "*** DEPTH CONSUMER DSV Frame=" << frame
      << " Via=" << via << " Requested=" << requested
      << " Actual=" << actual
      << " RequestedOriginal=" << originalRequest
      << " RequestedLow=" << lowRequest
      << " ActualOriginal=" << originalActual
      << " ActualLow=" << lowActual
      << " Post=" << IsDLSSPostProcessFrame();
    ContextLog(s.str());
}

static void DepthProbeDraw(ID3D11DeviceContext* context, const char* kind)
{
    if (!context || !g_worldDepthTexture) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (frame != g_depthProbeDrawFrame)
    {
        g_depthProbeDrawFrame=frame;
        g_depthProbeDrawCount=0;
    }
    const unsigned int n=++g_depthProbeDrawCount;
    // First 3 world/post frames and 1 in 120 thereafter; avoid enormous logs.
    if (n > 24 || (frame > 1000 && (frame % 120) != 0)) return;
    ID3D11RenderTargetView* rtv=nullptr;
    ID3D11DepthStencilView* dsv=nullptr;
    context->OMGetRenderTargets(1,&rtv,&dsv);
    const bool orig=ViewUsesTexture2D(dsv,g_worldDepthTexture);
    const bool low=ViewUsesTexture2D(dsv,g_dlssWorldDepthTexture);
    if (!orig && !low && !IsDLSSPostProcessFrame())
    { if (rtv) rtv->Release(); if (dsv) dsv->Release(); return; }
    ID3D11DepthStencilState* state=nullptr;
    UINT stencilRef=0;
    context->OMGetDepthStencilState(&state,&stencilRef);
    D3D11_DEPTH_STENCIL_DESC desc{};
    if (state) state->GetDesc(&desc);
    ID3D11VertexShader* vs=nullptr;
    ID3D11PixelShader* ps=nullptr;
    context->VSGetShader(&vs,nullptr,nullptr);
    context->PSGetShader(&ps,nullptr,nullptr);
    UINT viewportCount=1;
    D3D11_VIEWPORT viewport{};
    context->RSGetViewports(&viewportCount,&viewport);
    std::ostringstream s;
    s << "*** DEPTH CONSUMER DRAW Frame=" << frame
      << " Number=" << n << " Type=" << kind
      << " VS=" << vs << " PS=" << ps << " RTV=" << rtv << " DSV=" << dsv
      << " OriginalDSV=" << orig << " LowDSV=" << low
      << " DepthEnable=" << desc.DepthEnable
      << " DepthWrite=" << desc.DepthWriteMask
      << " Compare=" << desc.DepthFunc
      << " StencilEnable=" << desc.StencilEnable
      << " StencilRef=" << stencilRef
      << " Viewport=" << (viewportCount?viewport.Width:0)
      << "x" << (viewportCount?viewport.Height:0)
      << " Post=" << IsDLSSPostProcessFrame();
    ContextLog(s.str());
    if (ps) ps->Release(); if (vs) vs->Release();
    if (state) state->Release();
    if (rtv) rtv->Release(); if (dsv) dsv->Release();
}

// Render a full-screen triangle that writes SV_Depth to the ORIGINAL D32_FLOAT
// depth resource. Recorded on a private deferred context and executed with
// RestoreContextState=TRUE, preserving the game's immediate pipeline state.
// Nearest point reconstruction is deliberately an A/B test: it cannot recover
// high-frequency geometry and is NOT a production-quality depth upscaler.
static bool DepthProbeCopyback(ID3D11DeviceContext* immediate, uint64_t frame)
{
#if !SS2_DEPTH_COPYBACK_EXPERIMENT
    static bool once=false;
    if (!once) { once=true; ContextLog("*** DEPTH COPYBACK MODE=CONTROL (no depth writes)"); }
    return false;
#else
    // Runtime escape hatch for A/B testing. NativeDepthRestore is the new
    // name; PostFXDepthRestore remains a compatibility fallback for existing
    // INI files from the earlier post-only experiment.
    static int enabled=-1;
    if (enabled < 0)
    {
        const int legacy=GetPrivateProfileIntW(
            L"DLSS.Features", L"PostFXDepthRestore", 1,
            SSSGetIniPath().c_str());
        enabled=GetPrivateProfileIntW(
            L"DLSS.Features", L"NativeDepthRestore", legacy,
            SSSGetIniPath().c_str()) != 0 ? 1 : 0;
        ContextLog(std::string("*** DLSS NATIVE DEPTH RESTORE Enabled=")+
            std::to_string(enabled));
    }
    if (!enabled) return false;

    // Prefer the exact full-resolution geometry replay when it is available.
    // Resampling the jittered DLSS depth is only a fallback; even a correct
    // point upscale cannot reproduce native raster coverage at silhouettes.
    if (NativeFullResDepthReplayReady(frame))
    {
        g_depthProbeLastCopyFrame = frame;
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
    if (g_depthProbeLastCopyFrame == frame) return true;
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
    static ID3D11VertexShader* vs=nullptr;
    static ID3D11PixelShader* ps=nullptr;
    static ID3D11DepthStencilState* depthState=nullptr;
    static ID3D11RasterizerState* raster=nullptr;
    static ID3D11Buffer* constants=nullptr;
    static ID3D11DeviceContext* deferred=nullptr;
    static bool initAttempted=false;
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
    float2 Padding;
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
    int2 xy = clamp(int2(floor(sourcePixel)), int2(0, 0), int2(SourceSize) - 1);
    return lowDepth.Load(int3(xy, 0));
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
    float jitterX=0.0f, jitterY=0.0f;
    if (g_currentWorldJitter.valid && g_currentWorldJitter.frame==frame)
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
        { 0.0f, 0.0f }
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
        g_depthProbeLastCopyFrame=frame;
        ContextLog("*** DEPTH COPYBACK EXECUTED Frame="+std::to_string(frame)+
            " Phase="+std::string(postPhase ? "POST" : "EARLY")+
            " Source="+std::to_string(src.Width)+"x"+std::to_string(src.Height)+
            " Destination="+std::to_string(dst.Width)+"x"+std::to_string(dst.Height)+
            " Jitter={"+std::to_string(jitterX)+","+std::to_string(jitterY)+"}"+
            " Filter=POINT StateRestore=TRUE OriginalDepth="+
            std::to_string(reinterpret_cast<uintptr_t>(g_worldDepthTexture)));
        cmd->Release();
    }
    else ContextLog("*** DEPTH COPYBACK ERROR FinishCommandList HRESULT="+
        std::to_string(static_cast<unsigned int>(hr)));
    dstDSV->Release();
    device->Release();
    return SUCCEEDED(hr);
#endif
}


// ---------------------------------------------------------
// Hybrid native screen-space phase for KEX SSAO / lighting.
//
// Main geometry continues to render at the DLSS render resolution.  Once the
// geometry pass is complete and KEX first asks for its original full-resolution
// depth, seed KEX's original world-color texture from the low-resolution world
// color and let the native screen-space lighting/AO chain run in the exact
// output-resolution coordinate system it was authored for.  At the world->post
// handoff, resolve that native-lit color back to the DLSS render-resolution
// world color before our low-resolution contact/mutant shadows and NGX run.
//
// This avoids trying to make KEX's fixed 2560/1280/640/320/160 screen-space
// chain behave as though it had been authored for an arbitrary NGX render size.
// ---------------------------------------------------------
static uint64_t g_nativeScreenSpacePhaseFrame = UINT64_MAX;
static bool g_nativeScreenSpacePhaseActive = false;

static bool NativeScreenSpacePhaseEnabled()
{
    static int cached = -1;
    if (cached >= 0)
        return cached != 0;

    cached = GetPrivateProfileIntW(
        L"DLSS.Features",
        L"NativeScreenSpacePhase",
        1,
        SSSGetIniPath().c_str()) != 0 ? 1 : 0;

    ContextLog(std::string("*** NATIVE SCREEN SPACE PHASE Enabled=") +
        std::to_string(cached));
    return cached != 0;
}

static bool NativeScreenSpacePhaseActive(uint64_t frame)
{
    return NativeScreenSpacePhaseEnabled() &&
        g_nativeScreenSpacePhaseActive &&
        g_nativeScreenSpacePhaseFrame == frame;
}

struct WorldColorStretchResources
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11PixelShader* aoTransferPS = nullptr;
    ID3D11SamplerState* linearSampler = nullptr;
    ID3D11SamplerState* pointSampler = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11DeviceContext* deferred = nullptr;
    bool attempted = false;
};

static WorldColorStretchResources g_worldColorStretch{};

// Dedicated SRV for KEX's ORIGINAL output-resolution D32.  Do not reuse
// g_worldDepthSRV here: the motion-vector path intentionally makes that SRV
// prefer g_dlssWorldDepthTexture when DLSS is active, which would make both
// sides of the native-screen upscale sample the same low-resolution depth.
static ID3D11ShaderResourceView* g_nativeScreenDepthSRV = nullptr;
static ID3D11Texture2D* g_nativeScreenDepthSRVSource = nullptr;

// V30: Preserve the exact low-resolution world color that NGX would have seen
// and transfer native screen-space processing as scalar AO plus a selective
// chroma residual.  This keeps material hue stable while retaining late native
// decals such as blood that are drawn after the pre-SSAO color snapshot.
//
// V28 foundation: Preserve the exact low-resolution world color that NGX would have seen
// without the native KEX SSAO detour, plus a copy of the native seeded color
// before KEX modifies it.  At resolve time we transfer only the native
// screen-space attenuation back onto the untouched low-res color.  This keeps
// coplanar decals (blood, signs, grates, etc.) out of the low->native->low
// resampling loop that can make them pulse with the 18-phase DLSS jitter.
static ID3D11Texture2D* g_nativeScreenLowBaseTexture = nullptr;
static ID3D11ShaderResourceView* g_nativeScreenLowBaseSRV = nullptr;
static ID3D11Texture2D* g_nativeScreenSeedTexture = nullptr;
static ID3D11ShaderResourceView* g_nativeScreenSeedSRV = nullptr;
static UINT g_nativeScreenLowBaseWidth = 0;
static UINT g_nativeScreenLowBaseHeight = 0;
static DXGI_FORMAT g_nativeScreenLowBaseFormat = DXGI_FORMAT_UNKNOWN;
static UINT g_nativeScreenSeedWidth = 0;
static UINT g_nativeScreenSeedHeight = 0;
static DXGI_FORMAT g_nativeScreenSeedFormat = DXGI_FORMAT_UNKNOWN;

static void ReleaseNativeScreenColorSnapshots()
{
    if (g_nativeScreenLowBaseSRV)
    {
        g_nativeScreenLowBaseSRV->Release();
        g_nativeScreenLowBaseSRV = nullptr;
    }
    if (g_nativeScreenLowBaseTexture)
    {
        g_nativeScreenLowBaseTexture->Release();
        g_nativeScreenLowBaseTexture = nullptr;
    }
    if (g_nativeScreenSeedSRV)
    {
        g_nativeScreenSeedSRV->Release();
        g_nativeScreenSeedSRV = nullptr;
    }
    if (g_nativeScreenSeedTexture)
    {
        g_nativeScreenSeedTexture->Release();
        g_nativeScreenSeedTexture = nullptr;
    }
    g_nativeScreenLowBaseWidth = 0;
    g_nativeScreenLowBaseHeight = 0;
    g_nativeScreenLowBaseFormat = DXGI_FORMAT_UNKNOWN;
    g_nativeScreenSeedWidth = 0;
    g_nativeScreenSeedHeight = 0;
    g_nativeScreenSeedFormat = DXGI_FORMAT_UNKNOWN;
}

static bool EnsureNativeScreenColorSnapshots(
    ID3D11Device* device,
    ID3D11Texture2D* lowResColor,
    ID3D11Texture2D* nativeColor)
{
    if (!device || !lowResColor || !nativeColor)
        return false;

    D3D11_TEXTURE2D_DESC lowDesc{};
    D3D11_TEXTURE2D_DESC nativeDesc{};
    lowResColor->GetDesc(&lowDesc);
    nativeColor->GetDesc(&nativeDesc);

    const bool ready =
        g_nativeScreenLowBaseTexture &&
        g_nativeScreenLowBaseSRV &&
        g_nativeScreenSeedTexture &&
        g_nativeScreenSeedSRV &&
        g_nativeScreenLowBaseWidth == lowDesc.Width &&
        g_nativeScreenLowBaseHeight == lowDesc.Height &&
        g_nativeScreenLowBaseFormat == lowDesc.Format &&
        g_nativeScreenSeedWidth == nativeDesc.Width &&
        g_nativeScreenSeedHeight == nativeDesc.Height &&
        g_nativeScreenSeedFormat == nativeDesc.Format;
    if (ready)
        return true;

    ReleaseNativeScreenColorSnapshots();

    D3D11_TEXTURE2D_DESC snapshot = lowDesc;
    snapshot.MipLevels = 1;
    snapshot.ArraySize = 1;
    snapshot.SampleDesc.Count = 1;
    snapshot.SampleDesc.Quality = 0;
    snapshot.Usage = D3D11_USAGE_DEFAULT;
    snapshot.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    snapshot.CPUAccessFlags = 0;
    snapshot.MiscFlags = 0;

    HRESULT hr = device->CreateTexture2D(
        &snapshot, nullptr, &g_nativeScreenLowBaseTexture);
    if (SUCCEEDED(hr))
        hr = device->CreateShaderResourceView(
            g_nativeScreenLowBaseTexture, nullptr,
            &g_nativeScreenLowBaseSRV);

    if (SUCCEEDED(hr))
    {
        snapshot = nativeDesc;
        snapshot.MipLevels = 1;
        snapshot.ArraySize = 1;
        snapshot.SampleDesc.Count = 1;
        snapshot.SampleDesc.Quality = 0;
        snapshot.Usage = D3D11_USAGE_DEFAULT;
        snapshot.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        snapshot.CPUAccessFlags = 0;
        snapshot.MiscFlags = 0;
        hr = device->CreateTexture2D(
            &snapshot, nullptr, &g_nativeScreenSeedTexture);
    }
    if (SUCCEEDED(hr))
        hr = device->CreateShaderResourceView(
            g_nativeScreenSeedTexture, nullptr,
            &g_nativeScreenSeedSRV);

    if (FAILED(hr) ||
        !g_nativeScreenLowBaseTexture || !g_nativeScreenLowBaseSRV ||
        !g_nativeScreenSeedTexture || !g_nativeScreenSeedSRV)
    {
        ContextLog("*** V28 NATIVE AO SNAPSHOT CREATE FAILED HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        ReleaseNativeScreenColorSnapshots();
        return false;
    }

    g_nativeScreenLowBaseWidth = lowDesc.Width;
    g_nativeScreenLowBaseHeight = lowDesc.Height;
    g_nativeScreenLowBaseFormat = lowDesc.Format;
    g_nativeScreenSeedWidth = nativeDesc.Width;
    g_nativeScreenSeedHeight = nativeDesc.Height;
    g_nativeScreenSeedFormat = nativeDesc.Format;

    ContextLog("*** V28 NATIVE AO SNAPSHOTS CREATED Low=" +
        std::to_string(lowDesc.Width) + "x" + std::to_string(lowDesc.Height) +
        " Native=" + std::to_string(nativeDesc.Width) + "x" +
        std::to_string(nativeDesc.Height));
    return true;
}

static void ReleaseNativeScreenDepthSRV()
{
    if (g_nativeScreenDepthSRV)
    {
        g_nativeScreenDepthSRV->Release();
        g_nativeScreenDepthSRV = nullptr;
    }
    if (g_nativeScreenDepthSRVSource)
    {
        g_nativeScreenDepthSRVSource->Release();
        g_nativeScreenDepthSRVSource = nullptr;
    }
}

static bool EnsureNativeScreenDepthSRV(ID3D11Device* device)
{
    if (!device || !g_worldDepthTexture)
        return false;

    if (g_nativeScreenDepthSRV &&
        g_nativeScreenDepthSRVSource == g_worldDepthTexture)
    {
        return true;
    }

    ReleaseNativeScreenDepthSRV();

    D3D11_TEXTURE2D_DESC desc{};
    g_worldDepthTexture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_R32_TYPELESS ||
        (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
    {
        ContextLog("*** NATIVE SCREEN DEPTH SRV REJECTED Format=" +
            std::to_string(static_cast<unsigned int>(desc.Format)) +
            " Bind=" + std::to_string(desc.BindFlags));
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    const HRESULT hr = device->CreateShaderResourceView(
        g_worldDepthTexture, &srvDesc, &g_nativeScreenDepthSRV);
    if (FAILED(hr) || !g_nativeScreenDepthSRV)
    {
        ContextLog("*** NATIVE SCREEN DEPTH SRV CREATE FAILED HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    g_worldDepthTexture->AddRef();
    g_nativeScreenDepthSRVSource = g_worldDepthTexture;

    ContextLog("*** NATIVE SCREEN DEPTH SRV CREATED Size=" +
        std::to_string(desc.Width) + "x" + std::to_string(desc.Height));
    return true;
}

static bool EnsureWorldColorStretchResources(ID3D11DeviceContext* context)
{
    if (!context)
        return false;

    if (g_worldColorStretch.vs &&
        g_worldColorStretch.ps &&
        g_worldColorStretch.linearSampler &&
        g_worldColorStretch.pointSampler &&
        g_worldColorStretch.raster &&
        g_worldColorStretch.constants &&
        g_worldColorStretch.deferred)
    {
        return true;
    }

    if (g_worldColorStretch.attempted)
        return false;

    g_worldColorStretch.attempted = true;

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
        return false;

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR d3dcompiler_47.dll unavailable");
        device->Release();
        return false;
    }

    auto compile = reinterpret_cast<decltype(&D3DCompile)>(
        GetProcAddress(compiler, "D3DCompile"));
    if (!compile)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR D3DCompile export missing");
        FreeLibrary(compiler);
        device->Release();
        return false;
    }

    const char* vsSource = R"HLSL(
struct VOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VOut main(uint id : SV_VertexID)
{
    VOut o;
    if (id == 0)
    {
        o.position = float4(-1.0,  1.0, 0.0, 1.0);
        o.uv = float2(0.0, 0.0);
    }
    else if (id == 1)
    {
        o.position = float4( 3.0,  1.0, 0.0, 1.0);
        o.uv = float2(2.0, 0.0);
    }
    else
    {
        o.position = float4(-1.0, -3.0, 0.0, 1.0);
        o.uv = float2(0.0, 2.0);
    }
    return o;
}
)HLSL";

    const char* psSource = R"HLSL(
Texture2D<float4> SourceTexture : register(t0);
Texture2D<float> SourceDepth : register(t1);
Texture2D<float> DestinationDepth : register(t2);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

cbuffer StretchConstants : register(b0)
{
    float2 SourceSize;
    float2 DestinationSize;
    float2 SourceJitter;
    float DepthAwareUpsample;
    float DepthThreshold;
    float4 Padding;
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // Normal path: keep the existing smooth linear filter.
    if (DepthAwareUpsample < 0.5)
    {
        return SourceTexture.SampleLevel(LinearClamp, uv, 0.0);
    }

    // Anti-halo path for LOWRES_TO_NATIVE.  The low-resolution world and the
    // native replay depth are already rendered with the SAME raster phase:
    // the native replay viewport scales the low-resolution viewport offset by
    // Output/Render.  Do not add SourceJitter again here; doing so double-jitters
    // the reconstructed color against the replayed depth and makes decals and
    // emissives shimmer as the temporal phase changes.
    //
    // SV_Position addresses destination pixel centres.  Convert to a manual
    // bilinear source-texel coordinate by subtracting 0.5, matching the texel
    // centre convention used by Texture2D::Sample.  Omitting this half-texel
    // term also biases the reconstruction toward the next texel and is most
    // visible near screen edges where clamping magnifies the error.
    float2 sourcePixel =
        position.xy * SourceSize / DestinationSize - 0.5;
    float2 base = floor(sourcePixel);
    float2 fracPart = sourcePixel - base;
    int2 maxSource = int2(SourceSize) - 1;
    int2 rawBase = int2(base);
    // Clamp EACH raw bilinear tap independently.  Deriving p10/p01/p11 from
    // an already-clamped p00 incorrectly pulls texel 1 into the filter at the
    // left/top screen borders, making edge content shimmer more aggressively.
    int2 p00 = clamp(rawBase, int2(0, 0), maxSource);
    int2 p10 = clamp(rawBase + int2(1, 0), int2(0, 0), maxSource);
    int2 p01 = clamp(rawBase + int2(0, 1), int2(0, 0), maxSource);
    int2 p11 = clamp(rawBase + int2(1, 1), int2(0, 0), maxSource);

    float bilinearWeights[4] =
    {
        (1.0 - fracPart.x) * (1.0 - fracPart.y),
        fracPart.x * (1.0 - fracPart.y),
        (1.0 - fracPart.x) * fracPart.y,
        fracPart.x * fracPart.y
    };

    int2 taps[4] = { p00, p10, p01, p11 };
    float dstDepth = DestinationDepth.Load(int3(int2(position.xy), 0));

    // Preserve ordinary bilinear filtering on the SAME surface, but reject
    // taps that belong to a different depth layer.  This is important for
    // coplanar decals: all four taps can legitimately share the table/wall
    // depth even when only some contain blood/signage/emissive color.  A
    // winner-take-all tap selection makes those details pop with TAA jitter.
    float4 accumulated = 0.0;
    float totalWeight = 0.0;
    float bestDepthDelta = 1.0e30;
    float4 nearestDepthColor = SourceTexture.Load(int3(p00, 0));

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float srcDepth = SourceDepth.Load(int3(taps[i], 0));
        float depthDelta = abs(srcDepth - dstDepth);
        float threshold = max(DepthThreshold, max(srcDepth, dstDepth) * 0.00025);

        // Full weight on matching geometry, smoothly falling to zero before a
        // different surface can bleed across the edge.
        float depthWeight = 1.0 - smoothstep(threshold, threshold * 3.0, depthDelta);
        float weight = bilinearWeights[i] * depthWeight;

        float4 color = SourceTexture.Load(int3(taps[i], 0));
        accumulated += color * weight;
        totalWeight += weight;

        if (depthDelta < bestDepthDelta)
        {
            bestDepthDelta = depthDelta;
            nearestDepthColor = color;
        }
    }

    // At silhouettes where all four low-res taps were rejected, use the tap
    // closest in depth rather than pulling color from the opposite surface.
    return totalWeight > 1.0e-5
        ? accumulated / totalWeight
        : nearestDepthColor;
}
)HLSL";

    const char* aoTransferPsSource = R"HLSL(
Texture2D<float4> NativePost : register(t0);
Texture2D<float4> NativeSeed : register(t1);
Texture2D<float4> LowBase : register(t2);
Texture2D<float> NativeDepth : register(t3);
Texture2D<float> LowDepth : register(t4);
Texture2D<float> ViewmodelDepth : register(t5);
SamplerState LinearClamp : register(s0);

cbuffer StretchConstants : register(b0)
{
    // SourceSize = native/output resolution.
    // DestinationSize = low DLSS render resolution.
    float2 SourceSize;
    float2 DestinationSize;
    float2 SourceJitter;
    float DepthAwareUpsample;
    float DepthThreshold;

    // Padding.x = viewmodel mask enabled
    // Padding.y = emissive protection enabled
    // Padding.z = emissive threshold
    // Padding.w = emissive softness
    float4 Padding;
};

float4 TransferAt(float2 nativePixel, float lowDepth)
{
    float2 clampedPixel = clamp(nativePixel, 0.0, SourceSize - 1.0);
    int2 depthPixel = int2(round(clampedPixel));
    float nativeDepth = NativeDepth.Load(int3(depthPixel, 0));

    // Reject transfer across real geometry edges. Coplanar decals intentionally
    // pass this test because they share the receiver's depth.
    float threshold = max(DepthThreshold,
        max(abs(lowDepth), abs(nativeDepth)) * 0.00025);
    if (lowDepth > 0.000001 && lowDepth < 0.999999 &&
        nativeDepth > 0.000001 && nativeDepth < 0.999999 &&
        abs(nativeDepth - lowDepth) > threshold * 3.0)
    {
        return float4(-1.0, 0.0, 0.0, 0.0);
    }

    float2 sampleUV = (clampedPixel + 0.5) / SourceSize;
    float3 seed = NativeSeed.SampleLevel(LinearClamp, sampleUV, 0.0).rgb;
    float3 post = NativePost.SampleLevel(LinearClamp, sampleUV, 0.0).rgb;

    const float3 lumaWeights = float3(0.2126, 0.7152, 0.0722);
    float seedLuma = dot(seed, lumaWeights);
    float postLuma = dot(post, lumaWeights);

    // SSAO is fundamentally scalar attenuation. Estimate that scalar from
    // luminance instead of per-channel RGB so saturated decals cannot turn
    // gray because one of their channels is close to zero.
    float attenuation = 1.0;
    if (seedLuma > 1.0e-4)
        attenuation = saturate(postLuma / seedLuma);

    float3 expected = seed * attenuation;
    float3 residual = post - expected;

    // A pure AO change has almost identical chromaticity before and after the
    // native pass. A late decal/material draw (blood is the key case) changes
    // chromaticity strongly. Transfer only that unexplained color component.
    float seedSum = max(seed.r + seed.g + seed.b, 1.0e-4);
    float postSum = max(post.r + post.g + post.b, 1.0e-4);
    float3 seedChroma = seed / seedSum;
    float3 postChroma = post / postSum;
    float chromaDelta = length(postChroma - seedChroma);

    // Smooth classification avoids a hard threshold flickering at decal edges.
    float residualWeight = smoothstep(0.035, 0.12, chromaDelta);

    // Very dark pixels do not contain reliable chroma information. In that
    // case retain only the scalar AO term.
    residualWeight *= saturate(max(seedLuma, postLuma) * 16.0);

    // Neutral fog/additive scattering can brighten the scene without much
    // chroma change. The old chroma-only residual discarded that contribution.
    // Preserve it when post luminance exceeds the seed; AO is darkening only.
    float brighteningWeight = smoothstep(0.0, 0.015,
        postLuma - seedLuma);
    return float4(attenuation,
        residual * max(residualWeight, brighteningWeight));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    int2 lowPixel = clamp(int2(position.xy), int2(0, 0),
        int2(DestinationSize) - 1);
    float4 base = LowBase.Load(int3(lowPixel, 0));
    float lowDepth = LowDepth.Load(int3(lowPixel, 0));

    // Padding.x is used as the viewmodel-mask enable bit.  The first-person
    // weapon is drawn directly into the preserved low-res base using its
    // private D32.  It must not receive KEX world SSAO or native chroma
    // reconstruction, otherwise the weapon can be darkened/removed by world
    // depth and appear only while intersecting nearby geometry.
    if (Padding.x > 0.5)
    {
        float vmDepth = ViewmodelDepth.Load(int3(lowPixel, 0));
        if (vmDepth > 0.000001 && vmDepth < 0.999999)
            return base;
    }

    // Centre of this low-res pixel expressed in native texel coordinates.
    float2 centre =
        (float2(lowPixel) + 0.5) * SourceSize / DestinationSize - 0.5;
    float2 footprint = SourceSize / DestinationSize;

    // Filter the transferred lighting terms, never the preserved scene color.
    // This keeps decals/textures in LowBase stable while allowing late native
    // color changes (such as blood decals drawn after the AO seed snapshot) to
    // be reconstructed as a chroma residual.
    const float2 offsets[9] =
    {
        float2( 0.00,  0.00),
        float2(-0.30,  0.00),
        float2( 0.30,  0.00),
        float2( 0.00, -0.30),
        float2( 0.00,  0.30),
        float2(-0.25, -0.25),
        float2( 0.25, -0.25),
        float2(-0.25,  0.25),
        float2( 0.25,  0.25)
    };
    const float weights[9] =
    {
        4.0,
        1.5, 1.5, 1.5, 1.5,
        1.0, 1.0, 1.0, 1.0
    };

    float attenuationSum = 0.0;
    float3 residualSum = 0.0;
    float total = 0.0;

    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        float4 transfer = TransferAt(
            centre + offsets[i] * footprint,
            lowDepth);

        if (transfer.x >= 0.0)
        {
            attenuationSum += transfer.x * weights[i];
            residualSum += transfer.yzw * weights[i];
            total += weights[i];
        }
    }

    float attenuation = total > 0.0
        ? attenuationSum / total
        : 1.0;
    float3 residual = total > 0.0
        ? residualSum / total
        : 0.0;

    // V31: Protect emissive pixels from native KEX SSAO.  We classify from
    // LowBase, which is the scene before native AO transfer, so an emitter is
    // not hidden just because AO already darkened NativePost.  Peak channel
    // catches white as well as saturated colored emitters.
    if (Padding.y > 0.5)
    {
        float peak = max(base.r, max(base.g, base.b));
        float emissiveMask = smoothstep(
            Padding.z,
            min(1.0f, Padding.z + max(Padding.w, 0.001f)),
            peak);

        // Keep emissive radiance out of AO darkening while allowing positive
        // scattering over it. Bloom is applied later by KEX.
        attenuation = lerp(attenuation, 1.0f, emissiveMask);
        // Positive scattering may cover an emitter too. Only suppress the
        // darkening component; do not erase bright fog over luminous surfaces.
        residual = max(residual, 0.0f) +
            min(residual, 0.0f) * (1.0f - emissiveMask);
    }

    // Base carries the original low-res material/detail. Scalar AO cannot
    // change its hue. Chroma residual restores only late native color changes.
    float3 result = base.rgb * attenuation + residual;
    return float4(saturate(result), base.a);
}
)HLSL";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* aoTransferBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;

    HRESULT hr = compile(
        vsSource, std::strlen(vsSource), "SS2NativeScreenStretchVS",
        nullptr, nullptr, "main", "vs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errorBlob);

    if (FAILED(hr) && errorBlob)
    {
        ContextLog(std::string("*** NATIVE SCREEN PHASE VS COMPILE ERROR ") +
            std::string(
                static_cast<const char*>(errorBlob->GetBufferPointer()),
                errorBlob->GetBufferSize()));
    }
    if (errorBlob)
    {
        errorBlob->Release();
        errorBlob = nullptr;
    }

    if (SUCCEEDED(hr))
    {
        hr = compile(
            psSource, std::strlen(psSource), "SS2NativeScreenStretchPS",
            nullptr, nullptr, "main", "ps_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errorBlob);
    }

    if (FAILED(hr) && errorBlob)
    {
        ContextLog(std::string("*** NATIVE SCREEN PHASE PS COMPILE ERROR ") +
            std::string(
                static_cast<const char*>(errorBlob->GetBufferPointer()),
                errorBlob->GetBufferSize()));
    }
    if (errorBlob)
    {
        errorBlob->Release();
        errorBlob = nullptr;
    }

    if (SUCCEEDED(hr))
    {
        hr = compile(
            aoTransferPsSource, std::strlen(aoTransferPsSource),
            "SS2NativeScreenAOTransferPS",
            nullptr, nullptr, "main", "ps_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            &aoTransferBlob, &errorBlob);
    }

    if (FAILED(hr) && errorBlob)
    {
        ContextLog(std::string("*** V28 NATIVE AO TRANSFER PS COMPILE ERROR ") +
            std::string(
                static_cast<const char*>(errorBlob->GetBufferPointer()),
                errorBlob->GetBufferSize()));
    }
    if (errorBlob)
    {
        errorBlob->Release();
        errorBlob = nullptr;
    }

    if (SUCCEEDED(hr) && vsBlob && psBlob && aoTransferBlob)
    {
        hr = device->CreateVertexShader(
            vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr,
            &g_worldColorStretch.vs);
        if (SUCCEEDED(hr))
        {
            hr = device->CreatePixelShader(
                psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                &g_worldColorStretch.ps);
        }
        if (SUCCEEDED(hr))
        {
            hr = device->CreatePixelShader(
                aoTransferBlob->GetBufferPointer(),
                aoTransferBlob->GetBufferSize(), nullptr,
                &g_worldColorStretch.aoTransferPS);
        }

        D3D11_SAMPLER_DESC linearSD{};
        linearSD.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        linearSD.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        linearSD.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        linearSD.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        linearSD.MinLOD = 0.0f;
        linearSD.MaxLOD = D3D11_FLOAT32_MAX;
        if (SUCCEEDED(hr))
            hr = device->CreateSamplerState(&linearSD, &g_worldColorStretch.linearSampler);

        D3D11_SAMPLER_DESC pointSD = linearSD;
        pointSD.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (SUCCEEDED(hr))
            hr = device->CreateSamplerState(&pointSD, &g_worldColorStretch.pointSampler);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = FALSE;
        if (SUCCEEDED(hr))
            hr = device->CreateRasterizerState(&rd, &g_worldColorStretch.raster);

        D3D11_BUFFER_DESC cbd{};
        // Three 16-byte HLSL cbuffer registers. Keep this in lockstep with
        // StretchConstantsCPU below.
        cbd.ByteWidth = 48;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (SUCCEEDED(hr))
            hr = device->CreateBuffer(&cbd, nullptr, &g_worldColorStretch.constants);

        if (SUCCEEDED(hr))
            hr = device->CreateDeferredContext(0, &g_worldColorStretch.deferred);
    }

    if (vsBlob) vsBlob->Release();
    if (psBlob) psBlob->Release();
    if (aoTransferBlob) aoTransferBlob->Release();
    FreeLibrary(compiler);
    device->Release();

    if (FAILED(hr) ||
        !g_worldColorStretch.vs ||
        !g_worldColorStretch.ps ||
        !g_worldColorStretch.aoTransferPS ||
        !g_worldColorStretch.linearSampler ||
        !g_worldColorStretch.pointSampler ||
        !g_worldColorStretch.raster ||
        !g_worldColorStretch.constants ||
        !g_worldColorStretch.deferred)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR stretch resources unavailable HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    ContextLog("*** NATIVE SCREEN PHASE stretch shader ready");
    return true;
}

static bool StretchWorldColor(
    ID3D11DeviceContext* immediate,
    ID3D11ShaderResourceView* sourceSRV,
    ID3D11RenderTargetView* destinationRTV,
    UINT destinationWidth,
    UINT destinationHeight,
    const char* label,
    uint64_t frame,
    bool depthAwareUpsample,
    ID3D11ShaderResourceView* sourceDepthSRV,
    ID3D11ShaderResourceView* destinationDepthSRV)
{
    if (!immediate || !sourceSRV || !destinationRTV ||
        destinationWidth == 0 || destinationHeight == 0 ||
        !EnsureWorldColorStretchResources(immediate))
    {
        return false;
    }

    ID3D11Device* device = nullptr;
    immediate->GetDevice(&device);
    if (!device)
        return false;

    ID3D11Resource* sourceResource = nullptr;
    sourceSRV->GetResource(&sourceResource);
    ID3D11Texture2D* sourceTexture = nullptr;
    UINT sourceWidth = destinationWidth;
    UINT sourceHeight = destinationHeight;
    if (sourceResource)
    {
        sourceResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&sourceTexture));
        sourceResource->Release();
    }
    if (sourceTexture)
    {
        D3D11_TEXTURE2D_DESC srcDesc{};
        sourceTexture->GetDesc(&srcDesc);
        sourceWidth = srcDesc.Width;
        sourceHeight = srcDesc.Height;
        sourceTexture->Release();
    }

    ID3D11DeviceContext* dc = g_worldColorStretch.deferred;
    dc->ClearState();

    struct StretchConstantsCPU
    {
        float sourceSize[2];
        float destinationSize[2];
        float sourceJitter[2];
        float depthAwareUpsample;
        float depthThreshold;
        float padding[4];
    } cb{};
    cb.sourceSize[0] = static_cast<float>(sourceWidth);
    cb.sourceSize[1] = static_cast<float>(sourceHeight);
    cb.destinationSize[0] = static_cast<float>(destinationWidth);
    cb.destinationSize[1] = static_cast<float>(destinationHeight);
    cb.depthAwareUpsample = depthAwareUpsample ? 1.0f : 0.0f;
    cb.depthThreshold = 0.0012f;
    // SourceJitter is retained in the cbuffer layout for binary/layout
    // stability, but must remain zero.  The source and native replay depth
    // already share the same jittered viewport phase.
    cb.sourceJitter[0] = 0.0f;
    cb.sourceJitter[1] = 0.0f;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = dc->Map(g_worldColorStretch.constants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        device->Release();
        ContextLog(std::string("*** NATIVE SCREEN PHASE STRETCH FAILED Label=") +
            (label ? label : "?") + " MapConstants HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    dc->Unmap(g_worldColorStretch.constants, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(destinationWidth);
    vp.Height = static_cast<float>(destinationHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    dc->IASetInputLayout(nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_worldColorStretch.vs, nullptr, 0);
    dc->PSSetShader(g_worldColorStretch.ps, nullptr, 0);
    dc->GSSetShader(nullptr, nullptr, 0);
    dc->HSSetShader(nullptr, nullptr, 0);
    dc->DSSetShader(nullptr, nullptr, 0);
    dc->RSSetState(g_worldColorStretch.raster);
    dc->RSSetViewports(1, &vp);
    dc->OMSetRenderTargets(1, &destinationRTV, nullptr);
    dc->PSSetConstantBuffers(0, 1, &g_worldColorStretch.constants);

    ID3D11ShaderResourceView* srvs[3] = { sourceSRV, sourceDepthSRV, destinationDepthSRV };
    dc->PSSetShaderResources(0, 3, srvs);
    ID3D11SamplerState* samplers[2] =
    {
        g_worldColorStretch.linearSampler,
        g_worldColorStretch.pointSampler
    };
    dc->PSSetSamplers(0, 2, samplers);
    dc->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRVs[3] = { nullptr, nullptr, nullptr };
    ID3D11SamplerState* nullSamplers[2] = { nullptr, nullptr };
    dc->PSSetShaderResources(0, 3, nullSRVs);
    dc->PSSetSamplers(0, 2, nullSamplers);
    dc->OMSetRenderTargets(0, nullptr, nullptr);

    ID3D11CommandList* commandList = nullptr;
    hr = dc->FinishCommandList(FALSE, &commandList);
    if (FAILED(hr) || !commandList)
    {
        device->Release();
        ContextLog(std::string("*** NATIVE SCREEN PHASE STRETCH FAILED Label=") +
            (label ? label : "?") + " HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    if (g_originalExecuteCommandList)
        g_originalExecuteCommandList(immediate, commandList, TRUE);
    else
        immediate->ExecuteCommandList(commandList, TRUE);
    commandList->Release();
    device->Release();

    static uint64_t s_stretchLogs = 0;
    if (++s_stretchLogs <= 16 || (s_stretchLogs % 600) == 0)
    {
        ContextLog(std::string("*** NATIVE SCREEN PHASE STRETCH Frame=") +
            std::to_string(frame) + " Label=" + (label ? label : "?") +
            " Destination=" + std::to_string(destinationWidth) + "x" +
            std::to_string(destinationHeight) +
            " Mode=" + (depthAwareUpsample ? std::string("DEPTH_AWARE_PHASE_LOCKED") : std::string("LINEAR")) +
            " NativeDepth=" + std::to_string(reinterpret_cast<uintptr_t>(destinationDepthSRV)));
    }
    return true;
}

static bool TransferNativeScreenOcclusionToLowRes(
    ID3D11DeviceContext* immediate,
    ID3D11ShaderResourceView* nativePostSRV,
    ID3D11ShaderResourceView* nativeSeedSRV,
    ID3D11ShaderResourceView* lowBaseSRV,
    ID3D11ShaderResourceView* nativeDepthSRV,
    ID3D11ShaderResourceView* lowDepthSRV,
    ID3D11ShaderResourceView* viewmodelDepthSRV,
    ID3D11RenderTargetView* lowDestinationRTV,
    UINT nativeWidth,
    UINT nativeHeight,
    UINT lowWidth,
    UINT lowHeight,
    uint64_t frame)
{
    if (!immediate || !nativePostSRV || !nativeSeedSRV || !lowBaseSRV ||
        !nativeDepthSRV || !lowDepthSRV || !lowDestinationRTV ||
        nativeWidth == 0 || nativeHeight == 0 ||
        lowWidth == 0 || lowHeight == 0 ||
        !EnsureWorldColorStretchResources(immediate))
    {
        return false;
    }

    ID3D11DeviceContext* dc = g_worldColorStretch.deferred;
    dc->ClearState();

    struct StretchConstantsCPU
    {
        float sourceSize[2];
        float destinationSize[2];
        float sourceJitter[2];
        float depthAwareUpsample;
        float depthThreshold;
        float padding[4];
    } cb{};
    cb.sourceSize[0] = static_cast<float>(nativeWidth);
    cb.sourceSize[1] = static_cast<float>(nativeHeight);
    cb.destinationSize[0] = static_cast<float>(lowWidth);
    cb.destinationSize[1] = static_cast<float>(lowHeight);
    cb.depthThreshold = 0.0012f;

    // V31: emissive-safe native SSAO transfer.
    SSSLoadConfig();
    cb.padding[0] = viewmodelDepthSRV ? 1.0f : 0.0f;
    cb.padding[1] = g_sssConfig.protectEmissives ? 1.0f : 0.0f;
    cb.padding[2] = g_sssConfig.emissiveThreshold;
    cb.padding[3] = g_sssConfig.emissiveSoftness;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = dc->Map(g_worldColorStretch.constants, 0,
        D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        ContextLog("*** V28 NATIVE AO TRANSFER FAILED MapConstants HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    dc->Unmap(g_worldColorStretch.constants, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(lowWidth);
    vp.Height = static_cast<float>(lowHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    dc->IASetInputLayout(nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_worldColorStretch.vs, nullptr, 0);
    dc->PSSetShader(g_worldColorStretch.aoTransferPS, nullptr, 0);
    dc->GSSetShader(nullptr, nullptr, 0);
    dc->HSSetShader(nullptr, nullptr, 0);
    dc->DSSetShader(nullptr, nullptr, 0);
    dc->RSSetState(g_worldColorStretch.raster);
    dc->RSSetViewports(1, &vp);
    dc->OMSetRenderTargets(1, &lowDestinationRTV, nullptr);
    dc->PSSetConstantBuffers(0, 1, &g_worldColorStretch.constants);

    ID3D11ShaderResourceView* srvs[6] =
    {
        nativePostSRV,
        nativeSeedSRV,
        lowBaseSRV,
        nativeDepthSRV,
        lowDepthSRV,
        viewmodelDepthSRV
    };
    dc->PSSetShaderResources(0, 6, srvs);
    dc->PSSetSamplers(0, 1, &g_worldColorStretch.linearSampler);
    dc->Draw(3, 0);

    ID3D11ShaderResourceView* nullSRVs[6] =
    { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
    ID3D11SamplerState* nullSampler = nullptr;
    ID3D11Buffer* nullCB = nullptr;
    dc->PSSetShaderResources(0, 6, nullSRVs);
    dc->PSSetSamplers(0, 1, &nullSampler);
    dc->PSSetConstantBuffers(0, 1, &nullCB);
    dc->OMSetRenderTargets(0, nullptr, nullptr);

    ID3D11CommandList* commandList = nullptr;
    hr = dc->FinishCommandList(FALSE, &commandList);
    if (FAILED(hr) || !commandList)
    {
        ContextLog("*** V28 NATIVE AO TRANSFER FAILED FinishCommandList HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    if (g_originalExecuteCommandList)
        g_originalExecuteCommandList(immediate, commandList, TRUE);
    else
        immediate->ExecuteCommandList(commandList, TRUE);
    commandList->Release();

    static uint64_t s_transferLogs = 0;
    if (++s_transferLogs <= 16 || (s_transferLogs % 600) == 0)
    {
        ContextLog("*** V30 NATIVE AO+CHROMA TRANSFER Frame=" +
            std::to_string(frame) +
            " Native=" + std::to_string(nativeWidth) + "x" +
            std::to_string(nativeHeight) +
            " Low=" + std::to_string(lowWidth) + "x" +
            std::to_string(lowHeight) +
            " ColorBase=PRESERVED ChromaResidual=1 EmissiveProtect=" +
            std::to_string(g_sssConfig.protectEmissives ? 1 : 0) +
            " EmissiveThreshold=" + std::to_string(g_sssConfig.emissiveThreshold) +
            " EmissiveSoftness=" + std::to_string(g_sssConfig.emissiveSoftness));
    }
    return true;
}

static bool BeginNativeScreenSpacePhase(
    ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!context || !NativeScreenSpacePhaseEnabled())
        return false;

    if (NativeScreenSpacePhaseActive(frame))
        return true;

    if (!g_worldSceneColorTexture ||
        !g_dlssWorldColorSRV ||
        !g_dlssWorldDepthSRV ||
        !NativeFullResDepthReplayReady(frame))
    {
        return false;
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
        return false;

    if (!EnsureNativeScreenDepthSRV(device))
    {
        device->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC nativeDesc{};
    g_worldSceneColorTexture->GetDesc(&nativeDesc);
    if (nativeDesc.Width != DLSSOutputWidth() ||
        nativeDesc.Height != DLSSOutputHeight() ||
        (nativeDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0)
    {
        device->Release();
        return false;
    }

    if (!g_dlssWorldColorTexture ||
        !EnsureNativeScreenColorSnapshots(
            device, g_dlssWorldColorTexture, g_worldSceneColorTexture))
    {
        device->Release();
        return false;
    }

    // Preserve the exact jittered low-res world color before any native
    // screen-space processing touches it.  This is the color NGX should
    // ultimately receive, modulated only by KEX's native AO attenuation.
    context->CopyResource(
        g_nativeScreenLowBaseTexture,
        g_dlssWorldColorTexture);

    ID3D11RenderTargetView* nativeRTV = nullptr;
    const HRESULT hr = device->CreateRenderTargetView(
        g_worldSceneColorTexture, nullptr, &nativeRTV);
    device->Release();
    if (FAILED(hr) || !nativeRTV)
    {
        ContextLog("*** NATIVE SCREEN PHASE ERROR create native world RTV HRESULT=" +
            std::to_string(static_cast<unsigned int>(hr)));
        return false;
    }

    const bool seeded = StretchWorldColor(
        context,
        g_dlssWorldColorSRV,
        nativeRTV,
        nativeDesc.Width,
        nativeDesc.Height,
        "LOWRES_TO_NATIVE",
        frame,
        true,
        g_dlssWorldDepthSRV,
        g_nativeScreenDepthSRV);
    nativeRTV->Release();

    if (!seeded)
        return false;

    // Snapshot the native color BEFORE KEX's SSAO/screen-space chain.  The
    // resolve uses NativePost / NativeSeed only to recover attenuation; it no
    // longer downsamples the scene color itself.
    context->CopyResource(
        g_nativeScreenSeedTexture,
        g_worldSceneColorTexture);

    g_nativeScreenSpacePhaseFrame = frame;
    g_nativeScreenSpacePhaseActive = true;

    ContextLog("*** NATIVE SCREEN PHASE BEGIN Frame=" +
        std::to_string(frame) +
        " Replay=" +
        std::to_string(NativeFullResDepthReplayCountForFrame(frame)) +
        " LowRes=" + std::to_string(DLSSRenderWidth()) + "x" +
        std::to_string(DLSSRenderHeight()) +
        " Native=" + std::to_string(DLSSOutputWidth()) + "x" +
        std::to_string(DLSSOutputHeight()));
    return true;
}

static bool ResolveNativeScreenSpacePhaseToLowRes(
    ID3D11DeviceContext* context,
    uint64_t frame)
{
    if (!NativeScreenSpacePhaseActive(frame))
        return true;

    if (!context || !g_worldSceneColorSRV || !g_dlssWorldColorRTV)
        return false;

    bool resolved = TransferNativeScreenOcclusionToLowRes(
        context,
        g_worldSceneColorSRV,
        g_nativeScreenSeedSRV,
        g_nativeScreenLowBaseSRV,
        g_nativeScreenDepthSRV,
        g_dlssWorldDepthSRV,
        g_viewmodelPrivateDepthFrame == frame
            ? g_viewmodelDepthSRV : nullptr,
        g_dlssWorldColorRTV,
        DLSSOutputWidth(),
        DLSSOutputHeight(),
        DLSSRenderWidth(),
        DLSSRenderHeight(),
        frame);

    // Keep the old full-color resolve only as a safety fallback.  Seeing this
    // log means the blood/decal-preserving AO transfer did not execute.
    if (!resolved)
    {
        ContextLog("*** V28 NATIVE AO TRANSFER FALLBACK Frame=" +
            std::to_string(frame));
        resolved = StretchWorldColor(
            context,
            g_worldSceneColorSRV,
            g_dlssWorldColorRTV,
            DLSSRenderWidth(),
            DLSSRenderHeight(),
            "NATIVE_TO_LOWRES_FALLBACK",
            frame,
            false,
            nullptr,
            nullptr);
    }

    if (resolved)
    {
        ContextLog("*** NATIVE SCREEN PHASE RESOLVE Frame=" +
            std::to_string(frame) +
            " Native=" + std::to_string(DLSSOutputWidth()) + "x" +
            std::to_string(DLSSOutputHeight()) +
            " LowRes=" + std::to_string(DLSSRenderWidth()) + "x" +
            std::to_string(DLSSRenderHeight()) +
            " Mode=AO_PLUS_CHROMA_PRESERVE_BASE");
        g_nativeScreenSpacePhaseActive = false;
    }
    else
    {
        ContextLog("*** NATIVE SCREEN PHASE RESOLVE FAILED Frame=" +
            std::to_string(frame));
    }

    return resolved;
}

static void STDMETHODCALLTYPE HookOMSetRenderTargets(
    ID3D11DeviceContext* context,
    UINT NumViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView)
{
    UpdateCurrentRenderTargets(
        NumViews,
        ppRenderTargetViews,
        pDepthStencilView
    );

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // Refresh the paired KEX world resource on EVERY actual world OM bind.
    // A 2560x1440 RTV alone is insufficient (it can be the backbuffer).
    if (ppRenderTargetViews && NumViews > 0 &&
        CaptureDLSSWorldPairAtOM(context, ppRenderTargetViews[0], pDepthStencilView, "OM"))
    {
        CaptureWorldDepthTargetFromViews(context, ppRenderTargetViews[0], pDepthStencilView);
        EnsureDLSSLowResWorldTargets(context);
    }

    g_candidateBoundAsRTV = false;
    g_candidateRTVSlot = -1;

    if (g_candidateTexture && ppRenderTargetViews)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            if (ViewUsesCandidate(ppRenderTargetViews[i]))
            {
                g_candidateBoundAsRTV = true;
                g_candidateRTVSlot = static_cast<int>(i);

                ContextLog(
                    "*** CANDIDATE bound as RTV *** Frame=" +
                    std::to_string(frame) +
                    " Slot=" +
                    std::to_string(i)
                );
            }
        }
    }

    const bool shouldLog =
        frame >= 2 &&
        frame <= 6;

    if (shouldLog)
    {
        std::ostringstream signature;
        signature << "Views=" << NumViews;

        for (UINT i = 0; i < NumViews; ++i)
        {
            signature << "|";

            if (ppRenderTargetViews)
                signature << ppRenderTargetViews[i];
            else
                signature << "NULLARRAY";
        }

        signature << "|DSV=" << pDepthStencilView;

        std::string currentSignature = signature.str();

        if (g_lastLoggedFrame != frame)
        {
            g_lastLoggedFrame = frame;
            g_lastSignature.clear();

            ContextLog("");
            ContextLog(
                "========== FRAME " +
                std::to_string(frame) +
                " =========="
            );
        }

        if (currentSignature != g_lastSignature)
        {
            g_lastSignature = currentSignature;

            ContextLog(
                "OMSetRenderTargets NumViews=" +
                std::to_string(NumViews)
            );

            if (ppRenderTargetViews)
            {
                for (UINT i = 0; i < NumViews; ++i)
                {
                    ContextLog(
                        "  " +
                        DescribeRTV(
                            ppRenderTargetViews[i],
                            i
                        )
                    );
                }
            }
            else
            {
                ContextLog("  RTV array = NULL");
            }

            ContextLog(
                "  " +
                DescribeDSV(pDepthStencilView)
            );
        }
    }

    if (ppRenderTargetViews)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            RegisterFullResTextureFromView(
                ppRenderTargetViews[i],
                "OMSetRenderTargets RTV"
            );
        }
    }

    ID3D11RenderTargetView*
        redirectedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};

    ID3D11RenderTargetView* const* actualRTVs =
        ppRenderTargetViews;

    ID3D11DepthStencilView* actualDSV =
        pDepthStencilView;

    bool redirectedWorld = false;

    if (g_dlssLowResWorldTargetsReady &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ppRenderTargetViews &&
        NumViews <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            redirectedRTVs[i] =
                ppRenderTargetViews[i];

            if (ViewUsesTexture2D(
                    ppRenderTargetViews[i],
                    g_worldSceneColorTexture))
            {
                redirectedRTVs[i] =
                    g_dlssWorldColorRTV;

                redirectedWorld = true;
            }
        }

        actualRTVs = redirectedRTVs;
    }

    if (g_dlssLowResWorldTargetsReady &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ViewUsesTexture2D(
            pDepthStencilView,
            g_worldDepthTexture))
    {
        actualDSV =
            g_dlssWorldDepthDSV;

        redirectedWorld = true;
    }

    const bool wasLowRes =
        g_dlssLowResWorldTargetBound;

    g_dlssLowResWorldTargetBound =
        redirectedWorld ||
        (NumViews > 0 &&
         ppRenderTargetViews &&
         ViewUsesTexture2D(
             ppRenderTargetViews[0],
             g_dlssWorldColorTexture));

    if (IsDLSSPostProcessFrame() && ppRenderTargetViews &&
        NumViews > 0 &&
        NumViews <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            if (ViewUsesTexture2D(ppRenderTargetViews[i], g_worldSceneColorTexture))
            {
                static unsigned int s_postBindLogCount = 0;
                if (s_postBindLogCount++ < 12)
                    ContextLog("*** DLSS POST HANDOFF ORIGINAL WORLD RTV REQUESTED via=OM Frame=" +
                        std::to_string(frame) + " Slot=" + std::to_string(i));
                break;
            }
        }
    }

    if ((redirectedWorld || wasLowRes ||
         g_dlssLowResWorldTargetBound) &&
        !IsDLSSPostProcessFrame())
    {
        LogDLSSWorldWriteSet(
            frame,
            "OM",
            NumViews,
            ppRenderTargetViews,
            pDepthStencilView,
            0,
            0,
            nullptr);
    }

    DepthProbeDSVBind("OM",pDepthStencilView,actualDSV);
    V19ObserveOMBind(NumViews,ppRenderTargetViews,pDepthStencilView);
    V18TraceOMBind("OM",NumViews,ppRenderTargetViews,pDepthStencilView,
        actualRTVs,actualDSV);
    g_originalOMSetRenderTargets(
        context,
        NumViews,
        actualRTVs,
        actualDSV
    );

    if (IsDLSSPostProcessFrame())
        ProbePostHandoffOMBinding(context, "OM");

    if (g_dlssLowResWorldTargetBound)
    {
        ForceDLSSLowResViewport(
            context
        );
    }
    else if (wasLowRes)
    {
        RestorePreLowResViewport(
            context
        );
    }

    RepairImmediateDrawHooksIfNeeded(
        context,
        "AfterOMSetRenderTargets"
    );
}

static void STDMETHODCALLTYPE HookOMSetRenderTargetsAndUAVs(
    ID3D11DeviceContext* context,
    UINT NumRTVs,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV,
    UINT UAVStartSlot,
    UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts)
{
    UpdateCurrentRenderTargets(
        NumRTVs,
        ppRTVs,
        pDSV
    );

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    // Refresh the paired KEX world resource on EVERY actual world OM bind.
    // A 2560x1440 RTV alone is insufficient (it can be the backbuffer).
    if (ppRTVs && NumRTVs > 0 &&
        CaptureDLSSWorldPairAtOM(context, ppRTVs[0], pDSV, "OM+UAV"))
    {
        CaptureWorldDepthTargetFromViews(context, ppRTVs[0], pDSV);
        EnsureDLSSLowResWorldTargets(context);
    }

    g_candidateBoundAsRTV = false;
    g_candidateRTVSlot = -1;

    if (g_candidateTexture && ppRTVs)
    {
        for (UINT i = 0; i < NumRTVs; ++i)
        {
            if (ViewUsesCandidate(ppRTVs[i]))
            {
                g_candidateBoundAsRTV = true;
                g_candidateRTVSlot = static_cast<int>(i);

                ContextLog(
                    "*** CANDIDATE bound as RTV (OM+UAV call) *** Frame=" +
                    std::to_string(frame) +
                    " Slot=" +
                    std::to_string(i)
                );
            }
        }
    }

    // Only change our tracked UAV state if this call is actually
    // supplying a new UAV set.
    if (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
    {
        bool candidateFoundThisCall = false;
        int candidateSlotThisCall = -1;

        if (g_candidateTexture &&
            ppUAVs &&
            NumUAVs > 0)
        {
            for (UINT i = 0; i < NumUAVs; ++i)
            {
                if (ViewUsesCandidate(ppUAVs[i]))
                {
                    candidateFoundThisCall = true;
                    candidateSlotThisCall =
                        static_cast<int>(UAVStartSlot + i);

                    ContextLog(
                        "*** CANDIDATE bound as OM UAV *** "
                        "Frame=" +
                        std::to_string(frame) +
                        " Slot=" +
                        std::to_string(UAVStartSlot + i)
                    );
                }
            }
        }

        // If the previous candidate slot lies inside the range
        // being replaced by this call, update its state.
        if (g_candidateOMUAVSlot >= 0)
        {
            const UINT oldSlot =
                static_cast<UINT>(g_candidateOMUAVSlot);

            if (oldSlot >= UAVStartSlot &&
                oldSlot < UAVStartSlot + NumUAVs)
            {
                g_candidateBoundAsOMUAV =
                    candidateFoundThisCall;

                g_candidateOMUAVSlot =
                    candidateFoundThisCall
                    ? candidateSlotThisCall
                    : -1;
            }
        }

        if (candidateFoundThisCall)
        {
            g_candidateBoundAsOMUAV = true;
            g_candidateOMUAVSlot =
                candidateSlotThisCall;
        }
    }

    if (frame >= 2 && frame <= 6)
    {
        ContextLog("");
        ContextLog(
            "OMSetRenderTargetsAndUnorderedAccessViews"
        );

        ContextLog(
            "  NumRTVs=" + std::to_string(NumRTVs)
        );

        if (ppRTVs)
        {
            for (UINT i = 0; i < NumRTVs; ++i)
            {
                ContextLog(
                    "  " +
                    DescribeRTV(ppRTVs[i], i)
                );
            }
        }

        ContextLog(
            "  " +
            DescribeDSV(pDSV)
        );

        ContextLog(
            "  UAVStartSlot=" +
            std::to_string(UAVStartSlot)
        );

        ContextLog(
            "  NumUAVs=" +
            std::to_string(NumUAVs)
        );

        if (ppUAVs)
        {
            for (UINT i = 0; i < NumUAVs; ++i)
            {
                ContextLog(
                    "  " +
                    DescribeUAV(
                        ppUAVs[i],
                        UAVStartSlot + i
                    )
                );
            }
        }
    }

    if (ppRTVs)
    {
        for (UINT i = 0; i < NumRTVs; ++i)
        {
            RegisterFullResTextureFromView(
                ppRTVs[i],
                "OMSetRT+UAV RTV"
            );
        }
    }

    if (ppUAVs &&
        NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
    {
        for (UINT i = 0; i < NumUAVs; ++i)
        {
            RegisterFullResTextureFromView(
                ppUAVs[i],
                "OMSetRT+UAV UAV"
            );
        }
    }

    ID3D11RenderTargetView*
        redirectedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};

    ID3D11RenderTargetView* const* actualRTVs =
        ppRTVs;

    ID3D11DepthStencilView* actualDSV =
        pDSV;

    bool redirectedWorld = false;

    if (g_dlssLowResWorldTargetsReady &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ppRTVs &&
        NumRTVs <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumRTVs; ++i)
        {
            redirectedRTVs[i] =
                ppRTVs[i];

            if (ViewUsesTexture2D(
                    ppRTVs[i],
                    g_worldSceneColorTexture))
            {
                redirectedRTVs[i] =
                    g_dlssWorldColorRTV;

                redirectedWorld = true;
            }
        }

        actualRTVs = redirectedRTVs;
    }

    if (g_dlssLowResWorldTargetsReady &&
        g_dlssWorldPairCapturedFrame == frame &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(frame) &&
        ViewUsesTexture2D(
            pDSV,
            g_worldDepthTexture))
    {
        actualDSV =
            g_dlssWorldDepthDSV;

        redirectedWorld = true;
    }

    const bool wasLowRes =
        g_dlssLowResWorldTargetBound;

    g_dlssLowResWorldTargetBound =
        redirectedWorld ||
        (NumRTVs > 0 &&
         ppRTVs &&
         ViewUsesTexture2D(
             ppRTVs[0],
             g_dlssWorldColorTexture));

    if (IsDLSSPostProcessFrame() && ppRTVs &&
        NumRTVs > 0 &&
        NumRTVs <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
    {
        for (UINT i = 0; i < NumRTVs; ++i)
        {
            if (ViewUsesTexture2D(ppRTVs[i], g_worldSceneColorTexture))
            {
                static unsigned int s_postBindLogCount = 0;
                if (s_postBindLogCount++ < 12)
                    ContextLog("*** DLSS POST HANDOFF ORIGINAL WORLD RTV REQUESTED via=OM+UAV Frame=" +
                        std::to_string(frame) + " Slot=" + std::to_string(i));
                break;
            }
        }
    }

    if ((redirectedWorld || wasLowRes ||
         g_dlssLowResWorldTargetBound) &&
        !IsDLSSPostProcessFrame())
    {
        LogDLSSWorldWriteSet(
            frame,
            "OM+UAV",
            NumRTVs,
            ppRTVs,
            pDSV,
            UAVStartSlot,
            NumUAVs,
            ppUAVs);
    }

    DepthProbeDSVBind("OM+UAV",pDSV,actualDSV);
    V19ObserveOMBind(NumRTVs,ppRTVs,pDSV);
    V18TraceOMBind("OM+UAV",NumRTVs,ppRTVs,pDSV,actualRTVs,actualDSV);
    g_originalOMSetRenderTargetsAndUAVs(
        context,
        NumRTVs,
        actualRTVs,
        actualDSV,
        UAVStartSlot,
        NumUAVs,
        ppUAVs,
        pUAVInitialCounts
    );
    TraceRemainingUAVBind(context,"OMSetRT+UAV",UAVStartSlot,NumUAVs,ppUAVs);

    if (IsDLSSPostProcessFrame())
        ProbePostHandoffOMBinding(context, "OM+UAV");

    if (g_dlssLowResWorldTargetBound)
    {
        ForceDLSSLowResViewport(
            context
        );
    }
    else if (wasLowRes)
    {
        RestorePreLowResViewport(
            context
        );
    }

    RepairImmediateDrawHooksIfNeeded(
        context,
        "AfterOMSetRTAndUAV"
    );
}

// One-time GPU readback of actual low-resolution world color immediately
// before NGX. Diagnostic only; never read back in the steady-state path.
static void ProbeDLSSLowResWorldColor(ID3D11DeviceContext* context, uint64_t frame)
{
    static unsigned int probes = 0;
    if (probes >= 3 || !context || !g_dlssWorldColorTexture)
        return;
    ++probes;

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return;

    D3D11_TEXTURE2D_DESC desc{};
    g_dlssWorldColorTexture->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC staging = desc;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging.MiscFlags = 0;

    ID3D11Texture2D* copy = nullptr;
    HRESULT hr = device->CreateTexture2D(&staging, nullptr, &copy);
    device->Release();
    if (FAILED(hr) || !copy)
    {
        ContextLog("*** DLSS LOWRES COLOR PROBE: staging creation failed");
        return;
    }

    context->CopyResource(copy, g_dlssWorldColorTexture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(copy, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr) && mapped.pData)
    {
        unsigned int nonBlack = 0, samples = 0;
        unsigned int minRGB = 255, maxRGB = 0;
        for (UINT y = 0; y < 8; ++y)
        {
            const UINT sy = ((y * 2 + 1) * desc.Height) / 16;
            const auto* row = static_cast<const unsigned char*>(mapped.pData)
                + static_cast<size_t>(sy) * mapped.RowPitch;
            for (UINT x = 0; x < 8; ++x)
            {
                const UINT sx = ((x * 2 + 1) * desc.Width) / 16;
                const auto* rgba = row + static_cast<size_t>(sx) * 4;
                const unsigned int brightness = rgba[0] + rgba[1] + rgba[2];
                if (brightness > 12) ++nonBlack;
                const unsigned int avg = brightness / 3;
                minRGB = (std::min)(minRGB, avg);
                maxRGB = (std::max)(maxRGB, avg);
                ++samples;
            }
        }
        std::ostringstream ss;
        ss << "*** DLSS LOWRES COLOR PROBE Frame=" << frame
           << " NonBlack=" << nonBlack << "/" << samples
           << " MinRGB=" << minRGB << " MaxRGB=" << maxRGB
           << " WorldDrawCalls=" << g_dlssLowResDrawCount;
        ContextLog(ss.str());
        context->Unmap(copy, 0);
    }
    else ContextLog("*** DLSS LOWRES COLOR PROBE: Map failed");
    copy->Release();
}


// Read-only diagnostic: the NGX/motion path executes in the middle of
// KEX's PSSetShaderResources call. Check for unexpected D3D11 state changes.
static void LogDLSSPipelineState(
    ID3D11DeviceContext* context,
    const char* checkpoint,
    uint64_t frame)
{
    if (!SS2HookLoggingEnabled()) return;

    if (!context)
        return;

    // Count only real DLSS handoffs, not startup/menus or unrelated frames.
    // BEFORE_MOTION selects the handoff frame. The three later checkpoints
    // are logged for precisely that selected frame.
    static uint64_t s_selectedFrame = UINT64_MAX;
    static unsigned int s_handoffsCaptured = 0;
    if (std::strcmp(checkpoint, "BEFORE_MOTION") == 0 &&
        s_selectedFrame != frame)
    {
        s_selectedFrame = frame;
        ++s_handoffsCaptured;
        if (s_handoffsCaptured <= 3)
        {
            ContextLog("*** DLSS PIPELINE CHECKPOINT HANDOFF Frame=" +
                std::to_string(frame) + " Index=" +
                std::to_string(s_handoffsCaptured));
        }
    }
    if (s_handoffsCaptured == 0 ||
        s_handoffsCaptured > 3 ||
        s_selectedFrame != frame)
        return;

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    ID3D11Buffer* vsCB = nullptr;
    ID3D11Buffer* psCB = nullptr;
    ID3D11SamplerState* psSampler = nullptr;
    ID3D11ShaderResourceView* psViews[4]{};
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11DepthStencilState* depthState = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology =
        D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset = 0;
    UINT stride = 0, vbOffset = 0;
    UINT stencilRef = 0, sampleMask = 0;
    FLOAT blendFactor[4]{};
    UINT viewportCount = 1;
    D3D11_VIEWPORT viewport{};
    UINT scissorCount = 1;
    D3D11_RECT scissor{};

    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    context->GSGetShader(&gs, nullptr, nullptr);
    context->HSGetShader(&hs, nullptr, nullptr);
    context->DSGetShader(&ds, nullptr, nullptr);
    context->CSGetShader(&cs, nullptr, nullptr);
    context->IAGetInputLayout(&layout);
    context->IAGetPrimitiveTopology(&topology);
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
    context->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
    context->VSGetConstantBuffers(0, 1, &vsCB);
    context->PSGetConstantBuffers(0, 1, &psCB);
    context->PSGetSamplers(0, 1, &psSampler);
    context->PSGetShaderResources(0, 4, psViews);
    context->OMGetRenderTargets(1, &rtv, &dsv);
    context->OMGetBlendState(&blend, blendFactor, &sampleMask);
    context->OMGetDepthStencilState(&depthState, &stencilRef);
    context->RSGetState(&raster);
    context->RSGetViewports(&viewportCount, &viewport);
    context->RSGetScissorRects(&scissorCount, &scissor);

    std::ostringstream ss;
    ss << "*** DLSS PIPELINE STATE"
       << " Frame=" << frame
       << " At=" << checkpoint
       << " VS=" << vs << " PS=" << ps
       << " GS=" << gs << " HS=" << hs
       << " DS=" << ds << " CS=" << cs
       << " Layout=" << layout
       << " Topology=" << static_cast<unsigned int>(topology)
       << " VB0=" << vb << " Stride=" << stride
       << " VBOffset=" << vbOffset
       << " IB=" << ib
       << " IBFormat=" << static_cast<unsigned int>(ibFormat)
       << " VS_CB0=" << vsCB << " PS_CB0=" << psCB
       << " PS_S0=" << psSampler
       << " PS_T0=" << psViews[0]
       << " PS_T1=" << psViews[1]
       << " PS_T2=" << psViews[2]
       << " PS_T3=" << psViews[3]
       << " RTV0=" << rtv << " DSV=" << dsv
       << " Blend=" << blend
       << " DepthState=" << depthState
       << " Raster=" << raster
       << " SampleMask=" << sampleMask
       << " ViewportCount=" << viewportCount;
    if (viewportCount)
        ss << " VP0={" << viewport.TopLeftX << ","
           << viewport.TopLeftY << ","
           << viewport.Width << "," << viewport.Height << "}";
    ss << " ScissorCount=" << scissorCount;
    if (scissorCount)
        ss << " Scissor0={" << scissor.left << ","
           << scissor.top << ","
           << scissor.right << "," << scissor.bottom << "}";
    ContextLog(ss.str());

    if (vs) vs->Release();
    if (ps) ps->Release();
    if (gs) gs->Release();
    if (hs) hs->Release();
    if (ds) ds->Release();
    if (cs) cs->Release();
    if (layout) layout->Release();
    if (vb) vb->Release();
    if (ib) ib->Release();
    if (vsCB) vsCB->Release();
    if (psCB) psCB->Release();
    if (psSampler) psSampler->Release();
    for (auto*& view : psViews)
        if (view) view->Release();
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();
    if (blend) blend->Release();
    if (depthState) depthState->Release();
    if (raster) raster->Release();
}


// V9: read-only, frame-correlated, fixed-screen-region light diagnostic.
// Reference centers are OUTPUT pixels, not the frame's changing brightest pixel.
// No viewport, shader, SRV, RTV, depth or DLSS state is modified.
static uint64_t g_v9FirstFrame=UINT64_MAX;
static uint64_t g_v9LastBloomFrame=UINT64_MAX;
static const uint64_t kV9CaptureFrames=1;
// F9 is polled at Present, then arms the NEXT frame. Never capture an
// already-finished world scene because the key was pressed during Present.
static std::atomic<uint64_t> g_v11CaptureFrame{UINT64_MAX};
static std::atomic<uint32_t> g_v11SavedMask{0};
static std::atomic<unsigned> g_v11CaptureSerial{0};
static bool g_v11PreviousF9Down=false; // accessed only inside Present hook
static constexpr uint32_t kV11World=1u<<0, kV11NGX=1u<<1,
 kV11Copyback=1u<<2, kV11Lighting=1u<<3,
 kV11BloomInput=1u<<4, kV11BloomOutput=1u<<5, kV11Final=1u<<6;
static constexpr uint32_t kV11ExpectedMask=(1u<<7)-1;
// V12: first backbuffer before its draw (bit 7), post draws 1..12 (bits 8..19).
// These are diagnostic outputs; only the original seven stages are required.
static uint64_t g_v12PostFrame=UINT64_MAX;
static unsigned g_v12PostCount=0;
static unsigned g_v12PostSaved=0;
static bool g_v12SawBackbuffer=false;
// V13 A/B state: only two specifically recognized fullscreen Draw calls.
static uint64_t g_v13LastExtractFrame=UINT64_MAX;
static uint64_t g_v13LastCompositeFrame=UINT64_MAX;
static uint64_t g_v13ExtractCount=0;
static uint64_t g_v13CompositeCount=0;
static uint64_t g_v13SubstitutionCount=0;
static uint64_t g_v13Failures=0;
static constexpr uint32_t kV13BloomCompositeInput=1u<<20;

// V15: correlate the world image, bloom extraction and final bloom composite
// by Present frame. Absolute last-operation frames are kept in addition to the
// per-frame booleans so a mismatch log shows exactly which input is older.
struct BloomSyncFrameState
{
    uint64_t frame=UINT64_MAX;
    bool sawDLSSCopyback=false;
    bool sawExtraction=false;
    bool sawV14Start=false;
    bool sawV14Completion=false;
    bool sawComposite=false;
    uintptr_t worldTexture=0;
    uintptr_t extractionTarget=0;
    uintptr_t bloomTexture=0;
};
static BloomSyncFrameState g_bloomSync{};
static uint64_t g_lastDLSSCopybackFrame=UINT64_MAX;
static uint64_t g_lastBloomExtractionFrame=UINT64_MAX;
static uint64_t g_lastV14StartFrame=UINT64_MAX;
static uint64_t g_lastV14CompletedFrame=UINT64_MAX;
static uint64_t g_lastBloomCompositeFrame=UINT64_MAX;
static uint64_t g_bloomUnsyncedCompositeCount=0;
static uint64_t g_bloomUnsyncedSuppressionCount=0;

static void BloomSyncBeginFrame(uint64_t frame)
{
    if(g_bloomSync.frame==frame)return;
    g_bloomSync=BloomSyncFrameState{};
    g_bloomSync.frame=frame;
}

// V16 pipeline trace. Capture state at draw/dispatch boundaries after the
// DLSS result has been copied into KEX's world texture. Keeping this in memory
// avoids changing timing with continuous file I/O. On a miss, the immediately
// preceding synchronized frame and the missed frame are written together.
struct V16BloomPipelineFrame
{
    uint64_t frame=UINT64_MAX;
    std::vector<std::string> events;
    bool overflow=false;
};
static V16BloomPipelineFrame g_v16CurrentTrace{};
static V16BloomPipelineFrame g_v16ReferenceTrace{};
static uint64_t g_v16TraceDumpCount=0;
static uint64_t g_v16TraceSuppressedCount=0;
static constexpr size_t kV16MaxTraceEvents=96;
static constexpr uint64_t kV16MaxTraceDumps=12;

static void V16BloomTracePush(const std::string& line)
{
#if SS2_BLOOM_PIPELINE_TRACE
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(g_v16CurrentTrace.frame!=frame)return;
    if(g_v16CurrentTrace.events.size()>=kV16MaxTraceEvents)
    {
        g_v16CurrentTrace.overflow=true;
        return;
    }
    g_v16CurrentTrace.events.push_back(line);
#else
    (void)line;
#endif
}

static void V16BloomTraceBegin(uint64_t frame)
{
#if SS2_BLOOM_PIPELINE_TRACE
    g_v16CurrentTrace=V16BloomPipelineFrame{};
    g_v16CurrentTrace.frame=frame;
    V16BloomTracePush("Boundary=DLSS_COPYBACK_COMPLETE");
#else
    (void)frame;
#endif
}

static void V16BloomTraceMarker(const char* marker)
{
#if SS2_BLOOM_PIPELINE_TRACE
    V16BloomTracePush(std::string("Marker=")+(marker?marker:"?"));
#else
    (void)marker;
#endif
}

static void V16BloomTraceDraw(ID3D11DeviceContext* ctx,const char* operation,
    UINT64 arg0,UINT64 arg1,INT64 arg2,UINT64 arg3)
{
#if SS2_BLOOM_PIPELINE_TRACE
    if(!ctx||g_v16CurrentTrace.frame!=
       g_frame.load(std::memory_order_relaxed))return;

    ID3D11VertexShader* vs=nullptr;
    ID3D11PixelShader* ps=nullptr;
    ID3D11GeometryShader* gs=nullptr;
    ID3D11HullShader* hs=nullptr;
    ID3D11DomainShader* ds=nullptr;
    ctx->VSGetShader(&vs,nullptr,nullptr);
    ctx->PSGetShader(&ps,nullptr,nullptr);
    ctx->GSGetShader(&gs,nullptr,nullptr);
    ctx->HSGetShader(&hs,nullptr,nullptr);
    ctx->DSGetShader(&ds,nullptr,nullptr);

    D3D11_PRIMITIVE_TOPOLOGY topology=D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ctx->IAGetPrimitiveTopology(&topology);
    ID3D11InputLayout* layout=nullptr;
    ctx->IAGetInputLayout(&layout);

    ID3D11RenderTargetView* rtv=nullptr;
    ID3D11DepthStencilView* dsv=nullptr;
    ctx->OMGetRenderTargets(1,&rtv,&dsv);
    ID3D11Resource* rtResource=nullptr;
    ID3D11Texture2D* rtTexture=nullptr;
    D3D11_TEXTURE2D_DESC rtDesc{};
    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    if(rtv)
    {
        rtv->GetDesc(&rtvDesc);
        rtv->GetResource(&rtResource);
        if(rtResource)rtResource->QueryInterface(__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&rtTexture));
        if(rtTexture)rtTexture->GetDesc(&rtDesc);
    }
    ID3D11Resource* depthResource=nullptr;
    if(dsv)dsv->GetResource(&depthResource);

    UINT viewportCount=1;
    D3D11_VIEWPORT viewport{};
    ctx->RSGetViewports(&viewportCount,&viewport);
    UINT scissorCount=1;
    D3D11_RECT scissor{};
    ctx->RSGetScissorRects(&scissorCount,&scissor);
    ID3D11RasterizerState* raster=nullptr;
    ctx->RSGetState(&raster);
    D3D11_RASTERIZER_DESC rasterDesc{};
    if(raster)raster->GetDesc(&rasterDesc);

    ID3D11BlendState* blend=nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask=0;
    ctx->OMGetBlendState(&blend,blendFactor,&sampleMask);
    ID3D11DepthStencilState* depthState=nullptr;
    UINT stencilRef=0;
    ctx->OMGetDepthStencilState(&depthState,&stencilRef);

    ID3D11ShaderResourceView* srvs[8]{};
    ID3D11Buffer* psCBs[4]{};
    ID3D11SamplerState* samplers[4]{};
    ctx->PSGetShaderResources(0,8,srvs);
    ctx->PSGetConstantBuffers(0,4,psCBs);
    ctx->PSGetSamplers(0,4,samplers);

    std::ostringstream out;
    out<<"Op="<<(operation?operation:"?")
       <<" Args={"<<arg0<<","<<arg1<<","<<arg2<<","<<arg3<<"}"
       <<" Topology="<<static_cast<unsigned>(topology)
       <<" Layout="<<layout
       <<" VS="<<vs<<" PS="<<ps<<" GS="<<gs<<" HS="<<hs<<" DS="<<ds
       <<" RTV={View="<<rtv<<",Resource="<<rtResource
       <<",Size="<<rtDesc.Width<<"x"<<rtDesc.Height
       <<",ResourceFormat="<<static_cast<unsigned>(rtDesc.Format)
       <<",ViewFormat="<<static_cast<unsigned>(rtvDesc.Format)<<"}"
       <<" DSV={View="<<dsv<<",Resource="<<depthResource<<"}"
       <<" VPCount="<<viewportCount;
    if(viewportCount)
        out<<" VP={"<<viewport.TopLeftX<<","<<viewport.TopLeftY<<","
           <<viewport.Width<<","<<viewport.Height<<","<<viewport.MinDepth
           <<","<<viewport.MaxDepth<<"}";
    out<<" ScissorCount="<<scissorCount;
    if(scissorCount)
        out<<" Scissor={"<<scissor.left<<","<<scissor.top<<","
           <<scissor.right<<","<<scissor.bottom<<"}";
    out<<" Raster="<<raster
       <<" ScissorEnable="<<(raster?rasterDesc.ScissorEnable:FALSE)
       <<" Blend="<<blend<<" BlendFactor={"<<blendFactor[0]<<","
       <<blendFactor[1]<<","<<blendFactor[2]<<","<<blendFactor[3]<<"}"
       <<" SampleMask="<<sampleMask<<" DepthState="<<depthState
       <<" StencilRef="<<stencilRef;

    for(UINT i=0;i<8;++i)
    {
        if(!srvs[i])continue;
        ID3D11Resource* resource=nullptr;
        ID3D11Texture2D* texture=nullptr;
        D3D11_TEXTURE2D_DESC desc{};
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
        srvs[i]->GetDesc(&viewDesc);
        srvs[i]->GetResource(&resource);
        if(resource)resource->QueryInterface(__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&texture));
        if(texture)texture->GetDesc(&desc);
        out<<" PS"<<i<<"={View="<<srvs[i]<<",Resource="<<resource
           <<",Size="<<desc.Width<<"x"<<desc.Height
           <<",ResourceFormat="<<static_cast<unsigned>(desc.Format)
           <<",ViewFormat="<<static_cast<unsigned>(viewDesc.Format)<<"}";
        if(texture)texture->Release();
        if(resource)resource->Release();
    }
    for(UINT i=0;i<4;++i)
    {
        if(psCBs[i])out<<" PCB"<<i<<"="<<psCBs[i];
        if(samplers[i])out<<" Samp"<<i<<"="<<samplers[i];
    }
    V16BloomTracePush(out.str());

    for(auto*& v:srvs)if(v)v->Release();
    for(auto*& b:psCBs)if(b)b->Release();
    for(auto*& s:samplers)if(s)s->Release();
    if(depthState)depthState->Release();
    if(blend)blend->Release();
    if(raster)raster->Release();
    if(depthResource)depthResource->Release();
    if(rtTexture)rtTexture->Release();
    if(rtResource)rtResource->Release();
    if(dsv)dsv->Release();
    if(rtv)rtv->Release();
    if(layout)layout->Release();
    if(ds)ds->Release();
    if(hs)hs->Release();
    if(gs)gs->Release();
    if(ps)ps->Release();
    if(vs)vs->Release();
#else
    (void)ctx;(void)operation;(void)arg0;(void)arg1;(void)arg2;(void)arg3;
#endif
}

static void V16BloomTraceDispatch(ID3D11DeviceContext* ctx,UINT x,UINT y,UINT z)
{
#if SS2_BLOOM_PIPELINE_TRACE
    if(!ctx||g_v16CurrentTrace.frame!=
       g_frame.load(std::memory_order_relaxed))return;
    ID3D11ComputeShader* cs=nullptr;
    ID3D11UnorderedAccessView* uavs[4]{};
    ID3D11ShaderResourceView* srvs[4]{};
    ID3D11Buffer* cbs[4]{};
    ctx->CSGetShader(&cs,nullptr,nullptr);
    ctx->CSGetUnorderedAccessViews(0,4,uavs);
    ctx->CSGetShaderResources(0,4,srvs);
    ctx->CSGetConstantBuffers(0,4,cbs);
    std::ostringstream out;
    out<<"Op=Dispatch Groups={"<<x<<","<<y<<","<<z<<"} CS="<<cs;
    for(UINT i=0;i<4;++i)
    {
        if(uavs[i])out<<" UAV"<<i<<"="<<uavs[i];
        if(srvs[i])out<<" CSRV"<<i<<"="<<srvs[i];
        if(cbs[i])out<<" CCB"<<i<<"="<<cbs[i];
    }
    V16BloomTracePush(out.str());
    for(auto*& v:uavs)if(v)v->Release();
    for(auto*& v:srvs)if(v)v->Release();
    for(auto*& b:cbs)if(b)b->Release();
    if(cs)cs->Release();
#else
    (void)ctx;(void)x;(void)y;(void)z;
#endif
}

static void V16BloomTraceComposite(bool unsynced)
{
#if SS2_BLOOM_PIPELINE_TRACE
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(g_v16CurrentTrace.frame!=frame)return;
    V16BloomTraceMarker(unsynced?"FINAL_COMPOSITE_UNSYNCED":
                                  "FINAL_COMPOSITE_SYNCED");
    if(!unsynced)
    {
        g_v16ReferenceTrace=g_v16CurrentTrace;
        return;
    }
    if(g_v16TraceDumpCount>=kV16MaxTraceDumps)
    {
        ++g_v16TraceSuppressedCount;
        if(g_v16TraceSuppressedCount==1||g_v16TraceSuppressedCount%60==0)
            ContextLog("*** V16_BLOOM_PIPELINE_TRACE_SUPPRESSED Frame="+
                std::to_string(frame)+" Count="+
                std::to_string(g_v16TraceSuppressedCount));
        return;
    }
    ++g_v16TraceDumpCount;
    ContextLog("*** V16_BLOOM_PIPELINE_TRACE_BEGIN Dump="+
        std::to_string(g_v16TraceDumpCount)+" ReferenceFrame="+
        std::to_string(g_v16ReferenceTrace.frame)+" MissedFrame="+
        std::to_string(frame)+" ReferenceEvents="+
        std::to_string(g_v16ReferenceTrace.events.size())+" MissedEvents="+
        std::to_string(g_v16CurrentTrace.events.size())+" ReferenceOverflow="+
        std::to_string(g_v16ReferenceTrace.overflow?1:0)+" MissedOverflow="+
        std::to_string(g_v16CurrentTrace.overflow?1:0));
    for(size_t i=0;i<g_v16ReferenceTrace.events.size();++i)
        ContextLog("*** V16_BLOOM_PIPELINE_REF Frame="+
            std::to_string(g_v16ReferenceTrace.frame)+" Seq="+
            std::to_string(i)+" "+g_v16ReferenceTrace.events[i]);
    for(size_t i=0;i<g_v16CurrentTrace.events.size();++i)
        ContextLog("*** V16_BLOOM_PIPELINE_MISS Frame="+
            std::to_string(frame)+" Seq="+std::to_string(i)+" "+
            g_v16CurrentTrace.events[i]);
    ContextLog("*** V16_BLOOM_PIPELINE_TRACE_END Dump="+
        std::to_string(g_v16TraceDumpCount)+" MissedFrame="+
        std::to_string(frame));
#else
    (void)unsynced;
#endif
}

static bool V11CaptureThisFrame()
{
    const uint64_t f=g_v11CaptureFrame.load(std::memory_order_relaxed);
    return f!=UINT64_MAX && g_frame.load(std::memory_order_relaxed)==f;
}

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

static void V19BeginFrame(uint64_t frame)
{
    if (g_v19Viewmodel.frame == frame) return;
    g_v19Viewmodel=V19ViewmodelPhaseState{};
    g_v19Viewmodel.frame=frame;
}

static void V19ObserveOMBind(UINT count,
    ID3D11RenderTargetView* const* requestedRTVs,
    ID3D11DepthStencilView* requestedDSV)
{
#if SS2_VIEWMODEL_DEPTH_ISOLATION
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
    if (g_v19Viewmodel.originalWorldPairBinds >= 2u)
    {
        g_v19Viewmodel.lateWorldPhase=true;
        g_v19Viewmodel.sawDepthDisabledComposite=false;
        g_v19Viewmodel.sawReadOnlyGeometry=false;
        g_v19Viewmodel.sawViewmodelProjection=false;
        g_v19Viewmodel.isolateDepthWritingGeometry=false;
        g_v19Viewmodel.privateDepthCleared=false;
        ContextLog("*** V19_VIEWMODEL_LATE_WORLD_PHASE Frame="+
            std::to_string(frame)+" PairBind="+
            std::to_string(g_v19Viewmodel.originalWorldPairBinds));
    }
#else
    (void)count;(void)requestedRTVs;(void)requestedDSV;
#endif
}

static void V20ObserveProjectionWrite(const float* f, size_t count)
{
#if SS2_VIEWMODEL_DEPTH_ISOLATION
    if (!f || count < 16u) return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);
    if (!g_v19Viewmodel.lateWorldPhase || IsDLSSPostProcessFrame()) return;

    // KEX writes a distinct finite projection for the first-person model.
    // Captured values are approximately near=0.1 and far=20, versus the
    // long-range world projection. Derive the planes rather than matching
    // exact floats so this remains stable across FOV and resolution changes.
    const float a=f[10];
    const float b=f[14];
    const bool perspective=
        std::fabs(f[11]+1.0f)<0.01f && std::fabs(f[15])<0.01f &&
        a < -1.0f && b < 0.0f && std::fabs(a+1.0f)>0.00001f;
    if (!perspective) return;
    const float nearPlane=b/a;
    const float farPlane=b/(a+1.0f);
    if (nearPlane > 0.02f && nearPlane < 0.5f &&
        farPlane > 2.0f && farPlane < 100.0f)
    {
        if (!g_v19Viewmodel.sawViewmodelProjection)
            ContextLog("*** V20_VIEWMODEL_PROJECTION Frame="+
                std::to_string(frame)+" Near="+
                std::to_string(nearPlane)+" Far="+
                std::to_string(farPlane));
        g_v19Viewmodel.sawViewmodelProjection=true;
    }
#else
    (void)f;(void)count;
#endif
}

static void V19ObserveDrawPhase(ID3D11DeviceContext* ctx)
{
#if SS2_VIEWMODEL_DEPTH_ISOLATION
    if (!ctx) return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    V19BeginFrame(frame);
    if (!g_v19Viewmodel.lateWorldPhase || IsDLSSPostProcessFrame()) return;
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
    if (state) state->GetDesc(&desc);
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
#else
    (void)ctx;
#endif
}


// Transfer KEX SSAO while the low-res base is still opaque. Alpha-blended
// late surfaces/fog then blend over the occluded scene, rather than having
// their scattering multiplied by the SSAO factor at the final NGX handoff.
static uint64_t g_nativeAOBeforeTransparencyFrame = UINT64_MAX;
static void ResetNativeAOTransparencyBoundary()
{
    g_nativeAOBeforeTransparencyFrame=UINT64_MAX;
}
static void PrepareNativeAOForTransparency(ID3D11DeviceContext* ctx,
    uint64_t frame)
{
    static const bool enabled = GetPrivateProfileIntW(
        L"DLSS.Features", L"NativeAOBeforeTransparency", 1,
        SSSGetIniPath().c_str()) != 0;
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

static void ReleaseViewmodelLayer()
{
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
        SSSGetIniPath().c_str()) != 0;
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
cbuffer Settings : register(b0) { float4 Jitter; };
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint ow,oh,lw,lh;
    Result.GetDimensions(ow,oh);
    if (id.x>=ow || id.y>=oh) return;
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
    float4 world=World.Load(int3(id.xy,0));
    Result[id.xy]=float4(world.rgb*(1-coverage)+color,world.a);
}
)HLSL";
    ID3DBlob* blob=nullptr;
    if (SUCCEEDED(hr) && !SSSCompileShader(dev,shader,"ViewmodelAfterDLSS",
            "main","cs_5_0",nullptr,&blob)) hr=E_FAIL;
    if (SUCCEEDED(hr)) hr=dev->CreateComputeShader(blob->GetBufferPointer(),
        blob->GetBufferSize(),nullptr,&g_vmCompositeCS);
    if (blob) blob->Release();
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth=16; cb.Usage=D3D11_USAGE_DEFAULT;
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
    if (!ctx || g_vmLayerFrame!=frame || !g_vmCompositeContext ||
        g_viewmodelPrivateDepthFrame!=frame || !ss2ngx::GetOutputSRV()) return nullptr;
    float jitter[4]{};
    GetDLSSViewportJitterForFrame(frame,&jitter[0],&jitter[1]);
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
#if SS2_VIEWMODEL_DEPTH_ISOLATION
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

    ID3D11DepthStencilState* state=nullptr;
    UINT stencilRef=0;
    ctx->OMGetDepthStencilState(&state,&stencilRef);
    D3D11_DEPTH_STENCIL_DESC desc{};
    if (state) state->GetDesc(&desc);
    if (state) state->Release();

    // Once KEX enters its late world phase, read-only depth-tested geometry is
    // primarily decals/late surfaces.  During the native SSAO phase these
    // would otherwise be rasterized at output resolution and then reconstructed
    // back to low resolution, producing jitter-dependent edge flicker. Draw
    // them directly in the original DLSS render space instead.
    const bool lateReadOnlySurface=
        nativePair &&
        g_v19Viewmodel.lateWorldPhase &&
        g_v19Viewmodel.sawDepthDisabledComposite &&
        desc.DepthEnable &&
        desc.DepthWriteMask==D3D11_DEPTH_WRITE_MASK_ZERO &&
        !g_v19Viewmodel.isolateDepthWritingGeometry;

    if (lateReadOnlySurface)
    {
        ID3D11BlendState* blend=nullptr;
        FLOAT blendFactor[4]{};
        UINT sampleMask=0;
        ctx->OMGetBlendState(&blend,blendFactor,&sampleMask);
        D3D11_BLEND_DESC blendDesc{};
        if (blend) blend->GetDesc(&blendDesc);
        if (blend) blend->Release();
        const auto& rt=blendDesc.RenderTarget[0];
        const bool alphaOver = rt.BlendEnable &&
            rt.BlendOp == D3D11_BLEND_OP_ADD &&
            rt.DestBlend == D3D11_BLEND_INV_SRC_ALPHA &&
            (rt.SrcBlend == D3D11_BLEND_SRC_ALPHA ||
             rt.SrcBlend == D3D11_BLEND_ONE);
        if (alphaOver) PrepareNativeAOForTransparency(ctx,frame);
    }

    const bool nativeViewmodel=
        nativePair &&
        g_v19Viewmodel.isolateDepthWritingGeometry;

    const bool lowViewmodel=
        lowPair &&
        g_v19Viewmodel.isolateDepthWritingGeometry;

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
            ContextLog("*** V30_VIEWMODEL_PRIVATE_DEPTH_BEGIN Frame="+
                std::to_string(frame)+
                " WorldOrdinal="+std::to_string(g_dlssLowResDrawCount));
        }
        targetDSV=g_viewmodelDepthDSV;
        scope.viewmodel=true;
    }

    // Only divert when all composite resources are ready. Keep the existing
    // private depth/self-occlusion and classified KEX draw timing.
    if (scope.viewmodel && EnsureViewmodelLayer(ctx))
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
#else
    (void)ctx;
#endif
    return scope;
}

static void V19AfterIndexedDraw(ID3D11DeviceContext* ctx,
    V19ViewmodelDrawScope& scope)
{
#if SS2_VIEWMODEL_DEPTH_ISOLATION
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
#else
    (void)ctx;
#endif
    if (scope.originalDSV) scope.originalDSV->Release();
    if (scope.rtv) scope.rtv->Release();
    scope=V19ViewmodelDrawScope{};
}

static void V18TraceOMBind(const char* via, UINT count,
    ID3D11RenderTargetView* const* requestedRTVs,
    ID3D11DepthStencilView* requestedDSV,
    ID3D11RenderTargetView* const* actualRTVs,
    ID3D11DepthStencilView* actualDSV)
{
#if SS2_VIEWMODEL_DEPTH_TRACE
    if (!V11CaptureThisFrame()) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    ID3D11RenderTargetView* requested0 =
        requestedRTVs && count ? requestedRTVs[0] : nullptr;
    ID3D11RenderTargetView* actual0 =
        actualRTVs && count ? actualRTVs[0] : nullptr;
    std::ostringstream s;
    s << "*** V18_OM_BIND Frame=" << frame
      << " DrawOrdinal=" << g_dlssLowResDrawCount
      << " Via=" << (via ? via : "?")
      << " Count=" << count
      << " RequestedRTV0=" << requested0
      << " ActualRTV0=" << actual0
      << " RequestedDSV=" << requestedDSV
      << " ActualDSV=" << actualDSV
      << " RequestedWorldColor="
      << ViewUsesTexture2D(requested0,g_worldSceneColorTexture)
      << " ActualLowColor="
      << ViewUsesTexture2D(actual0,g_dlssWorldColorTexture)
      << " RequestedWorldDepth="
      << ViewUsesTexture2D(requestedDSV,g_worldDepthTexture)
      << " ActualLowDepth="
      << ViewUsesTexture2D(actualDSV,g_dlssWorldDepthTexture)
      << " Post=" << IsDLSSPostProcessFrame();
    ContextLog(s.str());
#else
    (void)via;(void)count;(void)requestedRTVs;(void)requestedDSV;
    (void)actualRTVs;(void)actualDSV;
#endif
}

static void V18TraceDraw(ID3D11DeviceContext* ctx, const char* operation,
    UINT64 arg0, UINT64 arg1, INT64 arg2, UINT64 arg3)
{
    V19ObserveDrawPhase(ctx);
#if SS2_VIEWMODEL_DEPTH_TRACE
    if (!ctx || !V11CaptureThisFrame()) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    static uint64_t s_frame = UINT64_MAX;
    static unsigned int s_draw = 0;
    if (s_frame != frame) { s_frame=frame; s_draw=0; }
    const unsigned int draw = ++s_draw;
    if (draw > 800u) return;

    ID3D11VertexShader* vs=nullptr;
    ID3D11PixelShader* ps=nullptr;
    ctx->VSGetShader(&vs,nullptr,nullptr);
    ctx->PSGetShader(&ps,nullptr,nullptr);
    ID3D11RenderTargetView* rtv=nullptr;
    ID3D11DepthStencilView* dsv=nullptr;
    ctx->OMGetRenderTargets(1,&rtv,&dsv);
    ID3D11DepthStencilState* depthState=nullptr;
    UINT stencilRef=0;
    ctx->OMGetDepthStencilState(&depthState,&stencilRef);
    D3D11_DEPTH_STENCIL_DESC depth{};
    if (depthState) depthState->GetDesc(&depth);
    ID3D11RasterizerState* rasterState=nullptr;
    ctx->RSGetState(&rasterState);
    D3D11_RASTERIZER_DESC raster{};
    if (rasterState) rasterState->GetDesc(&raster);
    UINT viewportCount=1;
    D3D11_VIEWPORT viewport{};
    ctx->RSGetViewports(&viewportCount,&viewport);
    UINT scissorCount=1;
    D3D11_RECT scissor{};
    ctx->RSGetScissorRects(&scissorCount,&scissor);
    D3D11_PRIMITIVE_TOPOLOGY topology=D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ctx->IAGetPrimitiveTopology(&topology);
    ID3D11Buffer* cbs[4]{};
    ctx->VSGetConstantBuffers(0,4,cbs);

    std::ostringstream s;
    s << "*** V18_VIEWMODEL_DRAW Frame=" << frame
      << " Draw=" << draw
      << " WorldOrdinal=" << g_dlssLowResDrawCount
      << " Type=" << (operation?operation:"?")
      << " Args={" << arg0 << ',' << arg1 << ',' << arg2 << ',' << arg3 << '}'
      << " VS=" << vs << " PS=" << ps
      << " RTV=" << rtv << " DSV=" << dsv
      << " WorldRTV=" << ViewUsesTexture2D(rtv,g_worldSceneColorTexture)
      << " LowRTV=" << ViewUsesTexture2D(rtv,g_dlssWorldColorTexture)
      << " WorldDSV=" << ViewUsesTexture2D(dsv,g_worldDepthTexture)
      << " LowDSV=" << ViewUsesTexture2D(dsv,g_dlssWorldDepthTexture)
      << " Depth={Enable=" << depth.DepthEnable
      << ",Write=" << depth.DepthWriteMask
      << ",Func=" << depth.DepthFunc
      << ",Stencil=" << depth.StencilEnable
      << ",Ref=" << stencilRef << '}'
      << " Viewport={" << (viewportCount?viewport.TopLeftX:0)
      << ',' << (viewportCount?viewport.TopLeftY:0)
      << ',' << (viewportCount?viewport.Width:0)
      << ',' << (viewportCount?viewport.Height:0)
      << ",Min=" << (viewportCount?viewport.MinDepth:0)
      << ",Max=" << (viewportCount?viewport.MaxDepth:0) << '}'
      << " Scissor={" << (scissorCount?scissor.left:0)
      << ',' << (scissorCount?scissor.top:0)
      << ',' << (scissorCount?scissor.right:0)
      << ',' << (scissorCount?scissor.bottom:0) << '}'
      << " Raster={Bias=" << raster.DepthBias
      << ",Slope=" << raster.SlopeScaledDepthBias
      << ",Clip=" << raster.DepthClipEnable << '}'
      << " Topology=" << static_cast<UINT>(topology)
      << " VS_CB={" << cbs[0] << ',' << cbs[1] << ','
      << cbs[2] << ',' << cbs[3] << '}'
      << " Post=" << IsDLSSPostProcessFrame();
    ContextLog(s.str());

    for (auto*& cb:cbs) if (cb) cb->Release();
    if (rasterState) rasterState->Release();
    if (depthState) depthState->Release();
    if (dsv) dsv->Release(); if (rtv) rtv->Release();
    if (ps) ps->Release(); if (vs) vs->Release();
#else
    (void)ctx;(void)operation;(void)arg0;(void)arg1;(void)arg2;(void)arg3;
#endif
}
static bool V11SaveFullImage(ID3D11DeviceContext*, ID3D11Texture2D*,
                             const char*, uint64_t);
static void V9CaptureLightROI(ID3D11DeviceContext* ctx, ID3D11Texture2D* texture,
                              const char* stage)
{
    if(!ctx || !texture || !stage || !V11CaptureThisFrame())return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(g_v9FirstFrame==UINT64_MAX)
    {
        if(std::strcmp(stage,"WORLD_PRE_NGX")!=0)return;
        g_v9FirstFrame=frame;
        ContextLog("*** V9_ROI_BEGIN First="+std::to_string(frame)+
                   " Count=1 CentersOutput={(800,830),(1080,885)} RadiusOutput={200,185} ReadOnly=1 F9=NEXT_FRAME_FULL_IMAGES");
    }
    if(frame<g_v9FirstFrame || frame-g_v9FirstFrame>=kV9CaptureFrames)return;
    D3D11_TEXTURE2D_DESC sd{};texture->GetDesc(&sd);
    if(sd.SampleDesc.Count!=1 || sd.ArraySize!=1 || sd.MipLevels==0 ||
       (sd.Format!=DXGI_FORMAT_R8G8B8A8_UNORM &&
        sd.Format!=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
    {
        ContextLog(std::string("*** V9_ROI_UNSUPPORTED Frame=")+std::to_string(frame)+
           " Stage="+stage+" Format="+std::to_string((unsigned)sd.Format));
        return;
    }
    ID3D11Device* device=nullptr;ctx->GetDevice(&device);if(!device)return;
    V11SaveFullImage(ctx,texture,stage,frame);
    const unsigned centers[2]={800,1080};
    const unsigned centersY[2]={830,885};
    for(unsigned k=0;k<2;++k)
    {
        // Integer output -> source mapping keeps both regions at the same
        // normalized screen location for 1707, 2560 and 1280 width textures.
        const UINT cx=(UINT)((uint64_t)centers[k]*sd.Width/2560);
        const UINT cy=(UINT)((uint64_t)centersY[k]*sd.Height/1440);
        const UINT rx=(UINT)((uint64_t)200*sd.Width/2560);
        const UINT ry=(UINT)((uint64_t)185*sd.Height/1440);
        const UINT left=cx>rx?cx-rx:0, top=cy>ry?cy-ry:0;
        const UINT right=(std::min)(sd.Width,cx+rx+1);
        const UINT bottom=(std::min)(sd.Height,cy+ry+1);
        if(right<=left||bottom<=top)continue;
        D3D11_TEXTURE2D_DESC td=sd;
        td.Width=right-left;td.Height=bottom-top;
        td.MipLevels=1;td.ArraySize=1;
        td.Usage=D3D11_USAGE_STAGING;td.BindFlags=0;td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        td.MiscFlags=0;
        ID3D11Texture2D* staging=nullptr;
        const HRESULT hr=device->CreateTexture2D(&td,nullptr,&staging);
        if(FAILED(hr)||!staging)
        {
            ContextLog(std::string("*** V9_ROI_CREATE_FAIL Frame=")+std::to_string(frame)+
                " Stage="+stage+" HResult="+std::to_string((unsigned)hr));
            continue;
        }
        D3D11_BOX box={left,top,0,right,bottom,1};
        ctx->CopySubresourceRegion(staging,0,0,0,0,texture,0,&box);
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT mapped=ctx->Map(staging,0,D3D11_MAP_READ,0,&m);
        if(SUCCEEDED(mapped))
        {
            const unsigned w=td.Width,h=td.Height;
            double sum=0,whiteWeight=0,brightWeight=0,wx=0,wy=0,bx=0,by=0;
            unsigned whitePixels=0,brightPixels=0,max8=0,peakX=0,peakY=0;
            for(unsigned y=0;y<h;++y)
            {
                const uint8_t* row=(const uint8_t*)m.pData+(size_t)y*m.RowPitch;
                for(unsigned x=0;x<w;++x)
                {
                    const uint8_t* px=row+4*x;
                    const unsigned maxc=(std::max)(px[0],(std::max)(px[1],px[2]));
                    const unsigned minc=(std::min)(px[0],(std::min)(px[1],px[2]));
                    const double lum=(px[0]+px[1]+px[2])/765.0;
                    sum+=lum;
                    if(maxc>max8){max8=maxc;peakX=left+x;peakY=top+y;}
                    if(maxc>=190)
                    {
                        ++brightPixels;const double weight=(maxc-189)/66.0;
                        brightWeight+=weight;bx+=(left+x)*weight;by+=(top+y)*weight;
                    }
                    if(minc>=150)
                    {
                        ++whitePixels;const double weight=(minc-149)/106.0;
                        whiteWeight+=weight;wx+=(left+x)*weight;wy+=(top+y)*weight;
                    }
                }
            }
            ctx->Unmap(staging,0);
            std::ostringstream o;
            o<<"*** V9_ROI Frame="<<frame<<" Stage="<<stage
             <<" Pair="<<(uintptr_t)g_worldSceneColorTexture
             <<" Depth="<<(uintptr_t)g_worldDepthTexture
             <<" Texture="<<(uintptr_t)texture
             <<" Size="<<sd.Width<<"x"<<sd.Height
             <<" Region="<<(k==0?"LEFT_WINDOW_GLOW":"RIGHT_WINDOW_GLOW")
             <<" Rect={"<<left<<","<<top<<","<<right<<","<<bottom<<"}"
             <<" MeanRGB="<<(sum/(w*h))<<" MaxRGB="<<max8
             <<" Bright190="<<brightPixels<<" White150="<<whitePixels
             <<" BrightMass="<<brightWeight<<" WhiteMass="<<whiteWeight
             <<" BrightCenter={"<<(brightWeight?bx/brightWeight:-1)<<","<<(brightWeight?by/brightWeight:-1)<<"}"
             <<" WhiteCenter={"<<(whiteWeight?wx/whiteWeight:-1)<<","<<(whiteWeight?wy/whiteWeight:-1)<<"}"
             <<" Peak={"<<peakX<<","<<peakY<<"}";
            ContextLog(o.str());
        }
        else ContextLog(std::string("*** V9_ROI_MAP_FAIL Frame=")+std::to_string(frame)+
            " Stage="+stage+" HResult="+std::to_string((unsigned)mapped));
        staging->Release();
    }
    device->Release();
}


// V11: Full-frame readback of ONE F9-triggered frame; no pipeline mutations.
// All files from a capture share a capture serial and g_frame number.
static uint32_t V11StageBit(const char* stage)
{
    if(!stage)return 0;
    if(std::strcmp(stage,"WORLD_PRE_NGX")==0)return kV11World;
    if(std::strcmp(stage,"NGX_OUTPUT")==0)return kV11NGX;
    if(std::strcmp(stage,"CURRENT_WORLD_COPYBACK")==0)return kV11Copyback;
    if(std::strcmp(stage,"LIGHTING_SNORM")==0)return kV11Lighting;
    if(std::strcmp(stage,"BLOOM_WORLD_INPUT")==0)return kV11BloomInput;
    if(std::strcmp(stage,"BLOOM_EXTRACT_OUTPUT")==0)return kV11BloomOutput;
    if(std::strcmp(stage,"FINAL_BACKBUFFER")==0)return kV11Final;
    if(std::strcmp(stage,"BLOOM_COMPOSITE_INPUT")==0)return kV13BloomCompositeInput;
    if(std::strcmp(stage,"POST_BEFORE_FIRST")==0)return 1u<<7;
    if(std::strncmp(stage,"POST_PASS_",10)==0)
    {
        const int n=std::atoi(stage+10);
        if(n>=1 && n<=12)return 1u<<(7+n);
    }
    return 0;
}
static std::string V11OutputPrefix(uint64_t frame)
{
    HMODULE module=nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(&V11StageBit),&module);
    char name[MAX_PATH]{};
    if(!module||!GetModuleFileNameA(module,name,MAX_PATH))return std::string();
    std::string path(name);
    const auto slash=path.find_last_of("\\/");
    if(slash!=std::string::npos)path.resize(slash+1);
    else path.clear();
    return path+"SS2_V13_C"+
        std::to_string(g_v11CaptureSerial.load(std::memory_order_relaxed))+
        "_F"+std::to_string(frame)+"_";
}
static bool V11SaveFullImage(ID3D11DeviceContext* ctx,ID3D11Texture2D* tex,
                             const char* stage,uint64_t frame)
{
    if (!SS2PPMCaptureEnabled()) return false;
    const uint32_t bit=V11StageBit(stage);
    if(!ctx||!tex||!bit||!V11CaptureThisFrame()||
       (g_v11SavedMask.load(std::memory_order_relaxed)&bit))return false;
    D3D11_TEXTURE2D_DESC sd{};tex->GetDesc(&sd);
    const bool snorm=sd.Format==DXGI_FORMAT_R8G8B8A8_SNORM;
    if(!snorm&&sd.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&
       sd.Format!=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
    {
        ContextLog("*** V11_CAPTURE_UNSUPPORTED Frame="+std::to_string(frame)+
                   " Stage="+stage+" Format="+std::to_string((unsigned)sd.Format));
        return false;
    }
    if(sd.SampleDesc.Count!=1||sd.ArraySize!=1||sd.Width==0||sd.Height==0)
    {
        ContextLog("*** V11_CAPTURE_UNSUPPORTED_LAYOUT Frame="+std::to_string(frame)+
                   " Stage="+stage);
        return false;
    }
    ID3D11Device* device=nullptr;ctx->GetDevice(&device);if(!device)return false;
    D3D11_TEXTURE2D_DESC td=sd;
    td.MipLevels=1;td.ArraySize=1;td.Usage=D3D11_USAGE_STAGING;
    td.BindFlags=0;td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;td.MiscFlags=0;
    ID3D11Texture2D* staging=nullptr;
    HRESULT hr=device->CreateTexture2D(&td,nullptr,&staging);
    device->Release();
    if(FAILED(hr)||!staging)
    {
        ContextLog("*** V11_CAPTURE_STAGING_FAIL Frame="+std::to_string(frame)+
                   " Stage="+stage+" HRESULT="+std::to_string((unsigned)hr));
        return false;
    }
    const D3D11_BOX region={0,0,0,sd.Width,sd.Height,1};
    ctx->CopySubresourceRegion(staging,0,0,0,0,tex,0,&region);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr=ctx->Map(staging,0,D3D11_MAP_READ,0,&mapped);
    bool saved=false;
    if(SUCCEEDED(hr)&&mapped.pData)
    {
        const std::string path=V11OutputPrefix(frame)+stage+".ppm";
        std::ofstream file(path,std::ios::binary);
        if(file)
        {
            file<<"P6\n"<<td.Width<<" "<<td.Height<<"\n255\n";
            std::vector<uint8_t> rgb((size_t)td.Width*3);
            for(UINT y=0;y<td.Height;++y)
            {
                const uint8_t* row=(const uint8_t*)mapped.pData+(size_t)y*mapped.RowPitch;
                for(UINT x=0;x<td.Width;++x)
                {
                    if(snorm)
                    {
                        // Signed-normalized RGB -> 8-bit visualization.
                        // 0.0 SNORM maps to 128; compare to baseline visually.
                        const int8_t* pixel=(const int8_t*)(row+4*x);
                        for(unsigned c=0;c<3;++c)rgb[3*x+c]=(uint8_t)((int)pixel[c]+128);
                    }
                    else
                    {
                        rgb[3*x]=row[4*x];
                        rgb[3*x+1]=row[4*x+1];
                        rgb[3*x+2]=row[4*x+2];
                    }
                }
                file.write((const char*)rgb.data(),(std::streamsize)rgb.size());
                if(!file)break;
            }
            file.close();
            saved=file.good();
            if(saved)
            {
                g_v11SavedMask.fetch_or(bit,std::memory_order_relaxed);
                ContextLog("*** V11_CAPTURE_SAVED Frame="+std::to_string(frame)+
                    " Stage="+stage+" Resource="+std::to_string((uintptr_t)tex)+
                    " Size="+std::to_string(sd.Width)+"x"+std::to_string(sd.Height)+
                    " Format="+std::to_string((unsigned)sd.Format)+
                    " File="+path);
            }
            else ContextLog("*** V11_CAPTURE_WRITE_FAIL Frame="+std::to_string(frame)+
                            " Stage="+stage+" File="+path);
        }
        else ContextLog("*** V11_CAPTURE_OPEN_FAIL Frame="+std::to_string(frame)+
                        " Stage="+stage+" File="+path);
        ctx->Unmap(staging,0);
    }
    else ContextLog("*** V11_CAPTURE_MAP_FAIL Frame="+std::to_string(frame)+
                    " Stage="+stage+" HRESULT="+std::to_string((unsigned)hr));
    staging->Release();
    return saved;
}

// Capture real rasterized lighting after its first producer draw, rather than
// relying on V10's late-initialized V9 clock or a possibly stale UAV flag.
static void V11CaptureLightingProducer(ID3D11DeviceContext* ctx)
{
    if (!ctx || IsDLSSPostProcessFrame()) return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    const bool v11Wanted = V11CaptureThisFrame() &&
        !(g_v11SavedMask.load(std::memory_order_relaxed)&kV11Lighting);
    const bool lightProbeWanted =
        MutantLightProbe::NeedsLightingProducer(frame);
    if (!v11Wanted && !lightProbeWanted) return;
    if (!g_candidateTexture)
    {
        if (lightProbeWanted)
            MutantLightProbe::NoteLightingDraw(false, false, false);
        return;
    }
    ID3D11RenderTargetView* rtvs[4]{};
    ID3D11DepthStencilView* dsv=nullptr;
    ID3D11UnorderedAccessView* uav=nullptr;
    ctx->OMGetRenderTargetsAndUnorderedAccessViews(4,rtvs,&dsv,4,1,&uav);
    bool matches=uav&&ViewUsesCandidate(uav);
    const bool uavMatches = matches;
    ID3D11ShaderResourceView* depthSRV=nullptr;
    if(matches)ctx->PSGetShaderResources(0,1,&depthSRV);
    matches=matches&&depthSRV&&g_worldDepthTexture&&
        ViewUsesTexture2D(depthSRV,g_worldDepthTexture);
    if (lightProbeWanted)
        MutantLightProbe::NoteLightingDraw(true, uavMatches, matches);
    if(depthSRV)depthSRV->Release();
    if(uav)uav->Release();
    if(dsv)dsv->Release();
    for(auto* rtv:rtvs)if(rtv)rtv->Release();
    if(matches)
    {
        if (lightProbeWanted)
            MutantLightProbe::ObserveLightingProducer(ctx, frame);
        if (v11Wanted)
        {
            ContextLog("*** V11_LIGHTING_PRODUCER Frame="+std::to_string(frame)+
                       " OriginalDepthPS0=1 UAVSlot4=1 Post=0");
            V11SaveFullImage(ctx,g_candidateTexture,"LIGHTING_SNORM",frame);
        }
    }
}

// The V11 PS-t0 / OM-u4 signature missed all 39 draws in the supplied probe.
// Observe a real candidate writer instead, after its draw/dispatch, while
// the engine's shaders and resources are still bound. Validate the actual
// bound UAV because the hook's cached flag can outlive a binding change.
static void ProbeCandidateWriter(ID3D11DeviceContext* ctx, bool compute)
{
    if (!ctx || !g_candidateTexture || g_insideSSSRecording) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (!MutantLightProbe::NeedsLightingProducer(frame)) return;
    bool valid = false;
    const int uavSlot = compute ? g_candidateCSUAVSlot : g_candidateOMUAVSlot;
    if (uavSlot >= 0 &&
        uavSlot < static_cast<int>(D3D11_PS_CS_UAV_REGISTER_COUNT))
    {
        ID3D11UnorderedAccessView* uav = nullptr;
        if (compute)
            ctx->CSGetUnorderedAccessViews(static_cast<UINT>(uavSlot), 1, &uav);
        else
            ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr,
                nullptr, static_cast<UINT>(uavSlot), 1, &uav);
        valid = uav && ViewUsesCandidate(uav);
        if (uav) uav->Release();
    }
    if (!compute && !valid && g_candidateRTVSlot >= 0 &&
        g_candidateRTVSlot < static_cast<int>(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT))
    {
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT,
            rtvs, nullptr);
        valid = rtvs[g_candidateRTVSlot] &&
            ViewUsesCandidate(rtvs[g_candidateRTVSlot]);
        for (auto*& rtv : rtvs) if (rtv) rtv->Release();
    }
    if (valid) MutantLightProbe::ObserveLightingProducer(ctx, frame);
}


#include "Debanding.h"
static Debanding g_debanding;
static DebandingConfig g_debandingConfig;
static void ApplyDebandingAtPresent(IDXGISwapChain* chain)
{
    static bool loaded=false;
    if(!loaded)
    {
        const auto path=SSSGetIniPath();
        if(GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES)return;
        loaded=true;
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
        const bool previous=g_insideSSSRecording;g_insideSSSRecording=true;
        success=g_debanding.Execute(ctx,target,g_debandingConfig,&SSSCompileShader,g_originalExecuteCommandList);
        g_insideSSSRecording=previous;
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
void ContextHookV11OnPresent(IDXGISwapChain* chain,uint64_t nextFrame)
{
    ApplyDebandingAtPresent(chain);
    ActorOffscreenPoseProbe::FinishIfDue();
    const uint64_t finished=g_frame.load(std::memory_order_relaxed);
    const uint64_t wanted=g_v11CaptureFrame.load(std::memory_order_relaxed);
    if(wanted!=UINT64_MAX&&finished==wanted)
    {
        if(chain)
        {
            ID3D11Texture2D* buffer=nullptr;
            if(SUCCEEDED(chain->GetBuffer(0,__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&buffer)))&&buffer)
            {
                ID3D11Device* device=nullptr;
                if(SUCCEEDED(chain->GetDevice(__uuidof(ID3D11Device),
                    reinterpret_cast<void**>(&device)))&&device)
                {
                    ID3D11DeviceContext* ctx=nullptr;
                    device->GetImmediateContext(&ctx);
                    if(ctx)
                    {
                        V11SaveFullImage(ctx,buffer,"FINAL_BACKBUFFER",finished);
                        ctx->Release();
                    }
                    device->Release();
                }
                buffer->Release();
            }
        }
        const uint32_t found=g_v11SavedMask.load(std::memory_order_relaxed);
        const char* names[7]={"WORLD_PRE_NGX","NGX_OUTPUT","CURRENT_WORLD_COPYBACK",
            "LIGHTING_SNORM","BLOOM_WORLD_INPUT","BLOOM_EXTRACT_OUTPUT",
            "FINAL_BACKBUFFER"};
        const std::string manifest=V11OutputPrefix(finished)+"MANIFEST.txt";
        std::ofstream m;
        if (SS2PPMCaptureEnabled())
            m.open(manifest,std::ios::binary);
        if(m)m<<"V13 F9 bloom-input A/B capture mode=0\nFrame="<<finished
            <<"\nSerial="<<g_v11CaptureSerial.load(std::memory_order_relaxed)
            <<"\nMask="<<found<<" ExpectedMask="<<kV11ExpectedMask
            <<"\nWorldPair="<<(uintptr_t)g_worldSceneColorTexture
            <<"\nNativeWorld="<<(uintptr_t)g_dlssWorldColorTexture<<"\n";
        for(unsigned i=0;i<7;++i)
        {
            const bool ok=(found&(1u<<i))!=0;
            ContextLog("*** V11_CAPTURE_STAGE_RESULT Frame="+std::to_string(finished)+
                " Stage="+names[i]+" Saved="+std::to_string(ok?1:0));
            if(m)m<<names[i]<<"="<<(ok?"SAVED":"MISSING")<<"\n";
        }
        if(m)
            m<<"POST_FULLRES_DRAWS="<<g_v12PostCount
             <<"\nPOST_IMAGES_SAVED="<<g_v12PostSaved
             <<"\nPOST_BEFORE_BACKBUFFER="<<(g_v12SawBackbuffer?1:0)
             <<"\n";
        if(m)m<<"V13_MODE="<<SS2_V13_BLOOM_MODE
               <<"\nBLOOM_COMPOSITE_INPUT="
               <<((found&kV13BloomCompositeInput)?"SAVED":"MISSING")
               <<"\nEXTRACT_MATCHES="<<g_v13ExtractCount
               <<"\nCOMPOSITE_MATCHES="<<g_v13CompositeCount
               <<"\nSUBSTITUTIONS="<<g_v13SubstitutionCount
               <<"\nINTERVENTION_FAILURES="<<g_v13Failures<<"\n";
        ContextLog("*** V13_BLOOM_SUMMARY Frame="+std::to_string(finished)+
          " Mode="+std::to_string(SS2_V13_BLOOM_MODE)+
          " ExtractMatches="+std::to_string(g_v13ExtractCount)+
          " CompositeMatches="+std::to_string(g_v13CompositeCount)+
          " Substitutions="+std::to_string(g_v13SubstitutionCount)+
          " Failures="+std::to_string(g_v13Failures)+
          " CompositeImage="+std::to_string((found&kV13BloomCompositeInput)?1:0));
        ContextLog("*** V12_POST_SUMMARY Frame="+std::to_string(finished)+
            " FullResDraws="+std::to_string(g_v12PostCount)+
            " ImagesSaved="+std::to_string(g_v12PostSaved)+
            " FirstBackbufferSeen="+std::to_string(g_v12SawBackbuffer?1:0)+
            " LightingSaved="+std::to_string((found&kV11Lighting)?1:0));
        if(m)m.close();
        ContextLog("*** V13_CAPTURE_COMPLETE Frame="+std::to_string(finished)+
            " Mask="+std::to_string(found)+" Expected="+
            std::to_string(kV11ExpectedMask)+" Manifest="+manifest);
        g_v11CaptureFrame.store(UINT64_MAX,std::memory_order_relaxed);
        g_v9FirstFrame=UINT64_MAX;
    }
    else if(wanted!=UINT64_MAX&&finished>wanted)
    {
        ContextLog("*** V11_CAPTURE_MISSED_FRAME Wanted="+std::to_string(wanted)+
                   " Finished="+std::to_string(finished));
        g_v11CaptureFrame.store(UINT64_MAX,std::memory_order_relaxed);
        g_v9FirstFrame=UINT64_MAX;
    }
    const bool f9Down=(GetAsyncKeyState(VK_F9)&0x8000)!=0;
    if(f9Down&&!g_v11PreviousF9Down&&
       g_v11CaptureFrame.load(std::memory_order_relaxed)==UINT64_MAX)
    {
        const unsigned serial=g_v11CaptureSerial.fetch_add(1,
            std::memory_order_relaxed)+1;
        g_v11SavedMask.store(0,std::memory_order_relaxed);
        g_v9FirstFrame=nextFrame;
        g_v9LastBloomFrame=UINT64_MAX;
        g_v11CaptureFrame.store(nextFrame,std::memory_order_relaxed);
        ContextLog("*** V13_F9_ARMED Capture="+std::to_string(serial)+
            " NextFrame="+std::to_string(nextFrame)+
            " PreviousFinished="+std::to_string(finished)+
            " KeyEdge=1 ReadOnly=1 FullFrame=1");
    }
    g_v11PreviousF9Down=f9Down;
}

// Called only from HookDraw. Retains a reference to the bloom target for the
// AFTER snapshot; releases all context getter references before the real draw.
static bool V9BloomBefore(ID3D11DeviceContext* ctx,ID3D11Texture2D** outTarget)
{
    *outTarget=nullptr;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(!ctx||g_v9FirstFrame==UINT64_MAX||frame<g_v9FirstFrame||
       frame-g_v9FirstFrame>=kV9CaptureFrames||g_v9LastBloomFrame==frame)return false;
    ID3D11RenderTargetView* rtv=nullptr;
    ID3D11ShaderResourceView* srv=nullptr;
    ctx->OMGetRenderTargets(1,&rtv,nullptr);
    ctx->PSGetShaderResources(0,1,&srv);
    ID3D11Texture2D* dst=nullptr;
    ID3D11Texture2D* src=nullptr;
    if(rtv)
    {
        ID3D11Resource* r=nullptr;rtv->GetResource(&r);
        if(r){r->QueryInterface(__uuidof(ID3D11Texture2D),(void**)&dst);r->Release();}
    }
    if(srv)
    {
        ID3D11Resource* r=nullptr;srv->GetResource(&r);
        if(r){r->QueryInterface(__uuidof(ID3D11Texture2D),(void**)&src);r->Release();}
    }
    bool match=false;
    if(src&&dst&&src==g_worldSceneColorTexture)
    {
        D3D11_TEXTURE2D_DESC a{},b{};src->GetDesc(&a);dst->GetDesc(&b);
        match=a.Width==DLSSOutputWidth()&&a.Height==DLSSOutputHeight()&&
            b.Width==DLSSBloomWidth()&&b.Height==DLSSBloomHeight()&&
              b.Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        if(match)
        {
            g_v9LastBloomFrame=frame;
            V9CaptureLightROI(ctx,src,"BLOOM_WORLD_INPUT");
            *outTarget=dst;dst=nullptr;
        }
    }
    if(src)src->Release();if(dst)dst->Release();
    if(srv)srv->Release();if(rtv)rtv->Release();
    return match;
}

static void STDMETHODCALLTYPE HookPSSetShaderResources(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumViews,
    ID3D11ShaderResourceView* const* ppShaderResourceViews)
{
    // NGX itself issues D3D11 resource-binding calls while evaluating.
    // Bypass all substitution/diagnostic logic for those recursive calls.
    static thread_local bool s_insideNGXEvaluation = false;

    if (s_insideNGXEvaluation)
    {
        g_originalPSSetShaderResources(
            context,
            StartSlot,
            NumViews,
            ppShaderResourceViews
        );

        return;
    }

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    bool consumesWorldSceneColor = false;
    bool consumesOriginalWorldDepth = false;

    if (ppShaderResourceViews)
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            if (ViewUsesCandidate(ppShaderResourceViews[i]))
            {
                std::ostringstream ss;

                ss
                    << "*** CANDIDATE bound as PS SRV ***"
                    << " Frame=" << frame
                    << " Slot=" << (StartSlot + i);

                ContextLog(ss.str());
            }

            if (ViewUsesWorldSceneColor(
                    ppShaderResourceViews[i]))
            {
                consumesWorldSceneColor = true;
            }
            if (ViewUsesTexture2D(ppShaderResourceViews[i],
                                  g_worldDepthTexture))
            {
                consumesOriginalWorldDepth = true;
                if (IsDLSSPostProcessFrame())
                {
                    static unsigned int s_depthReadLogCount = 0;
                    if (s_depthReadLogCount++ < 12)
                        ContextLog("*** DLSS POST HANDOFF ORIGINAL WORLD DEPTH SAMPLED Frame=" +
                            std::to_string(frame) + " Slot=" +
                            std::to_string(StartSlot + i));
                }
            }

            RegisterFullResTextureFromView(
                ppShaderResourceViews[i],
                "PS"
            );
        }
    }

    DepthProbeSRVBind("PS",StartSlot,NumViews,ppShaderResourceViews);

    // KEX's SSAO/lighting chain is authored in output-resolution screen space.
    // Once geometry is complete, seed the original native world color and stop
    // redirecting native screen-space passes into the arbitrary NGX render size.
    if (consumesOriginalWorldDepth &&
        !IsDLSSPostProcessFrame() &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        !NativeScreenSpacePhaseActive(frame))
    {
        const bool beganNativeScreenPhase =
            BeginNativeScreenSpacePhase(context, frame);

        static uint64_t s_nativePhaseTriggerLogs = 0;
        if (++s_nativePhaseTriggerLogs <= 12 ||
            (s_nativePhaseTriggerLogs % 600) == 0)
        {
            ContextLog("*** SSAO NATIVE SCREEN PHASE TRIGGER Frame=" +
                std::to_string(frame) +
                " Began=" + std::to_string(beganNativeScreenPhase ? 1 : 0) +
                " Replay=" +
                std::to_string(NativeFullResDepthReplayCountForFrame(frame)));
        }
    }

    // KEX reconstructs a full-resolution screen-space auxiliary/normal buffer
    // during the lighting phase by sampling the ORIGINAL output-resolution
    // depth SRV. In native-low-res mode that texture is otherwise still clear
    // (1.0) because geometry was redirected to g_dlssWorldDepthTexture.
    // Restore it immediately before the first such read. This must happen
    // before the real PSSetShaderResources call so that the consumer sees the
    // current frame's depth on its very first draw.
    if (consumesOriginalWorldDepth &&
        !IsDLSSPostProcessFrame() &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        g_depthProbeLastCopyFrame != frame)
    {
        static uint64_t s_earlyDepthLogCount=0;
        if (++s_earlyDepthLogCount <= 12 || (s_earlyDepthLogCount % 600)==0)
            ContextLog("*** SSAO EARLY DEPTH RESTORE TRIGGER Frame="+
                std::to_string(frame)+" WorldDraws="+
                std::to_string(g_dlssLowResDrawCount)+" Replayed="+
                std::to_string(NativeFullResDepthReplayCountForFrame(frame))+
                " PSSlot="+std::to_string(StartSlot));

        const bool restored=DepthProbeCopyback(context,frame);
        if (s_earlyDepthLogCount <= 12 || (s_earlyDepthLogCount % 600)==0)
            ContextLog("*** SSAO EARLY DEPTH RESTORE RESULT Frame="+
                std::to_string(frame)+" Executed="+
                std::to_string(restored ? 1 : 0));
    }

    // Bind KEX's requested SRVs first. This is important because the world
    // color was previously an RTV; letting the real D3D11 call execute here
    // resolves the normal RTV->SRV input/output binding hazard before NGX
    // copies/reads the texture.
    g_originalPSSetShaderResources(
        context,
        StartSlot,
        NumViews,
        ppShaderResourceViews
    );

    if(V11CaptureThisFrame()&&g_candidateTexture&&ppShaderResourceViews&&
       !(g_v11SavedMask.load(std::memory_order_relaxed)&kV11Lighting))
    {
        for(UINT i=0;i<NumViews;++i)
        {
            if(ViewUsesCandidate(ppShaderResourceViews[i]))
            {
                const uint64_t f=g_frame.load(std::memory_order_relaxed);
                ContextLog("*** V11_LIGHTING_CONSUMER Frame="+std::to_string(f)+
                    " PSSlot="+std::to_string(StartSlot+i));
                V11SaveFullImage(context,g_candidateTexture,"LIGHTING_SNORM",f);
                break;
            }
        }
    }

    if (consumesWorldSceneColor &&
        g_dlssWorldPairCapturedFrame == frame &&
        g_dlssLowResDrawFrame == frame &&
        g_dlssLowResDrawCount > 0 &&
        context &&
        ppShaderResourceViews &&
        NumViews <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT &&
        !IsDLSSPostProcessFrame() && // Exactly one NGX evaluation/copyback per Present frame.
        ss2ngx::IsFeatureReady())
    {
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);

        if (device)
        {
            // Sampling the native low-res texture while it is still bound
            // as RTV/DSV is an input/output hazard. The world->post boundary
            // must release those bindings before NGX consumes the texture.
            ID3D11RenderTargetView* boundRTV = nullptr;
            ID3D11DepthStencilView* boundDSV = nullptr;
            context->OMGetRenderTargets(1, &boundRTV, &boundDSV);
            const bool stillBound =
                ViewUsesTexture2D(boundRTV, g_dlssWorldColorTexture) ||
                ViewUsesTexture2D(boundDSV, g_dlssWorldDepthTexture);
            if (boundRTV) boundRTV->Release();
            if (boundDSV) boundDSV->Release();
            if (stillBound)
            {
                ContextLog("*** DLSS LOWRES HAZARD: world RTV/DSV still bound at PS handoff; unbinding");
                g_originalOMSetRenderTargets(context, 0, nullptr, nullptr);
                g_dlssLowResWorldTargetBound = false;
                RestorePreLowResViewport(context);
            }
            if (NativeScreenSpacePhaseActive(frame))
            {
                if (!ResolveNativeScreenSpacePhaseToLowRes(context, frame))
                {
                    ContextLog("*** DLSS HANDOFF WARNING native screen phase resolve failed Frame=" +
                        std::to_string(frame));
                }
            }

            ProbeDLSSLowResWorldColor(context, frame);
            V9CaptureLightROI(context,g_dlssWorldColorTexture,"WORLD_PRE_NGX");

            // This is the irreversible world->post boundary for this frame.
            // Do not redirect subsequent KEX postprocess binds or clears to
            // the low-res world RT/DSV after the full-res DLSS copyback.
            g_dlssPostProcessFrame = frame;
            static unsigned int s_handoffLogCount = 0;
            if (s_handoffLogCount++ < 8)
                ContextLog("*** DLSS POST HANDOFF REDIRECTION DISABLED Frame=" +
                    std::to_string(frame));

            // Present-time generation was too late for post-processing.
            // Generate the current camera MV immediately before KEX first
            // consumes the completed world scene color.
            LogDLSSPipelineState(
                context, "BEFORE_MOTION", frame);

            const bool nativeShadowMode =
                ss2ngx::GetDLSSMode() == ss2ngx::DLSSMode::Native;
            if (!nativeShadowMode)
                GenerateFullResolutionCameraMotion(device, context);

            LogDLSSPipelineState(
                context, "AFTER_MOTION", frame);

            // Optional Bend Studio screen-space contact shadows.
            // V24 isolation rule: when Enabled=0, NOTHING in the NGX bridge
            // or D3D11 render state is touched by the SSS feature.
            // When enabled, generate a same-size color result and copy it
            // into the already-existing low-resolution world color immediately
            // before the unchanged NGX evaluation path consumes it.
            g_sssHandoffCount.fetch_add(1, std::memory_order_relaxed);
            if (SSSIsEnabled())
            {
                bool sssSucceeded = false;
                float sssProjection[16]{};
                float sssView[16]{};
                float sssCamera[3]{};
                uint64_t sssCameraFrame = 0;

                if (GetCurrentWorldCameraState(
                        sssProjection,
                        sssView,
                        sssCamera,
                        &sssCameraFrame))
                {
                    sssSucceeded = SSSExecute(
                        context,
                        g_dlssWorldColorTexture,
                        g_dlssWorldColorSRV,
                        g_dlssWorldDepthTexture,
                        g_dlssWorldDepthSRV,
                        g_v19Viewmodel.privateDepthCleared
                            ? g_viewmodelDepthSRV : nullptr,
                        sssProjection,
                        sssView,
                        sssCamera,
                        frame);

                    if (sssSucceeded)
                    {
                        ID3D11Texture2D* sssColor =
                            SSSGetOutputTextureForFrame(frame);

                        if (sssColor && g_dlssWorldColorTexture)
                        {
                            // The SSS command list has finished and its SRV/RTV
                            // bindings are no longer active. Copying here keeps
                            // the pre-existing NGX bridge completely unchanged.
                            context->CopyResource(
                                g_dlssWorldColorTexture,
                                sssColor);

                            static uint64_t s_sssCopyLogCount = 0;
                            ++s_sssCopyLogCount;
                            if (s_sssCopyLogCount <= 10 ||
                                (s_sssCopyLogCount % 600) == 0)
                            {
                                std::ostringstream ss;
                                ss << "[SSS] WORLD COLOR REPLACED"
                                   << " Frame=" << frame
                                   << " Texture=" << sssColor
                                   << " DebugView="
                                   << g_sssConfig.debugView;
                                ContextLog(ss.str());
                            }
                        }
                        else
                        {
                            sssSucceeded = false;
                            ContextLog(
                                "[SSS] EXECUTE returned success but no current-frame output texture was available");
                        }
                    }
                }
                else
                {
                    static bool s_loggedSSSCameraMissing = false;
                    if (!s_loggedSSSCameraMissing)
                    {
                        ContextLog(
                            "[SSS] BLOCKED: current world camera state unavailable at world->post handoff");
                        s_loggedSSSCameraMissing = true;
                    }
                }

                if (!sssSucceeded)
                {
                    static uint64_t s_sssFailureLogCount = 0;
                    ++s_sssFailureLogCount;
                    if (s_sssFailureLogCount <= 10 ||
                        (s_sssFailureLogCount % 600) == 0)
                    {
                        ContextLog(
                            "[SSS] EXECUTE FAILED/BLOCKED Frame=" +
                            std::to_string(frame));
                    }
                }
            }

            // Actor-only light-space shadow map, composited against the
            // existing world depth after the short contact pass and before
            // DLSS. A separate adapter must submit posed dynamic meshes;
            // no static/baked geometry is drawn into this shadow map.
            g_hybridDynamicShadows.AdvanceFrame(frame);
            if (g_actorShadowConfig.enabled && g_dlssWorldColorTexture)
                g_actorShadows.RestoreOffscreenCasters(context, frame,
                    g_dlssWorldColorTexture);
            // The legacy submit API and the KEX pose-capture path can both
            // contain this actor. Never composite both maps onto the same
            // frame or the cast is applied twice at different projections.
            const bool actorGeometryCaptured =
                g_actorShadowConfig.enabled && g_actorShadows.HasActors(frame);
            if (actorGeometryCaptured &&
                g_hybridDynamicShadows.HasCasters(frame))
            {
                static uint64_t suppressedHybrid = 0;
                if (++suppressedHybrid <= 8 || suppressedHybrid % 600 == 0)
                    ContextLog("[ACTOR] Suppressed overlapping hybrid pass"
                        " Frame=" + std::to_string(frame));
            }
            if (g_hybridDynamicShadows.HasCasters(frame) &&
                !actorGeometryCaptured &&
                !g_sssConfig.debugView)
            {
                float hybridProjection[16]{}, hybridView[16]{};
                float hybridCamera[3]{};
                if (GetCurrentWorldCameraState(hybridProjection, hybridView,
                        hybridCamera, nullptr) &&
                    g_hybridDynamicShadows.Render(context, frame,
                        g_dlssWorldColorTexture, g_dlssWorldColorSRV,
                        g_dlssWorldDepthSRV,
                        g_v19Viewmodel.privateDepthCleared
                            ? g_viewmodelDepthSRV : nullptr,
                        hybridView, hybridProjection, hybridCamera,
                        g_sssConfig.lightDirection,
                        g_currentWorldJitter.valid
                            ? g_currentWorldJitter.renderPixelsX : 0.0f,
                        g_currentWorldJitter.valid
                            ? g_currentWorldJitter.renderPixelsY : 0.0f,
                        0.65f, g_originalExecuteCommandList))
                {
                    context->CopyResource(g_dlssWorldColorTexture,
                        g_hybridDynamicShadows.Output());
                    static uint64_t s_hybridPasses = 0;
                    if (++s_hybridPasses <= 8 || s_hybridPasses % 600 == 0)
                        ContextLog("[HYBRID] ACTOR SHADOW MAP COMPOSITED Frame=" +
                            std::to_string(frame));
                }
                else
                {
                    static uint64_t s_hybridFailures = 0;
                    if (++s_hybridFailures <= 8 || s_hybridFailures % 600 == 0)
                        ContextLog("[HYBRID] Pass skipped: " +
                            g_hybridDynamicShadows.LastError());
                }
            }

            // Rasterize the posed actor triangles from their assigned KEX
            // point lights into actor-specific depth maps before DLSS.
            if (g_actorShadowConfig.enabled &&
                g_actorShadows.HasActors(frame) &&
                !g_sssConfig.debugView)
            {
                const UINT64 actorCompositeStart = GetTickCount64();
                float projection[16]{}, view[16]{}, camera[3]{};
                if (GetCurrentWorldCameraState(projection, view, camera,
                        nullptr) &&
                    g_actorShadows.Composite(context, frame,
                        g_dlssWorldColorTexture, g_dlssWorldColorSRV,
                        g_dlssWorldDepthSRV,
                        g_v19Viewmodel.privateDepthCleared
                            ? g_viewmodelDepthSRV : nullptr,
                        view, projection, g_actorShadowConfig.direction,
                        g_currentWorldJitter.valid
                            ? g_currentWorldJitter.renderPixelsX : 0.0f,
                        g_currentWorldJitter.valid
                            ? g_currentWorldJitter.renderPixelsY : 0.0f,
                        g_actorShadowConfig.distance,
                        g_actorShadowConfig.thickness,
                        g_actorShadowConfig.strength,
                        g_actorShadowConfig.stepLength,
                        g_actorShadowConfig.softRadius,
                        g_actorShadowConfig.casterExpandRadius,
                        g_actorShadowConfig.gapFillRadius,
                        g_actorShadowConfig.gapFillStrength,
                        g_actorShadowConfig.depthSigma,
                        g_actorShadowConfig.endFade,
                        g_actorShadowConfig.shadowGamma,
                        g_actorShadowConfig.filterRadius,
                        g_actorShadowConfig.artifactReject,
                        g_actorShadowConfig.screenStepPixels,
                        g_actorShadowConfig.maxSteps,
                        g_actorShadowConfig.debugMask,
                        g_originalExecuteCommandList))
                {
                    context->CopyResource(g_dlssWorldColorTexture,
                        g_actorShadows.Output());
                    static uint64_t frames = 0;
                    static UINT lastVerifiedLights = UINT_MAX;
                    static bool lastOffscreenCast = false;
                    const UINT verifiedLights =
                        g_actorShadows.VerifiedLightCount();
                    const UINT heldLights = g_actorShadows.HeldLightCount();
                    const bool offscreenCast =
                        g_actorShadows.CachedBatchCount() != 0;
                    const auto& lookup = ActorRoomLightAdapter::StatsFor(frame);
                    if (++frames <= 8 || frames % 600 == 0 ||
                        verifiedLights != lastVerifiedLights ||
                        offscreenCast != lastOffscreenCast)
                        ContextLog("[ACTOR] SHADOW COMPOSITED Frame=" +
                            std::to_string(frame) + " Draws=" +
                            std::to_string(g_actorShadows.CaptureCount()) +
                            " CachedBatches=" + std::to_string(
                                g_actorShadows.CachedBatchCount()) +
                            " CompositeCPUms=" + std::to_string(
                                GetTickCount64() - actorCompositeStart) +
                            " PipelineCompileMs=" + std::to_string(
                                g_actorShadows.PipelineInitMs()) +
                            " PipelineDeviceInitMs=" + std::to_string(
                                g_actorShadows.PipelineDeviceInitMs()) +
                            " ScreenResourcesInitMs=" + std::to_string(
                                g_actorShadows.ScreenResourcesInitMs()) +
                            " LightMapInitMs=" + std::to_string(
                                g_actorShadows.LightMapInitMs()) +
                            " LightMapCapacity=" + std::to_string(
                                g_actorShadows.LightMapCapacity()) +
                            " ShadowMapResolution=" + std::to_string(
                                g_actorShadows.ShadowMapResolution()) +
                            " ActorSlots=" +
                            std::to_string(g_actorShadows.ActorCount()) +
                            " MappedActors=" + std::to_string(
                                g_actorShadows.MappedActorCount()) +
                            "/" + std::to_string(
                                g_actorShadows.MaxMappedActorCount()) +
                            " VerifiedLights=" +
                            std::to_string(verifiedLights) +
                            " HeldLights=" + std::to_string(heldLights) +
                            " SecondaryLights=" + std::to_string(
                                g_actorShadows.SecondaryLightCount()) +
                            " ZeroLights=" + std::to_string(
                                g_actorShadows.ZeroLightCount()) +
                            " UnavailableLights=" + std::to_string(
                                g_actorShadows.UnavailableLightCount()) +
                            " IndexUnbound=" + std::to_string(
                                lookup.drawIndex[1]) +
                            " IndexCacheMiss=" + std::to_string(
                                lookup.drawIndex[2]) +
                            " IndexInvalid=" + std::to_string(
                                lookup.drawIndex[3] + lookup.drawIndex[4]) +
                            " LightViewMiss=" + std::to_string(
                                lookup.light[1]) +
                            " LightBufferMismatch=" + std::to_string(
                                lookup.light[2]) +
                            " LightCacheMiss=" + std::to_string(
                                lookup.light[3]) +
                            " LightDataInvalid=" + std::to_string(
                                lookup.light[4] + lookup.light[5] +
                                lookup.light[6]) +
                            " VS_T0Bytes=" + std::to_string(
                                lookup.firstMismatch.lightBytes) +
                            " VS_T1Bytes=" + std::to_string(
                                lookup.firstMismatch.commandBytes) +
                            " VS_T0Candidate=" + std::to_string(
                                lookup.firstMismatch.lightCandidate) +
                            " VS_T1Candidate=" + std::to_string(
                                lookup.firstMismatch.commandCandidate) +
                            " IndexCache=" + std::to_string(
                                KexActorDrawIndex::CacheEntries()) +
                            " LightCache=" + std::to_string(
                                KexMutantDrawLights::CacheEntries()) +
                            " CacheEvictions=" + std::to_string(
                                KexActorDrawIndex::CacheEvictions()) + "/" +
                                std::to_string(
                                    KexMutantDrawLights::CacheEvictions()));
                    lastVerifiedLights = verifiedLights;
                    lastOffscreenCast = offscreenCast;
                }
                else
                {
                    static uint64_t failures = 0;
                    if (++failures <= 8 || failures % 600 == 0)
                        ContextLog("[ACTOR] Composite failed: " +
                            g_actorShadows.Error());
                }
            }

            // Add configurable diffuse screen-space bounces to the world before
            // the NGX/native handoff. The current depth and color are sampled;
            // the separate result is copied back only after the command list
            // has finished, so its inputs never alias its output UAV.
            ScreenSpaceGILoadConfig();
            if (g_screenSpaceGIConfig.enabled)
            {
                float giProjection[16]{}, giView[16]{}, giCamera[3]{};
                float giInverseProjection[16]{};
                const bool resourcesReady = !g_sssConfig.debugView &&
                    !g_actorShadowConfig.debugMask && g_dlssWorldColorTexture &&
                    g_dlssWorldColorSRV && g_dlssWorldDepthSRV;
                const bool cameraReady = resourcesReady &&
                    GetCurrentWorldCameraState(
                        giProjection, giView, giCamera, nullptr) &&
                    SSSInvertMatrix(giProjection, giInverseProjection);
                float giJitterX=0.0f, giJitterY=0.0f;
                GetDLSSViewportJitterForFrame(frame,&giJitterX,&giJitterY);
                const bool giSucceeded = cameraReady &&
                    g_screenSpaceGI.Execute(context, g_dlssWorldColorTexture,
                        g_dlssWorldColorSRV, g_dlssWorldDepthSRV,
                        giProjection, giInverseProjection,
                        g_screenSpaceGIConfig, &SSSCompileShader,
                        g_originalExecuteCommandList, giJitterX, giJitterY);
                if (giSucceeded)
                    context->CopyResource(g_dlssWorldColorTexture,
                        g_screenSpaceGI.Output());
                else if (g_screenSpaceGIConfig.debugView &&
                    g_dlssWorldColorRTV)
                {
                    // A solid red world identifies a pass/setup failure;
                    // shader debug modes use green/magenta/red per pixel.
                    const float failedColor[4] = { 0.75f, 0.0f, 0.0f, 1.0f };
                    context->ClearRenderTargetView(g_dlssWorldColorRTV,
                        failedColor);
                }
                static uint64_t giFrames = 0;
                if (++giFrames <= 8 || giFrames % 600 == 0)
                    ContextLog("[SSGI] Frame=" + std::to_string(frame) +
                        " Success=" + std::to_string(giSucceeded) +
                        " Resources=" + std::to_string(resourcesReady) +
                        " Camera=" + std::to_string(cameraReady) +
                        " DebugView=" +
                        std::to_string(g_screenSpaceGIConfig.debugView));
            }

            // Native mode uses the same full-resolution world handoff but
            // does not invoke NGX. Other modes keep their direct NGX path.
            s_insideNGXEvaluation = !nativeShadowMode;

            const UINT64 ngxStart = GetTickCount64();
            const bool dlssSucceeded = nativeShadowMode ||
                ss2ngx::EvaluateDLAA(context);
            const UINT64 ngxCPUms = GetTickCount64() - ngxStart;
            static UINT ngxTimedSamples = 0;
            if (ngxTimedSamples++ < 8 || ngxCPUms > 1000)
                ContextLog(std::string(nativeShadowMode ?
                    "[WORLD] Native shadow handoff CPUms=" :
                    "[DLSS] Evaluate CPUms=") +
                    std::to_string(ngxCPUms) + " Frame=" +
                    std::to_string(frame) + " Success=" +
                    std::to_string(dlssSucceeded));

            s_insideNGXEvaluation = false;

            LogDLSSPipelineState(context,
                nativeShadowMode ? "AFTER_NATIVE_SHADOWS" : "AFTER_NGX",
                frame);

            if (dlssSucceeded && !nativeShadowMode)
                V9CaptureLightROI(context,ss2ngx::GetOutputTexture(),"NGX_OUTPUT");
            if (dlssSucceeded)
            {
                // KEX can read the original world-color resource through
                // additional SRVs, shaders or later passes. Substituting just
                // one PS slot left that original resource black. Instead,
                // transfer the full-resolution NGX result into the original
                // world-color resource so *all* original views see the result.
                ID3D11Texture2D* dlssOutput = nativeShadowMode ?
                    g_dlssWorldColorTexture : ss2ngx::GetOutputTexture();

                // NGX reconstructs the world alone. Composite the current
                // weapon layer into a separate texture before KEX bloom/post;
                // never overwrite the NGX output used by its temporal path.
                if (!nativeShadowMode)
                {
                    ID3D11Texture2D* composite=
                        CompositeViewmodelAfterDLSS(context,frame);
                    if (composite) dlssOutput=composite;
                }

                if (dlssOutput && g_worldSceneColorTexture)
                {
                    D3D11_TEXTURE2D_DESC sourceDesc{};
                    D3D11_TEXTURE2D_DESC destinationDesc{};
                    dlssOutput->GetDesc(&sourceDesc);
                    g_worldSceneColorTexture->GetDesc(&destinationDesc);

                    const bool compatible =
                        sourceDesc.Width == destinationDesc.Width &&
                        sourceDesc.Height == destinationDesc.Height &&
                        sourceDesc.Format == destinationDesc.Format &&
                        sourceDesc.SampleDesc.Count == destinationDesc.SampleDesc.Count &&
                        sourceDesc.MipLevels == destinationDesc.MipLevels &&
                        sourceDesc.ArraySize == destinationDesc.ArraySize;

                    if (compatible)
                    {
                        // The earlier g_originalPSSetShaderResources() call
                        // bound the original world color as input. Temporarily
                        // unbind this whole requested range before writing it.
                        ID3D11ShaderResourceView* emptyViews[
                            D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
                        g_originalPSSetShaderResources(
                            context, StartSlot, NumViews, emptyViews);

                        if (!nativeShadowMode)
                            DepthProbeCopyback(context,frame);

                        // Do not call the hooked CopyResource diagnostic path.
                        // This is an immediate-context GPU-to-GPU copy, not a
                        // CPU readback, and preserves KEX's resource identity.
                        context->CopyResource(
                            g_worldSceneColorTexture, dlssOutput);
                        BloomSyncBeginFrame(frame);
                        g_bloomSync.sawDLSSCopyback=true;
                        g_bloomSync.worldTexture=
                            reinterpret_cast<uintptr_t>(g_worldSceneColorTexture);
                        g_lastDLSSCopybackFrame=frame;
                        V16BloomTraceBegin(frame);
                        V17RememberCurrentWorldSRV(
                            frame,StartSlot,NumViews,ppShaderResourceViews);
                        V9CaptureLightROI(context,g_worldSceneColorTexture,"CURRENT_WORLD_COPYBACK");

                        // Rebind *exactly* the original KEX views: no DLSS
                        // SRV substitution. Other passes using this texture
                        // now receive the same upscaled content automatically.
                        g_originalPSSetShaderResources(
                            context, StartSlot, NumViews,
                            ppShaderResourceViews);

                        LogDLSSPipelineState(
                            context, "AFTER_COPYBACK", frame);

                        // Confirm D3D11 actually kept KEX's original SRV.
                        if (StartSlot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
                        {
                            ID3D11ShaderResourceView* actualSRV = nullptr;
                            context->PSGetShaderResources(StartSlot, 1, &actualSRV);
                            static unsigned int s_bindVerifyCount = 0;
                            if (s_bindVerifyCount++ < 8)
                                ContextLog(std::string("*** DLSS COPYBACK SRV BIND VERIFY Frame=") +
                                    std::to_string(frame) +
                                    " Requested=" + std::to_string(reinterpret_cast<uintptr_t>(ppShaderResourceViews[0])) +
                                    " Actual=" + std::to_string(reinterpret_cast<uintptr_t>(actualSRV)));
                            if (actualSRV) actualSRV->Release();
                        }

                        static uint64_t s_lastCopybackFrame = UINT64_MAX;
                        if (s_lastCopybackFrame != frame)
                        {
                            ContextLog(
                                std::string(nativeShadowMode ?
                                    "[WORLD] Native shadow copyback Frame=" :
                                    "[NGX] DLSS COPYBACK into original world color Frame=") +
                                std::to_string(frame) +
                                " Source=" + std::to_string(sourceDesc.Width) +
                                "x" + std::to_string(sourceDesc.Height) +
                                " Slot=" + std::to_string(StartSlot));
                            s_lastCopybackFrame = frame;
                        }
                    }
                    else
                    {
                        static bool s_loggedMismatch = false;
                        if (!s_loggedMismatch)
                        {
                            std::ostringstream ss;
                            ss << "[NGX] DLSS COPYBACK incompatible textures"
                               << " Source=" << sourceDesc.Width << "x" << sourceDesc.Height
                               << " Fmt=" << static_cast<int>(sourceDesc.Format)
                               << " Mips=" << sourceDesc.MipLevels
                               << " Arrays=" << sourceDesc.ArraySize
                               << " Destination=" << destinationDesc.Width
                               << "x" << destinationDesc.Height
                               << " Fmt=" << static_cast<int>(destinationDesc.Format)
                               << " Mips=" << destinationDesc.MipLevels
                               << " Arrays=" << destinationDesc.ArraySize;
                            ContextLog(ss.str());
                            s_loggedMismatch = true;
                        }
                    }
                }
                else
                {
                    static bool s_loggedMissingCopyback = false;
                    if (!s_loggedMissingCopyback)
                    {
                        ContextLog("[NGX] DLSS COPYBACK missing output or original world color");
                        s_loggedMissingCopyback = true;
                    }
                }
            }
            else
            {
                static uint64_t
                    s_lastFailedEvaluationFrame =
                        UINT64_MAX;

                if (s_lastFailedEvaluationFrame !=
                    frame)
                {
                    std::ostringstream ss;
                    ss
                        << "[NGX] DIRECT evaluation not ready/failed"
                        << " Frame=" << frame
                        << " LowResColor="
                        << GetDLSSWorldColorTexture()
                        << " LowResDepth="
                        << GetDLSSWorldDepthTexture()
                        << " Motion="
                        << GetGeneratedCameraMotionTexture();

                    ContextLog(ss.str());

                    s_lastFailedEvaluationFrame =
                        frame;
                }
            }

            device->Release();
        }
    }

    // Observe KEX's original SRVs; the upscaled pixels were copied back
    // into the original resource, not substituted into this binding.
    DumpFullResSRVViews(
        context,
        "PS",
        StartSlot,
        NumViews,
        ppShaderResourceViews
    );
}

static void STDMETHODCALLTYPE HookCSSetUnorderedAccessViews(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUAVs,
    const UINT* pUAVInitialCounts)
{
    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    bool foundThisCall = false;
    int foundSlot = -1;

    if (g_candidateTexture && ppUAVs)
    {
        for (UINT i = 0; i < NumUAVs; ++i)
        {
            if (ViewUsesCandidate(ppUAVs[i]))
            {
                foundThisCall = true;
                foundSlot = static_cast<int>(StartSlot + i);

                ContextLog(
                    "*** CANDIDATE bound as CS UAV *** Frame=" +
                    std::to_string(frame) +
                    " Slot=" +
                    std::to_string(StartSlot + i)
                );
            }
        }
    }

    if (g_candidateCSUAVSlot >= 0)
    {
        const UINT oldSlot =
            static_cast<UINT>(g_candidateCSUAVSlot);

        if (oldSlot >= StartSlot &&
            oldSlot < StartSlot + NumUAVs)
        {
            g_candidateBoundAsCSUAV = foundThisCall;
            g_candidateCSUAVSlot =
                foundThisCall ? foundSlot : -1;
        }
    }

    if (foundThisCall)
    {
        g_candidateBoundAsCSUAV = true;
        g_candidateCSUAVSlot = foundSlot;
    }

    if (ppUAVs)
    {
        for (UINT i = 0; i < NumUAVs; ++i)
        {
            RegisterFullResTextureFromView(
                ppUAVs[i],
                "CS UAV"
            );
        }
    }

    if (g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame())
    {
        LogDLSSWorldWriteSet(
            frame,
            "CS-UAV",
            0,
            nullptr,
            nullptr,
            StartSlot,
            NumUAVs,
            ppUAVs);
    }

    g_originalCSSetUnorderedAccessViews(
        context,
        StartSlot,
        NumUAVs,
        ppUAVs,
        pUAVInitialCounts
    );
    TraceRemainingUAVBind(context,"CSSetUAV",StartSlot,NumUAVs,ppUAVs);
}


static void DumpCandidateNow(
    ID3D11DeviceContext* context,
    const char* reason)
{
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);

    if (!device)
        return;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    if (DumpCandidateTexture(device, context, frame))
    {
        ContextLog(
            std::string("*** CANDIDATE DUMPED AFTER ") +
            reason +
            " Frame=" +
            std::to_string(frame)
        );
    }

    device->Release();
}

static void STDMETHODCALLTYPE HookDrawAuto(
    ID3D11DeviceContext* context)
{
    LogDrawHookHeartbeat("DrawAuto", g_heartbeatDrawAutoCount);

    RecordActiveProjectionDraw(
        context,
        false,
        false,
        0
    );

    LogDrawProjectionCorrelation(context, "DrawAuto");

    V18TraceDraw(context,"DrawAuto",0,0,0,0);
    V16BloomTraceDraw(context,"DrawAuto",0,0,0,0);
    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    g_originalDrawAuto(context);
    V19AfterIndexedDraw(context,lateSurface);
    TraceRemainingDraw(context,"DrawAuto",0,0);

    if (g_candidateBoundAsRTV || g_candidateBoundAsOMUAV)
        DumpCandidateNow(context, "DrawAuto");

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "DrawAuto"
    );
}

static void STDMETHODCALLTYPE HookDrawIndexedInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    LogDrawHookHeartbeat("DrawIndexedInstancedIndirect", g_heartbeatDrawIndexedIndirectCount);

    RecordActiveProjectionDraw(
        context,
        true,
        true,
        0
    );

    LogDrawProjectionCorrelation(context, "DrawIndexedInstancedIndirect");

    V18TraceDraw(context,"DrawIndexedInstancedIndirect",
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(args)),offset,0,0);
    V16BloomTraceDraw(context,"DrawIndexedInstancedIndirect",
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(args)),offset,0,0);
    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    g_originalDrawIndexedInstancedIndirect(context, args, offset);
    V19AfterIndexedDraw(context,lateSurface);
    TraceRemainingDraw(context,"DrawIndexedInstancedIndirect",0,0);

    if (g_candidateBoundAsRTV || g_candidateBoundAsOMUAV)
        DumpCandidateNow(context, "DrawIndexedInstancedIndirect");

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "DrawIndexedInstancedIndirect"
    );
}

static void STDMETHODCALLTYPE HookDrawInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    LogDrawHookHeartbeat("DrawInstancedIndirect", g_heartbeatDrawIndirectCount);

    RecordActiveProjectionDraw(
        context,
        false,
        true,
        0
    );

    LogDrawProjectionCorrelation(context, "DrawInstancedIndirect");

    V18TraceDraw(context,"DrawInstancedIndirect",
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(args)),offset,0,0);
    V16BloomTraceDraw(context,"DrawInstancedIndirect",
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(args)),offset,0,0);
    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    g_originalDrawInstancedIndirect(context, args, offset);
    V19AfterIndexedDraw(context,lateSurface);
    TraceRemainingDraw(context,"DrawInstancedIndirect",0,0);

    if (g_candidateBoundAsRTV || g_candidateBoundAsOMUAV)
        DumpCandidateNow(context, "DrawInstancedIndirect");

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "DrawInstancedIndirect"
    );
}

static void STDMETHODCALLTYPE HookDispatch(
    ID3D11DeviceContext* context,
    UINT x, UINT y, UINT z)
{
    V16BloomTraceDispatch(context,x,y,z);
    g_originalDispatch(context, x, y, z);
    if (g_candidateBoundAsCSUAV) ProbeCandidateWriter(context, true);
    TraceRemainingDispatch(context,"Dispatch");

    if (g_candidateBoundAsCSUAV)
        DumpCandidateNow(context, "Dispatch");

    DumpCurrentlyBoundComputeFullResTextures(
        context,
        "Dispatch"
    );
}

static void STDMETHODCALLTYPE HookDispatchIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    g_originalDispatchIndirect(context, args, offset);
    if (g_candidateBoundAsCSUAV) ProbeCandidateWriter(context, true);
    TraceRemainingDispatch(context,"DispatchIndirect");

    if (g_candidateBoundAsCSUAV)
        DumpCandidateNow(context, "DispatchIndirect");

    DumpCurrentlyBoundComputeFullResTextures(
        context,
        "DispatchIndirect"
    );
}


// Present-boundary comparison: read-only trace of actual swapchain-buffer writes
// AFTER KEX's opaque-black UI/transition quad. Shared verbatim by both builds.
static uint64_t g_presentCompareOverlayFrame = UINT64_MAX;
static ID3D11Resource* g_presentTraceExactBuffer = nullptr; // owning COM reference
static uint64_t g_presentTraceSwapPresent = 0;
static UINT g_presentTraceRegistrationCount = 0;
void PresentTraceRegisterSwapchainBuffer(ID3D11Texture2D* tex, uint64_t present)
{
    ID3D11Resource* resource = nullptr;
    if (tex) tex->QueryInterface(__uuidof(ID3D11Resource),
        reinterpret_cast<void**>(&resource));
    const bool changed = resource != g_presentTraceExactBuffer;
    if (changed)
    {
        if (g_presentTraceExactBuffer) g_presentTraceExactBuffer->Release();
        g_presentTraceExactBuffer = resource;
        resource = nullptr;
    }
    if (resource) resource->Release();
    g_presentTraceSwapPresent = present;
    if (++g_presentTraceRegistrationCount <= 5 || changed ||
        (present % 120ull) == 0ull)
    {
        std::ostringstream ss;
        ss << "*** PRESENT BUFFER ID Mode=NATIVE Present=" << present
           << " ExactResource=" << g_presentTraceExactBuffer
           << " Changed=" << (changed ? 1 : 0)
           << " OverlayFrame=" << g_presentCompareOverlayFrame;
        ContextLog(ss.str());
    }
}
static bool PresentTraceIsExact(ID3D11Resource* resource)
{
    if (!resource || !g_presentTraceExactBuffer) return false;
    ID3D11Resource* normalized = nullptr;
    resource->QueryInterface(__uuidof(ID3D11Resource),
        reinterpret_cast<void**>(&normalized));
    bool same = normalized && normalized == g_presentTraceExactBuffer;
    if (normalized) normalized->Release();
    return same;
}

static UINT g_presentCompareOverlayFrames = 0;
static UINT g_presentCompareEvents = 0;
static bool PresentCompareBackbuffer(ID3D11Resource* resource)
{
    if (!resource) return false;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&tex))) || !tex) return false;
    D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d); tex->Release();
    return d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight() &&
        d.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
        d.BindFlags == D3D11_BIND_RENDER_TARGET &&
        d.SampleDesc.Count == 1 && d.MipLevels == 1 && d.ArraySize == 1;
}
static bool PresentCompareTarget(ID3D11RenderTargetView* view)
{
    if (!view) return false;
    ID3D11Resource* res = nullptr; view->GetResource(&res);
    bool result = PresentCompareBackbuffer(res);
    if (res) res->Release();
    return result;
}
static void PresentCompareMarkOverlay()
{
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_presentCompareOverlayFrame == frame) return;
    if (g_presentCompareOverlayFrames >= 3) return;
    ++g_presentCompareOverlayFrames;
    g_presentCompareOverlayFrame = frame;
    g_presentCompareEvents = 0;
    ContextLog("*** PRESENT WRITE TRACE BEGIN Mode=NATIVE Frame=" + std::to_string(frame) +
               " Tracking=ALL_GRAPHICS/CS_OM_UAV/DISPATCH/COMMAND_LIST/COPY/RESOLVE Exact=" +
               std::to_string(g_presentTraceExactBuffer ? 1 : 0));
}
static void PresentComparePostWrite(ID3D11DeviceContext* ctx, const char* action,
    ID3D11Resource* destination = nullptr)
{
    if (!ctx || g_presentCompareOverlayFrames > 3) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_presentCompareOverlayFrame == UINT64_MAX || frame < g_presentCompareOverlayFrame ||
        frame > g_presentCompareOverlayFrame + 2 || g_presentCompareEvents >= 96) return;
    ID3D11RenderTargetView* rtv = nullptr;
    if (!destination)
    {
        ctx->OMGetRenderTargets(1, &rtv, nullptr);
        if (!PresentCompareTarget(rtv)) { if (rtv) rtv->Release(); return; }
        rtv->GetResource(&destination);
        rtv->Release();
    }
    else
    {
        if (!PresentCompareBackbuffer(destination)) return;
        destination->AddRef();
    }
    ++g_presentCompareEvents;
    ID3D11PixelShader* ps = nullptr;
    ctx->PSGetShader(&ps, nullptr, nullptr);
    ID3D11ShaderResourceView* ps0 = nullptr;
    ctx->PSGetShaderResources(0, 1, &ps0);
    ID3D11Texture2D* tex = nullptr;
    destination->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
    UINT nonBlack = 0, maxRGB = 0, minAlpha = 255, maxAlpha = 0;
    bool sampled = false;
    if (tex)
    {
        D3D11_TEXTURE2D_DESC desc{}; tex->GetDesc(&desc);
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        if (dev)
        {
            D3D11_TEXTURE2D_DESC sd = desc;
            sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
            ID3D11Texture2D* staging = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging)) && staging)
            {
                ctx->CopyResource(staging, tex);
                D3D11_MAPPED_SUBRESOURCE map{};
                if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)) && map.pData)
                {
                    for (UINT y = 0; y < 8; ++y)
                    {
                        const UINT py = ((2*y+1)*desc.Height)/16;
                        const unsigned char* row = static_cast<const unsigned char*>(map.pData) +
                            static_cast<size_t>(py)*map.RowPitch;
                        for (UINT x = 0; x < 8; ++x)
                        {
                            const UINT px = ((2*x+1)*desc.Width)/16;
                            const unsigned char* p = row + static_cast<size_t>(px)*4;
                            const UINT rgb = (std::max)(static_cast<UINT>(p[0]),
                                (std::max)(static_cast<UINT>(p[1]), static_cast<UINT>(p[2])));
                            if (rgb > 2) ++nonBlack;
                            maxRGB = (std::max)(maxRGB, rgb);
                            minAlpha = (std::min)(minAlpha, static_cast<UINT>(p[3]));
                            maxAlpha = (std::max)(maxAlpha, static_cast<UINT>(p[3]));
                        }
                    }
                    ctx->Unmap(staging, 0); sampled = true;
                }
                staging->Release();
            }
            dev->Release();
        }
        tex->Release();
    }
    std::ostringstream s;
    s << "*** PRESENT WRITE TRACE Mode=NATIVE Frame=" << frame
      << " Event=" << g_presentCompareEvents << " Action=" << action
      << " Destination=" << destination << " PS=" << ps << " PS0=" << ps0
      << " ExactSwapchain=" << PresentTraceIsExact(destination)
      << " RegisteredPresent=" << g_presentTraceSwapPresent
      << " SampleOK=" << (sampled?1:0);
    if (sampled) s << " NonBlack=" << nonBlack << "/64 MaxRGB=" << maxRGB
                   << " Alpha=" << minAlpha << ".." << maxAlpha;
    ContextLog(s.str());
    if (ps) ps->Release(); if (ps0) ps0->Release();
    destination->Release();
}

static bool PresentTraceActive()
{
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    return g_presentCompareOverlayFrame != UINT64_MAX &&
        frame >= g_presentCompareOverlayFrame &&
        frame <= g_presentCompareOverlayFrame + 2 &&
        g_presentCompareEvents < 96;
}
static void TraceRemainingDraw(ID3D11DeviceContext* ctx,
    const char* operation, UINT vertices, UINT instances)
{
    if (!ctx || !PresentTraceActive()) return;
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    ID3D11Resource* res = nullptr; rtv->GetResource(&res);
    if (res && PresentTraceIsExact(res))
    {
        std::ostringstream ss;
        ss << "*** PRESENT REMAINING DRAW Mode=NATIVE Frame="
           << g_frame.load(std::memory_order_relaxed)
           << " Action=" << operation << " Vertices=" << vertices
           << " Instances=" << instances << " ExactBackbuffer=" << res;
        ContextLog(ss.str());
        PresentComparePostWrite(ctx, operation, res);
    }
    if (res) res->Release();
    rtv->Release();
}
static void TraceRemainingUAVBind(ID3D11DeviceContext* ctx, const char* operation,
    UINT first, UINT count, ID3D11UnorderedAccessView* const* views)
{
    if (!ctx || !views || !PresentTraceActive() ||
        count == D3D11_KEEP_UNORDERED_ACCESS_VIEWS) return;
    for (UINT i=0; i<count && i<64; ++i)
    {
        if (!views[i]) continue;
        ID3D11Resource* res = nullptr; views[i]->GetResource(&res);
        if (!res) continue;
        ID3D11Texture2D* tex = nullptr;
        res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
        D3D11_TEXTURE2D_DESC d{};
        if (tex) tex->GetDesc(&d);
        if (tex && d.Width==DLSSOutputWidth() && d.Height==DLSSOutputHeight() || PresentTraceIsExact(res))
        {
            std::ostringstream ss;
            ss << "*** PRESENT UAV BIND Mode=NATIVE Frame="
               << g_frame.load(std::memory_order_relaxed)
               << " Stage=" << operation << " Slot=" << (first+i)
               << " Resource=" << res << " Exact=" << PresentTraceIsExact(res)
               << " Size=" << d.Width << "x" << d.Height
               << " Format=" << d.Format << " Bind=0x" << std::hex << d.BindFlags;
            ContextLog(ss.str());
        }
        if (tex) tex->Release(); res->Release();
    }
}
static void TraceRemainingDispatch(ID3D11DeviceContext* ctx, const char* operation)
{
    if (!ctx || !PresentTraceActive()) return;
    ID3D11UnorderedAccessView* cs[8]{};
    ctx->CSGetUnorderedAccessViews(0,8,cs);
    TraceRemainingUAVBind(ctx, operation,0,8,cs);
    for (auto* v:cs) if(v){
        ID3D11Resource* r=nullptr;v->GetResource(&r);
        if(r && PresentTraceIsExact(r)) PresentComparePostWrite(ctx,operation,r);
        if(r)r->Release();v->Release();
    }
    ID3D11UnorderedAccessView* om[8]{};
    ctx->OMGetRenderTargetsAndUnorderedAccessViews(0,nullptr,nullptr,0,8,om);
    TraceRemainingUAVBind(ctx, "OM-AfterDispatch",0,8,om);
    for (auto* v:om) if(v){
        ID3D11Resource* r=nullptr;v->GetResource(&r);
        if(r && PresentTraceIsExact(r)) PresentComparePostWrite(ctx,operation,r);
        if(r)r->Release();v->Release();
    }
}
static void TraceRemainingCommandList(ID3D11DeviceContext* ctx,
    ID3D11CommandList* list, BOOL restore)
{
    if (!ctx || !PresentTraceActive()) return;
    std::ostringstream ss;
    ss << "*** PRESENT COMMAND LIST Mode=NATIVE Frame="
       << g_frame.load(std::memory_order_relaxed)
       << " List=" << list << " Restore=" << (restore?1:0)
       << " ExactBackbuffer=" << g_presentTraceExactBuffer;
    ContextLog(ss.str());
    if(g_presentTraceExactBuffer)
        PresentComparePostWrite(ctx,"ExecuteCommandList",g_presentTraceExactBuffer);
}

static void STDMETHODCALLTYPE HookClearRenderTargetView(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* view,
    const FLOAT color[4])
{
    const bool candidate =
        ViewUsesCandidate(view);

    ID3D11RenderTargetView* actualView =
        view;

    const uint64_t clearFrame =
        g_frame.load(std::memory_order_relaxed);

    if (g_dlssLowResWorldTargetsReady &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(clearFrame) &&
        ViewUsesTexture2D(
            view,
            g_worldSceneColorTexture))
    {
        actualView =
            g_dlssWorldColorRTV;
    }

    if (view && color)
    {
        ID3D11Resource* res = nullptr;
        view->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res)
        {
            res->QueryInterface(__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&tex));
            res->Release();
        }
        if (tex)
        {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (tex == g_worldSceneColorTexture ||
                (d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight() &&
                 d.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                 (d.BindFlags & D3D11_BIND_RENDER_TARGET)))
            {
                std::memcpy(g_lastWorldColorClearValue, color,
                    sizeof(g_lastWorldColorClearValue));
                g_lastWorldColorClearFrame =
                    g_frame.load(std::memory_order_relaxed);
            }
            tex->Release();
        }
    }

    if (IsDLSSPostProcessFrame() &&
        ViewUsesTexture2D(view, g_worldSceneColorTexture))
    {
        static unsigned int s_postClearLogCount = 0;
        if (s_postClearLogCount++ < 12)
            ContextLog("*** DLSS POST HANDOFF WORLD COLOR CLEARED Frame=" +
                std::to_string(g_frame.load(std::memory_order_relaxed)));
    }

    g_originalClearRenderTargetView(
        context,
        actualView,
        color);
    if (PresentCompareTarget(actualView)) { ID3D11Resource* r=nullptr; actualView->GetResource(&r); PresentComparePostWrite(context,"ClearRTV",r); if(r)r->Release(); }

    if (candidate)
    {
        std::ostringstream ss;
        ss << "*** CANDIDATE ClearRTV values="
            << color[0] << "," << color[1] << ","
            << color[2] << "," << color[3];
        ContextLog(ss.str());
        DumpCandidateNow(context, "ClearRenderTargetView");
    }
}

static void STDMETHODCALLTYPE HookClearDepthStencilView(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilView* view,
    UINT clearFlags,
    FLOAT depth,
    UINT8 stencil)
{
    ID3D11DepthStencilView* actualView =
        view;

    const uint64_t clearFrame =
        g_frame.load(std::memory_order_relaxed);

    if (g_dlssLowResWorldTargetsReady &&
        !IsDLSSPostProcessFrame() &&
        !NativeScreenSpacePhaseActive(clearFrame) &&
        ViewUsesTexture2D(
            view,
            g_worldDepthTexture))
    {
        actualView =
            g_dlssWorldDepthDSV;
    }

    if (view && (clearFlags & D3D11_CLEAR_DEPTH))
    {
        ID3D11Resource* res = nullptr;
        view->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res)
        {
            res->QueryInterface(__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&tex));
            res->Release();
        }
        if (tex)
        {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (tex == g_worldDepthTexture ||
                (d.Width == DLSSOutputWidth() && d.Height == DLSSOutputHeight() &&
                 d.Format == DXGI_FORMAT_R32_TYPELESS))
            {
                g_lastWorldDepthClearFrame =
                    g_frame.load(std::memory_order_relaxed);
                g_lastWorldDepthClearValue = depth;
            }
            tex->Release();
        }
    }

#if SS2_VIEWMODEL_DEPTH_TRACE
    if (V11CaptureThisFrame())
    {
        std::ostringstream s;
        s << "*** V18_DEPTH_CLEAR Frame="
          << g_frame.load(std::memory_order_relaxed)
          << " DrawOrdinal=" << g_dlssLowResDrawCount
          << " Requested=" << view << " Actual=" << actualView
          << " Flags=" << clearFlags << " Depth=" << depth
          << " Stencil=" << static_cast<unsigned int>(stencil)
          << " RequestedWorld=" << ViewUsesTexture2D(view,g_worldDepthTexture)
          << " ActualLow=" << ViewUsesTexture2D(actualView,g_dlssWorldDepthTexture)
          << " Post=" << IsDLSSPostProcessFrame();
        ContextLog(s.str());
    }
#endif

    DepthProbeDSVBind("ClearDSV",view,actualView);
    if (view && (ViewUsesTexture2D(view,g_worldDepthTexture) ||
                 ViewUsesTexture2D(view,g_dlssWorldDepthTexture)))
        ContextLog("*** DEPTH CONSUMER CLEAR Frame="+
            std::to_string(g_frame.load(std::memory_order_relaxed))+
            " Flags="+std::to_string(clearFlags)+
            " Depth="+std::to_string(depth)+
            " Redirected="+std::to_string(actualView!=view));
    g_originalClearDepthStencilView(
        context,
        actualView,
        clearFlags,
        depth,
        stencil);
}

static void STDMETHODCALLTYPE HookRSSetViewports(
    ID3D11DeviceContext* context,
    UINT NumViewports,
    const D3D11_VIEWPORT* pViewports)
{
    const uint64_t viewportFrame =
        g_frame.load(std::memory_order_relaxed);

    if (g_insideDLSSViewportSet ||
        NativeScreenSpacePhaseActive(viewportFrame) ||
        !g_dlssLowResWorldTargetBound ||
        !pViewports ||
        NumViewports == 0 ||
        NumViewports >
            D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
    {
        g_originalRSSetViewports(
            context,
            NumViewports,
            pViewports);
        return;
    }

    D3D11_VIEWPORT adjusted[
        D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};

    const float scaleX =
        static_cast<float>(DLSSRenderWidth()) /
        static_cast<float>(DLSSOutputWidth());

    const float scaleY =
        static_cast<float>(DLSSRenderHeight()) /
        static_cast<float>(DLSSOutputHeight());

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    const uint64_t jitterFrame =
        g_frame.load(std::memory_order_relaxed);
    GetDLSSViewportJitterForFrame(
        jitterFrame, &jitterX, &jitterY);

    for (UINT i = 0; i < NumViewports; ++i)
    {
        adjusted[i] = pViewports[i];

        // Scale KEX world/output-resolution viewports into DLSS render space.
        adjusted[i].TopLeftX *= scaleX;
        adjusted[i].TopLeftY *= scaleY;
        adjusted[i].Width *= scaleX;
        adjusted[i].Height *= scaleY;

        // Keep the sub-pixel sample stable across KEX viewport rebinds during
        // the same world frame.
        adjusted[i].TopLeftX += jitterX;
        adjusted[i].TopLeftY += jitterY;
    }

    g_originalRSSetViewports(
        context,
        NumViewports,
        adjusted);
}

static void STDMETHODCALLTYPE HookClearUnorderedAccessViewUint(
    ID3D11DeviceContext* context,
    ID3D11UnorderedAccessView* view,
    const UINT values[4])
{
    const bool candidate = ViewUsesCandidate(view);

    g_originalClearUnorderedAccessViewUint(
        context, view, values
    );
    if (view) {
        ID3D11Resource* r=nullptr; view->GetResource(&r);
        if (r && PresentTraceIsExact(r)) PresentComparePostWrite(context,"ClearUAVUint",r);
        if (r) r->Release();
    }

    if (candidate)
    {
        std::ostringstream ss;
        ss << "*** CANDIDATE ClearUAVUint values="
            << values[0] << "," << values[1] << ","
            << values[2] << "," << values[3];
        ContextLog(ss.str());
        DumpCandidateNow(context, "ClearUAVUint");
    }
}

static void STDMETHODCALLTYPE HookClearUnorderedAccessViewFloat(
    ID3D11DeviceContext* context,
    ID3D11UnorderedAccessView* view,
    const FLOAT values[4])
{
    const bool candidate = ViewUsesCandidate(view);

    g_originalClearUnorderedAccessViewFloat(
        context, view, values
    );
    if (view) {
        ID3D11Resource* r=nullptr; view->GetResource(&r);
        if (r && PresentTraceIsExact(r)) PresentComparePostWrite(context,"ClearUAVFloat",r);
        if (r) r->Release();
    }

    if (candidate)
    {
        std::ostringstream ss;
        ss << "*** CANDIDATE ClearUAVFloat values="
            << values[0] << "," << values[1] << ","
            << values[2] << "," << values[3];
        ContextLog(ss.str());
        DumpCandidateNow(context, "ClearUAVFloat");
    }
}

static void STDMETHODCALLTYPE HookCopyResource(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    ID3D11Resource* src)
{
    const bool writesCandidate = ResourceIsCandidate(dst);

    g_originalCopyResource(context, dst, src);
    if (!g_insideSSSRecording)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        KexActorDrawIndex::OnCopy(dst, src, nullptr, frame);
        KexMutantDrawLights::OnCopy(dst, src, nullptr, frame);
        ActorOffscreenPoseProbe::OnCopy(dst,frame);
    }
    PresentComparePostWrite(context,"CopyResource",dst);

    if (writesCandidate)
    {
        ContextLog("*** CANDIDATE written by CopyResource ***");
        DumpCandidateNow(context, "CopyResource");
    }
}

static void STDMETHODCALLTYPE HookCopySubresourceRegion(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    UINT dstSubresource,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    ID3D11Resource* src,
    UINT srcSubresource,
    const D3D11_BOX* srcBox)
{
    const bool writesCandidate = ResourceIsCandidate(dst);

    g_originalCopySubresourceRegion(
        context, dst, dstSubresource,
        dstX, dstY, dstZ,
        src, srcSubresource, srcBox
    );
    if (!g_insideSSSRecording)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        D3D11_BOX partial{};
        const D3D11_BOX* complete = (dstX == 0 && dstY == 0 &&
            dstZ == 0 && srcBox == nullptr) ? nullptr : &partial;
        KexActorDrawIndex::OnCopy(dst, src, complete, frame);
        KexMutantDrawLights::OnCopy(dst, src, complete, frame);
        ActorOffscreenPoseProbe::OnCopy(dst,frame);
    }
    PresentComparePostWrite(context,"CopySubresourceRegion",dst);

    if (writesCandidate)
        ContextLog("*** CANDIDATE written by CopySubresourceRegion ***");
}

static void STDMETHODCALLTYPE HookUpdateSubresource(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    UINT dstSubresource,
    const D3D11_BOX* dstBox,
    const void* srcData,
    UINT srcRowPitch,
    UINT srcDepthPitch)
{
    AnimatedDrawProbe::OnUpdate(dst, dstBox, srcData);
    if (!g_insideSSSRecording)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        KexActorDrawIndex::OnUpdate(dst, dstBox, srcData, frame);
        KexMutantDrawLights::OnUpdate(dst, dstBox, srcData, frame);
        ActorOffscreenPoseProbe::OnUpdate(dst,dstBox,srcData,frame);
    }
    const bool writesCandidate = ResourceIsCandidate(dst);

    const void* effectiveSrcData = srcData;
    std::vector<unsigned char> jitterPatchedUpload;

    // Capture complete constant-buffer UpdateSubresource writes.  Partial
    // buffer boxes do not contain the full matrix, so skip those here.
    if (dst && srcData && dstBox == nullptr)
    {
        ID3D11Buffer* buffer = nullptr;

        if (SUCCEEDED(dst->QueryInterface(
            __uuidof(ID3D11Buffer),
            reinterpret_cast<void**>(&buffer))) &&
            buffer)
        {
            D3D11_BUFFER_DESC desc{};
            buffer->GetDesc(&desc);

            if ((desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
            {
                int id = FindConstantBuffer(buffer);

                if (id < 0)
                {
                    id = RegisterConstantBuffer(
                        buffer,
                        "UpdateSubresource",
                        0xFFFFFFFFu
                    );
                }

                if (id >= 0)
                {
                    ConstantBufferInfo& info =
                        g_constantBuffers[id];

                    const uint64_t frame =
                        g_frame.load(std::memory_order_relaxed);

                    if (info.mapFrame != frame)
                    {
                        info.mapFrame = frame;
                        info.mapWritesThisFrame = 0;
                    }

                    const uint32_t writeInFrame =
                        info.mapWritesThisFrame++;

                    const uint64_t sequence =
                        info.mapWriteSequence++;

                    if (desc.ByteWidth >= sizeof(float) * 213u)
                    {
                        jitterPatchedUpload.resize(desc.ByteWidth);
                        std::memcpy(
                            jitterPatchedUpload.data(),
                            srcData,
                            desc.ByteWidth);

                        MaybeApplyProjectionJitter(
                            reinterpret_cast<float*>(jitterPatchedUpload.data()),
                            desc.ByteWidth / sizeof(float),
                            frame,
                            sequence,
                            writeInFrame);

                        effectiveSrcData = jitterPatchedUpload.data();
                    }

                    // Keep projection diagnostics/camera interpretation in the
                    // engine's unjittered space. Only the data uploaded to D3D11 is
                    // patched with the temporal jitter above.
                    ScanProjectionDepthConstants(
                        info,
                        srcData,
                        "UpdateSubresource",
                        frame,
                        sequence,
                        writeInFrame
                    );
                }
            }

            buffer->Release();
        }
    }

    g_originalUpdateSubresource(
        context, dst, dstSubresource, dstBox,
        effectiveSrcData, srcRowPitch, srcDepthPitch
    );
    if (dst && PresentTraceIsExact(dst)) PresentComparePostWrite(context,"UpdateSubresource",dst);

    if (writesCandidate)
        ContextLog("*** CANDIDATE written by UpdateSubresource ***");
}

static void STDMETHODCALLTYPE HookResolveSubresource(
    ID3D11DeviceContext* context,
    ID3D11Resource* dst,
    UINT dstSubresource,
    ID3D11Resource* src,
    UINT srcSubresource,
    DXGI_FORMAT format)
{
    const bool writesCandidate = ResourceIsCandidate(dst);

    g_originalResolveSubresource(
        context, dst, dstSubresource,
        src, srcSubresource, format
    );
    PresentComparePostWrite(context,"ResolveSubresource",dst);

    if (writesCandidate)
        ContextLog("*** CANDIDATE written by ResolveSubresource ***");
}

static void LogCandidateSRV(
    const char* stage,
    UINT startSlot,
    UINT numViews,
    ID3D11ShaderResourceView* const* views)
{
    if (!views)
        return;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    for (UINT i = 0; i < numViews; ++i)
    {
        if (ViewUsesCandidate(views[i]))
        {
            ContextLog(
                std::string("*** CANDIDATE bound as ") +
                stage + " SRV *** Frame=" +
                std::to_string(frame) +
                " Slot=" +
                std::to_string(startSlot + i)
            );
        }
    }
}

static void STDMETHODCALLTYPE HookVSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    LogCandidateSRV("VS", s, n, v);
    DepthProbeSRVBind("VS",s,n,v);
    g_originalVSSetShaderResources(c, s, n, v);
    DumpFullResSRVViews(c, "VS", s, n, v);
}

static void STDMETHODCALLTYPE HookGSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    LogCandidateSRV("GS", s, n, v);
    DepthProbeSRVBind("GS",s,n,v);
    g_originalGSSetShaderResources(c, s, n, v);
    DumpFullResSRVViews(c, "GS", s, n, v);
}

static void STDMETHODCALLTYPE HookHSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    LogCandidateSRV("HS", s, n, v);
    DepthProbeSRVBind("HS",s,n,v);
    g_originalHSSetShaderResources(c, s, n, v);
    DumpFullResSRVViews(c, "HS", s, n, v);
}

static void STDMETHODCALLTYPE HookDSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    LogCandidateSRV("DS", s, n, v);
    DepthProbeSRVBind("DS",s,n,v);
    g_originalDSSetShaderResources(c, s, n, v);
    DumpFullResSRVViews(c, "DS", s, n, v);
}

static void STDMETHODCALLTYPE HookCSSetShaderResources(
    ID3D11DeviceContext* c, UINT s, UINT n,
    ID3D11ShaderResourceView* const* v)
{
    LogCandidateSRV("CS", s, n, v);
    DepthProbeSRVBind("CS",s,n,v);
    g_originalCSSetShaderResources(c, s, n, v);
    DumpFullResSRVViews(c, "CS", s, n, v);
}

static void STDMETHODCALLTYPE HookExecuteCommandList(
    ID3D11DeviceContext* context,
    ID3D11CommandList* pCommandList,
    BOOL RestoreContextState)
{
    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);
    ID3D11Texture2D* candidateForProbe = nullptr;
    if (g_candidateTexture && MutantLightProbe::BeginCommandList(frame))
    {
        candidateForProbe = g_candidateTexture;
        candidateForProbe->AddRef();
    }
    uint64_t candidateBefore = 0, candidateAfter = 0;
    const bool beforeValid = candidateForProbe &&
        MutantLightProbe::CandidateSample(context, candidateForProbe,
            &candidateBefore);

    ContextLog(
        "*** ExecuteCommandList *** Frame=" +
        std::to_string(frame) +
        " RestoreContextState=" +
        std::to_string(RestoreContextState ? 1 : 0)
    );

    // Replay the recorded deferred-context work first.
    g_originalExecuteCommandList(
        context,
        pCommandList,
        RestoreContextState
    );
    if (candidateForProbe)
    {
        const bool afterValid = MutantLightProbe::CandidateSample(
            context, candidateForProbe, &candidateAfter);
        MutantLightProbe::NoteCommandList(frame, pCommandList,
            beforeValid, candidateBefore, afterValid, candidateAfter);
        candidateForProbe->Release();
    }
    TraceRemainingCommandList(context,pCommandList,RestoreContextState);

    // If our candidate is known at this point, snapshot it immediately
    // after the command list has executed. This does not prove the
    // command list wrote it, but it tells us whether deferred work changes
    // the resource before the later PS SRV bind.
    if (g_candidateTexture)
    {
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);

        if (device)
        {
            if (DumpCandidateTexture(
                device,
                context,
                frame))
            {
                ContextLog(
                    "*** CANDIDATE DUMPED AFTER ExecuteCommandList *** Frame=" +
                    std::to_string(frame)
                );
            }

            device->Release();
        }
    }
}

// ---------------------------------------------------------
// Generic vtable patch helper
// ---------------------------------------------------------

static bool PatchContextEntry(
    void** vtable,
    size_t index,
    void* hook,
    void** original,
    const char* name)
{
    void** target = &vtable[index];

    if (*target == hook)
    {
        ContextLog(
            std::string(name) + " already hooked"
        );
        return true;
    }

    if (*original == nullptr)
        *original = *target;

    DWORD oldProtect = 0;

    if (!VirtualProtect(
        target,
        sizeof(void*),
        PAGE_EXECUTE_READWRITE,
        &oldProtect))
    {
        ContextLog(
            std::string("VirtualProtect failed for ") +
            name
        );
        return false;
    }

    InterlockedExchangePointer(
        target,
        hook
    );

    DWORD unused = 0;

    VirtualProtect(
        target,
        sizeof(void*),
        oldProtect,
        &unused
    );

    ContextLog(
        std::string(name) + " hook installed"
    );

    return true;
}

// ---------------------------------------------------------
// Alternate ID3D11DeviceContext interface-vtable diagnostics
// ---------------------------------------------------------

static void STDMETHODCALLTYPE HookAltDraw(
    ID3D11DeviceContext* context,
    UINT VertexCount,
    UINT StartVertexLocation)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::Draw",
        g_heartbeatDrawCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::Draw"
    );

    if (hooks && hooks->draw)
    {
        hooks->draw(
            context,
            VertexCount,
            StartVertexLocation
        );
    }
}

static void STDMETHODCALLTYPE HookAltDrawIndexed(
    ID3D11DeviceContext* context,
    UINT IndexCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::DrawIndexed",
        g_heartbeatDrawIndexedCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::DrawIndexed"
    );

    if (hooks && hooks->drawIndexed)
    {
        hooks->drawIndexed(
            context,
            IndexCount,
            StartIndexLocation,
            BaseVertexLocation
        );
    }
}

static void STDMETHODCALLTYPE HookAltDrawInstanced(
    ID3D11DeviceContext* context,
    UINT VertexCountPerInstance,
    UINT InstanceCount,
    UINT StartVertexLocation,
    UINT StartInstanceLocation)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::DrawInstanced",
        g_heartbeatDrawInstancedCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::DrawInstanced"
    );

    if (hooks && hooks->drawInstanced)
    {
        hooks->drawInstanced(
            context,
            VertexCountPerInstance,
            InstanceCount,
            StartVertexLocation,
            StartInstanceLocation
        );
    }
}

static void STDMETHODCALLTYPE HookAltDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    UINT IndexCountPerInstance,
    UINT InstanceCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation,
    UINT StartInstanceLocation)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::DrawIndexedInstanced",
        g_heartbeatDrawIndexedInstancedCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::DrawIndexedInstanced"
    );

    if (hooks && hooks->drawIndexedInstanced)
    {
        hooks->drawIndexedInstanced(
            context,
            IndexCountPerInstance,
            InstanceCount,
            StartIndexLocation,
            BaseVertexLocation,
            StartInstanceLocation
        );
    }
}

static void STDMETHODCALLTYPE HookAltDrawAuto(
    ID3D11DeviceContext* context)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::DrawAuto",
        g_heartbeatDrawAutoCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::DrawAuto"
    );

    if (hooks && hooks->drawAuto)
        hooks->drawAuto(context);
}

static void STDMETHODCALLTYPE HookAltDrawIndexedInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::DrawIndexedInstancedIndirect",
        g_heartbeatDrawIndexedIndirectCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::DrawIndexedInstancedIndirect"
    );

    if (hooks &&
        hooks->drawIndexedInstancedIndirect)
    {
        hooks->drawIndexedInstancedIndirect(
            context,
            args,
            offset
        );
    }
}

static void STDMETHODCALLTYPE HookAltDrawInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    auto* hooks = FindAltContextHooks(context);

    LogDrawHookHeartbeat(
        "AltCtx::DrawInstancedIndirect",
        g_heartbeatDrawIndirectCount
    );

    LogDrawProjectionCorrelation(
        context,
        "AltCtx::DrawInstancedIndirect"
    );

    if (hooks &&
        hooks->drawInstancedIndirect)
    {
        hooks->drawInstancedIndirect(
            context,
            args,
            offset
        );
    }
}

static bool PatchAltContextEntry(
    void** vtable,
    size_t index,
    void* hook,
    void** original)
{
    if (!vtable || !hook || !original)
        return false;

    DWORD oldProtect = 0;

    if (!VirtualProtect(
        &vtable[index],
        sizeof(void*),
        PAGE_EXECUTE_READWRITE,
        &oldProtect))
    {
        return false;
    }

    *original = vtable[index];
    vtable[index] = hook;

    DWORD dummy = 0;
    VirtualProtect(
        &vtable[index],
        sizeof(void*),
        oldProtect,
        &dummy);

    FlushInstructionCache(
        GetCurrentProcess(),
        &vtable[index],
        sizeof(void*));

    return true;
}

static void InstallAltContextVtableHooks(
    IUnknown* iface,
    const char* interfaceName)
{
    if (!iface)
        return;

    auto* context =
        reinterpret_cast<ID3D11DeviceContext*>(iface);

    void** vtable =
        *reinterpret_cast<void***>(context);

    std::ostringstream log;
    log
        << "*** CONTEXT INTERFACE PROBE"
        << " Interface="
        << (interfaceName ? interfaceName : "Unknown")
        << " Ptr=" << iface
        << " VTable=" << vtable
        << " DrawIndexed[12]=" << vtable[12]
        << " Draw[13]=" << vtable[13]
        << " DrawIndexedInstanced[20]=" << vtable[20]
        << " DrawInstanced[21]=" << vtable[21]
        << " BaseVTable=" << g_baseImmediateContextVtable;

    ContextLog(log.str());

    if (vtable == g_baseImmediateContextVtable)
    {
        ContextLog(
            std::string("*** CONTEXT INTERFACE SHARES BASE VTABLE Interface=") +
            (interfaceName ? interfaceName : "Unknown")
        );
        return;
    }

    for (auto& entry : g_altContextHooks)
    {
        if (entry.used &&
            entry.vtable == vtable)
        {
            ContextLog(
                std::string("*** CONTEXT INTERFACE VTABLE ALREADY PATCHED Interface=") +
                (interfaceName ? interfaceName : "Unknown")
            );
            return;
        }
    }

    AltContextVtableHooks* slot = nullptr;

    for (auto& entry : g_altContextHooks)
    {
        if (!entry.used)
        {
            slot = &entry;
            break;
        }
    }

    if (!slot)
    {
        ContextLog(
            "*** NO FREE ALT CONTEXT VTABLE HOOK SLOT"
        );
        return;
    }

    slot->used = true;
    slot->vtable = vtable;
    slot->interfaceName = interfaceName;

    PatchAltContextEntry(
        vtable, 12,
        reinterpret_cast<void*>(&HookAltDrawIndexed),
        reinterpret_cast<void**>(&slot->drawIndexed));

    PatchAltContextEntry(
        vtable, 13,
        reinterpret_cast<void*>(&HookAltDraw),
        reinterpret_cast<void**>(&slot->draw));

    PatchAltContextEntry(
        vtable, 20,
        reinterpret_cast<void*>(&HookAltDrawIndexedInstanced),
        reinterpret_cast<void**>(&slot->drawIndexedInstanced));

    PatchAltContextEntry(
        vtable, 21,
        reinterpret_cast<void*>(&HookAltDrawInstanced),
        reinterpret_cast<void**>(&slot->drawInstanced));

    PatchAltContextEntry(
        vtable, 38,
        reinterpret_cast<void*>(&HookAltDrawAuto),
        reinterpret_cast<void**>(&slot->drawAuto));

    PatchAltContextEntry(
        vtable, 39,
        reinterpret_cast<void*>(&HookAltDrawIndexedInstancedIndirect),
        reinterpret_cast<void**>(&slot->drawIndexedInstancedIndirect));

    PatchAltContextEntry(
        vtable, 40,
        reinterpret_cast<void*>(&HookAltDrawInstancedIndirect),
        reinterpret_cast<void**>(&slot->drawInstancedIndirect));

    ContextLog(
        std::string("*** ALT CONTEXT VTABLE DRAW HOOKS INSTALLED Interface=") +
        (interfaceName ? interfaceName : "Unknown")
    );
}

static void ProbeImmediateContextInterfaces(
    ID3D11DeviceContext* context)
{
    if (!context)
        return;

    g_baseImmediateContextVtable =
        *reinterpret_cast<void***>(context);

    {
        std::ostringstream log;
        log
            << "*** BASE CONTEXT PROBE"
            << " Ptr=" << context
            << " VTable=" << g_baseImmediateContextVtable
            << " DrawIndexed[12]="
            << g_baseImmediateContextVtable[12]
            << " Draw[13]="
            << g_baseImmediateContextVtable[13]
            << " DrawIndexedInstanced[20]="
            << g_baseImmediateContextVtable[20]
            << " DrawInstanced[21]="
            << g_baseImmediateContextVtable[21];

        ContextLog(log.str());
    }

    struct ProbeItem
    {
        REFIID iid;
        const char* name;
    };

    const ProbeItem probes[] =
    {
        { __uuidof(ID3D11DeviceContext1), "ID3D11DeviceContext1" },
        { __uuidof(ID3D11DeviceContext2), "ID3D11DeviceContext2" },
        { __uuidof(ID3D11DeviceContext3), "ID3D11DeviceContext3" },
        { __uuidof(ID3D11DeviceContext4), "ID3D11DeviceContext4" },
    };

    for (const auto& probe : probes)
    {
        IUnknown* iface = nullptr;

        const HRESULT hr =
            context->QueryInterface(
                probe.iid,
                reinterpret_cast<void**>(&iface)
            );

        std::ostringstream log;
        log
            << "*** CONTEXT QUERYINTERFACE"
            << " Interface=" << probe.name
            << " HRESULT=0x"
            << std::hex
            << static_cast<unsigned long>(hr)
            << std::dec
            << " Ptr=" << iface;

        ContextLog(log.str());

        if (SUCCEEDED(hr) && iface)
        {
            InstallAltContextVtableHooks(
                iface,
                probe.name
            );

            iface->Release();
        }
    }
}

// ---------------------------------------------------------
// Deferred-context discovery + draw hooks
// ---------------------------------------------------------

static void STDMETHODCALLTYPE HookDeferredDraw(
    ID3D11DeviceContext* context,
    UINT VertexCount,
    UINT StartVertexLocation)
{
    if (g_insideSSSRecording)
    {
        if (g_deferredOriginalDraw)
            g_deferredOriginalDraw(context, VertexCount, StartVertexLocation);
        return;
    }

    LogDrawHookHeartbeat(
        "Deferred::Draw",
        g_heartbeatDrawCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::Draw"
    );

    if (g_deferredOriginalDraw)
    {
        g_deferredOriginalDraw(
            context,
            VertexCount,
            StartVertexLocation
        );
    }
}

static void STDMETHODCALLTYPE HookDeferredDrawIndexed(
    ID3D11DeviceContext* context,
    UINT IndexCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation)
{
    LogDrawHookHeartbeat(
        "Deferred::DrawIndexed",
        g_heartbeatDrawIndexedCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::DrawIndexed"
    );

    if (g_deferredOriginalDrawIndexed)
    {
        g_deferredOriginalDrawIndexed(
            context,
            IndexCount,
            StartIndexLocation,
            BaseVertexLocation
        );
    }
}

static void STDMETHODCALLTYPE HookDeferredDrawInstanced(
    ID3D11DeviceContext* context,
    UINT VertexCountPerInstance,
    UINT InstanceCount,
    UINT StartVertexLocation,
    UINT StartInstanceLocation)
{
    LogDrawHookHeartbeat(
        "Deferred::DrawInstanced",
        g_heartbeatDrawInstancedCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::DrawInstanced"
    );

    if (g_deferredOriginalDrawInstanced)
    {
        g_deferredOriginalDrawInstanced(
            context,
            VertexCountPerInstance,
            InstanceCount,
            StartVertexLocation,
            StartInstanceLocation
        );
    }
}

static void STDMETHODCALLTYPE HookDeferredDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    UINT IndexCountPerInstance,
    UINT InstanceCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation,
    UINT StartInstanceLocation)
{
    LogDrawHookHeartbeat(
        "Deferred::DrawIndexedInstanced",
        g_heartbeatDrawIndexedInstancedCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::DrawIndexedInstanced"
    );

    if (g_deferredOriginalDrawIndexedInstanced)
    {
        g_deferredOriginalDrawIndexedInstanced(
            context,
            IndexCountPerInstance,
            InstanceCount,
            StartIndexLocation,
            BaseVertexLocation,
            StartInstanceLocation
        );
    }
}

static void STDMETHODCALLTYPE HookDeferredDrawAuto(
    ID3D11DeviceContext* context)
{
    LogDrawHookHeartbeat(
        "Deferred::DrawAuto",
        g_heartbeatDrawAutoCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::DrawAuto"
    );

    if (g_deferredOriginalDrawAuto)
        g_deferredOriginalDrawAuto(context);
}

static void STDMETHODCALLTYPE HookDeferredDrawIndexedInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    LogDrawHookHeartbeat(
        "Deferred::DrawIndexedInstancedIndirect",
        g_heartbeatDrawIndexedIndirectCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::DrawIndexedInstancedIndirect"
    );

    if (g_deferredOriginalDrawIndexedInstancedIndirect)
    {
        g_deferredOriginalDrawIndexedInstancedIndirect(
            context,
            args,
            offset
        );
    }
}

static void STDMETHODCALLTYPE HookDeferredDrawInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* args,
    UINT offset)
{
    LogDrawHookHeartbeat(
        "Deferred::DrawInstancedIndirect",
        g_heartbeatDrawIndirectCount
    );

    LogDrawProjectionCorrelation(
        context,
        "Deferred::DrawInstancedIndirect"
    );

    if (g_deferredOriginalDrawInstancedIndirect)
    {
        g_deferredOriginalDrawInstancedIndirect(
            context,
            args,
            offset
        );
    }
}

static void InstallDeferredDrawHooks(
    ID3D11DeviceContext* context)
{
    if (!context)
        return;

    void** vtable =
        *reinterpret_cast<void***>(context);

    std::ostringstream foundLog;
    foundLog
        << "*** DEFERRED CONTEXT OBSERVED"
        << " Context=" << context
        << " VTable=" << vtable
        << " Frame="
        << g_frame.load(std::memory_order_relaxed);

    ContextLog(foundLog.str());

    // Usually all deferred contexts share one runtime vtable.
    // If a second distinct deferred-context vtable appears, do not
    // blindly reuse originals captured from the first one.
    if (g_deferredContextVtable &&
        g_deferredContextVtable != vtable)
    {
        std::ostringstream log;
        log
            << "*** DEFERRED CONTEXT VTABLE DIFFERENT -- NOT PATCHED"
            << " Context=" << context
            << " FirstVTable=" << g_deferredContextVtable
            << " NewVTable=" << vtable;

        ContextLog(log.str());
        return;
    }

    if (!g_deferredContextVtable)
        g_deferredContextVtable = vtable;

    PatchContextEntry(
        vtable,
        12,
        reinterpret_cast<void*>(&HookDeferredDrawIndexed),
        reinterpret_cast<void**>(&g_deferredOriginalDrawIndexed),
        "DeferredContext::DrawIndexed"
    );

    PatchContextEntry(
        vtable,
        13,
        reinterpret_cast<void*>(&HookDeferredDraw),
        reinterpret_cast<void**>(&g_deferredOriginalDraw),
        "DeferredContext::Draw"
    );

    PatchContextEntry(
        vtable,
        20,
        reinterpret_cast<void*>(&HookDeferredDrawIndexedInstanced),
        reinterpret_cast<void**>(&g_deferredOriginalDrawIndexedInstanced),
        "DeferredContext::DrawIndexedInstanced"
    );

    PatchContextEntry(
        vtable,
        21,
        reinterpret_cast<void*>(&HookDeferredDrawInstanced),
        reinterpret_cast<void**>(&g_deferredOriginalDrawInstanced),
        "DeferredContext::DrawInstanced"
    );

    PatchContextEntry(
        vtable,
        38,
        reinterpret_cast<void*>(&HookDeferredDrawAuto),
        reinterpret_cast<void**>(&g_deferredOriginalDrawAuto),
        "DeferredContext::DrawAuto"
    );

    PatchContextEntry(
        vtable,
        39,
        reinterpret_cast<void*>(&HookDeferredDrawIndexedInstancedIndirect),
        reinterpret_cast<void**>(&g_deferredOriginalDrawIndexedInstancedIndirect),
        "DeferredContext::DrawIndexedInstancedIndirect"
    );

    PatchContextEntry(
        vtable,
        40,
        reinterpret_cast<void*>(&HookDeferredDrawInstancedIndirect),
        reinterpret_cast<void**>(&g_deferredOriginalDrawInstancedIndirect),
        "DeferredContext::DrawInstancedIndirect"
    );
}

static HRESULT STDMETHODCALLTYPE HookCreateDeferredContext(
    ID3D11Device* device,
    UINT ContextFlags,
    ID3D11DeviceContext** ppDeferredContext)
{
    if (!g_originalCreateDeferredContext)
        return E_FAIL;

    const HRESULT hr =
        g_originalCreateDeferredContext(
            device,
            ContextFlags,
            ppDeferredContext
        );

    const uint64_t createIndex =
        g_deferredContextCreateCount.fetch_add(
            1,
            std::memory_order_relaxed
        ) + 1;

    std::ostringstream log;
    log
        << "*** CREATE DEFERRED CONTEXT"
        << " Count=" << createIndex
        << " Flags=0x"
        << std::hex << ContextFlags
        << " HRESULT=0x"
        << static_cast<unsigned long>(hr)
        << std::dec;

    if (SUCCEEDED(hr) &&
        ppDeferredContext &&
        *ppDeferredContext)
    {
        void** deferredVtable =
            *reinterpret_cast<void***>(
                *ppDeferredContext
                );

        log
            << " Context="
            << *ppDeferredContext
            << " VTable="
            << deferredVtable;
    }
    else
    {
        log << " Context=NULL";
    }

    ContextLog(log.str());

    if (SUCCEEDED(hr) &&
        ppDeferredContext &&
        *ppDeferredContext)
    {
        InstallDeferredDrawHooks(
            *ppDeferredContext
        );
    }

    return hr;
}

static void InstallCreateDeferredContextHook(
    ID3D11DeviceContext* context)
{
    if (!context)
        return;

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);

    if (!device)
    {
        ContextLog(
            "*** CreateDeferredContext hook: context->GetDevice returned NULL"
        );
        return;
    }

    void** deviceVtable =
        *reinterpret_cast<void***>(device);

    std::ostringstream log;
    log
        << "*** DEVICE VTABLE FOR DEFERRED HOOK"
        << " Device=" << device
        << " VTable=" << deviceVtable
        << " CreateDeferredContextSlot27="
        << deviceVtable[27];

    ContextLog(log.str());

    PatchContextEntry(
        deviceVtable,
        27,
        reinterpret_cast<void*>(&HookCreateDeferredContext),
        reinterpret_cast<void**>(&g_originalCreateDeferredContext),
        "ID3D11Device::CreateDeferredContext"
    );

    device->Release();
}

// ---------------------------------------------------------
// Install context hooks
// ---------------------------------------------------------


// Diagnostic-only: sample the render target immediately after a post-process
// draw. This checks the DRAW OUTPUT, not merely whether its input SRV is bound.
// A bounded staging readback deliberately stalls the GPU for only the first
// three post-handoff draws. Remove this probe after identifying the pass.
static void ProbeDLSSPostDrawOutput(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* rtv,
    unsigned int sequence)
{
    if (!context || !rtv)
        return;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);
    if (!resource)
    {
        ContextLog("*** DLSS POST DRAW OUTPUT: RTV GetResource returned null");
        return;
    }

    ID3D11Texture2D* source = nullptr;
    const HRESULT queryHR = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&source));
    resource->Release();
    if (FAILED(queryHR) || !source)
    {
        ContextLog("*** DLSS POST DRAW OUTPUT: RTV resource is not Texture2D");
        return;
    }

    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);

    std::ostringstream identity;
    identity << "*** DLSS POST DRAW TARGET Frame=" << frame
        << " Sequence=" << sequence
        << " Texture=" << source
        << " Size=" << desc.Width << "x" << desc.Height
        << " Format=" << static_cast<unsigned int>(desc.Format)
        << " BindFlags=0x" << std::hex << desc.BindFlags << std::dec
        << " Mips=" << desc.MipLevels
        << " Arrays=" << desc.ArraySize
        << " Samples=" << desc.SampleDesc.Count;
    ContextLog(identity.str());

    const bool rgba8 =
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        desc.Format == DXGI_FORMAT_R8G8B8A8_SNORM ||
        desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (!rgba8 || desc.Width == 0 || desc.Height == 0 ||
        desc.SampleDesc.Count != 1 || desc.ArraySize != 1 ||
        desc.MipLevels != 1)
    {
        ContextLog("*** DLSS POST DRAW OUTPUT: readback skipped (non-RGBA8 or non-simple texture)");
        source->Release();
        return;
    }

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
    {
        source->Release();
        ContextLog("*** DLSS POST DRAW OUTPUT: no device");
        return;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    const HRESULT createHR = device->CreateTexture2D(
        &stagingDesc, nullptr, &staging);
    device->Release();
    if (FAILED(createHR) || !staging)
    {
        ContextLog("*** DLSS POST DRAW OUTPUT: staging CreateTexture2D failed");
        source->Release();
        return;
    }

    context->CopyResource(staging, source);
    source->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT mapHR = context->Map(
        staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(mapHR) || !mapped.pData)
    {
        ContextLog("*** DLSS POST DRAW OUTPUT: staging Map failed");
        staging->Release();
        return;
    }

    unsigned int nonBlack = 0;
    unsigned int maxRGB = 0;
    unsigned int minRGB = 255;
    unsigned int minAlpha = 255;
    unsigned int maxAlpha = 0;
    for (unsigned int gy = 0; gy < 8; ++gy)
    {
        const UINT y = ((gy * 2 + 1) * desc.Height) / 16;
        const unsigned char* row =
            static_cast<const unsigned char*>(mapped.pData) +
            static_cast<size_t>(y) * mapped.RowPitch;
        for (unsigned int gx = 0; gx < 8; ++gx)
        {
            const UINT x = ((gx * 2 + 1) * desc.Width) / 16;
            const unsigned char* px = row + static_cast<size_t>(x) * 4u;
            const unsigned int a = px[3];
            // SNORM uses signed channels; non-zero magnitude still proves
            // non-black data. For ordinary UNORM formats channels are 0..255.
            const unsigned int r = px[0];
            const unsigned int g = px[1];
            const unsigned int b = px[2];
            const unsigned int localMax = (std::max)(r, (std::max)(g, b));
            const unsigned int localMin = (std::min)(r, (std::min)(g, b));
            if (localMax > 2u) ++nonBlack;
            maxRGB = (std::max)(maxRGB, localMax);
            minRGB = (std::min)(minRGB, localMin);
            maxAlpha = (std::max)(maxAlpha, a);
            minAlpha = (std::min)(minAlpha, a);
        }
    }
    context->Unmap(staging, 0);
    staging->Release();
    std::ostringstream result;
    result << "*** DLSS POST DRAW OUTPUT Frame=" << frame
        << " Sequence=" << sequence
        << " NonBlack=" << nonBlack << "/64"
        << " MinRGB=" << minRGB
        << " MaxRGB=" << maxRGB
        << " AlphaRange=" << minAlpha << ".." << maxAlpha;
    ContextLog(result.str());
}

// Bounded, read-only probe of the exact inputs to the FIRST full-resolution
// postprocess draw. Avoids speculative changes to shaders or render targets.
static void ProbeDLSSFirstPostPassInputs(ID3D11DeviceContext* context)
{
    static bool s_done = false;
    if (s_done || !context || !IsDLSSPostProcessFrame()) return;

    ID3D11RenderTargetView* drawRTV = nullptr;
    context->OMGetRenderTargets(1, &drawRTV, nullptr);
    if (!drawRTV) return;

    ID3D11Resource* drawResource = nullptr;
    drawRTV->GetResource(&drawResource);
    drawRTV->Release();
    if (!drawResource) return;

    ID3D11Texture2D* drawTexture = nullptr;
    drawResource->QueryInterface(__uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&drawTexture));
    drawResource->Release();
    if (!drawTexture) return;

    D3D11_TEXTURE2D_DESC drawDesc{};
    drawTexture->GetDesc(&drawDesc);
    drawTexture->Release();
    if (drawDesc.Width != DLSSOutputWidth() || drawDesc.Height != DLSSOutputHeight())
        return;

    ID3D11ShaderResourceView* ps0 = nullptr;
    context->PSGetShaderResources(0, 1, &ps0);
    const bool isWorld = ps0 &&
        ViewUsesTexture2D(ps0, g_worldSceneColorTexture);
    if (ps0) ps0->Release();
    if (!isWorld) return;

    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) return;
    s_done = true;

    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    {
        ID3D11PixelShader* shader = nullptr;
        context->PSGetShader(&shader, nullptr, nullptr);
        std::ostringstream log;
        log << "*** DLSS FULLRES INPUT PROBE Frame=" << frame
            << " PS=" << shader
            << " RTVSize=" << drawDesc.Width << "x" << drawDesc.Height;
        ContextLog(log.str());
        if (shader) shader->Release();
    }

    ID3D11BlendState* blend = nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0;
    context->OMGetBlendState(&blend, blendFactor, &sampleMask);
    ID3D11DepthStencilState* depthState = nullptr;
    UINT stencilRef = 0;
    context->OMGetDepthStencilState(&depthState, &stencilRef);
    ID3D11DepthStencilView* boundDSV = nullptr;
    context->OMGetRenderTargets(0, nullptr, &boundDSV);

    D3D11_BLEND_DESC blendDesc{};
    if (blend) blend->GetDesc(&blendDesc);
    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    if (depthState) depthState->GetDesc(&dsDesc);
    {
        std::ostringstream ss;
        ss << "*** DLSS FIRST PASS PIPELINE Frame=" << frame
           << " BlendEnabled=" << (blend ? blendDesc.RenderTarget[0].BlendEnable : 0)
           << " SrcBlend=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].SrcBlend) : -1)
           << " DstBlend=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].DestBlend) : -1)
           << " BlendOp=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].BlendOp) : -1)
           << " WriteMask=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].RenderTargetWriteMask) : 15)
           << " SampleMask=" << sampleMask
           << " DepthEnabled=" << (depthState ? dsDesc.DepthEnable : 0)
           << " DepthWrite=" << (depthState ? static_cast<int>(dsDesc.DepthWriteMask) : -1)
           << " DSV=" << boundDSV
           << " OriginalWorldDSV=" << (ViewUsesTexture2D(boundDSV,g_worldDepthTexture) ? 1 : 0);
        ContextLog(ss.str());
    }
    if (boundDSV) boundDSV->Release();
    if (blend) blend->Release();
    if (depthState) depthState->Release();

    // Scissor/viewport can suppress all visible pixels despite a valid PS SRV.
    {
        ID3D11RasterizerState* raster = nullptr;
        context->RSGetState(&raster);
        D3D11_RASTERIZER_DESC rasterDesc{};
        if (raster) raster->GetDesc(&rasterDesc);
        UINT nViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        context->RSGetViewports(&nViewports, viewports);
        UINT nScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        context->RSGetScissorRects(&nScissors, scissors);
        std::ostringstream log;
        log << "*** DLSS FULLRES RASTER Frame=" << frame
            << " Raster=" << raster
            << " ScissorEnabled=" << (raster ? rasterDesc.ScissorEnable : 0)
            << " Cull=" << (raster ? static_cast<int>(rasterDesc.CullMode) : -1)
            << " Viewports=" << nViewports << " Scissors=" << nScissors;
        if (nViewports)
            log << " VP0={" << viewports[0].TopLeftX << ","
                << viewports[0].TopLeftY << ","
                << viewports[0].Width << ","
                << viewports[0].Height << "}";
        if (nScissors)
            log << " Scissor0={" << scissors[0].left << ","
                << scissors[0].top << ","
                << scissors[0].right << ","
                << scissors[0].bottom << "}";
        ContextLog(log.str());
        if (raster) raster->Release();
    }

    // Dynamic PS CB0 cannot be mapped for CPU read directly. Copy to a
    // staging buffer and inspect a bounded prefix without changing bindings.
    {
        ID3D11Buffer* cb = nullptr;
        context->PSGetConstantBuffers(0, 1, &cb);
        if (!cb)
        {
            ContextLog("*** DLSS FULLRES PS CB0 Frame=" +
                std::to_string(frame) + " Buffer=NULL");
        }
        else
        {
            D3D11_BUFFER_DESC desc{};
            cb->GetDesc(&desc);
            std::ostringstream log;
            log << "*** DLSS FULLRES PS CB0 Frame=" << frame
                << " Buffer=" << cb
                << " Bytes=" << desc.ByteWidth
                << " Usage=" << static_cast<int>(desc.Usage);
            if (desc.ByteWidth)
            {
                D3D11_BUFFER_DESC stagingDesc = desc;
                stagingDesc.Usage = D3D11_USAGE_STAGING;
                stagingDesc.BindFlags = 0;
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                stagingDesc.MiscFlags = 0;
                ID3D11Buffer* staging = nullptr;
                HRESULT hr = device->CreateBuffer(&stagingDesc, nullptr, &staging);
                if (SUCCEEDED(hr) && staging)
                {
                    context->CopyResource(staging, cb);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
                    if (SUCCEEDED(hr) && mapped.pData)
                    {
                        const UINT count = (std::min)(desc.ByteWidth / 4u, 32u);
                        const float* values = static_cast<const float*>(mapped.pData);
                        log << " FloatPrefix={";
                        for (UINT i = 0; i < count; ++i)
                            log << (i ? "," : "") << values[i];
                        log << "}";
                        context->Unmap(staging, 0);
                    }
                    else
                        log << " MapHR=0x" << std::hex << static_cast<unsigned long>(hr);
                    staging->Release();
                }
                else
                    log << " StagingHR=0x" << std::hex << static_cast<unsigned long>(hr);
            }
            ContextLog(log.str());
            cb->Release();
        }
    }

    ID3D11ShaderResourceView* inputs[8]{};
    context->PSGetShaderResources(0, 8, inputs);
    for (UINT slot = 0; slot < 8; ++slot)
    {
        ID3D11ShaderResourceView* view = inputs[slot];
        if (!view) continue;
        ID3D11Resource* resource = nullptr;
        view->GetResource(&resource);
        ID3D11Texture2D* tex = nullptr;
        if (resource)
        {
            resource->QueryInterface(__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&tex));
            resource->Release();
        }
        if (!tex) continue;
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        view->GetDesc(&vd);
        const bool isOriginalDepth = tex == g_worldDepthTexture;
        const bool isLowResDepth = tex == g_dlssWorldDepthTexture;
        const bool isWorldColor = tex == g_worldSceneColorTexture;
        const bool rgba8 = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
            desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
            desc.Format == DXGI_FORMAT_R8G8B8A8_SNORM ||
            desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
            desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        const bool single = desc.SampleDesc.Count == 1 &&
            desc.ArraySize == 1 && desc.MipLevels == 1;
        std::ostringstream ss;
        ss << "*** DLSS FIRST PASS INPUT Frame=" << frame
           << " Slot=" << slot << " Texture=" << tex
           << " Size=" << desc.Width << "x" << desc.Height
           << " Format=" << static_cast<int>(desc.Format)
           << " SRVFormat=" << static_cast<int>(vd.Format)
           << " WorldColor=" << (isWorldColor ? 1 : 0)
           << " OriginalDepth=" << (isOriginalDepth ? 1 : 0)
           << " LowResDepth=" << (isLowResDepth ? 1 : 0);
        if (rgba8 && single)
        {
            D3D11_TEXTURE2D_DESC stagingDesc = desc;
            stagingDesc.Usage = D3D11_USAGE_STAGING;
            stagingDesc.BindFlags = 0;
            stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            stagingDesc.MiscFlags = 0;
            ID3D11Texture2D* staging = nullptr;
            HRESULT hr = device->CreateTexture2D(&stagingDesc, nullptr, &staging);
            if (SUCCEEDED(hr) && staging)
            {
                context->CopyResource(staging, tex);
                D3D11_MAPPED_SUBRESOURCE mapped{};
                hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
                if (SUCCEEDED(hr) && mapped.pData)
                {
                    UINT nonBlack=0, minRGB=255, maxRGB=0, minAlpha=255, maxAlpha=0;
                    for (UINT y=0;y<8;++y)
                    {
                        UINT py=((2*y+1)*desc.Height)/16;
                        const auto* row=static_cast<const unsigned char*>(mapped.pData)
                            + static_cast<size_t>(py)*mapped.RowPitch;
                        for (UINT x=0;x<8;++x)
                        {
                            UINT px=((2*x+1)*desc.Width)/16;
                            const auto* pixel=row+static_cast<size_t>(px)*4;
                            UINT lo=(std::min)(pixel[0],(std::min)(pixel[1],pixel[2]));
                            UINT hi=(std::max)(pixel[0],(std::max)(pixel[1],pixel[2]));
                            minRGB=(std::min)(minRGB,lo);
                            maxRGB=(std::max)(maxRGB,hi);
                            if(hi>2) ++nonBlack;
                            minAlpha=(std::min)(minAlpha,static_cast<UINT>(pixel[3]));
                            maxAlpha=(std::max)(maxAlpha,static_cast<UINT>(pixel[3]));
                        }
                    }
                    context->Unmap(staging,0);
                    ss << " NonBlack=" << nonBlack << "/64"
                       << " MinRGB=" << minRGB << " MaxRGB=" << maxRGB
                       << " AlphaRange=" << minAlpha << ".." << maxAlpha;
                }
                else ss << " ReadbackMapHR=0x" << std::hex << static_cast<unsigned int>(hr);
                staging->Release();
            }
            else ss << " StagingHR=0x" << std::hex << static_cast<unsigned int>(hr);
        }
        else ss << " Readback=unsupported-format-or-layout";
        ContextLog(ss.str());
        tex->Release();
    }
    for (auto*& v : inputs) if (v) v->Release();
    device->Release();
}

static void ProbeFirstPostHandoffDraw(
    ID3D11DeviceContext* context,
    const char* drawType)
{
    // Target-identity diagnostic: KEX can run many 1280x720 bloom passes
    // before its 2560x1440 full-resolution composition. Draw sequence
    // numbers therefore cannot identify a full-resolution pass.
    static uint64_t s_probeFrame = UINT64_MAX;
    static unsigned int s_frameDrawSequence = 0;
    static unsigned int s_frameFullResCount = 0;
    static unsigned int s_completedFrames = 0;

    if (!context || !IsDLSSPostProcessFrame() ||
        s_completedFrames >= 2)
        return;

    const uint64_t frame =
        g_frame.load(std::memory_order_relaxed);

    if (s_probeFrame != frame)
    {
        if (s_probeFrame != UINT64_MAX)
            ++s_completedFrames;
        s_probeFrame = frame;
        s_frameDrawSequence = 0;
        s_frameFullResCount = 0;
        if (s_completedFrames >= 2)
            return;
    }

    ++s_frameDrawSequence;
    if (s_frameFullResCount >= 6)
        return;

    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return;

    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);
    ID3D11Texture2D* target = nullptr;
    if (resource)
    {
        resource->QueryInterface(__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&target));
        resource->Release();
    }
    D3D11_TEXTURE2D_DESC desc{};
    if (target)
    {
        target->GetDesc(&desc);
        target->Release();
    }

    // Probe actual 2560x1440 targets only, independent of draw order
    // or the viewport KEX happens to have bound.
    if (desc.Width != DLSSOutputWidth() || desc.Height != DLSSOutputHeight())
    {
        rtv->Release();
        return;
    }

    ++s_frameFullResCount;
    ID3D11ShaderResourceView* ps[8]{};
    context->PSGetShaderResources(0, 8, ps);
    ID3D11PixelShader* shader = nullptr;
    context->PSGetShader(&shader, nullptr, nullptr);
    D3D11_VIEWPORT viewport{};
    UINT viewportCount = 1;
    context->RSGetViewports(&viewportCount, &viewport);

    std::ostringstream ss;
    ss << "*** DLSS FULLRES DRAW Frame=" << frame
       << " Draw=" << drawType
       << " Sequence=" << s_frameDrawSequence
       << " FullResIndex=" << s_frameFullResCount
       << " RTV=" << rtv
       << " PixelShader=" << shader
       << " Viewport=" << viewport.Width << "x" << viewport.Height;
    bool worldBound = false;
    for (unsigned int i = 0; i < 8; ++i)
    {
        ss << " PS" << i << "=" << ps[i];
        if (ps[i] && ViewUsesTexture2D(ps[i], g_worldSceneColorTexture))
        {
            ss << "(WORLD)";
            worldBound = true;
        }
    }
    ss << " WorldSRVBound=" << (worldBound ? 1 : 0);
    ContextLog(ss.str());

    // Readback is deliberately bounded to six passes per frame and two
    // frames. The existing output probe logs the exact target texture.
    ProbeDLSSPostDrawOutput(context, rtv, s_frameDrawSequence);

    for (auto*& view : ps)
        if (view) view->Release();
    if (shader) shader->Release();
    rtv->Release();
}


// FINAL-BACKBUFFER A/B: investigate the indexed draw immediately after the
// world-composite draw has actually written the swapchain-sized RTV.
// Diagnostic mode 0: run and sample before/after. A/B mode 1: omit ONLY this
// first indexed draw each frame. Revert A/B mode after testing.
#ifndef SS2_DLSS_SKIP_SUSPECT_FINAL_INDEXED_DRAW
#define SS2_DLSS_SKIP_SUSPECT_FINAL_INDEXED_DRAW 0
#endif
static uint64_t g_dlssCompositedBackbufferFrame = UINT64_MAX;

static bool IsDLSSBackbufferRTV(ID3D11DeviceContext* context,
                               ID3D11RenderTargetView** outRTV)
{
    if (outRTV) *outRTV = nullptr;
    if (!context) return false;
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return false;
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    ID3D11Texture2D* tex = nullptr;
    if (res)
    {
        res->QueryInterface(__uuidof(ID3D11Texture2D),
                            reinterpret_cast<void**>(&tex));
        res->Release();
    }
    D3D11_TEXTURE2D_DESC desc{};
    if (tex) { tex->GetDesc(&desc); tex->Release(); }
    const bool isBackbuffer =
        desc.Width == DLSSOutputWidth() && desc.Height == DLSSOutputHeight() &&
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
        desc.BindFlags == D3D11_BIND_RENDER_TARGET &&
        desc.SampleDesc.Count == 1;
    if (isBackbuffer && outRTV) *outRTV = rtv;
    else rtv->Release();
    return isBackbuffer;
}

static void MarkDLSSCompositedBackbuffer(ID3D11DeviceContext* context)
{
    if (!context || !IsDLSSPostProcessFrame()) return;
    ID3D11RenderTargetView* rtv = nullptr;
    if (!IsDLSSBackbufferRTV(context, &rtv)) return;
    rtv->Release();
    ID3D11ShaderResourceView* srv = nullptr;
    context->PSGetShaderResources(0, 1, &srv);
    const bool worldInput = srv &&
        ViewUsesTexture2D(srv, g_worldSceneColorTexture);
    if (srv) srv->Release();
    if (!worldInput) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    g_dlssCompositedBackbufferFrame = frame;
    static uint64_t s_loggedFrame = UINT64_MAX;
    if (s_loggedFrame != frame && frame < 100000)
    {
        s_loggedFrame = frame;
        if (frame < 1100)
            ContextLog("*** DLSS FINAL A/B WORLD COMPOSITED Frame=" +
                       std::to_string(frame));
    }
}

// Inspect the actual alpha-blended overlay source without changing rendering.
static void ProbeDLSSFinalOverlaySource(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* sourceSRV,
    uint64_t frame)
{
    if (!sourceSRV || !context)
    {
        ContextLog("*** DLSS FINAL OVERLAY SOURCE Frame=" +
            std::to_string(frame) + " PS0=NULL");
        return;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    sourceSRV->GetDesc(&srvDesc);
    ID3D11Resource* resource = nullptr;
    sourceSRV->GetResource(&resource);
    if (!resource) return;
    ID3D11Texture2D* texture = nullptr;
    const HRESULT queryHR = resource->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&texture));
    resource->Release();
    std::ostringstream log;
    log << "*** DLSS FINAL OVERLAY SOURCE Frame=" << frame
        << " SRV=" << sourceSRV
        << " SRVDimension=" << static_cast<UINT>(srvDesc.ViewDimension)
        << " SRVFormat=" << static_cast<UINT>(srvDesc.Format);
    if (FAILED(queryHR) || !texture)
    {
        log << " NotTexture2D QueryHR=0x" << std::hex
            << static_cast<unsigned long>(queryHR);
        ContextLog(log.str());
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    log << " Texture=" << texture
        << " Size=" << desc.Width << "x" << desc.Height
        << " Format=" << static_cast<UINT>(desc.Format)
        << " Mips=" << desc.MipLevels
        << " Arrays=" << desc.ArraySize
        << " Samples=" << desc.SampleDesc.Count
        << " Bind=0x" << std::hex << desc.BindFlags << std::dec;

    const bool rgba8 = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const bool simpleView =
        srvDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
        srvDesc.Texture2D.MostDetailedMip == 0;
    if (!rgba8 || !simpleView ||
        desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height)
    {
        log << " Readback=SKIPPED_UNSUPPORTED_FORMAT_OR_VIEW";
        ContextLog(log.str());
        texture->Release();
        return;
    }
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device)
    {
        texture->Release();
        ContextLog(log.str() + " Readback=NO_DEVICE");
        return;
    }
    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    ID3D11Texture2D* staging = nullptr;
    HRESULT hr = device->CreateTexture2D(&stagingDesc, nullptr, &staging);
    device->Release();
    if (FAILED(hr) || !staging)
    {
        log << " ReadbackCreateHR=0x" << std::hex
            << static_cast<unsigned long>(hr);
        texture->Release();
        ContextLog(log.str());
        return;
    }
    context->CopySubresourceRegion(staging, 0, 0, 0, 0, texture, 0, nullptr);
    texture->Release();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        log << " ReadbackMapHR=0x" << std::hex
            << static_cast<unsigned long>(hr);
        staging->Release();
        ContextLog(log.str());
        return;
    }
    unsigned int nonBlack = 0, opaque = 0, transparent = 0;
    unsigned int minAlpha = 255, maxAlpha = 0, maxRGB = 0;
    for (UINT y = 0; y < 8; ++y)
    {
        const UINT py = ((y * 2 + 1) * desc.Height) / 16;
        const unsigned char* row =
            static_cast<const unsigned char*>(mapped.pData) +
            static_cast<size_t>(py) * mapped.RowPitch;
        for (UINT x = 0; x < 8; ++x)
        {
            const UINT px = ((x * 2 + 1) * desc.Width) / 16;
            const unsigned char* p = row + static_cast<size_t>(px) * 4;
            const unsigned int rgb = (std::max)(
                static_cast<unsigned int>(p[0]),
                (std::max)(static_cast<unsigned int>(p[1]),
                    static_cast<unsigned int>(p[2])));
            if (rgb > 2) ++nonBlack;
            maxRGB = (std::max)(maxRGB, rgb);
            minAlpha = (std::min)(minAlpha, static_cast<unsigned int>(p[3]));
            maxAlpha = (std::max)(maxAlpha, static_cast<unsigned int>(p[3]));
            if (p[3] == 255) ++opaque;
            if (p[3] == 0) ++transparent;
        }
    }
    const unsigned char* centerRow =
        static_cast<const unsigned char*>(mapped.pData) +
        static_cast<size_t>(desc.Height / 2) * mapped.RowPitch;
    const unsigned char* center = centerRow +
        static_cast<size_t>(desc.Width / 2) * 4;
    log << " NonBlack=" << nonBlack << "/64"
        << " Opaque=" << opaque << "/64"
        << " Transparent=" << transparent << "/64"
        << " AlphaRange=" << minAlpha << ".." << maxAlpha
        << " MaxRGB=" << maxRGB
        << " CenterRGBA={" << static_cast<UINT>(center[0]) << ","
        << static_cast<UINT>(center[1]) << ","
        << static_cast<UINT>(center[2]) << ","
        << static_cast<UINT>(center[3]) << "}";
    context->Unmap(staging, 0);
    staging->Release();
    ContextLog(log.str());
}


// ------------------------------------------------------------
// Final indexed compositor: read-only geometry/constant/SRV dump.
// Capture only a bounded byte window from each buffer by copying it to
// a small staging buffer.  Never map or mutate KEX's live GPU buffers.
// ------------------------------------------------------------
static std::string DLSSBufferHex(const unsigned char* bytes, size_t count)
{
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (size_t i = 0; i < count; ++i)
    {
        if (i && i % 16 == 0) out << " |";
        out << ' ' << std::setw(2) << static_cast<unsigned int>(bytes[i]);
    }
    return out.str();
}

static bool DLSSReadBufferWindow(ID3D11DeviceContext* context,
                                 ID3D11Buffer* source,
                                 UINT offset, UINT requested,
                                 std::vector<unsigned char>& result,
                                 std::string& error)
{
    result.clear();
    if (!context || !source) { error = "NULL_BUFFER_OR_CONTEXT"; return false; }
    D3D11_BUFFER_DESC desc{};
    source->GetDesc(&desc);
    if (offset >= desc.ByteWidth || requested == 0)
    {
        error = "OFFSET_OUT_OF_RANGE";
        return false;
    }
    const UINT length = (std::min)(requested, desc.ByteWidth - offset);
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    if (!device) { error = "NO_DEVICE"; return false; }
    D3D11_BUFFER_DESC stagingDesc{};
    stagingDesc.ByteWidth = length;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    // Staging buffer has no bind flags, misc flags or structure stride.
    ID3D11Buffer* staging = nullptr;
    HRESULT hr = device->CreateBuffer(&stagingDesc, nullptr, &staging);
    device->Release();
    if (FAILED(hr) || !staging)
    {
        std::ostringstream os;
        os << "STAGING_CREATE_HR=0x" << std::hex << static_cast<unsigned long>(hr);
        error = os.str();
        return false;
    }
    D3D11_BOX box{};
    box.left = offset;
    box.right = offset + length;
    box.top = 0;
    box.bottom = 1;
    box.front = 0;
    box.back = 1;
    context->CopySubresourceRegion(staging, 0, 0, 0, 0, source, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        std::ostringstream os;
        os << "STAGING_MAP_HR=0x" << std::hex << static_cast<unsigned long>(hr);
        error = os.str();
        staging->Release();
        return false;
    }
    const unsigned char* src = static_cast<const unsigned char*>(mapped.pData);
    result.assign(src, src + length);
    context->Unmap(staging, 0);
    staging->Release();
    return true;
}

static void DLSSLogBufferWindow(ID3D11DeviceContext* context,
                                ID3D11Buffer* buffer,
                                UINT frame, const std::string& label,
                                UINT offset, UINT length,
                                bool numeric)
{
    if (!buffer)
    {
        ContextLog("*** DLSS FINAL BUFFER Frame=" + std::to_string(frame) +
                   " Name=" + label + " Buffer=NULL");
        return;
    }
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    std::ostringstream header;
    header << "*** DLSS FINAL BUFFER Frame=" << frame
           << " Name=" << label << " Buffer=" << buffer
           << " Size=" << desc.ByteWidth
           << " Usage=" << static_cast<UINT>(desc.Usage)
           << " Bind=0x" << std::hex << desc.BindFlags << std::dec
           << " Misc=0x" << std::hex << desc.MiscFlags << std::dec
           << " StructureStride=" << desc.StructureByteStride
           << " WindowOffset=" << offset << " Requested=" << length;
    std::vector<unsigned char> bytes;
    std::string error;
    if (!DLSSReadBufferWindow(context, buffer, offset, length, bytes, error))
    {
        ContextLog(header.str() + " Readback=" + error);
        return;
    }
    header << " Captured=" << bytes.size();
    ContextLog(header.str());
    // Bounded, 64 bytes per log line for easy copy/paste.
    for (size_t i = 0; i < bytes.size(); i += 64)
    {
        const size_t chunk = (std::min)(static_cast<size_t>(64), bytes.size() - i);
        ContextLog("*** DLSS FINAL BUFFER HEX Frame=" +
            std::to_string(frame) + " Name=" + label +
            " Offset=" + std::to_string(offset + static_cast<UINT>(i)) +
            " Bytes=" + DLSSBufferHex(bytes.data() + i, chunk));
    }
    if (numeric)
    {
        // The true CB/structured layout is unknown: log both IEEE754 and uint32
        // interpretations of the same bits; do not assume they are all floats.
        for (size_t i = 0; i + sizeof(uint32_t) <= bytes.size(); i += 16)
        {
            std::ostringstream row;
            row << "*** DLSS FINAL BUFFER WORDS Frame=" << frame
                << " Name=" << label
                << " Offset=" << (offset + static_cast<UINT>(i));
            for (size_t j = i; j + 4 <= bytes.size() && j < i + 16; j += 4)
            {
                uint32_t word = 0;
                float f = 0;
                std::memcpy(&word, bytes.data() + j, 4);
                std::memcpy(&f, bytes.data() + j, 4);
                row << " [0x" << std::hex << word << std::dec
                    << " u=" << word << " f=" << f << "]";
            }
            ContextLog(row.str());
        }
    }
}

static void DLSSProbeFinalIndexedBuffers(ID3D11DeviceContext* context,
                                         uint64_t frame,
                                         UINT indexCount,
                                         UINT startIndex,
                                         INT baseVertex)
{
    if (!context) return;
    static UINT s_captureCount = 0;
    if (s_captureCount++ >= 2) return;
    ContextLog("*** DLSS FINAL GEOMETRY BEGIN Frame=" +
        std::to_string(frame) + " Capture=" + std::to_string(s_captureCount) +
        " IndexCount=" + std::to_string(indexCount) +
        " StartIndex=" + std::to_string(startIndex) +
        " BaseVertex=" + std::to_string(baseVertex));

    ID3D11InputLayout* layout = nullptr;
    context->IAGetInputLayout(&layout);
    ContextLog("*** DLSS FINAL INPUT LAYOUT Frame=" +
        std::to_string(frame) + " Layout=" +
        [&layout](){std::ostringstream os; os << layout; return os.str();}());
    if (layout) layout->Release();

    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
    UINT indexOffset = 0;
    context->IAGetIndexBuffer(&ib, &indexFormat, &indexOffset);
    const UINT indexSize = indexFormat == DXGI_FORMAT_R16_UINT ? 2u :
        (indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 0u);
    ContextLog("*** DLSS FINAL INDEX BIND Frame=" +
        std::to_string(frame) + " Format=" +
        std::to_string(static_cast<UINT>(indexFormat)) +
        " Offset=" + std::to_string(indexOffset) +
        " IndexSize=" + std::to_string(indexSize));
    std::vector<unsigned char> indices;
    UINT minVertex = UINT_MAX, maxVertex = 0;
    bool validVertexRange = false;
    if (ib && indexSize)
    {
        D3D11_BUFFER_DESC ibDesc{};
        ib->GetDesc(&ibDesc);
        const uint64_t first = static_cast<uint64_t>(indexOffset) +
            static_cast<uint64_t>(startIndex) * indexSize;
        const uint64_t countBytes = static_cast<uint64_t>(indexCount) * indexSize;
        if (first < ibDesc.ByteWidth && first <= UINT_MAX)
        {
            const UINT wanted = static_cast<UINT>((std::min)(countBytes,
                static_cast<uint64_t>(8192)));
            std::string error;
            if (DLSSReadBufferWindow(context, ib, static_cast<UINT>(first),
                                     wanted, indices, error))
            {
                ContextLog("*** DLSS FINAL INDICES HEX Frame=" +
                    std::to_string(frame) + " Offset=" +
                    std::to_string(first) + " Bytes=" +
                    DLSSBufferHex(indices.data(),
                        (std::min)(indices.size(), static_cast<size_t>(256))));
                const size_t n = indices.size() / indexSize;
                for (size_t i = 0; i < n; ++i)
                {
                    uint32_t index = 0;
                    if (indexSize == 2)
                    {
                        uint16_t shortIndex = 0;
                        std::memcpy(&shortIndex, indices.data() + i * 2, 2);
                        index = shortIndex;
                    }
                    else
                        std::memcpy(&index, indices.data() + i * 4, 4);
                    const int64_t vertex = static_cast<int64_t>(index) + baseVertex;
                    ContextLog("*** DLSS FINAL INDEX Frame=" +
                        std::to_string(frame) + " Element=" +
                        std::to_string(startIndex + static_cast<UINT>(i)) +
                        " RawIndex=" + std::to_string(index) +
                        " AbsoluteVertex=" + std::to_string(vertex));
                    if (vertex >= 0 && vertex <= UINT_MAX)
                    {
                        validVertexRange = true;
                        minVertex = (std::min)(minVertex, static_cast<UINT>(vertex));
                        maxVertex = (std::max)(maxVertex, static_cast<UINT>(vertex));
                    }
                }
            }
            else
                ContextLog("*** DLSS FINAL INDEX READ ERROR Frame=" +
                    std::to_string(frame) + " " + error);
        }
        else
            ContextLog("*** DLSS FINAL INDEX READ ERROR Frame=" +
                std::to_string(frame) + " INDEX_OFFSET_OUT_OF_RANGE");
    }
    if (ib) ib->Release();

    ID3D11Buffer* vbs[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
    UINT strides[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
    UINT offsets[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
    context->IAGetVertexBuffers(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT,
                                vbs, strides, offsets);
    for (UINT slot = 0; slot < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot)
    {
        if (!vbs[slot]) continue;
        D3D11_BUFFER_DESC desc{};
        vbs[slot]->GetDesc(&desc);
        std::ostringstream description;
        description << "*** DLSS FINAL VERTEX BIND Frame=" << frame
                    << " Slot=" << slot << " Buffer=" << vbs[slot]
                    << " Size=" << desc.ByteWidth
                    << " Stride=" << strides[slot]
                    << " Offset=" << offsets[slot];
        ContextLog(description.str());
        if (validVertexRange && strides[slot])
        {
            const uint64_t first = static_cast<uint64_t>(offsets[slot]) +
                static_cast<uint64_t>(minVertex) * strides[slot];
            const uint64_t end = static_cast<uint64_t>(offsets[slot]) +
                (static_cast<uint64_t>(maxVertex) + 1) * strides[slot];
            if (first < desc.ByteWidth && first <= UINT_MAX && end > first)
            {
                const UINT length = static_cast<UINT>((std::min)(
                    end - first, static_cast<uint64_t>(4096)));
                DLSSLogBufferWindow(context, vbs[slot],
                    static_cast<UINT>(frame), "VB" + std::to_string(slot),
                    static_cast<UINT>(first), length, true);
            }
        }
        else
        {
            DLSSLogBufferWindow(context, vbs[slot],
                static_cast<UINT>(frame), "VB" + std::to_string(slot),
                offsets[slot], 256, true);
        }
        vbs[slot]->Release();
    }

    // Capture every populated constant buffer in the first eight slots at
    // both shader stages.  This includes transforms and potential tint/alpha.
    ID3D11Buffer* vsCBs[8]{};
    ID3D11Buffer* psCBs[8]{};
    context->VSGetConstantBuffers(0, 8, vsCBs);
    context->PSGetConstantBuffers(0, 8, psCBs);
    for (UINT slot = 0; slot < 8; ++slot)
    {
        if (vsCBs[slot])
        {
            DLSSLogBufferWindow(context, vsCBs[slot],
                static_cast<UINT>(frame), "VS_CB" + std::to_string(slot),
                0, 512, true);
            vsCBs[slot]->Release();
        }
        if (psCBs[slot])
        {
            DLSSLogBufferWindow(context, psCBs[slot],
                static_cast<UINT>(frame), "PS_CB" + std::to_string(slot),
                0, 512, true);
            psCBs[slot]->Release();
        }
    }

    ID3D11ShaderResourceView* ps3 = nullptr;
    context->PSGetShaderResources(3, 1, &ps3);
    if (ps3)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        ps3->GetDesc(&srvDesc);
        ID3D11Resource* resource = nullptr;
        ps3->GetResource(&resource);
        ID3D11Buffer* buffer = nullptr;
        if (resource)
        {
            resource->QueryInterface(__uuidof(ID3D11Buffer),
                                     reinterpret_cast<void**>(&buffer));
            resource->Release();
        }
        UINT firstElement = 0, numElements = 0;
        if (srvDesc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER)
        {
            firstElement = srvDesc.Buffer.FirstElement;
            numElements = srvDesc.Buffer.NumElements;
        }
        else if (srvDesc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX)
        {
            firstElement = srvDesc.BufferEx.FirstElement;
            numElements = srvDesc.BufferEx.NumElements;
        }
        ContextLog("*** DLSS FINAL PS3 VIEW Frame=" +
            std::to_string(frame) + " Dimension=" +
            std::to_string(static_cast<UINT>(srvDesc.ViewDimension)) +
            " Format=" + std::to_string(static_cast<UINT>(srvDesc.Format)) +
            " FirstElement=" + std::to_string(firstElement) +
            " NumElements=" + std::to_string(numElements) +
            " Buffer=" + (buffer ? "YES" : "NO"));
        if (buffer)
        {
            D3D11_BUFFER_DESC desc{};
            buffer->GetDesc(&desc);
            const UINT stride = desc.StructureByteStride ?
                desc.StructureByteStride : 4u;
            const uint64_t begin = static_cast<uint64_t>(firstElement) * stride;
            if (begin < desc.ByteWidth && begin <= UINT_MAX)
                DLSSLogBufferWindow(context, buffer,
                    static_cast<UINT>(frame), "PS3_STRUCTURED",
                    static_cast<UINT>(begin), 512, true);
            buffer->Release();
        }
        ps3->Release();
    }
    else
        ContextLog("*** DLSS FINAL PS3 VIEW Frame=" +
            std::to_string(frame) + " SRV=NULL");

    ContextLog("*** DLSS FINAL GEOMETRY END Frame=" + std::to_string(frame));
}

static bool ProbeDLSSSuspectFinalIndexed(
    ID3D11DeviceContext* context,
    UINT indexCount, UINT startIndex, INT baseVertex,
    ID3D11RenderTargetView** outRTV)
{
    if (outRTV) *outRTV = nullptr;
    if (!context || !IsDLSSPostProcessFrame()) return false;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    if (g_dlssCompositedBackbufferFrame != frame) return false;
    static uint64_t s_examinedFrame = UINT64_MAX;
    if (s_examinedFrame == frame) return false;
    ID3D11RenderTargetView* rtv = nullptr;
    if (!IsDLSSBackbufferRTV(context, &rtv)) return false;
    s_examinedFrame = frame;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ShaderResourceView* srvs[4]{};
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT stencilRef = 0, sampleMask = 0;
    FLOAT blendFactor[4]{};
    UINT scissorCount = 1;
    D3D11_RECT rect{};
    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    context->PSGetShaderResources(0, 4, srvs);
    context->IAGetPrimitiveTopology(&topology);
    context->OMGetBlendState(&blend, blendFactor, &sampleMask);
    context->RSGetState(&raster);
    context->RSGetScissorRects(&scissorCount, &rect);
    D3D11_BLEND_DESC blendDesc{};
    if (blend) blend->GetDesc(&blendDesc);
    D3D11_RASTERIZER_DESC rasterDesc{};
    if (raster) raster->GetDesc(&rasterDesc);
    // A handful of frames is sufficient for the log; bypass, when enabled,
    // intentionally continues each frame for a stable on-screen A/B result.
    static unsigned int s_logged = 0;
    if (s_logged++ < 4)
    {
        std::ostringstream log;
        log << "*** DLSS FINAL INDEXED SUSPECT Frame=" << frame
            << " IndexCount=" << indexCount
            << " StartIndex=" << startIndex
            << " BaseVertex=" << baseVertex
            << " Topology=" << static_cast<UINT>(topology)
            << " VS=" << vs << " PS=" << ps
            << " PS0=" << srvs[0] << " PS1=" << srvs[1]
            << " PS2=" << srvs[2] << " PS3=" << srvs[3]
            << " Blend=" << blend
            << " BlendEnabled=" << (blend ? blendDesc.RenderTarget[0].BlendEnable : 0)
            << " SrcBlend=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].SrcBlend) : -1)
            << " DstBlend=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].DestBlend) : -1)
            << " WriteMask=" << (blend ? static_cast<int>(blendDesc.RenderTarget[0].RenderTargetWriteMask) : -1)
            << " ScissorEnabled=" << (raster ? rasterDesc.ScissorEnable : 0)
            << " ScissorCount=" << scissorCount;
        if (scissorCount)
            log << " Scissor0={" << rect.left << "," << rect.top
                << "," << rect.right << "," << rect.bottom << "}";
        ContextLog(log.str());
        ProbeDLSSFinalOverlaySource(context, srvs[0], frame);
        DLSSProbeFinalIndexedBuffers(context, frame,
            indexCount, startIndex, baseVertex);
        ProbeDLSSPostDrawOutput(context, rtv, 901); // BEFORE indexed draw.
    }
    if (vs) vs->Release();
    if (ps) ps->Release();
    for (auto*& srv : srvs) if (srv) srv->Release();
    if (blend) blend->Release();
    if (raster) raster->Release();
    if (outRTV) *outRTV = rtv;
    else rtv->Release();
    return true;
}


// One-shot native-resolution forensic: inspect actual raster/OM/SRV state
// at early, intermediate, and late world draw milestones. Read-only.
static void ProbeDLSSWorldDrawRaster(ID3D11DeviceContext* context, const char* kind)
{
    if (!context || !g_dlssLowResWorldTargetBound || IsDLSSPostProcessFrame())
        return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    static uint64_t lastFrame = UINT64_MAX;
    static UINT observedFrames = 0;
    if (lastFrame != frame)
    {
        lastFrame = frame;
        ++observedFrames;
    }
    if (observedFrames > 3)
        return;
    const uint64_t draw = g_dlssLowResDrawCount;
    if (draw != 1 && draw != 100 && draw != 250 && draw != 400)
        return;
    static uint64_t loggedFrame = UINT64_MAX;
    static uint64_t loggedDraw = UINT64_MAX;
    if (loggedFrame == frame && loggedDraw == draw)
        return;
    loggedFrame = frame;
    loggedDraw = draw;

    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(1, &rtv, &dsv);
    UINT viewportCount = 1;
    D3D11_VIEWPORT viewport{};
    context->RSGetViewports(&viewportCount, &viewport);
    UINT scissorCount = 1;
    D3D11_RECT rect{};
    context->RSGetScissorRects(&scissorCount, &rect);
    ID3D11RasterizerState* raster = nullptr;
    context->RSGetState(&raster);
    D3D11_RASTERIZER_DESC rd{};
    if (raster) raster->GetDesc(&rd);
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    ID3D11ShaderResourceView* worldSrv = nullptr;
    context->PSGetShaderResources(0, 1, &worldSrv);

    std::ostringstream line;
    line << "*** DLSS WORLD DRAW RASTER Frame=" << frame
         << " Draw=" << draw << " Type=" << (kind ? kind : "?")
         << " PS=" << ps
         << " WorldOriginal=" << g_worldSceneColorTexture
         << " WorldLowRes=" << g_dlssWorldColorTexture
         << " VPCount=" << viewportCount;
    if (viewportCount)
        line << " VP={" << viewport.TopLeftX << "," << viewport.TopLeftY
             << "," << viewport.Width << "," << viewport.Height << "}";
    line << " ScissorEnabled=" << (raster ? rd.ScissorEnable : FALSE)
         << " ScissorCount=" << scissorCount;
    if (scissorCount)
        line << " Scissor={" << rect.left << "," << rect.top
             << "," << rect.right << "," << rect.bottom << "}";
    ContextLog(line.str());
    ContextLog("*** DLSS WORLD DRAW RTV Frame=" + std::to_string(frame) +
               " Draw=" + std::to_string(draw) + " " + DescribeDLSSResourceView(rtv));
    ContextLog("*** DLSS WORLD DRAW DSV Frame=" + std::to_string(frame) +
               " Draw=" + std::to_string(draw) + " " + DescribeDLSSResourceView(dsv));
    ContextLog("*** DLSS WORLD DRAW PS0 Frame=" + std::to_string(frame) +
               " Draw=" + std::to_string(draw) + " " + DescribeDLSSResourceView(worldSrv));
    if (worldSrv) worldSrv->Release();
    if (ps) ps->Release();
    if (raster) raster->Release();
    if (dsv) dsv->Release();
    if (rtv) rtv->Release();
}


// V12: image-proven first divergence is BETWEEN bloom/world inputs and Present.
// Capture full-res draw OUTPUTS, not just shader/viewport/bind state. The
// original V11 six world-stage snapshots and F9 frame synchronization remain.
// No Draw/OM/RS/PS setter is called by this diagnostic, only D3D11 getters,
// a staging resource copy and Map/Unmap. All getter COM refs are released.
struct V12PostDrawState
{
    ID3D11Texture2D* target=nullptr; // owned QueryInterface ref, released AFTER draw
    uint64_t frame=UINT64_MAX;
    unsigned sequence=0;
    bool backbuffer=false;
};
static V12PostDrawState V12PostBefore(ID3D11DeviceContext* ctx,
                                     const char* type, UINT primitiveCount)
{
    V12PostDrawState result{};
    if(!ctx || !V11CaptureThisFrame() || !IsDLSSPostProcessFrame())return result;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(g_v12PostFrame!=frame)
    {
        g_v12PostFrame=frame;
        g_v12PostCount=0;
        g_v12PostSaved=0;
        g_v12SawBackbuffer=false;
    }
    ID3D11RenderTargetView* rtv=nullptr;
    ctx->OMGetRenderTargets(1,&rtv,nullptr);
    if(!rtv)return result;
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rtv->GetDesc(&rv);
    const bool simpleView=(rv.ViewDimension==D3D11_RTV_DIMENSION_TEXTURE2D &&
                           rv.Texture2D.MipSlice==0) ||
                          (rv.ViewDimension==D3D11_RTV_DIMENSION_TEXTURE2DARRAY &&
                           rv.Texture2DArray.MipSlice==0 &&
                           rv.Texture2DArray.FirstArraySlice==0 &&
                           rv.Texture2DArray.ArraySize==1);
    ID3D11Resource* resource=nullptr;
    rtv->GetResource(&resource);
    ID3D11Texture2D* texture=nullptr;
    if(resource)resource->QueryInterface(__uuidof(ID3D11Texture2D),
                                        reinterpret_cast<void**>(&texture));
    const bool exact=resource && PresentTraceIsExact(resource);
    if(resource)resource->Release();
    rtv->Release();
    if(!texture)return result;
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    if(!simpleView||d.Width!=DLSSOutputWidth()||d.Height!=DLSSOutputHeight()||d.MipLevels!=1||
       d.ArraySize!=1||d.SampleDesc.Count!=1)
    {
        texture->Release();
        return result;
    }
    if(g_v12PostCount>=12)
    {
        texture->Release();
        return result;
    }
    const unsigned index=++g_v12PostCount;
    // V11's lighting checkpoint missed every time because it required a
    // specific immediate Draw with PS0=original depth and OM UAV4 active.
    // A read-only copy of the identified texture is safe after those producers.
    if(index==1)
    {
        ContextLog("*** V12_LIGHTING_ATTEMPT Frame="+std::to_string(frame)+
            " Candidate="+std::to_string((uintptr_t)g_candidateTexture)+
            " Post=1 Trigger=FirstFullResDraw");
        if(g_candidateTexture)
        {
            D3D11_TEXTURE2D_DESC lightDesc{};
            g_candidateTexture->GetDesc(&lightDesc);
            ContextLog("*** V12_LIGHTING_RESOURCE Frame="+std::to_string(frame)+
                " Size="+std::to_string(lightDesc.Width)+"x"+
                std::to_string(lightDesc.Height)+
                " Format="+std::to_string((unsigned)lightDesc.Format));
            V11SaveFullImage(ctx,g_candidateTexture,"LIGHTING_SNORM",frame);
        }
    }
    if(exact && !g_v12SawBackbuffer)
    {
        g_v12SawBackbuffer=true;
        ContextLog("*** V12_BACKBUFFER_BEFORE_FIRST Frame="+std::to_string(frame)+
                   " Sequence="+std::to_string(index));
        V11SaveFullImage(ctx,texture,"POST_BEFORE_FIRST",frame);
    }
    ID3D11PixelShader* ps=nullptr;
    ctx->PSGetShader(&ps,nullptr,nullptr);
    ID3D11ShaderResourceView* srvs[8]{};
    ctx->PSGetShaderResources(0,8,srvs);
    ID3D11BlendState* blend=nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask=0;
    ctx->OMGetBlendState(&blend,blendFactor,&sampleMask);
    D3D11_BLEND_DESC bd{};
    if(blend)blend->GetDesc(&bd);
    D3D11_VIEWPORT vp{};
    UINT nVP=1;
    ctx->RSGetViewports(&nVP,&vp);
    D3D11_RECT scissor{};
    UINT nScissor=1;
    ctx->RSGetScissorRects(&nScissor,&scissor);
    std::ostringstream o;
    o<<"*** V12_POST_BEFORE Frame="<<frame<<" Pass="<<index
     <<" Draw="<<(type?type:"?")<<" Primitives="<<primitiveCount
     <<" Target="<<texture<<" ExactSwapchain="<<exact
     <<" PixelShader="<<ps<<" Blend="<<(blend?bd.RenderTarget[0].BlendEnable:0)
     <<" Src="<<(blend?(int)bd.RenderTarget[0].SrcBlend:-1)
     <<" Dst="<<(blend?(int)bd.RenderTarget[0].DestBlend:-1)
     <<" SampleMask="<<sampleMask<<" VPCount="<<nVP
     <<" VP={"<<vp.TopLeftX<<","<<vp.TopLeftY<<","<<vp.Width<<","<<vp.Height<<"}"
     <<" ScissorCount="<<nScissor<<" Scissor={"<<scissor.left<<","<<scissor.top
     <<","<<scissor.right<<","<<scissor.bottom<<"}";
    for(unsigned slot=0;slot<8;++slot)
    {
        o<<" PS"<<slot<<"="<<srvs[slot];
        if(srvs[slot])
        {
            ID3D11Resource* r=nullptr;
            srvs[slot]->GetResource(&r);
            if(r)
            {
                o<<"[Resource="<<r;
                if(r==g_worldSceneColorTexture)o<<":WORLD";
                if(r==g_candidateTexture)o<<":LIGHTING";
                ID3D11Texture2D* tex=nullptr;
                if(SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D),
                                              reinterpret_cast<void**>(&tex)))&&tex)
                {
                    D3D11_TEXTURE2D_DESC sd{};
                    tex->GetDesc(&sd);
                    o<<":"<<sd.Width<<"x"<<sd.Height<<":fmt"<<(unsigned)sd.Format;
                    tex->Release();
                }
                o<<"]";
                r->Release();
            }
        }
        if(srvs[slot])srvs[slot]->Release();
    }
    if(ps)ps->Release();
    if(blend)blend->Release();
    ContextLog(o.str());
    result.target=texture;
    result.frame=frame;
    result.sequence=index;
    result.backbuffer=exact;
    return result;
}
static void V12PostAfter(ID3D11DeviceContext* ctx,V12PostDrawState state)
{
    if(!state.target)return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(ctx && frame==state.frame && V11CaptureThisFrame())
    {
        std::ostringstream name;
        name<<"POST_PASS_"<<std::setw(2)<<std::setfill('0')<<state.sequence;
        const bool saved=V11SaveFullImage(ctx,state.target,name.str().c_str(),frame);
        if(saved)++g_v12PostSaved;
        ContextLog("*** V12_POST_AFTER Frame="+std::to_string(frame)+
            " Pass="+std::to_string(state.sequence)+
            " ExactSwapchain="+std::to_string(state.backbuffer?1:0)+
            " Saved="+std::to_string(saved?1:0)+
            " Target="+std::to_string((uintptr_t)state.target));
    }
    state.target->Release();
}


// -------------------------------------------------------------------------
// V13 BLOOM INPUT A/B TEST
// The V12 capture's first actual backbuffer composition Draw binds:
//   PS0 = this frame's 2560x1440 world color;
//   PS1 = the 1280x720 sRGB bloom texture;
//   RTV = exact swap-chain backbuffer.
// Another Draw extracts world color to a 1280x720 sRGB RTV. These two draws
// are identified by current resource identities, dimensions, formats, and
// output identity, NOT by shader pointer addresses or frame draw counts.
// Mode 1: replace PS0 for the extraction draw ONLY.
// Mode 2: replace PS1 for final composite Draw ONLY.
// Mode 0: capture/log, but never replace anything.
// Substitution is performed on EVERY gameplay frame to avoid bloom history
// from old frames. We restore KEX's original PS SRV immediately after Draw.
// -------------------------------------------------------------------------
struct V13Intercept
{
    ID3D11ShaderResourceView* original=nullptr; // getter-owned reference
    UINT slot=0;
    bool substituted=false;
};
static ID3D11ShaderResourceView* g_v13BlackWorldSRV=nullptr;
static ID3D11ShaderResourceView* g_v13BlackBloomSRV=nullptr;
static bool V13TextureFromSRV(ID3D11ShaderResourceView* srv,
                              ID3D11Texture2D** out)
{
    *out=nullptr;
    if(!srv)return false;
    ID3D11Resource* r=nullptr;
    srv->GetResource(&r);
    if(!r)return false;
    const HRESULT hr=r->QueryInterface(__uuidof(ID3D11Texture2D),
                                       reinterpret_cast<void**>(out));
    r->Release();
    return SUCCEEDED(hr)&&*out;
}
static bool V13CreateBlackSRV(ID3D11DeviceContext* ctx,
                             UINT width,UINT height,DXGI_FORMAT format,
                             ID3D11ShaderResourceView** out)
{
    if(!ctx||!out)return false;
    if(*out)return true;
    ID3D11Device* device=nullptr;
    ctx->GetDevice(&device);
    if(!device)return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=width;
    desc.Height=height;
    desc.MipLevels=1;
    desc.ArraySize=1;
    desc.Format=format;
    desc.SampleDesc.Count=1;
    desc.SampleDesc.Quality=0;
    desc.Usage=D3D11_USAGE_IMMUTABLE;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    // Opaque black makes the sampled RGB identically zero, retaining alpha=1.
    const std::vector<uint32_t> pixels((size_t)width*(size_t)height,0xff000000u);
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem=pixels.data();
    data.SysMemPitch=width*4;
    data.SysMemSlicePitch=width*height*4;
    ID3D11Texture2D* texture=nullptr;
    const HRESULT createHR=device->CreateTexture2D(&desc,&data,&texture);
    HRESULT viewHR=E_FAIL;
    if(SUCCEEDED(createHR)&&texture)
        viewHR=device->CreateShaderResourceView(texture,nullptr,out);
    ContextLog("*** V13_BLACK_RESOURCE CreateTextureHR="+
               std::to_string((unsigned)createHR)+
               " CreateSRVHR="+std::to_string((unsigned)viewHR)+
               " Size="+std::to_string(width)+"x"+std::to_string(height)+
               " Format="+std::to_string((unsigned)format)+
               " SRV="+std::to_string((uintptr_t)*out));
    if(texture)texture->Release();
    device->Release();
    return SUCCEEDED(viewHR)&&*out;
}
static bool V15GenerateFallbackBloom(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* currentWorld,
    ID3D11ShaderResourceView** outBloom);
static V13Intercept V13BloomBeforeDraw(ID3D11DeviceContext* ctx)
{
    V13Intercept result{};
    if(!ctx || !IsDLSSPostProcessFrame() || !g_worldSceneColorTexture)return result;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    ID3D11RenderTargetView* rtv=nullptr;
    ctx->OMGetRenderTargets(1,&rtv,nullptr);
    if(!rtv)return result;
    ID3D11Resource* rtRes=nullptr;
    rtv->GetResource(&rtRes);
    const bool exactBackbuffer=rtRes&&PresentTraceIsExact(rtRes);
    ID3D11Texture2D* rtTex=nullptr;
    if(rtRes)rtRes->QueryInterface(__uuidof(ID3D11Texture2D),
                                  reinterpret_cast<void**>(&rtTex));
    if(rtRes)rtRes->Release();
    D3D11_RENDER_TARGET_VIEW_DESC rtView{};
    rtv->GetDesc(&rtView);
    rtv->Release();
    if(!rtTex)return result;
    D3D11_TEXTURE2D_DESC rtDesc{};
    rtTex->GetDesc(&rtDesc);
    const uintptr_t rtTextureIdentity=reinterpret_cast<uintptr_t>(rtTex);
    const bool simpleRTV=rtView.ViewDimension==D3D11_RTV_DIMENSION_TEXTURE2D &&
                          rtView.Texture2D.MipSlice==0;
    rtTex->Release();
    if(!simpleRTV)return result;

    ID3D11ShaderResourceView* srvs[2]{};
    ctx->PSGetShaderResources(0,2,srvs);
    ID3D11Texture2D* inputs[2]{};
    for(unsigned i=0;i<2;++i)V13TextureFromSRV(srvs[i],&inputs[i]);
    D3D11_TEXTURE2D_DESC inDesc[2]{};
    for(unsigned i=0;i<2;++i)if(inputs[i])inputs[i]->GetDesc(&inDesc[i]);
    const bool world=inputs[0] && inputs[0]==g_worldSceneColorTexture &&
        inDesc[0].Width==DLSSOutputWidth() && inDesc[0].Height==DLSSOutputHeight() &&
        inDesc[0].Format==DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool extraction=world && !exactBackbuffer &&
        rtDesc.Width==DLSSBloomWidth() && rtDesc.Height==DLSSBloomHeight() &&
        rtView.Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool composite=world && exactBackbuffer && inputs[1] &&
        inDesc[1].Width==DLSSBloomWidth() && inDesc[1].Height==DLSSBloomHeight() &&
        inDesc[1].Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    bool matched=false;
    bool firstMatchThisFrame=false;
    UINT slot=0;
    if(extraction)
    {
        matched=true;
        slot=0;
        firstMatchThisFrame=g_v13LastExtractFrame!=frame;
        if(firstMatchThisFrame)
        {
            g_v13LastExtractFrame=frame;
            ++g_v13ExtractCount;
        }
        BloomSyncBeginFrame(frame);
        g_bloomSync.sawExtraction=true;
        g_bloomSync.worldTexture=reinterpret_cast<uintptr_t>(inputs[0]);
        g_bloomSync.extractionTarget=rtTextureIdentity;
        g_lastBloomExtractionFrame=frame;
        if(firstMatchThisFrame)V16BloomTraceMarker("KEX_BLOOM_EXTRACTION_MATCH");
    }
    else if(composite)
    {
        matched=true;
        slot=1;
        firstMatchThisFrame=g_v13LastCompositeFrame!=frame;
        if(firstMatchThisFrame)
        {
            g_v13LastCompositeFrame=frame;
            ++g_v13CompositeCount;
        }
        BloomSyncBeginFrame(frame);
        g_bloomSync.sawComposite=true;
        g_bloomSync.worldTexture=reinterpret_cast<uintptr_t>(inputs[0]);
        g_bloomSync.bloomTexture=reinterpret_cast<uintptr_t>(inputs[1]);
        g_lastBloomCompositeFrame=frame;
        // Save the exact original bloom texture fed to the final compositor.
        // This is BEFORE the optional replacement and is available in all modes.
        if(firstMatchThisFrame&&V11CaptureThisFrame())
            V11SaveFullImage(ctx,inputs[1],"BLOOM_COMPOSITE_INPUT",frame);
    }
    if(matched&&(V11CaptureThisFrame()||
                 ((slot==0?g_v13ExtractCount:g_v13CompositeCount)<=4)||
                 frame%120==0))
    {
        ContextLog("*** V13_BLOOM_MATCH Frame="+std::to_string(frame)+
          " Pass="+(slot==0?std::string("EXTRACT"):std::string("FINAL_COMPOSITE"))+
          " Mode="+std::to_string(SS2_V13_BLOOM_MODE)+
          " Target="+std::to_string(rtTextureIdentity)+
          " World="+std::to_string((uintptr_t)inputs[0])+
          " Bloom="+std::to_string((uintptr_t)inputs[1])+
          " PS0="+std::to_string((uintptr_t)srvs[0])+
          " PS1="+std::to_string((uintptr_t)srvs[1])+
          " ExactBackbuffer="+std::to_string(exactBackbuffer?1:0));
    }

    // Only call a composite unsynchronized when its world is new this frame.
    // Old-world + old-bloom presents are left alone because they can be normal.
    const bool currentSyncFrame=g_bloomSync.frame==frame;
    const bool freshWorld=composite&&currentSyncFrame&&
        g_bloomSync.sawDLSSCopyback;
    const bool extractionCurrent=composite&&currentSyncFrame&&
        g_bloomSync.sawExtraction;
    const bool v14Started=composite&&currentSyncFrame&&
        g_bloomSync.sawV14Start;
    const bool v14Completed=composite&&currentSyncFrame&&
        g_bloomSync.sawV14Completion;
    const bool unsyncedComposite=freshWorld&&
        (!extractionCurrent||!v14Completed);
    if(composite)
    {
        if(unsyncedComposite)++g_bloomUnsyncedCompositeCount;
#if SS2_BLOOM_SYNC_LOG_EVERY_COMPOSITE
        const bool logSync=true;
#else
        const bool logSync=unsyncedComposite||V11CaptureThisFrame()||frame%120==0;
#endif
        if(logSync)
        {
            ContextLog("*** BLOOM_SYNC Frame="+std::to_string(frame)+
              " Copyback="+std::to_string(g_lastDLSSCopybackFrame)+
              " Extract="+std::to_string(g_lastBloomExtractionFrame)+
              " V14Start="+std::to_string(g_lastV14StartFrame)+
              " V14Complete="+std::to_string(g_lastV14CompletedFrame)+
              " Composite="+std::to_string(g_lastBloomCompositeFrame)+
              " FreshWorld="+std::to_string(freshWorld?1:0)+
              " ExtractionCurrent="+std::to_string(extractionCurrent?1:0)+
              " V14Started="+std::to_string(v14Started?1:0)+
              " V14Completed="+std::to_string(v14Completed?1:0)+
              " Unsynced="+std::to_string(unsyncedComposite?1:0)+
              " WorldTex="+std::to_string((uintptr_t)inputs[0])+
              " BloomTex="+std::to_string((uintptr_t)inputs[1])+
              " ExtractTarget="+std::to_string(g_bloomSync.extractionTarget)+
              " UnsyncedTotal="+std::to_string(g_bloomUnsyncedCompositeCount));
        }
        if(firstMatchThisFrame&&freshWorld)
            V16BloomTraceComposite(unsyncedComposite);
    }

    ID3D11ShaderResourceView* generatedBloom=nullptr;
#if SS2_BLOOM_GENERATE_UNSYNCED_FALLBACK
    const bool fallbackSubstitution=composite&&unsyncedComposite&&
        V15GenerateFallbackBloom(ctx,srvs[0],&generatedBloom);
#else
    const bool fallbackSubstitution=false;
#endif
    if(composite&&unsyncedComposite&&!fallbackSubstitution)
        ContextLog("*** BLOOM_UNSYNCED_FALLBACK_FAILED Frame="+
          std::to_string(frame)+
          " WorldTex="+std::to_string((uintptr_t)inputs[0])+
          " BloomTex="+std::to_string((uintptr_t)inputs[1]));

    const bool modeSubstitution=matched&&
        ((SS2_V13_BLOOM_MODE==1&&slot==0)||
         (SS2_V13_BLOOM_MODE==2&&slot==1));
#if SS2_BLOOM_SUPPRESS_UNSYNCED
    const bool syncSubstitution=composite&&unsyncedComposite&&
        !fallbackSubstitution;
#else
    const bool syncSubstitution=false;
#endif
    if(matched&&(modeSubstitution||fallbackSubstitution||syncSubstitution))
    {
        // Both synchronization repair paths target the final bloom input.
        if(fallbackSubstitution||syncSubstitution)slot=1;
        ID3D11ShaderResourceView* generatedReplacement=generatedBloom;
        ID3D11ShaderResourceView** replacement=fallbackSubstitution?
           &generatedReplacement:((slot==0)?
           &g_v13BlackWorldSRV:&g_v13BlackBloomSRV);
        const UINT width=slot==0?DLSSOutputWidth():DLSSBloomWidth();
        const UINT height=slot==0?DLSSOutputHeight():DLSSBloomHeight();
        const DXGI_FORMAT format=slot==0?DXGI_FORMAT_R8G8B8A8_UNORM:
            DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        const bool replacementReady=fallbackSubstitution||
            V13CreateBlackSRV(ctx,width,height,format,replacement);
        if(replacementReady&&*replacement)
        {
            // Call the ORIGINAL setter to avoid the injector's own NGX handoff
            // logic and keep this single-Draw A/B modification self-contained.
            g_originalPSSetShaderResources(ctx,slot,1,replacement);
            ID3D11ShaderResourceView* verified=nullptr;
            ctx->PSGetShaderResources(slot,1,&verified);
            const bool bound=verified==*replacement;
            if(verified)verified->Release();
            if(bound)
            {
                result.original=srvs[slot];
                srvs[slot]=nullptr; // transfer one COM getter ref to result
                result.slot=slot;
                result.substituted=true;
                ++g_v13SubstitutionCount;
                if(fallbackSubstitution)
                {
                    ContextLog("*** BLOOM_UNSYNCED_FALLBACK_BOUND Frame="+
                      std::to_string(frame)+
                      " Copyback="+std::to_string(g_lastDLSSCopybackFrame)+
                      " Extract="+std::to_string(g_lastBloomExtractionFrame)+
                      " GeneratedSRV="+
                      std::to_string((uintptr_t)generatedBloom));
                }
                else if(syncSubstitution)
                {
                    ++g_bloomUnsyncedSuppressionCount;
                    ContextLog("*** BLOOM_UNSYNCED_SUPPRESSED Frame="+
                      std::to_string(frame)+
                      " Copyback="+std::to_string(g_lastDLSSCopybackFrame)+
                      " Extract="+std::to_string(g_lastBloomExtractionFrame)+
                      " V14Start="+std::to_string(g_lastV14StartFrame)+
                      " V14Complete="+std::to_string(g_lastV14CompletedFrame)+
                      " WorldTex="+std::to_string((uintptr_t)inputs[0])+
                      " BloomTex="+std::to_string((uintptr_t)inputs[1])+
                      " Total="+std::to_string(g_bloomUnsyncedSuppressionCount));
                }
                if(V11CaptureThisFrame()||g_v13SubstitutionCount<=4||frame%120==0)
                    ContextLog("*** V13_BLOOM_SUBSTITUTED Frame="+
                      std::to_string(frame)+" Slot="+std::to_string(slot)+
                      " Replacement="+std::to_string((uintptr_t)*replacement)+
                      " Verified=1");
            }
            else
            {
                g_originalPSSetShaderResources(ctx,slot,1,&srvs[slot]);
                ++g_v13Failures;
                ContextLog("*** V13_BLOOM_BIND_FAILED Frame="+std::to_string(frame)+
                           " Slot="+std::to_string(slot));
            }
        }
        else
        {
            ++g_v13Failures;
            ContextLog("*** V13_BLOOM_CREATE_FAILED Frame="+std::to_string(frame)+
                       " Slot="+std::to_string(slot));
        }
    }
    for(unsigned i=0;i<2;++i)
    {
        if(inputs[i])inputs[i]->Release();
        if(srvs[i])srvs[i]->Release();
    }
    return result;
}
static void V13BloomAfterDraw(ID3D11DeviceContext* ctx,V13Intercept& state)
{
    if(!state.substituted)return;
    // Restore before KEX can observe any modified PS binding on its next call.
    g_originalPSSetShaderResources(ctx,state.slot,1,&state.original);
    if(V11CaptureThisFrame())
        ContextLog("*** V13_BLOOM_RESTORED Frame="+
                   std::to_string(g_frame.load(std::memory_order_relaxed))+
                   " Slot="+std::to_string(state.slot)+
                   " Original="+std::to_string((uintptr_t)state.original));
    if(state.original)state.original->Release();
    state.original=nullptr;
    state.substituted=false;
}

// V14: preserve KEX's original bright-pass shader, but render its 2560x1440
// pixel-domain output into a matching temporary target, then downsample into
// its intended 1280x720 bloom target. This preserves lights on ALL quadrants.
struct V14BloomState {
 ID3D11RenderTargetView* original=nullptr;
 ID3D11DepthStencilView* dsv=nullptr;
 D3D11_VIEWPORT viewport{};
 D3D11_RECT scissor{};
 bool active=false;
};
static ID3D11Texture2D* g_v14FullTex=nullptr;
static ID3D11RenderTargetView* g_v14FullRTV=nullptr;
static ID3D11ShaderResourceView* g_v14FullSRV=nullptr;
static ID3D11VertexShader* g_v14VS=nullptr;
static ID3D11PixelShader* g_v14PS=nullptr;
static ID3D11SamplerState* g_v14Sampler=nullptr;
static ID3D11RasterizerState* g_v14Raster=nullptr;
static ID3D11DepthStencilState* g_v14Depth=nullptr;
static ID3D11BlendState* g_v14Blend=nullptr;
static ID3D11DeviceContext* g_v14Deferred=nullptr;
static bool g_v14InitAttempted=false;
static uint64_t g_v14SuccessCount=0,g_v14ErrorCount=0;
static bool V14Ready(ID3D11DeviceContext* ctx) {
 if(g_v14InitAttempted)return g_v14Deferred&&g_v14FullRTV&&g_v14FullSRV&&g_v14VS&&g_v14PS&&g_v14Sampler&&g_v14Raster&&g_v14Depth&&g_v14Blend;
 g_v14InitAttempted=true;
 ID3D11Device* dev=nullptr;ctx->GetDevice(&dev);if(!dev)return false;
 D3D11_TEXTURE2D_DESC td{};
 td.Width=DLSSOutputWidth();td.Height=DLSSOutputHeight();td.ArraySize=1;td.MipLevels=1;
 td.Format=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;td.SampleDesc.Count=1;
 td.Usage=D3D11_USAGE_DEFAULT;
 td.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
 HRESULT hr=dev->CreateTexture2D(&td,nullptr,&g_v14FullTex);
 if(SUCCEEDED(hr))hr=dev->CreateRenderTargetView(g_v14FullTex,nullptr,&g_v14FullRTV);
 if(SUCCEEDED(hr))hr=dev->CreateShaderResourceView(g_v14FullTex,nullptr,&g_v14FullSRV);
 HMODULE dll=LoadLibraryW(L"d3dcompiler_47.dll");
 auto compiler=dll?reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll,"D3DCompile")):nullptr;
 if(!compiler)hr=E_FAIL;
 const char* vs=R"HLSL(
struct O{float4 pos:SV_Position;};
O main(uint id:SV_VertexID){O o;float2 p=id==0?float2(-1,1):id==1?float2(3,1):float2(-1,-3);o.pos=float4(p,0,1);return o;
})HLSL";
 const char* ps=R"HLSL(
Texture2D<float4> source:register(t0);SamplerState filtering:register(s0);
float4 main(float4 position:SV_Position):SV_Target{
 uint width,height;source.GetDimensions(width,height);
 return source.SampleLevel(filtering,position.xy/(float2(width,height)*0.5),0);
})HLSL";
 ID3DBlob* vb=nullptr;ID3DBlob* pb=nullptr;ID3DBlob* err=nullptr;
 if(SUCCEEDED(hr))hr=compiler(vs,strlen(vs),nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vb,&err);
 if(FAILED(hr)&&err)ContextLog(std::string("*** V14_SHADER_ERROR VS ")+(char*)err->GetBufferPointer());
 if(err){err->Release();err=nullptr;}
 if(SUCCEEDED(hr))hr=compiler(ps,strlen(ps),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&pb,&err);
 if(FAILED(hr)&&err)ContextLog(std::string("*** V14_SHADER_ERROR PS ")+(char*)err->GetBufferPointer());
 if(err){err->Release();err=nullptr;}
 if(SUCCEEDED(hr))hr=dev->CreateVertexShader(vb->GetBufferPointer(),vb->GetBufferSize(),nullptr,&g_v14VS);
 if(SUCCEEDED(hr))hr=dev->CreatePixelShader(pb->GetBufferPointer(),pb->GetBufferSize(),nullptr,&g_v14PS);
 if(vb)vb->Release();if(pb)pb->Release();
 D3D11_SAMPLER_DESC sd{};sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
 sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
 sd.MaxAnisotropy=1;sd.ComparisonFunc=D3D11_COMPARISON_NEVER;sd.MaxLOD=D3D11_FLOAT32_MAX;
 if(SUCCEEDED(hr))hr=dev->CreateSamplerState(&sd,&g_v14Sampler);
 D3D11_RASTERIZER_DESC rd{};rd.FillMode=D3D11_FILL_SOLID;rd.CullMode=D3D11_CULL_NONE;
 rd.DepthClipEnable=TRUE;rd.ScissorEnable=FALSE;
 if(SUCCEEDED(hr))hr=dev->CreateRasterizerState(&rd,&g_v14Raster);
 D3D11_DEPTH_STENCIL_DESC dd{};dd.DepthEnable=FALSE;dd.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ZERO;
 dd.DepthFunc=D3D11_COMPARISON_ALWAYS;
 if(SUCCEEDED(hr))hr=dev->CreateDepthStencilState(&dd,&g_v14Depth);
 D3D11_BLEND_DESC bd{};
 bd.RenderTarget[0].BlendEnable=FALSE;
 bd.RenderTarget[0].SrcBlend=D3D11_BLEND_ONE;
 bd.RenderTarget[0].DestBlend=D3D11_BLEND_ZERO;
 bd.RenderTarget[0].BlendOp=D3D11_BLEND_OP_ADD;
 bd.RenderTarget[0].SrcBlendAlpha=D3D11_BLEND_ONE;
 bd.RenderTarget[0].DestBlendAlpha=D3D11_BLEND_ZERO;
 bd.RenderTarget[0].BlendOpAlpha=D3D11_BLEND_OP_ADD;
 bd.RenderTarget[0].RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
 if(SUCCEEDED(hr))hr=dev->CreateBlendState(&bd,&g_v14Blend);
 if(SUCCEEDED(hr))hr=g_originalCreateDeferredContext?
     g_originalCreateDeferredContext(dev,0,&g_v14Deferred):dev->CreateDeferredContext(0,&g_v14Deferred);
 dev->Release();
 const bool ready=SUCCEEDED(hr)&&g_v14Deferred&&g_v14FullRTV&&g_v14FullSRV&&g_v14VS&&g_v14PS&&g_v14Sampler&&g_v14Raster&&g_v14Depth&&g_v14Blend;
 ContextLog("*** V14_BLOOM_INITIALIZED Ready="+std::to_string(ready?1:0)+" HR="+std::to_string((unsigned)hr));
 return ready;
}

// V17: preserve the real KEX bloom pipeline on frames where KEX omits only
// its bright-pass draw. A normal extraction supplies the original shader,
// viewport/scissor and fixed-function state. On a missed frame, the first KEX
// blur draw is the trigger. If KEX's extraction was already bloom-resolution,
// replay it directly into the original extraction target using the CURRENT
// world texture. Older misaligned paths retain the V14 full-res correction.
struct V17KexExtractionState
{
    ID3D11InputLayout* layout=nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology=D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer* vertexBuffers[4]{};
    UINT vertexStrides[4]{};
    UINT vertexOffsets[4]{};
    ID3D11Buffer* indexBuffer=nullptr;
    DXGI_FORMAT indexFormat=DXGI_FORMAT_UNKNOWN;
    UINT indexOffset=0;
    ID3D11VertexShader* vs=nullptr;
    ID3D11PixelShader* ps=nullptr;
    ID3D11GeometryShader* gs=nullptr;
    ID3D11HullShader* hs=nullptr;
    ID3D11DomainShader* ds=nullptr;
    ID3D11Buffer* vsCBs[4]{};
    ID3D11Buffer* psCBs[4]{};
    ID3D11ShaderResourceView* psSRVs[8]{}; // slot 0 is supplied per frame
    ID3D11SamplerState* psSamplers[4]{};
    ID3D11RasterizerState* raster=nullptr;
    ID3D11BlendState* blend=nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask=0xffffffffu;
    ID3D11DepthStencilState* depth=nullptr;
    UINT stencilRef=0;
    D3D11_VIEWPORT extractionViewport{};
    D3D11_RECT extractionScissor{};
    bool extractionViewportValid=false;
    bool extractionScissorValid=false;
    bool extractionViewportAligned=false;
    ID3D11RenderTargetView* extractionRTV=nullptr;
    ID3D11Texture2D* extractionTexture=nullptr;
    ID3D11PixelShader* blurPS=nullptr;
    bool extractionReady=false;
    bool blurReady=false;
};
static V17KexExtractionState g_v17Kex{};
static bool g_v17ExtractionCaptureAttempted=false;
static ID3D11ShaderResourceView* g_v17CurrentWorldSRV=nullptr;
static uint64_t g_v17CurrentWorldSRVFrame=UINT64_MAX;
static uint64_t g_v17ReplayAttemptFrame=UINT64_MAX;
static uint64_t g_v17ReplaySuccessCount=0;
static uint64_t g_v17ReplayFailureCount=0;

static void V17RememberCurrentWorldSRV(uint64_t frame,UINT startSlot,
    UINT count,ID3D11ShaderResourceView* const* views)
{
#if SS2_BLOOM_REPLAY_KEX_EXTRACTION
    if(!views||!g_worldSceneColorTexture)return;
    ID3D11ShaderResourceView* found=nullptr;
    for(UINT i=0;i<count;++i)
    {
        if(ViewUsesTexture2D(views[i],g_worldSceneColorTexture))
        {
            found=views[i];
            break;
        }
    }
    if(!found)return;
    found->AddRef();
    if(g_v17CurrentWorldSRV)g_v17CurrentWorldSRV->Release();
    g_v17CurrentWorldSRV=found;
    g_v17CurrentWorldSRVFrame=frame;
    (void)startSlot;
#else
    (void)frame;(void)startSlot;(void)count;(void)views;
#endif
}

static void V17CaptureKexExtractionState(ID3D11DeviceContext* ctx,
    ID3D11RenderTargetView* extractionRTV)
{
#if SS2_BLOOM_REPLAY_KEX_EXTRACTION
    if(!ctx||!extractionRTV||g_v17ExtractionCaptureAttempted)return;
    g_v17ExtractionCaptureAttempted=true;
    ctx->IAGetInputLayout(&g_v17Kex.layout);
    ctx->IAGetPrimitiveTopology(&g_v17Kex.topology);
    ctx->IAGetVertexBuffers(0,4,g_v17Kex.vertexBuffers,
        g_v17Kex.vertexStrides,g_v17Kex.vertexOffsets);
    ctx->IAGetIndexBuffer(&g_v17Kex.indexBuffer,&g_v17Kex.indexFormat,
        &g_v17Kex.indexOffset);
    ctx->VSGetShader(&g_v17Kex.vs,nullptr,nullptr);
    ctx->PSGetShader(&g_v17Kex.ps,nullptr,nullptr);
    ctx->GSGetShader(&g_v17Kex.gs,nullptr,nullptr);
    ctx->HSGetShader(&g_v17Kex.hs,nullptr,nullptr);
    ctx->DSGetShader(&g_v17Kex.ds,nullptr,nullptr);
    ctx->VSGetConstantBuffers(0,4,g_v17Kex.vsCBs);
    ctx->PSGetConstantBuffers(0,4,g_v17Kex.psCBs);
    ctx->PSGetShaderResources(0,8,g_v17Kex.psSRVs);
    // The world texture alternates, so never retain extraction frame t0.
    if(g_v17Kex.psSRVs[0])
    {
        g_v17Kex.psSRVs[0]->Release();
        g_v17Kex.psSRVs[0]=nullptr;
    }
    ctx->PSGetSamplers(0,4,g_v17Kex.psSamplers);
    ctx->RSGetState(&g_v17Kex.raster);
    ctx->OMGetBlendState(&g_v17Kex.blend,g_v17Kex.blendFactor,
        &g_v17Kex.sampleMask);
    ctx->OMGetDepthStencilState(&g_v17Kex.depth,&g_v17Kex.stencilRef);
    UINT extractionViewportCount=1;
    ctx->RSGetViewports(&extractionViewportCount,&g_v17Kex.extractionViewport);
    g_v17Kex.extractionViewportValid=extractionViewportCount==1;
    UINT extractionScissorCount=1;
    ctx->RSGetScissorRects(&extractionScissorCount,&g_v17Kex.extractionScissor);
    g_v17Kex.extractionScissorValid=extractionScissorCount==1;
    g_v17Kex.extractionViewportAligned=
        g_v17Kex.extractionViewportValid &&
        std::fabs(g_v17Kex.extractionViewport.TopLeftX)<0.01f &&
        std::fabs(g_v17Kex.extractionViewport.TopLeftY)<0.01f &&
        std::fabs(g_v17Kex.extractionViewport.Width-(float)DLSSBloomWidth())<0.5f &&
        std::fabs(g_v17Kex.extractionViewport.Height-(float)DLSSBloomHeight())<0.5f;
    extractionRTV->AddRef();
    g_v17Kex.extractionRTV=extractionRTV;
    ID3D11Resource* resource=nullptr;
    extractionRTV->GetResource(&resource);
    if(resource)
    {
        resource->QueryInterface(__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&g_v17Kex.extractionTexture));
        resource->Release();
    }
    g_v17Kex.extractionReady=g_v17Kex.vs&&g_v17Kex.ps&&
        g_v17Kex.extractionRTV&&g_v17Kex.extractionTexture;
    ContextLog("*** V17_KEX_EXTRACTION_STATE_CAPTURED Frame="+
        std::to_string(g_frame.load(std::memory_order_relaxed))+
        " Ready="+std::to_string(g_v17Kex.extractionReady?1:0)+
        " VS="+std::to_string(reinterpret_cast<uintptr_t>(g_v17Kex.vs))+
        " PS="+std::to_string(reinterpret_cast<uintptr_t>(g_v17Kex.ps))+
        " Target="+std::to_string(reinterpret_cast<uintptr_t>(
            g_v17Kex.extractionTexture))+
        " Viewport="+(g_v17Kex.extractionViewportValid?
            (std::to_string((UINT)g_v17Kex.extractionViewport.Width)+"x"+
             std::to_string((UINT)g_v17Kex.extractionViewport.Height)):
            std::string("UNKNOWN"))+
        " DirectReplay="+std::to_string(g_v17Kex.extractionViewportAligned?1:0));
#else
    (void)ctx;(void)extractionRTV;
#endif
}

static bool V17IsCachedExtractionInput(ID3D11Texture2D* input)
{
    return input&&g_v17Kex.extractionTexture&&
        input==g_v17Kex.extractionTexture;
}

static bool V17PixelShaderMatches(ID3D11DeviceContext* ctx,
    ID3D11PixelShader* expected)
{
    if(!ctx||!expected)return false;
    ID3D11PixelShader* current=nullptr;
    ctx->PSGetShader(&current,nullptr,nullptr);
    const bool match=current==expected;
    if(current)current->Release();
    return match;
}

static void V17CaptureBlurTrigger(ID3D11DeviceContext* ctx,
    ID3D11Texture2D* input)
{
#if SS2_BLOOM_REPLAY_KEX_EXTRACTION
    if(!ctx||g_v17Kex.blurReady||!g_v17Kex.extractionReady||
       !V17IsCachedExtractionInput(input))return;
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(g_bloomSync.frame!=frame||!g_bloomSync.sawV14Completion)return;
    ctx->PSGetShader(&g_v17Kex.blurPS,nullptr,nullptr);
    g_v17Kex.blurReady=g_v17Kex.blurPS!=nullptr;
    ContextLog("*** V17_KEX_BLUR_TRIGGER_CAPTURED Frame="+
        std::to_string(frame)+" Ready="+
        std::to_string(g_v17Kex.blurReady?1:0)+" PS="+
        std::to_string(reinterpret_cast<uintptr_t>(g_v17Kex.blurPS)));
#else
    (void)ctx;(void)input;
#endif
}

static bool V17ReplayKexExtraction(ID3D11DeviceContext* ctx)
{
#if SS2_BLOOM_REPLAY_KEX_EXTRACTION
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    if(!ctx||!g_v17Kex.extractionReady||!g_v17Kex.blurReady||
       !g_v17CurrentWorldSRV||g_v17CurrentWorldSRVFrame!=frame||
       !V14Ready(ctx)||!g_v14Deferred)
    {
        ++g_v17ReplayFailureCount;
        ContextLog("*** V17_KEX_EXTRACTION_REPLAY_ERROR Frame="+
            std::to_string(frame)+" Reason=NOT_READY Failures="+
            std::to_string(g_v17ReplayFailureCount));
        return false;
    }

    ID3D11DeviceContext* dc=g_v14Deferred;
    dc->ClearState();

    // Restore the captured KEX extraction pipeline with PS0 replaced by this
    // frame's world texture.  This keeps the replay visually identical to KEX.
    dc->IASetPrimitiveTopology(g_v17Kex.topology);
    dc->IASetInputLayout(g_v17Kex.layout);
    dc->IASetVertexBuffers(0,4,g_v17Kex.vertexBuffers,
        g_v17Kex.vertexStrides,g_v17Kex.vertexOffsets);
    dc->IASetIndexBuffer(g_v17Kex.indexBuffer,g_v17Kex.indexFormat,
        g_v17Kex.indexOffset);
    dc->VSSetShader(g_v17Kex.vs,nullptr,0);
    dc->PSSetShader(g_v17Kex.ps,nullptr,0);
    dc->GSSetShader(g_v17Kex.gs,nullptr,0);
    dc->HSSetShader(g_v17Kex.hs,nullptr,0);
    dc->DSSetShader(g_v17Kex.ds,nullptr,0);
    dc->CSSetShader(nullptr,nullptr,0);
    dc->VSSetConstantBuffers(0,4,g_v17Kex.vsCBs);
    dc->PSSetConstantBuffers(0,4,g_v17Kex.psCBs);
    ID3D11ShaderResourceView* extractionSRVs[8]{};
    extractionSRVs[0]=g_v17CurrentWorldSRV;
    for(UINT i=1;i<8;++i)extractionSRVs[i]=g_v17Kex.psSRVs[i];
    dc->PSSetShaderResources(0,8,extractionSRVs);
    dc->PSSetSamplers(0,4,g_v17Kex.psSamplers);
    dc->RSSetState(g_v17Kex.raster);
    dc->OMSetBlendState(g_v17Kex.blend,g_v17Kex.blendFactor,
        g_v17Kex.sampleMask);
    dc->OMSetDepthStencilState(g_v17Kex.depth,g_v17Kex.stencilRef);

    const bool directKexReplay=
        g_v17Kex.extractionViewportAligned &&
        g_v17Kex.extractionViewportValid;

    if(directKexReplay)
    {
        // Current KEX build already extracts directly at bloom resolution.
        // Replay that exact draw into the original extraction texture.  This
        // avoids switching to V15's much wider emergency kernel on skipped
        // extraction frames, which is perceived as emissive flashing.
        dc->RSSetViewports(1,&g_v17Kex.extractionViewport);
        if(g_v17Kex.extractionScissorValid)
            dc->RSSetScissorRects(1,&g_v17Kex.extractionScissor);
        ID3D11RenderTargetView* extractionTarget=g_v17Kex.extractionRTV;
        dc->OMSetRenderTargets(1,&extractionTarget,nullptr);
        dc->Draw(3,0);
        ID3D11ShaderResourceView* emptySRVs[8]{};
        dc->PSSetShaderResources(0,8,emptySRVs);
        dc->OMSetRenderTargets(0,nullptr,nullptr);
    }
    else
    {
        // Legacy/misaligned extraction path: replay KEX full-res, then apply
        // the existing V14 correction into KEX's original bloom source.
        const float black[4]={0,0,0,0};
        dc->ClearRenderTargetView(g_v14FullRTV,black);
        D3D11_VIEWPORT fullVP{};
        fullVP.Width=(float)DLSSOutputWidth();fullVP.Height=(float)DLSSOutputHeight();
        fullVP.MinDepth=0;fullVP.MaxDepth=1;
        D3D11_RECT fullScissor{0,0,(LONG)DLSSOutputWidth(),(LONG)DLSSOutputHeight()};
        dc->RSSetViewports(1,&fullVP);
        dc->RSSetScissorRects(1,&fullScissor);
        ID3D11RenderTargetView* fullTarget=g_v14FullRTV;
        dc->OMSetRenderTargets(1,&fullTarget,nullptr);
        dc->Draw(3,0);
        ID3D11ShaderResourceView* emptySRVs[8]{};
        dc->PSSetShaderResources(0,8,emptySRVs);
        dc->OMSetRenderTargets(0,nullptr,nullptr);

        D3D11_VIEWPORT bloomVP{};
        bloomVP.Width=(float)DLSSBloomWidth();bloomVP.Height=(float)DLSSBloomHeight();
        bloomVP.MinDepth=0;bloomVP.MaxDepth=1;
        D3D11_RECT bloomScissor{0,0,(LONG)DLSSBloomWidth(),(LONG)DLSSBloomHeight()};
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->IASetInputLayout(nullptr);
        ID3D11Buffer* nullVBs[4]{};
        UINT zeros[4]{};
        dc->IASetVertexBuffers(0,4,nullVBs,zeros,zeros);
        dc->IASetIndexBuffer(nullptr,DXGI_FORMAT_UNKNOWN,0);
        dc->VSSetShader(g_v14VS,nullptr,0);
        dc->PSSetShader(g_v14PS,nullptr,0);
        dc->GSSetShader(nullptr,nullptr,0);
        dc->HSSetShader(nullptr,nullptr,0);
        dc->DSSetShader(nullptr,nullptr,0);
        dc->RSSetState(g_v14Raster);
        dc->RSSetViewports(1,&bloomVP);
        dc->RSSetScissorRects(1,&bloomScissor);
        dc->OMSetDepthStencilState(g_v14Depth,0);
        dc->OMSetBlendState(g_v14Blend,nullptr,0xffffffffu);
        ID3D11RenderTargetView* extractionTarget=g_v17Kex.extractionRTV;
        dc->OMSetRenderTargets(1,&extractionTarget,nullptr);
        ID3D11ShaderResourceView* fullSource=g_v14FullSRV;
        dc->PSSetShaderResources(0,1,&fullSource);
        dc->PSSetSamplers(0,1,&g_v14Sampler);
        dc->Draw(3,0);
        ID3D11ShaderResourceView* empty=nullptr;
        dc->PSSetShaderResources(0,1,&empty);
        dc->OMSetRenderTargets(0,nullptr,nullptr);
    }

    ID3D11CommandList* commandList=nullptr;
    const HRESULT hr=dc->FinishCommandList(FALSE,&commandList);
    const bool success=SUCCEEDED(hr)&&commandList;
    if(success)
    {
        if(g_originalExecuteCommandList)
            g_originalExecuteCommandList(ctx,commandList,TRUE);
        else
            ctx->ExecuteCommandList(commandList,TRUE);
        BloomSyncBeginFrame(frame);
        g_bloomSync.sawExtraction=true;
        g_bloomSync.sawV14Start=true;
        g_bloomSync.sawV14Completion=true;
        g_bloomSync.extractionTarget=reinterpret_cast<uintptr_t>(
            g_v17Kex.extractionTexture);
        g_lastBloomExtractionFrame=frame;
        g_lastV14StartFrame=frame;
        g_lastV14CompletedFrame=frame;
        ++g_v17ReplaySuccessCount;
        ContextLog("*** V17_KEX_EXTRACTION_REPLAYED Frame="+
            std::to_string(frame)+" Total="+
            std::to_string(g_v17ReplaySuccessCount)+" Failures="+
            std::to_string(g_v17ReplayFailureCount)+
            " OriginalShader=1 DirectKEXTarget="+
            std::to_string(directKexReplay?1:0)+" StateRestore=1");
    }
    else
    {
        ++g_v17ReplayFailureCount;
        ContextLog("*** V17_KEX_EXTRACTION_REPLAY_ERROR Frame="+
            std::to_string(frame)+" HR="+
            std::to_string(static_cast<unsigned>(hr))+" Failures="+
            std::to_string(g_v17ReplayFailureCount));
    }
    if(commandList)commandList->Release();
    return success;
#else
    (void)ctx;
    return false;
#endif
}

static void V17HandleBloomInputDraw(ID3D11DeviceContext* ctx,
    ID3D11Texture2D* input)
{
#if SS2_BLOOM_REPLAY_KEX_EXTRACTION
    if(!ctx||!V17IsCachedExtractionInput(input))return;
    V17CaptureBlurTrigger(ctx,input);
    const uint64_t frame=g_frame.load(std::memory_order_relaxed);
    const bool missingCurrentExtraction=g_bloomSync.frame==frame&&
        g_bloomSync.sawDLSSCopyback&&!g_bloomSync.sawExtraction;
    if(!missingCurrentExtraction||!g_v17Kex.blurReady||
       !V17PixelShaderMatches(ctx,g_v17Kex.blurPS)||
       g_v17ReplayAttemptFrame==frame)return;
    g_v17ReplayAttemptFrame=frame;
    V17ReplayKexExtraction(ctx);
#else
    (void)ctx;(void)input;
#endif
}

// V15: current-frame fallback for frames where KEX omits its bloom extraction
// but still executes the final composite with the previous bloom texture.
// The fallback is deliberately self-contained: it records three fullscreen
// passes on the existing deferred context, executes with immediate state
// restoration, and is bound only for the one final-composite Draw.
static ID3D11Texture2D* g_v15BloomA=nullptr;
static ID3D11RenderTargetView* g_v15BloomARTV=nullptr;
static ID3D11ShaderResourceView* g_v15BloomASRV=nullptr;
static ID3D11Texture2D* g_v15BloomB=nullptr;
static ID3D11RenderTargetView* g_v15BloomBRTV=nullptr;
static ID3D11ShaderResourceView* g_v15BloomBSRV=nullptr;
static ID3D11PixelShader* g_v15ExtractPS=nullptr;
static ID3D11PixelShader* g_v15BlurHPS=nullptr;
static ID3D11PixelShader* g_v15BlurVPS=nullptr;
static bool g_v15InitAttempted=false;
static uint64_t g_v15GeneratedCount=0;
static uint64_t g_v15FailureCount=0;

static bool V15Ready(ID3D11DeviceContext* ctx)
{
    if(g_v15InitAttempted)
        return g_v15BloomARTV&&g_v15BloomASRV&&g_v15BloomBRTV&&
            g_v15BloomBSRV&&g_v15ExtractPS&&g_v15BlurHPS&&
            g_v15BlurVPS&&g_v14Deferred;
    g_v15InitAttempted=true;
    if(!ctx||!V14Ready(ctx))return false;

    ID3D11Device* dev=nullptr;
    ctx->GetDevice(&dev);
    if(!dev)return false;
    HRESULT hr=S_OK;
    D3D11_TEXTURE2D_DESC td{};
    td.Width=DLSSBloomWidth();td.Height=DLSSBloomHeight();td.MipLevels=1;td.ArraySize=1;
    td.Format=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_DEFAULT;
    td.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
    hr=dev->CreateTexture2D(&td,nullptr,&g_v15BloomA);
    if(SUCCEEDED(hr))hr=dev->CreateRenderTargetView(
        g_v15BloomA,nullptr,&g_v15BloomARTV);
    if(SUCCEEDED(hr))hr=dev->CreateShaderResourceView(
        g_v15BloomA,nullptr,&g_v15BloomASRV);
    if(SUCCEEDED(hr))hr=dev->CreateTexture2D(&td,nullptr,&g_v15BloomB);
    if(SUCCEEDED(hr))hr=dev->CreateRenderTargetView(
        g_v15BloomB,nullptr,&g_v15BloomBRTV);
    if(SUCCEEDED(hr))hr=dev->CreateShaderResourceView(
        g_v15BloomB,nullptr,&g_v15BloomBSRV);

    const char* extract=R"HLSL(
Texture2D<float4> source:register(t0);
SamplerState linearClamp:register(s0);
float4 main(float4 position:SV_Position):SV_Target
{
    uint width,height;source.GetDimensions(width,height);
    float2 uv=position.xy/(float2(width,height)*0.5);
    float3 color=source.SampleLevel(linearClamp,uv,0).rgb;
    float peak=max(color.r,max(color.g,color.b));
    float gate=smoothstep(0.68,0.94,peak);
    return float4(color*gate*0.26,1.0);
}
)HLSL";
    const char* blur=R"HLSL(
Texture2D<float4> source:register(t0);
SamplerState linearClamp:register(s0);
float3 blurAxis(float2 uv,float2 axis)
{
    float3 sum=source.SampleLevel(linearClamp,uv,0).rgb*0.14;
    sum+=(source.SampleLevel(linearClamp,uv+axis*4.0,0).rgb+
          source.SampleLevel(linearClamp,uv-axis*4.0,0).rgb)*0.16;
    sum+=(source.SampleLevel(linearClamp,uv+axis*10.0,0).rgb+
          source.SampleLevel(linearClamp,uv-axis*10.0,0).rgb)*0.12;
    sum+=(source.SampleLevel(linearClamp,uv+axis*20.0,0).rgb+
          source.SampleLevel(linearClamp,uv-axis*20.0,0).rgb)*0.09;
    sum+=(source.SampleLevel(linearClamp,uv+axis*32.0,0).rgb+
          source.SampleLevel(linearClamp,uv-axis*32.0,0).rgb)*0.06;
    return sum;
}
float4 horizontal(float4 position:SV_Position):SV_Target
{
    uint width,height;source.GetDimensions(width,height);
    float2 size=float2(width,height);float2 uv=position.xy/size;
    return float4(blurAxis(uv,float2(1.0/size.x,0.0)),1.0);
}
float4 vertical(float4 position:SV_Position):SV_Target
{
    uint width,height;source.GetDimensions(width,height);
    float2 size=float2(width,height);float2 uv=position.xy/size;
    return float4(blurAxis(uv,float2(0.0,1.0/size.y)),1.0);
}
)HLSL";
    HMODULE dll=LoadLibraryW(L"d3dcompiler_47.dll");
    auto compiler=dll?reinterpret_cast<decltype(&D3DCompile)>(
        GetProcAddress(dll,"D3DCompile")):nullptr;
    if(!compiler)hr=E_FAIL;
    ID3DBlob* extractBlob=nullptr;
    ID3DBlob* horizontalBlob=nullptr;
    ID3DBlob* verticalBlob=nullptr;
    ID3DBlob* errors=nullptr;
    auto compilePS=[&](const char* source,const char* entry,ID3DBlob** blob)
    {
        if(FAILED(hr))return;
        hr=compiler(source,strlen(source),nullptr,nullptr,nullptr,
                    entry,"ps_5_0",0,0,blob,&errors);
        if(FAILED(hr)&&errors)
            ContextLog(std::string("*** V15_SHADER_ERROR ")+entry+" "+
                static_cast<const char*>(errors->GetBufferPointer()));
        if(errors){errors->Release();errors=nullptr;}
    };
    compilePS(extract,"main",&extractBlob);
    compilePS(blur,"horizontal",&horizontalBlob);
    compilePS(blur,"vertical",&verticalBlob);
    if(SUCCEEDED(hr))hr=dev->CreatePixelShader(
        extractBlob->GetBufferPointer(),extractBlob->GetBufferSize(),
        nullptr,&g_v15ExtractPS);
    if(SUCCEEDED(hr))hr=dev->CreatePixelShader(
        horizontalBlob->GetBufferPointer(),horizontalBlob->GetBufferSize(),
        nullptr,&g_v15BlurHPS);
    if(SUCCEEDED(hr))hr=dev->CreatePixelShader(
        verticalBlob->GetBufferPointer(),verticalBlob->GetBufferSize(),
        nullptr,&g_v15BlurVPS);
    if(extractBlob)extractBlob->Release();
    if(horizontalBlob)horizontalBlob->Release();
    if(verticalBlob)verticalBlob->Release();
    dev->Release();
    const bool ready=SUCCEEDED(hr)&&g_v15BloomARTV&&g_v15BloomASRV&&
        g_v15BloomBRTV&&g_v15BloomBSRV&&g_v15ExtractPS&&
        g_v15BlurHPS&&g_v15BlurVPS&&g_v14Deferred;
    ContextLog("*** V15_BLOOM_FALLBACK_INITIALIZED Ready="+
        std::to_string(ready?1:0)+" HR="+
        std::to_string(static_cast<unsigned>(hr)));
    return ready;
}

static bool V15GenerateFallbackBloom(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* currentWorld,
    ID3D11ShaderResourceView** outBloom)
{
    if(outBloom)*outBloom=nullptr;
    if(!ctx||!currentWorld||!outBloom||!V15Ready(ctx))
    {
        ++g_v15FailureCount;
        return false;
    }
    ID3D11DeviceContext* dc=g_v14Deferred;
    dc->ClearState();
    D3D11_VIEWPORT vp{};
    vp.Width=(float)DLSSBloomWidth();vp.Height=(float)DLSSBloomHeight();vp.MinDepth=0;vp.MaxDepth=1;
    D3D11_RECT sc{0,0,(LONG)DLSSBloomWidth(),(LONG)DLSSBloomHeight()};
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->IASetInputLayout(nullptr);
    dc->VSSetShader(g_v14VS,nullptr,0);
    dc->GSSetShader(nullptr,nullptr,0);dc->HSSetShader(nullptr,nullptr,0);
    dc->DSSetShader(nullptr,nullptr,0);dc->CSSetShader(nullptr,nullptr,0);
    dc->RSSetState(g_v14Raster);dc->RSSetViewports(1,&vp);
    dc->RSSetScissorRects(1,&sc);
    dc->OMSetDepthStencilState(g_v14Depth,0);
    dc->OMSetBlendState(g_v14Blend,nullptr,0xffffffffu);
    dc->PSSetSamplers(0,1,&g_v14Sampler);

    auto drawPass=[&](ID3D11RenderTargetView* target,
                      ID3D11PixelShader* shader,
                      ID3D11ShaderResourceView* source)
    {
        dc->OMSetRenderTargets(1,&target,nullptr);
        dc->PSSetShader(shader,nullptr,0);
        dc->PSSetShaderResources(0,1,&source);
        dc->Draw(3,0);
        ID3D11ShaderResourceView* empty=nullptr;
        dc->PSSetShaderResources(0,1,&empty);
        dc->OMSetRenderTargets(0,nullptr,nullptr);
    };
    drawPass(g_v15BloomARTV,g_v15ExtractPS,currentWorld);
    drawPass(g_v15BloomBRTV,g_v15BlurHPS,g_v15BloomASRV);
    drawPass(g_v15BloomARTV,g_v15BlurVPS,g_v15BloomBSRV);

    ID3D11CommandList* cmd=nullptr;
    const HRESULT hr=dc->FinishCommandList(FALSE,&cmd);
    const bool success=SUCCEEDED(hr)&&cmd;
    if(success)
    {
        if(g_originalExecuteCommandList)
            g_originalExecuteCommandList(ctx,cmd,TRUE);
        else
            ctx->ExecuteCommandList(cmd,TRUE);
        *outBloom=g_v15BloomASRV;
        ++g_v15GeneratedCount;
        ContextLog("*** V15_BLOOM_FALLBACK_GENERATED Frame="+
            std::to_string(g_frame.load(std::memory_order_relaxed))+
            " Total="+std::to_string(g_v15GeneratedCount)+
            " Failures="+std::to_string(g_v15FailureCount));
    }
    else
    {
        ++g_v15FailureCount;
        ContextLog("*** V15_BLOOM_FALLBACK_ERROR Frame="+
            std::to_string(g_frame.load(std::memory_order_relaxed))+
            " HR="+std::to_string(static_cast<unsigned>(hr))+
            " Failures="+std::to_string(g_v15FailureCount));
    }
    if(cmd)cmd->Release();
    return success;
}

static V14BloomState V14BloomBefore(ID3D11DeviceContext* ctx) {
 V14BloomState s{};
 if(!ctx||!IsDLSSPostProcessFrame()||!g_worldSceneColorTexture||
    !g_originalOMSetRenderTargets||!g_originalRSSetViewports)return s;
 ctx->OMGetRenderTargets(1,&s.original,&s.dsv);
 if(!s.original){if(s.dsv)s.dsv->Release();return {};}
 ID3D11Resource* resource=nullptr;s.original->GetResource(&resource);
 ID3D11Texture2D* tex=nullptr;
 if(resource)resource->QueryInterface(__uuidof(ID3D11Texture2D),(void**)&tex);
 if(resource)resource->Release();
 D3D11_TEXTURE2D_DESC td{};if(tex)tex->GetDesc(&td);
 if(tex)tex->Release();
 D3D11_RENDER_TARGET_VIEW_DESC vd{};s.original->GetDesc(&vd);
 const bool target=!s.dsv&&td.Width==DLSSBloomWidth()&&td.Height==DLSSBloomHeight()&&td.ArraySize==1&&
     td.SampleDesc.Count==1&&vd.Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB&&
     vd.ViewDimension==D3D11_RTV_DIMENSION_TEXTURE2D&&vd.Texture2D.MipSlice==0;
 ID3D11ShaderResourceView* ps0=nullptr;
 if(target)ctx->PSGetShaderResources(0,1,&ps0);
 ID3D11Texture2D* input=nullptr;
 if(ps0)V13TextureFromSRV(ps0,&input);
 const bool world=input==g_worldSceneColorTexture;
 if(target&&!world)V17HandleBloomInputDraw(ctx,input);
 if(input)input->Release();if(ps0)ps0->Release();
 UINT vpCount=1,scCount=1;
 if(target&&world){ctx->RSGetViewports(&vpCount,&s.viewport);ctx->RSGetScissorRects(&scCount,&s.scissor);}

 // If KEX is already rendering the bright pass with a bloom-sized viewport,
 // there is nothing for V14 to correct.  Treat that current-frame extraction
 // as synchronized.  The old logic required V14Completion unconditionally,
 // causing V15's very wide emergency blur to replace a perfectly current KEX
 // extraction every frame and producing visible halos around emissive lights.
 const bool alreadyAligned=target&&world&&vpCount==1&&scCount==1&&
     s.viewport.TopLeftX==0&&s.viewport.TopLeftY==0&&
     std::fabs(s.viewport.Width-(float)DLSSBloomWidth())<0.5f&&
     std::fabs(s.viewport.Height-(float)DLSSBloomHeight())<0.5f&&
     s.scissor.left==0&&s.scissor.top==0&&
     s.scissor.right<=(LONG)DLSSBloomWidth()&&
     s.scissor.bottom<=(LONG)DLSSBloomHeight();
 if(alreadyAligned)
 {
     // Capture KEX's real, already-correct bright-pass state too.  V17 used to
     // capture only the misaligned/V14 path, so intermittent skipped KEX
     // extraction frames fell through to V15's visibly different fallback
     // blur instead of replaying the original KEX extraction.
     V17CaptureKexExtractionState(ctx,s.original);
     const uint64_t frame=g_frame.load(std::memory_order_relaxed);
     BloomSyncBeginFrame(frame);
     g_bloomSync.sawV14Start=true;
     g_bloomSync.sawV14Completion=true;
     g_lastV14StartFrame=frame;
     g_lastV14CompletedFrame=frame;
     static uint64_t alignedLogs=0;
     if(++alignedLogs<=8||frame%120==0)
         ContextLog("*** V14_BLOOM_ALREADY_ALIGNED Frame="+
             std::to_string(frame)+" Viewport="+
             std::to_string((UINT)s.viewport.Width)+"x"+
             std::to_string((UINT)s.viewport.Height)+
             " Correction=NOT_REQUIRED");
     if(s.original)s.original->Release();
     if(s.dsv)s.dsv->Release();
     return {};
 }

 const bool state=target&&world&&vpCount==1&&scCount==1&&
     s.viewport.TopLeftX==0&&s.viewport.TopLeftY==0&&
     s.viewport.Width==DLSSOutputWidth()&&s.viewport.Height==DLSSOutputHeight()&&
     s.scissor.left==0&&s.scissor.top==0&&
     s.scissor.right<=(LONG)DLSSOutputWidth()&&s.scissor.bottom<=(LONG)DLSSOutputHeight();
 if(!state||!V14Ready(ctx)){
     if(s.original)s.original->Release();if(s.dsv)s.dsv->Release();return {};
 }
 V17CaptureKexExtractionState(ctx,s.original);
 D3D11_RECT full{0,0,(LONG)DLSSOutputWidth(),(LONG)DLSSOutputHeight()};
 ctx->RSSetScissorRects(1,&full);
 const float black[4]={0,0,0,0};
 ctx->ClearRenderTargetView(g_v14FullRTV,black);
 ID3D11RenderTargetView* tmp=g_v14FullRTV;
 g_originalOMSetRenderTargets(ctx,1,&tmp,nullptr);
 s.active=true;
 const uint64_t frame=g_frame.load(std::memory_order_relaxed);
 BloomSyncBeginFrame(frame);
 g_bloomSync.sawV14Start=true;
 g_lastV14StartFrame=frame;
 V16BloomTraceMarker("V14_FULL_RES_EXTRACTION_REDIRECTED");
 return s;
}
static bool V14BloomAfter(ID3D11DeviceContext* ctx,V14BloomState& s) {
 if(!s.active)return false;
 // Original KEX render target and scissor must be restored before the
 // independent downsample command list. All subsequent Draws see KEX state.
 g_originalOMSetRenderTargets(ctx,1,&s.original,s.dsv);
 ctx->RSSetScissorRects(1,&s.scissor);
 g_originalRSSetViewports(ctx,1,&s.viewport);
 ID3D11DeviceContext* dc=g_v14Deferred;
 dc->ClearState();
 D3D11_VIEWPORT vp{};vp.Width=(float)DLSSBloomWidth();vp.Height=(float)DLSSBloomHeight();vp.MinDepth=0;vp.MaxDepth=1;
 D3D11_RECT sc{0,0,(LONG)DLSSBloomWidth(),(LONG)DLSSBloomHeight()};
 dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
 dc->IASetInputLayout(nullptr);
 dc->VSSetShader(g_v14VS,nullptr,0);dc->PSSetShader(g_v14PS,nullptr,0);
 dc->GSSetShader(nullptr,nullptr,0);dc->HSSetShader(nullptr,nullptr,0);
 dc->DSSetShader(nullptr,nullptr,0);dc->CSSetShader(nullptr,nullptr,0);
 dc->RSSetState(g_v14Raster);dc->RSSetViewports(1,&vp);dc->RSSetScissorRects(1,&sc);
 dc->OMSetDepthStencilState(g_v14Depth,0);dc->OMSetBlendState(g_v14Blend,nullptr,0xffffffffu);
 dc->OMSetRenderTargets(1,&s.original,nullptr);
 ID3D11ShaderResourceView* srv=g_v14FullSRV;
 dc->PSSetShaderResources(0,1,&srv);dc->PSSetSamplers(0,1,&g_v14Sampler);
 dc->Draw(3,0);
 ID3D11ShaderResourceView* empty=nullptr;dc->PSSetShaderResources(0,1,&empty);
 dc->OMSetRenderTargets(0,nullptr,nullptr);
 ID3D11CommandList* cmd=nullptr;
 HRESULT hr=dc->FinishCommandList(FALSE,&cmd);
 bool success=SUCCEEDED(hr)&&cmd;
 if(success){
     if(g_originalExecuteCommandList)g_originalExecuteCommandList(ctx,cmd,TRUE);
     else ctx->ExecuteCommandList(cmd,TRUE);
     ++g_v14SuccessCount;
 }else{
     ++g_v14ErrorCount;
     ContextLog("*** V14_BLOOM_ERROR DownsampleHR="+std::to_string((unsigned)hr));
     // Failed helper -> fall back to unmodified KEX extraction (no blank bloom).
     g_originalDraw(ctx,3,0);
 }
 if(cmd)cmd->Release();
 const uint64_t frame=g_frame.load(std::memory_order_relaxed);
 if(success)
 {
   BloomSyncBeginFrame(frame);
   g_bloomSync.sawV14Completion=true;
   g_lastV14CompletedFrame=frame;
   V16BloomTraceMarker("V14_DOWNSAMPLE_COMPLETE");
 }
 if(g_v14SuccessCount<=5||frame%120==0||V11CaptureThisFrame())
   ContextLog("*** V14_BLOOM_REPROJECTED Frame="+std::to_string(frame)+
       " OriginalBrightPass=2560x1440 CorrectedTarget=1280x720 Success="+
       std::to_string(success?1:0)+" Total="+std::to_string(g_v14SuccessCount)+
       " Failures="+std::to_string(g_v14ErrorCount)+" StateRestore=1");
 if(s.original)s.original->Release();if(s.dsv)s.dsv->Release();
 s.original=nullptr;s.dsv=nullptr;s.active=false;
 return success;
}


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

    cached = GetPrivateProfileIntW(
        L"DLSS.Features",
        L"NativeFullResDepthReplay",
        1,
        SSSGetIniPath().c_str()) != 0 ? 1 : 0;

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
        g_insideSSSRecording ||
        !g_dlssLowResWorldTargetBound ||
        IsDLSSPostProcessFrame() ||
        g_v19Viewmodel.isolateDepthWritingGeometry ||
        !g_originalOMSetRenderTargets ||
        !g_originalRSSetViewports ||
        !g_originalClearDepthStencilView)
    {
        return scope;
    }

    // Do NOT gate this replay on g_candidateBoundAsOMUAV. KEX can carry the
    // tracked AO/lighting UAV binding across the Present boundary, so that
    // diagnostic flag may still be true when the next frame's geometry starts.
    // The old gate therefore allowed native-depth replay on the first frame
    // only. The actual low-resolution RTV+DSV pair and depth-write checks below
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
        SSSGetIniPath().c_str()) != 0 ? 1 : 0;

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

static void STDMETHODCALLTYPE HookDrawIndexed(
    ID3D11DeviceContext* context,
    UINT IndexCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation)
{
    LogDrawHookHeartbeat("DrawIndexed", g_heartbeatDrawIndexedCount);

    RecordActiveProjectionDraw(
        context,
        true,
        false,
        static_cast<uint64_t>(IndexCount)
    );

    LogDrawProjectionCorrelation(context, "DrawIndexed");

    ProbeDLSSWorldDrawRaster(context, "DrawIndexed");

    ProbeDLSSFirstPostPassInputs(context);

    LogDLSSCompositionAuxInputs(
        context,
        g_frame.load(std::memory_order_relaxed));

    // Draw sequence 15 in the supplied log is the FIRST indexed draw after
    // the visible world has been composited into the final backbuffer.
    ID3D11RenderTargetView* suspectRTV = nullptr;
    const bool suspect = ProbeDLSSSuspectFinalIndexed(
        context, IndexCount, StartIndexLocation, BaseVertexLocation,
        &suspectRTV);
#if SS2_DLSS_SKIP_SUSPECT_FINAL_INDEXED_DRAW
    if (suspect)
    {
        static unsigned int s_skipLogs = 0;
        if (s_skipLogs++ < 4)
            ContextLog("*** DLSS FINAL INDEXED SKIPPED Frame=" +
                std::to_string(g_frame.load(std::memory_order_relaxed)));
        if (suspectRTV) suspectRTV->Release();
        return; // A/B ONLY: do not persist if this drops required HUD content.
    }
#endif
    const V12PostDrawState v12Post=V12PostBefore(context,"DrawIndexed",IndexCount);
    DepthProbeDraw(context,"DrawIndexed");
    V18TraceDraw(context,"DrawIndexed",IndexCount,
        StartIndexLocation,BaseVertexLocation,0);
    V16BloomTraceDraw(context,"DrawIndexed",IndexCount,
        StartIndexLocation,BaseVertexLocation,0);
    V19ViewmodelDrawScope v19Viewmodel=V19BeforeIndexedDraw(context);

    // Build KEX's native output-resolution depth in parallel with the low-res
    // world. Do this before DrawIsolationProbe can replace the material PS, so
    // alpha-tested geometry keeps the game's original clip/discard behavior.
    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!v19Viewmodel.active)
        nativeDepthReplay =
            BeginNativeFullResDepthReplay(context, "DrawIndexed");
    if (nativeDepthReplay.active)
    {
        g_originalDrawIndexed(
            context, IndexCount, StartIndexLocation, BaseVertexLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    DrawIsolationProbe::SavedPixelShader isolationState{};
    ObjectIsolationProbe::SavedPixelShader objectIsolationState{};
    if (!g_insideSSSRecording && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry)
    {
        const auto frame = g_frame.load(std::memory_order_relaxed);
        AnimatedDrawProbe::WorldFrame(frame);
        AnimatedDrawProbe::Draw(context, frame, g_dlssLowResDrawCount,
            "DrawIndexed", 1, IndexCount, StartIndexLocation, BaseVertexLocation);

        DrawIsolationProbe::BeginIndexed(
            context, frame, g_dlssLowResDrawCount,
            IndexCount, StartIndexLocation, isolationState);

        // The generic object probe is intentionally lower priority than the
        // old mutant-specific isolation probe.  Do not stack replacement
        // pixel shaders if both probes are accidentally enabled.
        if (!isolationState.changed)
        {
            ObjectIsolationProbe::BeginIndexed(
                context, frame, g_dlssLowResDrawCount,
                IndexCount, StartIndexLocation, BaseVertexLocation,
                objectIsolationState);
        }
    }
    const NativeDepthViewportFixState nativeAOVP =
        MaybeCorrectNativeDepthConsumerViewport(context, "DrawIndexed");

    g_originalDrawIndexed(
        context,
        IndexCount,
        StartIndexLocation,
        BaseVertexLocation
    );

    RestoreNativeDepthConsumerViewport(context, nativeAOVP);
    if (g_candidateBoundAsOMUAV || g_candidateBoundAsRTV)
        ProbeCandidateWriter(context, false);
    ObjectIsolationProbe::EndIndexed(context, objectIsolationState);
    DrawIsolationProbe::EndIndexed(context, isolationState);
    if (!g_insideSSSRecording &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture &&
        SSSIsEnabled() &&
        (g_sssConfig.protectTransparentWorld || g_sssConfig.debugView >= 3))
        g_sssTransparentCoverage.Capture(context,
            g_frame.load(std::memory_order_relaxed),
            g_dlssWorldColorTexture, [&]() {
                g_originalDrawIndexed(context, IndexCount,
                    StartIndexLocation, BaseVertexLocation);
            });
    // A magenta-only test verified this shared mesh across multiple mutants,
    // alive and dead. Replay both material ranges with the ORIGINAL KEX VS
    // into a private actor depth mask. Never reinterpret the bind-pose VB as
    // already-posed world coordinates for the old Hybrid Submit API.
    if (!g_insideSSSRecording && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture && g_originalOMSetRenderTargets &&
        ((IndexCount == 6486 && StartIndexLocation == 0) ||
         (IndexCount == 978 && StartIndexLocation == 6486)) &&
        BaseVertexLocation == 0)
    {
        ActorShadowLoadConfig();
        if (g_actorShadowConfig.enabled)
        {
            ID3D11Buffer* vb = nullptr;
            UINT stride = 0, offset = 0;
            context->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
            D3D11_BUFFER_DESC vbDesc{};
            if (vb) vb->GetDesc(&vbDesc);
            ID3D11Buffer* ib = nullptr;
            DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
            UINT ibOffset = 0;
            context->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
            const bool mutantMesh = vb && ib &&
                vbDesc.ByteWidth == 74976 && stride == 44 &&
                ibFormat == DXGI_FORMAT_R16_UINT && ibOffset == 0;
            if (vb) vb->Release();
            if (ib) ib->Release();
            if (mutantMesh)
            {
                const auto frame = g_frame.load(std::memory_order_relaxed);
                MutantLightProbe::Observe(context, frame, IndexCount);
                uint32_t drawIndex = UINT32_MAX;
                const auto indexStatus = KexActorDrawIndex::GetBoundStatus(
                    context, frame, &drawIndex);
                const bool hasDrawIndex =
                    indexStatus == KexActorDrawIndex::BoundStatus::Ready;
                if (!hasDrawIndex)
                    ActorRoomLightAdapter::RecordDrawIndex(frame, indexStatus);
                const uint64_t actorKey = hasDrawIndex ?
                    (0x4D55544100000000ull | uint64_t(drawIndex + 1u)) : 0;
                const bool captured = hasDrawIndex ?
                    g_actorShadows.CaptureWithActorKey(context, frame,
                        g_dlssWorldColorTexture, actorKey, IndexCount,
                        StartIndexLocation, BaseVertexLocation,
                        g_originalDrawIndexed, g_originalOMSetRenderTargets) :
                    g_actorShadows.Capture(context, frame,
                        g_dlssWorldColorTexture, IndexCount,
                        StartIndexLocation, BaseVertexLocation,
                        g_originalDrawIndexed, g_originalOMSetRenderTargets);
                if (captured)
                {
                    if (hasDrawIndex)
                        ActorOffscreenPoseProbe::Observe(context,frame,actorKey,SSSGetIniPath());
                    if (hasDrawIndex)
                        ActorRoomLightAdapter::AssignForKey(
                            g_actorShadows, context, frame, actorKey);
                    static uint64_t captures = 0;
                    if (++captures <= 8 || captures % 1200 == 0)
                        ContextLog("[ACTOR] Actor depth captured Frame=" +
                            std::to_string(frame) + " Indices=" +
                            std::to_string(IndexCount) + " Draws=" +
                            std::to_string(g_actorShadows.CaptureCount()));
                }
                else
                {
                    static uint64_t failures = 0;
                    if (++failures <= 8 || failures % 600 == 0)
                        ContextLog("[ACTOR] Capture failed: " +
                            g_actorShadows.Error());
                }
            }
        }
    }

    // Generic human/corpse caster path discovered with ObjectIsolationProbe.
    // Signature from the verified corpse/hybrid mesh:
    //   VB bytes = 50644, stride = 44
    //   IB bytes = 10944, format = R16_UINT, offset = 0
    //   BaseVertex = 0
    //   material ranges = {144@0, 1260@144, 4068@1404}
    //
    // The mesh is emitted material-major, so range-local occurrence N across
    // all three material ranges is the same object instance. Give those draws
    // one stable actor key so the R8_UINT ID mask stays contiguous per object.
    if (!g_insideSSSRecording && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture && g_originalOMSetRenderTargets &&
        BaseVertexLocation == 0 &&
        ((IndexCount == 144 && StartIndexLocation == 0) ||
         (IndexCount == 1260 && StartIndexLocation == 144) ||
         (IndexCount == 4068 && StartIndexLocation == 1404)))
    {
        ActorShadowLoadConfig();
        if (g_actorShadowConfig.enabled)
        {
            ID3D11Buffer* vb = nullptr;
            UINT stride = 0;
            UINT vbOffset = 0;
            context->IAGetVertexBuffers(
                0, 1, &vb, &stride, &vbOffset);

            D3D11_BUFFER_DESC vbDesc{};
            if (vb)
                vb->GetDesc(&vbDesc);

            ID3D11Buffer* ib = nullptr;
            DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
            UINT ibOffset = 0;
            context->IAGetIndexBuffer(
                &ib, &ibFormat, &ibOffset);

            D3D11_BUFFER_DESC ibDesc{};
            if (ib)
                ib->GetDesc(&ibDesc);

            const bool humanMesh =
                vb && ib &&
                vbDesc.ByteWidth == 50644 &&
                stride == 44 &&
                ibDesc.ByteWidth == 10944 &&
                ibFormat == DXGI_FORMAT_R16_UINT &&
                ibOffset == 0;

            if (humanMesh)
            {
                const uint64_t frame =
                    g_frame.load(std::memory_order_relaxed);

                g_humanShadowGrouping.BeginFrame(frame);

                UINT instanceSlot = 0;
                if (g_humanShadowGrouping.GetInstanceSlot(
                        IndexCount,
                        StartIndexLocation,
                        instanceSlot))
                {
                    // "HUMN" namespace + 1-based material-group instance slot.
                    // Slot 0 was the corpse in the identification capture;
                    // later slots were the standing human/hybrid instances.
                    const uint64_t actorKey =
                        0x48554D4E00000000ull |
                        static_cast<uint64_t>(instanceSlot + 1u);

                    const bool captured =
                        g_actorShadows.CaptureWithActorKey(
                            context,
                            frame,
                            g_dlssWorldColorTexture,
                            actorKey,
                            IndexCount,
                            StartIndexLocation,
                            BaseVertexLocation,
                            g_originalDrawIndexed,
                            g_originalOMSetRenderTargets);

                    static uint64_t humanCaptures = 0;
                    static uint64_t humanFailures = 0;

                    if (captured)
                    {
                        ActorOffscreenPoseProbe::Observe(context,frame,actorKey,SSSGetIniPath());
                        ActorRoomLightAdapter::AssignForKey(
                            g_actorShadows, context, frame, actorKey);
                        if (++humanCaptures <= 18 ||
                            humanCaptures % 1200 == 0)
                        {
                            ContextLog(
                                "[CASTER] Human/corpse depth captured"
                                " Frame=" + std::to_string(frame) +
                                " Slot=" + std::to_string(instanceSlot) +
                                " ActorKey=" + std::to_string(actorKey) +
                                " Indices=" + std::to_string(IndexCount) +
                                " Start=" + std::to_string(StartIndexLocation) +
                                " Draws=" +
                                std::to_string(
                                    g_actorShadows.CaptureCount()) +
                                " Actors=" +
                                std::to_string(
                                    g_actorShadows.ActorCount()));
                        }
                    }
                    else
                    {
                        if (++humanFailures <= 12 ||
                            humanFailures % 600 == 0)
                        {
                            ContextLog(
                                "[CASTER] Human/corpse capture failed"
                                " Frame=" + std::to_string(frame) +
                                " Slot=" + std::to_string(instanceSlot) +
                                " Indices=" + std::to_string(IndexCount) +
                                " Start=" + std::to_string(StartIndexLocation) +
                                " Error=" +
                                g_actorShadows.Error());
                        }
                    }
                }
            }

            if (vb)
                vb->Release();
            if (ib)
                ib->Release();
        }
    }

    // Optional, verified actor mesh profiles. A profile describes one mesh
    // family and its material ranges; it does not hard-code a mask ID.
    // Keep the existing mutant and human paths authoritative for their meshes.
    const bool knownMutantRange = BaseVertexLocation == 0 &&
        ((IndexCount == 6486 && StartIndexLocation == 0) ||
         (IndexCount == 978 && StartIndexLocation == 6486));
    const bool knownHumanRange = BaseVertexLocation == 0 &&
        ((IndexCount == 144 && StartIndexLocation == 0) ||
         (IndexCount == 1260 && StartIndexLocation == 144) ||
         (IndexCount == 4068 && StartIndexLocation == 1404));
    if (g_actorShadowConfig.enabled && ActorMeshProfiles::Count() &&
        !knownMutantRange && !knownHumanRange &&
        !g_insideSSSRecording && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture && g_originalOMSetRenderTargets)
    {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        uint64_t actorKey = 0;
        UINT profile = 0;
        if (ActorMeshProfiles::Match(context, frame, IndexCount,
            StartIndexLocation, BaseVertexLocation, actorKey, profile))
        {
            static UINT eggProfileDraws = 0;
            const bool eggDiagnostic = profile == 6 &&
                (++eggProfileDraws <= 18 || eggProfileDraws % 360 < 3);
            UINT depthWrite = UINT_MAX, depthFunc = UINT_MAX;
            UINT blendEnabled = UINT_MAX;
            if (eggDiagnostic)
            {
                ID3D11DepthStencilState* state = nullptr;
                UINT stencilRef = 0;
                context->OMGetDepthStencilState(&state, &stencilRef);
                if (state)
                {
                    D3D11_DEPTH_STENCIL_DESC desc{};
                    state->GetDesc(&desc);
                    depthWrite = static_cast<UINT>(desc.DepthWriteMask);
                    depthFunc = static_cast<UINT>(desc.DepthFunc);
                    state->Release();
                }
                ID3D11BlendState* blend = nullptr;
                FLOAT factors[4]{};
                UINT sampleMask = 0;
                context->OMGetBlendState(&blend, factors, &sampleMask);
                if (blend)
                {
                    D3D11_BLEND_DESC desc{};
                    blend->GetDesc(&desc);
                    blendEnabled = desc.RenderTarget[0].BlendEnable ? 1u : 0u;
                    blend->Release();
                }
            }
            const bool captured = g_actorShadows.CaptureWithActorKey(
                context, frame, g_dlssWorldColorTexture, actorKey,
                IndexCount, StartIndexLocation, BaseVertexLocation,
                g_originalDrawIndexed, g_originalOMSetRenderTargets);
            ActorRoomLightAdapter::AssignmentReport eggLight{};
            if (captured)
            {
                ActorOffscreenPoseProbe::Observe(context,frame,actorKey,SSSGetIniPath());
                ActorRoomLightAdapter::AssignForKey(
                    g_actorShadows, context, frame, actorKey,
                    eggDiagnostic ? &eggLight : nullptr);
            }
            if (eggDiagnostic)
            {
                ContextLog("[ACTOR] EGG_DIAG Frame=" +
                    std::to_string(frame) +
                    " Key=" + std::to_string(actorKey) +
                    " Range=" + std::to_string(IndexCount) + "@" +
                    std::to_string(StartIndexLocation) +
                    " Captured=" + std::to_string(captured) +
                    " FrameGeometry=" + std::to_string(
                        g_actorShadows.GeometryBatchCount()) +
                    " DepthWrite=" + std::to_string(depthWrite) +
                    " DepthFunc=" + std::to_string(depthFunc) +
                    " Blend=" + std::to_string(blendEnabled) +
                    " DrawIndexStatus=" + std::to_string(
                        eggLight.indexStatus) +
                    " LightStatus=" + std::to_string(
                        eggLight.lightStatus) +
                    " LightFailure=" + std::to_string(
                        eggLight.lightFailure) +
                    " Sources=" + std::to_string(
                        eggLight.sourceCount) +
                    " Brightness=" + std::to_string(
                        eggLight.brightness[0]) + "," +
                        std::to_string(eggLight.brightness[1]) +
                    " Position0=" + std::to_string(
                        eggLight.position[0][0]) + "," +
                        std::to_string(eggLight.position[0][1]) + "," +
                        std::to_string(eggLight.position[0][2]) +
                    " Position1=" + std::to_string(
                        eggLight.position[1][0]) + "," +
                        std::to_string(eggLight.position[1][1]) + "," +
                        std::to_string(eggLight.position[1][2]) +
                    " Verified=" + std::to_string(
                        g_actorShadows.VerifiedLightCount()) +
                    " Held=" + std::to_string(
                        g_actorShadows.HeldLightCount()) +
                    " Error=" + (captured ? "none" :
                        g_actorShadows.Error()));
            }
            static UINT profileLogs = 0;
            if (++profileLogs <= 24 || profileLogs % 1200 == 0)
                ContextLog("[ACTOR] Profile=" + std::to_string(profile) +
                    " Frame=" + std::to_string(frame) +
                    " Key=" + std::to_string(actorKey) +
                    " Indices=" + std::to_string(IndexCount) +
                    " Start=" + std::to_string(StartIndexLocation) +
                    " Captured=" + std::to_string(captured) +
                    " ActorSlots=" + std::to_string(
                        g_actorShadows.ActorCount()) +
                    " Error=" + (captured ? "none" :
                        g_actorShadows.Error()));
        }
    }

    V19AfterIndexedDraw(context,v19Viewmodel);
    V12PostAfter(context,v12Post);
    if (suspectRTV) PresentCompareMarkOverlay();
    if (suspectRTV)
    {
        static unsigned int s_postLogs = 0;
        if (s_postLogs++ < 4)
            ProbeDLSSPostDrawOutput(context, suspectRTV, 902); // AFTER.
        suspectRTV->Release();
    }

    PresentComparePostWrite(context, "DrawIndexed");
    ProbeFirstPostHandoffDraw(context, "DrawIndexed");

    // Then capture the candidate.
    if (g_candidateBoundAsOMUAV)
    {
        TryDumpCandidateAfterDraw(
            context,
            "DrawIndexed"
        );
    }

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "DrawIndexed"
    );
}

static void STDMETHODCALLTYPE HookDraw(
    ID3D11DeviceContext* context,
    UINT VertexCount,
    UINT StartVertexLocation)
{
    LogDrawHookHeartbeat("Draw", g_heartbeatDrawCount);

    RecordActiveProjectionDraw(
        context,
        false,
        false,
        static_cast<uint64_t>(VertexCount)
    );

    LogDrawProjectionCorrelation(context, "Draw");

    if (!g_insideSSSRecording && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() &&
        !g_v19Viewmodel.isolateDepthWritingGeometry)
    {
        const auto frame = g_frame.load(std::memory_order_relaxed);
        AnimatedDrawProbe::WorldFrame(frame);
        AnimatedDrawProbe::Draw(context, frame, g_dlssLowResDrawCount,
            "Draw", 1, VertexCount, StartVertexLocation, 0);
    }

    ProbeDLSSWorldDrawRaster(context, "Draw");

    ProbeDLSSFirstPostPassInputs(context);

    LogDLSSCompositionAuxInputs(
        context,
        g_frame.load(std::memory_order_relaxed));

    V18TraceDraw(context,"Draw",VertexCount,StartVertexLocation,0,0);
    V16BloomTraceDraw(context,"Draw",VertexCount,StartVertexLocation,0,0);
    ID3D11Texture2D* v9BloomTarget=nullptr;
    V9BloomBefore(context,&v9BloomTarget);
    V13Intercept v13Bloom=V13BloomBeforeDraw(context);
    const V12PostDrawState v12Post=V12PostBefore(context,"Draw",VertexCount);
    DepthProbeDraw(context,"Draw");
    V14BloomState v14Bloom=V14BloomBefore(context);
    V19ViewmodelDrawScope v19Viewmodel=V19BeforeIndexedDraw(context);

    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!v19Viewmodel.active)
        nativeDepthReplay =
            BeginNativeFullResDepthReplay(context, "Draw");
    if (nativeDepthReplay.active)
    {
        g_originalDraw(context, VertexCount, StartVertexLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    const NativeDepthViewportFixState nativeAOVP =
        MaybeCorrectNativeDepthConsumerViewport(context, "Draw");

    g_originalDraw(
        context,
        VertexCount,
        StartVertexLocation
    );

    RestoreNativeDepthConsumerViewport(context, nativeAOVP);
    if (!g_insideSSSRecording &&
        !IsDLSSPostProcessFrame() && !v19Viewmodel.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture &&
        SSSIsEnabled() &&
        (g_sssConfig.protectTransparentWorld || g_sssConfig.debugView >= 3))
        g_sssTransparentCoverage.Capture(context,
            g_frame.load(std::memory_order_relaxed),
            g_dlssWorldColorTexture, [&]() {
                g_originalDraw(context, VertexCount, StartVertexLocation);
            });
    if (g_candidateBoundAsOMUAV || g_candidateBoundAsRTV)
        ProbeCandidateWriter(context, false);
    V19AfterIndexedDraw(context,v19Viewmodel);
    V14BloomAfter(context,v14Bloom);
    V13BloomAfterDraw(context,v13Bloom);
    V12PostAfter(context,v12Post);
    V11CaptureLightingProducer(context);

    if(v9BloomTarget)
    {
        V9CaptureLightROI(context,v9BloomTarget,"BLOOM_EXTRACT_OUTPUT");
        v9BloomTarget->Release();
    }
    MarkDLSSCompositedBackbuffer(context);
    PresentComparePostWrite(context, "Draw");
    ProbeFirstPostHandoffDraw(context, "Draw");

    if (g_candidateBoundAsOMUAV)
    {
        TryDumpCandidateAfterDraw(
            context,
            "Draw"
        );
    }

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "Draw"
    );
}

static void STDMETHODCALLTYPE HookDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    UINT IndexCountPerInstance,
    UINT InstanceCount,
    UINT StartIndexLocation,
    INT BaseVertexLocation,
    UINT StartInstanceLocation)


{
    LogDrawHookHeartbeat("DrawIndexedInstanced", g_heartbeatDrawIndexedInstancedCount);

    RecordActiveProjectionDraw(
        context,
        true,
        true,
        static_cast<uint64_t>(IndexCountPerInstance) *
        static_cast<uint64_t>(InstanceCount)
    );

    LogDrawProjectionCorrelation(context, "DrawIndexedInstanced");

    if (!g_insideSSSRecording && g_dlssLowResWorldTargetBound &&
        !IsDLSSPostProcessFrame() &&
        !g_v19Viewmodel.isolateDepthWritingGeometry)
    {
        const auto frame = g_frame.load(std::memory_order_relaxed);
        AnimatedDrawProbe::WorldFrame(frame);
        AnimatedDrawProbe::Draw(context, frame, g_dlssLowResDrawCount,
            "DrawIndexedInstanced", InstanceCount, IndexCountPerInstance,
            StartIndexLocation, BaseVertexLocation);
    }

    const V12PostDrawState v12Post=V12PostBefore(context,"DrawIndexedInstanced",
        IndexCountPerInstance*InstanceCount);
    V18TraceDraw(context,"DrawIndexedInstanced",IndexCountPerInstance,
        InstanceCount,BaseVertexLocation,StartInstanceLocation);
    V16BloomTraceDraw(context,"DrawIndexedInstanced",IndexCountPerInstance,
        InstanceCount,BaseVertexLocation,StartInstanceLocation);

    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!lateSurface.active)
        nativeDepthReplay=BeginNativeFullResDepthReplay(context, "DrawIndexedInstanced");
    if (nativeDepthReplay.active)
    {
        g_originalDrawIndexedInstanced(
            context, IndexCountPerInstance, InstanceCount,
            StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    g_originalDrawIndexedInstanced(
        context,
        IndexCountPerInstance,
        InstanceCount,
        StartIndexLocation,
        BaseVertexLocation,
        StartInstanceLocation
    );
    if (!g_insideSSSRecording &&
        !IsDLSSPostProcessFrame() && !lateSurface.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture &&
        SSSIsEnabled() &&
        (g_sssConfig.protectTransparentWorld || g_sssConfig.debugView >= 3))
        g_sssTransparentCoverage.Capture(context,
            g_frame.load(std::memory_order_relaxed),
            g_dlssWorldColorTexture, [&]() {
                g_originalDrawIndexedInstanced(context,
                    IndexCountPerInstance, InstanceCount,
                    StartIndexLocation, BaseVertexLocation,
                    StartInstanceLocation);
            });
    if (g_candidateBoundAsOMUAV || g_candidateBoundAsRTV)
        ProbeCandidateWriter(context, false);
    V19AfterIndexedDraw(context,lateSurface);
    V12PostAfter(context,v12Post);
    TraceRemainingDraw(context,"DrawIndexedInstanced",IndexCountPerInstance,InstanceCount);

    ProbeFirstPostHandoffDraw(context, "DrawIndexedInstanced");

    ++g_drawIndexedInstancedCount;
    if (g_candidateBoundAsOMUAV &&
        g_drawIndexedInstancedCount <= 10)
    {
        ContextLog(
            "*** DrawIndexedInstanced while candidate OM UAV bound ***"
        );
    }

    if (g_candidateBoundAsOMUAV)
    {
        TryDumpCandidateAfterDraw(
            context,
            "DrawIndexedInstanced"
        );
    }

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "DrawIndexedInstanced"
    );
}


static void STDMETHODCALLTYPE HookDrawInstanced(
    ID3D11DeviceContext* context,
    UINT VertexCountPerInstance,
    UINT InstanceCount,
    UINT StartVertexLocation,
    UINT StartInstanceLocation)
{
    LogDrawHookHeartbeat("DrawInstanced", g_heartbeatDrawInstancedCount);

    RecordActiveProjectionDraw(
        context,
        false,
        true,
        static_cast<uint64_t>(VertexCountPerInstance) *
        static_cast<uint64_t>(InstanceCount)
    );

    LogDrawProjectionCorrelation(context, "DrawInstanced");

    const V12PostDrawState v12Post=V12PostBefore(context,"DrawInstanced",
        VertexCountPerInstance*InstanceCount);
    V18TraceDraw(context,"DrawInstanced",VertexCountPerInstance,
        InstanceCount,StartVertexLocation,StartInstanceLocation);
    V16BloomTraceDraw(context,"DrawInstanced",VertexCountPerInstance,
        InstanceCount,StartVertexLocation,StartInstanceLocation);

    V19ViewmodelDrawScope lateSurface=V19BeforeIndexedDraw(context);
    NativeFullResDepthReplayScope nativeDepthReplay{};
    if (!lateSurface.active)
        nativeDepthReplay=BeginNativeFullResDepthReplay(context, "DrawInstanced");
    if (nativeDepthReplay.active)
    {
        g_originalDrawInstanced(
            context, VertexCountPerInstance, InstanceCount,
            StartVertexLocation, StartInstanceLocation);
        EndNativeFullResDepthReplay(context, nativeDepthReplay, true);
    }

    g_originalDrawInstanced(
        context,
        VertexCountPerInstance,
        InstanceCount,
        StartVertexLocation,
        StartInstanceLocation
    );
    if (!g_insideSSSRecording && !IsDLSSPostProcessFrame() && !lateSurface.active &&
        !g_v19Viewmodel.isolateDepthWritingGeometry &&
        g_dlssWorldColorTexture &&
        SSSIsEnabled() &&
        (g_sssConfig.protectTransparentWorld || g_sssConfig.debugView >= 3))
        g_sssTransparentCoverage.Capture(context,
            g_frame.load(std::memory_order_relaxed),
            g_dlssWorldColorTexture, [&]() {
                g_originalDrawInstanced(context, VertexCountPerInstance,
                    InstanceCount, StartVertexLocation,
                    StartInstanceLocation);
            });
    if (g_candidateBoundAsOMUAV || g_candidateBoundAsRTV)
        ProbeCandidateWriter(context, false);
    V19AfterIndexedDraw(context,lateSurface);
    V12PostAfter(context,v12Post);
    TraceRemainingDraw(context,"DrawInstanced",VertexCountPerInstance,InstanceCount);

    ProbeFirstPostHandoffDraw(context, "DrawInstanced");

    ++g_drawInstancedCount;

    if (g_candidateBoundAsOMUAV &&
        g_drawInstancedCount <= 10)
    {
        ContextLog(
            "*** DrawInstanced  while candidate OM UAV bound ***"
        );
    }

    if (g_candidateBoundAsOMUAV)
    {
        TryDumpCandidateAfterDraw(
            context,
            "DrawInstanced"
        );
    }

    DumpCurrentlyBoundGraphicsFullResTextures(
        context,
        "DrawInstanced"
    );
}


static void LogImmediateContextVtableIntegrity(
    ID3D11DeviceContext* /*context*/)
{
    // Production build: integrity logging disabled.
}


static void RepairImmediateDrawHooksIfNeeded(
    ID3D11DeviceContext* context,
    const char* reason)
{
    if (!context)
        return;

    void** vtable =
        *reinterpret_cast<void***>(context);

    UINT repairedSlots = 0;

    auto repairSlot =
        [&](size_t slot,
            void* expectedHook)
        {
            if (vtable[slot] == expectedHook)
                return;

            DWORD oldProtect = 0;

            if (!VirtualProtect(
                &vtable[slot],
                sizeof(void*),
                PAGE_EXECUTE_READWRITE,
                &oldProtect))
            {
                return;
            }

            InterlockedExchangePointer(
                &vtable[slot],
                expectedHook
            );

            DWORD unused = 0;

            VirtualProtect(
                &vtable[slot],
                sizeof(void*),
                oldProtect,
                &unused
            );

            FlushInstructionCache(
                GetCurrentProcess(),
                &vtable[slot],
                sizeof(void*)
            );

            ++repairedSlots;
        };

    repairSlot(
        12,
        reinterpret_cast<void*>(&HookDrawIndexed)
    );

    repairSlot(
        13,
        reinterpret_cast<void*>(&HookDraw)
    );

    repairSlot(
        20,
        reinterpret_cast<void*>(&HookDrawIndexedInstanced)
    );

    repairSlot(
        21,
        reinterpret_cast<void*>(&HookDrawInstanced)
    );

    repairSlot(
        38,
        reinterpret_cast<void*>(&HookDrawAuto)
    );

    repairSlot(
        39,
        reinterpret_cast<void*>(&HookDrawIndexedInstancedIndirect)
    );

    repairSlot(
        40,
        reinterpret_cast<void*>(&HookDrawInstancedIndirect)
    );

    if (repairedSlots > 0)
    {
        static std::atomic<uint64_t>
            s_rearmLogCount{ 0 };

        const uint64_t rearmIndex =
            s_rearmLogCount.fetch_add(
                1,
                std::memory_order_relaxed
            ) + 1;

        // Keep diagnostics useful without flooding the log.
        if (rearmIndex <= 20 ||
            (rearmIndex % 1000) == 0)
        {
            std::ostringstream log;
            log
                << "*** DRAW HOOKS REARMED"
                << " Index=" << rearmIndex
                << " Frame="
                << g_frame.load(std::memory_order_relaxed)
                << " Reason="
                << (reason ? reason : "Unknown")
                << " Slots=" << repairedSlots
                << " Context=" << context
                << " VTable=" << vtable;

            ContextLog(log.str());
        }
    }
}



void ProbeImmediateContextVtableIntegrityFromDevice(
    ID3D11Device* device)
{
    if (!device)
        return;

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);

    if (!context)
        return;

    // Repair the Draw-family hooks on every Present.
    // The runtime/game restores these slots shortly after startup,
    // while the other context hooks remain intact.
    RepairImmediateDrawHooksIfNeeded(
        context,
        "Present"
    );

    RunSparseCameraMotionSanityProbe(
        device,
        context
    );

    GenerateFullResolutionCameraMotion(
        device,
        context
    );

    static std::atomic<uint64_t>
        s_presentIntegrityProbeCount{ 0 };

    const uint64_t probe =
        s_presentIntegrityProbeCount.fetch_add(
            1,
            std::memory_order_relaxed) + 1;

    // First 10 Presents, then every 120 Presents.
    if (probe <= 10 ||
        (probe % 120) == 0)
    {
        LogImmediateContextVtableIntegrity(
            context
        );
    }

    context->Release();
}


void HookDeviceContext(ID3D11DeviceContext* context)
{
    if (!context)
    {
        ContextLog("HookDeviceContext received NULL");
        return;
    }

    bool expected = false;

    if (!g_immediateContextHooksInstalled.compare_exchange_strong(
        expected,
        true,
        std::memory_order_acq_rel))
    {
        static std::atomic<uint64_t>
            s_integrityProbeCount{ 0 };

        const uint64_t probe =
            s_integrityProbeCount.fetch_add(
                1,
                std::memory_order_relaxed) + 1;

        if (probe <= 10 ||
            (probe % 120) == 0)
        {
            LogImmediateContextVtableIntegrity(
                context
            );
        }

        return;
    }

    {
        void** earlyVtable =
            *reinterpret_cast<void***>(context);

        std::ostringstream log;
        log
            << "*** INSTALLING IMMEDIATE CONTEXT HOOKS"
            << " Context=" << context
            << " VTable=" << earlyVtable
            << " Frame="
            << g_frame.load(std::memory_order_relaxed)
            << " DrawIndexedBefore="
            << earlyVtable[12]
            << " DrawBefore="
            << earlyVtable[13];

        ContextLog(log.str());
    }

    ContextLog("*** LIGHT_DIAG_BUILD_ID=V31_EMISSIVE_SAFE_AO WORLD_MODE=NATIVE_LOWRES Extraction=KEX_ORIGINAL_REPLAY CopybackDepth=0 ViewmodelDepth=PRIVATE_D32 Detection=SHORT_RANGE_PROJECTION F9=VIEWMODEL_FRAME");
    ContextLog("[SSS] BUILD V45_EMISSIVE_SAFE_AO context hook installed");
    ContextLog("[ACTOR] BUILD=V32_GROWING_LIGHT_BUFFERS Source=ContextHook.cpp");
    ContextLog("[HYBRID] Depth-map path installed; posed actor submissions required before shadows render");
    SSSLoadConfig();
    ActorShadowLoadConfig();
    if (g_actorShadowConfig.enabled)
    {
        ActorMeshProfiles::Load(SSSGetIniPath());
        ContextLog("[ACTOR] Verified extra mesh profiles=" +
            std::to_string(ActorMeshProfiles::Count()));
        g_actorShadows.BeginPrecompile();
        ContextLog("[ACTOR] Shader compilation started on background thread");
    }
    ContextLog("*** DLSS TEMPORAL FIX V26: CameraMatrices=UNJITTERED MotionVectors=UNJITTERED Jitter=VIEWPORT_RENDER_PIXEL_SPACE NGXJitter=SEPARATE");
    // Also hook ID3D11Device::CreateDeferredContext (device slot 27)
    // so any deferred contexts created after this point are discovered.
    InstallCreateDeferredContextHook(context);

    // Probe ID3D11DeviceContext1/2/3/4 before altering the base-context
    // draw slots. If any interface exposes a distinct vtable, install
    // dedicated draw hooks on that vtable too.
    ProbeImmediateContextInterfaces(context);

    void** vtable =
        *reinterpret_cast<void***>(context);

    PatchContextEntry(
        vtable,
        33,
        reinterpret_cast<void*>(&HookOMSetRenderTargets),
        reinterpret_cast<void**>(&g_originalOMSetRenderTargets),
        "ID3D11DeviceContext::OMSetRenderTargets"
    );

    PatchContextEntry(
        vtable,
        34,
        reinterpret_cast<void*>(&HookOMSetRenderTargetsAndUAVs),
        reinterpret_cast<void**>(&g_originalOMSetRenderTargetsAndUAVs),
        "ID3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews"
    );

    PatchContextEntry(
        vtable,
        8,
        reinterpret_cast<void*>(&HookPSSetShaderResources),
        reinterpret_cast<void**>(&g_originalPSSetShaderResources),
        "ID3D11DeviceContext::PSSetShaderResources"
    );

    PatchContextEntry(
        vtable,
        68,
        reinterpret_cast<void*>(&HookCSSetUnorderedAccessViews),
        reinterpret_cast<void**>(&g_originalCSSetUnorderedAccessViews),
        "ID3D11DeviceContext::CSSetUnorderedAccessViews"
    );
    PatchContextEntry(
        vtable,
        12,
        reinterpret_cast<void*>(
            &HookDrawIndexed
            ),
        reinterpret_cast<void**>(
            &g_originalDrawIndexed
            ),
        "ID3D11DeviceContext::DrawIndexed"
    );

    PatchContextEntry(
        vtable,
        13,
        reinterpret_cast<void*>(
            &HookDraw
            ),
        reinterpret_cast<void**>(
            &g_originalDraw
            ),
        "ID3D11DeviceContext::Draw"
    );

    PatchContextEntry(
        vtable,
        20,
        reinterpret_cast<void*>(
            &HookDrawIndexedInstanced
            ),
        reinterpret_cast<void**>(
            &g_originalDrawIndexedInstanced
            ),
        "ID3D11DeviceContext::DrawIndexedInstanced"
    );

    PatchContextEntry(
        vtable,
        21,
        reinterpret_cast<void*>(
            &HookDrawInstanced
            ),
        reinterpret_cast<void**>(
            &g_originalDrawInstanced
            ),
        "ID3D11DeviceContext::DrawInstanced"
    );
    // Dynamic constant-buffer write tracing.
    PatchContextEntry(vtable, 14,
        reinterpret_cast<void*>(&HookMap),
        reinterpret_cast<void**>(&g_originalMap),
        "ID3D11DeviceContext::Map");

    PatchContextEntry(vtable, 15,
        reinterpret_cast<void*>(&HookUnmap),
        reinterpret_cast<void**>(&g_originalUnmap),
        "ID3D11DeviceContext::Unmap");

    // Constant-buffer discovery.
    PatchContextEntry(vtable, 7,
        reinterpret_cast<void*>(&HookVSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalVSSetConstantBuffers),
        "ID3D11DeviceContext::VSSetConstantBuffers");

    PatchContextEntry(vtable, 16,
        reinterpret_cast<void*>(&HookPSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalPSSetConstantBuffers),
        "ID3D11DeviceContext::PSSetConstantBuffers");

    PatchContextEntry(vtable, 22,
        reinterpret_cast<void*>(&HookGSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalGSSetConstantBuffers),
        "ID3D11DeviceContext::GSSetConstantBuffers");

    PatchContextEntry(vtable, 62,
        reinterpret_cast<void*>(&HookHSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalHSSetConstantBuffers),
        "ID3D11DeviceContext::HSSetConstantBuffers");

    PatchContextEntry(vtable, 66,
        reinterpret_cast<void*>(&HookDSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalDSSetConstantBuffers),
        "ID3D11DeviceContext::DSSetConstantBuffers");

    PatchContextEntry(vtable, 71,
        reinterpret_cast<void*>(&HookCSSetConstantBuffers),
        reinterpret_cast<void**>(&g_originalCSSetConstantBuffers),
        "ID3D11DeviceContext::CSSetConstantBuffers");

    // Exhaustive candidate read/write tracing.
    PatchContextEntry(vtable, 25,
        reinterpret_cast<void*>(&HookVSSetShaderResources),
        reinterpret_cast<void**>(&g_originalVSSetShaderResources),
        "ID3D11DeviceContext::VSSetShaderResources");

    PatchContextEntry(vtable, 31,
        reinterpret_cast<void*>(&HookGSSetShaderResources),
        reinterpret_cast<void**>(&g_originalGSSetShaderResources),
        "ID3D11DeviceContext::GSSetShaderResources");

    PatchContextEntry(vtable, 38,
        reinterpret_cast<void*>(&HookDrawAuto),
        reinterpret_cast<void**>(&g_originalDrawAuto),
        "ID3D11DeviceContext::DrawAuto");

    PatchContextEntry(vtable, 39,
        reinterpret_cast<void*>(&HookDrawIndexedInstancedIndirect),
        reinterpret_cast<void**>(&g_originalDrawIndexedInstancedIndirect),
        "ID3D11DeviceContext::DrawIndexedInstancedIndirect");

    PatchContextEntry(vtable, 40,
        reinterpret_cast<void*>(&HookDrawInstancedIndirect),
        reinterpret_cast<void**>(&g_originalDrawInstancedIndirect),
        "ID3D11DeviceContext::DrawInstancedIndirect");

    PatchContextEntry(vtable, 41,
        reinterpret_cast<void*>(&HookDispatch),
        reinterpret_cast<void**>(&g_originalDispatch),
        "ID3D11DeviceContext::Dispatch");

    PatchContextEntry(vtable, 42,
        reinterpret_cast<void*>(&HookDispatchIndirect),
        reinterpret_cast<void**>(&g_originalDispatchIndirect),
        "ID3D11DeviceContext::DispatchIndirect");

    PatchContextEntry(vtable, 44,
        reinterpret_cast<void*>(&HookRSSetViewports),
        reinterpret_cast<void**>(&g_originalRSSetViewports),
        "ID3D11DeviceContext::RSSetViewports");

    PatchContextEntry(vtable, 46,
        reinterpret_cast<void*>(&HookCopySubresourceRegion),
        reinterpret_cast<void**>(&g_originalCopySubresourceRegion),
        "ID3D11DeviceContext::CopySubresourceRegion");

    PatchContextEntry(vtable, 47,
        reinterpret_cast<void*>(&HookCopyResource),
        reinterpret_cast<void**>(&g_originalCopyResource),
        "ID3D11DeviceContext::CopyResource");

    PatchContextEntry(vtable, 48,
        reinterpret_cast<void*>(&HookUpdateSubresource),
        reinterpret_cast<void**>(&g_originalUpdateSubresource),
        "ID3D11DeviceContext::UpdateSubresource");

    PatchContextEntry(vtable, 50,
        reinterpret_cast<void*>(&HookClearRenderTargetView),
        reinterpret_cast<void**>(&g_originalClearRenderTargetView),
        "ID3D11DeviceContext::ClearRenderTargetView");

    PatchContextEntry(vtable, 53,
        reinterpret_cast<void*>(&HookClearDepthStencilView),
        reinterpret_cast<void**>(&g_originalClearDepthStencilView),
        "ID3D11DeviceContext::ClearDepthStencilView");

    PatchContextEntry(vtable, 51,
        reinterpret_cast<void*>(&HookClearUnorderedAccessViewUint),
        reinterpret_cast<void**>(&g_originalClearUnorderedAccessViewUint),
        "ID3D11DeviceContext::ClearUnorderedAccessViewUint");

    PatchContextEntry(vtable, 52,
        reinterpret_cast<void*>(&HookClearUnorderedAccessViewFloat),
        reinterpret_cast<void**>(&g_originalClearUnorderedAccessViewFloat),
        "ID3D11DeviceContext::ClearUnorderedAccessViewFloat");

    PatchContextEntry(vtable, 57,
        reinterpret_cast<void*>(&HookResolveSubresource),
        reinterpret_cast<void**>(&g_originalResolveSubresource),
        "ID3D11DeviceContext::ResolveSubresource");

    PatchContextEntry(vtable, 58,
        reinterpret_cast<void*>(&HookExecuteCommandList),
        reinterpret_cast<void**>(&g_originalExecuteCommandList),
        "ID3D11DeviceContext::ExecuteCommandList");

    PatchContextEntry(vtable, 59,
        reinterpret_cast<void*>(&HookHSSetShaderResources),
        reinterpret_cast<void**>(&g_originalHSSetShaderResources),
        "ID3D11DeviceContext::HSSetShaderResources");

    PatchContextEntry(vtable, 63,
        reinterpret_cast<void*>(&HookDSSetShaderResources),
        reinterpret_cast<void**>(&g_originalDSSetShaderResources),
        "ID3D11DeviceContext::DSSetShaderResources");

    PatchContextEntry(vtable, 67,
        reinterpret_cast<void*>(&HookCSSetShaderResources),
        reinterpret_cast<void**>(&g_originalCSSetShaderResources),
        "ID3D11DeviceContext::CSSetShaderResources");


    LogImmediateContextVtableIntegrity(
        context
    );
}

void HookDeviceContextEarlyFromDevice(
    ID3D11Device* device)
{
    if (!device)
    {
        ContextLog(
            "*** EARLY CONTEXT HOOK: device is NULL"
        );
        return;
    }

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);

    if (!context)
    {
        ContextLog(
            "*** EARLY CONTEXT HOOK: GetImmediateContext returned NULL"
        );
        return;
    }

    {
        void** vtable =
            *reinterpret_cast<void***>(context);

        std::ostringstream log;
        log
            << "*** EARLY CONTEXT HOOK REQUEST"
            << " Device=" << device
            << " Context=" << context
            << " VTable=" << vtable
            << " DrawIndexed[12]=" << vtable[12]
            << " Draw[13]=" << vtable[13]
            << " Frame="
            << g_frame.load(std::memory_order_relaxed);

        ContextLog(log.str());
    }

    HookDeviceContext(context);

    context->Release();
}
