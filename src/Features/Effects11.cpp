#include "Effects11.h"

#include "Effects11/ENBExtender.h"
#include "Effects11/ENBHelper.h"
#include "Effects11/Editor/Effects11Editor.h"
#include "Effects11/EffectManager.h"
#include "Effects11/PresetManager.h"
#include "Effects11/SettingManager.h"
#include "Effects11/WeatherManager.h"
#include "Utils/D3D11StateBackup.h"

#include "CloudShadows.h"
#include "Deferred.h"
#include "FeatureOverridePolicy.h"
#include "Globals.h"
#include "HDRDisplay.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "PostProcessing.h"
#include "PostProcessingMode.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "ProceduralAurora.h"
#include "ShaderCache.h"
#include "SkySync.h"
#include "State.h"
#include "TerrainShadows.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/Moon.h"
#include "Utils/UI.h"

bool Effects11::HasShaderDefine(RE::BSShader::Type)
{
	return IsActive();
}

namespace
{
	/** @brief The game's volumetric lighting settings, blended by Sky::Update for the current weather and time. */
	RE::BSVolumetricLightingRenderData& GetGameVolumetricLighting()
	{
		static auto& volumetricLighting = *reinterpret_cast<RE::BSVolumetricLightingRenderData*>(REL::RelocationID(527719, 414629).address() - offsetof(RE::BSVolumetricLightingRenderData, color));
		return volumetricLighting;
	}

	/** @brief Largest radiance the main render target can hold; the procedural sun is encoded below it for alpha blending. */
	float GetMainTargetRadianceLimit()
	{
		const auto renderer = globals::game::renderer;
		const auto rtv = renderer ? renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].RTV : nullptr;
		if (!rtv)
			return 1.0f;

		D3D11_RENDER_TARGET_VIEW_DESC desc{};
		rtv->GetDesc(&desc);
		switch (desc.Format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R11G11B10_FLOAT:
			return 4096.0f;
		default:
			return 1.0f;
		}
	}

	/** @brief A screen-sized 2D texture with an SRV, plus an RTV and/or UAV on request. */
	std::unique_ptr<Texture2D> CreateScreenTexture(uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, bool a_renderTarget, bool a_unorderedAccess, const char* a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (a_renderTarget)
			desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
		if (a_unorderedAccess)
			desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;

		auto texture = std::make_unique<Texture2D>(desc, a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		texture->CreateSRV(srvDesc);

		if (a_renderTarget) {
			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			rtvDesc.Format = a_format;
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			texture->CreateRTV(rtvDesc);
		}

		if (a_unorderedAccess) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			texture->CreateUAV(uavDesc);
		}

		return texture;
	}

	/** @brief Binds the effect manager's fullscreen quad, copy vertex shader and default raster/depth state. */
	void BindFullscreenQuad(ID3D11DeviceContext* a_context, EffectManager& a_effectManager)
	{
		UINT stride = 20;
		UINT offset = 0;
		ID3D11Buffer* vertexBuffers[] = { a_effectManager.quadVertexBuffer.get() };
		a_context->IASetVertexBuffers(0, 1, vertexBuffers, &stride, &offset);
		a_context->IASetInputLayout(a_effectManager.inputLayout.get());
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		a_context->VSSetShader(a_effectManager.copyVertexShader.get(), nullptr, 0);
		a_context->RSSetState(a_effectManager.rasterizerState.get());
		a_context->OMSetDepthStencilState(nullptr, 0);
	}

	/** @brief The sky body the sun rays stream from this frame. */
	struct SunRaysLight
	{
		float3 color;
		RE::NiPoint3 direction;
		float billboardTan = 0.0f;
		float maskExponent = 0.0f;
		bool isSun = false;
	};

	/** @brief Mirrors cbuffer SunRaysData in SunRaysPS.hlsl. */
	struct SunRaysData
	{
		float2 lightUV;
		float2 uvScale;
		float2 uvMax;
		float blurFactor;
		uint32_t stepCount;
		float3 lightDirection;
		float lightBillboardTan;
		float3 raysColor;
		float maskBrightness;
		float maskExponent;
		uint32_t weightedSteps;
		uint32_t useNoise;
		float invScreenWidth;
	};
	static_assert(sizeof(SunRaysData) == 80);

	/** @brief Picks the visible sun, else the Sky Sync moon when moon rays are on; false when neither qualifies. */
	bool SelectSunRaysLight(RE::Sky* a_sky, const Effects11::PerFrame& a_perFrame, bool a_sunRays, bool a_moonRays, SunRaysLight& a_light)
	{
		// The sun disc's mask falls off much more sharply than the larger, softer moon discs
		static constexpr float sunMaskExponent = 32.0f;
		static constexpr float moonMaskExponent = 4.0f;
		const auto& skySync = globals::features::skySync;

		if (a_sunRays && Util::GetSunVisibility(a_sky->sun) > 0.0f) {
			if (const auto prop = skyrim_cast<RE::BSSkyShaderProperty*>(a_sky->sun->sunBase->GetGeometryRuntimeData().shaderProperty.get())) {
				const auto& blend = prop->kBlendColor;
				a_light = { float3(blend.red, blend.green, blend.blue) * blend.alpha, skySync.GetCelestialDirection(a_sky, SkySync::Caster::Sun), a_perFrame.SunBillboardTan, sunMaskExponent, true };
				return true;
			}
		}

		if (!a_moonRays)
			return false;

		const auto caster = skySync.GetMoonLightCaster(a_sky);
		if (caster == SkySync::Caster::Zenith)
			return false;

		const bool masser = caster == SkySync::Caster::Masser;
		const auto moonColor = Util::Moon::GetLightColor(masser ? a_sky->masser : a_sky->secunda, masser ? Util::Moon::MasserBaseColor : Util::Moon::SecundaBaseColor,
			skySync.settings.NewMoonIntensity, skySync.settings.CrescentMoonIntensity, skySync.settings.FullMoonIntensity)
		                           .GetColor();
		a_light = { float3(moonColor.x, moonColor.y, moonColor.z), skySync.GetCelestialDirection(a_sky, caster), masser ? a_perFrame.MasserBillboardTan : a_perFrame.SecundaBillboardTan, moonMaskExponent, false };
		return true;
	}

	/** @brief Ray colour from the [RAYS] multipliers; sun rays also pick up a_skyColor, tinted by the sun. */
	float3 GetSunRaysColor(const SunRaysLight& a_light, float a_lightPeak, const float3& a_skyColor)
	{
		static constexpr float sunGain = 1.5f;
		static constexpr float skyGain = 0.5f;
		static constexpr float sunAmountScale = 3.0f;  // a sun summing to 1/3 or more lends the sky colour in full

		auto& settingManager = SettingManager::GetSingleton();
		if (!a_light.isSun)
			return a_light.color * settingManager.GetInterpolatedTimeOfDayValue("MoonRaysMultiplier", "RAYS");

		const float3 tint = (a_light.color + float3(1e-5f)) / a_lightPeak;
		const float multiplier = settingManager.GetInterpolatedTimeOfDayValue("SunRaysMultiplier", "RAYS");
		const float skyAmount = settingManager.GetInterpolatedTimeOfDayValue("SkyColorAmount", "RAYS") * multiplier;
		if (settingManager.GetValue<bool>("UseLinearMath", "RAYS"))
			return tint * multiplier + a_skyColor * skyAmount;

		const float sunAmount = std::clamp((a_light.color.x + a_light.color.y + a_light.color.z) * sunAmountScale, 0.0f, 1.0f);
		return a_light.color * tint * (sunGain * multiplier) + a_skyColor * tint * (sunAmount * skyAmount * skyGain);
	}
}

