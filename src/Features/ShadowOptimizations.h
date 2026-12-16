#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <d3d11.h>
#include <mutex>
#include <winrt/base.h>

#include "EngineFixes/ShadowmapCascadeCullingFix.h"
#include "EngineFixes/ShadowmapCascadeRasterizerFix.h"
#include "Feature.h"
#include "ShadowOptimizations/ShadowSDSM.h"

/**
 * @brief Optimizes directional sun shadowmap rendering via far-cascade caching, texel snapping, and micro-culling.
 *
 * Cascade 0 always renders live every frame for crisp, zero-lag close-range and character shadows.
 * Far cascades (1-2) use texel-snapped orthographic bounds, dirty-tracked staggered GPU slice caching
 * (alternating so at most one non-forced far cascade renders per frame), and conservative sub-pixel
 * shadow caster micro-culling that never skips Cascade 0, actors/characters, or large geometry.
 */
struct ShadowOptimizations : Feature
{
public:
	static constexpr uint32_t kMaxCascades = ShadowmapRasterizerFix::maxCascades;

	ShadowOptimizations();
	~ShadowOptimizations();

	/** @brief Returns the active ShadowOptimizations instance without requiring globals::features wiring. */
	static ShadowOptimizations* GetSingleton() noexcept { return s_instance; }

