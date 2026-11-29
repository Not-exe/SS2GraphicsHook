#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <cstring>

struct DebandingConfig
{
    bool enabled=false;
    float strength=0.6f, threshold=4.0f, darkThreshold=0.25f;
    float radius=4.0f, dither=0.75f;
    UINT debugView=0;
};
class Debanding
{
public:
    using CompileFn=bool (*)(ID3D11Device*,const char*,const char*,const char*,const char*,const D3D_SHADER_MACRO*,ID3DBlob**);
    using ExecuteFn=void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*,ID3D11CommandList*,BOOL);
private:
    struct Constants {float size[2],strength,threshold,darkThreshold,radius,dither;UINT debugView;};
    static_assert(sizeof(Constants)==32,"Debanding constants layout");
    ID3D11Device* device_=nullptr;
    ID3D11DeviceContext* deferred_=nullptr;
    ID3D11VertexShader* vs_=nullptr;
    ID3D11PixelShader* ps_=nullptr;
    ID3D11Buffer* cb_=nullptr;
    ID3D11RasterizerState* raster_=nullptr;
    ID3D11Texture2D* input_=nullptr;
    ID3D11Texture2D* output_=nullptr;
    ID3D11ShaderResourceView* srv_=nullptr;
    ID3D11RenderTargetView* rtv_=nullptr;
    UINT width_=0,height_=0;
    DXGI_FORMAT format_=DXGI_FORMAT_UNKNOWN;
    const char* error_="not initialized";
    template<class T> static void Drop(T*& p){if(p){p->Release();p=nullptr;}}
    void DropImages(){Drop(srv_);Drop(rtv_);Drop(input_);Drop(output_);width_=height_=0;format_=DXGI_FORMAT_UNKNOWN;}
    static const char* Shader()
    {
        return R"DEBAND(
Texture2D<float4> InputColor : register(t0);
cbuffer Settings : register(b0)
{
    float2 Size; float Strength; float Threshold;
    float DarkThreshold; float Radius; float Dither; uint DebugView;
};
float4 VS(uint vertexId : SV_VertexID) : SV_Position
{
    return float4(vertexId==2?3.0:-1.0,vertexId==1?3.0:-1.0,0,1);
}
float Hash(uint2 coord, uint salt)
{
    uint value=coord.x*1664525u+coord.y*1013904223u+salt*747796405u;
    value^=value>>16;value*=2246822519u;value^=value>>13;
    return float(value & 65535u)/65536.0;
}
float3 ReadColor(int2 pixel)
{
    return InputColor.Load(int3(clamp(pixel,int2(0,0),int2(Size)-1),0)).rgb;
}
float Difference(float3 a,float3 b)
{
    float3 delta=abs(a-b);return max(delta.r,max(delta.g,delta.b));
}
float4 PS(float4 rasterPosition : SV_Position) : SV_Target
{
    int2 p=int2(rasterPosition.xy);
    float4 original=InputColor.Load(int3(p,0));
    if(DebugView==2)
    {
        // Independent of darkness or filtering: proves this Present pass ran.
        float stripe=((p.x/32+p.y/32)&1)?0.2:0.7;
        return float4(stripe,0.05,0.6,original.a);
    }
    float peak=max(original.r,max(original.g,original.b));
    float dark=1-smoothstep(DarkThreshold*0.5,DarkThreshold,peak);
    if(dark<=0) return original;
    float localContrast=0;
    localContrast=max(localContrast,Difference(original.rgb,ReadColor(p+int2(1,0))));
    localContrast=max(localContrast,Difference(original.rgb,ReadColor(p-int2(1,0))));
    localContrast=max(localContrast,Difference(original.rgb,ReadColor(p+int2(0,1))));
    localContrast=max(localContrast,Difference(original.rgb,ReadColor(p-int2(0,1))));
    float edgeWeight=1-smoothstep(Threshold,Threshold*2,localContrast);
    float3 sum=original.rgb;float weight=1;
    float angle=Hash(uint2(p),1)*6.2831853;
    // Opposite taps share a weight: one side of an edge cannot pull the center.
    [unroll] for(uint i=0;i<4;++i)
    {
        float phi=angle+i*2.39996323;
        float distancePixels=max(1.0,Radius*(0.35+0.65*Hash(uint2(p),i+4)));
        int2 offset=int2(round(float2(cos(phi),sin(phi))*distancePixels));
        float3 a=ReadColor(p+offset),b=ReadColor(p-offset);
        float difference=max(Difference(a,original.rgb),Difference(b,original.rgb));
        float w=1-smoothstep(Threshold*0.5,Threshold,difference);
        sum+=(a+b)*w;weight+=2*w;
    }
    float amount=Strength*dark*edgeWeight;
    float3 filtered=lerp(original.rgb,sum/weight,amount);
    // Fixed screen-space triangular noise, shared across RGB to avoid colored
    // speckles. Amplitude is in 8-bit code values; applied before UNORM storage.
    float noise=(Hash(uint2(p),31)-Hash(uint2(p),67))*Dither/255.0;
    if(DebugView==1) return float4(amount,amount,amount,original.a);
    return float4(saturate(filtered+noise*dark*saturate(peak*255.0)),original.a);
}
)DEBAND";
    }
    bool Prepare(ID3D11DeviceContext* ctx,ID3D11Texture2D* target,CompileFn compile)
    {
        ID3D11Device* dev=nullptr;ctx->GetDevice(&dev);
        if(!dev){error_="missing device";return false;}
        if(dev!=device_)
        {
            Shutdown();device_=dev;dev=nullptr;
            ID3DBlob* vsCode=nullptr;ID3DBlob* psCode=nullptr;
            bool ok=SUCCEEDED(device_->CreateDeferredContext(0,&deferred_)) && deferred_ &&
                compile(device_,Shader(),"Debanding","VS","vs_5_0",nullptr,&vsCode) &&
                compile(device_,Shader(),"Debanding","PS","ps_5_0",nullptr,&psCode);
            if(ok) ok=vsCode && psCode && SUCCEEDED(device_->CreateVertexShader(vsCode->GetBufferPointer(),vsCode->GetBufferSize(),nullptr,&vs_)) &&
                SUCCEEDED(device_->CreatePixelShader(psCode->GetBufferPointer(),psCode->GetBufferSize(),nullptr,&ps_));
            Drop(vsCode);Drop(psCode);
            D3D11_BUFFER_DESC cb{};cb.ByteWidth=sizeof(Constants);cb.Usage=D3D11_USAGE_DYNAMIC;
            cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;cb.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
            D3D11_RASTERIZER_DESC rd{};rd.FillMode=D3D11_FILL_SOLID;rd.CullMode=D3D11_CULL_NONE;rd.DepthClipEnable=TRUE;
            if(ok) ok=SUCCEEDED(device_->CreateBuffer(&cb,nullptr,&cb_)) && SUCCEEDED(device_->CreateRasterizerState(&rd,&raster_));
            if(!ok){Drop(vs_);Drop(ps_);Drop(cb_);Drop(raster_);Drop(deferred_);error_="shader/pipeline setup failed";return false;}
        }
        Drop(dev);if(!deferred_)return false;
        D3D11_TEXTURE2D_DESC d{};target->GetDesc(&d);
        // Filter stored SDR code values without an implicit sRGB conversion.
        DXGI_FORMAT fmt=d.Format;
        if(fmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)fmt=DXGI_FORMAT_R8G8B8A8_UNORM;
        if(fmt==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)fmt=DXGI_FORMAT_B8G8R8A8_UNORM;
        if((fmt!=DXGI_FORMAT_R8G8B8A8_UNORM && fmt!=DXGI_FORMAT_B8G8R8A8_UNORM) ||
            d.SampleDesc.Count!=1 || d.MipLevels!=1 || d.ArraySize!=1 || !d.Width || !d.Height)
        {error_="requires single-sample SDR RGBA8/BGRA8 backbuffer";return false;}
        if(width_!=d.Width || height_!=d.Height || format_!=fmt || !rtv_)
        {
            DropImages();d.Format=fmt;d.Usage=D3D11_USAGE_DEFAULT;d.CPUAccessFlags=0;d.MiscFlags=0;
            d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            bool ok=SUCCEEDED(device_->CreateTexture2D(&d,nullptr,&input_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(input_,nullptr,&srv_));
            d.BindFlags=D3D11_BIND_RENDER_TARGET;
            if(ok)ok=SUCCEEDED(device_->CreateTexture2D(&d,nullptr,&output_)) &&
                SUCCEEDED(device_->CreateRenderTargetView(output_,nullptr,&rtv_));
            if(!ok){DropImages();error_="image allocation failed";return false;}
            width_=d.Width;height_=d.Height;format_=fmt;
        }
        return true;
    }
public:
    Debanding()=default;
    Debanding(const Debanding&)=delete;
    Debanding& operator=(const Debanding&)=delete;
    ~Debanding(){if(!SS2IsProcessTerminating())Shutdown();}
    void Shutdown(){DropImages();Drop(cb_);Drop(raster_);Drop(vs_);Drop(ps_);Drop(deferred_);Drop(device_);}
    const char* Error()const{return error_;}
    bool Execute(ID3D11DeviceContext* ctx,ID3D11Texture2D* target,const DebandingConfig& cfg,CompileFn compile,ExecuteFn execute)
    {
        if(!ctx || !target || !compile || !cfg.enabled)return false;
        if(!Prepare(ctx,target,compile))return false;
        Constants data={{float(width_),float(height_)},cfg.strength,cfg.threshold/255.0f,
            cfg.darkThreshold,cfg.radius,cfg.dither,cfg.debugView};
        deferred_->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if(FAILED(deferred_->Map(cb_,0,D3D11_MAP_WRITE_DISCARD,0,&mapped)) || !mapped.pData)
        {
            ID3D11CommandList* discard=nullptr;deferred_->FinishCommandList(FALSE,&discard);Drop(discard);
            error_="constant upload failed";return false;
        }
        std::memcpy(mapped.pData,&data,sizeof(data));deferred_->Unmap(cb_,0);
        deferred_->CopyResource(input_,target);
        D3D11_VIEWPORT vp{};vp.Width=float(width_);vp.Height=float(height_);vp.MaxDepth=1;
        deferred_->RSSetViewports(1,&vp);deferred_->RSSetState(raster_);
        deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        deferred_->VSSetShader(vs_,nullptr,0);deferred_->PSSetShader(ps_,nullptr,0);
        deferred_->PSSetConstantBuffers(0,1,&cb_);deferred_->PSSetShaderResources(0,1,&srv_);
        deferred_->OMSetRenderTargets(1,&rtv_,nullptr);deferred_->Draw(3,0);
        ID3D11ShaderResourceView* empty=nullptr;deferred_->PSSetShaderResources(0,1,&empty);
        deferred_->OMSetRenderTargets(0,nullptr,nullptr);
        deferred_->CopyResource(target,output_);
        ID3D11CommandList* list=nullptr;HRESULT hr=deferred_->FinishCommandList(FALSE,&list);
        if(FAILED(hr)||!list){Drop(list);error_="command list failed";return false;}
        if(execute)execute(ctx,list,TRUE);else ctx->ExecuteCommandList(list,TRUE);
        Drop(list);error_="none";return true;
    }
};
