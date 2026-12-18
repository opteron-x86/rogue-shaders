# Rogue Weather

Rogue Weather uses Physical Sky for the sun, moons and volumetric clouds, with height fog, native interior lighting and Radiance Cascades GI. Skyrim still selects the weather. The pack adds no weather ESP and needs no Effects 11 preset or external LUT.

## Switch from Rogue Native

1. Install the Rogue Shaders archive with its feature files and presets together. Launch Skyrim through SKSE. A fresh profile starts with [Rogue Native](rogue-native.md).
2. Open **End → Presets → Rogue Weather → Apply Preset**. Choose **Use Preset Values** if you want to replace conflicting personal edits.
3. Restart Skyrim once when prompted so Physical Sky can load. Let shader compilation finish. Returning to Rogue Native disables Physical Sky at boot and can prompt another restart. Clouds start at **Medium**. Try **Low** in Physical Sky if outdoor frame times rise.

For naturally darker nights, Rogue Weather combines dynamic sky IBL (`EnableIBL: 1`, `DALCMode: 3`) with a histogram `AdaptationRange` of `[-2.2, 6.0]` EV100. Scene Manager blends `DALCAmount` from `1.0` by day to `0.12` at sunrise and sunset and `0.03` at dawn, dusk and night. Native ambient lighting (`EnableIBL: 0`) stays in effect indoors and in seven vanilla worldspaces outside Physical Sky’s whitelist. Soul Cairn, Apocrypha, Blackreach, Bloated Man's Grotto, Skuldafn, Sovngarde and The Karthspire also retain native fog.

Rogue Weather uses Scene Manager v3 for OPAC aerosols, region modifiers, altitude scaling and flat cloud overrides alongside period settings. Radiance Cascades GI starts with `EnableNRCFallback` set to `false` to save GPU time.

## Rogue Default PS

For faster cloud rendering, choose **End → Presets → Rogue Default PS → Apply Preset** and restart if prompted. This pack pairs Default Physical Sky exteriors with [Rogue Lux](rogue-lux.md) interior lighting, exposure and room profiles. It requires no Lux plugin. It uses per-weather files directly and skips the Rogue Weather family settings.

Clouds start at a step scale of 1.5. Volumetric Lighting runs indoors only. Radiance Cascades GI prefers DX12 compute and traces eight steps. Local shadows, lens flare and vignette start off. Both sky packs disable exterior height fog indoors and preserve your upscaling and frame generation settings.

## Choose a look

In **Presets → Post-Processing Looks**, select a Rogue Look and click **Apply Preset**. The selection replaces the previous look and leaves the weather pack active. **Remove Baseline** on the selected look restores Rogue Weather’s built-in Filmic grade, subject to your own edits.

- **Rogue Look - Filmic** uses OpenDRT, warm highlights, slightly cool shadows and dithering without film grain.
- **Rogue Look - Nordic** cools the midtones, reduces saturation and adds fine grain and a faint vignette.
- **Rogue Look - True HDR** requires an HDR-capable monitor, Windows HDR and borderless windowed mode. HDR Display starts at 203 nits paper white, 1,000 nits peak and 1× UI brightness. Match peak brightness to your panel. OpenDRT follows HDR Display automatically. Check HDR on the display itself, since an SDR screenshot cannot show the full highlight range.

## Choose a quality tier

In **Presets → Quality & Performance Tiers**, apply one of four packs. They share `"slot": "quality"`, so switching tiers replaces only the previous tier. Your scene pack, its Physical Sky selection and your **Rogue Look** stay active. Performance and Balanced use a cloud step scale of 1.5. Visuals uses 1.0 and Cinematic uses 0.8. Smaller steps sample clouds more often.

- **Rogue Quality - Performance** reduces GI and cloud sampling and disables eight post-processing effects.
- **Rogue Quality - Balanced** keeps bloom and local exposure.
- **Rogue Quality - Visuals** adds glossy GI, glare, lens flare and sun rays while leaving depth of field and motion blur off.
- **Rogue Quality - Cinematic** uses five GI cascades, finer cloud steps, Physical Lens and autofocus depth of field.