void Effects11::UpdateSkyScattering(PerFrame& a_data)
{
	auto& settingManager = SettingManager::GetSingleton();
	auto timeOfDay = [&](const char* a_key, const char* a_category = "SKYSCATTERING") {
		return settingManager.GetInterpolatedTimeOfDayValue(a_key, a_category);
	};

	auto sky = globals::game::sky;

	// Mirror the direction below the horizon while the sun is hidden (e.g. by a weather)
	if (sky && sky->sun) {
		auto direction = globals::features::skySync.GetCelestialDirection(sky, SkySync::Caster::Sun);
		if (Util::GetSunVisibility(sky->sun) <= 0.0f && direction.z > 0.0f)
			direction.z = -direction.z;
		scatteringSunDirection = { direction.x, direction.y, direction.z };
	}

	const float sunHeight = scatteringSunDirection.z;
	const float sunFade = std::sqrt(std::clamp(1.0f + 2.0f * sunHeight, 0.0f, 1.0f));

	const float colorFromSun = timeOfDay("ColorFromSun");
	const auto scatteringColor = settingManager.GetInterpolatedColorTimeOfDayValue("ScatteringColor", "SKYSCATTERING");
	const float3 color = {
		(1.0f + (scatteringSunColor.x - 1.0f) * colorFromSun) * scatteringColor.x * sunFade,
		(1.0f + (scatteringSunColor.y - 1.0f) * colorFromSun) * scatteringColor.y * sunFade,
		(1.0f + (scatteringSunColor.z - 1.0f) * colorFromSun) * scatteringColor.z * sunFade
	};
	a_data.SkyScatteringColor = color;

	// Dust absorbs the channels the scattering color is weakest in, reddening the horizon band
	const float colorPeak = std::max({ color.x, color.y, color.z, 1e-6f });
	const float dustDensity = timeOfDay("DustDensity");
	const float dustTint = 2.0f * dustDensity * dustDensity;
	a_data.SkyScatteringDustTint = {
		std::max(0.0f, 1.0f - color.x / colorPeak) * dustTint,
		std::max(0.0f, 1.0f - color.y / colorPeak) * dustTint,
		std::max(0.0f, 1.0f - color.z / colorPeak) * dustTint
	};

	const float dustVolume = timeOfDay("DustVolume");
	const float horizonRange = timeOfDay("HorizonRange");
	const float atmosphereThickness = timeOfDay("AtmosphereThickness");
	const float airGlowRange = timeOfDay("AirGlowRange");
	const float sunGlowRange = timeOfDay("SunGlowRange");
	const float moonGlowRange = timeOfDay("MoonGlowRange");
	const float amount = timeOfDay("Amount");

	a_data.SkyScatteringIntensity = timeOfDay("Intensity");
	a_data.SkyScatteringShadowAmount = std::clamp(timeOfDay("ShadowAmount"), 0.0f, 1.0f);
	a_data.SkyScatteringAmount = amount * amount;
	a_data.SkyScatteringDustDarkening = timeOfDay("DustDarkening");
	a_data.SkyScatteringDustVolume = 0.02f / std::max(dustVolume * dustVolume, 1e-7f);
	a_data.SkyScatteringSunDirection = scatteringSunDirection;
	a_data.SkyScatteringSunVisibility = std::clamp((sunHeight + 0.1f) * 5.0f, 0.0f, 1.0f);
	a_data.SkyScatteringHorizonRange = 1.0f / std::max(horizonRange * horizonRange * horizonRange, 1e-6f);
	a_data.SkyScatteringAtmosphereThickness = 100.0f / std::max(atmosphereThickness * atmosphereThickness, 1e-6f);
	a_data.SkyScatteringAirGlowIntensity = timeOfDay("AirGlowIntensity");
	a_data.SkyScatteringAirGlowRange = 1.0f / std::max(airGlowRange * airGlowRange, 1e-6f);
	a_data.SkyScatteringSunGlowIntensity = timeOfDay("SunGlowIntensity");
	a_data.SkyScatteringSunGlowRange = 10.0f / std::max(sunGlowRange * sunGlowRange, 1e-6f);
	a_data.SkyScatteringMoonGlowAmount = timeOfDay("MoonGlowAmount");
	a_data.SkyScatteringMoonGlowRange = 10.0f / std::max(moonGlowRange * moonGlowRange, 1e-6f);
	a_data.SkyScatteringSunIntensity = timeOfDay("SunIntensity", "SKY");

	const float cloudsIntensity = timeOfDay("CloudsIntensity", "SKY");
	const auto cloudsColorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("CloudsColorFilter", "SKY");
	a_data.CloudsIntensity = cloudsIntensity;
	a_data.CloudsColorFilter = { cloudsColorFilter.x, cloudsColorFilter.y, cloudsColorFilter.z };
	a_data.CloudsVertexAlphaBoost = timeOfDay("CloudsVertexAlphaBoost", "SKY");
	a_data.CloudsEdgeClamp = settingManager.GetValue<float>("CloudsEdgeClamp", "SKY");
	a_data.CloudsEdgeFadePower = 64.0f - 60.0f * settingManager.GetValue<float>("CloudsEdgeFadeRange", "SKY");

	a_data.CloudsLightingSunIntensity = cloudsIntensity * timeOfDay("CloudsLightingSunMultiplier") + timeOfDay("CloudsLightingSunMinIntensity");
	a_data.CloudsLightingMoonIntensity = timeOfDay("CloudsLightingMoonIntensity");
	a_data.EnableCloudsLightingFromMoon = settingManager.GetValue<bool>("EnableCloudsLightingFromMoon", "SKYSCATTERING");
	a_data.CalculateCloudsEdgeFromScattering = settingManager.GetValue<bool>("CalculateCloudsEdgeFromScattering", "SKYSCATTERING");
	a_data.CloudsLightingDesaturation = std::clamp(timeOfDay("CloudsLightingDesaturation"), -1.0f, 1.0f);
	a_data.CloudsLightingForwardScattering = std::max(0.0f, timeOfDay("CloudsLightingForwardScattering"));
	a_data.CloudsLightingDensity = std::max(0.0f, timeOfDay("CloudsLightingDensity"));

	// Fallback sun size matches the vanilla sun billboard; moons without a bound get no rim or glow
	a_data.SunBillboardTan = 425.0f / 400.0f;
	a_data.MasserBillboardTan = 0.0f;
	a_data.SecundaBillboardTan = 0.0f;
	if (sky && sky->root) {
		const auto& viewer = sky->root->world.translate;
		if (sky->sun && sky->sun->sunBase)
			a_data.SunBillboardTan = Util::GetBillboardHalfTan(sky->sun->sunBase.get(), viewer, a_data.SunBillboardTan);
		if (sky->masser && sky->masser->moonMesh)
			a_data.MasserBillboardTan = Util::GetBillboardHalfTan(sky->masser->moonMesh.get(), viewer, 0.0f);
		if (sky->secunda && sky->secunda->moonMesh)
			a_data.SecundaBillboardTan = Util::GetBillboardHalfTan(sky->secunda->moonMesh.get(), viewer, 0.0f);
	}
}

Effects11::PerFrame Effects11::GetCommonBufferData()
{
	if (!IsActive())
		return {};

	if (!loaded)
		return {};

	CheckCommonData();

	if (!perFrameCacheChecker.IsNewFrame())
		return perFrameCache;

	auto& settingManager = SettingManager::GetSingleton();
	PerFrame data{};

	data.Enable = enableEffect;
	data.ColorPow = settingManager.GetInterpolatedTimeOfDayValue("ColorPow", "ENVIRONMENT");
	if (enableEffect)
		data.SkyScaleMultiplier = settingManager.GetValue<bool>("DisableWrongSkyMath", "SKY") ? 0.0f : settingManager.GetInterpolatedTimeOfDayValue("GradientIntensity", "SKY");

	data.CloudsCurve = settingManager.GetInterpolatedTimeOfDayValue("CloudsCurve", "SKY");
	data.CloudsDesaturation = settingManager.GetInterpolatedTimeOfDayValue("CloudsDesaturation", "SKY");
	data.CloudsEdgeIntensity = settingManager.GetValue<bool>("EnableCloudsEdge", "SKYSCATTERING") ? settingManager.GetValue<float>("CloudsEdgeIntensity", "SKY") : 0.0f;
	data.CloudsEdgeMoonMultiplier = settingManager.GetInterpolatedTimeOfDayValue("CloudsEdgeMoonMultiplier", "SKY");

	// StarsCurve 1..4 maps to a 0..1 blend from linear stars toward stars^4
	data.StarsCurve = std::max((settingManager.GetInterpolatedTimeOfDayValue("StarsCurve", "SKY") - 1.0f) / 3.0f, 0.0f);
	data.StarsIntensity = settingManager.GetInterpolatedTimeOfDayValue("StarsIntensity", "SKY");
	data.MoonCurve = settingManager.GetInterpolatedTimeOfDayValue("MoonCurve", "SKY");
	data.EnableAnimatedStars = settingManager.GetValue<bool>("EnableAnimatedStars", "SKY");
	data.StarsAnimationTime = settingManager.GetValue<float>("StarsAnimationTime", "SKY");
	data.StarsAnimationDensity = settingManager.GetValue<float>("StarsAnimationDensity", "SKY");
	data.StarsAnimationIntensity = settingManager.GetValue<float>("StarsAnimationIntensity", "SKY");
	// The procedural aurora passes through unchanged so only its own settings shape it
	const bool proceduralAurora = globals::features::proceduralAurora.IsActive();
	data.AuroraIntensity = proceduralAurora ? 1.0f : settingManager.GetInterpolatedTimeOfDayValue("AuroraBorealisIntensity", "SKY");
	data.AuroraCurve = proceduralAurora ? 1.0f : settingManager.GetInterpolatedTimeOfDayValue("AuroraBorealisCurve", "SKY");
	data.FixBlackCrush = settingManager.GetValue<bool>("FixBlackCrush", "SKY");

	data.VolumetricRaysDesaturation = settingManager.GetInterpolatedTimeOfDayValue("Desaturation", "GAMEVOLUMETRICRAYS");
	auto colorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("ColorFilter", "GAMEVOLUMETRICRAYS");
	data.VolumetricRaysColorFilter = { colorFilter.x, colorFilter.y, colorFilter.z };

	data.UseProceduralGradientWeights = enableEffect && settingManager.GetValue<bool>("UseProceduralGradientWeights", "SKY");
	data.ProceduralGradientWeightCurve = settingManager.GetInterpolatedTimeOfDayValue("ProceduralGradientWeightCurve", "SKY");

	data.LightSpriteIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "LIGHTSPRITE");
	data.LightSpriteCurve = settingManager.GetInterpolatedTimeOfDayValue("Curve", "LIGHTSPRITE");

	const auto fogColorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("ColorFilter", "VOLUMETRICFOG");
	data.VolumetricFogColorFilter = { fogColorFilter.x, fogColorFilter.y, fogColorFilter.z };
	data.VolumetricFogIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "VOLUMETRICFOG");
	data.VolumetricFogCurve = settingManager.GetInterpolatedTimeOfDayValue("Curve", "VOLUMETRICFOG");
	data.VolumetricFogOpacity = settingManager.GetInterpolatedTimeOfDayValue("Opacity", "VOLUMETRICFOG");
	data.VolumetricFogShadowAmount = settingManager.GetInterpolatedTimeOfDayValue("ShadowAmount", "VOLUMETRICFOG");
	data.VolumetricFogEnableLighting = settingManager.GetValue<bool>("EnableLighting", "VOLUMETRICFOG");
	data.VolumetricFogEnableShadows = settingManager.GetValue<bool>("EnableShadows", "VOLUMETRICFOG");

	data.GameVolumetricRaysDisableDithering = settingManager.GetValue<bool>("DisableGameDithering", "GAMEVOLUMETRICRAYS");
	const auto& gameVolumetricLighting = GetGameVolumetricLighting();
	// Interiors light VL from the lighting template, which the sunlight grade never touched
	data.GameVolumetricRaysLightScale = Util::IsInterior() ? float3{ 1.0f, 1.0f, 1.0f } : directLightingUngradeScale;
	data.GameVolumetricRaysCustomContribution = gameVolumetricLighting.customColor.contribution;
	data.GameVolumetricRaysCustomColor = { gameVolumetricLighting.color.red, gameVolumetricLighting.color.green, gameVolumetricLighting.color.blue };

	data.ParticleIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "PARTICLE");
	data.ParticleLightingInfluence = settingManager.GetInterpolatedTimeOfDayValue("LightingInfluence", "PARTICLE");
	data.ParticleAmbientInfluence = settingManager.GetInterpolatedTimeOfDayValue("AmbientInfluence", "PARTICLE");
	data.ParticlePointLightingInfluence = settingManager.GetInterpolatedTimeOfDayValue("PointLightingInfluence", "PARTICLE");

	data.EnableVolumetricRays = enableEffect && settingManager.GetValue<bool>("EnableVolumetricRays", "EFFECT");
	data.VolumetricRaysIntensity = settingManager.GetInterpolatedTimeOfDayValue("Intensity", "VOLUMETRICRAYS");
	data.VolumetricRaysDensity = settingManager.GetInterpolatedTimeOfDayValue("Density", "VOLUMETRICRAYS");
	data.VolumetricRaysSkyColorAmount = settingManager.GetInterpolatedTimeOfDayValue("SkyColorAmount", "VOLUMETRICRAYS");
	// Indexed by [VOLUMETRICRAYS] Quality + 1; lower Quality values are finer.
	static constexpr uint32_t volumetricRaysSamples[4] = { 24, 16, 12, 8 };
	data.VolumetricRaysSampleCount = volumetricRaysSamples[std::clamp(static_cast<int>(std::lround(settingManager.GetValue<float>("Quality", "VOLUMETRICRAYS"))) + 1, 0, 3)];
	if (const auto sky = globals::game::sky) {
		const auto& horizonColor = sky->skyColor[(uint)RE::TESWeather::ColorTypes::kHorizon];
		data.VolumetricRaysSkyColor = { horizonColor.red, horizonColor.green, horizonColor.blue };
	}

	data.EnableCloudsScattering = enableEffect && settingManager.GetValue<bool>("EnableCloudsScattering", "EFFECT");
	UpdateSkyScattering(data);

	const auto fire = FeatureOverride::GetSnapshot().fire;
	data.FireIntensity = fire.intensity;
	data.FireCurve = fire.curve;

	data.EnableProceduralSun = FeatureOverride::IsOwned(FeatureOverride::Slot::ProceduralSun);

	data.EnableWater = enableEffect && settingManager.GetValue<bool>("EnableWater", "EFFECT");
	data.WaterWavesAmplitude = settingManager.GetInterpolatedTimeOfDayValue("WavesAmplitude", "WATER");
	data.WaterMuddiness = settingManager.GetValue<float>("Muddiness", "WATER");
	data.WaterSunLightingMultiplier = settingManager.GetValue<float>("SunLightingMultiplier", "WATER");
	data.WaterSunSpecularMultiplier = settingManager.GetValue<float>("SunSpecularMultiplier", "WATER");
	data.WaterFresnelMin = settingManager.GetValue<float>("FresnelMin", "WATER");
	data.WaterFresnelMax = settingManager.GetValue<float>("FresnelMax", "WATER");
	data.WaterFresnelMultiplier = settingManager.GetValue<float>("FresnelMultiplier", "WATER");
	data.WaterReflectionAmount = settingManager.GetValue<float>("ReflectionAmount", "WATER");

	{
		// The ENB keys describe a disc drawn across the sun billboard: Size is its radius as a share of
		// the billboard (0.04 per unit) and the glow fades out at the billboard edge. They are mapped to
		// the angular disc and halo through the billboard's measured angular size, so presets keep their sun.
		// Keeps the halo falloff finite: an infinite one makes the halo inf * 0 = NaN at the disc edge
		static constexpr float minHaloFalloffFactor = 1e-3f;
		const float billboardTan = std::max(data.SunBillboardTan, 1e-4f);
		const float size = std::max(settingManager.GetValue<float>("Size", "PROCEDURALSUN"), 0.0f);
		const float edgeSoftness = settingManager.GetValue<float>("EdgeSoftness", "PROCEDURALSUN");
		const float glowCurve = std::max(minHaloFalloffFactor, settingManager.GetInterpolatedTimeOfDayValue("GlowCurve", "PROCEDURALSUN"));

		const float diskRadius = std::min(size * 0.04f, 1.0f);
		proceduralSunAngularRadius = std::atan(diskRadius * billboardTan);

		data.ProceduralSunDiskCos = std::cos(proceduralSunAngularRadius);
		data.ProceduralSunHaloCos = 1.0f / std::sqrt(1.0f + billboardTan * billboardTan);
		// The old edge spanned softness^2 of the disc's squared radius, and the disc profile works in the same space
		data.ProceduralSunEdgeSoftness = std::clamp(edgeSoftness * edgeSoftness, 0.01f, 1.0f);
		data.ProceduralSunHaloFalloff = 100.0f / (std::max(1.0f - diskRadius * diskRadius, minHaloFalloffFactor) * glowCurve);
		data.ProceduralSunHaloIntensity = std::max(settingManager.GetInterpolatedTimeOfDayValue("GlowIntensity", "PROCEDURALSUN"), 0.0f);
		data.ProceduralSunRadianceLimit = GetMainTargetRadianceLimit();

		// L = E * referenceSolidAngle / solid angle: preset tonemaps break on a physical (~1e4 E) sun, so a disc of
		// this radius shows the sunlight itself, and smaller discs get brighter as the same energy concentrates
		static constexpr float referenceDiscRadius = DirectX::XMConvertToRadians(1.0f);
		// 4 pi sin^2(r / 2) is the solid angle 2 pi (1 - cos r), without the small-angle cancellation
		const auto solidAngle = [](float a_radius) {
			const float halfAngleSin = std::sin(a_radius * 0.5f);
			return 4.0f * std::numbers::pi_v<float> * halfAngleSin * halfAngleSin;
		};
		const float discSolidAngle = solidAngle(proceduralSunAngularRadius);
		data.ProceduralSunDiskRadiance = discSolidAngle > 0.0f ? solidAngle(referenceDiscRadius) / discSolidAngle : 0.0f;
	}

	perFrameCache = data;
	return data;
}

