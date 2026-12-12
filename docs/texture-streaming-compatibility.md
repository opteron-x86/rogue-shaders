# Texture streaming compatibility

Run one texture streamer at a time and restart Skyrim after changing the selection. If you use RS Texture Streaming, disable other texture streamers. For SPS, set both `bEnabled=false` and `bLoadReduced=false` in the effective `[TextureStream]` section. Other SPS features can stay enabled.

If you prefer an external streamer, disable the RS Texture Streaming feature at boot. Confirm that the log says `Feature 'TextureStreaming' is disabled at boot.` The in-game switch leaves the hooks installed.

RS skips resources marked `D3D11_RESOURCE_MISC_TILED` and logs the first live tiled texture it encounters. The owner controls tile residency and shader resource views. Ordinary textures with just `RESOURCE_CLAMP` remain eligible. Other plugins can still intercept ordinary textures or return invalid resources.

In one Skyrim AE 1.6.1170 test on DXVK with a Radeon RX 7900 XTX, the Bannered Mare had missing surfaces with Hardware Texture Streaming 0.1.9 even when RS Texture Streaming and SPS streaming were off. Disabling Hardware Texture Streaming restored those surfaces. The tiled-resource check alone cannot address that case.
