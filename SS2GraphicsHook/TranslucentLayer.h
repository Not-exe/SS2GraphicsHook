#pragma once
// The translucent layer: what the game's see-through world draws (fog,
// haze and glow sprites, glass) added over the opaque surfaces behind them.
//
// The hook's shadows are applied to the finished world image, after the game
// has drawn its fog over it, so they darkened the fog too: a shadow in a
// fogged corner showed through the fog as if it were in front of it. Each
// blended world draw is replayed into a private target with the same
// blending, so that target ends up holding exactly the colour those draws
// added (rgb) and how much of what was behind still shows (alpha). Before
// the shadow passes that colour is taken out of the world image, and after
// them it is put back, so shadows land only on the surfaces under the fog:
//     final = (world - added) * shadow + added.
//
// Decals lie on the surface they mark and must be shadowed with it, so a
// blended draw only counts where it is clearly in front of the opaque
// depth (it is replayed pushed slightly back, with a strict depth test).
//
// Glass that writes depth hides the real receiver: the depth there is the
// pane's own, so a shadow computed there lands on the glass (a body lying on
// a window threw its shadow onto the pane). Such panes are recorded
// separately and shadows are left off them.
#include <d3d11.h>
#include <cstdint>
#include <cstring>
#include <unordered_map>

struct TranslucentLayerConfig
{
    bool enabled = true;
    bool glass = true;       // Keep shadows off see-through panes that write depth.
    unsigned debugView = 0;  // 1 = the layer itself, 2 = the world without it,
                             // 3 = the layer's share of each pixel's light.
    // Haze lights what is inside it: a shadow seen through the game's glow
    // and haze is softened by the share of the pixel's light the haze
    // gives, times this (0 = shadows stay as dark as without haze).
    float hazeShadowFade = 0.0f;
};