void Effects11::DrawSettings()
{
	Effects11Editor::GetSingleton().DrawLauncher();

	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.IsInitialized())
		return;

	const bool presetLoaded = effectManager.IsPresetLoaded();
	const Util::LockedSection modeLock(presetLoaded && PostProcessingMode::Get() != PostProcessingMode::Mode::Effects11,
		T("feature.effects11.editor.not_active_mode", "Effects 11 is not the active mode, so its settings have no effect. Select Effects 11 above to use them."));

	ImGui::Spacing();
	ImGui::SeparatorText(T("feature.effects11.section_hdr_output", "HDR Output"));

	bool float16Output = IsFloat16OutputEnabled();
	if (ImGui::Checkbox(T("feature.effects11.enable_float16_output", "Float16 Intermediate Output (TextureSDRTemp)"), &float16Output))
		SetFloat16OutputEnabled(float16Output);
	Util::AddTooltip(T("feature.effects11.enable_float16_output_tooltip",
		"Upgrades TextureSDRTemp, TextureSDRTemp2 and enbeffectpostpass.fx scratch buffers from 10-bit UNORM to 16-bit floating point (R16G16B16A16_FLOAT). "
		"Preserves highlights above 1.0 for HDR-aware presets, disables 8-bit SDR dithering, and skips Pumbo AutoHDR expansion when HDR Display is active."));

	if (float16Output && globals::features::hdrDisplay.loaded && globals::features::hdrDisplay.settings.enableHDR) {
		Util::Text::Success("%s", T("feature.effects11.float16_hdr_active", "Direct Float16 HDR output active (AutoHDR expansion bypassed)."));
	}

	auto& postProcessing = globals::features::postProcessing;
	if (!postProcessing.loaded)
		return;

	ImGui::Spacing();
	ImGui::SeparatorText(T("feature.effects11.section_pp_handoff", "Post Processing Stage Handoff"));
	Util::SettingHint(T("feature.effects11.pp_handoff_hint",
						  "Delegate individual ENB post-processing stages to Rogue Shaders' native Post Processing implementations. "
						  "Remembered for the active preset pack; falls back to ENB if shaders are still compiling."),
		false);

	auto drawStageHandoff = [&](E11Handoff::Feature a_feature, const char* a_label, const char* a_tooltip, PostProcessing::FeaturePipelineIndex a_ppIndex) {
		bool handedOffState = IsHandedOff(a_feature);
		if (ImGui::Checkbox(a_label, &handedOffState))
			UnifiedPresetCatalog::GetSingleton().SetSceneControl(a_feature, handedOffState);
		Util::AddTooltip(a_tooltip);
		if (handedOffState) {
			const auto* ppFeature = postProcessing.pipeline[static_cast<size_t>(a_ppIndex)].get();
			if (ppFeature && !ppFeature->IsActive()) {
				ImGui::SameLine();
				Util::TextUnformattedDisabled(T("feature.effects11.pp_stage_disabled", "(Disabled in Post Processing)"));
			}
		}
	};

	drawStageHandoff(E11Handoff::Feature::PostDoF,
		T("feature.effects11.handoff_dof", "Use Post Processing Depth of Field"),
		T("feature.effects11.handoff_dof_tooltip", "Skips enbdepthoffield.fx and runs Rogue Shaders' Depth of Field on the scene before bloom and enbeffect.fx."),
		PostProcessing::FeaturePipelineIndex::DoF);

	drawStageHandoff(E11Handoff::Feature::PostBloom,
		T("feature.effects11.handoff_bloom", "Use Post Processing COD Bloom"),
		T("feature.effects11.handoff_bloom_tooltip", "Skips enbbloom.fx, runs Rogue Shaders' COD Bloom, and binds its bloom output into enbeffect.fx as TextureBloom."),
		PostProcessing::FeaturePipelineIndex::CODBloom);

	drawStageHandoff(E11Handoff::Feature::PostAdaptation,
		T("feature.effects11.handoff_adaptation", "Use Post Processing Auto Exposure"),
		T("feature.effects11.handoff_adaptation_tooltip", "Skips enbadaptation.fx, runs Rogue Shaders' Histogram Auto Exposure, and publishes its adapted luminance to TextureAdaptation."),
		PostProcessing::FeaturePipelineIndex::AutoExposure);
}

bool Effects11::IsUseEffectEnabled() const
{
	return loaded && SettingManager::GetSingleton().GetValue<bool>("UseEffect", "GLOBAL");
}

bool Effects11::IsPresetEnabled() const
{
	auto& manager = EffectManager::GetSingleton();
	return IsUseEffectEnabled() && manager.IsInitialized() && manager.IsPresetLoaded();
}

void Effects11::ToggleEnabled()
{
	using PostProcessingMode::Mode;
	// Effects 11 running since startup has no prior mode, so it falls back to Post Processing when installed.
	static Mode modeBeforeEffects11 = Mode::PostProcessing;
	const Mode current = PostProcessingMode::Get();
	if (current == Mode::Effects11) {
		if (!PostProcessingMode::Set(modeBeforeEffects11))
			PostProcessingMode::Set(Mode::Vanilla);
	} else if (PostProcessingMode::Set(Mode::Effects11)) {
		modeBeforeEffects11 = current;
	} else {
		return;
	}
	// Keyboard changes bypass ImGui's edit tracking.
	globals::shaderCache->SetRecachePending(true);
	globals::state->CheckCoreSettingsChanged();
}

void Effects11::SetUseEffect(bool enabled)
{
	auto& settingManager = SettingManager::GetSingleton();
	settingManager.SetValue<bool>(settingManager.GetSettingID("UseEffect", "GLOBAL"), enabled);
	UpdateOverridePolicy();
}

