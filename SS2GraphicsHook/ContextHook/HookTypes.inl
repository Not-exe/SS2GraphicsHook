// ContextHook/HookTypes.inl
// Function types and original pointers for every hooked ID3D11DeviceContext
// method (immediate, deferred and alternate-interface vtables).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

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

using PSSetSamplers_t =
void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumSamplers,
    ID3D11SamplerState* const* ppSamplers
    );

static PSSetSamplers_t
g_originalPSSetSamplers = nullptr;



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


static std::atomic<bool> g_immediateContextHooksInstalled{ false };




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
