# Frame pacing after the 1.5 preview

## Test build and results

The local test package was built from `da357e088` on `perf/frame-pacing`. This is separate from `rs-1.5.0-preview.1`. The measurements below use builds with tracing enabled. The playable package uses clang-cl with the tracing server disabled. It passed the package check and the 1,179 installed files matched its archive. The local Python suite passed 151 tests and skipped one.

These three captures started with empty RS shader, Dynamic LOD, DXVK and Mesa caches. The timed walk covers about 219 seconds of actual movement from Riverwood to the Whiterun gate. Each column is a single run. The last two columns differ only in how PBR shaders are shared during compilation. Variation between those two runs includes scheduling noise.

| Metric | 1.5 preview | 37e958030 | da357e088 |
| --- | ---: | ---: | ---: |
| Seconds from launch through exterior frame 30 | 192.0 | 153.9 | 138.7 |
| Main thread FXC calls of at least 10 ms through exterior frame 500 | 97 | 0 | 0 |
| Worst menu frame, ms | 1,083 | 3,128 | 1,831 |
| Outdoor frames 31–500 over 33.33 ms | 23 | 20 | 25 |
| Walk frames | 14,052 | 15,093 | 15,003 |
| Mean frame time, ms | 15.63 | 14.48 | 14.62 |
| 99th percentile, ms | 19.19 | 17.30 | 17.51 |
| 99.9th percentile, ms | 20.95 | 19.17 | 19.05 |
| Worst walking frame, ms | 327.74 | 49.19 | 23.36 |
| Walking frames over 33.33 ms | 3 | 1 | 0 |
| Mean GPU time for Radiance Cascades GI, ms | 2.50 | 1.76 | 1.76 |
| Mean GPU time for Dynamic LOD, ms | 2.06 | 1.74 | 1.81 |
| Mean CPU submission time for Dynamic LOD, ms | 1.32 | 1.01 | 1.02 |
| Total draws per frame | 7,326 | 7,702 | 7,680 |
| Of those, Dynamic LOD draws | 2,557 | 2,926 | 2,941 |
| Winter switch at the gate, peak over six seconds, ms | 231.69 | 26.00 | 25.14 |
| Return to summer, peak over six seconds, ms | 228.10 | 20.17 | 21.08 |

The GPU was about 99% busy across all three walks. CPU use rose from about 3.7 to 4.0 cores on average. Keeping more draws during motion helped preserve coverage. The gains came from cheaper draws, fewer redundant culls and less waiting on the render thread. The results do not imply that every loading or streaming spike has disappeared.

The two long stalls in the reference walk coincided with 308 and 303 ms of DXVK graphics pipeline creation on the command stream thread. The earlier 48 ms spike included 37 ms compiling a capsule shadow shader. The new path prepared those pipelines before the walk. Excluding an unused specular helper from PBR source removed 26 redundant cache entries, saving 19 MiB. All 303 matched lighting pixel shaders had identical bytecode.

The season test changes the Dynamic LOD season override in the same worldspace and returns it to automatic. It measures the cost of changing the distant scene. It does not time rebuilding the entire load order for winter. Separate earlier runs covered winter travel, snow, rain, day and night, Whiterun interiors and real door transitions at the Riverwood Trader. Those are intermediate checks. The final cold captures cover the summer walk and both season changes only.

## How to repeat the comparison

Use an isolated profile with the same mods, shader settings and display resolution in both builds. The [frame trace](frame-telemetry.md) lists the supported build and recording options. Leave Developer Mode off for timings that are meant to represent normal play. A tracing build can record these measurements with Developer Mode off. The ordinary release DLL does not expose the local test interface.

- Hardware was a Ryzen 9 7950X3D and Radeon RX 7900 XTX on RADV, Proton and DXVK. Skyrim Special Edition ran on a private display at 2560 × 1440. The renders used FSR 4 at native resolution. Frame generation and the harness frame cap were off.
- A private Benchmark 1 copy used Rogue Lux and 133 enabled entries in plugins.txt. GI had four cascades, two near cascades, 4 px spacing, ten ray steps, AO power 1.0 and glossy GI off. Hearth smoke was off. Dynamic LOD targeted 60 FPS.
- For cold bytecode tests, move aside only the test copy of ShaderCache. For cold Vulkan trials, give DXVK and Mesa empty, separate cache directories. Record both the time to the first outdoor frame and the time spent presenting it. Warming a shader during the menu can move a delay earlier without shortening launch time.
- Use the same reference and candidate settings. The [earlier 1.5 trace](telemetry-1.5.md) used different debugging conditions. The comparisons here use fresh reference captures with the same tracing options as the candidate.
- Start in Riverwood at 11 am in clear weather, set the clock rate to zero and disable combat AI and detection. Walk across the bridge, follow the switchbacks towards Honningbrew and turn west. Continue past the meadery, then turn uphill to Whiterun's entrance. Use the same waypoints in summer and winter. Seasons of Skyrim supplied the seasonal assets. Generated seasonal LOD switches were off. Inspect the player's coordinates, cell crossings and elapsed time to reject stuck or shortened attempts.
- Time the marked walks separately from startup, console commands, loading screens, shader changes and teleports. Look at the tail of the distribution as well as the average. GPU timestamp ranges, CPU submission time, worker time and Present can overlap. Adding the numbers together double-counts work.

## What changed

### First use

RS prepares the common first-frame permutations and standalone programs on the compiler pool. The active post-processing preset determines which optional programs need work. A queued request keeps its macro text and shader paths alive until the job finishes. Cached startup bytecode must still match the source root, flags, defines and dependency times. A file edit falls back to normal preprocessing. At run time the compiler uses the background thread setting even when startup finished without a manual skip.

