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

/**
 * @brief Clean-room sparse-brick 3D Eulerian combustion, smoke, steam, and mist volumetrics engine.
 *
 * Combines a virtual world-snapped 32x32x16 brick indirection table with a compact pool of 128-512
 * active 16x16x16 voxel bricks, physical fuel/heat combustion with blackbody fire rendering, bounded
 * MacCormack cross-brick advection, vorticity confinement, Jacobi pressure projection, 3D Wind Field
 * coupling, half-resolution DDA brick-skipping raymarching with directional self-shadowing, and a
 * depth-aware bilateral composite onto kMAIN.
 *
 * Executes natively on DX12Bridge's Async Compute Queue (SM 6.6 via runtime DXC) with automatic
 * seamless fallback to DX11 SM 5.0 compute shaders.
 */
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

	virtual inline std::string GetName() override { return "Sparse Volumetrics"; }
	virtual inline std::string GetDisplayName() override { return T("feature.sparse_volumetrics.name", "Sparse Volumetrics"); }
	virtual inline std::string GetShortName() override { return "SparseVolumetrics"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SPARSE_VOLUMETRICS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns localized feature summary and key capability bullets for the menu tooltip. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.sparse_volumetrics.description", "Real-time sparse active-brick 3D fluid combustion, smoke, steam, and waterfall-mist volumetrics with blackbody fire, directional self-shadowing, and 3D wind coupling."),
			{ T("feature.sparse_volumetrics.key_feature_1", "Sparse 16x16x16 active-brick pool with LRU allocation and DispatchIndirect execution over non-empty space only"),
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
	 * @brief Steps the sparse 3D combustion/smoke solver, raymarches active bricks, and composites onto kMAIN.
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
	[[nodiscard]] bool UsesFluidGrid() const { return !settings.ReplaceHearths || (settings.HearthSmoke && settings.SmokeDensity > 0.f); }
	void SetupFluidResources();
	void CompileCompositeShader();
	void RefreshWindBindingFromTreeWindIfUnset();
	void UpdateGpuTimingTelemetry();

	VolumetricEmitterCatalog emitterCatalog;
	SparseFluidGrid fluidGrid;
	HearthRenderer hearths;
	bool wasHearthMode = false;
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