	virtual inline std::string GetName() override { return "Shadow Optimizations"; }
	virtual std::string GetDisplayName() override { return T("feature.shadow_optimizations.name", "Shadow Optimizations"); }
	virtual inline std::string GetShortName() override { return "ShadowOptimizations"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual bool IsCore() const override { return true; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.shadow_optimizations.description",
				"Reduces directional shadowmap CPU and GPU overhead while keeping Cascade 0 live every frame for zero player or NPC shadow lag."),
			{ T("feature.shadow_optimizations.key_feature_1", "Cascade 0 remains 100% live every frame"),
				T("feature.shadow_optimizations.key_feature_2", "Staggered dirty-tracked GPU caching for far cascades (1-2) with automatic invalidation"),
				T("feature.shadow_optimizations.key_feature_3", "Orthographic shadow-texel snapping to prevent far-cascade edge shimmer"),
				T("feature.shadow_optimizations.key_feature_4", "Conservative sub-pixel clutter micro-culling for far shadow cascades") }
		};
	}

	/** @brief Persistent user configuration for Shadow Optimizations. */
	struct Settings
	{
		bool Enabled = true;
		bool EnableGPUSDSM = true;
		float SDSMLambda = 0.75f;
		bool EnableDirectionalPCSS = true;
		bool EnableCascadeBlending = true;
		bool EnableCascadeCaching = true;
		bool EnableTexelSnapping = true;
		bool EnableCasterMicroCulling = true;

		int Cascade1Interval = 2;
		int Cascade2Interval = 4;

		float SunAngleThresholdDeg = 0.25f;
		float CameraMoveThresholdScale = 0.04f;
		float MinCasterTexels = 1.75f;
	};

	Settings settings;

	/** @brief Reason why one or more cached far shadow cascades were invalidated. */
	enum class InvalidationReason : uint8_t
	{
		None = 0,
		Uninitialized,
		ManualRefresh,
		SettingsChanged,
		GameResetOrLoad,
		LoadingOrMainMenu,
		FastTravelOrTimeJump,
		InteriorSwitch,
		WorldspaceChanged,
		CellChanged,
		ShadowTargetChanged,
		SunAngleExceeded,
		CameraMoveExceeded,
		FrustumBoundsChanged,
		StaggerIntervalExpired
	};

	/** @brief Final per-cascade projection and cache state for shadow consumers and diagnostics. */
	struct CascadeSnapshot
	{
		uint32_t cascadeIndex = 0;
		uint32_t shadowmapSlice = 0;
		RE::RENDER_TARGET_DEPTHSTENCIL renderTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS;
		uint32_t resolutionWidth = 0;
		uint32_t resolutionHeight = 0;
		float worldWidth = 0.0f;
		float worldHeight = 0.0f;
		float texelsPerWorldUnit = 0.0f;
		DirectX::XMFLOAT4X4 lightTransform{};
		bool renderedLiveThisFrame = true;
		bool hasValidCache = false;
		ID3D11Texture2D* cachedDepthTexture = nullptr;
	};

	/** @brief Extension hook points allowing downstream shadow modules (PCSS, Colored Translucent Shadows, GPU SDSM) to integrate cleanly. */
	struct ExtensionHooks
	{
		using CascadeEvaluatedCallback = void (*)(const CascadeSnapshot& a_snapshot, void* a_userData);
		using SplitOverrideCallback = bool (*)(RE::BSShadowDirectionalLight* a_light, float a_startSplits[kMaxCascades], float a_endSplits[kMaxCascades], void* a_userData);
		using PostCascadeDepthCallback = void (*)(const CascadeSnapshot& a_snapshot, ID3D11DeviceContext* a_context, void* a_userData);

		CascadeEvaluatedCallback onCascadeEvaluated = nullptr;
		SplitOverrideCallback onSplitOverride = nullptr;
		PostCascadeDepthCallback onPostCascadeDepth = nullptr;
		void* userData = nullptr;
	};

	/** @brief Registers optional downstream shadow pipeline extension callbacks. */
	void SetExtensionHooks(const ExtensionHooks& a_hooks) noexcept;

	/** @brief Returns the latest per-cascade snapshot if the cascade index is valid. */
	[[nodiscard]] bool GetCascadeSnapshot(uint32_t a_cascade, CascadeSnapshot& a_out) const noexcept;

	/** @brief Requests immediate invalidation and full live re-render of all cached far cascades on the next frame. */
	void ForceRefreshCascades(InvalidationReason a_reason = InvalidationReason::ManualRefresh) noexcept;

	/** @brief Draws the feature settings panel. */
	virtual void DrawSettings() override;

	/** @brief Opts into the standard Util::DebugSection panel. */
	virtual bool HasDebugSection() const override { return true; }

	/** @brief Draws live cascade hit rates, draw-call savings, and manual refresh controls inside Util::DebugSection. */
	virtual void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Releases stale GPU cache slices when render targets are recreated. */
	virtual void SetupResources() override;
	void ClearShaderCache() override { resetSDSM_.store(true); }

	/** @brief Return normalized shadow UV span per unit of light-space depth. */
	float ShadowUVPerDepth(uint32_t cascade) const { return uvPerDepth_[cascade]; }
	/** @brief Whether directional filtering is enabled for the main view. */
	bool UseDirectionalPCSS() const { return loaded && settings.Enabled && settings.EnableDirectionalPCSS && !REL::Module::IsVR(); }

	/** @brief Snapshots per-frame telemetry counters once per Present. */
	virtual void Reset() override;

	/** @brief Installs directional shadow hooks and registers cooperation callbacks with shadow EngineFixes. */
	virtual void PostPostLoad() override;

	/** @brief Registers menu, fast-travel, wait, and sleep event sinks for immediate cache invalidation. */
	virtual void DataLoaded() override;

	/** @brief Invalidates all cached cascades before loading a save or starting a new game. */
	virtual void GameReset() override;

	/** @brief Invalidates all cached cascades after loading a save. */
	virtual void GameLoaded() override;

	/** @brief Returns a translated human-readable label for an invalidation reason. */
	static const char* GetInvalidationReasonLabel(InvalidationReason a_reason);

