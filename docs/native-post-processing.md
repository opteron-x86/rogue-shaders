# Native post processing

Post Processing 1.6.0 adds two optional controls. Both default to zero when a pack omits them.

| Control | Suggested value | Expected behavior |
| --- | ---: | --- |
| Local Exposure → Edge Protection | 0.95 | Tracks visible silhouettes after reconstruction and limits broad exposure spill across windows and sky. |
| COD Bloom → Highlight Rolloff | 0.90 | Compresses excess glow above eight times the linear threshold. The original scene keeps its color and detail. |

Start with Local Exposure strength 0.60, highlight contrast 0.75, shadow contrast 1.0, detail strength 1.0, clarity 0, soft base blend 0.60 and a 35% blur kernel. Use a 1.5 EV100 bloom threshold with a 0.8 EV knee. Exposure and bloom use scene luminance, so pre-exposure changes should leave their response stable.

## Exposure during play

Sky Weight and Sun Disc Exclusion use opaque scene depth. Highlight Suppression weights bright surfaces separately. Transparent particles and water drawn later can inherit the depth behind them. Local Exposure follows scene luminance at the render resolution, with Edge Protection using the reconstructed pixel to guide the final adjustment.

The histogram keeps metering the world under overlays, during in-world cinematics and when a camera tool pauses time. Map, stats, main and loading screens and 3D item previews leave the world meter alone. Local luminance is only reused within the world frame that produced it. Loading a save or starting a new game discards old GPU readings and lightning holds so the next valid histogram seeds adaptation from that scene.

## Authoring scene looks

External LUTs are optional. Time, weather and location can each blend two endpoints simultaneously. Repeated paths combine, and missing or unassigned weight fades to the original image. For custom transitions with more than eight paths, the strongest eight can contribute. Near the ninth path’s weight, weak contributions fade to identity to avoid a visible swap. Keep combinations at eight or fewer to retain exact weights.

Choose Pre-DRT for creative ACEScct looks and Post-DRT for print or display looks. The cached 64³ table and direct grade use the same order. If Color Grading is disabled, a standalone pass applies the look to its input. A standalone pass has no tone mapper of its own.

## Compare a held frame with live edits

1. Select **Post Processing** in a loaded world. Keep the camera still and let exposure settle. For a repeatable view, use Skyrim’s `tfc 1` console command, position the free camera and leave it still. Run `tfc` when finished to return to play.
2. Click **Hold Reference** at the top of Post Processing. RS holds the next processed world frame before the HUD or settings menu is drawn.
3. Edit the look. Drag **Reference on Left** to slide the boundary. At 0% the whole frame is live. At 100% the held frame covers the view.
4. **Replace Reference** takes the next live frame, even with the slider at 100%. **Clear Reference** returns to the live view and releases the texture.

The right side keeps rendering. Camera motion, adaptation, weather and moving objects can change it. The tool leaves time and camera controls alone. Subsequent display transforms apply to both sides, so keep display settings fixed when comparing grades.

The comparison runs in flat-screen SDR with the DX11 swap chain, native Post Processing and a full-size resolved color target. HDR, VR, the DX12 frame-generation path and Effects 11 post passes are excluded. Full-screen menus, a skipped world pass, a save load, a history reset, or a change of device, output size or format clear the image. One full-resolution texture is allocated while held. The reference and slider stay out of presets and save files.

## Verification

In the same save, pan across a narrow window in a dim room, then turn back. Watch both sides of the frame and a silhouette against the sky. Compare Edge Protection at zero and 0.95, then compare Highlight Rolloff at zero and 0.90. Leave other settings fixed. A bright edge should keep its detail while dark foreground objects retain their exposure.

[The host test](../tests/PostProcessingLut.cpp) covers 9,009 time, weather and location samples. [The D3D11 tests](../tests/PostProcessingNativeD3D11.cpp) run from an assembled Shaders directory and exercise the actual bloom, exposure, grading and LUT shaders. They cover a moving window edge, mixed LUT formats, HDR extension, cache invalidation and resource restoration. [The histogram tests](../tests/HistogramExposureD3D11.cpp) cover normal and reversed depth, sky masking and adaptation at different frame rates.

[The reference-frame test](../tests/PostProcessingReferenceD3D11.cpp) checks byte-exact splits on 11 D3D11 color formats, replacement from a live frame, explicit release and invalidation after a missing frame, resize, format change or device switch.

Run `python3 tests/test_exposure_history.py` with a C++20 compiler to check menu guards and save boundaries using simulated readbacks. In game, watch the histogram at a fixed view before and after spending several seconds on the map and stats screens. Rotate a bright inventory item and check the world exposure when returning. Load a dark interior from a bright exterior and check that adaptation starts from the room. Repeat at native and reduced FSR render sizes.
