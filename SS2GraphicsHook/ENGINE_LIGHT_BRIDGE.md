# Engine world lights for mutant shadows

## What the historical Dark Engine source establishes

- `OBJLIGHT.H` declares `add_object_light`, `add_object_spotlight`, `add_dynamic_light`, and `setup_object_lighting`; the old implementation reserves up to 768 static and 32 dynamic light slots.
- `OBJLIGHT.C` stores world positions, brightness, range and spotlight parameters in `light_data`. `setup_object_lighting` gets the actor position from `ObjPosGet`, looks up the portal cell's `light_indices`, checks cached visibility and range/cone, includes visible dynamic lights, then calls `ml_multi_set_lights_for_object`.
- `MLIGHT.C` ranks those lights by brightness divided by distance to the object, explicitly uses at most eight, and converts surplus contribution into ambient. Its near/far approximations are for shading an object and should not be interpreted as actual light positions for casting shadows.
- `blame_object_lighting` in `OBJLIGHT.C` is a useful diagnostic model: it reports contributor value, index and world position.

These are historical Thief 2/Dark Engine sources, **not verified KEX remaster memory layouts or function addresses**. The known KEX mutant pixel shader does not bind the world shader's light array, and the captured world shader t2 buffer was zero. No guessed memory address is used here.

## Hook interface added

`ContextHookExports.h` declares:

```cpp
extern "C" __declspec(dllexport) BOOL STDMETHODCALLTYPE SS2ShadowSubmitWorldLight(
    uint32_t lightId, const float position[3], float brightness, float range);
```

A verified engine-side adapter calls this on the render thread before the world-to-post handoff, once for each of at most eight lights affecting visible dynamic actors. Use the engine's cell/portal visibility, spotlight cone, and per-object ranking; submit actual fixture world positions, not `MLIGHT.C`'s far-light approximation. Keep `lightId` stable across frames, use world coordinates compatible with the captured view/projection, and provide positive finite brightness and range in those world units. Repeat an ID within a frame to update it. The hook automatically clears stale lights at the next frame. A return value of `FALSE` means invalid input or the eight-light limit was reached.

If the engine supplies a zero/unbounded radius, choose a bounded shadow influence based on the actual fixture or mission data before calling. A spotlight also needs to be excluded by the adapter when the mutant is outside its cone. The old engine source provides these tests, but KEX equivalence must be verified.

The shader reconstructs each receiving pixel's world position from scene depth. Among the submitted lights within range, it picks one using brightness, distance, and range attenuation, and traces the actor mask along the **receiver-to-light** ray. This avoids multiplying shadows from every fixture and uses point-light perspective. The viewmodel depth rejection and original scene color path remain in place. When there is no engine feed, the existing `[MutantShadows]` fixed direction still applies. `SS2GraphicsHook` logging, when enabled, reports `EngineLights=N` on composited frames.

## Required KEX validation

Find the KEX equivalent of `setup_object_lighting`, `add_object_light`, or the mission light loader. Verify the light structure, world coordinate units, source IDs, ranges, and whether the selected light can see the mutant. Call the export using the engine-side values at that point. The DX11 hook by itself cannot access the CPU list merely because the original Dark Engine code describes it.

This is a source overlay; copy changed files into the Visual Studio project. It has not been compiled against the user's Windows/KEX build here.
