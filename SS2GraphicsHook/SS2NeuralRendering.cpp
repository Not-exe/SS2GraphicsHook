// Experimental DLSS 5 bridge. Runtime ABI and import helper adapted from
// dlssnr-studio (BSD-2-Clause); see DLSSNR_REFERENCE_LICENSE.txt.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "SS2NeuralRendering.h"
#include "HookLogConfig.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <filesystem>
#include <string>
#include <cstring>
#include <cwchar>
#include <cmath>
#include <algorithm>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")
using Microsoft::WRL::ComPtr;
namespace {
using PFN_Init_Ext = NVSDK_NGX_Result(__cdecl*)(unsigned long long, const wchar_t*,
                                                ID3D12Device*, NVSDK_NGX_Version,
                                                const NVSDK_NGX_Parameter*);
using PFN_Shutdown1 = NVSDK_NGX_Result(__cdecl*)(ID3D12Device*);
using PFN_AllocateParameters = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter**);
using PFN_DestroyParameters = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter*);
using PFN_CreateFeature = NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*,
                                                     NVSDK_NGX_Feature,
                                                     NVSDK_NGX_Parameter*,
                                                     NVSDK_NGX_Handle**);
using PFN_ReleaseFeature = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Handle*);
using PFN_EvaluateFeature = NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*,
                                                       const NVSDK_NGX_Handle*,
                                                       const NVSDK_NGX_Parameter*,
                                                       void*);
using PFN_GetScratchBufferSize = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Feature,
                                                            const NVSDK_NGX_Parameter*,
                                                            size_t*);

using PFN_GetSnippetVersion = unsigned(__cdecl*)();

// The application-facing NVSDK_NGX_D3D12_Init -- note the argument order
// differs from the snippet-facing one: the FeatureCommonInfo sits *before* the
// version. Its PathListInfo is the documented way to tell the core where to
// look for feature DLLs beyond the application folder, which is the whole
// reason an out-of-tree snippet can be found at all.
using PFN_CoreInit = NVSDK_NGX_Result(__cdecl*)(unsigned long long, const wchar_t*,
                                                ID3D12Device*,
                                                const NVSDK_NGX_FeatureCommonInfo*,
                                                NVSDK_NGX_Version);

// The snippet DLL exports the whole NGX surface itself -- Init_Ext,
// CreateFeature, EvaluateFeature, the lot -- but NOT AllocateParameters. So the
// core is used purely as a parameter allocator and every feature call goes
// straight to the snippet. This is what lets an unreleased feature run on a
// driver core that has never heard of it: we never ask the core to resolve a
// feature id it has no mapping for.
struct NgxApi {
    HMODULE core = nullptr;
    HMODULE snippet = nullptr;

    // The core is only good for initialising the NGX runtime and allocating a
    // parameter block -- this driver's core is older than the NR feature and
    // answers OutOfDate if asked to dispatch it. Feature calls therefore go
    // straight to the snippet, which exports the full API itself.
    PFN_CoreInit core_init = nullptr;
    PFN_AllocateParameters allocate_parameters = nullptr;
    PFN_DestroyParameters destroy_parameters = nullptr;

    PFN_Init_Ext init = nullptr;
    PFN_CreateFeature create_feature = nullptr;
    PFN_ReleaseFeature release_feature = nullptr;
    PFN_EvaluateFeature evaluate_feature = nullptr;
    PFN_GetScratchBufferSize get_scratch_size = nullptr;
    PFN_Shutdown1 shutdown = nullptr;

    bool Complete() const {
        return init && allocate_parameters && create_feature && evaluate_feature;
    }
};

using PFN_GetModuleFileNameW = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);

PFN_GetModuleFileNameW g_real_get_module_file_name = nullptr;
HMODULE g_host_module = nullptr;
std::wstring g_spoofed_host_path;

DWORD WINAPI HookedGetModuleFileNameW(HMODULE module, LPWSTR buffer, DWORD size) {
    if (module == g_host_module && !g_spoofed_host_path.empty() && buffer && size) {
        const DWORD len = DWORD(g_spoofed_host_path.size());
        const DWORD copied = len < size - 1 ? len : size - 1;
        std::wmemcpy(buffer, g_spoofed_host_path.c_str(), copied);
        buffer[copied] = L'\0';
        SetLastError(copied < len ? ERROR_INSUFFICIENT_BUFFER : ERROR_SUCCESS);
        return copied;
    }
    return g_real_get_module_file_name
               ? g_real_get_module_file_name(module, buffer, size)
               : 0;
}

