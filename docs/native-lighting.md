# Rogue Native lighting

Choose **Rogue Native** to light supported fixtures directly from the game. The preset enables **Lighting → Light Limit Fix → Rogue Native Lighting**, polygonal and tube area lights, and local shadows. It uses a 2,304-unit scan distance and a 12-light budget. Older presets leave the native switch off and keep their existing area-light catalog. If you select the preset mid-session and the local shadows panel requests a restart, save the preset selection and restart Skyrim once to install the shadow hooks.

**Window Light** scales the light cast into a room. **Fire and Candlelight** controls flames and candles separately from Dwemer lamps and daylight. Set a lower **Native Light Budget** to reduce the number of area lights evaluated per pixel. The budget runs from 1 to 32 and does not consume local shadow slots.

## What lights a room

The [fixture catalog](../features/Light%20Limit%20Fix/AreaLights/native.json) targets lit meshes. For example, an imperial brazier bowl is just a bowl. The placed fire effect inside it produces light. Cold embers, empty lanterns, unlit sconces, disabled references and invisible roots are excluded. The selection uses the model paths and measured flame or candle attachment locations from the original game. The [window catalog](../features/Light%20Limit%20Fix/AreaLights/rogue-rooms.json) uses the placement and dimensions of glass within each supported wall or roof.

Game bulbs continue to affect actors, stealth and shadows. Native emitters supply additional visual lighting through deferred shading. They never create game references, replace a bulb, or claim a shadow map. A nearby active placed bulb reduces the supplemental fixture's contribution to zero at its center. This test uses placed references so that turning the camera away from an engine light does not brighten its fixture.

A receiver in a neighboring room is clipped against the emitter's oriented room bounds. Looking through a doorway still reveals the lit surface beyond. In interiors without usable bounds, window reach is capped at 384 units and other fixtures at 256.

When an interior has no room markers, each light can cast a soft shadow behind **one nearby wall or floor panel**. The [15 supported models](../src/Features/LightLimitFix/NativePolicy.h) include Whiterun lofts and free-standing walls, Windhelm walls and floors, Riften partitions and an Orc longhouse divider. The shader compares the receiver and fixture in world space. Turning the camera leaves the chosen panel in place. The shadow ends at the panel edges and retains a little light through the plank loft.

This approximation cannot account for every wall, actor or prop. It uses the loaded reference transform and the original mesh bounds. Door and window openings, stairs and railings are excluded. The base and placement records must come from the official masters. Replacements that retain the same model name and records but change the shape can still cast the original panel shadow. With more than 256 matching panels in a scan, the renderer skips panel shadows for that scan. Authored room bounds continue to take precedence.

When the visible set exceeds the budget, apparent size, distance, intensity and author priority determine which lights contribute. An active fixture has a 20% score advantage. Up to a third of the budget stays available for other visible rooms, and the busiest room can take unused slots. A displaced light fades out before its replacement fades in. Flame flicker does not influence selection.

## Placed interior effects

The original game often places a bright disc above a candlestick or a textured plane across a hallway. These objects draw independently of the light. **Lighting → Light Limit Fix → Hybrid LTC Area Lights → Rogue Native Lighting** offers three switches while native area lighting is active.

| Switch | Hidden objects | What stays visible |
| --- | --- | --- |
| Hide Interior Glow Orbs | Round fill and flat glow discs | Flames, light on nearby surfaces and camera bloom |
| Hide Low Interior Mist | Dry, flat floor mist sheets | Distance fog, drifting swirls, steam, smoke and water spray |
| Hide Painted Light Beams | Slow fog beams placed at windows | Window light, shadowing and the volumetric lighting pass |

The switches default to off outside the native presets. Both presets enable the first two. **Rogue Native - Darker Interiors** also enables the third. Toggling a switch affects subsequent draws. It leaves the reference, its light and the save intact.

The filter checks the current interior, an official reference and base record, the exact base ID, model path and effect texture. It skips objects from other plugins, dynamic objects and unknown owners. A loose replacement using the same original paths can still match. If a custom interior needs its own mist or glow removed, inspect that mod's records. Reducing bloom or turning off all fog will affect unrelated scenes.

## Daylight

Tagged windows receive the retained exterior weather and the current time of day. The system works from the indoor time curve when no daylight is available. A window can still receive daylight when it has a game emittance source.

A separate material check targets emissive glass on eligible game references. It multiplies existing emission on eight known diffuse texture paths and leaves adjacent wood, masonry, glass without emission and other texture paths alone. A texture replacement using the same path can still receive the tint. Glass without an assigned source follows time and weather. Skyrim's two stock FX sunlight regions already change with time, so they receive the weather multiplier alone. Both the source and its associated weather must be official winning records. Other assigned sources, including inverted day/night magic and regions supplying exterior weather, retain their original pane emission. The game material itself is never rewritten.

## Creating a rule

Place JSON under `Data/SKSE/Plugins/CommunityShaders/AreaLights`. The fallback directory is `Data/AreaLights`. Each directory is scanned in filename order. The first occurrence of a rule ID wins within its catalog. Native mode only reads rules from documents containing `"native": true`. A custom match for a specific reference takes precedence over a generic mesh rule. This example illustrates a hypothetical panel in a custom plugin.

```json
{
  "native": true,
  "emitters": [
    {
      "id": "inn_east_pane",
      "match_cells": ["0x810~MyInn.esp"],
      "match_refs": ["0x845~MyInn.esp"],
      "scope": "interior",
      "time_mode": "interior_window",
      "shape": "quad",
      "local_offset": [0, 64, 90],
      "axis_u": [1, 0, 0],
      "axis_v": [0, 0, 1],
      "width": 52,
      "height": 96,
      "two_sided": true,
      "color": [1, 0.96, 0.88],
      "intensity": 1.0,
      "max_distance": 340,
      "priority": 1.5,
      "merge_radius": 32
    }
  ]
}
```

