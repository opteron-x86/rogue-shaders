#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Feature.h"

struct ID3D11ShaderResourceView;

/**
 * @brief Beta CORE feature running a real-time Online Neural Radiance Cache (NRC) on the GPU.
 *
 * Trains a compact 4-level multi-resolution spatial hash grid + 16->32->32->3 tiny MLP (1,635 weights)
 * online every frame directly from the live lit HDR scene using Müller et al. Relative-L2 loss and
 * in-place GPU Adam optimization. Automatically executes on DX12 SM 6.6 FP16 wave-cooperative VALU
 * compute (with optional SM 6.9+ Cooperative Vector tier) via DX12Bridge + DX12ShaderCache, falling
 * back seamlessly to DX11 SM 5.0 compute on all GPUs.
 */
struct NeuralRadianceCache : Feature
{
public:
	NeuralRadianceCache();
	~NeuralRadianceCache();

	/** @brief Returns the active NeuralRadianceCache feature instance (or a fallback instance before registration). */
	static NeuralRadianceCache* GetSingleton();

	virtual inline std::string GetName() override { return "Neural Radiance Cache"; }
	virtual std::string GetDisplayName() override { return T("feature.neural_radiance_cache.name", "Neural Radiance Cache"); }
	virtual inline std::string GetShortName() override { return "NeuralRadianceCache"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and bullet list for the feature summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.neural_radiance_cache.description",
					 "Continuously trains a compact world-locked neural radiance field on your GPU every frame, predicting smooth multi-bounce indirect lighting across dynamic interiors and exteriors for GI backends."),
			{ T("feature.neural_radiance_cache.key_feature_1", "4-level multi-resolution spatial hash grid (32-864 units) paired with a 1,635-weight tiny MLP (16->32->32->3)"),
				T("feature.neural_radiance_cache.key_feature_2", "Real-time per-frame GPU Adam optimizer with Relative-L2 loss and zero-stall 3-frame telemetry readback"),
				T("feature.neural_radiance_cache.key_feature_3", "DX12 SM 6.6 FP16 wave-cooperative compute acceleration (SM 6.9+ Cooperative Vector ready) with full DX11 SM 5.0 fallback"),
				T("feature.neural_radiance_cache.key_feature_4", "Exposes smooth multi-bounce Predicted Radiance for Ray Traced GI and Radiance Cascades GI coupling"),
				T("feature.neural_radiance_cache.key_feature_5", "Live convergence loss sparkline, hash utilization readout, and Residual Error Heatmap preview in Debug") } };
	}

	/** @brief Initializes OnlineNRC GPU resources, shaders, and capability probing. */
	virtual void SetupResources() override;
	/** @brief Refreshes DX12/DXC capability diagnostics after reset or resolution changes. */
	virtual void Reset() override;
	/** @brief Resets neural weights and spatial hash table when loading a save or starting a new game. */
	virtual void GameReset() override;
	/** @brief Drops compiled D3D11/DX12 OnlineNRC compute shaders so they recompile cleanly. */
	virtual void ClearShaderCache() override;

	/** @brief Draws settings, active backend tier diagnostics, live convergence telemetry, and Reset Weights control. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws the Debug section with live loss sparkline, hash utilization, and BUFFER_VIEWER_NODE_TITLE previews. */
	virtual void DrawDebugSection() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/**
	 * @brief Runs one online training, Adam optimization, and radiance inference step for the current frame.
	 *
	 * Intended to be invoked once per frame from Deferred::DeferredPasses() immediately after
	 * DeferredComposite so training observes the complete lit HDR frame (kMAIN) alongside the live G-buffer.
	 */
	void UpdateAndInfer();

	/** @brief Returns true when NeuralRadianceCache is loaded and enabled. */
	bool IsActive() const { return loaded && settings.Enabled; }

	/** @brief Returns the smooth Predicted Multi-Bounce Radiance SRV (R16G16B16A16_FLOAT) for GI coupling, or nullptr when inactive. */
	ID3D11ShaderResourceView* GetPredictedRadianceSRV() const;

	/** @brief Returns the Residual Error Heatmap SRV (R16G16B16A16_FLOAT), or nullptr when inactive. */
	ID3D11ShaderResourceView* GetErrorHeatmapSRV() const;

	/** @brief Returns the configured multi-bounce indirect blend strength for RayTracedGI & RadianceCascadesGI coupling. */
	float GetMultiBounceStrength() const { return IsActive() ? settings.MultiBounceStrength : 0.0f; }

	struct Settings
	{
		bool Enabled = true;
		bool PreferDX12Compute = true;
		bool FullResInference = false;
		bool EnableErrorHeatmap = true;
		uint32_t TrainingSamplesPerFrame = 2048u;
		float LearningRate = 0.01f;
		float HashScale = 1.0f;
		float MultiBounceStrength = 0.65f;
	} settings;

private:
	void ClampSettings();

	static inline NeuralRadianceCache* s_instance = nullptr;
};
