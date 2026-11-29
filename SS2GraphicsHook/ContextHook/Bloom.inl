// ContextHook/Bloom.inl
// Keeps KEX's bloom in step with the upscaled world: replays its extraction
// when the engine skips it and builds a fallback when that fails.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Bloom repair: the extraction and composite draws KEX's bloom uses.
static uint64_t g_v13LastExtractFrame=UINT64_MAX;
static uint64_t g_v13LastCompositeFrame=UINT64_MAX;
static uint64_t g_v13ExtractCount=0;
static uint64_t g_v13CompositeCount=0;
static uint64_t g_v13SubstitutionCount=0;
static uint64_t g_v13Failures=0;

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

// The swap chain's back buffer identity, recorded at every Present WITHOUT
// holding a COM reference: holding an owning ref to a swap chain buffer blocks
// DXGI ResizeBuffers and swap-chain teardown when the game changes resolution
// or VSync in-game.
static uintptr_t g_swapchainBufferIdentity = 0;
void RegisterSwapchainBuffer(ID3D11Texture2D* tex)
{
    if (!tex)
    {
        g_swapchainBufferIdentity = 0;
        return;
    }
    ID3D11Resource* resource = nullptr;
    if (SUCCEEDED(tex->QueryInterface(__uuidof(ID3D11Resource),
            reinterpret_cast<void**>(&resource))) && resource)
    {
        g_swapchainBufferIdentity = reinterpret_cast<uintptr_t>(resource);
        resource->Release();
    }
}
static bool IsSwapchainBuffer(ID3D11Resource* resource)
{
    if (!resource || !g_swapchainBufferIdentity) return false;
    ID3D11Resource* normalized = nullptr;
    resource->QueryInterface(__uuidof(ID3D11Resource),
        reinterpret_cast<void**>(&normalized));
    const bool same = normalized &&
        reinterpret_cast<uintptr_t>(normalized) == g_swapchainBufferIdentity;
    if (normalized) normalized->Release();
    return same;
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
    const bool exactBackbuffer=rtRes&&IsSwapchainBuffer(rtRes);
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
    }
    if(matched&&(((slot==0?g_v13ExtractCount:g_v13CompositeCount)<=4)||
                 frame%120==0))
    {
        ContextLog("*** V13_BLOOM_MATCH Frame="+std::to_string(frame)+
          " Pass="+(slot==0?std::string("EXTRACT"):std::string("FINAL_COMPOSITE"))+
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
        const bool logSync=unsyncedComposite||frame%120==0;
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
    }

    ID3D11ShaderResourceView* generatedBloom=nullptr;
    const bool fallbackSubstitution=composite&&unsyncedComposite&&
        V15GenerateFallbackBloom(ctx,srvs[0],&generatedBloom);
    if(composite&&unsyncedComposite&&!fallbackSubstitution)
        ContextLog("*** BLOOM_UNSYNCED_FALLBACK_FAILED Frame="+
          std::to_string(frame)+
          " WorldTex="+std::to_string((uintptr_t)inputs[0])+
          " BloomTex="+std::to_string((uintptr_t)inputs[1]));

    const bool syncSubstitution=composite&&unsyncedComposite&&
        !fallbackSubstitution;
    if(matched&&(fallbackSubstitution||syncSubstitution))
    {
        // Both synchronization repair paths replace the final bloom input:
        // the generated bloom when it could be built, black otherwise.
        slot=1;
        ID3D11ShaderResourceView* generatedReplacement=generatedBloom;
        ID3D11ShaderResourceView** replacement=fallbackSubstitution?
           &generatedReplacement:&g_v13BlackBloomSRV;
        const UINT width=DLSSBloomWidth();
        const UINT height=DLSSBloomHeight();
        const DXGI_FORMAT format=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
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
                if(g_v13SubstitutionCount<=4||frame%120==0)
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
 if(SUCCEEDED(hr))hr=dev->CreateDeferredContext(0,&g_v14Deferred);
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
}

static void V17CaptureKexExtractionState(ID3D11DeviceContext* ctx,
    ID3D11RenderTargetView* extractionRTV)
{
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
}

static bool V17ReplayKexExtraction(ID3D11DeviceContext* ctx)
{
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
        ContextLogEvery("*** V17_KEX_EXTRACTION_REPLAYED Frame="+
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
}

static void V17HandleBloomInputDraw(ID3D11DeviceContext* ctx,
    ID3D11Texture2D* input)
{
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

static void ReleaseBloomResources(bool includeDeviceObjects)
{
    auto drop = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    // Always release captured KEX bloom state (RTV/texture/shaders/views) and
    // resolution-dependent intermediate bloom targets.
    drop(g_v17Kex.layout);
    for (auto*& vb : g_v17Kex.vertexBuffers) drop(vb);
    drop(g_v17Kex.indexBuffer);
    drop(g_v17Kex.vs); drop(g_v17Kex.ps); drop(g_v17Kex.gs);
    drop(g_v17Kex.hs); drop(g_v17Kex.ds);
    for (auto*& cb : g_v17Kex.vsCBs) drop(cb);
    for (auto*& cb : g_v17Kex.psCBs) drop(cb);
    for (auto*& srv : g_v17Kex.psSRVs) drop(srv);
    for (auto*& smp : g_v17Kex.psSamplers) drop(smp);
    drop(g_v17Kex.raster); drop(g_v17Kex.blend); drop(g_v17Kex.depth);
    drop(g_v17Kex.extractionRTV); drop(g_v17Kex.extractionTexture);
    drop(g_v17Kex.blurPS);
    g_v17Kex = V17KexExtractionState{};
    g_v17ExtractionCaptureAttempted = false;
    drop(g_v17CurrentWorldSRV);
    g_v17CurrentWorldSRVFrame = UINT64_MAX;
    g_v17ReplayAttemptFrame = UINT64_MAX;

    drop(g_v13BlackBloomSRV);
    drop(g_v14FullRTV); drop(g_v14FullSRV); drop(g_v14FullTex);
    drop(g_v15BloomARTV); drop(g_v15BloomASRV); drop(g_v15BloomA);
    drop(g_v15BloomBRTV); drop(g_v15BloomBSRV); drop(g_v15BloomB);
    if (includeDeviceObjects)
    {
        drop(g_v14VS); drop(g_v14PS); drop(g_v14Sampler); drop(g_v14Raster);
        drop(g_v14Depth); drop(g_v14Blend); drop(g_v14Deferred);
        drop(g_v15ExtractPS); drop(g_v15BlurHPS); drop(g_v15BlurVPS);
    }
    else
    {
        // Releasing shaders/states too ensures V14Ready/V15Ready recreate cleanly
        // without partially-initialized state when resolution changes.
        drop(g_v14VS); drop(g_v14PS); drop(g_v14Sampler); drop(g_v14Raster);
        drop(g_v14Depth); drop(g_v14Blend); drop(g_v14Deferred);
        drop(g_v15ExtractPS); drop(g_v15BlurHPS); drop(g_v15BlurVPS);
    }
    g_v14InitAttempted = false;
    g_v15InitAttempted = false;
    g_bloomSync = BloomSyncFrameState{};
    g_v13LastExtractFrame = UINT64_MAX;
    g_v13LastCompositeFrame = UINT64_MAX;
    g_lastDLSSCopybackFrame = UINT64_MAX;
    g_lastBloomExtractionFrame = UINT64_MAX;
    g_lastV14StartFrame = UINT64_MAX;
    g_lastV14CompletedFrame = UINT64_MAX;
    g_lastBloomCompositeFrame = UINT64_MAX;
}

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
 }
 if(g_v14SuccessCount<=5||frame%120==0)
   ContextLog("*** V14_BLOOM_REPROJECTED Frame="+std::to_string(frame)+
       " OriginalBrightPass=2560x1440 CorrectedTarget=1280x720 Success="+
       std::to_string(success?1:0)+" Total="+std::to_string(g_v14SuccessCount)+
       " Failures="+std::to_string(g_v14ErrorCount)+" StateRestore=1");
 if(s.original)s.original->Release();if(s.dsv)s.dsv->Release();
 s.original=nullptr;s.dsv=nullptr;s.active=false;
 return success;
}
