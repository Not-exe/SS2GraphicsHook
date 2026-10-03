#pragma once
// Diagnostic only: resource freshness is not proof of a persistent actor pose.
#include <Windows.h>
#include <d3d11.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ActorOffscreenPoseProbe
{
struct Resource
{
    ID3D11Resource* object = nullptr;
    UINT id = 0, bytes = 0, stride = 0;
    uint64_t writes = 0, changes = 0, lastWrite = 0, hash = 0;
    bool hashValid = false;
    const void* mapped = nullptr;
};
struct Binding
{
    UINT resource = 0, slot = 0;
    char role = 'C'; // C=VS constant buffer, S=VS SRV buffer, V=vertex buffer
    uint64_t key = 0, firstSeen = 0, lastSeen = 0;
    uint64_t writesAtLastSeen = 0, changesAtLastSeen = 0;
};
static std::mutex lock;
static std::vector<Resource> resources;
static std::vector<Binding> bindings;
static bool configured = false, enabled = false, complete = false;
static std::atomic<bool> running{false}, skipObserve{false};
static uint64_t deadline = 0;
static std::wstring outputPath;

static uint64_t SampleHash(const void* data, UINT bytes)
{
    const auto* p = static_cast<const unsigned char*>(data);
    uint64_t h = 14695981039346656037ull;
    // Entire small CB, evenly spaced 64-byte spans of larger buffers.
    if (bytes <= 4096)
    {
        for (UINT i=0;i<bytes;++i) { h ^= p[i]; h *= 1099511628211ull; }
    }
    else for (UINT span=0;span<64;++span)
    {
        const size_t offset = size_t(bytes - 64) * span / 63;
        for (UINT i=0;i<64;++i) { h ^= p[offset+i]; h *= 1099511628211ull; }
    }
    return h;
}
static Resource* Find(ID3D11Resource* object)
{
    for (auto& r: resources) if (r.object == object) return &r;
    return nullptr;
}
static void RecordWrite(Resource& r, uint64_t frame, const void* data, UINT bytes)
{
    ++r.writes; r.lastWrite = frame;
    if (!data || bytes != r.bytes) { r.hashValid = false; return; }
    const uint64_t hash = SampleHash(data,bytes);
    if (r.hashValid && hash != r.hash) ++r.changes;
    r.hash = hash; r.hashValid = true;
}
static void Bind(ID3D11Resource* object, char role, UINT slot, uint64_t key, uint64_t frame)
{
    if (!object) return;
    auto* r = Find(object);
    if (!r)
    {
        if (resources.size() >= 128) return;
        ID3D11Buffer* buffer = nullptr;
        if (FAILED(object->QueryInterface(__uuidof(ID3D11Buffer),
            reinterpret_cast<void**>(&buffer))) || !buffer) return;
        D3D11_BUFFER_DESC d{}; buffer->GetDesc(&d); buffer->Release();
        if (!d.ByteWidth || d.ByteWidth > 16u*1024u*1024u) return;
        object->AddRef();
        Resource value{}; value.object = object;
        value.id = static_cast<UINT>(resources.size()+1);
        value.bytes = d.ByteWidth; value.stride = d.StructureByteStride;
        resources.push_back(value); r = &resources.back();
    }
    for (auto& b: bindings)
        if (b.resource == r->id && b.role == role && b.slot == slot && b.key == key)
        {
            b.lastSeen = frame; b.writesAtLastSeen = r->writes;
            b.changesAtLastSeen = r->changes; return;
        }
    if (bindings.size() < 512)
        bindings.push_back({r->id,slot,role,key,frame,frame,r->writes,r->changes});
}
static void Observe(ID3D11DeviceContext* context, uint64_t frame, uint64_t actorKey,
                    const std::wstring& iniPath)
{
    if (skipObserve.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!configured)
    {
        configured = true;
        enabled = GetPrivateProfileIntW(L"ActorShadows",L"OffscreenPoseProbe",0,
            iniPath.c_str()) != 0;
        UINT seconds = GetPrivateProfileIntW(L"ActorShadows",L"OffscreenPoseProbeSeconds",
            30,iniPath.c_str());
        seconds = (std::max)(5u,(std::min)(120u,seconds));
        deadline = GetTickCount64() + uint64_t(seconds)*1000;
        running.store(enabled,std::memory_order_release);
        skipObserve.store(!enabled,std::memory_order_release);
        const auto slash = iniPath.find_last_of(L"/\\");
        outputPath = (slash == std::wstring::npos ? L"" : iniPath.substr(0,slash+1)) +
            L"SS2ActorOffscreenPose.csv";
    }
    if (!enabled || complete || !context || !actorKey) return;
    ID3D11Buffer* cb[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    ID3D11ShaderResourceView* srv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    context->VSGetConstantBuffers(0,D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT,cb);
    context->VSGetShaderResources(0,D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT,srv);
    for (UINT i=0;i<D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;++i)
    { Bind(cb[i],'C',i,actorKey,frame); if(cb[i])cb[i]->Release(); }
    for (UINT i=0;i<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;++i) if(srv[i])
    {
        ID3D11Resource* object=nullptr; srv[i]->GetResource(&object);
        Bind(object,'S',i,actorKey,frame);
        if(object)object->Release();
        srv[i]->Release();
    }
    ID3D11Buffer* vb=nullptr; UINT stride=0,offset=0;
    context->IAGetVertexBuffers(0,1,&vb,&stride,&offset);
    Bind(vb,'V',0,actorKey,frame); if(vb)vb->Release();
}
static void OnMap(ID3D11Resource* object, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE* m)
{
    if (!running.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!enabled || complete || !m || !m->pData || type == D3D11_MAP_READ) return;
    if (auto* r=Find(object)) r->mapped=m->pData;
}
static void OnUnmap(ID3D11Resource* object, uint64_t frame)
{
    if (!running.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!enabled || complete) return;
    if (auto* r=Find(object)) if(r->mapped)
    { RecordWrite(*r,frame,r->mapped,r->bytes); r->mapped=nullptr; }
}
static void OnUpdate(ID3D11Resource* object,const D3D11_BOX* box,const void* data,uint64_t frame)
{
    if (!running.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!enabled || complete) return;
    if (auto* r=Find(object)) RecordWrite(*r,frame,box?nullptr:data,r->bytes);
}
static void OnCopy(ID3D11Resource* object,uint64_t frame)
{
    if (!running.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!enabled || complete) return;
    if (auto* r=Find(object)) RecordWrite(*r,frame,nullptr,r->bytes);
}
static void FinishIfDue()
{
    if (!running.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!enabled || complete || GetTickCount64() < deadline) return;
    FILE* file=nullptr;
    // Retry a failed open on a later frame; do not discard the observations.
    if (_wfopen_s(&file,outputPath.c_str(),L"wt") != 0 || !file) return;
    fputs("resource_id,role,slot,frame_local_actor_key,shared_between_keys,bytes,structure_stride,first_seen_frame,last_seen_frame,last_write_frame,writes_after_last_seen,sampled_changes_after_last_seen,total_writes,total_sampled_changes\n",file);
    for (const auto& b: bindings)
    {
        const auto& r=resources[b.resource-1];
        bool shared=false;
        for(const auto& other:bindings)
            if(other.resource==b.resource && other.key!=b.key) { shared=true; break; }
        fprintf(file,"%u,%c,%u,%llu,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            r.id,b.role,b.slot,static_cast<unsigned long long>(b.key),shared?1u:0u,
            r.bytes,r.stride,static_cast<unsigned long long>(b.firstSeen),
            static_cast<unsigned long long>(b.lastSeen),static_cast<unsigned long long>(r.lastWrite),
            static_cast<unsigned long long>(r.writes-b.writesAtLastSeen),
            static_cast<unsigned long long>(r.changes-b.changesAtLastSeen),
            static_cast<unsigned long long>(r.writes),static_cast<unsigned long long>(r.changes));
    }
    fclose(file); complete=true; running.store(false,std::memory_order_release);
    skipObserve.store(true,std::memory_order_release);
    for(auto& r:resources) { r.object->Release(); r.object=nullptr; r.mapped=nullptr; }
}
} // namespace ActorOffscreenPoseProbe
