# Rogue Native

Rogue Native is the self-contained lighting and weather preset in Rogue Shaders. The game selects weather, moves the sun, draws the original sky and supplies the light placements. RS responds to weather, time and location with direct and indirect light, fog, shafts, window light, exposure, bloom and color. It uses OpenDRT and needs no external LUT.

## Install and try it

1. Start with Skyrim Special Edition or Anniversary Edition, matching SKSE64 and Address Library, SSE Engine Fixes including its required preloader, and the x64 Microsoft Visual C++ runtime. The reference game is AE 1.6.1170. Keep your saves and previous graphics profile backed up.
2. Install the zip as **one mod**. Its root corresponds to the game's Data folder. Enable its **TerrainHelper.esp**. Allow its CommunityShaders.dll, shaders, feature files and catalogs to win together. Mixing files from older CS or RS packages can break the preset.
3. For the original look, use the official weather and lighting records. Disable any previous ENB injector and any second graphics suite. Lumina, Lux, NAT, Light Placer and Effects 11 are optional third-party choices outside this setup. Use a separate profile and a compatible save when changing gameplay plugins.
4. Launch through SKSE. Let compilation finish. RS tries **Rogue Native** first when a profile has no settings or previous edits. Existing settings remain yours. Open the RS menu with **End**, then choose **Presets → Rogue Native → Apply Preset**. If RS reports overlap, **Use Preset Values** applies those settings. **Keep My Changes** can produce a different look.
5. Save and restart if the menu indicates a feature or shadow hook requires it. Confirm **This pack is currently active** on the preset page. In **Lighting → Light Limit Fix**, check **Fixture Lighting**. If a feature or data file is reported missing, restore the complete package before testing.

For a quick tour, stand inside the Bannered Mare near the hearth, look up at the loft, then walk to a window at noon and midnight. Check a sealed crypt or mine next. Outside, watch a low sun, clear midday and incoming storm from the same ridge. A snowstorm in daylight should keep its bright haze. At night you should still be able to distinguish a fire from reflected sky light.

**Disable Preset** removes the pack's scene and baseline layers. **Remove Baseline** removes only its feature defaults. Personal edits may continue to apply. Disable the preset and save before removing its files so RS can restore the previous startup settings. Use separate RS settings profiles if you share a mod manager's generated files between playthroughs.

## Choose an interior

Open **End → Presets**. A new profile starts on **Rogue Native**. The two self-contained presets below share their exterior lighting, weather, GI and color settings. If you have installed Lux, choose [Rogue Lux](rogue-lux.md) for its own lighting and grading instead.

| Preset | Indoors | A good place to compare |
| --- | --- | --- |
| **Rogue Native** | Brighter rooms with the original decorative window beams. | The Blue Palace throne room at noon. |
| **Rogue Native - Darker Interiors** | Softer ambient light in homes and inns. Deeper shadows and less automatic brightening in crypts, mines, caves and ruins. Hides the painted window beams. | Face into Bilegulch Mine and light a torch. Look at the near timbers and the distant lamp. |

