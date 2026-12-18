# Rogue Default PS

Rogue Default PS pairs Default Physical Sky exteriors with Rogue Lux-style interior lighting, exposure and room profiles. It works without Lux.esp or any other ESP. Skyrim selects the weather, and the preset applies per-weather files and time-of-day adjustments.

On a fresh profile, Rogue Shaders selects this preset automatically. On an existing profile, open **End → Presets → Rogue Default PS → Apply Preset** and restart if prompted. You can replace it by applying a third-party scene preset from the same menu.

## Rendering defaults

- Clouds use a march step scale of 1.5. Volumetric Lighting runs indoors only, where the preset also disables exterior height fog.
- [Radiance Cascades GI](native-rcgi.md) prefers DX12 compute with four cascades, two near-field cascades and eight ray steps.
- Local shadows, lens flare and vignette start off. [Post Processing](native-post-processing.md) works without Effects 11.

Applying Rogue Default PS preserves your upscaling and frame generation settings.
