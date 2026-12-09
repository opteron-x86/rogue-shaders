#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Feature.h"

/**
 * @brief Beta CORE feature providing cross-vendor Neural Texture Compression (.rntc + optional LibNTC).
 *
 * Ships a 100% clean-room GPL-3.0 GPU compute decoder for multi-resolution latent-grid .rntc
 * neural material packs (D3D11 SM 5.0 universal path + optional DX12 SM 6.6 half-precision path)
 * alongside a zero-static-linkage dynamic LoadLibraryW adapter for optional NVIDIA LibNTC (ntc.dll).
 * Integrates opt-in with TruePBR material loading and exposes a StreamLOD DDC hook toggle.
 */
struct NeuralTextureCompression : Feature
{
public:
	virtual inline std::string GetName() override { return "Neural Texture Compression"; }
	virtual std::string GetDisplayName() override { return T("feature.neural_texture_compression.name", "Neural Texture Compression"); }
	virtual inline std::string GetShortName() override { return "NeuralTextureCompression"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }

	/** @brief Returns a localized description and bullet list for the feature summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.neural_texture_compression.description",
					 "Decodes compact neural PBR texture archives (.rntc and optional LibNTC .ntc) directly on the GPU, cutting 4-map PBR storage by 4x-8x compared to BC7 DDS while seamlessly falling back to standard DDS textures when absent."),
			{ T("feature.neural_texture_compression.key_feature_1", "Built-in cross-vendor GPU .rntc latent-grid + FP16 MLP compute decoder (D3D11 SM 5.0 and DX12 SM 6.6)"),
				T("feature.neural_texture_compression.key_feature_2", "Optional runtime LoadLibrary adapter for NVIDIA LibNTC (ntc.dll) with DX12 Cooperative Vector capability probe"),
				T("feature.neural_texture_compression.key_feature_3", "Opt-in TruePBR sibling archive interception with automatic per-channel DDS fallback"),
				T("feature.neural_texture_compression.key_feature_4", "VRAM-bounded LRU decoded texture cache with live disk/VRAM savings telemetry"),
				T("feature.neural_texture_compression.key_feature_5", "Built-in synthetic 4-map PBR GPU self-test with live texture previews in Debug") } };
	}

	/** @brief Initializes NTCCodec backend probing, cache budget, and GPU compute shaders. */
	virtual void SetupResources() override;
	/** @brief Advances deferred GPU retirement for evicted cache entries once per frame. */
	virtual void Prepass() override;
	/** @brief Syncs cache parameters and refreshes DX12/DXC capability diagnostics. */
	virtual void Reset() override;
	/** @brief Drops compiled D3D11/DX12 RNTC decoder shaders so they recompile cleanly. */
	virtual void ClearShaderCache() override;

	/** @brief Draws settings, backend capability status, and live disk/VRAM telemetry. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws the Debug section with synthetic GPU self-test and BUFFER_VIEWER_NODE previews. */
	virtual void DrawDebugSection() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Returns true when NeuralTextureCompression is loaded and enabled. */
	bool IsActive() const { return loaded && settings.Enabled; }
	/** @brief Returns true when TruePBR should check for sibling .rntc/.ntc neural material archives. */
	bool IsTruePBRHookActive() const { return loaded && settings.Enabled && settings.EnableTruePBRHook; }
	/** @brief Returns true when StreamLOD DDC loading should query NTCCodec for neural texture archives. */
	bool IsStreamLODHookActive() const { return loaded && settings.Enabled && settings.EnableStreamLODHook; }

	struct Settings
	{
		bool Enabled = false;
		bool PreferLibNTC = true;
		bool PreferDX12Compute = true;
		bool EnableTruePBRHook = true;
		bool EnableStreamLODHook = true;
		uint32_t MaxCacheVramMB = 512u;
		uint32_t SelfTestResolution = 512u;
	} settings;

private:
	void ClampSettings();
};
