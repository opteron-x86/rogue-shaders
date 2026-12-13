#pragma once

#include <cstdint>
#include <winrt/base.h>

#include "WaterEffects/ShallowWaterSim.h"

/** @brief Enhances water rendering with real-time SWE local ripples, Snell-refracted caustics, and underwater lighting effects. */
// C4324: the embedded ShallowWaterSim member pads the struct
#ifdef _MSC_VER
#	pragma warning(push)
#	pragma warning(disable: 4324)
#endif
struct WaterEffects : Feature
{
public:
	struct Settings
	{
		bool EnableSWE = true;
		uint32_t SWEGridResolution = WaterEffectsSim::ShallowWaterSim::kDefaultGridRes;
		float SWEWorldExtent = 2048.0f;
		float SWERippleStrength = 1.0f;
		float SWEDamping = 0.985f;
		bool EnableRainRipples = true;
		bool EnableCaustics = true;
		float CausticsIntensity = 1.0f;
		float CausticsDispersion = 1.0f;
		float CausticsMaxDepth = 512.0f;
		bool EnableWaterOptics = false;
		float WaterClarity = 5.0f;
		bool EnableCurrentDetail = false;
		bool EnableRapidsFoam = false;
	};

	Settings settings{};
	winrt::com_ptr<ID3D11ShaderResourceView> causticsView;
	WaterEffectsSim::ShallowWaterSim shallowWaterSim;

	virtual inline std::string GetName() override { return "Water Effects"; }
	virtual std::string GetDisplayName() override { return T("feature.water_effects.name", "Water Effects"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "WaterEffects"; }
	virtual inline std::string_view GetShaderDefineName() override { return "WATER_EFFECTS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.water_effects.description", "Water Effects enhances water rendering with real-time shallow-water ripples, Snell-refracted chromatic caustics, and underwater lighting effects.\nThis feature adds interactive wave propagation and dynamic underwater light patterns."),
			{ T("feature.water_effects.key_feature_1", "Real-time Shallow Water Equations (SWE) ripples"),
				T("feature.water_effects.key_feature_2", "Snell-refracted chromatic underwater caustics"),
				T("feature.water_effects.key_feature_3", "Interactive player, NPC, and raindrop wave propagation"),
				T("feature.water_effects.key_feature_4", "Improved water parallax and visual fidelity"),
				T("feature.water_effects.key_feature_5", "Atmospheric underwater lighting") } };
	};

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief Marks only matching river foam geometry for the effect shader. */
	bool IsRiverSheet(const RE::BSRenderPass& a_pass) const;

	/** @brief Loads the water caustics DDS texture and allocates SWE compute resources. */
	virtual void SetupResources() override;

	/** @brief Binds WaterEffects SRVs before cubemap reflections without double-stepping SWE physics. */
	virtual void ReflectionsPrepass() override;

	/** @brief Steps the SWE simulation once per frame and binds PS SRVs (t58, t59, t65). */
	virtual void Prepass() override;

	/** @brief Releases cached SWE compute shaders for recompilation. */
	virtual void ClearShaderCache() override;

	/** @brief Resets SWE wave grids when starting a new game or reloading a save. */
	virtual void GameReset() override;

	/** @brief Resets SWE wave grids after loading a save. */
	virtual void GameLoaded() override;

	/** @brief Draws Water Effects SWE and caustics settings in the overlay UI. */
	virtual void DrawSettings() override;

	/** @brief Opts in to the standard feature Debug section. */
	virtual bool HasDebugSection() const override { return true; }

	/** @brief Draws live SWE telemetry, controls, and buffer viewers inside Util::DebugSection. */
	virtual void DrawDebugSection() override;

	/** @brief Loads settings from JSON with range sanitization. */
	virtual void LoadSettings(json& o_json) override;

	/** @brief Saves settings to JSON. */
	virtual void SaveSettings(json& o_json) override;

	/** @brief Restores default SWE and caustics settings. */
	virtual void RestoreDefaultSettings() override;

	virtual bool IsCore() const override { return true; };

	/** @brief Returns the derived SWE wave normal + height + curl/foam SRV (t58). */
	ID3D11ShaderResourceView* GetSWENormalsSRV() const { return shallowWaterSim.GetNormalsSRV(); }

	/** @brief Returns the shared SWE & caustics parameter structured buffer SRV (t59). */
	ID3D11ShaderResourceView* GetSWEParamsSRV() const { return shallowWaterSim.GetParamsSRV(); }

	/** @brief Returns the legacy tileable water caustics texture SRV (t65). */
	ID3D11ShaderResourceView* GetCausticsSRV() const { return causticsView.get(); }

	/** @brief Feeds an external wind velocity and turbulence scalar (e.g. from TreeWind) into SWE excitation. */
	void SetExternalWindField(const float2& a_windVelocity, float a_windTurbulence)
	{
		shallowWaterSim.SetExternalWindField(a_windVelocity, a_windTurbulence);
	}

private:
	WaterEffectsSim::SimConfig BuildSimConfig() const;
	void BindPixelShaderResources() const;
	void SanitizeSettings();

	Util::FrameChecker simFrameChecker;
};
#ifdef _MSC_VER
#	pragma warning(pop)
#endif