void Effects11::Load()
{
	ENBExtender::SuppressHelperPrompt();
	UpdateOverridePolicy();
}

void Effects11::SetupResources()
{
	auto& presetManager = PresetManager::GetSingleton();
	presetManager.DiscoverPresets();
	// A missing explicit choice must not silently activate a different library preset.
	const auto& requested = PostProcessingMode::RequestedPreset();
	bool load = requested ? presetManager.SetActivePreset(*requested) :
	                        !presetManager.IsLegacyActive() || presetManager.HasLegacyInstall();
	if (!load && !requested) {
		// Old hybrid installations can have a loose post-pass in the game
		// root without a full preset or enbseries.ini.
		const auto series = presetManager.GetENBSeriesPath();
		std::error_code ec;
		load = std::filesystem::is_regular_file(series / "enbeffectpostpass.fx", ec) ||
		       std::filesystem::is_regular_file(series / PresetManager::kRequiredEffectFile, ec);
	}
	EffectManager::GetSingleton().Initialize(load);
	UpdateOverridePolicy();
}

void Effects11::PostSetupResources()
{
	resourcesReady = true;
	// No shader has compiled against presetActive yet, so boot skips the Reload and its wait on queued compiles.
	SyncPresetActive(false);
}

void Effects11::Reset()
{
	if (FeatureOverride::IsOwned(FeatureOverride::Slot::HDRDisplay))
		FeatureOverride::SetAutoHDR(false);
	if (resourcesReady)
		SyncPresetActive(true);
}

void Effects11::SyncPresetActive(bool a_reloadShaders)
{
	PostProcessingMode::ApplyPending();
	const bool enabled = IsPresetEnabled();
	if (!enabled && IsUseEffectEnabled() && EffectManager::GetSingleton().IsInitialized())
		PostProcessingMode::RecoverFailedEffect();
	if (enabled != presetActive) {
		// UseEffect can also turn on from an ini reload or preset switch; Post Processing must still yield.
		if (enabled)
			PostProcessingMode::Set(PostProcessingMode::Mode::Effects11);
		const auto activate = [this, enabled] {
			presetActive = enabled;
			if (!enabled)
				enableEffect = false;
			// Shader workers must see the new linear lighting gate before Reload restarts them.
			UpdateOverridePolicy();
		};
		if (a_reloadShaders)
			globals::shaderCache->Reload(activate);
		else
			activate();
	} else if (!presetActive) {
		// Inactive presets skip CheckCommonData, but can still supply a hybrid post-pass.
		UpdateOverridePolicy();
	}
}

void Effects11::ClearShaderCache()
{
	if (raymarchVolumetricRaysPS) {
		raymarchVolumetricRaysPS->Release();
		raymarchVolumetricRaysPS = nullptr;
	}
	if (applyVolumetricRaysPS) {
		applyVolumetricRaysPS->Release();
		applyVolumetricRaysPS = nullptr;
	}
	if (blurHCS) {
		blurHCS->Release();
		blurHCS = nullptr;
	}
	if (blurVCS) {
		blurVCS->Release();
		blurVCS = nullptr;
	}
	for (auto** shader : { &sunRaysMaskPS, &sunRaysBlurPS, &sunRaysCompositePS }) {
		if (*shader) {
			(*shader)->Release();
			*shader = nullptr;
		}
	}

	auto& effectManager = EffectManager::GetSingleton();
	effectManager.enbAdaptation.ClearShaderCache();
	if (effectManager.IsInitialized())
		effectManager.ReloadShaders();
}

float3 Curve(float3 color, float power)
{
	color.x = pow(std::max(color.x, 0.0f), power);
	color.y = pow(std::max(color.y, 0.0f), power);
	color.z = pow(std::max(color.z, 0.0f), power);

	return color;
}

float3 Desaturation(float3 color, float desaturation)
{
	float luminance = color.Dot({ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f });

	color.x = std::max(std::lerp(color.x, luminance, desaturation), 0.0f);
	color.y = std::max(std::lerp(color.y, luminance, desaturation), 0.0f);
	color.z = std::max(std::lerp(color.z, luminance, desaturation), 0.0f);

	return color;
}

float3 Intensity(float3 color, float intensity)
{
	return color * intensity;
}

float3 ColorFilter(float3 color, float3 colorFilter, float colorFilterAmount)
{
	color.x = std::lerp(color.x, 1.0f, colorFilterAmount);
	color.y = std::lerp(color.y, 1.0f, colorFilterAmount);
	color.z = std::lerp(color.z, 1.0f, colorFilterAmount);

	return color * colorFilter;
}

float3 NiToF3(RE::NiColor color)
{
	return { color.red, color.green, color.blue };
}

RE::NiColor F3ToNi(float3 color)
{
	return { color.x, color.y, color.z };
}

/** @brief A time-of-day setting moved from its interpolated value towards its Night value by nightWeight. */
static float GetNightWeightedValue(SettingManager& settingManager, std::string_view key, std::string_view category, float nightWeight)
{
	const float value = settingManager.GetInterpolatedTimeOfDayValue(key, category);
	return nightWeight > 0.0f ? std::lerp(value, settingManager.GetValue<TimeOfDayValue>(key, category)[TimeOfDayValue::Night], nightWeight) : value;
}

/** @brief Colour counterpart of GetNightWeightedValue. */
static float3 GetNightWeightedColor(SettingManager& settingManager, std::string_view key, std::string_view category, float nightWeight)
{
	const float3 value = settingManager.GetInterpolatedColorTimeOfDayValue(key, category);
	return nightWeight > 0.0f ? float3::Lerp(value, settingManager.GetValue<ColorTimeOfDayValue>(key, category)[ColorTimeOfDayValue::Night], nightWeight) : value;
}

namespace
{
	constexpr float minColorMean = 1e-4f;
	constexpr float minEffectLightingScale = 0.25f;
	constexpr float maxEffectLightingScale = 8.0f;
	constexpr float maxTransitionCorrection = 8.0f;

	float ColorMean(float3 color)
	{
		return color.Dot({ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f });
	}

	struct GradedTransition
	{
		float pct = 0.0f;
		RE::TESWeather::ColorTime first = RE::TESWeather::ColorTime::kDay;
		RE::TESWeather::ColorTime second = RE::TESWeather::ColorTime::kDay;
		float firstWeight = 1.0f;
	};

	std::optional<GradedTransition> GetGradedTransition(RE::Sky* a_sky)
	{
		const float pct = a_sky->currentWeatherPct;
		if (!(pct > 0.0f && pct < 1.0f) || !a_sky->currentWeather || !a_sky->lastWeather || a_sky->mode.get() != RE::Sky::Mode::kFull ||
			a_sky->extLightingOverride || a_sky->currentRoom || a_sky->previousRoom || Util::IsInterior())
			return std::nullopt;

		auto& effectManager = EffectManager::GetSingleton();
		auto& weatherManager = WeatherManager::GetSingleton();
		if (!SettingManager::GetSingleton().IsWeatherSystemEnabled() ||
			weatherManager.FindWeatherEntry(effectManager.currentWeatherID) == weatherManager.FindWeatherEntry(effectManager.previousWeatherID))
			return std::nullopt;

		GradedTransition result{ pct };
		RE::Sky::COLOR_BLEND timeBlend{};
		a_sky->FillColorBlend(timeBlend, a_sky->currentWeather, pct, result.first, result.second);
		result.firstWeight = std::clamp(timeBlend.blend[0] + timeBlend.blend[2], 0.0f, 1.0f);
		return result;
	}

	RE::NiColor BlendColorTimes(const RE::Sky* a_sky, RE::Color a_first, RE::Color a_second, float a_firstWeight)
	{
		RE::Sky::COLOR_BLEND blend{};
		blend.RGBVal[0] = a_first;
		blend.RGBVal[1] = a_second;
		blend.blend[0] = a_firstWeight;
		blend.blend[1] = 1.0f - a_firstWeight;
		RE::NiColor result;
		a_sky->SetColor(result, &blend, 0.0f);
		return result;
	}

	float CorrectTransition(float a_graded, float a_target, float a_blended)
	{
		return a_blended > minColorMean ? a_graded * std::clamp(a_target / a_blended, 0.0f, maxTransitionCorrection) : a_graded;
	}

	RE::NiColor CorrectTransition(const RE::NiColor& a_graded, const RE::NiColor& a_target, const RE::NiColor& a_blended)
	{
		return { CorrectTransition(a_graded.red, a_target.red, a_blended.red),
			CorrectTransition(a_graded.green, a_target.green, a_blended.green),
			CorrectTransition(a_graded.blue, a_target.blue, a_blended.blue) };
	}

	/** @brief Sun scattering tint from a sun colour before SunIntensity, which only scales the sun itself. */
	float3 SunScatteringTint(const float3& a_sunColor)
	{
		// Normalized only when brighter than 1: a dim sun (e.g. at dusk) keeps the scattering dim
		const float sunColorPeak = std::max({ a_sunColor.x, a_sunColor.y, a_sunColor.z, 1.0f });
		return { std::max(a_sunColor.x, 0.0f) / sunColorPeak, std::max(a_sunColor.y, 0.0f) / sunColorPeak, std::max(a_sunColor.z, 0.0f) / sunColorPeak };
	}
}

