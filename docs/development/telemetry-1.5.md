# Rogue Shaders 1.5 frame measurements

The first target for hitch reduction is the deferred composite shader. For sustained GPU load, start with Radiance Cascades GI, native FSR antialiasing and distant objects. Avoid reducing the local shadow cache resolution for speed on this system.

## Capture conditions

- Ryzen 9 7950X3D, Radeon RX 7900 XTX, RADV, Proton and DXVK at 2560 × 1440 on a private display. Frame generation and the test harness frame cap were off.
- Isolated Benchmark 1 copy with 133 active plugin entries, the Rogue Lux preset, Lux, Embers XD and selected JK’s interiors. The game used the local tracing build based on preview source `5650e43b0`. Developer Mode and the shader content store were on. Timings apply to this build and profile. Windows drivers and optimized release shaders need their own measurements.
- GI used four cascades, two near-field cascades, 4 px spacing, ten steps, AO power 1 and no glossy specular. Stream LOD targeted 60 FPS. Hearth smoke was off.
- For the road, start in Riverwood facing 81° at 11 am, force clear weather (81A), freeze the clock and turn off detection and combat AI. Travel through the village and across the bridge, descend the switchbacks, turn west by Honningbrew, pass the stables and follow the approach to Whiterun’s main gate. The controller used movement keys and mouse turns with feedback from the player position. The route had 63 targets and covered about 77,200 game units without a cell jump. At the gate, the destination weather record varied between runs. All five readings still showed SkyrimClear as the outgoing weather with a 0% transition. The game ran at normal locomotion speed. The field of view was 82°.
- Seasons of Skyrim selected summer or winter, including nearby seasonal assets. Generated seasonal LOD swaps were disabled. The additional 5 pm winter walk used SkyrimStormSnow. The indoor routes and separate city walk used controlled starts between walks. Screenshots, commands, loads, setting changes and the first partial attempts were outside the timed routes.

## Moving through Skyrim

| Walk | Frames | FPS | Mean ms | Median ms | p99 ms | Worst ms | Over 33.33 ms | Mean draws |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Summer, 4 px | 12,851 | 58.7 | 17.03 | 17.07 | 20.54 | 25.91 | 0 | 6,908 |
| Summer, intervals only | 12,892 | 58.8 | 17.00 | 16.98 | 20.59 | 23.37 | 0 | — |
| Summer, 6 px | 13,752 | 62.9 | 15.89 | 15.92 | 19.48 | 23.55 | 0 | 6,964 |
| Summer, 4 px repeat | 12,844 | 58.7 | 17.05 | 17.08 | 20.65 | 23.16 | 0 | 6,936 |
| Winter, 4 px | 12,165 | 55.6 | 17.98 | 17.92 | 21.13 | 24.35 | 0 | 6,515 |
| Winter storm to bridge | 3,493 | 55.6 | 17.98 | 17.86 | 20.85 | 22.85 | 0 | 6,949 |
| Whiterun street, 10 pm | 1,093 | 70.3 | 14.22 | 14.40 | 17.30 | 19.87 | 0 | 7,989 |
| Bannered Mare, 1 pm | 734 | 83.8 | 11.93 | 11.52 | 15.09 | 18.81 | 0 | 11,384 |
| Bannered Mare, late | 861 | 95.8 | 10.44 | 10.14 | 16.22 | 23.04 | 0 | 9,304 |
| Temple of Kynareth | 874 | 86.7 | 11.54 | 11.49 | 13.05 | 13.79 | 0 | 3,104 |
| Dragonsreach, 1 pm | 1,317 | 79.0 | 12.66 | 12.85 | 14.78 | 17.63 | 0 | 7,833 |
| Dragonsreach, midnight | 1,148 | 82.0 | 12.19 | 12.61 | 14.71 | 17.35 | 0 | 6,680 |

Every complete road run has some camera and NPC variation. The times are end-of-frame intervals. GPU pass timestamps and CPU submission times overlap each other and Present. Their sum cannot reconstruct total frame time. Full instrumentation counts immediate-context draws including indirect calls that produce no geometry. The interval-only control still writes the frame record and allows the ordinary profiler used by adaptive LOD.

