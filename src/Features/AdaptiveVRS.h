#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "Buffer.h"
#include "Feature.h"

/**
 * @brief Conservative 16x16 Motion/Contrast-Adaptive Compute Variable Rate Shading & FP16 Hot-Pass feature.
 *
 * Classifies every 16x16 screen tile into 1x1, 2x1, 1x2, or 2x2 shading rates using previous resolved
 * luminance variance, depth and normal discontinuities, screen-space motion vectors, surface roughness,
 * skin/character SSS masks, and foliage/albedo edge checks.
 *
 * Strict quality guardrails lock any tile containing silhouettes, normal creases, low-roughness specular,
 * skin/character pixels, or high-contrast foliage edges to full 1x1 rate so sharp detail never blurs.
 * In DeferredCompositeCS, non-anchor pixels in coarse tiles reuse coherently broadcast anchor lighting
 * after per-pixel depth, normal, and luminance verification, while safe min16float ALU promotion
 * accelerates color/lighting accumulation without affecting FP32 coordinate or depth math.
 */
struct AdaptiveVRS : Feature
{
public:
	static constexpr uint32_t kTileSize = 16u;
	static constexpr uint32_t kStagingRingSize = 3u;
	static constexpr uint32_t kDeferredCompositeSRVSlot = 25u;
	static constexpr uint32_t kDeferredCompositeCBSlot = 1u;

	AdaptiveVRS();
	~AdaptiveVRS();

	/** @brief Returns the active AdaptiveVRS instance pointer, or nullptr before construction. */
	static AdaptiveVRS* GetSingleton() noexcept { return s_instance; }

