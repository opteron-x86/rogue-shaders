# Rogue Lux

Rogue Lux is an optional preset for [Lux](https://www.nexusmods.com/skyrimspecialedition/mods/43158). Lux places lights and projects daylight. Rogue Shaders adds shadows to selected nearby fixtures and handles indirect light, exposure, color and weather. The installer and expansion plugins for Lux are separate downloads. For a setup that runs with the original game lighting, choose [Rogue Native](rogue-native.md).

## Install

1. Follow the [RS installation steps](rogue-native.md#install-and-try-it) for SKSE, the game libraries and the RS package. Keep the DLL, feature files and shaders from one build together. Enable TerrainHelper.esp. Use a separate mod manager profile and a compatible save for changes to your plugin list.
2. Install Lux and its required resources. Enable **Lux.esp** and the [Lux patches](https://www.nexusmods.com/skyrimspecialedition/mods/113002) that match your installed interiors. Load each patch after both of its parents. Lux Orbis and Lux Via are optional for streets and roads.
3. Start with the standard Lux lighting templates, standard windows and the **Effect lighting without PARTICLE** options for beams and mist. Leave optional architecture splits off when Light Limit Fix is active. If you use a material patcher, regenerate its output after changing Lux, the window meshes or the interior patches. Old generated meshes can override the new geometry.
4. Keep other interior lighting overhauls and duplicate window or fire lights out of this profile. No ENB injector, Lumina, Effects 11, Light Placer or inverse-square plugin is required. Use the original weather records for the reference look.
5. Start with SKSE. Open **End → Presets → Rogue Lux → Apply Preset**. On a clean installation RS starts with Rogue Native. Choose **Use Preset Values** for overlaps if you want the reference look. Check for personal exposure overrides in individual cells as well. Save and restart if prompted.
6. Confirm the preset is active. Open **Lighting → Light Limit Fix** and check **Preserve Placed Lighting** and **Enable Local Light Shadows**. In the Temple of Kynareth at midday, look for the window lattice on the floor. At midnight, walk down the Dragonsreach stairs and look at the shadows cast across the steps. Test a mine with and without a torch.

## What changes indoors

**Preserve Placed Lighting** leaves window lighting, room fill and colored light placement to Lux. RS no longer places its own window panels over the same architecture. It also leaves the saved fixture edits for Rogue Native alone. The preset [hides supported glow discs and low mist sheets](native-lighting.md#placed-interior-effects) while retaining beams, distance fog, flames and smoke. To check a candle, toggle **Hide Interior Glow Orbs**. The soft disc should disappear while the wick stays lit.

The original bulb supplies the color and animation when a placed light gains a shadow. RS attaches a depth map to it during rendering. It checks the reference, base object, light type and nearby loaded fixture. Steady Nordic torches and Dwemer lights have stricter checks. A nearby fill light, a carried torch or a conditional lamp is insufficient on its own. A separate rule covers six specific fire and bowl pairs in Dragonsreach when the fire has no nearby light. Moving a complete pair in a remodel can still work. Replacing the references can invalidate that rule.

| Light Limit Fix setting | Starting value | What it changes |
| --- | ---: | --- |
| Placed Light Shadows | 6 | Upper limit on extra shadows for qualifying lights. Set to 0 to test the unmodified shadow assignment on these lights. |
| Brazier Shadows | On | Adds local light and shadow at verified, otherwise unlit stair fires. Disabling this can also remove their added light. |
| Brazier Intensity | 0.74 | Scales the light RS adds to those braziers. |
| Candlelight Falloff | On | Keeps candlelight close to the source. Chandeliers have a wider falloff. Existing inverse-square lights skip this adjustment. |
| Small Candlelight | 0.86 | Reduces the brightness and reach of small matched candle lights. Set to 1 for the original scale. |
| Skip CS Light Window Fill | On | Suppresses recognized non-shadowing CS Light interior window lights in the RS lighting path. It does not remove JSON files or suppress every third-party light. |

The local shadow cache has **16 slots** at automatic resolution and uses eight filter samples. At 2048² with 16-bit depth, the slice storage alone uses 128 MiB. The allocator reserves at least four slots for other lights, then accounts for existing casters before adding stair lights and nearby shadows. Occupancy varies with the room, visibility and carried lights. Reduce Placed Light Shadows first if the extra work is too expensive. Reduce shadow resolution for memory pressure. Changing cache settings can require a restart.

## Exposure and weather

The preset pairs histogram exposure and local contrast with a restrained bloom and an OpenDRT tone curve. Fire cores can stay bright while the nearby stone and iron remain visible. Homes and inns allow more adaptation in darkness than mines and crypts. A torch or Magelight is useful in the darker passages. For a specific room, adjust its exposure in the scene editor. A large global exposure change also affects the outdoors.

The 17 room profiles list 515 interior cells. Exterior and sky-lit cells are excluded at load. A new mod cell can inherit a profile from its direct location keywords. For example, a new location tagged with both `LocTypeDungeon` and `LocSetDwarvenRuin` gets the Dwarven ruins settings. Explicit cells win, then the most specific match. Ties and unknown interiors use the general indoor grade. A profile changes light and camera settings. It cannot move windows, repair a blocked opening or place lights to fit new architecture. Install the matching Lux patch for a remodel when available.

Outside, 11 families cover 61 original weather records and blend across six periods. Skyrim controls the weather. Extra weather records need their own mappings for the same treatment. Radiance Cascades GI starts on DX11 with four cascades, 4 px spacing, ten march steps and AO power 1.0. Avoid stacking a second GI or ambient occlusion effect.

## Fire, water and portraits

Rogue Lux shares the [water controls](rogue-native.md#water-surfaces) and [skin profiles](rogue-native.md#skin-and-eyes) with Rogue Native. The [optional flames](rogue-native.md#optional-flames) also work with Lux, Lux Orbis and supported Embers XD fires. Existing lights, logs and coals stay in place. Keep your matching Lux patches for edited rooms. In JK’s Dragonsreach, check the large central fire from the side and the smaller bowls from the stairs.

To try another post-processing look while keeping the Rogue Lux lighting pack, [choose your own Effects 11 preset](switch-post-processing.md). Check its interior exposure and fire controls in the same room. The reference images use RS Post Processing.

## Choosing companion mods

| Option | Recommendation for this preset |
| --- | --- |
| Standard Lux, Orbis and Via | Use as the reference combination. Use patches matching your installed plugins. Keep the default windows unless the mesh and patch are designed together. |
| [Light Placer](https://github.com/powerof3/LightPlacer) | Optional for genuinely unlit objects. Check generated files and the mod manager's Overwrite directory before enabling it. A second source at the same fire can wash out its shadow. |
| [CS Light](https://www.nexusmods.com/skyrimspecialedition/mods/138443) | Select effects individually. The spell plugin and the Light Placer window files are separate. Omit the interior window files with Lux. |
| [Lux CS](https://www.nexusmods.com/skyrimspecialedition/mods/153919) and [ISL Helper](https://www.nexusmods.com/skyrimspecialedition/mods/179132) | A separate lighting setup to compare on a different profile. Use the matching non-Effects 11 option for RS. Changing attenuation and templates together can shift the brightness of whole rooms. |
| [Embers XD](https://www.nexusmods.com/skyrimspecialedition/mods/37085) | Optional. Use its matching patches. A replacement mesh can change which flame and glow filters apply. |

With Lux CS 2.6, the Light Placer rule in `Lux CS - Embers ISL.json` adds lights to the six Dragonsreach fires. If you want RS to handle those fires instead, exclude the six **fire references** from the rule for `fxfirewithembers01_lite.nif`. In a profile-specific copy, append `0x0DCBAA~Skyrim.esm`, `0x0D06C7~Skyrim.esm`, `0x0D06BF~Skyrim.esm`, `0x0D06C9~Skyrim.esm`, `0x0D06C1~Skyrim.esm` and `0x0D06CB~Skyrim.esm` to the light’s `blackList`. Keep the path and filename unchanged so it replaces the original rule. Skip this step with standard Lux.

If a shadow disappears, check that the local shadow cache is active, the light has a nearby matching fixture and there is free capacity. The four original shadow lights in the reference scenes do not impose a four-light ceiling on RS. Authored spotlights and existing shadow casters keep priority. Colored pools from a mod with no identifiable fixture are left in place.

To switch back, use **Disable Preset**, save and select one of the Rogue Native presets in your original lighting profile. Changing presets does not install, remove or reorder plugins. Maintain a compatible save for each plugin list.
