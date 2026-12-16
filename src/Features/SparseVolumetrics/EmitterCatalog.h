#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief Catalog-driven Skyrim volumetric emitter scanner and opt-in billboard suppression filter.
 *
 * Loads JSON emitter definitions from Data/SKSE/Plugins/CommunityShaders/VolumetricEmitters
 * (falling back to Data/VolumetricEmitters) to discover static and movable world emitters
 * (campfires, hearths, braziers, torches, forge chimneys, Dwemer steam vents, Eastmarch hot springs,
 * waterfall mist bases), tracks live actor body colliders, handheld torches, active fire/frost spells,
 * shouts, dragon breath, and projectiles via CommonLibSSE-NG SE/AE-safe accessors, and exposes a
 * conservative spatial-and-texture filter for opt-in vanilla smoke/mist/fire sprite replacement.
 */
class VolumetricEmitterCatalog
{
public:
	static constexpr uint32_t kMaxActiveEmitters = 128u;
	static constexpr uint32_t kMaxActiveColliders = 32u;

	/** @brief Semantic category of a volumetric fluid emitter. */
	enum class EmitterKind : uint32_t
	{
		FireSmoke = 0u,
		SmokeOnly = 1u,
		SteamJet = 2u,
		WaterfallMist = 3u,
		FireSpell = 4u,
		FrostSpell = 5u
	};

	/** @brief User-selectable replacement policy for vanilla Skyrim effect billboards. */
	enum class SpriteReplacementMode : uint32_t
	{
		AugmentVanilla = 0u,
		ReplaceSmokeAndMist = 1u,
		ReplaceFireSmokeAndMist = 2u
	};

	/** @brief JSON-configured rule matching Skyrim base forms and NIF model paths. */
	struct EmitterRule
	{
		std::string id;
		EmitterKind kind = EmitterKind::FireSmoke;
		std::vector<std::string> matchEditorIds;
		std::vector<std::string> matchModels;
		std::vector<std::string> excludeEditorIds;
		std::vector<std::string> excludeModels;
		RE::NiPoint3 localOffset{ 0.0f, 0.0f, 24.0f };
		RE::NiPoint3 jetDirection{ 0.0f, 0.0f, 1.0f };
		float radius = 36.0f;
		float height = 40.0f;
		float velocity = 125.0f;
		float fuelRate = 2.0f;
		float temperature = 2.2f;
		float smokeRate = 1.0f;
		float mediumTint = 0.0f;  ///< 0 = dark wood smoke, +1 = white steam/mist, -1 = icy frost mist.
		float turbulence = 0.8f;
		float maxDistance = 2400.0f;
		uint32_t plumeHeightBricks = 2u;
	};

	/** @brief Active volumetric emitter evaluated for the current frame. */
	struct ActiveEmitter
	{
		float3 worldPos{ 0.0f, 0.0f, 0.0f };
		float3 velocity{ 0.0f, 0.0f, 120.0f };
		float radius = 36.0f;
		float height = 40.0f;
		float fuelRate = 2.0f;
		float temperature = 2.2f;
		float smokeRate = 1.0f;
		float mediumTint = 0.0f;
		float turbulence = 0.8f;
		EmitterKind kind = EmitterKind::FireSmoke;
		float flickerPhase = 0.0f;
		uint32_t plumeHeightBricks = 2u;
		RE::FormID refID = 0u;
		bool isDynamic = false;
		uint32_t sourceIndex = 0;  // Casting slot or transient burst identity
	};

	/** @brief Active actor body capsule colliding with and swirling nearby smoke/flames. */
	struct ActiveCollider
	{
		float3 baseWorldPos{ 0.0f, 0.0f, 0.0f };
		float radius = 32.0f;
		float3 velocity{ 0.0f, 0.0f, 0.0f };
		float height = 124.0f;
	};

