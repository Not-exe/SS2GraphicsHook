// ContextHook/CameraMotion.inl
// Full-resolution camera motion vectors for the upscaler, and the getters
// the upscaler bridge (SS2NGXDLSSBridge.cpp) reads the world through.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// Full-resolution camera motion-vector generation
// ---------------------------------------------------------
static ID3D11ShaderResourceView* g_worldDepthSRV = nullptr;
static ID3D11ComputeShader* g_cameraMotionCS = nullptr;
static ID3D11Buffer* g_cameraMotionCB = nullptr;
static ID3D11Texture2D* g_cameraMotionTexture = nullptr;
static ID3D11UnorderedAccessView* g_cameraMotionUAV = nullptr;
// For rasterizing actor motion over the camera vectors.
static ID3D11RenderTargetView* g_cameraMotionRTV = nullptr;
static ID3D11ShaderResourceView* g_cameraMotionSRV = nullptr;
static ID3D11Texture2D* g_cameraMotionStaging = nullptr;
static ID3D11Texture2D* g_depthSRVSourceTexture = nullptr;
static uint64_t g_cameraMotionLastGeneratedFrame = UINT64_MAX;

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

static void ReleaseCameraMotionResources(bool includeDeviceObjects)
{
    ReleaseCameraMotionDepthSRV();
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    drop(g_cameraMotionStaging);
    drop(g_cameraMotionSRV);
    drop(g_cameraMotionUAV);
    drop(g_cameraMotionRTV);
    drop(g_cameraMotionTexture);
    if (includeDeviceObjects)
    {
        drop(g_cameraMotionCS);
        drop(g_cameraMotionCB);
    }
    g_cameraMotionLastGeneratedFrame = UINT64_MAX;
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
    if (g_cameraMotionRTV) { g_cameraMotionRTV->Release(); g_cameraMotionRTV = nullptr; }
    if (g_cameraMotionTexture) { g_cameraMotionTexture->Release(); g_cameraMotionTexture = nullptr; }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32G32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS |
        D3D11_BIND_RENDER_TARGET;

    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &g_cameraMotionTexture);
    if (FAILED(hr) || !g_cameraMotionTexture)
        return false;

    // Optional: without it only the actor motion overlay is unavailable.
    if (FAILED(device->CreateRenderTargetView(g_cameraMotionTexture, nullptr,
            &g_cameraMotionRTV)))
        g_cameraMotionRTV = nullptr;

    hr = device->CreateUnorderedAccessView(g_cameraMotionTexture, nullptr, &g_cameraMotionUAV);
    if (FAILED(hr) || !g_cameraMotionUAV)
        return false;

    hr = device->CreateShaderResourceView(g_cameraMotionTexture, nullptr, &g_cameraMotionSRV);
    if (FAILED(hr) || !g_cameraMotionSRV)
        return false;

    // No CPU readback copy: the motion readback validation is disabled in
    // this build, and the copy only held ~30 MB of memory.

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

    if (g_cameraMotionLastGeneratedFrame == currentFrame)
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

        g_cameraMotionLastGeneratedFrame =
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

    g_cameraMotionLastGeneratedFrame =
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
    return g_dlssWorldColorTexture;
}


ID3D11Texture2D* GetDLSSWorldDepthTexture()
{
    return g_dlssWorldDepthTexture;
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
