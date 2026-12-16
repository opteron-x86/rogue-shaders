#pragma once

#include "Buffer.h"
#include "LightLimitFix/NativePolicy.h"
#include "LightLimitFix/RoomLighting.h"
#include "OverlayFeature.h"

struct LightLimitFix : OverlayFeature
{
	static constexpr uint MAX_LIGHTS = 1024;
	// ClusterCullingCS stages every light in one thread group (16 x 16 x 4) of shared memory.
	static_assert(MAX_LIGHTS <= 16 * 16 * 4);

	static constexpr uint32_t MAX_AREA_LIGHTS = 256;
	static constexpr uint32_t AREA_LIGHT_TYPE_QUAD = 0;
	static constexpr uint32_t AREA_LIGHT_TYPE_TUBE = 1;
	static constexpr uint32_t AREA_LIGHT_TYPE_DISK = 2;
	static constexpr uint32_t AREA_LIGHT_FLAG_TWO_SIDED = (1u << 0);
	static constexpr uint32_t LTC_MAT_PS_SLOT = 75;
	static constexpr uint32_t LTC_AMP_PS_SLOT = 124;
	static constexpr uint32_t AREA_LIGHT_SCAN_INTERVAL = 15;
	static constexpr float AREA_LIGHT_RESCAN_DISTANCE = 128.0f;

	enum class AreaLightTimeMode : uint8_t
	{
		Always = 0,
		Night,
		Day,
		InteriorWindow
	};

	struct AreaLightRule
	{
		std::string id;
		std::vector<std::string> matchEditorIds;
		std::vector<std::string> matchModels;
		std::vector<std::string> excludeEditorIds;
		std::vector<std::string> excludeModels;
		uint32_t shape = AREA_LIGHT_TYPE_QUAD;
		float halfWidth = 32.0f;
		float halfHeight = 32.0f;
		float tubeRadius = 6.0f;
		RE::NiPoint3 localOffset{};
		RE::NiPoint3 axisU{ 1.0f, 0.0f, 0.0f };
		RE::NiPoint3 axisV{ 0.0f, 1.0f, 0.0f };
		float3 color{ 1.0f, 0.7f, 0.35f };
		float intensity = 1.0f;
		float maxDistance = 640.0f;
		bool twoSided = true;
		float flicker = 0.0f;
		AreaLightTimeMode timeMode = AreaLightTimeMode::Always;
		std::vector<std::string> matchRefs;
		std::vector<std::string> matchCells;
		NativePolicy::Scope scope = NativePolicy::Scope::Any;
		std::string group;
		float priority = 1.0f;
		float mergeRadius = 0.0f;
	};

	struct NativeOverride
	{
		float strength = 1.0f;
		RE::NiPoint3 offset{};
	};
	using NativeOverrides = ankerl::unordered_dense::map<std::string, NativeOverride>;

	struct AreaLightCatalogStore
	{
		std::vector<AreaLightRule> rules;
		std::vector<AreaLightRule> nativeRules;
		std::vector<RoomLighting::Rule> placedRules;
		NativeOverrides nativeOverrides;

		/** @brief Loads JSON area light emitter definitions from Data/SKSE/Plugins/CommunityShaders/AreaLights and fallback Data/AreaLights. */
		void Load();
	};

	struct TrackedAreaLight
	{
		RE::FormID refID = 0;
		RE::NiPoint3 worldCenter{};
		RE::NiPoint3 worldHalfU{};
		RE::NiPoint3 worldHalfV{};
		float3 color{ 1.0f, 1.0f, 1.0f };
		float intensity = 1.0f;
		float maxDistance = 640.0f;
		float tubeRadius = 0.0f;
		uint32_t type = AREA_LIGHT_TYPE_QUAD;
		uint32_t flags = 0;
		float flicker = 0.0f;
		float flickerPhase = 0.0f;
		AreaLightTimeMode timeMode = AreaLightTimeMode::Always;
		float boundingRadius = 64.0f;
	};

	// Copied during a scan. No engine room, scene-graph or reference pointers survive the scan.
	struct NativeRoom
	{
		uint32_t id = 0;
		RE::NiPoint3 center{};
		RE::NiPoint3 axes[3]{};  // World-space axes divided by half extent.
	};

	static constexpr uint32_t kMaxRoomProbes = 16;
	using RoomProbes = std::array<NativeRoom, kMaxRoomProbes>;

	/** @brief Copies the closest validated room boxes, nearest first. No engine objects cross threads. */
	uint32_t GetActiveRoomProbes(RoomProbes& a_out) const;

private:
	void RefreshRoomProbes();
	// The prepass owns the scan cache. Readers only see a complete bounded snapshot.
	std::vector<NativeRoom> probeRooms;
	RE::FormID probeCell = 0;
	uint32_t probeScanFrame = 0;
	mutable std::mutex probeMutex;
	RoomProbes activeRoomProbes{};
	uint32_t activeProbeCount = 0;

public:
	struct NativeEmitter
	{
		RE::FormID refID = 0;
		std::string ruleId;
		bool window = false;
		bool active = false;
		bool pane = false;
		uint8_t fixtureSlot = RoomLighting::NoFixture;
		bool shadowed = false;
		float strength = 1.0f;
		RE::NiPoint3 offset{};
		RE::NiPoint3 center{};
		NativeRoom room{};
		std::array<float4, 3> panel{};  // Light-relative projection for unmarked interiors.
		TrackedAreaLight fixture{};
		uint32_t ruleIndex = 0;
		bool merged = false;
		float bulbTransmission = 1.0f;
		float fade = 0.0f;
	};

