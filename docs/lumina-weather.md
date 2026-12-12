# Lumina Weather

Lumina Weather is an optional Scene Manager preset for NAT.CS III. It keeps [Lumina Native](lumina-native.md)'s six Baseline files, indoor exposure controls, Sky Sync, ACEScg and OpenDRT. Skyrim still selects the weather. The preset changes three camera controls as weather and time change. It adds no shader passes.

## Compare the two presets

Use the same save, view direction, game hour, display mode and resolution. Keep **Lumina** enabled for local shadows. Choose **Post Processing** and switch the other active Baseline and scene pack between **Lumina Native** and **Lumina Weather**. Keep GI, the Effects 11 post-pass and any other weather overrides off for this comparison. The two presets can be compared with the same DLL. Comparing the previous DLL separately tests the engine changes.

Use the load order in [Lumina Native](lumina-native.md). The family file requires `NAT-ENB.esp` and `NAT-CS.esp` and skips the entire family layer with `NAT-CS.ENB.esp` active. The plugin check tests presence. It cannot tell whether a later plugin changed a weather's appearance.

In **Scene Manager → Debug → Weather**, expect 72 forms without Helios. The log should include `Loaded 9 weather families for 72 exterior and 0 window forms`. Absence of a family on a special weather is expected. Look at the plugin keys and the current and previous IDs at the last resolve. The live game weather can differ from the applied weather indoors. The rain and wetness values are separate when Wetness Effects is running. With it disabled, the wetness readout follows rain.

| Check | Expected result |
| --- | --- |
| Hold a fixed view as clear sky changes to rain and then a storm | The family weights change smoothly. A flash can brighten the image without immediately changing the adapted exposure. |
| Pan from a face to a snowfield and back, once by day and once at night | Snow stays bright. Check faces for clipping and watch the meter for pumping. |
| Move through fog at dawn and dusk | Sky color comes from NAT. Check that the fog stays visible without turning the foreground gray. |
| Walk from a bright window to a hearth, then visit a sealed dungeon | Without a matched window the room inherits Lumina Native's indoor meter. Check the window flag and the room's shadow detail. |
| Open the map during a weather change, close it, then reload the save | The map weather should never become the outgoing gameplay weather. |
| Visit Blackreach or Apocrypha, then switch back to Lumina Native | The special weather has no family. Changing packs removes generated family rows and preserves user edits. |

## First-pass camera values

These are tuning targets for visual review. Compensation is in stops. Sky weight and highlight suppression use a 0–1 scale. Sunrise and sunset use the day value. Dawn and dusk use the midpoint of day and night. Scene Manager blends across its six periods before blending between weathers.

| Family | Forms | Day EV | Night EV | Sky weight | Highlight suppression | Example weather |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Clear | 22 | 0.00 | −0.05 | 0.32 | 0.45 | SClearSkyCOMA |
| Cloudy | 18 | −0.03 | −0.05 | 0.32 | 0.42 | CloudyCO |
| Overcast | 7 | −0.08 | −0.06 | 0.30 | 0.40 | OvercastCO |
| Fog | 7 | +0.10 | +0.02 | 0.25 | 0.35 | FogCO |
| Fog and rain | 1 | −0.04 | −0.03 | 0.26 | 0.38 | FogRain |
| Rain | 6 | −0.12 | −0.08 | 0.28 | 0.40 | RainFF |
| Thunderstorm | 3 | −0.20 | −0.10 | 0.24 | 0.40 | StormFF |
| Snow | 6 | +0.18 | +0.08 | 0.35 | 0.28 | Snow |
| Blizzard | 2 | +0.12 | +0.04 | 0.30 | 0.26 | Snowstorm |

For a repeatable daytime transition, use the Weather Editor to go from `0x23667~NAT-ENB.esp` to `0x10A23C~Skyrim.esm` with a normal blend. Halfway through the displayed blend, expect compensation −0.10 EV, sky weight 0.28 and suppression 0.425. The applied EV100 graph also reacts to scene brightness. Its value is distinct from the compensation shown in the resolver.

## Window weather

Helios is optional. When its two plugins are loaded, 18 explicit pairs reference `Helios_NAT III.esp` and Riften fog references `Helios.esp`. These match editor names in the plugin files. They still need observation in game. The 53 candidate pairs based only on a master's old name are omitted, as are the 27 special and 12 Solstheim weather records.

The actual indoor weather form must match a pair and the cell must have the interior, show-sky and use-sky-lighting flags. A mapped window changes only exposure compensation, by at most 0.06 EV in daylight and zero at night. An unmatched endpoint fades to the room's settings. A sealed room never applies these weather entries. RS does not force a weather, patch a cell or change Helios's lighting.

For example, `0x9BD~Helios_NAT III.esp` is paired with `0x23667~NAT-ENB.esp`. The exterior key shown beside the family is a diagnostic. It never substitutes the outdoor profile for the window profile.

## Authoring

Edit [Weather/Families.json](../package/SKSE/Plugins/CommunityShaders/Presets/Lumina%20Weather/Weather/Families.json) and reload the preset. Version 1 targets one feature and setting path per manifest. Each family supplies a map from plugin-qualified exterior keys to optional window keys. A null value means exterior only. Each profile needs a numeric `base` group and can replace individual values in `Dawn`, `Sunrise`, `Day`, `Sunset`, `Dusk` or `Night`. Other periods inherit the base. The usual Scene Manager policy and catalog ranges apply.

Discovery expands the manifest into ordinary overwrite entries once. An exact weather folder selects its own flat or periodic mode and wins for the same property and period. User edits, deletions and mode choices take precedence within the weather layer. Location overrides resolve last. A missing optional plugin contributes no forms. A duplicate resolved ID, an unknown period or an invalid setting rejects the family layer. The rest of the preset can still load. Export copies the family file and writes separate weather files for exact edits.

Scene Manager uses full form IDs. Effects 11 keeps its own time curves, location remaps and legacy 24-bit lookup. The weather readout shows the effective hexadecimal ID and decimal ENB index when Effects 11 is initialized. Check the warnings about collisions and light-plugin load order before tuning a legacy preset. Index zero can indicate an unlisted weather or that multiple weathers are disabled.

## Host checks

After the Linux cross-build has prepared local headers, run the standalone test from the repository root.

```sh
g++ -std=c++20 -Wall -Wextra -Werror -pedantic -I src -isystem .local-sysroot/vcpkg/include tests/WeatherFamilies.cpp -o build/test-weather
build/test-weather 'package/SKSE/Plugins/CommunityShaders/Presets/Lumina Weather/Weather/Families.json'
python3 -m unittest discover -s tests
```

The host test exercises the compiled manifest, optional plugins, invalid data, legacy mode inference, a disappearing outgoing weather, and window transitions in both directions. The Python suite checks the actual catalog and compares both presets' Baseline and indoor files. Neither test loads a Skyrim save.