## Author weather profiles

Make a copy of `SKSE/Plugins/CommunityShaders/Presets/Rogue Weather` and edit its `Weather/Families.json`. Each family has an `exterior.base` shared by all periods. Dawn, Sunrise, Day, Sunset, Dusk and Night can override individual settings. For example, Clear and Broken clouds reduce daytime haze, and Snowfall lowers aerosol loading at sunset.

The weather profiles and `InteriorOnly` leave the look’s grade alone. The separate `Locations/Rooms.json` matches Rogue Native exactly. Its 17 profiles override temperature (`exposureTemperatureTint.y`) and saturation (`oklchSaturation.x`) in 515 cells. Other look settings still apply there.

| Severity | Families |
| --- | --- |
| 0 | Clear, Alpine sun |
| 1 | Broken clouds, Alpine cloud |
| 2 | Valley mist, Solstheim haze |
| 3 | Rain, Snowfall |
| 4 | Thunder, Whiteout, Ash storm |

The 61 explicit weather records take priority. For unlisted records the first matching flag wins, in order of Snow → Snowfall, Rainy → Rain, Cloudy → Broken clouds and Pleasant → Clear. Clouds and wind build early, lightning comes later, and mist and wetness linger as the sky clears. Thunder uses Physical Sky’s discharge rate and intensity. Procedural Lightning draws bolts for vanilla weather flashes.

The Rift, Falkreath and Hjaalmarch Marsh get more mist. The Reach and Haafingar Coast gain wind and fog. Northern Snow has clearer air and stronger winds, and Solstheim Ashlands has more suspended dust. Whiterun tundra has no regional modifier. Over 45,000 game units above the reference level, density falls to 45%, aerosol loading to 40%, and wind amplitude rises to 135%. A 250-unit deadband filters small height changes.

Keep `Weather/<FormID>~<plugin>/` overrides limited to cloud layers, maps and supercells. Families own atmospheric optics, fog, lighting, wind, rain, wetness, lightning, metering and bloom. A `type: "Baseline"` pack with `slot: "look"` applies after the CS baseline. Reserve grading, camera effects and HDR Display for that layer. Keep Snow Cover under player control.

## Compare weather and time of day

Use a developer build with the loopback server enabled and SDR PNG screenshots. Load a fixed outdoor view, apply the look in game, then run this from the repository root with the path to your game's runtime file.

```bash
python3 tools/rogue_agent_bench.py --runtime-json "/path/to/Skyrim/Data/SKSE/Plugins/RogueShaders/remote_runtime.json" \
  weather-matrix --manifest "package/SKSE/Plugins/CommunityShaders/Presets/Rogue Weather/Weather/Families.json" \
  --out build/weather-matrix/filmic --label "Rogue Weather / Filmic" --settle-seconds 4
```

If MO2 puts the runtime file in its overwrite folder or Proton reports an absolute Windows screenshot path, pass `--screenshot-dir <path>` after `weather-matrix`. Point it to the existing screenshot directory as seen by the host. This override bypasses the `SkyrimSE.exe` check.

The command samples one weather per family at six hours. The defaults `Dawn=7.5` and `Sunrise=8.0` capture early light and low sun in Physical Sky. Use `--hours` to choose other times.

`weather-matrix` forces the weather for every capture. In Skyrim, `ForceWeather` (including the `rogue.scene` override) clears `sky->region`, so these captures do not exercise any of the seven biome modifiers. To check them, clear the override and visit the regions above with Skyrim selecting the weather.

After the settling delay, the command waits up to eight seconds for the calendar and sky clocks to agree within 0.05 game hours across three advancing frames. Each cell in `matrix.json` records both clocks, time scale, weather transition progress, metered luminance and frame count. Capture continues with `clock_synced` set to `false` if the check times out or the required readings are unavailable.

Open `index.html` or, with Pillow installed, `contact_sheet.png` in the output folder. Use a different output folder and label for each look. The manifest selects the weather records. It does not activate a preset.
