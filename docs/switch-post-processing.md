# Switching between Rogue Shaders and Effects 11

Use this if you already have an Effects 11 look you like. The RS preview with Effects 11 support includes the loader and RS shaders. You supply the preset and its required assets. [Rogue Native](rogue-native.md), [Rogue Lux](rogue-lux.md) and [Rogue Default PS](rogue-weather.md#rogue-default-ps) start with **Post Processing** and work without any FX files.

## Install the preset

1. Use a single RS build that includes `Shaders/Features/Effects11.ini` and `Shaders/Effects11/`. For a source build, pass `--include-effects11` to `tools/package_rogue_native.py`. Keep the DLL and shaders from the same build. Keep ENB graphics injectors disabled.
2. Create a separate mod in your mod manager for each preset. Give it a distinctive folder name. Put the preset's `enbseries.ini` and the whole matching `enbseries` folder side by side in that folder. Preserve the internal paths of the author's textures, includes, lookup tables, weather files and shader settings. If the author supplies an update over a shader core, install both in the same preset directory in the specified order.
3. Start Skyrim through SKSE after changing mods. In **End → Post-Processing → Post Processing**, an older profile may offer **Enable Effects 11 on next launch**. Click it, save, quit Skyrim and launch again.

Example layout in Skyrim's virtual Data directory

```text
Data/
  SKSE/Plugins/CommunityShaders/Effects11/Presets/
    My preset/
      enbseries.ini
      enbseries/
        enbeffect.fx
        enbeffect.fx.ini
        Textures/
        ...other preset files
```

For an existing **Legacy** setup, keep `enbseries.ini` and `enbseries/` together under Data or the game root. A complete pair in Data takes precedence. You can also select the FX component of a unified RS pack. The library selector leaves your current lighting pack in place.

### Encrypted shaders

Some presets use encrypted FX. These need a compatible standalone compiler. See [Kitsuune’s notes on ENB Extender](https://kitsuune.pages.dev/blog/updates/september-2026/). The private Skyrim 1.6.1170 tests used [KiLoader](https://www.nexusmods.com/skyrimspecialedition/mods/99404) 1.2.2 and [ENB Extender](https://www.nexusmods.com/skyrimspecialedition/mods/99406) 1.6.0 for the matching runtime. The older 1.4.3 build expected an injector. Follow the authors’ instructions for your runtime. No compiler plugin, ENB binary or third-party preset is included in the RS archive.

## Change the look

1. Open **End → Post-Processing → Post Processing**. Choose **Effects 11 preset** and pick the installed look. The first compile can take several seconds. If the Effects 11 editor has pending changes, save or revert them in the editor first.
2. Compare the same view with **Post Processing** and **Effects 11** in the top row. The default shortcut is **Shift + Numpad \*** once an FX preset has compiled. **Vanilla** returns to the game's post processing. Wait for the shader cache after a pipeline change.
3. Click **Save** in the RS menu to remember your mode and preset in this profile. Selecting a library entry does not rewrite the preset's INI. Saving edits from the separate Effects 11 editor can write preset files. Back them up before editing.

Applying a complete lighting pack again can select its preferred pipeline. Choose Effects 11 again afterward if needed. Each FX preset has its own exposure, bloom and color response. Compare an interior and a bright exterior before adjusting the lighting pack. Rogue presets preserve your upscaling and frame generation choices.

## Troubleshooting

| What you see | What to check |
| --- | --- |
| No Effects 11 section | Confirm the matching RS support files are present. Check the feature's load-at-boot switch. |
| **Add an Effects 11 preset** | Check the folder layout, then use **Scan for presets**. Restart after changes to a mod manager's virtual files. |
| Gray entry | Hover over it for the missing file. A library entry needs the INI, the series directory and an executable main effect. |
| Compile error | The selector tries to restore the last working look. Review the first error in `CommunityShaders.log`, then check shader dependencies, includes, texture paths and optional compilers. |
| Saved preset unavailable | RS falls back to native post processing when available. Restore the original files and restart, select another look, or choose **Keep current mode and forget missing preset** and save. |
| Different result from an ENB screenshot | Effects 11 runs compatible FX stages. The rest of the renderer, input buffers, weather and light placement can differ. Compare the same scene and time of day. |

These tests cover flat-screen SDR on Direct3D 11 through DXVK. A successful main effect does not guarantee that every optional effect, weather combination or third-party add-on works. Test an interior, a bright exterior and a weather transition before settling on a look.