float3 Effects11::GradeSkyColors(std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_colors) const
{
	auto& settingManager = SettingManager::GetSingleton();

	float rawSunMean = 0.0f;
	float sunGradingRatio = 1.0f;
	{
		auto& dirLightColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSunlight];

		auto dirLightColorF3 = NiToF3(dirLightColor);
		rawSunMean = ColorMean(dirLightColorF3);

		// A near-zero scale would blow up the divide below, so treat it as unset
		static constexpr float minSunlightScale = 1e-3f;
		float sunlightScale = 1.0f;
		auto imageSpaceManager = globals::game::imageSpaceManager;
		if (imageSpaceManager) {
			const float rawSunlightScale = imageSpaceManager->GetRuntimeData().data.baseData.hdr.sunlightScale;
			sunlightScale = rawSunlightScale > minSunlightScale ? rawSunlightScale : 1.0f;
		}
		dirLightColorF3 *= sunlightScale;

		// Sky Sync lights from the night sunlight colour once the sun sets, so grade it as night too
		const float nightWeight = globals::features::skySync.GetLightNightWeight();
		auto lightingValue = [&](std::string_view key) { return GetNightWeightedValue(settingManager, key, "ENVIRONMENT", nightWeight); };

		dirLightColorF3 = Curve(dirLightColorF3, lightingValue("DirectLightingCurve"));
		dirLightColorF3 = Desaturation(dirLightColorF3, lightingValue("DirectLightingDesaturation"));
		dirLightColorF3 = ColorFilter(dirLightColorF3, GetNightWeightedColor(settingManager, "DirectLightingColorFilter", "ENVIRONMENT", nightWeight), lightingValue("DirectLightingColorFilterAmount"));
		dirLightColorF3 = Intensity(dirLightColorF3, lightingValue("DirectLightingIntensity"));

		dirLightColorF3 /= sunlightScale;

		sunGradingRatio = rawSunMean > minColorMean ? ColorMean(dirLightColorF3) / rawSunMean : 1.0f;

		dirLightColor = F3ToNi(dirLightColorF3);
	}

	{
		auto& effectLightingColor = a_colors[(uint)RE::TESWeather::ColorTypes::kEffectLighting];
		const float ambientMean = ColorMean(NiToF3(a_colors[(uint)RE::TESWeather::ColorTypes::kAmbient]));
		const float ambientGradingRatio = settingManager.GetInterpolatedTimeOfDayValue("AmbientLightingIntensity", "ENVIRONMENT");
		const float totalMean = rawSunMean + ambientMean;
		const float sunShare = !Util::IsInterior() && totalMean > minColorMean ? rawSunMean / totalMean : 0.0f;
		const float scale = std::clamp(std::lerp(ambientGradingRatio, sunGradingRatio, sunShare), minEffectLightingScale, maxEffectLightingScale);
		effectLightingColor = F3ToNi(NiToF3(effectLightingColor) * scale);
	}

	// A preset handing fog to CS leaves the vanilla fog values for Exponential Height Fog's scene settings
	if (!IsHandedOff(E11Handoff::Feature::HeightFog)) {
		auto& fogFarColor = a_colors[(uint)RE::TESWeather::ColorTypes::kFogFar];

		auto fogFarColorF3 = NiToF3(fogFarColor);

		auto fogColorCurve = settingManager.GetInterpolatedTimeOfDayValue("FogColorCurve", "ENVIRONMENT");
		auto fogColorMultiplier = settingManager.GetInterpolatedTimeOfDayValue("FogColorMultiplier", "ENVIRONMENT");

		auto fogColorFilter = settingManager.GetInterpolatedColorTimeOfDayValue("FogColorFilter", "ENVIRONMENT");
		auto fogColorFilterAmount = settingManager.GetInterpolatedTimeOfDayValue("FogColorFilterAmount", "ENVIRONMENT");

		fogFarColorF3 = Curve(fogFarColorF3, fogColorCurve);
		fogFarColorF3 = ColorFilter(fogFarColorF3, fogColorFilter, fogColorFilterAmount);
		fogFarColorF3 = Intensity(fogFarColorF3, fogColorMultiplier);

		fogFarColor = F3ToNi(fogFarColorF3);

		auto& fogNearColor = a_colors[(uint)RE::TESWeather::ColorTypes::kFogNear];

		auto fogNearColorF3 = NiToF3(fogNearColor);

		fogNearColorF3 = Curve(fogNearColorF3, fogColorCurve);
		fogNearColorF3 = ColorFilter(fogNearColorF3, fogColorFilter, fogColorFilterAmount);
		fogNearColorF3 = Intensity(fogNearColorF3, fogColorMultiplier);

		fogNearColor = F3ToNi(fogNearColorF3);
	}

	float3 sunTint = scatteringSunColor;
	if (enableEffect) {
		{
			auto& sunColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSun];

			auto sunColorF3 = NiToF3(sunColor);

			sunColorF3 = Desaturation(sunColorF3, settingManager.GetInterpolatedTimeOfDayValue("SunDesaturation", "SKY"));
			sunColorF3 = ColorFilter(sunColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("SunColorFilter", "SKY"), 0.0f);

			sunTint = SunScatteringTint(sunColorF3);

			sunColorF3 = Intensity(sunColorF3, settingManager.GetInterpolatedTimeOfDayValue("SunIntensity", "SKY"));

			sunColor = F3ToNi(sunColorF3);
		}

		{
			auto& moonColor = a_colors[(uint)RE::TESWeather::ColorTypes::kMoonGlare];

			// Sky Sync tints the moons from night colours once the sun sets, so grade them towards night by the same weight
			const float nightWeight = globals::features::skySync.GetMoonNightWeight();
			auto moonValue = [&](std::string_view key) { return GetNightWeightedValue(settingManager, key, "SKY", nightWeight); };

			auto moonColorF3 = NiToF3(moonColor);

			moonColorF3 = Curve(moonColorF3, moonValue("MoonCurve"));
			moonColorF3 = Desaturation(moonColorF3, moonValue("MoonDesaturation"));
			moonColorF3 = ColorFilter(moonColorF3, GetNightWeightedColor(settingManager, "MoonColorFilter", "SKY", nightWeight), 0.0f);
			moonColorF3 = Intensity(moonColorF3, moonValue("MoonIntensity"));

			moonColor = F3ToNi(moonColorF3);
		}

		{
			auto& sunGlareColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSunGlare];

			auto sunGlareColorF3 = NiToF3(sunGlareColor);

			sunGlareColorF3 = Intensity(sunGlareColorF3, settingManager.GetInterpolatedTimeOfDayValue("GlowIntensity", "SUNGLARE"));

			sunGlareColor = F3ToNi(sunGlareColorF3);
		}

		if (settingManager.GetValue<bool>("EnableWater", "EFFECT")) {
			auto& waterColor = a_colors[(uint)RE::TESWeather::ColorTypes::kWaterMultiplier];

			auto waterColorF3 = NiToF3(waterColor);

			waterColorF3 = Intensity(waterColorF3, settingManager.GetInterpolatedTimeOfDayValue("Brightness", "WATER"));

			waterColor = F3ToNi(waterColorF3);
		}

		float gradientIntensity = settingManager.GetInterpolatedTimeOfDayValue("GradientIntensity", "SKY");
		float gradientDesaturation = settingManager.GetInterpolatedTimeOfDayValue("GradientDesaturation", "SKY");

		{
			auto& horizonColor = a_colors[(uint)RE::TESWeather::ColorTypes::kHorizon];
			auto horizonColorF3 = NiToF3(horizonColor);

			horizonColorF3 = Curve(horizonColorF3, settingManager.GetInterpolatedTimeOfDayValue("GradientHorizonCurve", "SKY"));
			horizonColorF3 = ColorFilter(horizonColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("GradientHorizonColorFilter", "SKY"), 0.0f);
			horizonColorF3 *= settingManager.GetInterpolatedTimeOfDayValue("GradientHorizonIntensity", "SKY") * gradientIntensity;
			horizonColorF3 = Desaturation(horizonColorF3, gradientDesaturation);

			horizonColor = F3ToNi(horizonColorF3);
		}

		{
			auto& lowerColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSkyLower];
			auto lowerColorF3 = NiToF3(lowerColor);

			lowerColorF3 = Curve(lowerColorF3, settingManager.GetInterpolatedTimeOfDayValue("GradientMiddleCurve", "SKY"));
			lowerColorF3 = ColorFilter(lowerColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("GradientMiddleColorFilter", "SKY"), 0.0f);
			lowerColorF3 *= settingManager.GetInterpolatedTimeOfDayValue("GradientMiddleIntensity", "SKY") * gradientIntensity;
			lowerColorF3 = Desaturation(lowerColorF3, gradientDesaturation);

			lowerColor = F3ToNi(lowerColorF3);
		}

		{
			auto& upperColor = a_colors[(uint)RE::TESWeather::ColorTypes::kSkyUpper];
			auto upperColorF3 = NiToF3(upperColor);

			upperColorF3 = Curve(upperColorF3, settingManager.GetInterpolatedTimeOfDayValue("GradientTopCurve", "SKY"));
			upperColorF3 = ColorFilter(upperColorF3, settingManager.GetInterpolatedColorTimeOfDayValue("GradientTopColorFilter", "SKY"), 0.0f);
			upperColorF3 *= settingManager.GetInterpolatedTimeOfDayValue("GradientTopIntensity", "SKY") * gradientIntensity;
			upperColorF3 = Desaturation(upperColorF3, gradientDesaturation);

			upperColor = F3ToNi(upperColorF3);
		}
	}

	return sunTint;
}

void Effects11::BlendGradedWeathers(RE::Sky* a_sky, std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_graded) const
{
	const auto transition = GetGradedTransition(a_sky);
	if (!transition)
		return;

	using ColorTypes = RE::TESWeather::ColorTypes;
	using ColorTime = RE::TESWeather::ColorTime;
	using SkyColors = std::array<RE::NiColor, ColorTypes::kTotal>;

	const bool nightSunlight = globals::features::skySync.GetLightNightWeight() >= 1.0f;
	const float moonNightWeight = globals::features::skySync.GetMoonNightWeight();
	auto weatherColors = [&](const RE::TESWeather* a_weather) {
		auto night = [&](uint32_t a_type) {
			const auto color = a_weather->colorData[a_type][ColorTime::kNight];
			return BlendColorTimes(a_sky, color, color, 1.0f);
		};

		SkyColors result;
		for (uint32_t type = 0; type < ColorTypes::kTotal; ++type)
			result[type] = BlendColorTimes(a_sky, a_weather->colorData[type][transition->first], a_weather->colorData[type][transition->second], transition->firstWeight);
		if (nightSunlight)
			result[ColorTypes::kSunlight] = night(ColorTypes::kSunlight);
		auto& moonGlare = result[ColorTypes::kMoonGlare];
		moonGlare += (night(ColorTypes::kMoonGlare) - moonGlare) * moonNightWeight;
		return result;
	};

	const float pct = transition->pct;
	SkyColors lastColors = weatherColors(a_sky->lastWeather);
	SkyColors currentColors = weatherColors(a_sky->currentWeather);
	SkyColors blendedColors;
	for (uint32_t type = 0; type < ColorTypes::kTotal; ++type)
		blendedColors[type] = lastColors[type] * (1.0f - pct) + currentColors[type] * pct;

	GradeSkyColors(blendedColors);
	{
		SettingManager::ScopedWeatherBlend lastBlend(0.0f);
		GradeSkyColors(lastColors);
	}
	{
		SettingManager::ScopedWeatherBlend currentBlend(1.0f);
		GradeSkyColors(currentColors);
	}

	for (uint32_t type = 0; type < ColorTypes::kTotal; ++type)
		a_graded[type] = CorrectTransition(a_graded[type], lastColors[type] * (1.0f - pct) + currentColors[type] * pct, blendedColors[type]);
}