The first full summer run averaged 17.034 ms. The interval-only run averaged 17.000 ms with a p99 of 20.59 ms. Their 0.034 ms mean difference includes route variation. This comparison cannot establish the cost of tracing on a CPU-limited system.

The two full reference runs differed by 0.013 ms on average. Against their mean the 6 px route saved 1.148 ms per frame and 0.934 ms in the GI timer. The 6 px trace spent less time tracing all four cascades. Resolve and bilateral filtering changed little. The two reference walks bracket the 6 px run. The 6 px setting had one full run.

| Part of route | 4 px | 6 px | 4 px repeat | Saved | Baseline drift | GI GPU saved | 6 px p99 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Complete | 17.03 | 15.89 | 17.05 | 1.15 | 0.01 | 0.93 | 19.48 |
| Village | 17.19 | 16.02 | 17.15 | 1.15 | 0.03 | 0.99 | 18.80 |
| Bridge | 16.78 | 15.65 | 16.77 | 1.13 | 0.01 | 0.99 | 18.62 |
| Switchbacks | 17.10 | 15.95 | 17.04 | 1.12 | 0.06 | 1.01 | 18.05 |
| Descent | 17.41 | 16.20 | 17.45 | 1.23 | 0.03 | 0.97 | 19.14 |
| Fields | 18.02 | 16.95 | 18.07 | 1.09 | 0.05 | 0.81 | 19.94 |
| Gate | 15.47 | 14.35 | 15.53 | 1.15 | 0.06 | 0.91 | 16.57 |

## Long frames

The initial interrupted trip produced 286.5 and 290.1 ms frames near Riverwood at XY (21170, -45467) and (22607, -44059). CPU and GPU activity fell, and the queued shader counters stayed clear. The system samples were too coarse to identify a cause. The original timer pool overflowed during parts of that trip. Exclude its pass data. Across all five complete road runs, the separate blizzard walk and the shorter shader warm-up run, the worst frame within 500 game units of either coordinate was 22.98 ms.

For the controlled replay, I removed the two matching compiled variants from the isolated cache and left the rest intact. Setting changes and first loads have their own timings.

| Event | Longest frame | Direct compiler time on render thread | Repeat with cache |
| --- | ---: | ---: | ---: |
| Switch off screen space reflections outside | 16,042 ms | 16,000 ms | 39 ms |
| Enter the Bannered Mare | 13,729 ms | 12,307 ms | 1,596 ms |

Both calls compiled `DeferredCompositeCS.hlsl`. The same stall can occur while the normal shader queue reports no work. In the preview, `Deferred::DeferredPasses` gets the shader before starting the DeferredComposite timer. The synchronous `Util::CompileShader` call on a content-store miss therefore sits outside the named pass. The cached entry still includes loading the cell. The table measures the longest interval during each operation, excluding the automation wait.

