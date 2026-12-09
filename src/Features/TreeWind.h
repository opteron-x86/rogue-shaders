#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "TreeWind/TreeShapes.h"
#include "TreeWind/WindFieldVolume.h"

/**
 * @brief Unified 3D curl-noise wind field and wind sway for trees, grass, and particles.
 *
 * Maintains a camera-snapped 64x64x32 3D wind vector volume updated via compute shader each frame
 * (weather wind, analytical divergence-free curl noise, travelling synoptic gust fronts, and a 16-slot
 * dynamic impulse ring buffer for player wakes, dragon wingbeats, shouts, and explosions), alongside
 * the tree LOD sway clock bound on VS (b3) for Lighting, Utility, and DistantTree draws.
 */
// C4324: the embedded WindFieldVolume member pads the struct
#ifdef _MSC_VER
#	pragma warning(push)
#	pragma warning(disable: 4324)
#endif
struct TreeWind : Feature
{
private:
	static constexpr std::string_view MOD_ID = "195280";

public:
	struct Settings
	{
		bool Enabled = true;
		float Amplitude = 40.0f;
		float BaseSpeed = 0.2f;
		float WindSpeedGain = 0.7f;
		float BendExponent = 1.0f;
		float TreeSpread = 6.0f;
		float Flutter = 0.25f;
		float FlutterShare = 0.6f;
		float FlutterSpeed = 7.0f;
		float MinDistance = 10000.0f;
		float NearScale = 0.6f;
		float NearRampEnd = 40000.0f;
		float GustStrengthCalm = 0.5f;
		float GustRarityCalm = 40.0f;
		float GustStrengthStorm = 2.0f;
		float GustRarityStorm = 4.0f;
		float GustWindCalm = 0.15f;
		float GustWindStorm = 0.6f;
		float GustRainy = 1.0f;
		float GustSnow = 0.85f;
		float GustCloudy = 0.35f;
		bool TreeModSupport = true;

		// Unified 3D Wind Field settings
		bool EnableWindField = true;
		float VolumeExtent = 8192.0f;
		float CurlTurbulence = 1.0f;
		float TravellingGustStrength = 1.0f;
		float GrassWindScale = 1.0f;
		float ParticleWindScale = 1.0f;
		float ImpulseStrength = 1.0f;
	};

	/** @brief Mirrors TreeWindCB in TreeWind.hlsli. */
	struct alignas(16) WindCB
	{
		float4 Wind;    // phase, previous phase, wind speed 0-1, wind angle (radians)
		float4 Params;  // amplitude, near distance, enabled, unused
		float4 Shape;   // bend exponent, use bend weights, flutter strength, per-tree phase spread
		float4 Detail;  // flutter share, flutter speed, near scale, near ramp end
		float4 Gusts;   // gust strength, gust rarity, unused, unused
	};
	static_assert(sizeof(WindCB) % 16 == 0);

	enum class Preset
	{
		Gentle,
		Default,
		Windy
	};

	Settings settings;

	virtual inline std::string GetName() override { return "Tree Wind"; }
	virtual inline std::string GetDisplayName() override { return T("feature.tree_wind.name", "Tree Wind"); }
	virtual inline std::string GetShortName() override { return "TreeWind"; }
	virtual inline std::string_view GetShaderDefineName() override { return "TREE_WIND"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::Lighting || t == RE::BSShader::Type::Utility ||
		       t == RE::BSShader::Type::DistantTree || t == RE::BSShader::Type::Grass ||
		       t == RE::BSShader::Type::Particle;
	}
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.tree_wind.description", "Unified 3D curl-noise wind field driving distant tree LOD, grass waves, and weather particles."),
			{ T("feature.tree_wind.key_feature_1", "Sway and gusts follow live weather across trees, grass, and falling snow or ash."),
				T("feature.tree_wind.key_feature_2", "Dynamic 3D impulses react to shouts, spell blasts, player wakes, and dragon wingbeats.") } };
	}

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Stands down when the old Windswept Tree LOD plugin is installed, which sways the same trees. */
	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	virtual void GameReset() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;

	/** @brief Advances the wind clock, updates the 3D wind volume, and uploads buffers once per frame. */
	virtual void Reset() override;

	/** @brief Binds the wind buffers and 3D wind field SRV/sampler for wind-consuming vertex shaders. Called from State::Draw. */
	void SetShaderResources(ID3D11DeviceContext* a_context);

	/** @brief Returns the shared 64x64x32 3D wind field SRV (R16G16B16A16_FLOAT: xyz=velocity m/s, w=gust), or nullptr. */
	[[nodiscard]] ID3D11ShaderResourceView* GetWindFieldSRV() const { return windField.GetSRV(); }

	/** @brief Returns the latest 3D wind field constant buffer payload (snapped origin, inv extent, global wind, enabled). */
	[[nodiscard]] WindFieldCBData GetWindFieldCBData() const { return windField.GetCBData(); }

	/** @brief Returns the live global wind velocity vector in m/s for lightweight CPU/GPU consumers (e.g. SWE water, volumetrics). */
	[[nodiscard]] float3 SampleGlobalWindVelocity() const { return windField.SampleGlobalWindVelocity(); }

	void ApplyPreset(Preset a_preset);

	/** @brief Picks out the tree LOD draws between SetupGeometry and RestoreGeometry of the Lighting and Utility shaders. */
	void BeginDraw(RE::BSRenderPass* a_pass);
	void EndDraw();

	struct Hooks;

private:
	struct SpellCastSink : RE::BSTEventSink<RE::TESSpellCastEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override;
	};

	/** @brief How stormy a weather is, 0 calm to 1 storm: the larger of its type and its own wind speed. */
	float GetStorminess(const RE::TESWeather* a_weather) const;

	std::unique_ptr<ConstantBuffer> windOnCB;
	std::unique_ptr<ConstantBuffer> windOffCB;

	WindFieldVolume windField;
	SpellCastSink spellCastSink;

	TreeShapes::BendWeights bendWeights;
	// Bend data of the tree LOD shape being drawn, nullptr for every other draw
	ID3D11ShaderResourceView* drawBendWeights = nullptr;
	bool swayActive = false;  // set once per frame in Reset: sway on and no map menu open

	double phase = 0.0;
	double prevPhase = 0.0;

	// Shown on the settings page
	float statusWind = 0.0f;
	float statusStorminess = 0.0f;
	float statusGust = 0.0f;
	int debugSliceZ = static_cast<int>(WindFieldVolume::kDimZ / 2);

	// Bend data built with the other tree-mod setting is freed
	bool bendWeightsTreeModSupport = true;
};
#ifdef _MSC_VER
#	pragma warning(pop)
#endif