// Redirects one imported function in an already-loaded module. Matches on the
// function name across every import descriptor, so it does not matter whether
// the import resolves through kernel32 or an api-ms-win-* stub.
bool PatchImport(HMODULE module, const char* function, void* replacement,
                 void** original) {
    auto* base = reinterpret_cast<uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;

    bool patched = false;
    for (auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
         desc->Name; ++desc) {
        const DWORD names_rva =
            desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
        if (!names_rva || !desc->FirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + names_rva);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* imp = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(imp->Name, function) != 0) continue;

            DWORD old_protect = 0;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE,
                                &old_protect)) {
                return patched;
            }
            void* prev = InterlockedExchangePointer(
                reinterpret_cast<PVOID*>(&iat->u1.Function), replacement);
            if (original && !*original) *original = prev;
            DWORD unused = 0;
            VirtualProtect(&iat->u1.Function, sizeof(void*), old_protect, &unused);
            patched = true;
        }
    }
    return patched;
}

D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES p{};
    p.Type = type;
    p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    p.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    p.CreationNodeMask = 1;
    p.VisibleNodeMask = 1;
    return p;
}

D3D12_RESOURCE_DESC Tex2D(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                          D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Alignment = 0;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    return d;
}

D3D12_RESOURCE_DESC Buffer(uint64_t bytes) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    return d;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* res,
             D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &b);
}

