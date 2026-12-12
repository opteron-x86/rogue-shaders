# Lumina Weather with Radiance Cascades GI

Phase 3 adds indirect light to the [Lumina Weather](lumina-weather.md) comparison. Keep the same save, NAT.CS III weather records, Lumina local shadows, OpenDRT, Sky Sync and display settings. The nine weather families still adjust the camera. They have no authored GI overrides yet, so a weather transition tests how RC GI responds to the scene lighting.

## First run

With Skyrim closed, enable one Rogue Shaders base package in **Benchmark 1**. The Phase 3 archive selects `Benchmark-1-RCGI` and includes its initial settings. Phase 2 selects `Benchmark-1-Weather` and has GI off. Keep both settings directories when switching. To roll back, close Skyrim, disable any Phase 3 overrides and **Rogue Shaders - Lumina Phase 3**, then enable **Rogue Shaders - Lumina Phase 2** at the same priority.

1. Check **Scene Manager → Debug → Weather**. With the Benchmark 1 plugins, expect 9 families, 72 exterior forms and 0 window forms. Leave Effects 11, Screen Space GI, Ray Traced GI, Neural Radiance Cache and vanilla SSAO off.
2. Check **Radiance Cascades GI → Active Trace Backend** for DX11. After the first successful dispatch, look for `[RadianceCascadesGI] DX11` and `reduced merge` in the log. The staged setup uses four cascades, two near, 8 px spacing, six steps, AO power 0.24, temporal blend 0.85 and bilateral filtering. The **Performance** button resets the blend to 0.90.
3. Keep extra bounces at zero and glossy GI off for the first comparison. The deferred shader still gets low-frequency specular light from the spherical harmonics. Glossy mode adds only the high-frequency remainder. Skylighting and the Dynamic LOD world proxy are requested when available. Sealed rooms and hidden skies skip the outdoor proxy.
4. Let shaders finish compiling. Match field of view, active resolution, time, exposure and camera position. Compare GI off and on in the same build first. Hold exposure fixed for the light comparison, then repeat with adaptation. Give history time to settle after each switch.

## Testing camera motion on Phase 3

For the original Phase 3 package, enable **Rogue Shaders - RC GI Motion Fix** at a higher MO2 priority than **Rogue Shaders - Lumina Phase 3**. Keep Phase 3 enabled. The override contains three shader files and the feature INI. Check for `RadianceCascadesGI.ini 0-4-1 successfully loaded` in `CommunityShaders.log`. Disable just the override between launches to repeat the test on `0-4-0`. A fresh package built with `0-4-1` already includes the changes.

1. Stand facing the wood beside a Whiterun doorway. Turn slowly across the trim, reverse direction, then stop. Repeat with a quick turn. Watch the same patch of wood for alternating bright and dark frames.
2. Strafe past the doorpost and let a character cross the view. Check the newly visible wall for a lingering shadow or light trail. Repeat indoors under a steady light.
3. Keep the probe spacing and ray steps fixed between versions. Compare 7 px with four steps first if reproducing the capture, then repeat at 8 px with six steps. Keep extra bounces off until the single-bounce comparison is complete. Check the log for the active values after each launch.

The camera-motion test preserves history when the depth, normal and motion vector agree with a fixed surface. Independently moving objects and sudden changes in occlusion receive less history. The filter shares a 10 × 10 neighborhood across each 8 × 8 tile. The resolve pass uses a bilinear sample with an optional corner correction for depth-weighted interpolation. Measure both passes on the target GPU.

## In-game checks