private:
	struct CascadeCacheEntry
	{
		bool hasValidSnapshot = false;
		bool hasValidGpuSlice = false;

		DirectX::XMFLOAT4X4 lightTransform{};
		RE::NiTransform cameraWorld{};
		RE::NiTransform cameraLocal{};
		float cameraWorldToCam[4][4]{};
		RE::NiFrustum cameraFrustum{};
		RE::NiFrustumPlanes clipPlanes{};
		std::uint32_t unitsPerTexel = 0;
		RE::NiRect<int32_t> port{};

		RE::NiPoint3 sunDir{};
		RE::NiPoint3 cameraPos{};
		RE::FormID cellFormId = 0;
		RE::FormID worldspaceFormId = 0;
		bool isInterior = false;
		uint32_t celestialGeneration = 0;

		RE::RENDER_TARGET_DEPTHSTENCIL renderTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS;
		uint32_t shadowmapSlice = 0;
		ID3D11Texture2D* sourceTexturePtr = nullptr;
		uint32_t texWidth = 0;
		uint32_t texHeight = 0;
		uint32_t texMipLevels = 0;
		DXGI_FORMAT texFormat = DXGI_FORMAT_UNKNOWN;
		DXGI_SAMPLE_DESC texSampleDesc{ 1, 0 };

		float worldWidth = 0.0f;
		float worldHeight = 0.0f;
		float texelsPerWorldUnit = 0.0f;
		uint32_t lastRenderedFrame = 0;

		winrt::com_ptr<ID3D11Texture2D> cachedTexture;
	};

	struct DescriptorBackup
	{
		bool valid = false;
		bool hasCamera = false;
		DirectX::XMFLOAT4X4 lightTransform{};
		RE::NiFrustumPlanes clipPlanes{};
		std::uint32_t unitsPerTexel = 0;
		RE::NiRect<int32_t> port{};
		RE::NiTransform cameraWorld{};
		RE::NiTransform cameraLocal{};
		float cameraWorldToCam[4][4]{};
		RE::NiFrustum cameraFrustum{};
	};

	struct CascadeFramePlan
	{
		bool valid = false;
		bool renderLive = true;
		bool restoredFromCache = false;
		bool sliceAliased = false;
		bool savedClearRenderTarget = true;
		bool modifiedClearRenderTarget = false;
		float texelsPerWorldUnit = 0.0f;
		float maxRadiusToCull = 0.0f;
		uint32_t width = 0;
		uint32_t height = 0;
		float worldWidth = 0.0f;
		float worldHeight = 0.0f;
		InvalidationReason reason = InvalidationReason::None;
		DescriptorBackup liveBackup{};
	};

	struct RenderedSliceRecord
	{
		bool valid = false;
		ID3D11Texture2D* texture = nullptr;
		uint32_t slice = 0;
	};

	struct ActiveCascadeCallContext
	{
		bool valid = false;
		RE::BSShadowDirectionalLight* dirLight = nullptr;
		uint32_t cascadeIndex = 0;
	};

	struct CullingObservedData
	{
		bool observed = false;
		RE::NiPoint3 lightDir{};
		RE::NiPoint3 cameraPos{};
		float splitWorldSpan = 0.0f;
	};

	struct CascadeTelemetry
	{
		uint64_t liveRenders = 0;
		uint64_t cachedSkips = 0;
		uint32_t resolutionWidth = 0;
		uint32_t resolutionHeight = 0;
		float worldWidth = 0.0f;
		float hitRatePercent = 0.0f;
		bool lastFrameLive = true;
		bool hasGpuCache = false;
		InvalidationReason lastInvalidation = InvalidationReason::None;
	};

	struct TelemetrySnapshot
	{
		ShadowSplits::Range measured{};
		std::array<float, kMaxCascades> splits{};
		uint32_t activeCascades = 0;
		uint32_t lastFrameMicroCulledDraws = 0;
		uint32_t lastFrameCachedSkippedDraws = 0;
		float smoothMicroCulledDraws = 0.0f;
		float smoothCachedSkippedDraws = 0.0f;
		uint64_t totalSkippedCascadeRenders = 0;
		uint64_t totalMicroCulledDraws = 0;
		uint64_t totalCachedSkippedDraws = 0;
		InvalidationReason lastGlobalInvalidation = InvalidationReason::None;
		std::array<CascadeTelemetry, kMaxCascades> cascades{};
	};

	struct ActiveCascadeRenderContext
	{
		bool inDirectionalCascade = false;
		bool suppressAllDraws = false;
		bool allowMicroCulling = false;
		uint32_t cascadeIndex = 0;
		float maxRadiusToCull = 0.0f;
	};

	struct BSShadowDirectionalLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowDirectionalLight* a_this, const RE::NiCamera* a_viewCamera);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShadowDirectionalLight_Render
	{
		static void thunk(RE::BSShadowDirectionalLight* a_this, std::uint32_t& a_index);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSBatchRenderer_RenderPassImmediately
	{
		static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSBatchRenderer_RenderPassImmediately_CallSite
	{
		static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	class InvalidationEventHandler :
	    public RE::BSTEventSink<RE::MenuOpenCloseEvent>,
	    public RE::BSTEventSink<RE::TESFastTravelEndEvent>,
	    public RE::BSTEventSink<RE::TESWaitStopEvent>,
	    public RE::BSTEventSink<RE::TESSleepStopEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
		RE::BSEventNotifyControl ProcessEvent(const RE::TESFastTravelEndEvent* a_event, RE::BSTEventSource<RE::TESFastTravelEndEvent>*) override;
		RE::BSEventNotifyControl ProcessEvent(const RE::TESWaitStopEvent* a_event, RE::BSTEventSource<RE::TESWaitStopEvent>*) override;
		RE::BSEventNotifyControl ProcessEvent(const RE::TESSleepStopEvent* a_event, RE::BSTEventSource<RE::TESSleepStopEvent>*) override;
	};

	static bool OnPreRenderCascadeStatic(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, void* a_arg1, void* a_arg2, uint32_t a_flags);
	static void OnPostRenderCascadeStatic(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, bool a_rendered, void* a_arg1, void* a_arg2, uint32_t a_flags);
	static void OnPostBuildCascadeCullingStatic(ShadowmapCascadeCullingFix::CascadeCullingCallbackContext& a_ctx);

	void OnPostBuildCascadeCulling(ShadowmapCascadeCullingFix::CascadeCullingCallbackContext& a_ctx);
	void OnPostUpdateCamera(RE::BSShadowDirectionalLight* a_dirLight, const RE::NiCamera* a_viewCamera, const char* a_triggerSource);
	bool OnPreRenderCascade(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, void* a_arg1, void* a_arg2);
	void OnPostRenderCascade(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, bool a_rendered);
	bool ShouldSkipRenderPass(RE::BSRenderPass* a_pass, uint32_t a_technique);

	void ClampSettings() noexcept;
	void ReleaseGpuCaches() noexcept;
	void ClearCascadeCacheMetadata(InvalidationReason a_reason) noexcept;
	void ConsumePendingInvalidation() noexcept;
	void ResetRenderedSliceTracking() noexcept;
	void PublishTelemetrySnapshot(bool a_advanceFrameCounters) noexcept;

	bool ApplyTexelSnapping(RE::BSShadowLight::ShadowmapDescriptor& a_desc, uint32_t a_texW, uint32_t a_texH) const noexcept;
	static void CaptureDescriptorBackup(const RE::BSShadowLight::ShadowmapDescriptor& a_desc, DescriptorBackup& a_out) noexcept;
	static void RestoreDescriptorBackup(RE::BSShadowLight::ShadowmapDescriptor& a_desc, const DescriptorBackup& a_backup) noexcept;
	void RestoreCachedDescriptor(RE::BSShadowLight::ShadowmapDescriptor& a_desc, const CascadeCacheEntry& a_cache) const noexcept;
	void CaptureDescriptorMetadata(uint32_t a_cascade, const RE::BSShadowLight::ShadowmapDescriptor& a_desc,
		const RE::NiPoint3& a_sunDir, const RE::NiPoint3& a_cameraPos, RE::FormID a_cellFormId,
		RE::FormID a_worldspaceFormId, bool a_isInterior, uint32_t a_celestialGen,
		ID3D11Texture2D* a_engineTex, const D3D11_TEXTURE2D_DESC& a_engineDesc, uint32_t a_frame) noexcept;

	bool EnsureCacheTexture(uint32_t a_cascade, const D3D11_TEXTURE2D_DESC& a_engineDesc) noexcept;
	bool CopyCascadeDepthSlice(uint32_t a_cascade, ID3D11Texture2D* a_engineTex, const D3D11_TEXTURE2D_DESC& a_engineDesc,
		uint32_t a_slice, bool a_copyToCache) noexcept;
	ID3D11Texture2D* ResolveDescriptorTexture(const RE::BSShadowLight::ShadowmapDescriptor& a_desc, D3D11_TEXTURE2D_DESC& a_outDesc,
		bool a_allowDefaultShadowmapsFallback = false) const noexcept;

	static RE::BSShadowDirectionalLight* GetSunDirectionalLight() noexcept;
	bool IsSunDirectionalLight(const RE::BSShadowDirectionalLight* a_light) const noexcept;
	RE::BSShadowDirectionalLight* ResolveCascadeDirLight(RE::BSShadowDirectionalLight* a_rawArg0) const noexcept;
	static bool IsCasterProtectedFromMicroCulling(const RE::BSRenderPass* a_pass, uint32_t a_utilFlags) noexcept;

	static inline ShadowOptimizations* s_instance = nullptr;
	static thread_local ActiveCascadeRenderContext s_activeRender;
	static thread_local ActiveCascadeCallContext s_currentCascade;
	static thread_local RE::BSShadowDirectionalLight* s_updatingDirLight;
	static thread_local RE::BSShadowDirectionalLight* s_renderingDirLight;

	bool hooksInstalled_ = false;
	bool eventSinksRegistered_ = false;
	InvalidationEventHandler eventHandler_{};

	uint32_t cullingCascadeCounter_ = 0;

	std::array<CullingObservedData, kMaxCascades> cullingObserved_{};
	std::array<CascadeCacheEntry, kMaxCascades> cascadeCaches_{};
	std::array<CascadeFramePlan, kMaxCascades> framePlans_{};
	std::array<CascadeSnapshot, kMaxCascades> cascadeSnapshots_{};
	std::array<RenderedSliceRecord, kMaxCascades> renderedSlicesThisFrame_{};

	RE::NiPoint3 frameSunDir_{};
	RE::NiPoint3 frameCameraPos_{};
	RE::FormID frameCellFormId_ = 0;
	RE::FormID frameWorldspaceFormId_ = 0;
	bool frameIsInterior_ = false;
	uint32_t frameCelestialGeneration_ = 0;
	uint32_t frameActiveCascadeCount_ = 0;
	uint32_t lastPlannedFrame_ = UINT32_MAX;
	uint32_t fallbackFrameCounter_ = 0;
	bool framePlanConsumedByRender_ = false;
	bool loggedFirstActiveFrame_ = false;

	std::atomic<uint8_t> pendingInvalidation_{ static_cast<uint8_t>(InvalidationReason::Uninitialized) };
	std::atomic<uint32_t> currentFrameMicroCulledDraws_{ 0 };
	std::atomic<uint32_t> currentFrameCachedSkippedDraws_{ 0 };

	uint32_t activeCascadesCount_ = 0;
	uint64_t totalSkippedCascadeRenders_ = 0;
	uint64_t totalMicroCulledDraws_ = 0;
	uint64_t totalCachedSkippedDraws_ = 0;
	float smoothMicroCulledDraws_ = 0.0f;
	float smoothCachedSkippedDraws_ = 0.0f;
	InvalidationReason lastGlobalInvalidation_ = InvalidationReason::Uninitialized;
	std::array<CascadeTelemetry, kMaxCascades> liveTelemetry_{};

	mutable std::mutex telemetryMutex_;
	TelemetrySnapshot publishedTelemetry_{};

	ShadowSDSM sdsm_;
	std::atomic<bool> resetSDSM_{ false };
	const RE::NiCamera* splitView_ = nullptr;
	std::array<float, kMaxCascades> uvPerDepth_{};
	std::array<float, kMaxCascades> splitEnds_{};
	ExtensionHooks extensionHooks_{};
};