	struct NativePane
	{
		RE::FormID refID = 0;
		RE::FormID sourceID = 0;
		uintptr_t propertyKey = 0;
		uintptr_t materialKey = 0;
	};

	struct NativeScanStats
	{
		uint32_t roomNodes = 0;
		uint32_t validBounds = 0;
		uint32_t panels = 0;
		uint32_t panelEmitters = 0;
		uint32_t windowRefs = 0;
		uint32_t officialRefs = 0;
		uint32_t sourceMatches = 0;
	};

	// Mirrors LTC::AreaLightData in package/Shaders/Common/LTC.hlsli (64 bytes).
	struct alignas(16) AreaLightData
	{
		float3 centerWS;
		float maxDistance;
		float3 color;
		float tubeRadius;
		float3 halfExtentU;
		uint32_t type;
		float3 halfExtentV;
		uint32_t flags;
	};
	STATIC_ASSERT_ALIGNAS_16(AreaLightData);

	// Mirrors LTCAreaLightsCB (register b0) in package/Shaders/DeferredCompositeCS.hlsl.
	struct alignas(16) AreaLightCB
	{
		uint32_t AreaLightCount;
		uint32_t EnableLTCAreaLights;
		float LTCAreaLightIntensity;
		uint32_t NativeRoomMask;
		float4 NativeRoomProjection[NativePolicy::MaxLights * 3];
		float4 NativeLightBounds[NativePolicy::MaxLights];
	};
	STATIC_ASSERT_ALIGNAS_16(AreaLightCB);
	static_assert(sizeof(AreaLightCB) == 16 + 64 * NativePolicy::MaxLights);

	struct ParticleLightConfig
	{
		bool cull = false;
	};

	struct ParticleLightConfigStore
	{
		ankerl::unordered_dense::map<std::string, ParticleLightConfig> configs;

		void Load();
	};

	struct ResolvedParticleLight
	{
		RE::NiPoint3 position;
		RE::NiColorA color;
		float radius;
	};

	struct VertexColorCacheEntry
	{
		bool valid = false;
		bool colorManagementEnabled = false;
		bool acescgEnabled = false;
		ParticleLightConfig config{};
		RE::NiColorA baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	};

	ParticleLightConfigStore particleLightConfigs;

	eastl::hash_map<RE::BSGeometry*, VertexColorCacheEntry> vertexColorCache;
	eastl::vector<ResolvedParticleLight> queuedParticleLights;
	eastl::vector<ResolvedParticleLight> currentParticleLights;
	std::shared_mutex particleLightsMutex;

	bool CheckParticleLights(RE::BSRenderPass* a_pass, uint32_t a_technique);

