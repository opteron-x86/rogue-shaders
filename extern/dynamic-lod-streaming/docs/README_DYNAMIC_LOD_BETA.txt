Dynamic LOD for Rogue Shaders
=============================

Dynamic LOD is built into Rogue Shaders for Skyrim SE and AE. It streams
terrain, trees, objects, grass, lights and effects from your active load
order. See USER_TUNING_GUIDE.md for settings and performance tips.

Installation and first launch
-----------------------------
1. Install Rogue Shaders with Dynamic LOD and the prerequisites for your
   Skyrim version. No separate Dynamic LOD patch is needed.
2. Disable generated DynDOLOD, xLODGen and TexGen outputs and offline Terrain
   Shadows heightmaps. Keep the borderland .btr and .bto files supplied by
   new-land mods such as Beyond Skyrim: Bruma.
3. Launch Skyrim through SKSE. Press End and open LOD → Dynamic LOD.
   The Auto quality preset selects a tier based on your GPU's VRAM.

Dynamic LOD scans your load order in the background and reuses cached assets
on subsequent launches. The default folder is %LOCALAPPDATA%\StreamLOD.
To change it, open Cache & Stats → Disk Cache Manager, choose a dedicated
writable Cache Folder and select Apply.

Under World & Effects → Distant Grass LOD, Auto-Generate Grass Cache (Built-In)
generates missing grass data. Existing NGIO .cgid caches are optional.

Highlights
----------
- Distant Terrain (CDLOD + Cascaded Virtual Texturing + 4K Horizon Atlas):
  smoothly morphed terrain rings from the active cell edge to the horizon with
  steep-slope/snow micro-detail, seamless active-cell blending, and a live
  16-bit heightmap feed directly into Terrain Shadows (no offline `.dds`
  heightmap packs required).
- Distant Trees (Near 3D Meshes + 360-Degree Octahedral Impostors): simplified
  near-ring 3D trees cross-fade seamlessly into GPU-baked hemi-octahedral
  impostors with depth parallax, wind/lighting parity, and water reflections.
- Distant Static Objects (3-Tier GPU-Instanced LOD): streams mountains, cliffs,
  castles, forts, cities, ruins, and exterior camps straight from your
  installed NIFs and vanilla/TruePBR textures with landmark protection and
  GPU frustum + Hi-Z occlusion culling.
- Distant Lights & Animated Effects: distant night point-light glows,
  waterfalls, river rapids, campfires, smoke, and GPU-animated windmills and
  waterwheels with exact TAA/DLSS/FSR motion vectors.
- Full World & Mod Ecosystem Integration:
    * Seasons of Skyrim (`Data/Seasons/*_WIN.ini` and `SnowOverSkyrim`) with
      automatic calendar tracking and live season overrides
    * Base Object Swapper (`*_SWAP.ini`) and live `EnableParent` tracking
    * Exterior worldspace LOD visible from inside walled cities (Whiterun,
      Solitude, etc.)
    * Automatic borderland preservation for partial-LAND new-land mods
      (e.g., Beyond Skyrim: Bruma)
    * Drop-in JSON rules (`StreamLOD/rules/*.json`) for mod author overrides
    * Full lighting, weather fog, snow cover, wetness, IBL, Cloud Shadows,
      Terrain Shadows, and water reflection parity
- One-Click Presets, Adaptive LOD & Cache Manager: Auto VRAM-aware quality
  presets (`Auto / Performance / Balanced / High / Ultra / Custom`), opt-in
  Adaptive LOD FPS/GPU-budget governor with landmark protection, an organized
  6-tab UI (`End -> LOD -> Dynamic LOD`), and automatic 8 GB LRU disk cache
  management with selective clearing.

Bug reports
-----------
Include your Rogue Shaders and Skyrim versions, GPU and VRAM, relevant mods,
and CommunityShaders.log. For visual issues, add screenshots and coordinates.
For performance issues, include timings from Cache & Stats → Live Performance
& Status. Include the Crash Logger report if Skyrim crashed.

Licensing
---------
Rogue Shaders is an independent fork of Community Shaders. The plugin and
shader integration are distributed under GPL-3.0 (COPYING.txt) with the
modding and linking exceptions in EXCEPTIONS.md at the repository root.
The Dynamic LOD core is MIT-licensed. See extern/dynamic-lod-streaming/LICENSE
for the copyright and permission notice.
