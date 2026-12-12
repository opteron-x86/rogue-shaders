# Lumina Native

This opt-in preset pairs NAT.CS III with Lumina's placed lights, cell settings and local shadows. It uses the game weather records, Sky Sync, Linear Lighting in ACEScg and OpenDRT. It leaves weather records and light placement alone. Its starting exposure values need review in game.

## Setup

1. Load NAT-ENB.esp before NAT-CS.esp. Disable the NAT Effect 11 mod, including NAT-CS.ENB.esp. Keep Lumina.esp after NAT-CS.esp to retain Lumina's Blackreach and Apocrypha weather.
2. Keep Lumina's dependencies active, including MMSF, Luma Utility, XEMI Utility and Light Placer. Check the Presets page for Lumina's own Baseline pack.
3. Select Post Processing. Enable the **Lumina** Baseline, then apply **Lumina Native**. Leave both Baselines enabled. The first supplies Light Limit Fix settings. The second supplies lighting, sky and post-processing settings plus a small indoor exposure adjustment. Remove competing Baselines, user edits and scene overrides when testing.
4. Keep GI off for the first comparison. Leave display, resolution and upscaling fixed. The preset does not select a GI implementation or force a particular display mode.

The preset leaves ambient, direct, point and emissive light multipliers at 1. It disables Physical Sky, Procedural Sun, Exponential Height Fog, local exposure, bloom, lens effects, cinematic camera, the external LUT and the Effects 11 post-pass. Lighting and visibility still change with the weather.

## Profile isolation

An optional file at `Data/SKSE/Plugins/CommunityShaders/SettingsProfile.json` chooses where the DLL reads and saves user data. Put the marker in a mod enabled only in the intended MO2 profile. No marker ships in the common package.

```json
{ "id": "Benchmark-1" }
```

With that marker, `SettingsUser.json`, `SceneSettings/SceneManager.json`, editor preferences, form edits such as `Weathers/`, and the ImGui layout use `Data/SKSE/Plugins/CommunityShaders/Profiles/Benchmark-1/`. Presets, translations, themes, shader assets and caches stay available to all profiles. The marker is read once per process. Use a different ID for each isolated setup. The ID accepts up to 64 ASCII letters, digits, spaces, underscores and hyphens, subject to Windows filename rules. Missing or invalid markers use the shared settings paths.

Start with a clean folder to exclude earlier edits. A new folder still gets the normal first-run default selection. Apply the two packs above or seed the profile with its own SettingsUser file. When using MO2, keep the marker separate from any shared overwrite output. Check the applied user settings path in CommunityShaders.log after a restart.

## Meter

Open **Post Processing → Histogram Auto Exposure → Histogram**. The pink trace is the raw metered scene brightness and green is the adapted value. Each step represents a completed asynchronous sample. The cyan marker includes exposure limits and compensation. The global gain readout shows the actual multiplier. The raw and adapted values can keep moving while gain is pinned at a limit.

| Control | Outside | Inside |
| --- | ---: | ---: |
| Scene range in EV100 | −2.8 to 0.5 | −3.25 to 0.25 |
| Highlight Start in EV100 | 2 | 0.5 |
| Maximum weight reduction | 45% | 80% |
| Adaptation Speed into light | 2.4/s | 2.4/s |
| Dark Adaptation Speed | 0.85/s | 0.85/s |
| Lightning Hold after a pulse | 0.14 s | Inactive |

The histogram decodes pre-exposure before applying a smooth three-stop reduction in weight above Highlight Start. This affects all bright surfaces, including snow. It cannot identify materials or light sources. Sky pixels have separate weights and the surface adjustment is bypassed when scene depth is unavailable. Adapt in stops uses exponential smoothing in log luminance. A higher speed shortens the response. The lightning hold pauses adaptation during the pulse and its configured tail while the meter keeps reading. The response uses real time. Existing packs default to linear luminance adaptation with suppression and hold off.

## Visual check

- On the same save, use the same camera and game time. Set both ends of Adaptation Range to the same EV100 for a fixed-exposure comparison. Restore the range before testing adaptation.
- In a Lumina interior, frame a face, a bright window and a dim wall. Pan the window into and out of the focus area. Repeat near a hearth. Watch the gap between the traces and check for lost warmth or crushed shadows.
- Repeat outdoors with snow and a bright sky. Compare with Highlight Suppression at zero. Check that cloud and fog transitions retain the authored colors.
- During a thunderstorm, expect a spike in the pink trace with little immediate movement in green. A sustained change of scene should still move both traces.
- Check one Blackreach cell and one Apocrypha cell. Restore the same camera settings before comparing GI alternatives.

## Offline regression

From a Visual Studio developer prompt, compile `tests/HistogramExposureD3D11.cpp` with the command at the top of the file. Run the executable with the installed or staged `Shaders` directory as the working directory. It compiles the two actual compute entry points, dispatches synthetic frames and checks exposure, depth, pre-exposure, flash timing and frame-rate independence. The test uses WARP where available and otherwise a D3D11 device. It does not measure Skyrim performance.
