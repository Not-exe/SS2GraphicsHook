# Screen-space ray-traced GI

Replace ScreenSpaceGI.h and ContextHook.cpp together. The ContextHook source is based on the offscreen-pose-probe version, including the preceding floor-separation integration. The unchanged ActorOffscreenPoseProbe.h is included so that diagnostic remains available. Keep the floor-separation MutantScreenShadows.h and your other existing supporting files. Merge ScreenSpaceGI.ini into the existing section, rebuild the Windows x64 DLL, and restart.

If you merged muzzle-flash or other local changes, merge ContextHook.patch instead of replacing the entire ContextHook file. This patch changes only the GI settings loader and GI handoff call. Existing actor profiles and the offscreen diagnostic settings do not need to change.

## Controls

- Rays: 1–64 ray directions per half-resolution GI pixel on every bounce. More rays reduce directional sampling noise.
- Bounces: 1–8 indirect transport passes, including the first bounce. Later passes trace visible depth again and sample the preceding indirect order. They do not re-add the original scene radiance as another direct source. This is screen-space multi-bounce transport, not a recursive full-scene path tracer.
- Steps: 4–128 perspective-correct screen traversal samples per ray, plus five refinement samples for a candidate hit. Longer projected rays with too few steps can miss thin geometry.
- MaxDistance: 0.25–32 view-space/world-scale units of ray travel per bounce. A larger range may require more steps.
- BounceDecay: throughput on each additional bounce; zero skips additional passes. Default 0.5 bounds the added indirect energy.
- Strength: final indirect contribution. The supplied starting value is 0.35.
- Thickness: accepted depth slab at a refined intersection. Large values can leak through depth discontinuities; very small values can miss surfaces.
- NormalBias: offsets the ray origin to reduce self-intersections; too much can skip close contact lighting.
- MaxRadiance: clamps radiance sampled at each hit.

Start with Rays=8, Bounces=2, Steps=48. Compare Bounces=1 and 2 before increasing the count. Work scales roughly with Rays × Steps × Bounces at half resolution; maximum settings are expensive. Additional bounces can be subtle or absent if rays miss visible surfaces or the prior bounce is dark.

Existing INI values override new defaults. Explicitly replace your old Rays/Steps entries with the supplied settings; leaving Steps=8 can still undersample long rays.

## Changes

The previous implementation already marched a few depth rays. This update replaces uniform world-distance stepping and wide crossing tolerance with homogeneous segment clipping, screen-space stepping, perspective-correct position interpolation, axial-depth comparisons, and five-step crossing refinement. The hit must lie within Thickness; it no longer accepts an entire coarse step as a surface.

Cosine-weighted hemisphere sampling uses a rotated golden-angle distribution. Receiver cosine is accounted for in that distribution. The previous extra cosine and distance-squared attenuation are removed, which were suppressing indirect light. A hit must face the incoming ray. Depth reconstruction and projection use the current viewport jitter, matching the DLSS world-depth path.

The half-resolution transport buffers retain their separate read/write images, with explicit unbinding between passes. The single-bounce path still avoids allocating the extra accumulator images. The depth debug view still skips trace dispatches. No temporal GI history is added; fixed per-pixel sampling avoids temporal random noise but may show spatial grain.

## Debugging

DebugView=4 displays the indirect contribution by itself. DebugView=3 shows accepted-hit fraction: green indicates hits, red indicates misses. DebugView=1 boosts indirect lighting and adds green/magenta hit indicators. DebugView=2 displays depth. Restore DebugView=0 for gameplay. Restart after edits.

Choose a corner with a brightly lit colored surface nearby, keeping both surfaces visible. First verify hits with view 3, then inspect the indirect contribution with view 4. More bounces cannot recover a surface that never enters the depth buffer.

## Scope and validation

This traces the existing visible depth buffer; it is not hardware/DXR ray tracing. Hidden and offscreen surfaces cannot contribute. Scene color supplies outgoing radiance, and there is no separate material albedo/BRDF buffer, so transport and energy are approximations. The RGBA8 scene limits dynamic range. Transparent surfaces do not provide separate depth layers; GI may affect already-composited transparency/fog at the existing final world handoff. The first-person layer remains on its existing separate path.

The actual C++ GI header passed the mocked D3D11 resource/recording harness under g++ AddressSanitizer and UndefinedBehaviorSanitizer. Cases cover one/multiple bounces, limits on rays/steps/bounces, jitter upload offsets, texture reuse/resizing, zero/NaN decay, depth debug skipping, buffer-map failure recovery, and SRV/UAV alias checks. The HLSL source remains below the MSVC string-literal size limit.

No Windows project build, HLSL compilation, or GPU rendering was available here. In-game appearance and GPU cost still need verification.