- Use the local **placed reference** ID and its originating plugin. A base object ID cannot identify a single placement. An invalid or empty reference or cell list rejects the rule.
- Omit `match_refs` for a generic rule. Use `match_models` or `match_editor_ids` for case-insensitive substring matching, with `exclude_models` and `exclude_editor_ids` for exceptions. Prefer an unambiguous path ending with the complete mesh filename. Editor IDs are not available for every record.
- `match_cells` filters the current cell. Among model matches, a cell-specific rule wins, then higher priority. Choose `interior`, `exterior` or `any` for `scope`.
- Dimensions and local offsets use game units, rotated and scaled with the mesh. A tube uses `axis_u` for its length and a separate `tube_radius`. For disks and quads, supply two perpendicular axes.
- Choose `fire`, `candle`, `window` or another name for `group`. Matching groups can merge when their centers are closer than the larger `merge_radius`. Exact reference rules win, followed by priority, then the lowest reference ID. Separate known rooms never merge.
- Use **Light Limit Fix → Debug → Reload Area Light Catalog** to refresh rule files. The debug section counts candidates, nearby bulbs, room bounds, duplicate matches and linked pane shapes.

## Per-reference adjustments

Open **Light Limit Fix → Inspect native lights**. Select a row or enable **Show markers** and pick a light. Drag **Source strength** or **World offset** to preview the change. Choose **Use catalog values** to undo that reference’s adjustment. Click **Save light edits** to persist all pending changes.

**Room bounds** identifies a box in the current scan. Its number can change between visits. Use the placed reference ID when writing rules. **Window glass responds to daylight** means the glass can follow the sky independently of whether its projected light is in the current frame budget. Setting the source strength to zero restores the original glass and mutes the extra light. Positive values adjust only the cast light.

A native catalog may include an `overrides` object. Editor saves go into `NativeEmitters.json` inside the current settings profile. Its entries take precedence over catalog overrides. A zero multiplier mutes the supplemental emitter. An offset is added in world axes after rotation and scaling. The valid multiplier range is 0 to 4 and each offset can move ±1,024 units. Reset removes the user entry and reveals any catalog entry. Dynamically spawned reference IDs cannot be persisted.

```json
{
  "version": 1,
  "overrides": {
    "0x845~MyInn.esp": { "strength": 0.85, "offset": [0, -6, 3] }
  }
}
```

With `SettingsProfile.json` enabled, the target is `Data/SKSE/Plugins/CommunityShaders/Profiles/<id>/NativeEmitters.json`. Otherwise the target is under `Data/SKSE/Plugins/CommunityShaders`. A save preserves entries from currently unavailable plugins. Large files use compact JSON to stay within the 4 MiB read limit. If the compact file still exceeds the limit or the filesystem denies replacement, your previous file stays intact and your edits remain in memory. A malformed file disables editing to protect the original. Repair the file and reload the catalog. A catalog reload preserves pending edits.

## Verification

An offline inventory of the installed official masters found 18,945 candidate references in 632 interior cells, including 1,271 windows across 195 cells. All 101 shipped native rules matched at least once. The inventory skipped disabled, deleted and enable-parent references. These counts precede camera culling, proximity suppression, room checks and the frame budget.

On entry to an interior with active native lights, `CommunityShaders.log` records the initial counts and a second sample after two seconds of gameplay. Search for `[LLF] Native settled` and `[LLF] Native glass`. Draw counts depend on the camera. A header showing zero room boxes is expected in interiors without room markers.

In supported unmarked interiors, `[LLF] Native panels` reports how many panels were detected, how many fixtures selected one, and how many of those fixtures are contributing this frame. For example, the Bannered Mare test detected 26 panels and linked 20 of the 33 fixtures. Nine of the 12 active lights used panel shadows at the sampled viewpoint. Turn in place to check that the shadow stays fixed on the far side of a partition.

| Official game interior | Windows detected | Glass linked to native daylight | What to look for |
| --- | ---: | ---: | --- |
| The Bannered Mare | 10 | 10 | Existing sunlight follows clouds. No room boxes. |
| Thalmor Embassy | 26 | 26 | Room bounds, merged fixtures and game bulb suppression. |
| House of Clan Cruel-Sea | 19 | 19 | Upstairs windows follow both time and weather. |
| The Winking Skeever | 21 | 0 | The original external weather controls the glass. |

These are in-game checks with the original architecture and lighting records. Mesh, texture or plugin changes can affect the totals.

- In the Bannered Mare, compare a guest window with a kitchen window and move past the doorway. Check that wood stays unchanged and the window tint follows cloud cover. Compare noon and night in Solitude. In Bleak Falls Barrow compare the lit and unlit Nordic candle bowls.
- [Host checks](../tests/NativeEmitters.cpp) use a C++20 compiler with `src` and the nlohmann JSON headers in the include path. Pass `native.json` and `rogue-rooms.json` as arguments. They cover admissions, 3,000 changes of budget and order, bulb proximity, pane selection and authored rule sanity.
- [D3D11 checks](../tests/NativeEmittersD3D11.cpp) run from an assembled `Shaders` directory. They reflect actual compute and pixel shader buffer layouts and read back receiver tests across a translated, rotated room, a wall with soft side and height edges, partial plank transmission, the highest native slot, range limits and the standard 256-slot path.