The [background compilation experiment](https://github.com/opteron-x86/rogue-shaders/tree/perf/deferred-prewarm) queues the opposite cell type after the active composite first succeeds. I removed the same interior cache entry again. The worker took 14,052 ms while Riverwood continued rendering. During that interval, 702 complete frame intervals fit inside the compiler window, including 25 over 33.33 ms during startup. The first Bannered Mare transition peaked at 1,687 ms. The cell spawn point differed between attempts. All non-debug shader chunks matched the earlier compiled binary. These are individual cold-cache observations. They do not predict the load time of other cells.

The change retains synchronous compilation when the active variant is missing, including a first switch to an uncached reflections setting. Entering a new cell before the worker finishes can also start a duplicate compile. Before merging, exercise immediate transitions and repeated cache resets on Windows and test both directions. A shared in-flight request could avoid duplicate work.

I also switched reflections off and back on 0.82 seconds apart with an alternate variant pending. The worker finished the old variant after 13.07 s, the settings still reported reflections on, and a subsequent inn visit did not trigger a render-thread compile. The trace confirms the order of events. I did not inspect individual GPU bindings.

There was still a 355 ms interval during the off switch. The main thread spent almost none of it running and most samples showed a futex wait. The timing alone cannot distinguish a driver stall from another wait. The experiment addresses the first cell transition. It does not resolve all hitches.

## Feature costs

The table shows mean milliseconds per complete frame over the first summer walk. It counts inactive frames as zero. Effects inside shared shaders do not necessarily have their own timer.

| Scope | GPU mean | GPU p95 | CPU mean | CPU p95 | Draws | Dispatches | Active frames |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| RadianceCascadesGI | 2.484 | 2.770 | 0.007 | 0.010 | 0.0 | 13.0 | 12,851 |
| Upscaling | 2.333 | 2.401 | 0.050 | 0.071 | 0.0 | 1.0 | 12,851 |
| StreamLOD | 2.056 | 4.041 | 1.258 | 1.588 | 2124.2 | 12.1 | 12,851 |
| GrassOptimizations | 0.830 | 1.997 | 0.045 | 0.079 | 63.9 | 1.0 | 12,851 |
| DeferredComposite | 0.444 | 0.517 | 0.000 | 0.001 | 0.0 | 1.0 | 12,851 |
| PostProcessing | 0.424 | 0.440 | 0.013 | 0.019 | 16.0 | 11.0 | 12,851 |
| TerrainBlending | 0.373 | 0.641 | 0.074 | 0.116 | 25.5 | 1.0 | 12,851 |
| Skylighting | 0.212 | 0.329 | 0.213 | 0.530 | 399.3 | 1.0 | 12,851 |
| ScreenSpaceReflections | 0.179 | 0.252 | 0.001 | 0.002 | 0.0 | 3.0 | 12,851 |
| ScreenSpaceShadows | 0.113 | 0.133 | 0.001 | 0.001 | 0.0 | 1.8 | 12,851 |
| HiZPyramid | 0.073 | 0.095 | 0.006 | 0.008 | 0.0 | 8.0 | 12,851 |
| DynamicCubemaps | 0.058 | 0.106 | 0.003 | 0.007 | 0.0 | 6.7 | 12,851 |
| CloudShadows | 0.047 | 0.062 | 0.008 | 0.012 | 0.0 | 0.0 | 12,851 |
| LightLimitFix | 0.037 | 0.047 | 0.001 | 0.001 | 0.0 | 2.0 | 12,851 |
| VolumetricShadows | 0.034 | 0.039 | 0.001 | 0.001 | 0.0 | 6.0 | 12,851 |
| TreeWind | 0.013 | 0.018 | 0.001 | 0.001 | 0.0 | 1.0 | 12,851 |
| SparseVolumetrics | 0.012 | 0.035 | 0.002 | 0.004 | 0.7 | 0.6 | 11,111 |
| WaterEffects | 0.009 | 0.013 | 0.000 | 0.001 | 0.0 | 2.0 | 12,851 |
| SubsurfaceScattering | 0.006 | 0.025 | 0.000 | 0.000 | 0.0 | 0.6 | 7,594 |
| TerrainShadows | 0.006 | 0.006 | 0.000 | 0.001 | 0.0 | 1.0 | 12,851 |
| CapsuleShadows | 0.004 | 0.017 | 0.000 | 0.001 | 0.0 | 0.7 | 9,023 |
| ImageBasedLighting | 0.003 | 0.008 | 0.000 | 0.000 | 0.0 | 1.0 | 12,851 |
| SnowDeformation | 0.003 | 0.012 | 0.000 | 0.001 | 0.0 | 0.3 | 4,442 |
| GrassCollision | 0.001 | 0.008 | 0.000 | 0.000 | 0.0 | 1.0 | 12,851 |

Summer averaged 99% GPU usage and 3.38 CPU cores in the game process, with about half a core on the main thread. Mean draw count was 6,908. Winter issued fewer draws at 6,515 but averaged 17.98 ms. The terrain drawing scope rose from 0.31 to 1.21 ms. Grass cost fell by 0.75 ms. Changes in those two timers alone cannot explain the whole seasonal difference.

In a separate clear 11 am view west from Riverwood, disabling terrain blending saved 0.34 ms in summer and 0.56 ms in winter. Snow deformation alone saved 0.57 ms when disabled in winter. With deformation already off, disabling terrain blending saved another 0.31 ms. The two savings overlap. Increasing triangle size from 24 to 32 px did not help.

Looking across the water at Riverwood, none of the six individual water comparisons saved as much as 0.08 ms. One view was partially blocked by a boulder and one looked down from the bridge. This is limited evidence for rivers, with no lake, underwater or storm-water comparison.

Static visibility history was reusable on 10,406 of 12,851 frames in summer. On those frames the static pass skipped about 1,879 candidates on average before batching, and total draws averaged 6,645. The 746 frames that missed on a configuration change averaged 8,749 draws. The 468 active-cell fade frames averaged 9,164 draws. These groups saw different scenes. The fixed-view tests below provide a better way to estimate direct savings. Turning off empty-draw skipping added 1,045 calls and cost 0.053 ms. Turning off material array batching added 184 calls with no measurable change in frame time.

The 5 pm clear, 6 pm rainstorm and 11 pm clear views near Honningbrew averaged 19.02, 20.03 and 18.90 ms. Time and weather changed together. The difference cannot be attributed to rain alone.

## What the switches changed

For each comparison the camera stayed fixed. The order was reference, change, change, reference. Each side is the mean of two window means. Positive savings mean shorter frames. Reference drift is the absolute difference between the first and last windows. A small difference close to drift is inconclusive. Asset reloads and compilation were excluded from the sampling windows.

| Setting changed | Reference ms | Changed ms | Saved ms | Fewer draws | Drift ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Indoor · local shadow samples 8 → 4 | 13.398 | 13.162 | 0.236 | 0 | 0.026 |
| Indoor · local shadow cache 2048 → 1024 | 13.405 | 13.460 | -0.056 | -0 | 0.021 |
| Indoor · probe spacing 4 → 6 px | 13.417 | 13.023 | 0.395 | 0 | 0.022 |
| Disable adaptive LOD | 19.021 | 19.044 | -0.023 | -206 | 0.041 |
| Disable static object LOD | 19.100 | 16.650 | 2.450 | 2,221 | 0.021 |
| Disable empty-draw skipping | 19.073 | 19.126 | -0.053 | -1,045 | 0.049 |
| Disable material array batching | 19.094 | 19.094 | 0.000 | -184 | 0.002 |
| Static cutoff 3.5 → 6 px | 19.092 | 19.076 | 0.015 | 102 | 0.027 |
| Grass cutoff 3.1 → 5 px | 19.084 | 18.988 | 0.097 | 18 | 0.004 |
| Grass distance override 22,000 | 19.057 | 19.068 | -0.011 | -6 | 0.010 |
| Disable LOD in reflections | 19.068 | 18.974 | 0.094 | 27 | 0.041 |
| Disable Radiance Cascades GI | 19.091 | 16.672 | 2.419 | -5 | 0.011 |
| Disable directional shadow cache | 19.110 | 19.075 | 0.035 | 3 | 0.024 |
| Disable screen space shadows (SSR off) | 18.680 | 18.599 | 0.081 | 4 | 0.147 |
| Change native FSR AA to TAA | 19.063 | 16.830 | 2.233 | 70 | 0.016 |
| GI steps 10 → 6 | 19.045 | 18.919 | 0.125 | -6 | 0.013 |
| GI probe spacing 4 → 6 px | 19.042 | 18.086 | 0.956 | -3 | 0.043 |
| Indoor · disable GI | 13.448 | 11.892 | 1.556 | 25 | 0.173 |
| Indoor · disable local shadows | 13.429 | 11.657 | 1.772 | 144 | 0.192 |
| Indoor · disable Sparse Volumetrics | 13.363 | 13.390 | -0.026 | -43 | 0.021 |
| Indoor · disable COD Bloom | 13.376 | 13.228 | 0.149 | 13 | 0.046 |
| Indoor · disable local exposure | 13.401 | 13.301 | 0.100 | 0 | 0.018 |
| Winter · disable reflections, first switch | 18.372 | 18.055 | 0.317 | -6 | 0.060 |
| Winter · disable reflections, repeat switch | 18.346 | 18.165 | 0.181 | -8 | 0.010 |
| Snow triangle size 24 → 32 px | 16.908 | 16.920 | -0.011 | 24 | 0.011 |
| Snow · disable shadow displacement | 16.949 | 16.865 | 0.084 | 14 | 0.021 |
| Disable terrain blending with snow deformation off | 16.420 | 16.110 | 0.310 | -8 | 0.004 |
| Riverwood in winter · disable terrain blending | 16.801 | 16.237 | 0.564 | 8 | 0.004 |
| Winter · disable snow deformation | 16.816 | 16.246 | 0.570 | -1 | 0.038 |
| Bridge · disable shallow water simulation | 16.969 | 17.002 | -0.033 | -79 | 0.069 |
| Bridge · disable caustics | 17.040 | 16.968 | 0.071 | -74 | 0.049 |
| Bridge · disable water optics | 16.998 | 16.968 | 0.030 | -63 | 0.009 |
| Riverwood in summer · clear sky, disable blending | 16.048 | 15.708 | 0.340 | -7 | 0.011 |
| Riverwood in summer · cloudy, disable blending | 16.057 | 15.672 | 0.385 | 6 | 0.005 |
| Summer · disable parallax shadows | 16.031 | 15.966 | 0.065 | -7 | 0.021 |
| Summer · disable terrain shadows | 16.060 | 15.974 | 0.085 | -2 | 0.012 |
| Riverbank · disable shallow water simulation | 17.189 | 17.199 | -0.010 | -9 | 0.020 |
| Riverbank · disable caustics | 17.217 | 17.213 | 0.004 | 5 | 0.048 |
| Riverbank · disable water optics | 17.206 | 17.220 | -0.014 | 36 | 0.005 |

The main exterior comparisons use the view west from Honningbrew with adaptive detail fixed after the adaptive test. Stream LOD changes had a settling period of at least 15 seconds. The shadow comparison in screen space had reflections off on both sides. The indoor camera looked down the steps in Dragonsreach at midnight. All six nearby brazier shadows remained assigned during the four-sample and 1024 tests. At the default setting, the engine and the cache both used 2048 and RS copied directly. At 1024 the log reported a compute copy.

## Where to spend optimization time

1. Prepare the alternate deferred composite before the first indoor/outdoor transition. Keep the menu responsive when changing reflections by compiling the requested variant before committing the change. Record the selected flags and direct compilation time alongside queued tasks.
2. Offer 6 px GI spacing as an optional performance setting. Keep the 4 px default until checking small contacts, foliage, thin geometry and moving shadows by eye. Reducing ray steps alone gave a much smaller saving. Native FSR AA to TAA was a larger change and needs a separate image quality decision.
3. Profile static geometry cost by material and covered pixels on the switchbacks and fields. Disabling all distant statics removed about 2,221 draws and 2.45 ms in a single view. That test removed visible scenery. Keep empty-draw skipping and batching enabled. Together they are worth investigating on CPU-limited machines, but their separate changes here saved many calls for little change in frame time.
4. Narrow the full refresh in Stream LOD’s JSON settings path. Remote edits to batching or empty-draw skipping produced 230–240 ms frames with roughly 205–221 ms of main-thread execution. `StreamLOD::LoadSettings` dirties every major cache. Compare `ApplyAutotestSettings` for an existing selective path. Confirm with actual menu changes before attributing a gameplay spike to this path. Measure config churn and active-cell fades before changing visibility reuse. Stale visibility can hide objects while turning.
5. Offer four local shadow samples as a modest indoor option. A 1024 cache can save memory but showed no timing advantage in Dragonsreach.
6. In winter, isolate snow’s impact on terrain shading. The dedicated SnowDeformation timer misses costs inside other draws. Inspect displaced ground and the terrain blend pass together before changing tessellation or shadow quality.

See [Recording a frame trace](frame-telemetry.md) for the capture switch, CLI and limitations. Keep raw captures local if they contain private settings, player positions or screenshots.
