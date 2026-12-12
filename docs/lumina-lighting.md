# Lumina Lighting · Phase 4

Use **Benchmark 1** with **Rogue Shaders - Lumina Phase 4** enabled. The package includes the RC GI 0.4.1 motion fix. Keep the separate motion fix and previous Phase 3 mod disabled. The profile selector is `Benchmark-1-Lighting`. **Lumina** supplies local shadows and **Lumina Lighting** supplies the scene pack and remaining baseline. Keep the native Post Processing pipeline, Sky Sync, OpenDRT and ACEScg. This preset leaves Effects 11, Physical Sky, Exponential Height Fog, competing GI and vanilla SSAO off.

## First check

1. Load the same exterior save. In `CommunityShaders.log` look for Scene Manager 1-2-0, Linear Lighting 1-4-0, Radiance Cascades GI 0-4-1 and `Loaded 9 weather families for 72 exterior and 0 window forms` on this load order.
2. Verify DX11, 4 cascades, 2 near, 4 px, 10 steps and AO Power 1.0. Keep glossy GI and extra bounces off. Turn across the same doorway and grass, pause, then reverse. Check for recurring dark pulses and ghosting. Log frame time, GI time and Post Processing time separately after compilation settles.
3. Open **Scene Manager → Weather lighting**. Select a Clear outgoing weather and a Thunderstorm incoming weather. At Day and 50%, check GI strength 0.95, GI saturation 0.85, sky fill 0.125, sun 0.93, fog distance 0.95, bloom mix 0.0055 and exposure −0.10 EV. This numeric preview leaves the game clock and sky alone.
4. To tune one exact form, select **Edit incoming values**. Drag the **To** value. It saves a user override only for that form and period, or all hours if the form uses a flat set. **Reset** removes the user override. Exact weather folders override family defaults. User settings take priority over both.
5. Watch a live weather change through dusk, open and close the map, and enter a room with bright windows or a hearth. Compare the flame color, shadow detail and window glow. Check a sealed room and return outdoors. Blackreach and Apocrypha should show no matching family.

## What changes

[The manifest](../package/SKSE/Plugins/CommunityShaders/Presets/Lumina%20Lighting/Weather/Families.json) keeps the 72 explicit weather keys and metering values from [Lumina Weather](lumina-weather.md). Skyrim chooses the weather. Each time-of-day profile blends first, then the two weather profiles blend. A more specific location rule can still change the result. Percentages in the main feature UI may appear as fractions here. Temperature uses hundreds of kelvin and bloom threshold uses EV100.

| Day | GI strength | GI saturation | Sky fill | Sun | Fog distance | Bloom mix | Grade saturation |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Clear | 1.00 | 0.90 | 0.15 | 1.00 | 1.00 | 0.004 | 1.00 |
| Cloudy | 1.00 | 0.89 | 0.15 | 0.98 | 1.00 | 0.005 | 0.99 |
| Overcast | 0.98 | 0.87 | 0.14 | 0.95 | 0.98 | 0.005 | 0.98 |
| Fog | 0.96 | 0.85 | 0.13 | 0.94 | 0.94 | 0.007 | 0.97 |
| Fog and rain | 0.94 | 0.83 | 0.12 | 0.91 | 0.93 | 0.007 | 0.96 |
| Rain | 0.94 | 0.85 | 0.12 | 0.92 | 0.97 | 0.006 | 0.97 |
| Thunderstorm | 0.90 | 0.80 | 0.10 | 0.86 | 0.90 | 0.007 | 0.94 |
| Snow | 0.98 | 0.86 | 0.14 | 0.96 | 0.97 | 0.004 | 0.98 |
| Blizzard | 0.94 | 0.80 | 0.12 | 0.88 | 0.91 | 0.005 | 0.95 |

The sky fill drops at night. Linear Lighting scales both native outdoor fog distances together. A value of 0.90 brings fog 10% closer. The hook restores the original pair before Skyrim updates it again and ignores a stale weather ID. A neutral scale leaves native fog alone. COD Bloom uses a soft knee of 0.8 EV. It adds GPU work, so include it when comparing total frame time. The preset never changes sampling, AO or history settings.

Rooms use GI strength 1.05, saturation 0.95 and environment fallback 0.26 to favor local color over broad ambient fill. Bloom mix is 0.006 at 1.25 EV100. The 19 optional [Helios matches](lumina-weather.md#window-weather) affect exposure and indirect color only in matching sky-lit rooms. With no Helios active, the room settings apply on their own. No new windows, emitters or cell edits are added.

## Authoring and checks

Version 2 of `Weather/Families.json` uses a `controls` dictionary. Each alias points to an array containing the feature short name, any nested path components and the setting key. For example, `["PostProcessing", "COD Bloom", "settings", "BlendFactor"]` selects the mix. Give every adjusted alias a numeric value in `base` before overriding it in Dawn, Sunrise, Day, Sunset, Dusk or Night. The loader checks each group against the scene catalog before publishing the family layer. Version 1 packs still work.

```sh
python3 -m unittest discover -s tests
g++ -std=c++20 -Wall -Wextra -Werror -pedantic -I src -isystem .local-sysroot/vcpkg/include tests/WeatherFamilies.cpp -o build/test-weather
build/test-weather package/SKSE/Plugins/CommunityShaders/Presets/Lumina\ {Weather,Lighting}/Weather/Families.json
g++ -std=c++20 -O2 tests/RadianceCascades.cpp -o build/test-rcgi && build/test-rcgi
```

The standalone Windows tests in `tests/RadianceCascadesD3D11.cpp` and `tests/HistogramExposureD3D11.cpp` run from the staged Shaders directory. They cover synthetic motion, isolated room lighting, the OpenDRT compile paths, metering and bloom. They cannot measure in-game frame time or verify Skyrim's native sky hook.

## Rollback

Close Skyrim and MO2. Disable **Rogue Shaders - Lumina Phase 4** in Benchmark 1. Enable **Rogue Shaders - Lumina Phase 3** and **Rogue Shaders - RC GI Motion Fix**, with the motion fix winning. Phase 3 still selects the original `Benchmark-1-RCGI` settings. Keep both profiles for comparisons.