class TranslucentLayer
{
public:
    using CompileFn = bool (*)(ID3D11Device*, const char*, const char*,
        const char*, const char*, const D3D_SHADER_MACRO*, ID3DBlob**);
    using SetTargetsFn = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
        ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
        ID3D11UnorderedAccessView* const*, const UINT*);
    using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
        ID3D11CommandList*, BOOL);

    ~TranslucentLayer() { if (!SS2IsProcessTerminating()) Release(); }
    void Shutdown() { Release(); }
    const char* Error() const { return error_; }
    UINT DrawsForFrame(uint64_t frame) const { return frame_ == frame ? draws_ : 0; }
    UINT SurfaceDrawsForFrame(uint64_t frame) const { return frame_ == frame ? surfaceDraws_ : 0; }
    UINT GlassForFrame(uint64_t frame) const { return frame_ == frame ? glassDraws_ : 0; }
    UINT UntestedForFrame(uint64_t frame) const { return frame_ == frame ? untested_ : 0; }
    UINT GlowsForFrame(uint64_t frame) const { return frame_ == frame ? glowDraws_ : 0; }
    UINT HazeForFrame(uint64_t frame) const { return frame_ == frame ? hazeDraws_ : 0; }
    // Nearest depth of this frame's smoke/haze sprites (1 = none), or null.
    ID3D11ShaderResourceView* HazeDepthSRV(uint64_t frame) const
    { return frame_ == frame && hazeDraws_ ? hazeSRV_ : nullptr; }
    // Blended draws onto the world colour that were not taken into the
    // layer, by reason (the last complete frame).
    enum Reject { RejectBlend, RejectNoDepth, RejectDepthWrite, RejectBuffers,
        RejectNoShader, RejectCount };
    const UINT* Rejected() const { return rejectedShown_; }
    // The colour taken out of the world image this frame (rgb), or null.
    ID3D11ShaderResourceView* LiftedSRV(uint64_t frame) const
    { return takenFrame_ == frame ? liftedSRV_ : nullptr; }
    bool Lifted(uint64_t frame) const { return liftedFrame_ == frame; }
    // This frame's haze/glow layer as captured (rgb added, alpha = what still shows).
    ID3D11ShaderResourceView* LayerSRV(uint64_t frame) const
    { return frame_ == frame ? layerSRV_ : nullptr; }
    // This frame's depth-tested alpha-over surface layer (water, glass: rgb added,
    // alpha = transmittance) and nearest surface depth, for shared water capture.
    ID3D11ShaderResourceView* SurfaceLayerSRV(uint64_t frame) const
    { return frame_ == frame && surfaceDraws_ ? surfaceSRV_ : nullptr; }
    ID3D11ShaderResourceView* SurfaceDepthSRV(uint64_t frame) const
    { return frame_ == frame && surfaceDraws_ ? surfaceDepthSRV_ : nullptr; }

    // Borrowed for the world handoff; the hook owns this frame's receiver depth.
    void SetReceiverDepth(ID3D11ShaderResourceView* depth, float a, float b)
    { receiverDepth_ = depth; depthA_ = a; depthB_ = b; }

    // Called right after a world draw. Replays it into the layer when it is
    // a blended draw onto the world colour.
    // hazeSprite: the draw is one of the game's smoke/haze sprites (its
    // nearest depth is also kept, for the volumetric light; HazeDepthSRV).
    template<class DrawFn>
    void Capture(ID3D11DeviceContext* context, uint64_t frame,
        ID3D11Texture2D* worldColor, bool glassEnabled, SetTargetsFn setTargets,
        DrawFn draw, bool (*hazeSprite)(ID3D11DeviceContext*) = nullptr,
        bool (*modelLighting)(ID3D11DeviceContext*) = nullptr)
    {
        if (!context || !worldColor || !setTargets) return;
        // Cheapest test first: only blended draws matter, and most of the
        // frame is solid. Query blend state once and reuse it below.
        ID3D11BlendState* blend = nullptr;
        FLOAT factors[4]{};
        UINT sampleMask = 0;
        context->OMGetBlendState(&blend, factors, &sampleMask);
        if (!blend) return;
        D3D11_BLEND_DESC bd{};
        blend->GetDesc(&bd);
        const auto& rt = bd.RenderTarget[0];
        if (!rt.BlendEnable) { blend->Release(); return; }
        ID3D11RenderTargetView* oldRTVs[8]{};
        ID3D11DepthStencilView* oldDSV = nullptr;
        context->OMGetRenderTargets(8, oldRTVs, &oldDSV);
        ID3D11DepthStencilState* depth = nullptr;
        UINT stencilRef = 0;
        ID3D11RasterizerState* raster = nullptr;
        ID3D11PixelShader* ps = nullptr;
        auto cleanup = [&]() {
            for (auto& rtv : oldRTVs) Drop(rtv);
            Drop(oldDSV); Drop(blend); Drop(depth); Drop(raster); Drop(ps);
        };
        if (!oldRTVs[0] || !Targets(oldRTVs[0], worldColor))
        { cleanup(); return; }
        if (rejectFrame_ != frame)
        {
            if (rejectFrame_ != UINT64_MAX)
                std::memcpy(rejectedShown_, rejected_, sizeof(rejected_));
            std::memset(rejected_, 0, sizeof(rejected_));
            rejectFrame_ = frame;
        }
        if (rt.BlendOp != D3D11_BLEND_OP_ADD ||
            (rt.RenderTargetWriteMask & 7u) != 7u)
        { ++rejected_[RejectBlend]; cleanup(); return; }
        const bool srcOne = rt.SrcBlend == D3D11_BLEND_ONE;
        const bool dstOne = rt.DestBlend == D3D11_BLEND_ONE;
        if ((!srcOne && rt.SrcBlend != D3D11_BLEND_SRC_ALPHA) ||
            (!dstOne && rt.DestBlend != D3D11_BLEND_INV_SRC_ALPHA))
        { ++rejected_[RejectBlend]; cleanup(); return; }
        context->OMGetDepthStencilState(&depth, &stencilRef);
        D3D11_DEPTH_STENCIL_DESC dd{};
        if (depth) depth->GetDesc(&dd);
        else { dd.DepthEnable = TRUE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
               dd.DepthFunc = D3D11_COMPARISON_LESS; }
        // Without a depth test (soft particles, or fog rendered apart and
        // laid over the world in one pass) the draw covers what the game
        // drew it over, so it is replayed the same way.
        const bool depthTested = dd.DepthEnable != FALSE;
        const bool writesDepth = depthTested &&
            dd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
        if (depthTested && !oldDSV) { ++rejected_[RejectNoDepth]; cleanup(); return; }
        // A see-through pane that writes depth: only its coverage is kept.
        // An additive glow that writes depth (the game's haze and light
        // sheets) is taken into the layer like any glow. The shadow passes
        // read the depth kept from before such surfaces, so the shadow
        // under it is worked out on the floor, not on the haze.
        // Additive material lighting is part of an ordinary model's surface,
        // not a volume of lit air. Keep it in the image the shadows darken.
        if (dstOne && depthTested && modelLighting && modelLighting(context) &&
            !(hazeSprite && hazeSprite(context)))
        { cleanup(); return; }
        const bool depthGlow = writesDepth && dstOne;
        if (writesDepth && !dstOne && !glassEnabled)
        { ++rejected_[RejectDepthWrite]; cleanup(); return; }
        // Never replay a draw that writes buffers of its own (stream output
        // or UAVs). A geometry shader alone is fine: the game's sprites
        // (haze, mist, glows) are points widened by one, and leaving them out
        // left the shadows on top of them.
        {
            ID3D11Buffer* so[4]{};
            context->SOGetTargets(4, so);
            ID3D11UnorderedAccessView* uavs[8]{};
            context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr,
                nullptr, 0, 8, uavs);
            bool conflict = false;
            for (auto* b : so) conflict |= b != nullptr;
            for (auto* u : uavs) conflict |= u != nullptr;
            for (auto& b : so) Drop(b);
            for (auto& u : uavs) Drop(u);
            if (conflict) { ++rejected_[RejectBuffers]; cleanup(); return; }
            context->PSGetShader(&ps, nullptr, nullptr);
            if (!ps) { ++rejected_[RejectNoShader]; cleanup(); return; }
        }
        context->RSGetState(&raster);
        if (depthTested && !dstOne && raster)
        {
            D3D11_RASTERIZER_DESC decalRaster{};
            raster->GetDesc(&decalRaster);
            // Decals are pulled toward the camera to avoid z-fighting with
            // their floor/wall. They belong to that surface and must receive
            // its shadows, even if the decal also writes depth.
            if (decalRaster.DepthBias < 0 || decalRaster.SlopeScaledDepthBias < 0.0f)
            { cleanup(); return; }
        }
        if (!Ensure(context, worldColor)) { cleanup(); return; }
        if (frame_ != frame)
        {
            frame_ = frame;
            draws_ = surfaceDraws_ = glassDraws_ = untested_ = glowDraws_ = hazeDraws_ = 0;
            const FLOAT layerClear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            const FLOAT glassClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            context->ClearRenderTargetView(layerRTV_, layerClear);
            context->ClearRenderTargetView(surfaceRTV_, layerClear);
            context->ClearDepthStencilView(surfaceDSV_, D3D11_CLEAR_DEPTH, 1.0f, 0);
            context->ClearRenderTargetView(glassRTV_, glassClear);
            context->ClearDepthStencilView(hazeDSV_, D3D11_CLEAR_DEPTH, 1.0f, 0);
        }
        const bool surface = depthTested && !dstOne &&
            !(hazeSprite && hazeSprite(context));
        ID3D11RenderTargetView* colorLayer = surface ? surfaceRTV_ : layerRTV_;
        if (depthGlow)
        {
            // Its colour into the layer.
            ID3D11DepthStencilState* glowDepth = DerivedDepth(depth, dd, true);
            if (!glowDepth) { error_ = "replay state creation failed"; cleanup(); return; }
            context->OMSetDepthStencilState(glowDepth, stencilRef);
            setTargets(context, 1, &layerRTV_, oldDSV, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->OMSetBlendState(layerBlend_[(srcOne ? 1 : 0) | 2], nullptr,
                0xffffffffu);
            draw();
            context->OMSetDepthStencilState(depth, stencilRef);
            context->OMSetBlendState(blend, factors, sampleMask);
            UINT count = 0;
            for (UINT i = 0; i < 8; ++i) if (oldRTVs[i]) count = i + 1;
            setTargets(context, count, oldRTVs, oldDSV, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            // A glow captured now can be hidden by geometry drawn later.
            setTargets(context, 0, nullptr, hazeDSV_, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->OMSetDepthStencilState(hazeDepthState_, 0);
            draw();
            context->OMSetDepthStencilState(depth, stencilRef);
            setTargets(context, count, oldRTVs, oldDSV, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            ++glowDraws_;
            cleanup();
            return;
        }
        // Particle fog is already known to be volumetric. It must use the
        // game's exact raster/depth test; the decal-rejection slope bias can
        // push a tilted fog quad behind the room as the camera rotates.
        const bool particleDraw = hazeSprite && hazeSprite(context);
        ID3D11DepthStencilState* replayDepth = DerivedDepth(depth, dd, writesDepth || particleDraw);
        ID3D11RasterizerState* replayRaster = (writesDepth || !depthTested || particleDraw) ?
            raster : PushedBack(raster);
        if (!replayDepth || (depthTested && !writesDepth && !replayRaster))
        { error_ = "replay state creation failed"; cleanup(); return; }
        if (writesDepth)
        {
            // A pane's own colour comes off with the layer too, so a shadow
            // behind it darkens only the part of the floor seen through it,
            // never the pane (a lit blue column was darkened whole). Its
            // coverage is recorded below as before.
            setTargets(context, 1, &colorLayer, oldDSV, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->OMSetBlendState(layerBlend_[(srcOne ? 1 : 0)], nullptr,
                0xffffffffu);
            context->OMSetDepthStencilState(replayDepth, stencilRef);
            context->RSSetState(replayRaster);
            draw();
        }
        ID3D11RenderTargetView* target = writesDepth ? glassRTV_ : colorLayer;
        setTargets(context, 1, &target, oldDSV, 0,
            D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        context->OMSetBlendState(writesDepth ? glassBlend_ :
            layerBlend_[(srcOne ? 1 : 0) | (dstOne ? 2 : 0)], nullptr, 0xffffffffu);
        context->OMSetDepthStencilState(replayDepth, stencilRef);
        context->RSSetState(replayRaster);
        draw();
        if (surface)
        {
            // Keep the actual material PS for alpha testing and SV_Depth.
            // A separate depth target records the nearest surface candidate.
            setTargets(context, 0, nullptr, surfaceDSV_, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->OMSetDepthStencilState(hazeDepthState_, 0);
            context->RSSetState(raster);
            draw();
        }
        // Keep nearest depth for depth-tested haze/glows, with the material
        // PS still bound so discarded sprite texels do not become blockers.
        if (!surface && depthTested && hazeDepthState_)
        {
            setTargets(context, 0, nullptr, hazeDSV_, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            context->OMSetDepthStencilState(hazeDepthState_, 0);
            context->RSSetState(raster);
            draw();
            ++hazeDraws_;
        }
        context->RSSetState(raster);
        context->OMSetDepthStencilState(depth, stencilRef);
        context->OMSetBlendState(blend, factors, sampleMask);
        UINT count = 0;
        for (UINT i = 0; i < 8; ++i) if (oldRTVs[i]) count = i + 1;
        setTargets(context, count, oldRTVs, oldDSV, 0,
            D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        if (surface) ++surfaceDraws_;
        if (writesDepth) ++glassDraws_; else ++draws_;
        if (!depthTested) ++untested_;
        cleanup();
    }

    // Before the shadow passes: world -= what the translucent draws added.
    bool Lift(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color, ID3D11ShaderResourceView* colorSRV,
        const TranslucentLayerConfig& cfg, CompileFn compile, ExecuteFn execute)
    {
        if (frame_ != frame || (!draws_ && !glassDraws_ && !glowDraws_)) return false;
        return Run(immediate, frame, color, colorSRV, cfg, compile, execute, true);
    }
    // After them: put it back.
    bool Restore(ID3D11DeviceContext* immediate, uint64_t frame,
        ID3D11Texture2D* color, ID3D11ShaderResourceView* colorSRV,
        const TranslucentLayerConfig& cfg, CompileFn compile, ExecuteFn execute)
    {
        if (liftedFrame_ != frame) return false;
        return Run(immediate, frame, color, colorSRV, cfg, compile, execute, false);
    }

private:
    struct alignas(16) Constants
    { UINT width, height, debugView, glass; float hazeFade, depthA, depthB, receiverGap; };

    static bool Targets(ID3D11RenderTargetView* rtv, ID3D11Texture2D* texture)
    {
        ID3D11Resource* r = nullptr;
        rtv->GetResource(&r);
        const bool same = r == texture;
        Drop(r);
        return same;
    }
    static const char* Source()
    {
        return R"TLY(
Texture2D<float4> Scene : register(t0);
Texture2D<float4> Layer : register(t1);
Texture2D<float4> Glass : register(t2);
Texture2D<float4> Lifted : register(t3);
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float4> LiftedOut : register(u1);
cbuffer LayerConstants : register(b0)
{ uint Width; uint Height; uint DebugView; uint UseGlass; float HazeFade; float DepthA; float DepthB; float ReceiverGap; };
// The world under the layer before the shadow passes (lift writes it,
// restore reads it).
RWTexture2D<float4> BaseOut : register(u2);
Texture2D<float4> Base : register(t4);
Texture2D<float4> SurfaceLayer : register(t5);
Texture2D<float> SurfaceDepth : register(t6);
Texture2D<float> ReceiverDepth : register(t7);
Texture2D<float> HazeDepth : register(t8);
// Take the layer out. Over a see-through pane that writes depth, the whole
// pixel is set aside, so no shadow is put on the pane.
[numthreads(8,8,1)]
void LiftCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;
    int3 p = int3(id.xy, 0);
    float4 c = Scene.Load(p);
    // Compare in view-space units, not hardware-depth units: a small decal
    // offset stays a decal at different distances and camera angles.
    float surfaceDepth = SurfaceDepth.Load(p);
    float receiverDepth = ReceiverDepth.Load(p);
    float separated = 1.0;
    if (ReceiverGap > 0.0 && surfaceDepth < 0.999999 && receiverDepth < 0.999999)
    {
        float surfaceZ = abs(DepthB / (surfaceDepth + DepthA));
        float receiverZ = abs(DepthB / (receiverDepth + DepthA));
        separated = smoothstep(ReceiverGap * 0.5, ReceiverGap * 1.5, receiverZ - surfaceZ);
    }
    float hazeVisible = 1.0;
    float hazeDepth = HazeDepth.Load(p);
    if (ReceiverGap > 0.0 && hazeDepth < 0.999999 && receiverDepth < 0.999999)
    {
        float hazeZ = abs(DepthB / (hazeDepth + DepthA));
        float receiverZ = abs(DepthB / (receiverDepth + DepthA));
        if (hazeZ > receiverZ + 0.01) hazeVisible = 0.0;
    }
    float4 surf = SurfaceLayer.Load(p);
    float3 added = min(max(Layer.Load(p).rgb * hazeVisible +
        surf.rgb * separated, 0.0), c.rgb);
    if (UseGlass != 0)
    {
        // Depth-writing glass hides the real receiver in SceneDepth, so any
        // shadow computed there would land on the glass itself: protect the
        // full pixel wherever it has coverage.
        float g = saturate(Glass.Load(p).a * separated * 4.0);
        // Read-only-depth surfaces (water, clear glass panes) leave the real
        // floor/wall in SceneDepth so shadows land under them; only protect
        // nearly-opaque parts (e.g. a printed logo on a glass door) where
        // background shadows must not bleed onto the opaque print.
        float opaqueSurface = smoothstep(0.85, 0.98, saturate(1.0 - surf.a)) * separated;
        added = lerp(added, c.rgb, max(g, opaqueSurface));
    }
    LiftedOut[id.xy] = float4(added, 1.0);
    BaseOut[id.xy] = float4(c.rgb - added, 1.0);
    Out[id.xy] = float4(c.rgb - added, c.a);
}
[numthreads(8,8,1)]
void RestoreCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;
    int3 p = int3(id.xy, 0);
    float4 c = Scene.Load(p);
    float3 added = Lifted.Load(p).rgb;
    // Haze in front of a shadow also lights it: give back part of what the
    // shadow passes took, by the haze's share of this pixel's light. Only
    // darkening is given back; light the passes added stays.
    if (HazeFade > 0.0)
    {
        float3 base = Base.Load(p).rgb;
        const float3 w = float3(0.2126, 0.7152, 0.0722);
        float haze = dot(added, w), under = dot(base, w);
        float fade = saturate(haze / max(haze + under, 1.0e-4) * HazeFade);
        c.rgb += max(base - c.rgb, 0.0) * fade;
    }
    float3 result = DebugView == 1 ? added : DebugView == 2 ? c.rgb : c.rgb + added;
    if (DebugView == 3)
    {
        // The haze/glass share of each pixel's light (white = all of it).
        const float3 lw = float3(0.2126, 0.7152, 0.0722);
        float hz = dot(added, lw), un = dot(Base.Load(p).rgb, lw);
        result = hz / max(hz + un, 1.0e-4);
    }
    if (DebugView == 4)
    {
        float d = SurfaceDepth.Load(p), r = ReceiverDepth.Load(p);
        bool valid = ReceiverGap > 0.0 && d < 0.999999 && r < 0.999999;
        float gap = valid ? abs(DepthB / (r + DepthA)) - abs(DepthB / (d + DepthA)) : 0.0;
        float3 surface = SurfaceLayer.Load(p).rgb;
        float3 haze = Layer.Load(p).rgb;
        float alpha = Glass.Load(p).a;
        result = c.rgb * 0.15;
        if (dot(abs(surface), 1.0.xxx) > 0.0001 || alpha > 0.001)
            result = !valid ? float3(1,1,0) :
                gap <= ReceiverGap ? float3(0,1,0) : float3(1,0,0);
        if (dot(abs(haze), 1.0.xxx) > 0.0001)
            result = float3(0,0.3,1);
    }
    Out[id.xy] = float4(saturate(result), c.a);
}
)TLY";
    }
    bool Ensure(ID3D11DeviceContext* context, ID3D11Texture2D* worldColor)
    {
        ID3D11Device* device = nullptr;
        context->GetDevice(&device);
        if (!device) return false;
        if (device != device_) { Release(); device_ = device; device = nullptr; }
        Drop(device);
        if (!glassBlend_)
        {
            for (UINT i = 0; i < 4; ++i)
            {
                D3D11_BLEND_DESC d{};
                auto& t = d.RenderTarget[0];
                t.BlendEnable = TRUE;
                t.SrcBlend = (i & 1) ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA;
                t.DestBlend = (i & 2) ? D3D11_BLEND_ONE : D3D11_BLEND_INV_SRC_ALPHA;
                t.BlendOp = D3D11_BLEND_OP_ADD;
                // Alpha: how much of what is behind still shows.
                t.SrcBlendAlpha = D3D11_BLEND_ZERO;
                t.DestBlendAlpha = (i & 2) ? D3D11_BLEND_ONE : D3D11_BLEND_INV_SRC_ALPHA;
                t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
                t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                if (FAILED(device_->CreateBlendState(&d, &layerBlend_[i]))) return false;
            }
            D3D11_BLEND_DESC g{};
            auto& t = g.RenderTarget[0];
            t.BlendEnable = TRUE;
            t.SrcBlend = D3D11_BLEND_ZERO; t.DestBlend = D3D11_BLEND_ONE;
            t.BlendOp = D3D11_BLEND_OP_ADD;
            t.SrcBlendAlpha = D3D11_BLEND_ONE; t.DestBlendAlpha = D3D11_BLEND_ONE;
            t.BlendOpAlpha = D3D11_BLEND_OP_MAX;
            t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
            if (FAILED(device_->CreateBlendState(&g, &glassBlend_))) return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        worldColor->GetDesc(&desc);
        if (layer_ && width_ == desc.Width && height_ == desc.Height) return true;
        DropImages();
        if (desc.SampleDesc.Count != 1) return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = desc.Width; td.Height = desc.Height;
        td.MipLevels = td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &layer_)) &&
            SUCCEEDED(device_->CreateRenderTargetView(layer_, nullptr, &layerRTV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(layer_, nullptr, &layerSRV_));
        if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &surface_)) &&
            SUCCEEDED(device_->CreateRenderTargetView(surface_, nullptr, &surfaceRTV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(surface_, nullptr, &surfaceSRV_));
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &glass_)) &&
            SUCCEEDED(device_->CreateRenderTargetView(glass_, nullptr, &glassRTV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(glass_, nullptr, &glassSRV_));
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &lifted_)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(lifted_, nullptr, &liftedUAV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(lifted_, nullptr, &liftedSRV_));
        if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &base_)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(base_, nullptr, &baseUAV_)) &&
            SUCCEEDED(device_->CreateShaderResourceView(base_, nullptr, &baseSRV_));
        // Nearest smoke/haze sprite depth (cleared to far each frame).
        {
            D3D11_TEXTURE2D_DESC hd = td;
            hd.Format = DXGI_FORMAT_R32_TYPELESS;
            hd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
            D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = DXGI_FORMAT_D32_FLOAT;
            dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R32_FLOAT;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&hd, nullptr, &surfaceDepth_)) &&
                SUCCEEDED(device_->CreateDepthStencilView(surfaceDepth_, &dv, &surfaceDSV_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(surfaceDepth_, &sv, &surfaceDepthSRV_));
            if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&hd, nullptr, &hazeDepth_)) &&
                SUCCEEDED(device_->CreateDepthStencilView(hazeDepth_, &dv, &hazeDSV_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(hazeDepth_, &sv, &hazeSRV_));
            if (ok && !hazeDepthState_)
            {
                D3D11_DEPTH_STENCIL_DESC ds{};
                ds.DepthEnable = TRUE;
                ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
                ds.DepthFunc = D3D11_COMPARISON_LESS;
                ok = SUCCEEDED(device_->CreateDepthStencilState(&ds, &hazeDepthState_));
            }
        }
        td.Format = desc.Format;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (ok) ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &output_)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(output_, nullptr, &outputUAV_));
        if (!ok) { DropImages(); error_ = "image allocation failed"; return false; }
        width_ = desc.Width; height_ = desc.Height;
        frame_ = liftedFrame_ = takenFrame_ = UINT64_MAX;
        return true;
    }
    // The game's depth state, read-only, with a strict test for drawn-over
    // layers (so a decal level with its surface does not count) and its
    // stencil test kept but never written.
    ID3D11DepthStencilState* DerivedDepth(ID3D11DepthStencilState* original,
        D3D11_DEPTH_STENCIL_DESC desc, bool glass)
    {
        auto& cache = glass ? glassDepth_ : layerDepth_;
        auto it = cache.find(original);
        if (it != cache.end()) return it->second;
        desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        if (!desc.DepthEnable) {}
        else if (!glass) desc.DepthFunc = D3D11_COMPARISON_LESS;
        else if (desc.DepthFunc == D3D11_COMPARISON_LESS)
            desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        desc.StencilWriteMask = 0;
        ID3D11DepthStencilState* state = nullptr;
        if (FAILED(device_->CreateDepthStencilState(&desc, &state))) return nullptr;
        if (original) original->AddRef();
        cache.emplace(original, state);
        return state;
    }
    ID3D11RasterizerState* PushedBack(ID3D11RasterizerState* original)
    {
        auto it = pushed_.find(original);
        if (it != pushed_.end()) return it->second;
        D3D11_RASTERIZER_DESC desc{};
        if (original) original->GetDesc(&desc);
        else { desc.FillMode = D3D11_FILL_SOLID; desc.CullMode = D3D11_CULL_BACK;
               desc.DepthClipEnable = TRUE; }
        // A replay must be behind the receiving surface, never retain a
        // negative game bias that pulls coplanar geometry toward the camera.
        desc.DepthBias = (std::max)(64, desc.DepthBias + 64);
        desc.SlopeScaledDepthBias = (std::max)(4.0f, desc.SlopeScaledDepthBias + 4.0f);
        desc.DepthBiasClamp = 0.0f;
        ID3D11RasterizerState* state = nullptr;
        if (FAILED(device_->CreateRasterizerState(&desc, &state))) return nullptr;
        if (original) original->AddRef();
        pushed_.emplace(original, state);
        return state;
    }
    bool Run(ID3D11DeviceContext* immediate, uint64_t frame, ID3D11Texture2D* color,
        ID3D11ShaderResourceView* colorSRV, const TranslucentLayerConfig& cfg,
        CompileFn compile, ExecuteFn execute, bool lift)
    {
        if (!immediate || !color || !colorSRV || !device_ || !outputUAV_)
        { error_ = "not ready"; return false; }
        if (!deferred_)
        {
            ID3DBlob* code = nullptr;
            bool ok = compile && SUCCEEDED(device_->CreateDeferredContext(0, &deferred_));
            const char* entries[2] = { "LiftCS", "RestoreCS" };
            ID3D11ComputeShader** targets[2] = { &liftCS_, &restoreCS_ };
            for (int i = 0; ok && i < 2; ++i)
            {
                ok = compile(device_, Source(), "TranslucentLayer", entries[i],
                    "cs_5_0", nullptr, &code) && code &&
                    SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(),
                        code->GetBufferSize(), nullptr, targets[i]));
                Drop(code);
            }
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = sizeof(Constants);
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (ok) ok = SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &constants_));
            if (!ok)
            {
                Drop(liftCS_); Drop(restoreCS_); Drop(constants_); Drop(deferred_);
                error_ = "shader setup failed";
                return false;
            }
        }
        ID3D11DeviceContext* dc = deferred_;
        dc->ClearState();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dc->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) ||
            !mapped.pData) { error_ = "constant map failed"; return false; }
        Constants c{ width_, height_, cfg.debugView,
            cfg.glass ? 1u : 0u,
            (std::max)(0.0f, cfg.hazeShadowFade), depthA_, depthB_,
            receiverDepth_ && std::abs(depthB_) > 0.000001f ? 0.03f : 0.0f };
        std::memcpy(mapped.pData, &c, sizeof(c));
        dc->Unmap(constants_, 0);
        dc->CSSetConstantBuffers(0, 1, &constants_);
        ID3D11ShaderResourceView* srv[9] = { colorSRV, layerSRV_, glassSRV_,
            lift ? nullptr : liftedSRV_, lift ? nullptr : baseSRV_,
            surfaceSRV_, surfaceDepthSRV_, receiverDepth_, hazeSRV_ };
        ID3D11UnorderedAccessView* uav[3] = { outputUAV_,
            lift ? liftedUAV_ : nullptr, lift ? baseUAV_ : nullptr };
        dc->CSSetShader(lift ? liftCS_ : restoreCS_, nullptr, 0);
        dc->CSSetShaderResources(0, 9, srv);
        dc->CSSetUnorderedAccessViews(0, 3, uav, nullptr);
        dc->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        ID3D11ShaderResourceView* noSRV[9]{};
        ID3D11UnorderedAccessView* noUAV[3]{};
        dc->CSSetShaderResources(0, 9, noSRV);
        dc->CSSetUnorderedAccessViews(0, 3, noUAV, nullptr);
        dc->CopyResource(color, output_);
        ID3D11CommandList* list = nullptr;
        if (FAILED(dc->FinishCommandList(FALSE, &list)) || !list)
        { Drop(list); error_ = "command list failed"; return false; }
        if (execute) execute(immediate, list, TRUE);
        else immediate->ExecuteCommandList(list, TRUE);
        list->Release();
        liftedFrame_ = lift ? frame : UINT64_MAX;
        if (lift) takenFrame_ = frame;
        error_ = "none";
        return true;
    }
    template<class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
    template<class K, class V> static void DropCache(std::unordered_map<K*, V*>& cache)
    {
        for (auto& item : cache)
        { if (item.first) item.first->Release(); if (item.second) item.second->Release(); }
        cache.clear();
    }
    void DropImages()
    {
        Drop(layerSRV_); Drop(layerRTV_); Drop(layer_);
        Drop(surfaceSRV_); Drop(surfaceRTV_); Drop(surface_);
        Drop(surfaceDepthSRV_); Drop(surfaceDSV_); Drop(surfaceDepth_);
        Drop(glassSRV_); Drop(glassRTV_); Drop(glass_);
        Drop(liftedSRV_); Drop(liftedUAV_); Drop(lifted_);
        Drop(baseSRV_); Drop(baseUAV_); Drop(base_);
        Drop(hazeSRV_); Drop(hazeDSV_); Drop(hazeDepth_);
        Drop(outputUAV_); Drop(output_);
        width_ = height_ = 0;
    }
    void Release()
    {
        DropImages();
        for (auto& b : layerBlend_) Drop(b);
        Drop(glassBlend_); Drop(hazeDepthState_);
        DropCache(layerDepth_); DropCache(glassDepth_); DropCache(pushed_);
        Drop(liftCS_); Drop(restoreCS_); Drop(constants_); Drop(deferred_);
        Drop(device_);
        frame_ = liftedFrame_ = UINT64_MAX;
    }

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11Texture2D* surface_ = nullptr;
    ID3D11RenderTargetView* surfaceRTV_ = nullptr;
    ID3D11ShaderResourceView* surfaceSRV_ = nullptr;
    ID3D11Texture2D* surfaceDepth_ = nullptr;
    ID3D11DepthStencilView* surfaceDSV_ = nullptr;
    ID3D11ShaderResourceView* surfaceDepthSRV_ = nullptr;
    ID3D11ShaderResourceView* receiverDepth_ = nullptr; // Borrowed, never released here.
    float depthA_ = 0.0f, depthB_ = 0.0f;
    ID3D11Texture2D* layer_ = nullptr;
    ID3D11RenderTargetView* layerRTV_ = nullptr;
    ID3D11ShaderResourceView* layerSRV_ = nullptr;
    ID3D11Texture2D* glass_ = nullptr;
    ID3D11RenderTargetView* glassRTV_ = nullptr;
    ID3D11ShaderResourceView* glassSRV_ = nullptr;
    ID3D11Texture2D* lifted_ = nullptr;
    ID3D11UnorderedAccessView* liftedUAV_ = nullptr;
    ID3D11ShaderResourceView* liftedSRV_ = nullptr;
    ID3D11Texture2D* base_ = nullptr;
    ID3D11UnorderedAccessView* baseUAV_ = nullptr;
    ID3D11ShaderResourceView* baseSRV_ = nullptr;
    ID3D11Texture2D* hazeDepth_ = nullptr;
    ID3D11DepthStencilView* hazeDSV_ = nullptr;
    ID3D11ShaderResourceView* hazeSRV_ = nullptr;
    ID3D11DepthStencilState* hazeDepthState_ = nullptr;
    ID3D11Texture2D* output_ = nullptr;
    ID3D11UnorderedAccessView* outputUAV_ = nullptr;
    ID3D11BlendState* layerBlend_[4]{};
    ID3D11BlendState* glassBlend_ = nullptr;
    std::unordered_map<ID3D11DepthStencilState*, ID3D11DepthStencilState*> layerDepth_, glassDepth_;
    std::unordered_map<ID3D11RasterizerState*, ID3D11RasterizerState*> pushed_;
    ID3D11ComputeShader* liftCS_ = nullptr;
    ID3D11ComputeShader* restoreCS_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    UINT width_ = 0, height_ = 0, draws_ = 0, surfaceDraws_ = 0, glassDraws_ = 0,
        untested_ = 0, glowDraws_ = 0, hazeDraws_ = 0;
    UINT rejected_[RejectCount]{}, rejectedShown_[RejectCount]{};
    uint64_t rejectFrame_ = UINT64_MAX;
    uint64_t frame_ = UINT64_MAX, liftedFrame_ = UINT64_MAX, takenFrame_ = UINT64_MAX;
    const char* error_ = "not initialized";
};