std::wstring FindNgxCore() {
    wchar_t win[MAX_PATH]{};
    if (!GetWindowsDirectoryW(win, MAX_PATH)) return {};
    const std::filesystem::path repo =
        std::filesystem::path(win) / L"System32" / L"DriverStore" / L"FileRepository";
    std::error_code ec;
    if (!std::filesystem::exists(repo, ec)) return {};

    std::filesystem::path best;
    std::filesystem::file_time_type best_time{};
    for (auto it = std::filesystem::directory_iterator(
             repo, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const auto candidate = it->path() / L"nvngx.dll";
        if (!std::filesystem::exists(candidate, ec)) continue;
        const auto t = std::filesystem::last_write_time(candidate, ec);
        if (ec) continue;
        if (best.empty() || t > best_time) {
            best = candidate;
            best_time = t;
        }
    }
    return best.empty() ? std::wstring{} : best.wstring();
}


void Log(const std::string& s) { SS2HookLog("[DLSSNR] " + s); }
bool Check(HRESULT hr, const char* where) {
    if (SUCCEEDED(hr)) return true;
    char msg[180]; sprintf_s(msg, "%s failed HRESULT=0x%08X", where, unsigned(hr)); Log(msg); return false;
}
bool Ngx(NVSDK_NGX_Result r, const char* where) {
    if (NVSDK_NGX_SUCCEED(r)) return true;
    char msg[180]; sprintf_s(msg, "%s failed NGX=0x%08X", where, unsigned(r)); Log(msg); return false;
}
std::wstring ModuleDir() {
    HMODULE m{}; wchar_t p[32768]{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ModuleDir), &m);
    GetModuleFileNameW(m,p,32768); return std::filesystem::path(p).parent_path().wstring();
}
struct SharedTexture {
    ComPtr<ID3D11Texture2D> t11;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D12Resource> t12;
};
struct State {
    static constexpr size_t kAllocatorCount = 3;
    NgxApi api;
    bool settingsRead=false, enabled=false, failed=false, ready=false;
    bool resetHistory=true;
    bool outputValid=false;
    float intensity=0.5f;
    UINT width=0,height=0;
    uint64_t lastFrame=UINT64_MAX, fenceValue=0;
    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11DeviceContext4> ctx4;
    ComPtr<ID3D12Device> dev12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocators[kAllocatorCount];
    uint64_t allocatorFences[kAllocatorCount]{};
    size_t allocatorIndex=0;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D11Fence> fence11;
    ComPtr<ID3D12Fence> fence12;
    ComPtr<ID3D11ComputeShader> prepare, finish;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants;
    SharedTexture color,depth,motion,output;
    // Presentation owns a separate texture; never overwrite temporal SR output.
    ComPtr<ID3D11Texture2D> presentation;
    ComPtr<ID3D11ShaderResourceView> presentationSRV;
    ComPtr<ID3D11UnorderedAccessView> presentationUAV;
    ComPtr<ID3D12Resource> scratch;
    NVSDK_NGX_Parameter* params=nullptr;
    NVSDK_NGX_Handle* feature=nullptr;
    HANDLE event=nullptr;
} s;
// Save the entire CS binding ranges used by this stage. The outer hook owns
// the graphics state; the bridge does not touch its graphics shader bindings.
struct ComputeState {
    ID3D11DeviceContext* c;
    ComPtr<ID3D11ComputeShader> shader;
    ID3D11ClassInstance* instances[256]{}; UINT count=256;
    ID3D11ShaderResourceView* srvs[3]{};
    ID3D11UnorderedAccessView* uavs[3]{};
    ID3D11Buffer* cb{}; ID3D11SamplerState* sampler{};
    ID3D11RenderTargetView* rtvs[8]{}; ID3D11DepthStencilView* dsv{};
    ComputeState(ID3D11DeviceContext* ctx):c(ctx) {
        c->CSGetShader(&shader,instances,&count); c->CSGetShaderResources(0,3,srvs);
        c->CSGetUnorderedAccessViews(0,3,uavs); c->CSGetConstantBuffers(0,1,&cb); c->CSGetSamplers(0,1,&sampler);
        c->OMGetRenderTargets(8,rtvs,&dsv); c->OMSetRenderTargets(0,nullptr,nullptr);
        Clear();
    }
    void Clear() {
        ID3D11ShaderResourceView* n[3]{}; ID3D11UnorderedAccessView* u[3]{};
        c->CSSetShaderResources(0,3,n); c->CSSetUnorderedAccessViews(0,3,u,nullptr);
    }
    ~ComputeState() {
        Clear(); c->CSSetShader(shader.Get(),instances,count); c->CSSetShaderResources(0,3,srvs);
        c->CSSetUnorderedAccessViews(0,3,uavs,nullptr); c->CSSetConstantBuffers(0,1,&cb); c->CSSetSamplers(0,1,&sampler);
        c->OMSetRenderTargets(8,rtvs,dsv); for(auto* p:rtvs) if(p) p->Release(); if(dsv) dsv->Release();
        for(auto* p:srvs) if(p) p->Release(); for(auto* p:uavs) if(p) p->Release();
        for(UINT i=0;i<count;++i) instances[i]->Release(); if(cb) cb->Release(); if(sampler) sampler->Release();
    }
};
bool WaitGPUValue(uint64_t target) {
    if(!s.fence12) return false;
    const uint64_t completed=s.fence12->GetCompletedValue();
    if(completed==UINT64_MAX) return Check(DXGI_ERROR_DEVICE_REMOVED,"NR device removed");
    if(completed >= target) return true;
    if(!s.event || !Check(s.fence12->SetEventOnCompletion(target,s.event),"NR fence event")) return false;
    // A timeout disables NR; resources remain resident to avoid freeing GPU work.
    if(WaitForSingleObject(s.event,30000)!=WAIT_OBJECT_0) { Log("GPU fence wait timed out; NR disabled for this session."); return false; }
    return s.fence12->GetCompletedValue()!=UINT64_MAX;
}
bool WaitGPU() { return WaitGPUValue(s.fenceValue); }
bool Submit(bool waitCpu) {
    if(!Check(s.list->Close(),"Close NR commands")) return false;
    ID3D12CommandList* lists[]={s.list.Get()}; s.queue->ExecuteCommandLists(1,lists);
    const uint64_t signaled=++s.fenceValue;
    if(!Check(s.queue->Signal(s.fence12.Get(),signaled),"NR queue signal")) return false;
    s.allocatorFences[s.allocatorIndex]=signaled;
    s.allocatorIndex=(s.allocatorIndex+1)%State::kAllocatorCount;
    return waitCpu ? WaitGPUValue(signaled) : true;
}
bool ResetList() {
    const size_t idx=s.allocatorIndex;
    if(s.allocatorFences[idx]!=0 && !WaitGPUValue(s.allocatorFences[idx])) return false;
    return Check(s.allocators[idx]->Reset(),"NR allocator reset") &&
        Check(s.list->Reset(s.allocators[idx].Get(),nullptr),"NR list reset");
}
bool MakeShared(SharedTexture& t, DXGI_FORMAT format) {
    // D3D11 rejects these D3D12 shared textures with E_INVALIDARG unless
    // ALLOW_RENDER_TARGET is present, even though the bridge writes via UAV.
    // Keep the RTV-capable description for every shared format, including depth.
    auto heap=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    auto desc=Tex2D(format,s.width,s.height,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    if(!Check(s.dev12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&desc,
        D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&t.t12)),"NR shared texture")) return false;
    HANDLE h{};
    if(!Check(s.dev12->CreateSharedHandle(t.t12.Get(),nullptr,GENERIC_ALL,nullptr,&h),"NR texture handle")) return false;
    ComPtr<ID3D11Device1> d1; HRESULT hr=s.dev11.As(&d1);
    if(SUCCEEDED(hr)) hr=d1->OpenSharedResource1(h,IID_PPV_ARGS(&t.t11)); CloseHandle(h);
    if(!Check(hr,"Open NR texture in D3D11") ||
        !Check(s.dev11->CreateShaderResourceView(t.t11.Get(),nullptr,&t.srv),"NR shared SRV") ||
        !Check(s.dev11->CreateUnorderedAccessView(t.t11.Get(),nullptr,&t.uav),"NR shared UAV")) {
        Log("Shared texture setup failed: format="+std::to_string(unsigned(format))+
            " size="+std::to_string(s.width)+"x"+std::to_string(s.height)+
            " flags="+std::to_string(unsigned(desc.Flags)));
        return false;
    }
    Log("Shared texture ready: format="+std::to_string(unsigned(format))+
        " size="+std::to_string(s.width)+"x"+std::to_string(s.height));
    return true;
}
bool EnsurePresentation(ID3D11Texture2D* source) {
    D3D11_TEXTURE2D_DESC desc{}; source->GetDesc(&desc);
    if(s.presentation) {
        D3D11_TEXTURE2D_DESC existing{}; s.presentation->GetDesc(&existing);
        if(existing.Width==desc.Width && existing.Height==desc.Height && existing.Format==desc.Format) return true;
        s.presentationUAV.Reset(); s.presentationSRV.Reset(); s.presentation.Reset();
    }
    desc.MipLevels=1; desc.ArraySize=1; desc.SampleDesc.Count=1; desc.SampleDesc.Quality=0;
    desc.Usage=D3D11_USAGE_DEFAULT; desc.CPUAccessFlags=0; desc.MiscFlags=0;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    return Check(s.dev11->CreateTexture2D(&desc,nullptr,&s.presentation),"NR presentation texture") &&
        Check(s.dev11->CreateShaderResourceView(s.presentation.Get(),nullptr,&s.presentationSRV),"NR presentation SRV") &&
        Check(s.dev11->CreateUnorderedAccessView(s.presentation.Get(),nullptr,&s.presentationUAV),"NR presentation UAV");
}
bool Shaders() {
    const char* code=R"(
Texture2D<float4> Color : register(t0);
Texture2D<float4> Depth : register(t1);
Texture2D<float2> Motion : register(t2);
RWTexture2D<float4> OutColor : register(u0);
RWTexture2D<float> OutDepth : register(u1);
RWTexture2D<float4> OutMotion : register(u2);
SamplerState LinearClamp : register(s0);
cbuffer Sizes : register(b0) { float2 OutputSize; float2 Padding; }
[numthreads(8,8,1)] void Prepare(uint3 p:SV_DispatchThreadID) {
    if(any(p.xy>=uint2(OutputSize))) return;
    float2 uv=(float2(p.xy)+0.5)/OutputSize;
    uint mw,mh; Motion.GetDimensions(mw,mh);
    uint dw,dh; Depth.GetDimensions(dw,dh);
    uint2 mp=min(uint2(uv*float2(mw,mh)),uint2(mw-1,mh-1));
    uint2 dp=min(uint2(uv*float2(dw,dh)),uint2(dw-1,dh-1));
    OutColor[p.xy]=Color.Load(int3(p.xy,0));
    OutDepth[p.xy]=Depth.Load(int3(dp,0)).r;
    OutMotion[p.xy]=float4(Motion.Load(int3(mp,0))*OutputSize/float2(mw,mh),0,0);
}
[numthreads(8,8,1)] void Finish(uint3 p:SV_DispatchThreadID) {
    if(any(p.xy>=uint2(OutputSize))) return;
    // Keep the original renderer's alpha for KEX post-processing.
    OutColor[p.xy]=float4(Color.Load(int3(p.xy,0)).rgb,Depth.Load(int3(p.xy,0)).a);
}
)";
    auto compile=[&](const char* entry,ComPtr<ID3D11ComputeShader>& shader) {
        ComPtr<ID3DBlob> blob, errors;
        HRESULT hr=D3DCompile(code,strlen(code),"SS2DLSSNR",nullptr,nullptr,entry,"cs_5_0",D3DCOMPILE_ENABLE_STRICTNESS,0,&blob,&errors);
        if(FAILED(hr)) { if(errors) Log(static_cast<const char*>(errors->GetBufferPointer())); return Check(hr,entry); }
        return Check(s.dev11->CreateComputeShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,&shader),entry);
    };
    if(!compile("Prepare",s.prepare) || !compile("Finish",s.finish)) return false;
    D3D11_BUFFER_DESC cb{}; cb.ByteWidth=16; cb.Usage=D3D11_USAGE_DEFAULT; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    return Check(s.dev11->CreateBuffer(&cb,nullptr,&s.constants),"NR constants");
}
bool Initialize(ID3D11DeviceContext* ctx, UINT width, UINT height) {
    s.width=width; s.height=height; ctx->GetDevice(&s.dev11);
    ComPtr<IDXGIDevice> dxgi; ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D11Device5> d5;
    if(!Check(s.dev11.As(&dxgi),"NR DXGI device") || !Check(dxgi->GetAdapter(&adapter),"NR adapter") ||
        !Check(s.dev11.As(&d5),"NR requires D3D11Device5") || !Check(ctx->QueryInterface(IID_PPV_ARGS(&s.ctx4)),"NR requires D3D11Context4") ||
        !Check(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&s.dev12)),"NR D3D12 device")) return false;
    D3D12_COMMAND_QUEUE_DESC q{}; q.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    if(!Check(s.dev12->CreateCommandQueue(&q,IID_PPV_ARGS(&s.queue)),"NR queue")) return false;
    for(size_t i=0;i<State::kAllocatorCount;++i) {
        if(!Check(s.dev12->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&s.allocators[i])),"NR allocator")) return false;
        s.allocatorFences[i]=0;
    }
    s.allocatorIndex=0;
    if(!Check(s.dev12->CreateCommandList(0,q.Type,s.allocators[0].Get(),nullptr,IID_PPV_ARGS(&s.list)),"NR list") ||
        !Check(s.list->Close(),"NR initial list close") ||
        !Check(d5->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&s.fence11)),"NR shared fence")) return false;
    HANDLE h{};
    if(!Check(s.fence11->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&h),"NR fence handle")) return false;
    HRESULT hr=s.dev12->OpenSharedHandle(h,IID_PPV_ARGS(&s.fence12)); CloseHandle(h);
    if(!Check(hr,"NR open fence")) return false;
    s.event=CreateEventW(nullptr,FALSE,FALSE,nullptr); if(!s.event) return false;
    auto& a=s.api;
    const auto runtime=ModuleDir()+L"\\nvngx_dlssnr.dll";
    if(!a.snippet) a.snippet=LoadLibraryExW(runtime.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if(!a.snippet) { Log("Cannot load nvngx_dlssnr.dll beside dxgi.dll. Win32="+std::to_string(GetLastError())); return false; }
    const auto core=FindNgxCore();
    if(core.empty()) { Log("Cannot find driver-store nvngx.dll."); return false; }
    if(!a.core) a.core=LoadLibraryExW(core.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if(!a.core) { Log("Cannot load driver NGX core."); return false; }
#define CORE(member,type,name) a.member=reinterpret_cast<type>(GetProcAddress(a.core,name))
#define NR(member,type,name) a.member=reinterpret_cast<type>(GetProcAddress(a.snippet,name))
    CORE(core_init,PFN_CoreInit,"NVSDK_NGX_D3D12_Init");
    CORE(allocate_parameters,PFN_AllocateParameters,"NVSDK_NGX_D3D12_AllocateParameters");
    CORE(destroy_parameters,PFN_DestroyParameters,"NVSDK_NGX_D3D12_DestroyParameters");
    NR(init,PFN_Init_Ext,"NVSDK_NGX_D3D12_Init_Ext"); NR(create_feature,PFN_CreateFeature,"NVSDK_NGX_D3D12_CreateFeature");
    NR(release_feature,PFN_ReleaseFeature,"NVSDK_NGX_D3D12_ReleaseFeature");
    NR(evaluate_feature,PFN_EvaluateFeature,"NVSDK_NGX_D3D12_EvaluateFeature");
    NR(get_scratch_size,PFN_GetScratchBufferSize,"NVSDK_NGX_D3D12_GetScratchBufferSize");
#undef CORE
#undef NR
    if(!a.Complete() || !a.core_init || !a.destroy_parameters || !a.release_feature || !a.get_scratch_size) {
        Log("NR runtime is missing required exports."); return false;
    }
    wchar_t temp[MAX_PATH]{}; GetTempPathW(MAX_PATH,temp);
    const auto data=std::wstring(temp)+L"SS2GraphicsHookNR"; CreateDirectoryW(data.c_str(),nullptr);
    if(!Ngx(a.core_init(0,data.c_str(),s.dev12.Get(),nullptr,NVSDK_NGX_Version_API),"NR core init") ||
        !Ngx(a.allocate_parameters(&s.params),"NR allocate parameters") || !s.params) return false;
    // Compatibility with the 310.8 runtime's direct snippet caller check.
    if(!g_real_get_module_file_name) {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&Initialize),&g_host_module);
        g_spoofed_host_path=core;
        if(!PatchImport(a.snippet,"GetModuleFileNameW",reinterpret_cast<void*>(&HookedGetModuleFileNameW),
            reinterpret_cast<void**>(&g_real_get_module_file_name))) { Log("NR caller compatibility hook failed."); return false; }
    }
    if(!Ngx(a.init(0,data.c_str(),s.dev12.Get(),NVSDK_NGX_Version_API,s.params),"NR runtime init")) return false;
    auto* p=s.params;
    p->Set("CreationNodeMask",1u); p->Set("VisibilityNodeMask",1u);
    for(auto* key:{"DLSSNR.InputWidth","DLSSNR.Width","DLSSNR.OutputWidth","DLSSNR.Output.Width"}) p->Set(key,width);
    for(auto* key:{"DLSSNR.InputHeight","DLSSNR.Height","DLSSNR.OutputHeight","DLSSNR.Output.Height"}) p->Set(key,height);
    p->Set("DLSSNR.Enabled",1); p->Set("DLSSNR.Upscaling",0); p->Set("DLSSNR.Scale",1.0f); p->Set("DLSSNR.ScalingRatio",1.0f);
    p->Set("PerfQualityValue",3); p->Set("DLSSNR.PerfQualityValue",3);
    size_t bytes=0;
    const auto feature=static_cast<NVSDK_NGX_Feature>(18);
    if(!Ngx(a.get_scratch_size(feature,p,&bytes),"NR feature 18 scratch query")) return false;
    if(bytes) {
        if(bytes>UINT_MAX) { Log("NR scratch allocation exceeds supported size."); return false; }
        auto heap=HeapProps(D3D12_HEAP_TYPE_DEFAULT); auto desc=Buffer(bytes); desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if(!Check(s.dev12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&s.scratch)),"NR scratch")) return false;
        p->Set("Scratch",s.scratch.Get()); p->Set("Scratch.SizeInBytes",unsigned(bytes));
    }
    if(!ResetList() || !Ngx(a.create_feature(s.list.Get(),feature,p,&s.feature),"NR create feature 18") || !s.feature || !Submit(true)) return false;
    if(!MakeShared(s.color,DXGI_FORMAT_R16G16B16A16_FLOAT) || !MakeShared(s.depth,DXGI_FORMAT_R32_FLOAT) ||
        !MakeShared(s.motion,DXGI_FORMAT_R16G16B16A16_FLOAT) || !MakeShared(s.output,DXGI_FORMAT_R16G16B16A16_FLOAT) || !Shaders()) return false;
    p->Set("DLSSNR.Color",s.color.t12.Get()); p->Set("DLSSNR.Depth",s.depth.t12.Get());
    p->Set("DLSSNR.MVec",s.motion.t12.Get()); p->Set("DLSSNR.Output",s.output.t12.Get());
    for(auto* name:{"Color","Depth","MVec","Output"}) {
        const auto prefix=std::string("DLSSNR.")+name+"Subrect";
        p->Set((prefix+"BaseX").c_str(),0u); p->Set((prefix+"BaseY").c_str(),0u);
        p->Set((prefix+"Width").c_str(),width); p->Set((prefix+"Height").c_str(),height);
    }
    p->Set("DLSSNR.MVecScaleX",1.0f); p->Set("DLSSNR.MVecScaleY",1.0f);
    p->Set("DLSSNR.DepthInverted",0); p->Set("DLSSNR.Intensity",s.intensity);
    p->Set("DLSSNR.Style",2); p->Set("DLSSNR.UseAutoMask",1); p->Set("DLSSNR.UICorrection",0);
    s.ready=true;
    Log("Initialized experimental DLSS 5, feature=18, output="+std::to_string(width)+"x"+std::to_string(height)+". Separate presentation output; world only, weapon/HUD rendered afterward.");
    return true;
}
} // namespace
namespace ss2nr {
bool Process(ID3D11DeviceContext* ctx, ID3D11Texture2D* color,
    ID3D11ShaderResourceView* colorSRV,
    ID3D11ShaderResourceView* depth, ID3D11ShaderResourceView* motion,
    uint64_t frame, bool reset) {
    s.outputValid=false;
    if(!s.settingsRead) {
        const bool oldEnabled=s.enabled; const float oldIntensity=s.intensity;
        s.intensity=0.5f;
        s.settingsRead=true; const auto path=ModuleDir()+L"\\SS2DLSS.ini";
        s.enabled=GetPrivateProfileIntW(L"NeuralRendering",L"Enabled",0,path.c_str())!=0;
        wchar_t value[64]{}; GetPrivateProfileStringW(L"NeuralRendering",L"Intensity",L"0.5",value,64,path.c_str());
        wchar_t* end{}; float v=wcstof(value,&end); if(end!=value && std::isfinite(v)) s.intensity=std::clamp(v,0.0f,1.0f);
        if(s.enabled!=oldEnabled || s.intensity!=oldIntensity) s.resetHistory=true;
        if(s.failed) Log("Settings updated, but NR remains disabled after an earlier failure; restart to retry.");
        else if(!s.enabled) Log("Disabled in [NeuralRendering].");
        else Log(s.ready ? "Enabled; neural rendering ready. Intensity="+std::to_string(s.intensity)
            : "Enabled; runtime initialization deferred to first reconstructed world frame.");
    }
    if(!s.enabled || s.failed || !ctx || !color || !colorSRV || !depth || !motion) return false;
    D3D11_TEXTURE2D_DESC desc{}; color->GetDesc(&desc);
    if(s.ready && (s.width!=desc.Width || s.height!=desc.Height)) Shutdown();
    if(s.failed) return false;
    if(!s.ready && !Initialize(ctx,desc.Width,desc.Height)) { Shutdown(); s.failed=true; Log("Initialization failed; retaining the existing upscaler output for this session."); return false; }
    if(!EnsurePresentation(color)) { s.failed=true; return false; }
    if(frame==s.lastFrame) { s.outputValid=true; return true; }
    ComputeState saved(ctx);
    float sizes[]={float(s.width),float(s.height),0,0};
    ctx->UpdateSubresource(s.constants.Get(),0,nullptr,sizes,0,0);
    ID3D11Buffer* cb=s.constants.Get(); ctx->CSSetConstantBuffers(0,1,&cb);
    ID3D11ShaderResourceView* srvs[]={colorSRV,depth,motion};
    ID3D11UnorderedAccessView* uavs[]={s.color.uav.Get(),s.depth.uav.Get(),s.motion.uav.Get()};
    ctx->CSSetShader(s.prepare.Get(),nullptr,0); ctx->CSSetShaderResources(0,3,srvs); ctx->CSSetUnorderedAccessViews(0,3,uavs,nullptr);
    ctx->Dispatch((s.width+7)/8,(s.height+7)/8,1); saved.Clear();
    if(!Check(s.ctx4->Signal(s.fence11.Get(),++s.fenceValue),"D3D11 to NR signal")) { s.failed=true; return false; }
    ctx->Flush();
    if(!Check(s.queue->Wait(s.fence12.Get(),s.fenceValue),"NR input wait") || !ResetList()) { s.failed=true; return false; }
    const auto srvState=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for(auto* t:{s.color.t12.Get(),s.depth.t12.Get(),s.motion.t12.Get()}) Barrier(s.list.Get(),t,D3D12_RESOURCE_STATE_COMMON,srvState);
    Barrier(s.list.Get(),s.output.t12.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // KEX can render world frames on alternating Present frames (delta=2);
    // match the upscaler's discontinuity tolerance before dropping history.
    const bool discontinuity=s.lastFrame==UINT64_MAX || frame<=s.lastFrame || frame-s.lastFrame>4;
    s.params->Set("DLSSNR.Reset",(reset || s.resetHistory || discontinuity) ? 1 : 0);
    s.params->Set("DLSSNR.Intensity",s.intensity);
    const auto result=s.api.evaluate_feature(s.list.Get(),s.feature,s.params,nullptr);
    for(auto* t:{s.color.t12.Get(),s.depth.t12.Get(),s.motion.t12.Get()}) Barrier(s.list.Get(),t,srvState,D3D12_RESOURCE_STATE_COMMON);
    Barrier(s.list.Get(),s.output.t12.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
    // Submit even on an NGX error to complete commands and resource transitions;
    // only wait synchronously on CPU in the error path.
    const bool ngxOk=Ngx(result,"NR evaluate");
    const bool submitted=Submit(!ngxOk);
    if(!ngxOk || !submitted) { s.failed=true; Log("Evaluation failed; retaining upscaler output. Restart to retry."); return false; }
    if(!Check(s.ctx4->Wait(s.fence11.Get(),s.fenceValue),"NR to D3D11 wait")) { WaitGPU(); s.failed=true; return false; }
    // Alpha was saved in s.color; restore it while copying enhanced RGB.
    ID3D11ShaderResourceView* finishSRVs[]={s.output.srv.Get(),s.color.srv.Get()};
    ctx->CSSetShader(s.finish.Get(),nullptr,0); ctx->CSSetShaderResources(0,2,finishSRVs); ID3D11UnorderedAccessView* target=s.presentationUAV.Get(); ctx->CSSetUnorderedAccessViews(0,1,&target,nullptr);
    ctx->Dispatch((s.width+7)/8,(s.height+7)/8,1);
    if(s.lastFrame==UINT64_MAX) Log("First neural-rendered world frame submitted to KEX.");
    s.lastFrame=frame; s.resetHistory=false; s.outputValid=true; return true;
}
ID3D11Texture2D* GetOutputTexture() { return s.outputValid ? s.presentation.Get() : nullptr; }
ID3D11ShaderResourceView* GetOutputSRV() { return s.outputValid ? s.presentationSRV.Get() : nullptr; }
ID3D11UnorderedAccessView* GetOutputUAV() { return s.outputValid ? s.presentationUAV.Get() : nullptr; }
void ReloadConfig() {
    s.settingsRead=false;
    s.outputValid=false;
}
void Shutdown() {
    // Do not unload the 310.8 snippet or call its unstable Shutdown1. Keep module
    // references resident, but release per-resolution features only after GPU idle.
    bool signaled11=false;
    if(s.ctx4 && s.fence11 && s.fence12) {
        if(!Check(s.ctx4->Signal(s.fence11.Get(),++s.fenceValue),"NR shutdown signal")) { s.failed=true; return; }
        s.ctx4->Flush();
        signaled11=true;
    }
    if(s.queue && s.fence12) {
        if(signaled11 && !Check(s.queue->Wait(s.fence12.Get(),s.fenceValue),"NR shutdown queue wait")) { s.failed=true; return; }
        if(!Check(s.queue->Signal(s.fence12.Get(),++s.fenceValue),"NR shutdown queue signal") || !WaitGPU()) { s.failed=true; return; }
    } else if(signaled11 && !WaitGPU()) {
        s.failed=true; return;
    }
    if(s.feature && s.api.release_feature) s.api.release_feature(s.feature);
    if(s.params && s.api.destroy_parameters) s.api.destroy_parameters(s.params);
    if(s.event) CloseHandle(s.event);
    const bool read=s.settingsRead, enabled=s.enabled, failed=s.failed; const float intensity=s.intensity;
    const auto api=s.api;
    s=State{}; s.settingsRead=read; s.enabled=enabled; s.failed=failed; s.intensity=intensity;
    // The IAT hook must not be installed twice on the same resident module.
    s.api=api;
}
}