Both packs hide the original white glow discs and low mist sheets in interiors. To bring a layer back, open **Lighting → Light Limit Fix → Hybrid LTC Area Lights → Fixture Lighting** and clear its **Hide** checkbox. See [placed interior effects](native-lighting.md#placed-interior-effects) for coverage. A saved personal setting can override either preset.

Both packs also match selected daylight sources to the sky, reduce artificial fill and shorten the reach of candlelight. Darker Interiors uses less fill and more localized candles. Try the entrance of Dragonsreach at midnight, then at noon. Up to six stair braziers can cast local shadows. See [interior lights at night](native-lighting.md#interior-lights-at-night) for the settings and limits.

## How the look changes

- **Outside** — 61 original weather records are grouped into 11 families. The exterior settings blend through time and weather changes. Sun, ambient color, cloud shadows, sky radiance, fog and camera controls work together. Skyrim still chooses the next weather, precipitation and storms. An unrecognized weather has no authored family treatment.
- **Inside** — 515 cells use 17 room profiles. A general interior treatment covers unlisted interiors. Tagged windows use the current time and recent exterior conditions. On a cold indoor start the system can light windows from time alone. The engine's real light bulbs still affect stealth. Added emitters are visual only.
- **GI** — the preset starts at four cascades, two near-field cascades, 4 px spacing, ten steps and AO power 1.0. It uses the DX11 trace path, Skylighting and the Dynamic LOD world proxy where available. An interior cache reuses recent indirect light. Glossy GI, vanilla SSAO and frame generation start off.
- **Camera** — histogram exposure, edge protection, bloom highlight rolloff, and color grading run in RS. Keep another tonemapper or automatic exposure pass out of the chain.

## Optional Effects 11

The preview with Effects 11 support still starts with RS Post Processing. [Install and select an Effects 11 preset](switch-post-processing.md) to change the post-processing pipeline while keeping the current lighting pack. Switch back with **Post Processing**. Both choices work without an ENB graphics injector.

## Outdoor haze

In Post Processing mode, open **Lighting → Linear Lighting → Atmosphere**.
Choose **Clear Air** to see farther down streets while keeping mist on distant hills.
**Reset Atmosphere** returns all five controls to 1. Save to keep your changes.
The controls apply after outdoor weather and time of day blend, leaving interiors alone.
Physical Sky and Exponential Height Fog use their own controls.

| Control | Effect |
| --- | --- |
| Atmospheric Clarity | Raise it to thin haze in the foreground. |
| Distance Fog | Lower it to push the fog farther away. |
| Sun Scattering | Lower it to soften outdoor volumetric light rays. |
| Fog Color Saturation | Lower it to reduce color casts in the fog. |
| Weather Intensity | Raise it to keep more haze during rain, snow and mist. |

## Optional flames

In **Lighting → Sparse Volumetrics**, keep **Replace wood fires and braziers** on. The standalone package includes hearth replacement by default for all four scene packs — **Rogue Native**, **Rogue Native - Darker Interiors**, **Rogue Lux** and **Rogue Weather**. Keep Light Limit Fix loaded and use the flat-screen DX11 path.

- Recognized braziers, hearths, campfires, cooking fires, giant fires and forges get wind-driven flames. Giant fires follow the taper of the wood, including the shorter Embers XD pile. The first frame of a newly visible wood fire can show its original effect.
- **Replace carried and mounted torch flames** follows the live torch in either camera view. The flame wraps around the cloth as the shaft tilts. It also covers dropped torches and supported wall mounts.
- **Replace candle flames** gives standard candle wicks a small, separate flame with a blue base. Both attachment options work under the wood fire switch.
- **Simulate hearth smoke (experimental)** starts off. The game or your installed meshes supply the smoke. The fluid simulation costs extra GPU time, can misread the wind and has no map of interior ceilings. Leave it off to skip its simulation and grid allocation.

Spells, cold coal beds, unfamiliar meshes and effects outside the draw budget keep their original appearance. Embers XD users can keep the logs, sparks, ash and heat distortion. To compare the flames, toggle **Sparse Volumetrics** off and on. Keep **Brazier Shadows** and **Hide Embers XD Fire Discs** fixed. Try a stair bowl in Dragonsreach, then stand outside in wind. The flame base stays over the coals and the tips bend with the gusts.

## Water surfaces

In **Water → Water Effects**, the Rogue presets use three controls. Try the ford near Riverwood at midday and a low view over Lake Ilinalta before changing them.

| Control | What to look for |
|---|---|
| **Depth-Based Water Color** | Bends the view of the bed at the surface. Underwater detail gives way to the water type’s color as the path gets longer. At the default **Water Clarity** of 4.1 m, about 37% of green light from the bed survives a 4.1 m path. Lower this distance for murkier water. |
| **Current Detail** | Adds small ripples that follow an existing flow map. The larger waves, rain and nearby wakes retain their own motion. |
| **River Foam** | Adds streaks to recognized rapids. Waterfalls, spray particles and unrelated effect meshes keep their existing appearance. |

The optics require an outdoor water surface with depth and refraction. The shader uses what the camera can see, so it reduces the offset at screen edges and rejects foreground objects. It cannot reveal rocks hidden behind the bank. The settings leave water levels, collision and the ripple grid unchanged. No extra water plugin is required. Replacers can supply different colors, normals, meshes or flow maps, so compare them at the same hour before adjusting clarity.

## Skin and eyes

In **Characters → Subsurface Scattering**, the Rogue presets select **Burley** with **Millimeter Diffusion** and 16 samples. The filter spreads diffuse light across the skin, letting red travel farther than green and blue on the human profile. Projection and camera distance determine the screen radius. Highlights and surface detail remain separate. Turn **Millimeter Diffusion** off to compare the earlier Burley filter.

In **Characters → Advanced Skin**, try **Enable Eye & Face Polish** at conversation distance. **Eyelid Shadow** softens the bright strip under the upper lid. Set it to zero to skip the extra depth reads. It targets recognized environment-mapped FaceGen eyes on flat screens. Custom eye shapes and textures may keep the original shading. If highlights are too strong, reduce **Eye Wetness & Reflection** or **Face Micro-Specular Crispness** before changing the overall exposure.

With eye polish active on matched FaceGen eyes, the cornea keeps its reflection in rain. The general wetness pass skips that eye mesh so it cannot paint a bright line across the lashes. **Skin Wetness** still affects the face and hair.

Keep a compatible set of head and body textures. Scattering can soften a shadow across a cheek, but a mismatch in the neck textures or normals can still leave a seam.

## Tune a scene

Open **Light Limit Fix → Inspect native lights**. Select a marker and try **Source strength** or **World offset**. Zero strength mutes that supplemental emitter. **Save light edits** writes `NativeEmitters.json` to the current RS profile. To undo an edit, choose **Use catalog values** and save the light edits again. The source catalog and game records stay intact.

For a visual comparison, hold the camera still and use **Hold Reference** in Post Processing. Change one setting, then drag **Reference on Left**. **Replace Reference** takes a new sample and **Clear Reference** releases it. This is a session-only view for flat-screen SDR on DX11 without frame generation.

For weather checks, open the feature's **Debug** tab. **Procedural Lightning** can trigger a test strike outside. **Snow Cover** shows accumulation and snowfall density. **Snow Deformation** shows recent prints and lets you clear them. Weather changes take time to change the snow on the ground.

### Author a variant

Copy `SKSE/Plugins/CommunityShaders/Presets/Rogue Native` under a new pack ID. Rename the manifest, its display name and the three interior filenames to match. Keep the original pack intact for comparisons.

- `Baseline` holds ordinary feature settings. `InteriorOnly` starts the interior treatment.
- `Weather/Families.json` maps named controls to feature settings. A family lists its plugin-local forms and a three-channel window transmission multiplier. Its `exterior.base` values apply in the day. Dawn, Sunrise, Sunset, Dusk and Night supply changes to those values. For example, adjust `FogDistance` in one family's base to change the reach of the existing fog. Check both ends of the fade in game.
- `Locations/Rooms.json` maps lists of plugin-local cell keys to settings. The example `0x133C6~Skyrim.esm` is the Sleeping Giant Inn. A cell belongs to one room group. Keep edits sparse and use numbers for leaf settings. Specific location and personal scene edits can refine these settings.
- Per-source rules are under `SKSE/Plugins/CommunityShaders/AreaLights`. Use a separate file with a unique rule ID for an additional source. Permanent reference keys include their owning plugin.

The [lighting guide](native-lighting.md) covers rule syntax, light budgets and occlusion limits. The [post-processing guide](native-post-processing.md) covers bloom, exposure and LUT blending. The [GI guide](native-rcgi.md) covers the cache and its limits.

## Scope and troubleshooting

If the menu never appears, check the RS log for **Incompatible DLL**. Examples include EVLaS, AELAS, Skyrim Upscaler and SSE ReShade Helper. Remove the reported conflict from the active profile and restart. The preset uses the built-in DX11 GI path. The separate DXC download is optional for SM 6.6.

Use one texture streamer. If you use the RS Texture Streaming feature, turn off the separate Hardware Texture Streaming plugin and the streaming option in SPS. Restart the game after a change. The [streaming notes](texture-streaming-compatibility.md) explain which settings control this.

The pack targets original game records and geometry. Rebuilt interiors, changed window meshes and replacement weather records can need their own rules or tuning. Supplemental lights have bounded reach and approximate occlusion. They do not cast a full dynamic shadow from every object. Scene history needs a few frames after a load or fast turn. For performance comparisons, wait until compilation has finished, use the same view and resolution and compare GPU milliseconds with frame generation off. Try a lower native light budget or larger GI probe spacing first.

For reports, include the game version, resolution, RS feature settings, location, time, weather and a short camera path. The log is in `Documents/My Games/Skyrim Special Edition/SKSE/CommunityShaders.log`. A screenshot from the same view with one change at a time is helpful.
