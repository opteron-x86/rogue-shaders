# Native lighting in Radiance Cascades GI

## Remembering interior lighting

The native preset can reuse light from a wall just after it leaves the screen. In **Lighting → Radiance Cascades GI**, turn on **Remember Interior Lighting**. Existing presets that omit `EnableInteriorCache` keep the full cascade path.

The reference configuration uses four cascades with two near levels, 4 px probe spacing, ten steps, AO power 1, glossy GI off and zero extra bounces. In **Show Advanced Options**, **Remembered Light Weight** controls the maximum share of environment light a remembered surface can replace. Start at 65%. At zero the renderer returns to the full path. **Interior Environment Fallback** still controls light from the cubemap or the room’s ambient lighting when the cache has no match.

## What to look for

1. Stand in a small room near a lit, colored wall. Hold the view steady, then turn toward the opposing wall. Watch for a brief, softly fading color contribution. Compare with the switch off using the same exposure.
2. Strafe past a doorway, turn back quickly, and let an actor cross the view. Look for light shining through the frame, streaks from moving objects and pulsing AO. Try another room through a loading door and confirm that the previous room’s color disappears.
3. In **Debug**, check that the cache becomes active indoors. At the reference settings the viewer shows two spatial levels. The other two contribute through a compact environment table. Outdoors the ordinary sky, Skylighting and Dynamic LOD paths remain available.

## How it works

Each 32-unit world cell can retain one surface plane and its pre-exposure-corrected radiance. The GPU maps a 64 × 64 × 32 region around the camera into a 4 MiB buffer. Each thread owns a unique slot. Full signed coordinates distinguish cells that wrap to the same address. The cache takes visible lighting before GI feedback. It trims isolated bright and dark texels using nearby samples with matching depth and normals. Sky, first-person geometry, mismatched motion and back-facing samples are excluded.

The terminal indoor environment has no spatially varying world geometry in the reference path. The new path averages the same outermost directions once per terminal near direction, using at most 4 KiB for the table. A fully open near interval can then trace up to 14 cells past the screen boundary within a 224-unit radius. The receiver normal, visible depth, first intersected cached plane, source direction, range and age limit how much remembered light replaces the environment. The merge preserves the traced transmittance. Remembered surfaces do not cast additional AO.

The cache starts empty after a room change, camera cut, skipped frame, lightning event, loading screen, history reset or relevant sampling change. It requires a known interior cell, depth, motion and normals. If the optional shaders or buffers are unavailable, the renderer uses the full cascade path. DX12 can still run the near trace. Capture and merge use DX11 on either backend.

This is a short memory of observed surfaces. It cannot illuminate from geometry that has never been seen. It can miss thin objects and changing off-screen lights. A sample starts fading after 0.7 seconds and expires at 1.8 seconds. The last screen-space level now sees the directional environment directly, so silhouettes can differ slightly from the coarse depth-gated path even when the cache is empty.

## Reproducing the checks

- Build [the CPU checks](../tests/RadianceCascades.cpp) with a C++20 compiler. They exercise world-proxy selection, frame and room discontinuities, cache switches and camera cuts.
- Build [the standalone D3D11 checks](../tests/RadianceCascadesD3D11.cpp) with the command in the file header. Run from an assembled `Shaders` directory. The default run includes the previous regression tests and cached doorway pans. Pass `--interior` for the short turn and rejection suite, or `--benchmark` for GPU timestamps.
- The 180° turn test uses a red surface at world Z = −72 and a receiver at +64. With both depth conventions, the tested red channel rose from 0.260 to 0.740, faded to 0.500 at 1.25 seconds and returned to baseline at expiry. Tests cover dynamic cubemaps, isolated highlights, exposure changes, moving surfaces, visible and remembered blockers, negative cell coordinates, grid wrap and clock wrap. Across all nine cascade and near-count combinations the maximum measured channel difference between the compact angular average and the full directional reference was 0.00031.

### Synthetic GPU comparison

The following numbers cover only the stages that change. The reference traces the outermost level, reduces and merges the empty interval, then reduces and merges the terminal near interval. The native path captures surfaces, integrates the environment and merges the same open near interval. Both paths use uniform ambient lighting and a flat receiver filling the screen. The test excludes the common near traces, GI resolve, post processing, game simulation and presentation.

| Receiver distance in game units | Full path | Native interior path |
| ---: | ---: | ---: |
| 64 | 0.370 ms | 0.110 ms |
| 240 | 0.389 ms | 0.106 ms |
| 900 | 0.386 ms | 0.066 ms |

Measured on an RX 7900 XTX at 2560 × 1440 under DXVK 3.1.1 and RADV 26.3.1. Each run warmed both paths, alternated 11 batches of 24 iterations per path and took the median GPU timestamp interval per iteration. The table reports the median across three runs. Measure full-frame performance in Skyrim separately. The relevant profiler entries are `Capture Interior` and `Merge Interior` under `RadianceCascadesGI`.

## Exterior tracing with Dynamic LOD

On DX11, each far-field ray checks its local list of up to 48 world proxies. The shader now fetches four entries together and tests their spheres independently over the original ray interval. It selects the nearest hit in the original list order, including when two objects are the same distance away. The last one to three entries use the existing scalar loop. Near-field continuations and direct lists also use that loop. Ray counts, terrain samples, skylighting, AO and shadow settings stay unchanged. The optimization needs no additional buffers or settings.

Run [the D3D11 checks](../tests/RadianceCascadesD3D11.cpp) with `--exterior` for a comparison against the scalar shader. The test exercises all list lengths from 0 through 48, coincident lights with different colors, terrain, both depth conventions and four jitter phases. At 393 × 215 it compares 1,462,272 rays across two scenes. The tests require exact agreement in the RGBA16F radiance and transmittance atlas and the R32F probe depth.

Use `--exterior-benchmark` for a timed comparison at 2560 × 1440. Both scenes use four cascades, two near levels, 4 px probe spacing, ten steps and a synthetic terrain heightfield. The dense scene fills the viewport. The sparse scene includes open sky. A tile exceeding capacity still keeps the same 48 candidates in both paths.

| Synthetic scene | Trace pass | Scalar | Grouped |
| --- | --- | ---: | ---: |
| 4,096 proxies, 263 tiles over capacity | C2 | 0.4774 ms | 0.3545 ms |
| 4,096 proxies, 263 tiles over capacity | C3 | 0.6208 ms | 0.4906 ms |
| 52 proxies, 3 tiles over capacity | C2 | 0.2075 ms | 0.1719 ms |
| 52 proxies, 3 tiles over capacity | C3 | 0.3266 ms | 0.2900 ms |

Each row reports the median of three runs on the same RX 7900 XTX and driver stack as the interior comparison. After warmup, both shaders traced the same sequence of jitter phases in alternating batches of 24 dispatches. Each run measured 11 batches per shader and checked 14,745,600 rays for equality before timing. The two trace passes together saved 0.2531 ms in the dense scene and 0.0722 ms in the sparse scene. Actual frame timing also depends on camera position, sky coverage, grid occupancy and the rest of the render pipeline.