The trace records compiler calls on the presenting thread separately from slow tasks on workers. A long Present can still occur when the driver is compiling a pipeline. [DXVK requests shader compilation at bind time](https://github.com/doitsujin/dxvk/blob/master/src/d3d11/d3d11_context.cpp#L3311-L3320) and [can raise its priority](https://github.com/doitsujin/dxvk/blob/master/src/dxvk/dxvk_pipemanager.cpp#L288-L302). In non-VR Wine sessions RS binds a subset of likely surface shaders on an isolated deferred context during startup. It never submits those commands.

The following tests isolate individual changes. Durations are milliseconds. The rows come from different trials.

| Operation | Earlier | With the change |
| --- | ---: | ---: |
| Main-thread setup of FSR 4 ML pipelines, cold driver | 4,015.9 | 3.6–4.9 |
| CPU work on 47 already cached startup shader requests | 258.7 | 7.4–7.8 |
| First enabling volumetric height fog with cold kernels, worst frame over 3.7 seconds | 1,806 | 21.1–22.7 |
| Matching detail textures on first entry to the Bannered Mare | 4.35 | 0.39 |

The detail map lookup first checks short literal sequences required by each rule. It still evaluates candidates with the original wildcard matcher, in the original order. A comparison of 17,715 texture paths against 247 rules produced identical results across 4,375,605 combinations. Only 182,234 needed the full matcher.

### Radiance Cascades GI

The DX11 tracer can reconstruct each probe origin once and share it across all directions. The extra texture uses about 3.5 MiB at this resolution and spacing. Allocation failure keeps the original path available. The shared origin path applies to DX11 only. A separate change groups diffuse history taps in the bilateral filter. The tests kept the probe spacing and the number of directions fixed.

| Fixed view | Original trace, ms | Shared origin trace, ms | Reduction |
| --- | ---: | ---: | ---: |
| Riverwood | 1.630 | 1.280 | 21% |
| River valley | 1.479 | 1.151 | 22% |
| Hills | 1.265 | 0.984 | 22% |
| Inn | 0.618 | 0.443 | 28% |

These numbers cover the four trace dispatches. The filter, resolve and other passes contribute to the whole-feature cost. Alternating filter variants over 8,357 frames saved 0.028 ms during camera turns, 0.026 ms in Riverwood, 0.024 ms in the valley and 0.007 ms at the inn. The D3D11 regression harness in [RadianceCascadesD3D11.cpp](../../tests/RadianceCascadesD3D11.cpp) compares the generated data. The final path groups near rays into spatial tiles and specializes the 4 × 4 cascade zero resolve. An alternating test of the resolve saved 0.052–0.084 ms in that pass. Total frame time at the inn varied in the other direction, so check whole frames alongside pass timings.

### Distant geometry

Static meshes keep their material boundaries, winding and triangle sets. [Meshoptimizer](https://github.com/zeux/meshoptimizer/tree/v1.3) reorders the index lists on workers to reuse transformed vertices. Comparing 7,408 existing cache files covered 29,300,490 triangles. Existing cached meshes can migrate as they load. No manual cache purge is needed.

| View | Original static GPU time, ms | Reordered, ms |
| --- | ---: | ---: |
| Riverwood | 0.694 | 0.634 |
| Valley | 0.724 | 0.586 |
| Mountain pass | 1.640 | 1.298 |
| Hills | 0.410 | 0.378 |
| Whiterun approach | 1.615 | 1.370 |

The timing samples used three repetitions per view with pipeline counters disabled. Separate counter captures in the pass recorded 22.88 million vertex shader invocations before reordering and 12.57 million afterwards for about 13.49 million submitted triangles. Moving the indices to 16 bits produced little further improvement.

Better reuse matters more than the submitted draw count by itself. In these tests broader PBR batching saved 107–411 draws while adding 0.055–0.103 ms of GPU work. Aggressive frustum cuts also dropped geometry during sharp turns. Those experiments are excluded from the build. The renderer retains a motion guard and skips fewer draws when visibility data is stale.

Large same-world seasonal changes prepare trees, statics and GI proxy data together on a worker. The current scene stays visible until replacement data is ready. The renderer checks the world and generation before accepting the result. Static model rotations are packed during indexing. During active cell handoffs the occluder prepass can reuse the main static cull, excluding fading cells from depth writes. GPU upload pages also limit copies when only a few draw slots change.

## Where to resume

1. Repeat the walk on the shipping configuration and the traced build. Compare a warm second pass and a fully cold pass. Also repeat night, snowfall, interiors, door exits and rapid turns. Keep startup, menu frames and cell loads separate from sustained gameplay.
2. Investigate cold starts. During initial gameplay the updated builds still had occasional DXVK and FSR waits. One run spent 373 ms inside upscaling, another spent 407 ms between rendering and Present. Check driver queue waits separately from shader compilation. Preserve the opt-out for background compilation.
3. Reproduce the 49 ms crossing around world coordinates (26618, −16382) on the approach to Whiterun. Only two CPU samples implicated landscape seam blending in that frame. The largest share of the samples was in Skyrim. A separate, unshipped seam patch matched 24,000 generated outputs on GCC and Clang. Compare it on real tiles before considering it for integration.
4. Count repeated index ranges among mixed-detail submeshes. Reject any change that loses silhouettes or disrupts dither fades during movement. Check GPU time with counters disabled, then capture counters separately.
5. Check the final branch with MSVC and the full shader matrix before a public release. Leave the existing preview tag unchanged.