	/** @brief Queues or culls a candidate particle light pass. Kept out of line so other passes skip its vector register saves. */
	[[msvc::noinline]] bool CheckParticleLightPass(RE::BSRenderPass* a_pass);

public:
	virtual inline std::string GetName() override { return "Light Limit Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.light_limit_fix.name", "Light Limit Fix"); }
	virtual inline std::string GetShortName() override { return "LightLimitFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.light_limit_fix.description", "Light Limit Fix removes the vanilla game's 4-light limit, allowing unlimited dynamic lights in scenes.\nThis dramatically improves lighting quality and enables more realistic illumination scenarios."),
			{ T("feature.light_limit_fix.key_feature_1", "Removes 4-light limit"),
				T("feature.light_limit_fix.key_feature_2", "Unlimited dynamic lights"),
				T("feature.light_limit_fix.key_feature_3", "Improved lighting quality"),
				T("feature.light_limit_fix.key_feature_4", "Enhanced visual realism") } };
	};

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Flags describing light properties for clustered rendering. */
	enum class LightFlags : std::uint32_t
	{
		PortalStrict = (1 << 0),
		Shadow = (1 << 1), /**< Has an engine shadow mask channel (shadowMaskIndex). */
		Simple = (1 << 2),
		ShadowCaster = (1 << 3), /**< Is a BSShadowLight, whether or not it has shadow data this frame. */
		LocalShadow = (1 << 4),  /**< Has a cached local shadow slice (localShadowIndex). */
		Lightning = (1 << 5),    /**< Current-frame source; excluded from fog's light history. */

		Initialised = (1 << 8),
		Disabled = (1 << 9),
		InverseSquare = (1 << 10),
		Linear = (1 << 11),
		NativeFixture = (1 << 12),  // RS-owned render light. Exclude from gameplay luminance.
		DepthOnly = (1 << 13),      // Projection for an existing source. Never add its color.
	};

	struct PositionOpt
	{
		float3 data;
		uint pad0;
	};

	struct alignas(16) LightData
	{
		float3 color;
		float fade = 1.0f;
		float radius;
		float invRadius;
		float fadeZone;
		float sizeBias;
		PositionOpt positionWS;
		uint128_t roomFlags = uint32_t(0);
		stl::enumeration<LightFlags> lightFlags;
		uint32_t shadowMaskIndex = 0;
		uint32_t localShadowIndex = 0;
		uint pad1;
	};
	STATIC_ASSERT_ALIGNAS_16(LightData);

	static constexpr uint32_t SHADOW_MASK_CHANNEL_COUNT = 4;
	static constexpr uint32_t NO_SHADOW_MASK_INDEX = 255;
	static constexpr uint32_t ENGINE_SHADOW_MAP_SLICES = 8;
	static constexpr uint32_t MIN_LOCAL_SHADOW_SLOTS = 4;
	static constexpr uint32_t MAX_LOCAL_SHADOW_SLOTS = 64;
	/** @brief Frames to wait before retrying a cache allocation that failed. */
	static constexpr uint32_t LOCAL_SHADOW_ALLOC_RETRY_FRAMES = 600;
	static constexpr uint32_t LOCAL_SHADOW_SWEEP_INTERVAL = 30;
	static constexpr uint32_t LOCAL_SHADOW_EVICT_AGE = 120;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_MAX_FRAMES = 120;
	static constexpr uint32_t LOCAL_SHADOW_CAMERA_HOLD_FRAMES = 60;
	/** @brief Frames a caster stays on screen after its light sphere leaves the view frustum. */
	static constexpr uint32_t LOCAL_SHADOW_SCREEN_HOLD_FRAMES = 30;
	static constexpr float LOCAL_SHADOW_FADE_IN_FRAMES = 10.0f;
	static constexpr uint32_t LOCAL_SHADOW_STATIC_STARVE_FRAMES = 60;
	static constexpr float LOCAL_SHADOW_AGE_URGENCY = 64.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_SCORE = 1000.0f;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_SPOT = 0;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_HEMISPHERE = 1;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_OMNI = 2;
	static constexpr float LOCAL_SHADOW_ACTOR_EXTENT = 96.0f;
	static constexpr float LOCAL_SHADOW_ANIMATION_SPEED = 90.0f;
	static constexpr float LOCAL_SHADOW_MAX_SLACK = 24.0f;
	static constexpr float LOCAL_SHADOW_DEFAULT_POISSON_RADIUS = 4.0f;
	static constexpr float LOCAL_SHADOW_TELEPORT_DISTANCE = 128.0f;
	static constexpr float LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION = 0.25f;
	static constexpr std::array<uint32_t, 3> LOCAL_SHADOW_RESOLUTION_OPTIONS = { 512, 1024, 2048 };
	static constexpr std::array<uint32_t, 3> LOCAL_SHADOW_SAMPLE_OPTIONS = { 1, 4, 8 };
	static constexpr uint32_t LOCAL_SHADOW_MIN_RESOLUTION = 128;
	static constexpr float LOCAL_SHADOW_FILTER_SCALE_MIN = 0.25f;
	static constexpr float LOCAL_SHADOW_FILTER_SCALE_MAX = 2.0f;
	static constexpr float LOCAL_SHADOW_MAX_POISSON_RADIUS = 16.0f;
	/** @brief Base depth bias per engine texel, scaled by the light's shadowBiasScale to match the engine's own bias. */
	static constexpr float LOCAL_SHADOW_DEPTH_BIAS = 0.00025f;
	static constexpr float LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF = 2.0f;
	/** @brief Score tiers: never-rendered casters outrank moved casters, which outrank actor-lit and static casters. */
	static constexpr float LOCAL_SHADOW_NEWCOMER_SCORE = 1000000.0f;
	static constexpr float LOCAL_SHADOW_MOVED_SCORE = 100000.0f;
	static constexpr float LOCAL_SHADOW_MOVE_THRESHOLD = 12.0f;
	static constexpr float LOCAL_SHADOW_MOVE_RADIUS_FRACTION = 0.02f;
	static constexpr float LOCAL_SHADOW_STATIC_IMPORTANCE_BASE = 0.25f;
	static constexpr float LOCAL_SHADOW_ACTOR_MAX_SPEED = 64.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_REST_SPEED = 0.5f;
	static constexpr float LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE = 512.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_EDGE_WEIGHT = 0.25f;
	static constexpr float LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT = 0.15f;
	static constexpr float LOCAL_SHADOW_ACTOR_STICKY_BONUS = 0.5f;
	static constexpr float LOCAL_SHADOW_INTERVAL_EMA_WEIGHT = 0.3f;
	static constexpr float LOCAL_SHADOW_INTERVAL_EMA_MAX = 60.0f;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_BASE_FRAMES = 15;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_MAX_STREAK = 4;
	static constexpr float LOCAL_SHADOW_MAX_FRAME_TIME = 0.1f;
	static constexpr uint32_t LOCAL_SHADOW_LOG_INTERVAL_FRAMES = 600;
	/** @brief Must match numthreads in LocalShadowCopyCS.hlsl. */
	static constexpr uint32_t LOCAL_SHADOW_COPY_GROUP_SIZE = 8;

	struct alignas(16) LocalShadowData
	{
		float4x4 ShadowProj;
		float4 Params;
		float4 Params2;
		float4 Origin;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowData);

	struct alignas(16) LocalShadowCopyCB
	{
		uint SourceSlice;
		uint TargetSlice;
		uint Scale;
		uint TargetSize;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowCopyCB);

	/** @brief Per-light bookkeeping for the local shadow cache and the caster rotation. */
	struct LocalShadowCaster
	{
		RE::BSShadowLight* light = nullptr;
		RE::NiLight* niLight = nullptr;
		int32_t slice = -1;
		uint32_t lastSeenFrame = 0;
		uint32_t lastEvaluatedFrame = 0;
		uint32_t lastEligibleFrame = 0;
		uint32_t lastRenderedFrame = 0;
		float lastRenderedTime = 0.f;
		uint32_t lastOnScreenFrame = 0;
		/** @brief First render into the current slice, which starts the light's fade-in. */
		uint32_t shadowReadyFrame = 0;
		/** @brief Frame the engine rendered this caster but no cache slice was available, which is not an engine rejection. */
		uint32_t slotDeniedFrame = 0;
		uint32_t rejectUntilFrame = 0;
		uint32_t rejectStreak = 0;
		RE::NiPoint3 position{};
		RE::NiPoint3 renderedPosition{};
		RE::NiMatrix3 rotation{};
		RE::NiMatrix3 renderedRotation{};
		float radius = 0.0f;
		float importance = 0.0f;
		float score = -1.0f;
		float actorImportance = 0.0f;
		float actorSpeed = 0.0f;
		float intervalEma = 1.0f;
		bool hidden = false;
		bool dynamic = false;
		float4x4 shadowProj{};
		float4 shadowParams{};
		float4 shadowParams2{};
	};

	void AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData);

	struct ClusterAABB
	{
		float4 minPoint;
		float4 maxPoint;
	};

	struct alignas(16) LightGrid
	{
		uint offset;
		uint lightCount;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LightGrid);

	struct alignas(16) LightBuildingCB
	{
		float LightsNear;
		float LightsFar;
		uint pad0[2];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightBuildingCB);

	struct alignas(16) LightCullingCB
	{
		uint LightCount;
		uint pad[3];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightCullingCB);

	struct alignas(16) PerFrame
	{
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		// Mirrors SharedData::lightLimitFixSettings.pad0.xy (keeps 48-byte cbuffer layout unchanged).
		float LTCPointLightRadiusScale;
		float LTCPointLightStrength;
		uint ClusterSize[3];
		uint LocalShadowPCSSQuality;
		uint EnableLocalShadows;
		uint LocalShadowSamples;
		float LocalShadowFilterRadius;
		float LocalShadowTexelSize;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);
	static_assert(sizeof(PerFrame) == 48);

	/** @brief Populates and returns the per-frame constant buffer data for light visualization settings. */
	PerFrame GetCommonBufferData();

	struct alignas(16) StrictLightDataCB
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
		LightData StrictLights[15];
		float4 NativeWindowDelta{};
	};
	STATIC_ASSERT_ALIGNAS_16(StrictLightDataCB);
	static_assert(offsetof(StrictLightDataCB, NativeWindowDelta) == 32 + 15 * 80);

	StrictLightDataCB strictLightDataTemp;

	ConstantBuffer* strictLightDataCB = nullptr;

	bool previousEnableLightsVisualisation = false;
	bool currentEnableLightsVisualisation = false;

	ID3D11ComputeShader* clusterBuildingCS = nullptr;
	ID3D11ComputeShader* clusterCullingCS = nullptr;

	ConstantBuffer* lightBuildingCB = nullptr;
	ConstantBuffer* lightCullingCB = nullptr;

	eastl::unique_ptr<Buffer> lights = nullptr;
	eastl::unique_ptr<Buffer> clusters = nullptr;
	eastl::unique_ptr<Buffer> lightIndexCounter = nullptr;
	eastl::unique_ptr<Buffer> lightIndexList = nullptr;
	eastl::unique_ptr<Buffer> lightGrid = nullptr;

	// Hybrid LTC LUTs and Tier-2 Area Light GPU resources
	eastl::unique_ptr<Texture2D> ltcMatTexture = nullptr;
	eastl::unique_ptr<Texture2D> ltcAmpTexture = nullptr;
	eastl::unique_ptr<Buffer> areaLights = nullptr;
	eastl::unique_ptr<ConstantBuffer> areaLightCB = nullptr;

	AreaLightCatalogStore areaLightCatalog;
	ankerl::unordered_dense::map<RE::FormID, int32_t> areaLightBaseCache;
	eastl::vector<TrackedAreaLight> trackedAreaLights;
	uint32_t activeAreaLightCount = 0;
	uint32_t areaLightScanFrame = 0;
	RE::NiPoint3 areaLightLastScanPos{};
	RE::TESObjectCELL* areaLightLastCell = nullptr;
	bool areaLightCatalogDirty = true;
	std::atomic_bool areaLightResetPending{ false };
	bool nativePlacementDirty = false;
	bool nativeMode = false;
	bool preservePlacedLighting = false;
	bool nativeOverridesLoaded = false;
	bool nativeOverridesWritable = false;
	bool nativeOverridesDirty = false;
	NativeOverrides nativeUserOverrides;
	ankerl::unordered_dense::map<RE::FormID, NativeOverride> nativeResolvedOverrides;
	ankerl::unordered_dense::map<RE::FormID, uint32_t> nativeAnchors;
	std::vector<uint32_t> nativeModelRules;
	std::vector<NativeEmitter> nativeEmitters;
	bool FixtureShadowsEnabled() const;
	bool BindFixtureLight(RE::BSLight* a_light, LightData& a_data);
	void UpdateRoomShadows();
	void UpdateFixtureLights(RE::ShadowSceneNode* a_scene, uint32_t a_budget);
	void ClearFixtureLights();
	struct FixtureLight
	{
		RE::NiPointer<RE::BSLight> light;
		uint32_t lastAttempt = 0;
		float intensity = 0.0f;
		float flicker = 0.0f;
		float phase = 0.0f;
		bool inUse = false;
	};
	std::array<FixtureLight, RoomLighting::StairFires.size()> fixtureLights{};
	RE::ShadowSceneNode* fixtureScene = nullptr;  // Identity only. Never dereference after a change.
	struct PlacedShadow
	{
		RE::NiPointer<RE::BSLight> light;
		RE::FormID ref = 0;
		RE::FormID base = 0;
		bool inUse = false;
	};
	std::array<PlacedShadow, RoomLighting::MaxPlacedShadows> placedShadows{};
	bool PlacedShadowsEnabled() const;
	bool IgnoreWindowLight(RE::BSLight* a_light) const;
	bool SkipAuxiliaryLight(RE::BSLight* a_light, bool a_skipShadowed) const;
	void BindPlacedShadow(RE::NiLight* a_light, LightData& a_data);
	void UpdatePlacedShadows(RE::ShadowSceneNode* a_scene, uint32_t a_budget);
	void ClearPlacedShadows();
	RE::ShadowSceneNode* placedScene = nullptr;
	uint32_t placedShadowScan = 0;
	uint32_t placedBudget = 0;
	uint32_t ignoredWindowLights = 0;
	RE::FormID managedInterior = 0;
	struct PlacedLightRole
	{
		RE::FormID base;
		RoomLighting::Source source;
		bool alreadyShadowed = false;
	};
	ankerl::unordered_dense::map<RE::FormID, PlacedLightRole> nativePlacedRules;  // Catalog entries for this cell.
	ankerl::unordered_dense::map<RE::FormID, PlacedLightRole> placedLightRoles;   // Validated lights in the current scan.
	float3 roomDaylight{ 1.f, 1.f, 1.f };
	float roomDaylightBlend = 1.f;
	void PrepareRoomLighting();
	void ApplyRoomLighting(RE::NiLight* a_niLight, RE::FormID a_base, LightData& a_light) const;
	ankerl::unordered_dense::map<uintptr_t, NativePane> nativePanes;
	float4 nativePaneDelta{};
	float4 nativeWeatherDelta{};
	uint32_t nativeRoomCount = 0;
	uint32_t nativeMergedCount = 0;
	uint32_t nativeBulbCount = 0;
	RE::FormID nativeSummaryCell = 0;
	NativeScanStats nativeScanStats;
	float nativeSummaryDeadline = 0.0f;
	uint32_t nativePaneDraws = 0;
	uint32_t nativePaneApplications = 0;
	uint8_t decorativeEffectsMask = 0;

	/** @brief Keep gameplay objects and other users of the same effect texture intact. */
	[[nodiscard]] bool HideDecorativeEffect(const RE::BSRenderPass& a_pass) const;

	/** @brief Returns native editor rows, including muted and out-of-budget lights, until the next scan. */
	[[nodiscard]] std::span<const NativeEmitter> GetNativeEmitters() const { return nativeEmitters; }
	/** @brief Preview a placed reference's multiplier and world-space offset. Zero strength mutes it. */
	bool SetNativeEmitterOverride(uint32_t a_refID, float a_strength, RE::NiPoint3 a_offset);
	/** @brief Remove a user override, revealing any catalog override under it. */
	bool ResetNativeEmitterOverride(uint32_t a_refID);
	/** @brief Persist local-ID/plugin keys atomically in this settings profile. */
	bool SaveNativeEmitterOverrides();
	/** @brief Resolve local IDs only after game data has loaded. Apply cell and scope filters before caching matches. */
	void PrepareNativeCatalog(RE::FormID a_cellID, bool a_interior);
	/** @brief Tag only emissive glass within an eligible native window reference. */
	bool TagNativePanes(RE::TESObjectREFR& a_ref, RE::NiAVObject& a_root);
	/** @brief Return a neutral delta for every draw except a verified native pane in the main scene. */
	float4 NativePaneDelta(const RE::BSRenderPass& a_pass);
	/** @brief Gather only eligible, loaded fixtures and copy their room bounds and nearby bulb coverage. */
	void ScanNativeEmitters(RE::TES& a_tes, RE::PlayerCharacter& a_player, bool a_interior, float a_scanDistance);
	/** @brief Select, fade and project native emitters into the deferred light budget. */
	void UpdateNativeAreaLights(bool a_interior, float a_scanDistance, float a_globalIntensity);
	/** @brief Write GPU data and the matching light count as a single frame update. */
	void UploadAreaLights(AreaLightCB& a_cb, std::span<const AreaLightData> a_lights);

	/** @brief Returns the LTC inverse matrix LUT SRV, or nullptr if not yet initialized. */
	ID3D11ShaderResourceView* GetLTCMatSRV() const { return ltcMatTexture ? ltcMatTexture->srv.get() : nullptr; }
	/** @brief Returns the LTC amplitude/Fresnel LUT SRV, or nullptr if not yet initialized. */
	ID3D11ShaderResourceView* GetLTCAmpSRV() const { return ltcAmpTexture ? ltcAmpTexture->srv.get() : nullptr; }
	/** @brief Returns the Tier-2 AreaLightData structured buffer SRV, or nullptr if not yet initialized. */
	ID3D11ShaderResourceView* GetAreaLightsSRV() const { return areaLights ? areaLights->srv.get() : nullptr; }
	/** @brief Returns the Tier-2 AreaLightCB constant buffer, or nullptr if not yet initialized. */
	ID3D11Buffer* GetAreaLightCB() const { return areaLightCB ? areaLightCB->CB() : nullptr; }
	/** @brief True when both precomputed 64x64 LTC LUT SRVs are ready for GPU sampling. */
	bool HasLTCLuts() const { return ltcMatTexture && ltcMatTexture->srv && ltcAmpTexture && ltcAmpTexture->srv; }
	/** @brief True when Tier-2 LTC area lights are enabled, ready, and at least one emitter is visible this frame. */
	bool HasActiveAreaLights() const { return settings.EnableLTCAreaLights && HasLTCLuts() && areaLights && areaLightCB && activeAreaLightCount > 0; }

	/** @brief Draws the Hybrid LTC Area Lights settings UI. */
	void DrawLTCSettings();
	/** @brief Reloads JSON area light emitter rules and invalidates the base-form match cache. */
	void ReloadAreaLightCatalog();
	/** @brief Scans active-cell references in range against the JSON area light catalog. */
	void ScanActiveCellAreaLights();
	/** @brief Culls, modulates, and uploads visible Tier-2 area lights for DeferredCompositeCS. */
	void UpdateAreaLights();

	std::uint32_t lightCount = 0;
	std::uint32_t particleLightCount = 0;
	float lightsNear = 1;
	float lightsFar = 16384;

	RE::NiPoint3 eyePositionCached{};
	bool wasEmpty = false;
	bool wasWorld = false;
	bool wasFirstPerson = false;
	RE::NiPoint3 previousWorldEyePosition{};
	float4 previousNativeWindowDelta{};
	int previousRoomIndex = -1;
	uint previousShadowBitMask = 0;

	Util::FrameChecker frameChecker;

	/** @brief Creates GPU buffers, compute shaders, and constant buffers for clustered lighting. */
	virtual void SetupResources() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Draws the ImGui settings UI for light limit fix configuration and debug visualization. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Draws the debug overlay warning when light visualization is enabled. */
	virtual void DrawOverlay() override;
	/** @brief Returns whether the debug overlay should be displayed. */
	virtual bool IsOverlayVisible() const override { return settings.EnableLightsVisualisation; }

	/** @brief Installs shader setup geometry hooks and the inverse-square light creation and luminance hooks. */
	virtual void PostPostLoad() override;
	/** @brief Retire temporary lights even if prepass is suspended. */
	void Reset() override;
	/** @brief Invalidate old scene identities on the render thread, including a same-cell save load. */
	void GameReset() override { areaLightResetPending.store(true, std::memory_order_release); }
	/** @brief Unlocks the vanilla magic light limit on data load. */
	virtual void DataLoaded() override;
	/** @brief Recompiles the cluster building and culling compute shaders. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Calculates the distance from the camera to a light for culling purposes.
	 * @param a_lightPosition World-space position of the light.
	 * @param a_radius The light's effective radius.
	 * @return The effective distance for sorting/culling.
	 */
	float CalculateLightDistance(float3 a_lightPosition, float a_radius);
	/**
	 * @brief Sets the world-space position of a light relative to the cached eye position.
	 * @param a_light The light data struct to update.
	 * @param a_initialPosition The light's world-space position.
	 * @param a_cached Whether to use the cached eye position or recompute it.
	 */
	void SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached = true);
	/** @brief Gathers all active scene lights and uploads them to the GPU light buffer. */
	void UpdateLights();
	/** @brief Rebuilds the light cluster structure and performs GPU light culling. */
	void UpdateStructure();
	/** @brief Runs the light update and binds clustered light SRVs for the frame. */
	virtual void Prepass() override;
	/** @brief Copies the shadow maps the engine just rendered into the local shadow cache. */
	virtual void EarlyPrepass() override;

	eastl::vector<LocalShadowCaster> localShadowCasters;
	ankerl::unordered_dense::map<RE::BSShadowLight*, uint32_t> localShadowCasterLookup;
	eastl::vector<RE::BSShadowLight*> localShadowAllowed;
	eastl::vector<RE::BSShadowLight*> localShadowSliceOwner;
	struct LocalShadowActor
	{
		RE::NiPoint3 position;
		float speed = 0.0f;
	};

	eastl::vector<LocalShadowActor> localShadowActors;
	ankerl::unordered_dense::map<RE::FormID, RE::NiPoint3> localShadowActorHistory;
	ankerl::unordered_dense::map<RE::FormID, RE::NiPoint3> localShadowActorHistoryNext;
	bool localShadowSelecting = false;
	bool localShadowHooksInstalled = false;
	/** @brief True inside the first-person pass, which rebases posAdjust, so shaders take the world eye from WorldEyePosition. */
	bool localShadowFirstPersonPass = false;
	uint32_t localShadowFrame = 0;
	uint32_t localShadowEngineBudget = SHADOW_MASK_CHANNEL_COUNT - 1;
	RE::NiPoint3 localShadowCameraPosition{};

	eastl::unique_ptr<Texture2D> localShadowCache = nullptr;
	eastl::unique_ptr<Buffer> localShadowBuffer = nullptr;
	ConstantBuffer* localShadowCopyCB = nullptr;
	ID3D11ComputeShader* localShadowCopyCS = nullptr;
	bool localShadowCopyCSCompiled = false;
	uint32_t localShadowCacheSlots = 0;
	uint32_t localShadowRequestedSlots = 0;
	uint32_t localShadowCacheResolution = 0;
	uint32_t localShadowEngineResolution = 0;
	DXGI_FORMAT localShadowCacheFormat = DXGI_FORMAT_UNKNOWN;
	uint32_t localShadowEngineMipLevels = 1;
	uint32_t localShadowEngineSlices = 0;
	bool localShadowDirectCopy = false;
	uint32_t localShadowAllocFailedFrame = 0;
	RE::Setting* poissonRadiusScaleSetting = nullptr;
	bool poissonRadiusScaleLookedUp = false;

	uint32_t localShadowStatTracked = 0;
	uint32_t localShadowStatCached = 0;
	uint32_t localShadowStatRendered = 0;

	/** @brief True when local shadows are enabled and their hooks were installed at startup. */
	bool IsLocalShadowsEnabled() const { return settings.EnableLocalShadows && localShadowHooksInstalled; }
	/** @brief True when local shadows are enabled and the cache texture exists. */
	bool IsLocalShadowCacheActive() const { return IsLocalShadowsEnabled() && localShadowCache; }
	/** @brief Draws the experimental local shadow settings. */
	void DrawLocalShadowSettings();
	void DrawLightAttachSettings();
	/** @brief Compiles LocalShadowCopyCS and its constant buffer on first use; false when compilation failed. */
	bool EnsureLocalShadowCopyShader();
	/** @brief True when the engine found the caster in range within the camera hold window. */
	static bool IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief True when the caster's light sphere touched the view frustum within the screen hold window. */
	static bool IsLocalShadowCasterOnScreen(const LocalShadowCaster& a_caster, uint32_t a_frame) { return a_frame - a_caster.lastOnScreenFrame <= LOCAL_SHADOW_SCREEN_HOLD_FRAMES; }
	/** @brief Video memory of one cache slice; the cache format is always R16_UNORM or R32_FLOAT. */
	static uint64_t GetLocalShadowSlotBytes(uint32_t a_resolution, DXGI_FORMAT a_format) { return static_cast<uint64_t>(a_resolution) * a_resolution * (a_format == DXGI_FORMAT_R16_UNORM ? 2 : 4); }
	/** @brief Ramps from near 0 to 1 over LOCAL_SHADOW_FADE_IN_FRAMES after the caster's slot was first filled. */
	static float GetLocalShadowFadeIn(const LocalShadowCaster& a_caster, uint32_t a_frame) { return std::min(static_cast<float>(a_frame - a_caster.shadowReadyFrame + 1) / LOCAL_SHADOW_FADE_IN_FRAMES, 1.0f); }

	/**
	 * @brief Picks which shadow casters the engine may render this frame so the cache covers every caster over time.
	 * Runs before the engine selects its point/spot shadow-casting lights.
	 */
	void ScheduleLocalShadowCasters();
	/** @brief Point/spot shadow maps the engine can render this frame: every mask channel, minus one when the sun takes a shadow map. */
	static uint32_t GetEngineLocalShadowBudget();
	/**
	 * @brief Records the engine's own range test for a caster and hides casters not scheduled this frame.
	 * @param a_light The shadow light being evaluated by the engine.
	 * @param a_result The engine's UpdateCamera result.
	 * @return The result the engine should see.
	 */
	bool FilterLocalShadowCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result);
	/** @brief Copies this frame's engine shadow map slices into the cache and uploads the projection data. */
	void CopyLocalShadowMaps();
	/** @brief Binds the local shadow cache and projection buffer for pixel shaders. */
	void BindLocalShadowResources();
	/** @brief Creates or recreates the cache texture and projection buffer to match the settings and the engine shadow map. */
	void EnsureLocalShadowResources(ID3D11Texture2D* a_engineShadowMaps);
	/** @brief Releases the cache resources and forgets every slice assignment. */
	void ReleaseLocalShadowResources();
	/** @brief Finds a free cache slice or reclaims the least recently rendered reclaimable one; an actor-lit caster may take the least important static caster's slice. */
	int32_t AcquireLocalShadowSlice(RE::BSShadowLight* a_light, uint32_t a_frame);
	/** @brief True when taking a slice from this owner cannot remove a shadow that is on screen. */
	static bool IsLocalShadowSliceReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame);
	/** @brief Looks up the tracked caster entry for a light, or nullptr. */
	LocalShadowCaster* FindLocalShadowCaster(RE::BSShadowLight* a_light);
	/** @brief Flags a light as an engine shadow-mask light only when it owns one of the four mask channels. */
	static void TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight);
	/** @brief Returns the shadow mask channel of a light, or NO_SHADOW_MASK_INDEX when it has none. */
	static uint32_t GetShadowMaskIndex(RE::BSShadowLight* a_shadowLight);
	/** @brief True when the engine rendered this light's shadow map this frame; maskIndex alone goes stale once a light is removed. */
	static bool IsShadowMapRendered(RE::ShadowSceneNode* a_shadowSceneNode, RE::BSShadowLight* a_shadowLight);
	/**
	 * @brief Engine light LOD fade (fLightLODStartFade to its end distance) for a light.
	 * @param a_distanceSquared Squared camera distance minus the light's squared radius, as the engine measures it.
	 */
	static float GetLightLODDimmer(float a_distanceSquared);

	/** @brief Adjusts the saturation of an RGB color value. */
	static inline float3 Saturation(float3 color, float saturation);
	/**
	 * @brief Checks whether a BSLight is valid (non-null and not hidden).
	 * @param a_light The light to validate.
	 * @return True if the light is valid for processing.
	 */
	static bool IsValidLight(RE::BSLight* a_light);
	/**
	 * @brief Checks whether a BSLight is a global (non-portal-strict) light.
	 * @param a_light The light to check.
	 * @return True if the light is global and not restricted to a portal.
	 */
	static inline bool IsGlobalLight(RE::BSLight* a_light);

	struct Settings
	{
		bool EnableParticleLights = true;
		bool EnableParticleLightsCulling = true;
		bool EnableLightsVisualisation = false;
		uint LightsVisualisationMode = 0;
		bool EnableLocalShadows = false;
		bool EnableLocalShadowPCSS = true;
		int LocalShadowPCSSQuality = 1;
		uint LocalShadowSlots = 16;
		uint LocalShadowResolution = 0;
		uint LocalShadowSamples = 8;
		float LocalShadowFilterScale = 1.0f;

		// Light attach gate: skips the engine's per-frame attach walk for unchanged dynamic lights.
		bool SkipRedundantLightAttach = true;

		// Hybrid LTC Area Lights (Tier 1 point/particle sphere upgrade + Tier 2 polygonal/tube catalog).
		bool EnableLTCPointLights = true;
		float LTCPointLightRadiusScale = 1.0f;
		float LTCPointLightStrength = 1.0f;
		bool EnableLTCAreaLights = true;
		float LTCAreaLightIntensity = 1.0f;
		float LTCAreaLightMaxDistance = 3072.0f;
		bool EnableNativeEmitters = false;
		bool PreservePlacedLighting = false;
		bool FocusCandlelight = false;
		bool IgnoreCSLightWindows = false;
		int PlacedLightShadows = 0;
		int NativeEmitterBudget = 12;
		float NativeWindowIntensity = 1.0f;
		float NativeFireIntensity = 1.0f;
		bool EnableNativeFixtureShadows = false;
		float NativeDaylightBlend = 0.0f;
		float NativeRoomFill = 1.0f;
		float NativeCandleIntensity = 1.0f;
		bool HideInteriorGlows = false;
		bool HideEmbersGlow = false;
		bool HideInteriorLowMist = false;
		bool HideInteriorBeams = false;
	};

	uint clusterSize[3] = { 16 };

	Settings settings;

	/** @brief Pre-geometry setup: initializes strict light data and determines the room index for the pass. */
	void BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass);

	/** @brief Collects portal-strict point lights from the render pass into the strict light constant buffer. */
	void BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass);

	/** @brief Post-geometry setup: uploads the strict light constant buffer to the GPU if changed. */
	void BSLightingShader_SetupGeometry_After(RE::BSRenderPass* a_pass);

	eastl::hash_map<RE::NiNode*, uint8_t> roomNodes;

	/** @brief Contains vtable hooks for BSLightingShader, BSEffectShader, and BSWaterShader geometry setup. */
	struct Hooks
	{
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSEffectShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSWaterShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		struct ValidLight
		{
			static bool thunk(RE::BSShaderProperty* a_property, RE::BSLight* a_light)
			{
				return func(a_property, a_light) && (a_light->portalStrict || !a_light->portalGraph || a_light->IsShadowLight());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using ValidLight1 = ValidLight<1>;
		using ValidLight2 = ValidLight<2>;
		using ValidLight3 = ValidLight<3>;

		template <int N>
		struct BSBatchRenderer_RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using RenderPass1 = BSBatchRenderer_RenderPassImmediately<1>;
		using RenderPass2 = BSBatchRenderer_RenderPassImmediately<2>;
		using RenderPass3 = BSBatchRenderer_RenderPassImmediately<3>;
		using RenderPass4 = BSBatchRenderer_RenderPassImmediately<4>;

		struct BSGeometry_Destroy
		{
			static void thunk(RE::BSGeometry* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CalculateActiveShadowCasterLights
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowParabolicLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowFrustumLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install();
		/** @brief Installs the shadow caster rotation hooks; only called when local shadows are enabled at startup. */
		static void InstallLocalShadows();
	};

	virtual bool IsCore() const override { return true; }

	/**
	 * @brief Calculates the effective radius of an inverse-square light based on its intensity and cutoff.
	 * @param intensity The light's intensity value.
	 * @param shadowCaster Whether the light casts shadows (uses a tighter cutoff).
	 * @param cutoffOverride Per-light cutoff override from the light form data.
	 * @param size The physical size of the light source.
	 * @return The computed light radius in game units.
	 */
	static float CalculateRadius(float intensity, bool shadowCaster, float cutoffOverride, float size);

	/**
	 * @brief Builds the LightData for a light from its runtime data, applying inverse-square parameters when flagged.
	 * @param bsLight The game's BSLight instance.
	 * @param niLight The underlying NiLight with runtime extension data.
	 * @return The populated LightData.
	 */
	LightData ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight) const;

	/**
	 * @brief Computes the inverse-square attenuation at a given distance with smooth fade-out.
	 * @param distance Distance from the light source.
	 * @param radius The effective light radius.
	 * @param size The physical size of the light source.
	 * @return The attenuation factor in [0, 1].
	 */
	static float GetAttenuation(float distance, float radius, float size);

	/** @brief Hook that intercepts point light creation to inject inverse-square light extension data. */
	struct CreatePointLight
	{
		static RE::NiPointLight* thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that overrides BSLight luminance calculation to use inverse-square attenuation. */
	struct BSLight_GetLuminance
	{
		static float thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight);
		static inline REL::Relocation<decltype(thunk)> func;
	};

private:
	static constexpr float DefaultCutoff = 0.05f;
	static constexpr float DefaultShadowCasterCutoff = 0.022f;

	static constexpr float Scale = 0.8f;
	static constexpr float MetresToUnits = 70.f;
	static constexpr float MetresToUnitsSq = MetresToUnits * MetresToUnits;
	static constexpr float ScaledUnitsSq = Scale * MetresToUnitsSq;
	static constexpr float FadeZoneBase = 4.5f * Scale * MetresToUnits;

	static void SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh);

	static inline float SmoothStep(float edge0, float edge1, float x);

	VertexColorCacheEntry GetParticleLightConfig(RE::BSRenderPass* a_pass);
	bool QueueParticleLight(RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference);
};

template <>
struct fmt::formatter<LightLimitFix::LightData>
{
	// Presentation format: 'f' - fixed.
	char presentation = 'f';

	// Parses format specifications of the form ['f'].
	constexpr auto parse(format_parse_context& ctx) -> format_parse_context::iterator
	{
		auto it = ctx.begin(), end = ctx.end();
		if (it != end && (*it == 'f'))
			presentation = *it++;

		// Check if reached the end of the range:
		if (it != end && *it != '}')
			throw format_error("invalid format");

		// Return an iterator past the end of the parsed range:
		return it;
	}

	// Formats the point p using the parsed format specification (presentation)
	// stored in this formatter.
	auto format(const LightLimitFix::LightData& l, format_context& ctx) const -> format_context::iterator
	{
		// ctx.out() is an output iterator to write to.
		return fmt::format_to(ctx.out(), "{{address {:x} color {} radius {} posWS {}}}",
			reinterpret_cast<uintptr_t>(&l),
			(Vector3)l.color,
			l.radius,
			(Vector3)l.positionWS.data);
	}
};