| View or movement | What to check |
| --- | --- |
| Whiterun gate at noon, then low sun | Compare stone, grass and faces. Watch for tint changes on rotating the view and light leaking through silhouettes. |
| Clear to storm, then wet clearing | Use the [same transition](lumina-weather.md#first-pass-camera-values) as Phase 2. Look for a bright trail after a flash, sudden steps in ordinary fades and colored halos on wet stone. |
| Bannered Mare hearth, quick turn away and back | Check warm bounce on plaster, moving hands and occlusion at the doorway. A single bounce can lose an off-screen source. Watch for a persistent bright imprint. |
| Dragonsreach windows at dusk, then a sealed tomb | Check the window frame, dark corners and the change of room. Outdoor proxy light should disappear indoors. |
| Map, load, then a change of render resolution | Look for stale pixels, streaks and unexpected flashes. New views should start with fresh history. |

In **Radiance Cascades GI → Debug**, check the active world proxy and the count of tiles exceeding 48 objects. Compare one change at a time. **Compare with direct 16-tap merge** also restores tracing of empty intermediate intervals. **Compare with first 48 proxies** bypasses spatial selection. Both switches last for the session. Close **Inspect merged cascade** before timing and allow a few frames for the debug copy to stop.

For each view, record three warm runs. Compare median and p95 GPU times for the whole frame and the `RadianceCascadesGI` passes. Include `PrepareRadiance`, each `Trace Cn`, `Reduce Cn` and `Merge Cn`, then `ResolveGI` and `BilateralFilter`. Compare the sum of reduction and merge work with the direct path. The optional DX12 experiment times both copy directions separately. `DX12 trace + sync Cn` includes synchronization. Active world proxies keep tracing on DX11.

## Scene tuning

Weather and time of day can blend `GIStrength`, `GISaturation`, `AOPower`, `SpecularStrength`, `SkyRadianceWeight`, `SkylightingWeight` and `WorldProxyWeight`. Locations can change the first four and `InteriorFallbackWeight`. Use Scene Manager for individual edits. The current family manifest targets post processing. Keep probe layout, backend, filtering and feedback global.

Setting GI strength to zero removes incoming light from the screen, sky, room fallback and world proxies. AO has its own power control. Disable the entire feature for the GI-off reference. Ordinary weather blends retain history. A flash, load, room or worldspace change, missed frame, incompatible render layout or camera cut invalidates it.

## Offline reference

At 2560 × 1440, these are logical DX11 texture sizes before driver alignment. All three rows assume RC GI enabled with glossy off. The live Phase 2 comparison starts with RC GI disabled.

| Configuration | RC GI textures | Trace texels with proxies | Maximum near march iterations |
| --- | ---: | ---: | ---: |
| Previous Performance, 6 px and 8 steps | 291.6 MiB | 6,585,600 | 26,265,600 |
| Previous code, 8 px and 6 steps | 269.4 MiB | 3,706,880 | 11,059,200 |
| Phase 3, 8 px and 6 steps | 186.5 MiB | 3,706,880 | 11,059,200 |

The estimate includes the radiance pyramid, history, output textures, depth grids and cascade atlases. The spatial index adds 214,252 bytes when allocated. Without a world proxy, the four-cascade path can skip tracing C2 and trace 2,785,280 texels. The reduction pass trades extra dispatches and 696,320 stores for a decrease from 44.24 million to 13.84 million maximum far color reads at 8 px. Early exits and caching affect actual cost.

Run these from the repository root, then run the D3D11 executable from the assembled `Shaders` directory. The second command uses a Visual Studio developer prompt.

```sh
c++ -std=c++20 -O2 tests/RadianceCascades.cpp -o build/test-rcgi && build/test-rcgi
cl /std:c++20 /EHsc tests/RadianceCascadesD3D11.cpp d3d11.lib d3dcompiler.lib dxguid.lib
```

The D3D11 test on DXVK with CPU Vulkan rendering compared 278,368 synthetic merge pixels. Maximum radiance error was 0.00390625 and maximum transmittance error was 0.0004883. Uniform white reconstructed to 0.99921–0.99998 across 4,225 normals. The tests also cover warm light, isolated red directions, history rejection, proxy ordering, sky and room strength, odd sizes and feedback. The screen-edge tests check the handoff to world-space rays at eight jitter phases with standard and reversed depth. Hardware frame time and the final image still need the in-game checks above.

The motion tests track the same wall pixels through a turn and reversal in a synthetic room and an exterior with terrain and two proxy objects. They check both average illumination and frame-to-frame change. Separate tests cover disocclusion, object motion, sudden shadow changes, partial tiles and a 1 × 1 viewport. The resolve comparison checks 286,104 pixels against the four-load reference, including glossy lighting and padded atlas edges.