void Effects11::OverrideWeather(RE::Sky* a_sky)
{
	if (!a_sky) {
		return;
	}

	auto& settingManager = SettingManager::GetSingleton();

	auto& colors = a_sky->skyColor;
	const float3 ungradedDirLightColor = NiToF3(colors[(uint)RE::TESWeather::ColorTypes::kSunlight]);

	float3 sunTint = GradeSkyColors(colors);
	BlendGradedWeathers(a_sky, colors);

	// The transition correction rescales kSun, so derive the tint from the corrected colour
	const float sunIntensity = settingManager.GetInterpolatedTimeOfDayValue("SunIntensity", "SKY");
	if (enableEffect && sunIntensity > minColorMean)
		sunTint = SunScatteringTint(NiToF3(colors[(uint)RE::TESWeather::ColorTypes::kSun]) / sunIntensity);

	// The game lights its VL with this colour too, but ENB presets tune [GAMEVOLUMETRICRAYS] against the ungraded sunlight
	{
		const float3 gradedDirLightColor = NiToF3(colors[(uint)RE::TESWeather::ColorTypes::kSunlight]);
		static constexpr float minGradedChannel = 1e-6f;
		auto ungradeScale = [](float a_ungraded, float a_graded) { return a_graded > minGradedChannel ? a_ungraded / a_graded : 1.0f; };
		directLightingUngradeScale = { ungradeScale(ungradedDirLightColor.x, gradedDirLightColor.x), ungradeScale(ungradedDirLightColor.y, gradedDirLightColor.y),
			ungradeScale(ungradedDirLightColor.z, gradedDirLightColor.z) };
	}
	scatteringSunColor = sunTint;

	if (!IsHandedOff(E11Handoff::Feature::HeightFog)) {
		{
			a_sky->fogPower *= settingManager.GetInterpolatedTimeOfDayValue("FogCurveMultiplier", "ENVIRONMENT");
		}

		{
			auto fogAmountMultiplier = settingManager.GetInterpolatedTimeOfDayValue("FogAmountMultiplier", "ENVIRONMENT");
			fogAmountMultiplier = std::max(fogAmountMultiplier, 1e-4f);

			a_sky->fogNear /= fogAmountMultiplier;
			a_sky->fogFar /= fogAmountMultiplier;
		}
	}

	if (enableEffect) {
		// CloudsIntensity and CloudsColorFilter are applied by the sky shader, after CloudsCurve
		if (auto clouds = a_sky->clouds) {
			auto cloudsOpacity = settingManager.GetInterpolatedTimeOfDayValue("CloudsOpacity", "SKY");

			for (uint16_t i = 0; i < clouds->numLayers; i++)
				clouds->alphas[i] *= cloudsOpacity;
		}
	}

	{
		auto& volumetricLighting = GetGameVolumetricLighting();
		volumetricLighting.intensity *= settingManager.GetInterpolatedTimeOfDayValue("Intensity", "GAMEVOLUMETRICRAYS");
		volumetricLighting.samplingRepartition.rangeFactor *= settingManager.GetInterpolatedTimeOfDayValue("RangeFactor", "GAMEVOLUMETRICRAYS");
	}
}

void Effects11::CheckCommonData()
{
	if (!IsActive())
		return;

	static Util::FrameChecker checker;
	if (checker.IsNewFrame()) {
		ENBHelper::Update();

		auto& settingManager = SettingManager::GetSingleton();
		auto& effectManager = EffectManager::GetSingleton();

		enableEffect = !globals::state->IsFullScreenMenuOpen() && globals::shaderCache->IsEnabled() && effectManager.IsPresetLoaded();

		effectManager.UpdateCommonData();

		const auto& commonData = effectManager.GetCommonData();
		settingManager.SetTimeOfDayData(commonData.timeOfDay1, commonData.timeOfDay2);
		settingManager.SetWeatherBlendFactors(effectManager.currentWeatherID, effectManager.previousWeatherID, commonData.weather[2]);

		UpdateOverridePolicy();
	}
}

void Effects11::SetHandedOff(E11Handoff::Feature feature, bool value)
{
	const auto bit = E11Handoff::SlotBit(feature);
	SetHandoffMask(value ? handedOff | bit : handedOff & ~bit);
}

void Effects11::SetHandoffMask(uint64_t mask)
{
	handedOff = mask & FeatureOverride::HandoffSlots;
	UpdateOverridePolicy();
}

void Effects11::UpdateOverridePolicy()
{
	using namespace FeatureOverride;
	ExternalOverlaySnapshot overlay{};
	overlay.loaded = loaded;
	overlay.float16Output = IsFloat16OutputEnabled();
	overlay.postProcessingHandoff = (handedOff & PostStages) != 0;

	auto& settings = SettingManager::GetSingleton();
	const bool enabled = loaded && enableEffect;
	const bool sun = enabled && settings.GetValue<bool>("EnableProceduralSun", "EFFECT");
	const bool active = loaded && IsActive();
	auto mask = ResolveMask(IsPresetEnabled(), active, enabled, sun, handedOff);
	// An edit after the tonemap cannot change the format already written this frame.
	mask |= IsOwned(Slot::HDRDisplay) ? Bit(Slot::HDRDisplay) : 0;
	if (active) {
		overlay.fire.intensity = settings.GetInterpolatedTimeOfDayValue("Intensity", "FIRE");
		overlay.fire.curve = settings.GetInterpolatedTimeOfDayValue("Curve", "FIRE");
	}
	if (enabled) {
		if ((mask & Bit(Slot::CloudShadows)) && settings.GetValue<bool>("EnableCloudShadows", "EFFECT"))
			overlay.cloudOpacity = settings.GetInterpolatedTimeOfDayValue("Amount", "CLOUDSHADOWS");
		if (mask & Bit(Slot::IBL)) {
			overlay.ibl.enabled = settings.GetValue<bool>("EnableImageBasedLighting", "EFFECT");
			overlay.ibl.skyScale = settings.GetInterpolatedTimeOfDayValue("MultiplicativeAmount", "IMAGEBASEDLIGHTING");
		}
		if (mask & Bit(Slot::SSR)) {
			const bool interior = Util::IsInterior();
			overlay.ssr.active = true;
			overlay.ssr.enabled = settings.GetValue<bool>("EnableReflection", "EFFECT") &&
			                      (!interior || settings.GetValue<bool>("EnableInterior", "REFLECTION"));
			overlay.ssr.specularMult = settings.GetValue<float>(interior ? "AmountInterior" : "Amount", "REFLECTION");
		}
		overlay.rain.enabled = settings.GetValue<bool>(EffectManager::GetSingleton().ids.enableRain);
		overlay.rain.motionStretch = settings.GetInterpolatedTimeOfDayValue("MotionStretch", "RAIN");
		overlay.rain.motionTransparency = settings.GetInterpolatedTimeOfDayValue("MotionTransparency", "RAIN");
		overlay.pointLighting.curve = settings.GetInterpolatedTimeOfDayValue("PointLightingCurve", "ENVIRONMENT");
		overlay.pointLighting.desaturation = settings.GetInterpolatedTimeOfDayValue("PointLightingDesaturation", "ENVIRONMENT");
		overlay.pointLighting.intensity = settings.GetInterpolatedTimeOfDayValue("PointLightingIntensity", "ENVIRONMENT");
	}
	Publish(mask, overlay);
}

void Util::ApplyPointLightOverride(float3& a_color)
{
	if (!FeatureOverride::IsOwned(FeatureOverride::Slot::LightLimitFix))
		return;
	const auto pointLighting = FeatureOverride::GetSnapshot().pointLighting;
	a_color = Curve(a_color, pointLighting.curve);
	a_color = Desaturation(a_color, pointLighting.desaturation);
	a_color = Intensity(a_color, pointLighting.intensity);
}

void Effects11::OverrideAmbientLighting(DirectionalAmbientColors& DirectionalAmbientColors)
{
	auto& settingManager = SettingManager::GetSingleton();
	const float desaturation = settingManager.GetInterpolatedTimeOfDayValue("AmbientLightingDesaturation", "ENVIRONMENT");
	const float intensity = settingManager.GetInterpolatedTimeOfDayValue("AmbientLightingIntensity", "ENVIRONMENT");

	auto& colors = DirectionalAmbientColors.directionalAmbientColors;
	// ENB desaturates only side 3 (Y-), not the whole cube
	auto& desaturatedSide = colors[1][1];
	desaturatedSide = F3ToNi(Desaturation(NiToF3(desaturatedSide), desaturation));

	for (auto& axis : colors) {
		for (auto& ambientLightingColor : axis)
			ambientLightingColor = F3ToNi(Intensity(NiToF3(ambientLightingColor), intensity));
	}
}

void Effects11::BlendGradedAmbient(RE::Sky* a_sky, DirectionalAmbientColors& a_graded)
{
	const auto transition = GetGradedTransition(a_sky);
	if (!transition)
		return;

	auto weatherAmbient = [&](const RE::TESWeather* a_weather) {
		auto axes = [](const RE::BGSDirectionalAmbientLightingColors::Directional& a_directional) { return std::array{ a_directional.x, a_directional.y, a_directional.z }; };
		const auto firstAxes = axes(a_weather->directionalAmbientLightingColors[transition->first].directional);
		const auto secondAxes = axes(a_weather->directionalAmbientLightingColors[transition->second].directional);

		DirectionalAmbientColors result;
		for (size_t axis = 0; axis < firstAxes.size(); ++axis) {
			result.directionalAmbientColors[axis][0] = BlendColorTimes(a_sky, firstAxes[axis].max, secondAxes[axis].max, transition->firstWeight);
			result.directionalAmbientColors[axis][1] = BlendColorTimes(a_sky, firstAxes[axis].min, secondAxes[axis].min, transition->firstWeight);
		}
		return result;
	};

	const float pct = transition->pct;
	DirectionalAmbientColors lastAmbient = weatherAmbient(a_sky->lastWeather);
	DirectionalAmbientColors currentAmbient = weatherAmbient(a_sky->currentWeather);
	DirectionalAmbientColors blendedAmbient;
	for (size_t axis = 0; axis < 3; ++axis) {
		for (size_t side = 0; side < 2; ++side)
			blendedAmbient.directionalAmbientColors[axis][side] = lastAmbient.directionalAmbientColors[axis][side] * (1.0f - pct) + currentAmbient.directionalAmbientColors[axis][side] * pct;
	}

	OverrideAmbientLighting(blendedAmbient);
	{
		SettingManager::ScopedWeatherBlend lastBlend(0.0f);
		OverrideAmbientLighting(lastAmbient);
	}
	{
		SettingManager::ScopedWeatherBlend currentBlend(1.0f);
		OverrideAmbientLighting(currentAmbient);
	}

	for (size_t axis = 0; axis < 3; ++axis) {
		for (size_t side = 0; side < 2; ++side) {
			auto& graded = a_graded.directionalAmbientColors[axis][side];
			graded = CorrectTransition(graded, lastAmbient.directionalAmbientColors[axis][side] * (1.0f - pct) + currentAmbient.directionalAmbientColors[axis][side] * pct,
				blendedAmbient.directionalAmbientColors[axis][side]);
		}
	}
}