	/** @brief Summary counters displayed in SparseVolumetrics UI and debug panels. */
	struct Stats
	{
		uint32_t catalogRuleCount = 0u;
		uint32_t trackedStaticCount = 0u;
		uint32_t rejectedStaticCount = 0u;
		uint32_t evictedStaticCount = 0u;
		uint32_t activeEmitterCount = 0u;
		uint32_t activeDynamicCount = 0u;
		uint32_t activeColliderCount = 0u;
		uint32_t suppressedPassCount = 0u;
		bool testBonfireActive = false;
	};

	/// Return the hand node of a carryable torch, preferring the left hand, or nullptr.
	[[nodiscard]] static const char* EquippedTorchHand(const RE::Actor& a_actor);

	/** @brief Loads JSON emitter catalogs and sprite suppression lists from Data directories. */
	void LoadCatalog();

	/** @brief Reloads JSON catalogs and invalidates cached base-form/geometry matches. */
	void ReloadCatalog();

	/** @brief Registers the TESSpellCastEvent sink once after game data is loaded. */
	void RegisterEventSinks();

	/** @brief Drop stale bursts when switching off spell simulation. */
	void SetSpellBurstsActive(bool a_active);

	/** @brief Clears cell/actor/spell caches and any active debug bonfire on save load or reset. */
	void GameReset();

	/** @brief Immediately clears tracked static emitters and suppression zones so the next frame rescans live references. */
	void InvalidateTrackedReferences();

	/** @brief Spawns or refreshes an interactive roaring test bonfire directly ahead of the player. */
	void InjectTestBonfire();

	/** @brief Removes the interactive test bonfire immediately. */
	void ClearTestBonfire();

	/** @brief Scans nearby world references, actors, torches, spells, and projectiles for this frame. */
	void UpdateFrame(
		const RE::NiPoint3& a_playerPos,
		float a_dt,
		float a_maxRange,
		bool a_scanDynamicSpells,
		uint32_t a_frameCount, bool a_cardsOnly = false);

	/**
	 * @brief Conservative render-pass filter for opt-in vanilla smoke, mist, and fire billboard suppression.
	 *
	 * Modeled on LightLimitFix::CheckParticleLights: inspects only world-space Z-tested BSEffectShaderProperty
	 * passes, never suppresses UI, quest markers, wards, water, or non-matching spell FX, and requires spatial
	 * proximity to an actively simulated volumetric emitter this frame.
	 *
	 * @param a_pass Skyrim render pass about to be submitted.
	 * @param a_mode Active SpriteReplacementMode setting.
	 * @return True if the vanilla effect sprite pass should be skipped because SparseVolumetrics replaces it.
	 */
	bool ShouldSuppressEffectPass(RE::BSRenderPass* a_pass, SpriteReplacementMode a_mode) const;

	/** @brief Returns the active volumetric emitters assembled for the current frame. */
	[[nodiscard]] const std::vector<ActiveEmitter>& GetActiveEmitters() const { return activeEmitters; }

	/** @brief Returns the active player/NPC collision capsules for the current frame. */
	[[nodiscard]] const std::vector<ActiveCollider>& GetActiveColliders() const { return activeColliders; }

	/** @brief Returns diagnostic counts from the most recent frame. */
	[[nodiscard]] Stats GetStats() const;

private:
	struct TrackedStaticEmitter
	{
		RE::FormID refID = 0u;
		RE::ObjectRefHandle refHandle{};
		RE::FormID baseFormID = 0u;
		uint32_t ruleIndex = 0u;
		float3 worldPos{ 0.0f, 0.0f, 0.0f };
		float3 worldJetDir{ 0.0f, 0.0f, 1.0f };
		float scale = 1.0f;
		float flickerPhase = 0.0f;
	};

	struct TransientBurst
	{
		float3 worldPos{ 0.0f, 0.0f, 0.0f };
		float3 velocity{ 0.0f, 0.0f, 120.0f };
		float radius = 36.0f;
		float height = 48.0f;
		float fuelRate = 2.5f;
		float temperature = 2.8f;
		float smokeRate = 1.4f;
		float mediumTint = 0.0f;
		EmitterKind kind = EmitterKind::FireSpell;
		uint32_t serial = 0;
		float age = 0.0f;
		float lifetime = 1.0f;
	};