	virtual inline std::string GetName() override { return "Adaptive VRS"; }
	virtual std::string GetDisplayName() override { return T("feature.adaptive_vrs.name", "Adaptive VRS"); }
	virtual inline std::string GetShortName() override { return "AdaptiveVRS"; }
	virtual inline std::string_view GetShaderDefineName() override { return "ADAPTIVE_VRS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kDisplay; }
	virtual bool IsCore() const override { return true; }

	/** @brief Returns a localized description and key feature bullets for the feature summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.adaptive_vrs.description",
					 "Conservative 16x16 motion- and contrast-adaptive compute Variable Rate Shading paired with safe FP16 lighting accumulation reduces Deferred Composite ALU cost while keeping edges, characters, foliage, and specular highlights locked to full 1x1 resolution."),
			{ T("feature.adaptive_vrs.key_feature_1", "16x16 tile classifier with strict depth, normal, roughness, skin, and foliage 1x1 guardrails"),
				T("feature.adaptive_vrs.key_feature_2", "Coherent 2x1, 1x2, and 2x2 anchor lighting broadcast with per-pixel edge verification"),
				T("feature.adaptive_vrs.key_feature_3", "Safe min16float FP16 ALU promotion on lighting color accumulation with strictly FP32 geometry"),
				T("feature.adaptive_vrs.key_feature_4", "DX12 Tier-2 VRS hardware capability probing and live color-coded shading rate heatmap") } };
	}

	/** @brief Restores default conservative VRS and FP16 settings. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings controls for Adaptive VRS. */
	virtual void DrawSettings() override;
	/** @brief Opts into the unified Feature Debug section. */
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws hardware VRS tier readout, live tile rate counters, and the heatmap viewer. */
	virtual void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Allocates constant buffers, staging readback ring, and compiles the 16x16 classifier shader. */
	virtual void SetupResources() override;
	/** @brief Per-frame housekeeping after Present(); preserves tile textures, previous mask, and counter ring across frames. */
	virtual void Reset() override;
	/** @brief Invalidates mask state and queues teardown of tile textures, stats, and counter ring on save load or new game. */
	virtual void GameReset() override;
	/** @brief Releases and recompiles the 16x16 classifier compute shader. */
	virtual void ClearShaderCache() override;

	/** @brief Compiles ComputeShadingRateMask.cs.hlsl with active depth/feature defines. */
	void CompileComputeShaders();
	/** @brief Returns true when the classifier compute shader compiled cleanly. */
	bool ShadersOK() const { return classifyCS != nullptr; }
	/** @brief Returns true when Adaptive VRS is loaded, enabled, and ready to dispatch. */
	bool IsActive() const { return loaded && settings.Enabled && ShadersOK(); }

	/**
	 * @brief Runs the 16x16 shading-rate tile classifier before DeferredCompositeCS.
	 *
	 * Reads current GBuffer targets and updates the R8_UINT shading rate mask, optional color-coded
	 * debug heatmap, and non-blocking triple-buffered tile rate counters.
	 */
	void DispatchClassification();

	/** @brief Binds the shading-rate SRV (t25) and composite CB (b1) for DeferredCompositeCS. */
	void BindForDeferredComposite(ID3D11DeviceContext* a_context) const;
	/** @brief Unbinds the shading-rate SRV (t25) and composite CB (b1) after DeferredCompositeCS. */
	void UnbindForDeferredComposite(ID3D11DeviceContext* a_context) const;

	/** @brief Returns the R8_UINT shading-rate tile mask SRV when active and valid, or nullptr when unavailable. */
	ID3D11ShaderResourceView* GetShadingRateSRV() const
	{
		return (IsActive() && lastMaskValid.load(std::memory_order_acquire) && texShadingRate) ? texShadingRate->srv.get() : nullptr;
	}
	/** @brief Returns the DeferredCompositeCS constant buffer (b1), or nullptr when unavailable. */
	ID3D11Buffer* GetCompositeCB() const { return compositeCB ? compositeCB->CB() : nullptr; }

	/** @brief Live per-frame tile classification telemetry read back without GPU stalls. */
	struct TileStats
	{
		uint32_t count1x1 = 0u;
		uint32_t count2x1 = 0u;
		uint32_t count1x2 = 0u;
		uint32_t count2x2 = 0u;
		uint32_t totalTiles = 0u;
		float pct1x1 = 100.0f;
		float pct2x1 = 0.0f;
		float pct1x2 = 0.0f;
		float pct2x2 = 0.0f;
		float estimatedAluSavingsPct = 0.0f;
	};

	/** @brief Returns the most recently resolved tile distribution statistics. */
	const TileStats& GetTileStats() const noexcept { return tileStats; }

	struct Settings
	{
		bool Enabled = true;
		float MotionThreshold = 2.5f;     ///< Screen-space pixels/frame required for directional 2x1 / 1x2 coarsening
		float ContrastThreshold = 0.04f;  ///< Max perceptual log-luminance standard deviation allowed in coarse tiles
		bool Allow2x2 = true;             ///< Permits 2x2 tiles only on fast motion, distant fog/sky, or flat low-contrast diffuse
		bool EnableFP16FastPath = true;   ///< Enables safe min16float ALU promotion on lighting color accumulation
		bool ShowDebugHeatmap = false;    ///< Overlays color-coded shading rates directly in the viewport
	} settings;

	/** @brief GPU constant buffer mirrored in features/Adaptive VRS/Shaders/AdaptiveVRS/ComputeShadingRateMask.cs.hlsl (register b0). */
	struct alignas(16) ClassifyCB
	{
		float2 TexDim;
		float2 RcpTexDim;

		float2 ActiveDim;
		DirectX::XMUINT2 TileDim;

		float MotionThreshold;
		float FastMotionThreshold;
		float ContrastThreshold;
		float DepthEdgeThreshold;

		float NormalEdgeDot;
		float MinRoughnessForVRS;
		float FarFogDistance;
		uint32_t Flags;
	};
	STATIC_ASSERT_ALIGNAS_16(ClassifyCB);
	static_assert(sizeof(ClassifyCB) == 64);

	/** @brief GPU constant buffer mirrored in package/Shaders/DeferredCompositeCS.hlsl (register b1). */
	struct alignas(16) CompositeCB
	{
		uint32_t Flags;  ///< bit0=Enabled, bit1=ShowDebugHeatmap, bit2=EnableFP16FastPath
		DirectX::XMUINT2 TileDim;
		float DepthThreshold;

		float NormalDotThreshold;
		float LumaGuard;
		float RoughnessGuard;
		uint32_t Pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(CompositeCB);
	static_assert(sizeof(CompositeCB) == 32);

	eastl::unique_ptr<ConstantBuffer> classifyCB;
	eastl::unique_ptr<ConstantBuffer> compositeCB;
	eastl::unique_ptr<Texture2D> texShadingRate;
	eastl::unique_ptr<Texture2D> texDebugHeatmap;
	eastl::unique_ptr<Buffer> tileCounterBuffer;
	std::array<winrt::com_ptr<ID3D11Buffer>, kStagingRingSize> tileCounterStaging;

	winrt::com_ptr<ID3D11ComputeShader> classifyCS;

private:
	static inline AdaptiveVRS* s_instance = nullptr;

	bool EnsureTileTextures(uint32_t a_tileW, uint32_t a_tileH);
	void ReleaseTileTextures();
	void ResetTileState();
	void OnEnabledStateChanged();
	void WriteDisabledCompositeCB() const;
	void ReadbackTileCounters(ID3D11DeviceContext* a_context);

	uint32_t allocatedTileW = 0u;
	uint32_t allocatedTileH = 0u;
	uint32_t stagingWriteIdx = 0u;
	uint32_t stagingFramesQueued = 0u;
	bool debugSectionOpenThisFrame = false;
	bool prevEnabled = true;
	std::atomic<bool> lastMaskValid{ false };
	std::atomic<bool> pendingGameReset{ false };
	TileStats tileStats{};
};