void Effects11::OnSkyUpdateColors(RE::Sky* a_sky)
{
	CheckCommonData();
	if (enableEffect)
		OverrideWeather(a_sky);
}

bool Effects11::WantsTonemapOwnership()
{
	CheckCommonData();

	// The initialized check must be part of ownership, not just of rendering: if it were only
	// checked at render time, the arbiter would still report Effects11 as the owner while the
	// vanilla pass ran, having already stripped Post Processing's tonemap flag and skipped its
	// pipeline for that frame.
	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.IsInitialized() || !effectManager.IsPresetLoaded())
		return false;

	// Post Processing tonemapping and Effects 11 tonemapping cannot share the frame; when PP
	// wants ownership, this preset yields (avoids a black screen).
	auto& postProcessing = globals::features::postProcessing;
	if (postProcessing.loaded && postProcessing.WantsTonemapOwnership())
		return false;

	return enableEffect && !SettingManager::GetSingleton().GetValue<bool>("UseOriginalPostProcessing", "EFFECT");
}

bool Effects11::RenderTonemap(RE::RENDER_TARGET a_input, RE::RENDER_TARGET a_output)
{
	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.IsInitialized())
		return false;

	const bool float16Output = effectManager.IsFloat16OutputEnabled();
	auto& renderTargets = globals::game::renderer->GetRuntimeData().renderTargets;
	// Only report replacement after the effect chain actually wrote the output.
	if (effectManager.ExecuteEffects(renderTargets[a_input], renderTargets[a_output])) {
		FeatureOverride::SetAutoHDR(!float16Output);
		return true;
	}
	return false;
}

bool Effects11::IsFloat16OutputEnabled() const
{
	return loaded && EffectManager::GetSingleton().IsFloat16OutputEnabled();
}

void Effects11::SetFloat16OutputEnabled(bool a_enabled)
{
	auto& settingManager = SettingManager::GetSingleton();
	const uint32_t id = settingManager.GetSettingID("EnableFloat16Output", "GLOBAL");
	if (id != 0xFFFFFFFF) {
		settingManager.SetValue<bool>(id, a_enabled);
		UpdateOverridePolicy();
	}
}

void Effects11::ModifySky(RE::BSRenderPass* Pass)
{
	// State::UpdateSkyShaderPermutation ran first and already flagged both the sun disc and its
	// glare; only narrow that to the disc when a preset is actually driving the procedural sun
	if (!enableEffect)
		return;

	if (!Pass || !Pass->shaderProperty) {
		return;
	}

	auto skyProperty = static_cast<const RE::BSSkyShaderProperty*>(Pass->shaderProperty);

	auto state = globals::state;

	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSun);

	if (skyProperty->uiSkyObjectType == RE::BSSkyShaderProperty::SkyObject::SO_SUN) {
		state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsSun);
	}
}

void Effects11::DrawVolumetricRays()
{
	if (!enableEffect)
		return;

	if (Util::IsInterior())
		return;

	auto sky = globals::game::sky;
	if (!sky || sky->flags.any(RE::Sky::Flags::kHideSky))
		return;

	if (globals::state->IsFullScreenMenuOpen())
		return;

	// The apply pass lights the rays with SunColor, which is premultiplied by the sun's visibility,
	// so with the sun faded out (overcast, rain, fog, night) the passes would only add black
	auto& settingManager = SettingManager::GetSingleton();
	if (!settingManager.GetValue<bool>("EnableVolumetricRays", "EFFECT") || Util::GetSunVisibility(sky->sun) <= 0.0f)
		return;

	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.IsInitialized() || !effectManager.copyVertexShader)
		return;

	if (!raymarchVolumetricRaysPS) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (globals::features::cloudShadows.loaded)
			defines.push_back({ "CLOUD_SHADOWS", nullptr });
		if (globals::features::terrainShadows.loaded)
			defines.push_back({ "TERRAIN_SHADOWS", nullptr });

		raymarchVolumetricRaysPS = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\RaymarchVolumetricRaysPS.hlsl", defines, "ps_5_0"));
		if (!raymarchVolumetricRaysPS)
			return;
	}

	if (!applyVolumetricRaysPS) {
		applyVolumetricRaysPS = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\ApplyVolumetricRaysPS.hlsl", {}, "ps_5_0"));
		if (!applyVolumetricRaysPS)
			return;
	}

	if (!blurHCS) {
		blurHCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\BlurVolumetricRaysCS.hlsl", { { "HORIZONTAL", nullptr } }, "cs_5_0"));
		if (!blurHCS)
			return;
	}

	if (!blurVCS) {
		blurVCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\BlurVolumetricRaysCS.hlsl", {}, "cs_5_0"));
		if (!blurVCS)
			return;
	}

	if (!EnsureAdditiveBlendState())
		return;

	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC mainTexDesc{};
	main.texture->GetDesc(&mainTexDesc);
	float2 resolution = { static_cast<float>(mainTexDesc.Width), static_cast<float>(mainTexDesc.Height) };
	resolution = Util::ConvertToDynamic(resolution);
	uint32_t dynWidth = static_cast<uint32_t>(resolution.x);
	uint32_t dynHeight = static_cast<uint32_t>(resolution.y);

	// Raymarch + blurs run at half resolution; the apply pass upsamples bilaterally.
	const uint32_t halfTexWidth = (mainTexDesc.Width + 1) / 2;
	const uint32_t halfTexHeight = (mainTexDesc.Height + 1) / 2;
	const uint32_t halfDynWidth = (dynWidth + 1) / 2;
	const uint32_t halfDynHeight = (dynHeight + 1) / 2;

	if (!vlTexA || vlTexA->desc.Width != halfTexWidth || vlTexA->desc.Height != halfTexHeight) {
		vlTexA = CreateScreenTexture(halfTexWidth, halfTexHeight, DXGI_FORMAT_R16_FLOAT, true, true, "Effects11::VLTexA");
		vlTexB = CreateScreenTexture(halfTexWidth, halfTexHeight, DXGI_FORMAT_R16_FLOAT, false, true, "Effects11::VLTexB");
		vlDepthHalf = CreateScreenTexture(halfTexWidth, halfTexHeight, DXGI_FORMAT_R32_FLOAT, true, false, "Effects11::VLDepthHalf");
	}

	if (!vlBlurCB)
		vlBlurCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc(16), "Effects11::VLBlurCB");

	Util::D3D11State::D3D11ScopedPostFxBackup stateBackup;
	stateBackup.Save(context);

	ID3D11SamplerState* sampler = Deferred::GetSingleton()->linearSampler;
	D3D11_VIEWPORT viewport{ 0, 0, resolution.x, resolution.y, 0, 1 };
	D3D11_VIEWPORT halfViewport{ 0, 0, static_cast<float>(halfDynWidth), static_cast<float>(halfDynHeight), 0, 1 };

	auto* profiler = globals::profiler;

	BindFullscreenQuad(context, effectManager);

	// Pass 1: Raymarch shadow + depth → half-res textures (MRT)
	{
		profiler->BeginPass("Effects11::VolumetricRays Pass 0");

		ID3D11RenderTargetView* rtvs[2] = { vlTexA->rtv.get(), vlDepthHalf->rtv.get() };
		context->OMSetRenderTargets(2, rtvs, nullptr);
		context->RSSetViewports(1, &halfViewport);

		context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
		context->PSSetShader(raymarchVolumetricRaysPS, nullptr, 0);
		context->PSSetSamplers(0, 1, &sampler);

		context->Draw(4, 0);

		ID3D11RenderTargetView* nullRTVs[2] = { nullptr, nullptr };
		context->OMSetRenderTargets(2, nullRTVs, nullptr);

		profiler->EndPass();
	}

	// Blur setup
	struct VLData
	{
		int32_t screenX, screenY, screenXMin1, screenYMin1;
	};
	VLData vlData = { static_cast<int32_t>(halfDynWidth), static_cast<int32_t>(halfDynHeight), static_cast<int32_t>(halfDynWidth) - 1, static_cast<int32_t>(halfDynHeight) - 1 };
	vlBlurCB->Update(vlData);

	static constexpr uint32_t tgDim = 256;
	static constexpr uint32_t blurWindow = 12;
	static constexpr uint32_t effectiveGroupSize = tgDim - blurWindow * 2;

	// Pass 2: Blur horizontal (texA → texB)
	{
		profiler->BeginPass("Effects11::VolumetricRays Pass 1");
		context->CSSetShader(blurHCS, nullptr, 0);

		ID3D11ShaderResourceView* csSRVs[2] = { vlTexA->srv.get(), vlDepthHalf->srv.get() };
		context->CSSetShaderResources(0, 2, csSRVs);

		ID3D11UnorderedAccessView* csUAVs[1] = { vlTexB->uav.get() };
		context->CSSetUnorderedAccessViews(0, 1, csUAVs, nullptr);

		ID3D11Buffer* csCBs[2] = { nullptr, vlBlurCB->CB() };
		context->CSSetConstantBuffers(0, 2, csCBs);

		uint32_t groupsX = (halfDynWidth + effectiveGroupSize - 1) / effectiveGroupSize;
		context->Dispatch(groupsX, halfDynHeight, 1);

		ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
		context->CSSetShaderResources(0, 2, nullSRVs);
		ID3D11UnorderedAccessView* nullUAVs[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
		profiler->EndPass();
	}

	// Pass 3: Blur vertical (texB → texA)
	{
		profiler->BeginPass("Effects11::VolumetricRays Pass 2");
		context->CSSetShader(blurVCS, nullptr, 0);

		ID3D11ShaderResourceView* csSRVs[2] = { vlTexB->srv.get(), vlDepthHalf->srv.get() };
		context->CSSetShaderResources(0, 2, csSRVs);

		ID3D11UnorderedAccessView* csUAVs[1] = { vlTexA->uav.get() };
		context->CSSetUnorderedAccessViews(0, 1, csUAVs, nullptr);

		uint32_t groupsY = (halfDynHeight + effectiveGroupSize - 1) / effectiveGroupSize;
		context->Dispatch(halfDynWidth, groupsY, 1);

		ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
		context->CSSetShaderResources(0, 2, nullSRVs);
		ID3D11UnorderedAccessView* nullUAVs[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
		context->CSSetShader(nullptr, nullptr, 0);
		profiler->EndPass();
	}

	// Pass 4: Apply blurred shadow with color → main RT (additive)
	{
		profiler->BeginPass("Effects11::VolumetricRays Pass 3");
		ID3D11RenderTargetView* rtv = main.RTV;
		context->OMSetRenderTargets(1, &rtv, nullptr);
		context->RSSetViewports(1, &viewport);

		context->OMSetBlendState(additiveBlendState.get(), nullptr, 0xFFFFFFFF);
		context->PSSetShader(applyVolumetricRaysPS, nullptr, 0);

		ID3D11ShaderResourceView* srvs[2] = { vlTexA->srv.get(), vlDepthHalf->srv.get() };
		context->PSSetShaderResources(0, 2, srvs);
		context->PSSetSamplers(0, 1, &sampler);

		// Half-res dimensions for the bilateral upsample.
		ID3D11Buffer* psCB = vlBlurCB->CB();
		context->PSSetConstantBuffers(1, 1, &psCB);

		context->Draw(4, 0);
		profiler->EndPass();
	}

	stateBackup.Restore(context);
	stateBackup.Release();
}

bool Effects11::EnsureAdditiveBlendState()
{
	if (additiveBlendState)
		return true;

	D3D11_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
	if (FAILED(globals::d3d::device->CreateBlendState(&blendDesc, additiveBlendState.put())))
		return false;
	Util::SetResourceName(additiveBlendState.get(), "Effects11::AdditiveBlendState");
	return true;
}

bool Effects11::EnsureSunRaysResources(uint32_t a_width, uint32_t a_height)
{
	auto compile = [](ID3D11PixelShader*& a_shader, const char* a_mode, bool a_cloudShadows) {
		if (a_shader)
			return true;
		std::vector<std::pair<const char*, const char*>> defines = { { a_mode, nullptr } };
		if (a_cloudShadows)
			defines.push_back({ "CLOUD_SHADOWS", nullptr });
		a_shader = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\SunRaysPS.hlsl", defines, "ps_5_0"));
		return a_shader != nullptr;
	};
	if (!compile(sunRaysMaskPS, "MASK", globals::features::cloudShadows.loaded) ||
		!compile(sunRaysBlurPS, "BLUR", false) ||
		!compile(sunRaysCompositePS, "COMPOSITE", false))
		return false;

	if (!EnsureAdditiveBlendState())
		return false;

	if (!sunRaysTexA || sunRaysTexA->desc.Width != a_width || sunRaysTexA->desc.Height != a_height) {
		sunRaysTexA = CreateScreenTexture(a_width, a_height, DXGI_FORMAT_R16_FLOAT, true, false, "Effects11::SunRaysTexA");
		sunRaysTexB = CreateScreenTexture(a_width, a_height, DXGI_FORMAT_R16_FLOAT, true, false, "Effects11::SunRaysTexB");
	}

	if (!sunRaysCB)
		sunRaysCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SunRaysData>(), "Effects11::SunRaysCB");

	return true;
}

