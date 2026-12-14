# Recording a frame trace

Use a developer build compiled with `ENABLE_LOOPBACK_SERVER`. A running server is optional. On Linux the local build command is `python3 tools/build_rogue_local.py --no-deploy --enable-loopback-server`. The release DLL has no trace writer.

1. Set `RS_FRAME_TRACE=1` in the environment inherited by Skyrim, then launch the game. Use a writable working directory. Each launch replaces `RS-frames.tsv` there. Remove the variable to stop recording on the next launch.
2. Run `python tools/rs_trace.py path/to/RS-frames.tsv --watch`. Add `--passes` for individual timers. The terminal uses the latest five seconds within the last 10 MB and holds back 120 ms for GPU queries.
3. Use `python tools/rs_trace.py path/to/RS-frames.tsv --export results` to export the complete frame and pass tables. Join on the frame number. The capture contains timestamps and player coordinates. Keep the raw file local unless you intend to share those details.

The writer batches records for up to 80 ms, stops at about 512 MiB and never waits for D3D queries. Expect a partial tail when exiting. Disk writes and counters can affect timings. Repeat the same workload with `RS_FRAME_TRACE=frames` to record intervals and Present without adding command hooks or requesting pass timers. Ignore draw and dispatch fields in that mode. Adaptive LOD or an open overlay can still request the normal in-game profiler.

## Reading results

- Frame time measures the interval between consecutive end-of-frame calls. Present measures CPU time inside the final swap chain call. CPU pass time covers submission and any waits in that scope. GPU time is timestamp elapsed time. They overlap.
- Draw and dispatch totals count immediate D3D11 context calls, including indirect calls with zero instances. They include UI, shadow and reflection work. The pass table covers named RS scopes only. An inline shader change may have no individual timer. Use matched on/off runs to measure it.
- The F record carries the submitted frame ID, UTC microseconds, frame and Present milliseconds, command totals, query state, shader counters, position, yaw and static LOD diagnostics. The static history field records the first reason a pass could not skip empty draws. Candidates and skipped counts precede batching.
- L records track Dynamic LOD residency at the primary view update. The reader saves model, texture, geometry and queue counts to `residency.csv`. The visibility readback is delayed. Check `visible_valid` before using it.
- C records precede the corresponding F record. Each records the submitted frame, stage and elapsed milliseconds for a CPU section that took at least 0.25 ms. These measurements include waits. They may overlap a P record and survive a missing GPU result. The reader exports them to `cpu_stages.csv`. Treat an absent section as unmeasured.
- P records carry the originating frame ID, pass name, elapsed GPU and CPU milliseconds and command counts. R records carry the expected pass count, -1 for disjoint timestamps or -2 for timer overflow. The reader retains invalid frame intervals and excludes incomplete pass sets from costs. It sums duplicate pass names and counts inactive passes as zero across complete frames. The full trace has room for 256 timers per frame.
- Keep load screens, warm-up, menu actions, screenshots and shader work separate from traversal. Repeat routes with the same camera direction, simulation time and weather before attributing a spike to one feature.

In full trace mode, each direct RS call to FXC on the presenting thread after the first frame adds a C record named `FXC.Replacement`, `FXC.Standalone`, `FXC.Effects11` or `FXC.SparseFluid`. These records have no duration threshold. They can overlap a broader CPU stage. Worker calls, shader-store lookups, DXC and driver pipeline compilation are outside these totals. The main log also reports standalone source compiles of at least 10 ms, including work on background threads.
