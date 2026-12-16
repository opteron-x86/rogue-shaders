#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "SparseVolumetrics/EmitterCatalog.h"
#include "SparseVolumetrics/HearthRenderer.h"
#include "SparseVolumetrics/SparseFluidGrid.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <winrt/base.h>

/// DX11 fluid cards, analytic flames and opt-in sparse 3D combustion.
struct SparseVolumetrics : Feature
{
public:
	using WindFieldParams = SparseFluidGrid::WindFieldParams;
	using SpriteReplacementMode = VolumetricEmitterCatalog::SpriteReplacementMode;

	/** @brief Mirrors FluidCompositeCB in features/Sparse Volumetrics/Shaders/SparseVolumetrics/FluidCompositeCS.hlsl. */
	struct alignas(16) FluidCompositeCB
	{
		float4 halfDimAndFullDim{};
		float4 invHalfDimAndInvFullDim{};
		float4 cameraData{};
		float4 compositeParams{};  // x: depthSigma, y: strength, z: active, w: pad
	};
	STATIC_ASSERT_ALIGNAS_16(FluidCompositeCB);
	static_assert(sizeof(FluidCompositeCB) == 64);

	/** @brief User-configurable settings serialized in Community Shaders settings JSON. */
	struct Settings
	{
		enum class FluidMode : uint32_t
		{
			FluidCards,
			ProceduralAnalytic,
			Ultra3D
		};
		Settings::FluidMode FluidMode = FluidMode::ProceduralAnalytic;
		uint32_t CardBudget = 32;
		float SoftParticleDepthRange = 6.f;
		bool EnableHeatShimmer = true;
		float HeatShimmerStrength = 0.65f;
		bool Enabled = true;
		bool ReplaceHearths = true;
		bool ReplaceTorchFlames = true;
		bool ReplaceCandleFlames = true;
		bool HearthSmoke = false;
		bool PreferDX12AsyncCompute = true;
		uint32_t BrickBudget = 256u;  ///< 128..512 active 16^3 bricks (quantized to multiples of 64)
		float VoxelSize = 10.0f;      ///< Game units per voxel (~14.3 cm at 10.0)
		float FireIntensity = 1.35f;
		float SmokeDensity = 1.15f;
		float SelfShadowStrength = 0.85f;
		float WindCoupling = 1.0f;
		uint32_t SpriteReplacementMode = 0u;  ///< 0 = Augment Vanilla, 1 = Replace Smoke & Mist, 2 = Replace Fire, Smoke & Mist
		bool EnableDynamicSpells = true;

		// Advanced simulation parameters
		float EmitterScanRange = 2800.0f;
		float Buoyancy = 135.0f;
		float Vorticity = 1.8f;
		float DissipationRate = 0.55f;
		float CoolingRate = 1.85f;
		uint32_t JacobiIterations = 6u;
		float CompositeDepthSigma = 18.0f;
	} settings;

	/// Returns whether this frame can supply simulation-driven light feedback.
	[[nodiscard]] bool IsFluidCardsActive() const;
	/// Returns the smoothed emission ratio or the caller's procedural flicker.
	[[nodiscard]] float GetCoupledFlickerMultiplier(RE::FormID a_refID, const RE::NiPoint3& a_pos, float a_fallback) const;