	struct ActiveSuppressionZone
	{
		float3 worldPos{ 0.0f, 0.0f, 0.0f };
		float radiusSq = 0.0f;
		bool hasFire = false;
		bool hasSmokeOrMist = false;
	};

	enum class SpriteClass : uint8_t
	{
		None = 0u,
		SmokeOrMist = 1u,
		Fire = 2u
	};

	struct SpellCastSink : RE::BSTEventSink<RE::TESSpellCastEvent>
	{
		VolumetricEmitterCatalog* owner = nullptr;
		RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override;
	};

	int32_t MatchBaseForm(RE::TESBoundObject* a_base);
	bool IsLinkedFireOrLightBase(RE::TESBoundObject* a_base);
	bool EvaluateStaticEmitterRef(
		RE::TESObjectREFR* a_ref,
		const RE::TES* a_tes,
		const RE::PlayerCharacter* a_player,
		uint32_t a_ruleIndex,
		TrackedStaticEmitter& o_tracked);
	void RefreshTrackedStaticEmitters(RE::TES* a_tes, RE::PlayerCharacter* a_player);
	void ScanNearbyStaticReferences(RE::TES* a_tes, RE::PlayerCharacter* a_player, float a_maxRange, uint32_t a_frameCount);
	void GatherDynamicActorAndSpellEmitters(
		RE::TES* a_tes,
		RE::PlayerCharacter* a_player,
		const RE::NiPoint3& a_playerPos,
		float a_dt,
		float a_maxRange,
		bool a_scanDynamicSpells, bool a_cardsOnly);
	void DrainPendingBursts(float a_dt);
	SpriteClass ClassifyTexturePath(const char* a_texturePath) const;
	void QueueSpellBurst(const TransientBurst& a_burst);
	void PopulateDefaultSuppressionPatterns();

	std::vector<EmitterRule> rules;
	std::vector<std::string> smokeMistTexturePatterns;
	std::vector<std::string> fireTexturePatterns;
	std::vector<std::string> protectedTexturePatterns;

	std::unordered_map<RE::FormID, int32_t> baseFormRuleCache;
	std::vector<TrackedStaticEmitter> trackedStaticEmitters;
	RE::NiPoint3 lastScanPos{ 0.0f, 0.0f, 0.0f };
	RE::TESObjectCELL* lastScanCell = nullptr;
	RE::TESWorldSpace* lastScanWorldSpace = nullptr;
	uint32_t lastScanFrame = UINT32_MAX;
	uint32_t lastRejectedStaticCount = 0u;
	uint32_t lastEvictedStaticCount = 0u;
	bool catalogDirty = true;

	// Actor velocity tracking for organic body-wake smoke displacement
	std::unordered_map<RE::FormID, float3> actorPrevPositions;
	std::unordered_map<RE::FormID, float3> actorSmoothedVel;

	// Transient spell / shout bursts from TESSpellCastEvent
	std::atomic_bool acceptBursts{ false };
	std::mutex pendingBurstMutex;
	std::vector<TransientBurst> pendingBursts;
	std::vector<TransientBurst> activeBursts;
	uint32_t nextBurst = 0;

	// Interactive debug bonfire state
	std::mutex bonfireMutex;
	bool testBonfireActive = false;
	float3 testBonfirePos{ 0.0f, 0.0f, 0.0f };
	float testBonfireRemaining = 0.0f;

	// Per-frame assembled GPU upload arrays
	std::vector<ActiveEmitter> activeEmitters;
	std::vector<ActiveCollider> activeColliders;
	uint32_t lastDynamicCount = 0u;

	// Thread-safe suppression state read from BSBatchRenderer_RenderPassImmediately
	mutable std::shared_mutex suppressionMutex;
	std::vector<ActiveSuppressionZone> suppressionZones;
	mutable std::unordered_map<std::string, SpriteClass> textureClassCache;
	mutable std::atomic<uint32_t> suppressedThisFrame{ 0u };
	uint32_t lastFrameSuppressedCount = 0u;

	SpellCastSink spellCastSink{};
	bool sinkRegistered = false;
};