void Effects11::DrawSunRays()
{
	if (!enableEffect || Util::IsInterior())
		return;

	auto sky = globals::game::sky;
	if (!sky || sky->flags.any(RE::Sky::Flags::kHideSky))
		return;

	if (globals::state->IsFullScreenMenuOpen())
		return;

	auto& settingManager = SettingManager::GetSingleton();
	const bool sunRays = settingManager.GetValue<bool>("EnableSunRays", "EFFECT");
	const bool moonRays = settingManager.GetValue<bool>("EnableMoonRays", "EFFECT");
	if (!sunRays && !moonRays)
		return;

	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.IsInitialized() || !effectManager.copyVertexShader)
		return;

	const PerFrame perFrame = GetCommonBufferData();
	SunRaysLight light;
	if (!SelectSunRaysLight(sky, perFrame, sunRays, moonRays, light))
		return;

	const float lightPeak = std::max({ light.color.x, light.color.y, light.color.z });
	if (lightPeak <= 1e-4f || light.billboardTan <= 0.0f)
		return;

	const auto viewProj = globals::game::frameBufferCached.GetCameraViewProj().Transpose();
	const auto clip = DirectX::SimpleMath::Vector4::Transform(DirectX::SimpleMath::Vector4(light.direction.x, light.direction.y, light.direction.z, 0.0f), viewProj);
	if (clip.w <= 1e-6f)
		return;

	// Past this the blur no longer reaches the screen from the light's projected position
	static constexpr float maxLightNdcOffset = 2.5f;
	const float2 lightNdc = { clip.x / clip.w, clip.y / clip.w };
	if (std::max(std::abs(lightNdc.x), std::abs(lightNdc.y)) >= maxLightNdcOffset)
		return;

	auto context = globals::d3d::context;
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC mainTexDesc{};
	main.texture->GetDesc(&mainTexDesc);
	const float2 resolution = Util::ConvertToDynamic(float2{ static_cast<float>(mainTexDesc.Width), static_cast<float>(mainTexDesc.Height) });
	const uint32_t halfTexWidth = (mainTexDesc.Width + 1) / 2;
	const uint32_t halfTexHeight = (mainTexDesc.Height + 1) / 2;
	const uint32_t halfDynWidth = (static_cast<uint32_t>(resolution.x) + 1) / 2;
	const uint32_t halfDynHeight = (static_cast<uint32_t>(resolution.y) + 1) / 2;

	if (!EnsureSunRaysResources(halfTexWidth, halfTexHeight))
		return;

	// Step counts are indexed by [RAYS] Quality + 2, blur factors by Type, or MoonType for moon rays
	static constexpr uint32_t blurSteps[3][5] = { { 7, 6, 5, 4, 4 }, { 7, 6, 6, 5, 4 }, { 7, 7, 6, 5, 4 } };
	static constexpr uint32_t compositeSteps[5] = { 8, 8, 7, 6, 4 };
	static constexpr float shortBlur[5] = { 0.15f, 0.3f, 0.6f, 0.3f, 0.9f };
	static constexpr float longBlur[5] = { 0.4f, 0.7f, 0.6f, 1.0f, 0.9f };
	const int qualityIndex = std::clamp(static_cast<int>(std::lround(settingManager.GetValue<float>("Quality", "RAYS"))) + 2, 0, 4);
	const int type = std::clamp(static_cast<int>(std::lround(settingManager.GetValue<float>(light.isSun ? "Type" : "MoonType", "RAYS"))), 0, 4);

	SunRaysData data{};
	data.lightUV = { lightNdc.x * 0.5f + 0.5f, 0.5f - lightNdc.y * 0.5f };
	data.uvScale = { static_cast<float>(halfDynWidth) / halfTexWidth, static_cast<float>(halfDynHeight) / halfTexHeight };
	data.uvMax = { (halfDynWidth - 0.5f) / halfTexWidth, (halfDynHeight - 0.5f) / halfTexHeight };
	data.lightDirection = { light.direction.x, light.direction.y, light.direction.z };
	data.lightBillboardTan = light.billboardTan;
	data.raysColor = GetSunRaysColor(light, lightPeak, perFrame.VolumetricRaysSkyColor);
	data.maskBrightness = lightPeak;
	data.maskExponent = light.maskExponent;
	data.invScreenWidth = 1.0f / std::max(resolution.x, 1.0f);

	Util::D3D11State::D3D11ScopedPostFxBackup stateBackup;
	stateBackup.Save(context);

	ID3D11SamplerState* sampler = Deferred::GetSingleton()->linearSampler;
	const D3D11_VIEWPORT viewport{ 0, 0, resolution.x, resolution.y, 0, 1 };
	const D3D11_VIEWPORT halfViewport{ 0, 0, static_cast<float>(halfDynWidth), static_cast<float>(halfDynHeight), 0, 1 };

	BindFullscreenQuad(context, effectManager);
	context->PSSetSamplers(0, 1, &sampler);

	auto* profiler = globals::profiler;
	auto drawPass = [&](ID3D11PixelShader* a_shader, ID3D11RenderTargetView* a_rtv, ID3D11ShaderResourceView* a_srv, const D3D11_VIEWPORT& a_viewport, ID3D11BlendState* a_blendState, const char* a_name) {
		profiler->BeginPass(a_name);
		sunRaysCB->Update(data);
		ID3D11Buffer* cb = sunRaysCB->CB();
		context->PSSetConstantBuffers(1, 1, &cb);
		// Unbind the previous pass's input before it becomes this pass's target
		ID3D11ShaderResourceView* nullSRV = nullptr;
		context->PSSetShaderResources(0, 1, &nullSRV);
		context->OMSetRenderTargets(1, &a_rtv, nullptr);
		context->RSSetViewports(1, &a_viewport);
		context->OMSetBlendState(a_blendState, nullptr, 0xFFFFFFFF);
		context->PSSetShader(a_shader, nullptr, 0);
		context->PSSetShaderResources(0, 1, &a_srv);
		context->Draw(4, 0);
		profiler->EndPass();
	};

	drawPass(sunRaysMaskPS, sunRaysTexA->rtv.get(), nullptr, halfViewport, nullptr, "Effects11::SunRays Mask");

	data.blurFactor = shortBlur[type];
	data.stepCount = blurSteps[0][qualityIndex];
	drawPass(sunRaysBlurPS, sunRaysTexB->rtv.get(), sunRaysTexA->srv.get(), halfViewport, nullptr, "Effects11::SunRays Blur 1");

	data.blurFactor = longBlur[type];
	data.stepCount = blurSteps[1][qualityIndex];
	data.weightedSteps = 1;
	data.useNoise = 1;
	drawPass(sunRaysBlurPS, sunRaysTexA->rtv.get(), sunRaysTexB->srv.get(), halfViewport, nullptr, "Effects11::SunRays Blur 2");

	data.blurFactor = shortBlur[type];
	data.stepCount = blurSteps[2][qualityIndex];
	data.weightedSteps = 0;
	drawPass(sunRaysBlurPS, sunRaysTexB->rtv.get(), sunRaysTexA->srv.get(), halfViewport, nullptr, "Effects11::SunRays Blur 3");

	data.stepCount = compositeSteps[qualityIndex];
	data.useNoise = qualityIndex == 4;
	drawPass(sunRaysCompositePS, main.RTV, sunRaysTexB->srv.get(), viewport, additiveBlendState.get(), "Effects11::SunRays Composite");

	stateBackup.Restore(context);
	stateBackup.Release();
}
