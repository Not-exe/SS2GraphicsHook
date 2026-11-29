// ContextHook/WorldResources.inl
// KEX's camera constant buffers and its output-resolution world color and
// depth textures, as identified while the game draws.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// Constant-buffer / camera-matrix discovery
// ---------------------------------------------------------

static constexpr size_t kMaxTrackedConstantBuffers = 48;
static constexpr UINT kMinInterestingCBSize = 64;
static constexpr UINT kMaxInterestingCBSize = 4096;

struct ConstantBufferInfo
{
    ID3D11Buffer* buffer = nullptr;
    D3D11_BUFFER_DESC desc{};
    int id = -1;
    // CPU copy of projection data, before temporal jitter is applied.
    bool projectionDataValid = false;
    float projectionData[16]{};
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


static ID3D11Texture2D* g_worldDepthTexture = nullptr;
static ID3D11Texture2D* g_worldDepthStaging = nullptr;

// Borrowed by the Streamline bridge through the accessors at the end
// of this file. These globals own one reference each.
static ID3D11Texture2D* g_worldSceneColorTexture = nullptr;
static ID3D11ShaderResourceView* g_worldSceneColorSRV = nullptr;
static ID3D11Texture2D* g_sceneColorSRVSourceTexture = nullptr;
