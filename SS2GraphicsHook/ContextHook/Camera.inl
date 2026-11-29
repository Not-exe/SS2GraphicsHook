// ContextHook/Camera.inl
// Camera matrices and projection jitter: captured from KEX's constant
// buffers each frame, with the previous frame kept for motion vectors.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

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

// KEX's main world camera: a D3D perspective projection with the engine's
// fixed near/far planes (terms 10 and 14). The X/Y scales depend on the
// display's aspect ratio and the field-of-view setting, so they are only
// checked for being a sane perspective; matching them exactly to one 16:9
// monitor left 16:10 and ultrawide screens without a camera and with a
// black 3D view.
static bool IsKexWorldProjection(const float* v)
{
    for (int i : {0, 5, 10, 11, 14, 15})
        if (!std::isfinite(v[i])) return false;
    return v[0] > 0.05f && v[0] < 20.0f &&
        v[5] > 0.05f && v[5] < 20.0f &&
        std::fabs(v[10] - (-1.00035954f)) < 0.001f &&
        std::fabs(v[11] - (-1.0f)) < 0.001f &&
        std::fabs(v[14] - (-0.18406615f)) < 0.002f &&
        std::fabs(v[15]) < 0.001f;
}

// Last frame the world camera was found. The world is only moved to the
// render-size targets while it is current: without a camera the hook cannot
// tell when the world pass ends, nothing would hand the world back to the
// game, and the 3D view would be black.
static uint64_t g_lastWorldProjectionFrame = UINT64_MAX;
static bool WorldCameraRecent(uint64_t frame)
{
    return g_lastWorldProjectionFrame != UINT64_MAX &&
        frame >= g_lastWorldProjectionFrame &&
        frame - g_lastWorldProjectionFrame <= 2;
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
        IsKexWorldProjection(values);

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
        IsKexWorldProjection(values);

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

static bool CaptureWorldCameraFromConstants(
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

    // KEX main-world perspective signature discovered from the
    // projection/draw correlation work: the 7th CB0 write of the frame.
    const bool worldShape = IsKexWorldProjection(values);
    const bool isMainWorldProjection = writeInFrame == 6 && worldShape;

    if (!isMainWorldProjection)
    {
        // Diagnostics for a PC or setting where the camera is not found: the
        // world then renders at the game's own resolution without the hook.
        static UINT s_shapeElsewhere = 0, s_write6Other = 0;
        if (worldShape && s_shapeElsewhere < 6)
        {
            ++s_shapeElsewhere;
            ContextLog("[CAMERA] World-like projection at CB0 write " +
                std::to_string(writeInFrame) + " (expected 6) Frame=" +
                std::to_string(frame));
        }
        else if (!worldShape && writeInFrame == 6 && s_write6Other < 6 &&
            values[0] != 0.0f)
        {
            ++s_write6Other;
            std::ostringstream ss;
            ss << "[CAMERA] CB0 write 6 is not the world camera Frame=" << frame
               << " P0=" << values[0] << " P5=" << values[5]
               << " P10=" << values[10] << " P11=" << values[11]
               << " P14=" << values[14] << " P15=" << values[15];
            ContextLog(ss.str());
        }
        return false;
    }

    if (g_lastWorldProjectionFrame == UINT64_MAX)
    {
        std::ostringstream ss;
        ss << "[CAMERA] World camera found Frame=" << frame
           << " XScale=" << values[0] << " YScale=" << values[5]
           << " Aspect=" << (values[5] / values[0]);
        ContextLog(ss.str());
    }
    g_lastWorldProjectionFrame = frame;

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

    // Once the table is full nothing new can register; skip the describe.
    if (g_constantBufferCount >= kMaxTrackedConstantBuffers)
        return -1;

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

        (void)id;
    }
}