	virtual inline std::string GetName() override { return "Sparse Volumetrics"; }
	virtual inline std::string GetDisplayName() override { return T("feature.sparse_volumetrics.name", "Sparse Volumetrics"); }
	virtual inline std::string GetShortName() override { return "SparseVolumetrics"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SPARSE_VOLUMETRICS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns localized feature summary and key capability bullets for the menu tooltip. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.sparse_volumetrics.description", "Simulate flames and drifting soot on wind-driven fluid cards, or choose Ultra 3D for volumetric fire, steam and waterfall mist."),
			{ T("feature.sparse_volumetrics.key_feature_1", "Soft flame edges, heat shimmer and firelight that follows the simulated flame"),
				T("feature.sparse_volumetrics.key_feature_2", "Physical fuel combustion, blackbody fire emission, vorticity confinement, and player/NPC wake turbulence"),
				T("feature.sparse_volumetrics.key_feature_3", "DX12 SM 6.6 Async Compute acceleration with automatic seamless DX11 SM 5.0 fallback"),
				T("feature.sparse_volumetrics.key_feature_4", "JSON-driven Skyrim emitter catalog with opt-in vanilla smoke, mist, and fire billboard replacement") }
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void SetupResources() override;
	virtual void DataLoaded() override;
	virtual void GameReset() override;
	virtual void ClearShaderCache() override;

	/**
	 * @brief Injects Skyrim's external 3D Wind Field (e.g. TreeWind::GetWindFieldSRV()) into the fluid solver.
	 *
	 * @param a_windSRV 3D wind velocity Texture3D SRV (R16G16B16A16_FLOAT: xyz=m/s, w=gust), or nullptr.
	 * @param a_params Snapped world origin, inverse extent, and live global wind velocity.
	 */
	void SetExternalWindField(ID3D11ShaderResourceView* a_windSRV, const WindFieldParams& a_params);

	/**
	 * @brief Runs the selected flame renderer and composites onto kMAIN.
	 *
	 * Intended to be invoked once per world frame from Deferred::DeferredPasses() after DeferredComposite.
	 */
	void Render();

	/**
	 * @brief Hook for opt-in vanilla smoke, mist, and fire sprite suppression in BSBatchRenderer_RenderPassImmediately.
	 *
	 * Hearth mode observes known fire draws and skips only those with a replacement this frame.
	 * The general simulation retains the catalog's opt-in proximity filter.
	 *
	 * @param a_pass Skyrim render pass about to draw.
	 * @return True if the vanilla sprite pass should be skipped.
	 */
	bool ShouldSuppressEffectPass(RE::BSRenderPass* a_pass);

	/** @brief Reloads JSON catalogs from VolumetricEmitters immediately at runtime. */
	void ReloadEmitterCatalog();

	/** @brief Spawns a roaring interactive test bonfire right in front of the player for live testing. */
	void InjectTestBonfire();

	/** @brief Resets all active fluid bricks, velocities, and combustion state to empty air. */
	void ResetFluidGrid();

	/** @brief Returns true when all required SM 5.0 simulation, raymarch, and composite shaders compiled. */
	[[nodiscard]] bool ShadersOK() const;

	/** @brief Returns the exact failing SM 5.0 shader filename and error detail when ShadersOK() is false. */
	[[nodiscard]] std::string GetShaderCompileError() const;

private:
	[[nodiscard]] bool Ultra() const { return settings.FluidMode == Settings::FluidMode::Ultra3D; }
	[[nodiscard]] bool UsesFluidGrid() const { return Ultra() || (settings.ReplaceHearths && settings.HearthSmoke && settings.SmokeDensity > 0.f); }
	void SetupFluidResources();
	void CompileCompositeShader();
	void RefreshWindBindingFromTreeWindIfUnset();
	void UpdateGpuTimingTelemetry();

	VolumetricEmitterCatalog emitterCatalog;
	SparseFluidGrid fluidGrid;
	HearthRenderer hearths;
	uint32_t previousMode = UINT32_MAX;
	float plumeIdleTime = 0.f;
	uint32_t hearthSpace = 0;

	std::unique_ptr<ConstantBuffer> compositeCB;
	winrt::com_ptr<ID3D11ComputeShader> compositeCS;
	winrt::com_ptr<ID3D11SamplerState> pointClampSampler;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;

	bool externalWindProvidedThisFrame = false;
	bool hasPrevTimer = false;
	float prevTimerSec = 0.0f;
	uint32_t lastRenderedFrame = UINT32_MAX;
	float lastGpuMs = 0.0f;
	std::string compositeCompileError;
};
