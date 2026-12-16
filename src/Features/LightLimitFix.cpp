#include "LightLimitFix.h"
#include "CSEditor/EditorWindow.h"
#include "CSEditor/NativeEmitterEditor.h"
#include "LightLimitFix/AreaLightCommon.h"
#include "LightLimitFix/Common.h"
#include "LightLimitFix/EffectLightPass.h"
#include "LightLimitFix/InteriorEffects.h"
#include "LightLimitFix/LTCLut.h"
#include "LightLimitFix/LightAttach.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "SparseVolumetrics.h"
#include "Utils/ColorSpace.h"
#include "Utils/Lighting.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Shadercache.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/Logging.h"

#include <atomic>
#include <bit>
#include <cmath>
#include <fstream>
#include <numbers>

#define I18N_KEY_PREFIX "feature.light_limit_fix."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LightLimitFix::Settings,
	EnableParticleLights,
	EnableParticleLightsCulling,
	EnableLightsVisualisation,
	LightsVisualisationMode,
	EnableLocalShadows,
	EnableLocalShadowPCSS,
	LocalShadowPCSSQuality,
	LocalShadowSlots,
	LocalShadowResolution,
	LocalShadowSamples,
	LocalShadowFilterScale,
	SkipRedundantLightAttach,
	EnableLTCPointLights,
	LTCPointLightRadiusScale,
	LTCPointLightStrength,
	EnableLTCAreaLights,
	LTCAreaLightIntensity,
	LTCAreaLightMaxDistance,
	EnableNativeEmitters,
	PreservePlacedLighting,
	FocusCandlelight,
	IgnoreCSLightWindows,
	PlacedLightShadows,
	NativeEmitterBudget,
	NativeWindowIntensity,
	NativeFireIntensity,
	EnableNativeFixtureShadows,
	NativeDaylightBlend,
	NativeRoomFill,
	NativeCandleIntensity,
	HideInteriorGlows,
	HideEmbersGlow,
	HideInteriorLowMist,
	HideInteriorBeams)

static constexpr uint CLUSTER_MAX_LIGHTS = 128;

/** @brief Returns the index of the largest option not above a_value, or 0 when every option is above it. Options must be ascending. */
template <size_t N>
static int FindOptionIndex(const std::array<uint32_t, N>& a_options, uint32_t a_value)
{
	int index = 0;
	for (int i = 1; i < static_cast<int>(N); i++) {
		if (a_value >= a_options[i])
			index = i;
	}
	return index;
}

void LightLimitFix::DrawLocalShadowSettings()
{
	ImGui::SeparatorText(T(TKEY("local_shadows"), "Local Light Shadows"));

	ImGui::Checkbox(T(TKEY("enable_local_shadows"), "(Experimental) Enable Local Light Shadows"), &settings.EnableLocalShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_local_shadows_tooltip"), "Keep more than four local shadows visible by reusing shadow maps between updates. Lights near characters get priority. Extra maps and filtering cost GPU time and memory."));
	}

	if (settings.EnableLocalShadows && !localShadowHooksInstalled)
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("local_shadows_restart_to_enable"), "Requires restart to enable Local Light Shadows."));

	if (settings.EnableLocalShadows) {
		const uint64_t slotsMegabytes = (settings.LocalShadowSlots * GetLocalShadowSlotBytes(localShadowCacheResolution, localShadowCacheFormat)) >> 20;
		const std::string slotsFormat = localShadowCacheResolution ? std::vformat(T(TKEY("local_shadow_slots_format"), "%d ({} MB)"), std::make_format_args(slotsMegabytes)) : "%d";
		ImGui::SliderInt(T(TKEY("local_shadow_slots"), "Shadow Cache Slots"), (int*)&settings.LocalShadowSlots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS, slotsFormat.c_str(), ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_slots_tooltip"), "Maximum number of lights that can hold a cached shadow map at the same time. Each slot costs video memory at the cache resolution."));
		}

		const char* resolutionOptions[] = { T(TKEY("local_shadow_resolution_match_game"), "Match Game"), "512", "1024", "2048" };
		int resolutionIndex = settings.LocalShadowResolution == 0 ? 0 : 1 + FindOptionIndex(LOCAL_SHADOW_RESOLUTION_OPTIONS, settings.LocalShadowResolution);
		if (ImGui::Combo(T(TKEY("local_shadow_resolution"), "Shadow Cache Resolution"), &resolutionIndex, resolutionOptions, static_cast<int>(std::size(resolutionOptions))))
			settings.LocalShadowResolution = resolutionIndex == 0 ? 0u : LOCAL_SHADOW_RESOLUTION_OPTIONS[resolutionIndex - 1];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_resolution_tooltip"), "Resolution of each cached shadow map. Match Game uses the shadow map resolution from the game INI, the same detail as the game's own shadow-casting lights. Lower values save video memory but soften shadows."));
		}

		ImGui::Checkbox(T(TKEY("enable_local_pcss"), "Contact-Hardening Local Shadows"), &settings.EnableLocalShadowPCSS);
		if (settings.EnableLocalShadowPCSS) {
			const char* quality[] = { T(TKEY("pcss_off"), "Off (Fixed PCF)"), T(TKEY("pcss_fast"), "Fast (8 + 8 taps)"), T(TKEY("pcss_quality"), "Quality (12 + 16 taps)") };
			ImGui::Combo(T(TKEY("local_pcss_quality"), "Local PCSS Quality"), &settings.LocalShadowPCSSQuality, quality, IM_ARRAYSIZE(quality));
		}

		auto fixedFilter = Util::DisableGuard(settings.EnableLocalShadowPCSS && settings.LocalShadowPCSSQuality > 0);
		static const char* sampleOptions[] = { "1", "4", "8" };
		int sampleIndex = FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples);
		if (ImGui::Combo(T(TKEY("local_shadow_samples"), "Shadow Filter Samples"), &sampleIndex, sampleOptions, static_cast<int>(std::size(sampleOptions))))
			settings.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[sampleIndex];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_samples_tooltip"), "Filter taps per shadow lookup. More taps give softer edges at a higher cost per shadowed light."));
		}

		ImGui::SliderFloat(T(TKEY("local_shadow_filter_scale"), "Shadow Filter Scale"), &settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_filter_scale_tooltip"), "Scales the softening radius set by fPoissonRadiusScale in the game INI. 1.0 matches the game's own shadow-casting lights."));
		}
	}

	ImGui::Spacing();
}

void LightLimitFix::DrawLightAttachSettings()
{
	Util::DisableGuard disableUnsupported(!LightAttach::IsSupported());
	ImGui::Checkbox(T(TKEY("skip_redundant_light_attach"), "Skip Redundant Light Updates"), &settings.SkipRedundantLightAttach);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s",
			T(TKEY("skip_redundant_light_attach_tooltip"),
				"The game re-checks every dynamic light's nearby geometry each frame, which costs milliseconds in scenes with hundreds of lights. "
				"With this on, a light that has not moved or changed is only re-checked every 60 frames."));
	}
}

void LightLimitFix::DrawLTCSettings()
{
	ImGui::SeparatorText(T(TKEY("ltc_area_lights"), "Hybrid LTC Area Lights"));

	ImGui::Checkbox(T(TKEY("enable_ltc_point_lights"), "Enable LTC Point/Particle Light Upgrade"), &settings.EnableLTCPointLights);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_ltc_point_lights_tooltip"),
							  "Assigns physical emitter radii to local and particle lights and evaluates their specular and diffuse highlights with Linearly Transformed Cosines (LTC), replacing harsh pinpoint highlights on wet stone, water, and PBR materials."));
	}

	if (settings.EnableLTCPointLights) {
		ImGui::SliderFloat(T(TKEY("ltc_point_light_radius_scale"), "Point Light Emitter Size Scale"), &settings.LTCPointLightRadiusScale, 0.25f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ltc_point_light_radius_scale_tooltip"), "Scales the physical sphere radius assigned to torches, candles, braziers, and spells."));
		}

		ImGui::SliderFloat(T(TKEY("ltc_point_light_strength"), "LTC Specular Blend"), &settings.LTCPointLightStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ltc_point_light_strength_tooltip"), "Blends between analytic point-light GGX specular (0.0) and full LTC finite-sphere specular (1.0)."));
		}
	}

	ImGui::Spacing();

	ImGui::Checkbox(T(TKEY("enable_ltc_area_lights"), "Enable Polygonal & Tube Area Lights"), &settings.EnableLTCAreaLights);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_ltc_area_lights_tooltip"),
							  "Evaluates analytic horizon-clipped LTC quad, disk, and tube area lights loaded from Data/SKSE/Plugins/CommunityShaders/AreaLights/*.json for hearths, braziers, windows, and Dwemer light bars."));
	}

	if (settings.EnableLTCAreaLights) {
		ImGui::SliderFloat(T(TKEY("ltc_area_light_intensity"), "Area Light Intensity"), &settings.LTCAreaLightIntensity, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ltc_area_light_intensity_tooltip"), "Global intensity multiplier applied to catalog-driven polygonal, disk, and tube area lights."));
		}

		ImGui::SliderFloat(T(TKEY("ltc_area_light_max_distance"), "Area Light Scan Distance"), &settings.LTCAreaLightMaxDistance, 512.0f, 6144.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ltc_area_light_max_distance_tooltip"), "Maximum world distance around the player to gather polygonal and tube area light fixtures."));
		}

		ImGui::Checkbox(T(TKEY("native_emitters"), "Fixture Lighting"), &settings.EnableNativeEmitters);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("native_emitters_tooltip"), "Light windows and fires from their meshes. Match selected placed lights to the sky and nearby candles. This replaces the standard area light catalog."));
		}
		if (settings.EnableNativeEmitters) {
			ImGui::Checkbox(T(TKEY("preserve_placed"), "Preserve Placed Lighting"), &settings.PreservePlacedLighting);
			Util::AddTooltip(T(TKEY("preserve_placed_tip"), "Use with lighting overhauls such as Lux. Leave room lighting and windows to the plugin. Only add light at verified fire and bowl pairs without a nearby source."));
			if (settings.PreservePlacedLighting) {
				ImGui::Checkbox(T(TKEY("ignore_cs_windows"), "Skip CS Light Window Fill"), &settings.IgnoreCSLightWindows);
				Util::AddTooltip(T(TKEY("ignore_cs_windows_tip"), "Leave window lighting to the interior overhaul. Skip Light Placer lights from CS Light interior window files in the world lighting pass. Other Light Placer files stay active."));
				ImGui::SliderInt(T(TKEY("placed_shadows"), "Placed Light Shadows"), &settings.PlacedLightShadows, 0, RoomLighting::MaxPlacedShadows, "%d", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T(TKEY("placed_shadows_tip"), "Use spare local shadow maps for existing lights matched to fires, candles and Dwemer lamps. Zero disables these extra shadows. Requires Local Shadows."));
				ImGui::Checkbox(T(TKEY("focus_candlelight"), "Candlelight Falloff"), &settings.FocusCandlelight);
				Util::AddTooltip(T(TKEY("focus_candlelight_tip"), "Concentrate light near candles and chandeliers. Keeps their original range and shadow placement. Skips lights already using inverse square falloff."));
			} else {
				ImGui::SliderInt(T(TKEY("native_budget"), "Native Light Budget"), &settings.NativeEmitterBudget, 1, NativePolicy::MaxLights, "%d", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T(TKEY("native_windows"), "Window Light"), &settings.NativeWindowIntensity, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T(TKEY("native_daylight_blend"), "Match Placed Daylight to Sky"), &settings.NativeDaylightBlend, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T(TKEY("native_daylight_blend_tip"), "Fade constant skylights with time and weather. Limit excess light around windows that already follow the sky. At zero, keep the original placed daylight."));
				ImGui::SliderFloat(T(TKEY("native_room_fill"), "Artificial Room Fill"), &settings.NativeRoomFill, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T(TKEY("native_room_fill_tip"), "Scale selected fill lights in Dragonsreach and the Blue Palace. At zero, only these extra pools of light disappear."));
			}
			ImGui::SliderFloat(!settings.PreservePlacedLighting ? T(TKEY("native_candles"), "Interior Candlelight") : T(TKEY("placed_candles"), "Small Candlelight"), &settings.NativeCandleIntensity, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (settings.PreservePlacedLighting)
				Util::AddTooltip(T(TKEY("placed_candles_tip"), "Reduce brightness and reach near small candles. At one this slider leaves both unchanged. Candlelight Falloff applies separately. Excludes chandeliers, hearths, carried lights and inverse-square sources."));
			else
				Util::AddTooltip(T(TKEY("native_candles_tip"), "Scale light from interior candle meshes. Reduce the brightness and reach of matching game bulbs. Torches and hearths keep their own settings."));
			ImGui::SliderFloat(!settings.PreservePlacedLighting ? T(TKEY("native_fire"), "Fire and Candlelight") : T(TKEY("brazier_intensity"), "Brazier Intensity"), &settings.NativeFireIntensity, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::Checkbox(T(TKEY("native_fixture_shadows"), "Brazier Shadows"), &settings.EnableNativeFixtureShadows);
			Util::AddTooltip(T(TKEY("native_fixture_shadows_tip"), "Give the six stair braziers in Dragonsreach local shadows when slots are available. Requires Local Shadows."));
			ImGui::Checkbox(T(TKEY("hide_interior_glows"), "Hide Interior Glow Orbs"), &settings.HideInteriorGlows);
			Util::AddTooltip(T(TKEY("hide_interior_glows_tip"), "Hide glow discs on supported candles, lamps and fires. Keep flames, smoke, lighting and bloom."));
			ImGui::Checkbox(T(TKEY("hide_embers_glow"), "Hide Embers XD Fire Discs"), &settings.HideEmbersGlow);
			Util::AddTooltip(T(TKEY("hide_embers_glow_tip"), "Hide camera-facing glow discs on supported Embers XD fires indoors and outdoors. Keep the flame, embers and shadow light."));
			ImGui::Checkbox(T(TKEY("hide_interior_low_mist"), "Hide Low Interior Mist"), &settings.HideInteriorLowMist);
			Util::AddTooltip(T(TKEY("hide_interior_low_mist_tip"), "Remove flat mist sheets near the floor. Keep distance fog, smoke, water spray and swirls."));
			ImGui::Checkbox(T(TKEY("hide_interior_beams"), "Hide Painted Light Beams"), &settings.HideInteriorBeams);
			Util::AddTooltip(T(TKEY("hide_interior_beams_tip"), "Hide painted fog shafts near windows. Keep drifting dust, daylight and volumetric lighting."));
			if (!settings.PreservePlacedLighting)
				NativeEmitterEditor::Draw(*this);
		}
	}

	ImGui::Spacing();
}

void LightLimitFix::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable_particle_lights"), "Enable Particle Lights"), &settings.EnableParticleLights);

	ImGui::Spacing();

	DrawLightAttachSettings();

	ImGui::Spacing();

	DrawLTCSettings();

	DrawLocalShadowSettings();
}

void LightLimitFix::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	auto shaderCache = globals::shaderCache;

	ImGui::Text("%s", std::vformat(T(TKEY("clustered_light_count"), "Clustered Light Count : {}"), std::make_format_args(lightCount)).c_str());
	ImGui::Text("%s", std::vformat(T(TKEY("particle_light_count"), "Particle Lights : {}"), std::make_format_args(particleLightCount)).c_str());
	const size_t trackedAreaCount = settings.EnableNativeEmitters ? nativeEmitters.size() : trackedAreaLights.size();
	const size_t catalogRuleCount = settings.EnableNativeEmitters ? areaLightCatalog.nativeRules.size() : areaLightCatalog.rules.size();
	ImGui::Text("%s", std::vformat(T(TKEY("ltc_area_light_stats"), "LTC Area Lights : {} active ({} tracked, {} catalog rules)"),
						  std::make_format_args(activeAreaLightCount, trackedAreaCount, catalogRuleCount))
						  .c_str());
	if (settings.EnableNativeEmitters) {
		ImGui::Text("%s", std::vformat(T(TKEY("native_stats"), "{} fixtures with room bounds, {} duplicates merged, {} near placed lights"),
							  std::make_format_args(nativeRoomCount, nativeMergedCount, nativeBulbCount))
							  .c_str());
		const size_t managedCount = placedLightRoles.size();
		const auto shadowCount = std::ranges::count_if(fixtureLights, [](const auto& f) { return f.inUse; });
		ImGui::Text("%s", std::vformat(T(TKEY("native_room_lights"), "{} placed lights recognized, {} braziers casting shadows"), std::make_format_args(managedCount, shadowCount)).c_str());
		if (settings.PreservePlacedLighting) {
			const auto placedCount = std::ranges::count_if(placedShadows, [](const auto& s) { return s.inUse; });
			ImGui::Text("%s", std::vformat(T(TKEY("placed_shadow_count"), "{} placed lights using extra shadow maps"), std::make_format_args(placedCount)).c_str());
		}
		const size_t paneCount = nativePanes.size();
		ImGui::Text("%s", std::vformat(T(TKEY("native_panes"), "{} emissive glass surfaces linked to daylight"), std::make_format_args(paneCount)).c_str());
	}
	if (Util::Button(T(TKEY("reload_area_light_catalog"), "Reload Area Light Catalog"))) {
		ReloadAreaLightCatalog();
	}
	if (IsLocalShadowsEnabled()) {
		ImGui::Text("%s", std::vformat(T(TKEY("shadow_casters_stats"), "Shadow Casters : {} tracked, {} cached, {} rendered this frame"),
							  std::make_format_args(localShadowStatTracked, localShadowStatCached, localShadowStatRendered))
							  .c_str());
	}
	if (localShadowCache) {
		const uint64_t cacheMegabytes = (localShadowCacheSlots * GetLocalShadowSlotBytes(localShadowCacheResolution, localShadowCacheFormat)) >> 20;
		ImGui::Text("%s", std::vformat(T(TKEY("shadow_cache_stats"), "Shadow Cache : {} x {}x{}, {} MB"),
							  std::make_format_args(localShadowCacheSlots, localShadowCacheResolution, localShadowCacheResolution, cacheMegabytes))
							  .c_str());
	}

	ImGui::Spacing();

	ImGui::Checkbox(T(TKEY("enable_lights_vis"), "Enable Lights Visualisation"), &settings.EnableLightsVisualisation);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_lights_vis_tooltip"), "Enables visualization of the light limit\n"));
	}

	{
		const char* comboOptions[] = {
			T(TKEY("lights_vis_mode_light_limit"), "Light Limit"),
			T(TKEY("lights_vis_mode_strict_lights"), "Strict Lights Count"),
			T(TKEY("lights_vis_mode_clustered_lights"), "Clustered Lights Count"),
			T(TKEY("lights_vis_mode_shadow_mask"), "Shadow Mask")
		};
		ImGui::Combo(T(TKEY("lights_vis_mode"), "Lights Visualisation Mode"), (int*)&settings.LightsVisualisationMode, comboOptions, 4);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("lights_vis_mode_tooltip"),
								  " - Visualise the light limit. Red when the \"strict\" light limit is reached (portal-strict lights).\n"
								  " - Visualise the number of strict lights.\n"
								  " - Visualise the number of clustered lights.\n"
								  " - Visualize the Shadow Mask.\n"));
		}
	}
	currentEnableLightsVisualisation = settings.EnableLightsVisualisation;
	if (previousEnableLightsVisualisation != currentEnableLightsVisualisation) {
		globals::state->SetDefines(settings.EnableLightsVisualisation ? "LLFDEBUG" : "");
		shaderCache->Clear(RE::BSShader::Type::Lighting);
		previousEnableLightsVisualisation = currentEnableLightsVisualisation;
	}
}

void LightLimitFix::DrawOverlay()
{
	if (!settings.EnableLightsVisualisation)
		return;
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * Util::GetUIScale();
	ImGui::SetNextWindowPos(ImVec2(pos, pos), ImGuiCond_Always);
	ImGui::Begin("##LLFDebug", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
	Util::Text::Error("%s", T(TKEY("debug_feature_enabled"), "DEBUG FEATURE - LIGHT LIMIT VISUALISATION ENABLED"));
	ImGui::End();
}

LightLimitFix::PerFrame LightLimitFix::GetCommonBufferData()
{
	auto sanitize = [](float a_value, float a_min, float a_max) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_min;
	};

	PerFrame perFrame{};
	perFrame.EnableLightsVisualisation = settings.EnableLightsVisualisation;
	perFrame.LightsVisualisationMode = settings.LightsVisualisationMode;
	if (settings.EnableLTCPointLights && HasLTCLuts()) {
		perFrame.LTCPointLightRadiusScale = sanitize(settings.LTCPointLightRadiusScale, 0.25f, 3.0f);
		perFrame.LTCPointLightStrength = sanitize(settings.LTCPointLightStrength, 0.0f, 1.0f);
	}
	std::copy(clusterSize, clusterSize + 3, perFrame.ClusterSize);
	if (!IsLocalShadowsEnabled())
		return perFrame;
	perFrame.EnableLocalShadows = true;
	perFrame.LocalShadowPCSSQuality = settings.EnableLocalShadowPCSS ? std::clamp(settings.LocalShadowPCSSQuality, 0, 2) : 0;

	const float texelSize = 1.0f / static_cast<float>(std::max(localShadowCacheResolution, 1u));
	if (!poissonRadiusScaleLookedUp && globals::game::iniSettingCollection) {
		poissonRadiusScaleLookedUp = true;
		poissonRadiusScaleSetting = globals::game::iniSettingCollection->GetSetting("fPoissonRadiusScale:Display");
		if (!poissonRadiusScaleSetting && globals::game::iniPrefSettingCollection)
			poissonRadiusScaleSetting = globals::game::iniPrefSettingCollection->GetSetting("fPoissonRadiusScale:Display");
	}
	const float poissonRadiusScale = poissonRadiusScaleSetting ? sanitize(poissonRadiusScaleSetting->data.f, 0.0f, LOCAL_SHADOW_MAX_POISSON_RADIUS) : LOCAL_SHADOW_DEFAULT_POISSON_RADIUS;
	const float filterRadius = localShadowEngineResolution ? poissonRadiusScale / static_cast<float>(localShadowEngineResolution) : poissonRadiusScale * texelSize;

	perFrame.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples)];
	perFrame.LocalShadowFilterRadius = filterRadius * sanitize(settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX);
	perFrame.LocalShadowTexelSize = texelSize;
	return perFrame;
}

void LightLimitFix::SetupResources()
{
	float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	clusterSize[0] = ((uint)screenSize.x + 63) / 64;
	clusterSize[1] = ((uint)screenSize.y + 63) / 64;
	clusterSize[2] = 32;
	uint clusterCount = clusterSize[0] * clusterSize[1] * clusterSize[2];

	{
		std::vector<std::pair<const char*, const char*>> clusterDefines;
		clusterBuildingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl", clusterDefines, "cs_5_0");
		clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", clusterDefines, "cs_5_0");

		lightBuildingCB = new ConstantBuffer(ConstantBufferDesc<LightBuildingCB>(), "LLF::LightBuildingCB");
		lightCullingCB = new ConstantBuffer(ConstantBufferDesc<LightCullingCB>(), "LLF::LightCullingCB");
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DEFAULT;
		sbDesc.CPUAccessFlags = 0;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0;
		uavDesc.Buffer.Flags = 0;

		std::uint32_t numElements = clusterCount;

		sbDesc.StructureByteStride = sizeof(ClusterAABB);
		sbDesc.ByteWidth = sizeof(ClusterAABB) * numElements;
		clusters = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::Clusters");
		srvDesc.Buffer.NumElements = numElements;
		clusters->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		clusters->CreateUAV(uavDesc);

		numElements = 1;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * numElements;
		lightIndexCounter = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::LightIndexCounter");
		srvDesc.Buffer.NumElements = numElements;
		lightIndexCounter->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightIndexCounter->CreateUAV(uavDesc);

		numElements = clusterCount * CLUSTER_MAX_LIGHTS;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * numElements;
		lightIndexList = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::LightIndexList");
		srvDesc.Buffer.NumElements = numElements;
		lightIndexList->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightIndexList->CreateUAV(uavDesc);

		numElements = clusterCount;
		sbDesc.StructureByteStride = sizeof(LightGrid);
		sbDesc.ByteWidth = sizeof(LightGrid) * numElements;
		lightGrid = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::LightGrid");
		srvDesc.Buffer.NumElements = numElements;
		lightGrid->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightGrid->CreateUAV(uavDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(LightData);
		sbDesc.ByteWidth = sizeof(LightData) * MAX_LIGHTS;
		lights = eastl::make_unique<Buffer>(sbDesc, nullptr, "LLF::Lights");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_LIGHTS;
		lights->CreateSRV(srvDesc);
	}

	{
		strictLightDataCB = new ConstantBuffer(ConstantBufferDesc<StrictLightDataCB>(), "LLF::StrictLightDataCB");
	}

	{
		LightLimitFixLTC::CreateLTCLutTextures(ltcMatTexture, ltcAmpTexture);

		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(AreaLightData);
		sbDesc.ByteWidth = sizeof(AreaLightData) * MAX_AREA_LIGHTS;
		areaLights = eastl::make_unique<Buffer>(sbDesc, nullptr, "LightLimitFix::AreaLights");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_AREA_LIGHTS;
		areaLights->CreateSRV(srvDesc);

		areaLightCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<AreaLightCB>(), "LightLimitFix::AreaLightCB");
	}
}

void LightLimitFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LightLimitFix::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.LocalShadowPCSSQuality = std::clamp(settings.LocalShadowPCSSQuality, 0, 2);
}

void LightLimitFix::RestoreDefaultSettings()
{
	settings = {};
}

RE::NiNode* GetParentRoomNode(RE::NiAVObject* object)
{
	if (object == nullptr) {
		return nullptr;
	}

	static const auto* roomRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundRoom }.get();
	static const auto* portalRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSPortalSharedNode }.get();

	const auto* rtti = object->GetRTTI();
	if (rtti == roomRtti || rtti == portalRtti) {
		return static_cast<RE::NiNode*>(object);
	}

	return GetParentRoomNode(object->parent);
}

void LightLimitFix::BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass)
{
	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	strictLightDataTemp.NumStrictLights = 0;
	strictLightDataTemp.ShadowBitMask = 0;
	strictLightDataTemp.FirstPerson = localShadowFirstPersonPass ? 1u : 0u;

	strictLightDataTemp.RoomIndex = -1;
	if (!roomNodes.empty()) {
		if (RE::NiNode* roomNode = GetParentRoomNode(a_pass->geometry)) {
			if (auto it = roomNodes.find(roomNode); it != roomNodes.cend()) {
				strictLightDataTemp.RoomIndex = it->second;
			}
		}
	}
}

void LightLimitFix::BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass)
{
	auto accumulator = *globals::game::currentAccumulator.get();
	bool inWorld = accumulator->GetRuntimeData().activeShadowSceneNode == globals::game::smState->shadowSceneNode[0];

	// Index zero is the directional light. Keep malformed or unlit passes out of both arrays.
	const uint32_t pointCount = a_pass->sceneLights && a_pass->numLights ? a_pass->numLights - 1u : 0u;
	strictLightDataTemp.NumStrictLights = inWorld ? 0u : std::min(pointCount, static_cast<uint32_t>(std::size(strictLightDataTemp.StrictLights)));

	uint32_t writeIdx = 0;
	for (uint32_t i = 0; i < strictLightDataTemp.NumStrictLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		if (!bsLight)
			continue;
		auto niLight = bsLight->light.get();
		if (!niLight)
			continue;

		auto light = ProcessLight(bsLight, niLight);
		if (light.lightFlags.any(LightFlags::NativeFixture))
			continue;

		light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow);
		light.fade *= bsLight->lodDimmer;

		if (inWorld)
			Util::ApplyPointLightOverride(light.color);

		SetLightPosition(light, niLight->world.translate, inWorld);

		if (i < a_pass->numShadowLights) {
			auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
			light.lightFlags.set(LightFlags::ShadowCaster);
			TryAssignShadowMask(light, shadowLight);
		}

		strictLightDataTemp.StrictLights[writeIdx++] = light;
	}
	strictLightDataTemp.NumStrictLights = writeIdx;

	const uint32_t shadowCount = std::min<uint32_t>(a_pass->numShadowLights, pointCount);
	for (uint32_t i = 0; i < shadowCount; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		if (!bsLight)
			continue;
		auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
		const auto maskIndex = GetShadowMaskIndex(shadowLight);
		if (maskIndex < SHADOW_MASK_CHANNEL_COUNT)
			strictLightDataTemp.ShadowBitMask |= (1u << maskIndex);
	}
}

void LightLimitFix::BSLightingShader_SetupGeometry_After(RE::BSRenderPass* a_pass)
{
	auto shaderCache = globals::shaderCache;
	auto context = globals::d3d::context;
	auto smState = globals::game::smState;

	if (!shaderCache->IsEnabled())
		return;

	auto accumulator = *globals::game::currentAccumulator.get();

	auto shadowSceneNode = smState->shadowSceneNode[0];

	const auto isEmpty = strictLightDataTemp.NumStrictLights == 0;
	const bool isWorld = accumulator->GetRuntimeData().activeShadowSceneNode == shadowSceneNode;
	const auto roomIndex = strictLightDataTemp.RoomIndex;
	const auto shadowBitMask = strictLightDataTemp.ShadowBitMask;
	const bool isFirstPerson = strictLightDataTemp.FirstPerson != 0;
	const bool worldEyeMoved = isFirstPerson && eyePositionCached != previousWorldEyePosition;
	strictLightDataTemp.NativeWindowDelta = isWorld && !isFirstPerson && !nativePanes.empty() && a_pass ? NativePaneDelta(*a_pass) : float4{};
	const bool paneChanged = previousNativeWindowDelta != strictLightDataTemp.NativeWindowDelta;

	if (!isEmpty || (isEmpty && !wasEmpty) || isWorld != wasWorld || previousRoomIndex != roomIndex || shadowBitMask != previousShadowBitMask || isFirstPerson != wasFirstPerson || worldEyeMoved || paneChanged) {
		strictLightDataCB->Update(strictLightDataTemp);
		wasEmpty = isEmpty;
		wasWorld = isWorld;
		previousRoomIndex = roomIndex;
		previousShadowBitMask = shadowBitMask;
		wasFirstPerson = isFirstPerson;
		previousWorldEyePosition = eyePositionCached;
		previousNativeWindowDelta = strictLightDataTemp.NativeWindowDelta;
	}

	if (frameChecker.IsNewFrame()) {
		ID3D11Buffer* buffer = { strictLightDataCB->CB() };
		context->PSSetConstantBuffers(3, 1, &buffer);
	}
}

void LightLimitFix::SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached)
{
	RE::NiPoint3 eyePosition;

	if (a_cached) {
		eyePosition = eyePositionCached;
	} else {
		eyePosition = Util::GetEyePosition();
	}

	auto worldPos = a_initialPosition - eyePosition;
	a_light.positionWS.data.x = worldPos.x;
	a_light.positionWS.data.y = worldPos.y;
	a_light.positionWS.data.z = worldPos.z;
}

void LightLimitFix::Prepass()
{
	auto context = globals::d3d::context;

	auto state = globals::state;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Prepass");
	state->BeginPerfEvent("LightLimitFix Prepass");
	PrepareRoomLighting();
	UpdateLights();
	UpdateAreaLights();
	RefreshRoomProbes();
	UpdateRoomShadows();

	ID3D11ShaderResourceView* views[3]{};
	views[0] = lights->srv.get();
	views[1] = lightIndexList->srv.get();
	views[2] = lightGrid->srv.get();
	context->PSSetShaderResources(35, ARRAYSIZE(views), views);

	if (HasLTCLuts()) {
		ID3D11ShaderResourceView* ltcMatSrv = ltcMatTexture->srv.get();
		ID3D11ShaderResourceView* ltcAmpSrv = ltcAmpTexture->srv.get();
		context->PSSetShaderResources(LTC_MAT_PS_SLOT, 1, &ltcMatSrv);
		context->PSSetShaderResources(LTC_AMP_PS_SLOT, 1, &ltcAmpSrv);
	}

	state->EndPerfEvent();
}

bool LightLimitFix::IsValidLight(RE::BSLight* a_light)
{
	return a_light && a_light->light && !a_light->light->GetFlags().any(RE::NiAVObject::Flag::kHidden);
}

bool LightLimitFix::IsGlobalLight(RE::BSLight* a_light)
{
	return !(a_light->portalStrict || !a_light->portalGraph);
}

void LightLimitFix::PostPostLoad()
{
	particleLightConfigs.Load();
	areaLightCatalog.Load();
	areaLightCatalogDirty = true;
	Hooks::Install();
	LightAttach::Install();
	if (settings.EnableLocalShadows) {
		Hooks::InstallLocalShadows();
		localShadowHooksInstalled = true;
	}

	stl::detour_thunk<CreatePointLight>(REL::RelocationID(17208, 17610));
	stl::detour_thunk<BSLight_GetLuminance>(REL::RelocationID(101303, 108292));
}

RE::NiPointLight* LightLimitFix::CreatePointLight::thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly)
{
	const auto niLight = func(ligh, refr, root, forceDynamic, useLightRadius, affectRequesterOnly);

	if (ligh && root && niLight)
		SetExtLightData(niLight, ligh);

	return niLight;
}

void LightLimitFix::SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh)
{
	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);
	runtimeData->flags.set(LightFlags::Initialised);
	if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)))
		runtimeData->flags.set(LightFlags::InverseSquare);
	if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear)))
		runtimeData->flags.set(LightFlags::Linear);
	runtimeData->cutoffOverride = std::clamp(ligh->data.fallofExponent, 0.01f, 1.f);
	runtimeData->lighFormId = ligh->formID;
	const float size = ligh->data.fov >= 50.0f ? std::numbers::sqrt2_v<float> : ligh->data.fov;
	runtimeData->size = std::clamp(size, 0.01f, 50.0f);
}

LightLimitFix::LightData LightLimitFix::ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight) const
{
	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);

	if (runtimeData->flags.none(LightFlags::Initialised)) {
		const auto userData = niLight->GetUserData();
		logger::debug("[LLF] FormID: 0x{:08X} | Light*: {:p} | Name: {} - light uninitialised", userData ? userData->formID : 0, static_cast<void*>(niLight), niLight->name);
		runtimeData->flags.set(LightFlags::Initialised);
	}

	const auto& editorRef = EditorWindow::GetSingleton()->lightEditor;
	editorRef.ApplyOverrides(niLight, runtimeData);

	LightData light{};
	light.lightFlags = runtimeData->flags;
	const auto workingColor = globals::features::linearLighting.LightColorToWorking(niLight);
	light.color = { workingColor.red, workingColor.green, workingColor.blue };
	light.radius = runtimeData->radius;
	light.fade = runtimeData->fade;

	const bool isInvSq = light.lightFlags.any(LightFlags::InverseSquare);
	if (bsLight->pointLight && ((isInvSq && editorRef.disableInvSqLights) || (!isInvSq && editorRef.disableRegularLights)))
		light.lightFlags.set(LightFlags::Disabled);

	if (bsLight->pointLight && isInvSq) {
		light.fade *= 4;
		light.radius = CalculateRadius(light.fade, bsLight->IsShadowLight(), runtimeData->cutoffOverride, runtimeData->size);
		runtimeData->radius = light.radius;
		light.fadeZone = 1.f / (light.radius * std::clamp(FadeZoneBase / light.radius, 0.f, 1.f));
		light.sizeBias = ScaledUnitsSq * runtimeData->size * runtimeData->size * 0.5f;
	}
	light.invRadius = 1.f / light.radius;
	return light;
}

float LightLimitFix::CalculateRadius(const float intensity, const bool shadowCaster, const float cutoffOverride, const float size)
{
	float cutoff = shadowCaster ? DefaultShadowCasterCutoff : DefaultCutoff;
	cutoff = cutoffOverride == 1.f ? cutoff : cutoffOverride;
	const float radius = std::sqrt(ScaledUnitsSq * ((2 * intensity - cutoff * size * size) / (2 * cutoff)));
	return radius > 0.f ? radius : 1.f;
}

inline float LightLimitFix::SmoothStep(const float edge0, const float edge1, const float x)
{
	const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

float LightLimitFix::GetAttenuation(const float distance, const float radius, const float size)
{
	const float attenuation = ScaledUnitsSq / (distance * distance + ScaledUnitsSq * size * size / 2);
	const float fadeZone = std::clamp(FadeZoneBase / radius, 0.0f, 1.0f);
	const float fade = SmoothStep(0, radius * fadeZone, radius - distance);
	return attenuation * fade;
}

float LightLimitFix::BSLight_GetLuminance::thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight)
{
	auto* niLight = bsLight->light.get();
	if (!niLight)
		return func(bsLight, targetPosition, refLight);

	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);

	if (refLight == niLight || runtimeData->flags.any(LightFlags::Disabled, LightFlags::NativeFixture))
		return 0.0f;

	if (!bsLight->pointLight || runtimeData->flags.none(LightFlags::InverseSquare))
		return func(bsLight, targetPosition, refLight);

	const float dist = niLight->world.translate.GetDistance(*targetPosition);
	const float attenuation = GetAttenuation(dist, runtimeData->radius, runtimeData->size);
	const float luminance = (runtimeData->diffuse.red + runtimeData->diffuse.green + runtimeData->diffuse.blue) * runtimeData->fade * 4 * attenuation * (1.0f / 3.0f);
	bsLight->luminance = luminance;

	return luminance;
}

void LightLimitFix::DataLoaded()
{
	auto iMagicLightMaxCount = globals::game::gameSettingCollection->GetSetting("iMagicLightMaxCount");
	iMagicLightMaxCount->data.i = MAXINT32;
	logger::info("[LLF] Unlocked magic light limit");
}

void LightLimitFix::ClearShaderCache()
{
	if (clusterBuildingCS) {
		clusterBuildingCS->Release();
		clusterBuildingCS = nullptr;
	}
	if (clusterCullingCS) {
		clusterCullingCS->Release();
		clusterCullingCS = nullptr;
	}
	if (localShadowCopyCS) {
		localShadowCopyCS->Release();
		localShadowCopyCS = nullptr;
	}
	localShadowCopyCSCompiled = false;
	std::vector<std::pair<const char*, const char*>> clusterDefines;
	clusterBuildingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl", clusterDefines, "cs_5_0");
	clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", clusterDefines, "cs_5_0");
}

void LightLimitFix::UpdateLights()
{
	auto smState = globals::game::smState;

	auto shadowSceneNode = smState->shadowSceneNode[0];

	// Cache camera position from the FrameBuffer snapshot; shadowState::posAdjust can be stale in first-person

	{
		auto eyePosition = globals::game::frameBufferCached.GetCameraPosAdjust();
		eyePositionCached = { eyePosition.x, eyePosition.y, eyePosition.z };
		if (IsLocalShadowsEnabled())
			strictLightDataTemp.WorldEyePosition = { eyePosition.x, eyePosition.y, eyePosition.z, 0.0f };
	}

	static eastl::vector<LightData> lightsData;
	lightsData.clear();
	lightsData.reserve(MAX_LIGHTS);

	// Process point lights

	roomNodes.clear();
	ignoredWindowLights = 0;

	auto addRoom = [&](RE::NiNode* node, LightData& light) {
		uint8_t roomIndex = 0;
		if (auto it = roomNodes.find(node); it == roomNodes.cend()) {
			if (!node || roomNodes.size() >= 128)
				return;
			roomIndex = static_cast<uint8_t>(roomNodes.size());
			roomNodes.insert_or_assign(node, roomIndex);
		} else {
			roomIndex = it->second;
		}
		light.roomFlags.SetBit(roomIndex, 1);
	};

	auto addLight = [&](const RE::NiPointer<RE::BSLight>& e) {
		if (auto bsLight = e.get()) {
			if (auto niLight = bsLight->light.get()) {
				if (IsValidLight(bsLight)) {
					if (IgnoreWindowLight(bsLight)) {
						++ignoredWindowLights;
						return;
					}
					auto light = ProcessLight(bsLight, niLight);
					if (light.lightFlags.any(LightFlags::DepthOnly))
						return;
					if (managedInterior && light.lightFlags.none(LightFlags::InverseSquare))
						ApplyRoomLighting(niLight, LLFCommon::RuntimeLightDataExt::Get(niLight)->lighFormId, light);

					light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow);
					// A shadow light's lodDimmer is zeroed past the shadow distance, which would drop demoted lights; use the light LOD fade instead.
					if (bsLight->IsShadowLight() && IsLocalShadowCacheActive()) {
						const float radius = niLight->GetLightRuntimeData().radius.x;
						light.fade *= GetLightLODDimmer(niLight->world.translate.GetSquaredDistance(eyePositionCached) - radius * radius);
					} else {
						light.fade *= bsLight->lodDimmer;
					}

					Util::ApplyPointLightOverride(light.color);

					if (!IsGlobalLight(bsLight)) {
						// List of BSMultiBoundRooms affected by a light
						for (const auto& roomPtr : bsLight->rooms) {
							addRoom(roomPtr, light);
						}
						// List of BSPortals affected by a light
						for (const auto& portalPtr : bsLight->portals) {
							if (portalPtr)
								addRoom(portalPtr->portalSharedNode.get(), light);
						}
						light.lightFlags.set(LightFlags::PortalStrict);
					}

					if (bsLight->IsShadowLight()) {
						auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
						light.lightFlags.set(LightFlags::ShadowCaster);
						if (!IsLocalShadowCacheActive()) {
							TryAssignShadowMask(light, shadowLight);
						} else if (const auto* caster = FindLocalShadowCaster(shadowLight); caster && caster->slice >= 0 && caster->lastRenderedFrame != 0) {
							light.localShadowIndex = static_cast<uint32_t>(caster->slice);
							light.lightFlags.set(LightFlags::LocalShadow);
							// Shadowless spots were dropped, so they fade in whole; other casters fade in their shadow instead.
							if (shadowLight->GetIsFrustumLight())
								light.fade *= GetLocalShadowFadeIn(*caster, localShadowFrame);
						} else if (IsShadowMapRendered(shadowSceneNode, shadowLight)) {
							// Lights without a cached slice (cache full or not yet copied) fall back to the engine shadow mask.
							TryAssignShadowMask(light, shadowLight);
						}
						// Shadowless spots would light their whole radius, so drop them; with the cache, other casters render unshadowed.
						if (light.lightFlags.none(LightFlags::LocalShadow, LightFlags::Shadow) && (!IsLocalShadowCacheActive() || shadowLight->GetIsFrustumLight()))
							return;
					}

					SetLightPosition(light, niLight->world.translate);

					if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
						if (light.lightFlags.any(LightFlags::NativeFixture) && !BindFixtureLight(bsLight, light))
							return;
						if (placedScene && bsLight->pointLight && !bsLight->IsShadowLight())
							BindPlacedShadow(niLight, light);
						lightsData.push_back(light);
					}
				}
			}
		}
	};

	for (auto& e : shadowSceneNode->GetRuntimeData().activeLights) {
		addLight(e);
	}
	for (auto& e : shadowSceneNode->GetRuntimeData().activeShadowLights) {
		addLight(e);
	}

	AddParticleLightsToBuffer(lightsData);
	const auto& flash = globals::features::physicalSky.cbData;
	if (flash.enabled && flash.lightningControl.w > 0.f && flash.lightningColorIntensity.w > 0.f) {
		for (uint32_t i = 0; i < 2 && lightsData.size() < MAX_LIGHTS; ++i) {
			const auto source = i == 0 ? flash.lightningPositionRadius : flash.lightningChannelEmitter;
			if (source.w <= 0.f)
				continue;
			LightData light{};
			const float luminance = (i == 0 ? flash.lightningPhotometry.x : flash.lightningPhotometry.y) * flash.lightningColorIntensity.w;
			if (luminance <= 0.f)
				continue;
			light.color = float3(flash.lightningColorIntensity.x, flash.lightningColorIntensity.y, flash.lightningColorIntensity.z) *
			              luminance;
			if (!globals::features::linearLighting.IsLinearLightingActive())
				light.color = { Util::ColorSpace::LinearToGameGamma(light.color.x), Util::ColorSpace::LinearToGameGamma(light.color.y), Util::ColorSpace::LinearToGameGamma(light.color.z) };
			light.sizeBias = source.w * source.w;  // equivalent emitter radius squared, game units
			// Cull only below 0.1 lux; attenuation itself stays photometric.
			light.radius = source.w * std::sqrt(std::max(std::numbers::pi_v<float> * luminance / 0.1f - 1.f, 1.f));
			light.invRadius = 1.f / light.radius;
			light.lightFlags.set(LightFlags::PortalStrict, LightFlags::Lightning);
			SetLightPosition(light, { source.x, source.y, source.z });
			lightsData.push_back(light);
		}
	}

	auto context = globals::d3d::context;

	lightCount = std::min((uint)lightsData.size(), MAX_LIGHTS);

	D3D11_MAPPED_SUBRESOURCE mapped;
	DX::ThrowIfFailed(context->Map(lights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	size_t bytes = sizeof(LightData) * lightCount;
	memcpy_s(mapped.pData, bytes, lightsData.data(), bytes);
	context->Unmap(lights->resource.get(), 0);

	UpdateStructure();
}

void LightLimitFix::UpdateStructure()
{
	auto context = globals::d3d::context;

	lightsNear = *globals::game::cameraNear;
	lightsFar = *globals::game::cameraFar;

	auto renderSize = Util::ConvertToDynamic(float2{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight });
	clusterSize[0] = ((uint)renderSize.x + 63) / 64;
	clusterSize[1] = ((uint)renderSize.y + 63) / 64;
	clusterSize[2] = 32;

	{
		LightBuildingCB updateData{};
		updateData.LightsNear = lightsNear;
		updateData.LightsFar = lightsFar;
		std::copy(clusterSize, clusterSize + 3, updateData.ClusterSize);

		lightBuildingCB->Update(updateData);

		ID3D11Buffer* buffer = lightBuildingCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		ID3D11UnorderedAccessView* clusters_uav = clusters->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &clusters_uav, nullptr);

		context->CSSetShader(clusterBuildingCS, nullptr, 0);
		globals::profiler->BeginPass("LightLimitFix::ClusterBuild");
		context->Dispatch((clusterSize[0] * clusterSize[1] * clusterSize[2] + 63) / 64, 1, 1);
		globals::profiler->EndPass();

		ID3D11UnorderedAccessView* null_uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
	}

	{
		LightCullingCB updateData{};
		updateData.LightCount = lightCount;
		std::copy(clusterSize, clusterSize + 3, updateData.ClusterSize);

		lightCullingCB->Update(updateData);

		UINT counterReset[4] = { 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewUint(lightIndexCounter->uav.get(), counterReset);

		ID3D11Buffer* buffer = lightCullingCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		ID3D11ShaderResourceView* srvs[] = { clusters->srv.get(), lights->srv.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

		ID3D11UnorderedAccessView* uavs[] = { lightIndexCounter->uav.get(), lightIndexList->uav.get(), lightGrid->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(clusterCullingCS, nullptr, 0);
		globals::profiler->BeginPass("LightLimitFix::ClusterCull");
		context->Dispatch((clusterSize[0] + 15) / 16, (clusterSize[1] + 15) / 16, (clusterSize[2] + 3) / 4);
		globals::profiler->EndPass();
	}

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11Buffer* null_buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &null_buffer);

	ID3D11ShaderResourceView* null_srvs[2] = { nullptr };
	context->CSSetShaderResources(0, 2, null_srvs);

	ID3D11UnorderedAccessView* null_uavs[3] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 3, null_uavs, nullptr);
}

void LightLimitFix::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	func(This, Pass, RenderFlags);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
}

void LightLimitFix::Hooks::BSEffectShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

void LightLimitFix::Hooks::BSWaterShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

namespace
{
	struct VertexColor
	{
		std::uint8_t data[4];
	};

	bool TryGetAlphaWeightedVertexColor(const std::uint8_t* a_rawVertexData, std::uint32_t a_vertexSize, std::uint32_t a_colorOffset, std::uint32_t a_vertexCount, RE::NiColorA& a_outVertexColor)
	{
		if (!a_rawVertexData || a_vertexSize < sizeof(VertexColor) || a_vertexCount == 0)
			return false;
		if (a_colorOffset > (a_vertexSize - sizeof(VertexColor)))
			return false;

		float weightedR = 0.f, weightedG = 0.f, weightedB = 0.f;
		float totalAlpha = 0.f;
		std::uint8_t maxAlpha = 0;

		for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
			const auto byteOffset = static_cast<std::size_t>(a_vertexSize) * v + a_colorOffset;
			const auto* vertex = reinterpret_cast<const VertexColor*>(a_rawVertexData + byteOffset);
			const float alpha = vertex->data[3];
			float color[]{ vertex->data[0] / 255.0f, vertex->data[1] / 255.0f, vertex->data[2] / 255.0f };
			globals::features::linearLighting.SRGBToWorking(color);
			weightedR += color[0] * alpha;
			weightedG += color[1] * alpha;
			weightedB += color[2] * alpha;
			totalAlpha += alpha;
			if (vertex->data[3] > maxAlpha)
				maxAlpha = vertex->data[3];
		}

		if (totalAlpha == 0.f)
			return false;

		a_outVertexColor = { weightedR / totalAlpha, weightedG / totalAlpha, weightedB / totalAlpha, maxAlpha / 255.0f };
		return true;
	}

	std::optional<std::string> GetLowercaseStem(const char* a_path)
	{
		std::filesystem::path p(a_path);
		auto stem = p.stem().string();
		if (stem.empty())
			return std::nullopt;
		std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return stem;
	}

	/** @brief Finds the one call to BSBatchRenderer::RenderPassImmediately in BSShaderAccumulator::RenderPersistentPassList; 0 if not exactly one. */
	std::uintptr_t FindPersistentPassListDrawCall()
	{
		constexpr std::size_t scanBytes = 0x200;
		constexpr std::size_t callSize = 5;
		const auto function = REL::RelocationID(100840, 107630).address();
		const auto target = REL::RelocationID(100854, 107644).address();

		std::uintptr_t found = 0;
		for (auto site = function; site + callSize <= function + scanBytes; ++site) {
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8)
				continue;
			if (site + callSize + *reinterpret_cast<const std::int32_t*>(site + 1) != target)
				continue;
			if (found)
				return 0;
			found = site;
		}
		return found;
	}
}

void LightLimitFix::ParticleLightConfigStore::Load()
{
	configs.clear();

	configs["default"] = ParticleLightConfig{};
	logger::info("[LLF] Particle lights config conflict policy: first-win");

	if (std::filesystem::exists("Data\\ParticleLights")) {
		logger::info("[LLF] Loading particle lights configs");

		auto iniFiles = clib_util::distribution::get_configs("Data\\ParticleLights", "", ".ini");
		std::sort(iniFiles.begin(), iniFiles.end());

		if (iniFiles.empty()) {
			logger::warn("[LLF] No .ini files in Data\\ParticleLights");
			return;
		}

		logger::info("[LLF] {} matching inis found", iniFiles.size());

		for (auto& path : iniFiles) {
			logger::info("[LLF] loading ini: {}", path);

			CSimpleIniA ini;
			ini.SetUnicode();
			ini.SetMultiKey();

			if (const auto rc = ini.LoadFile(path.c_str()); rc < 0) {
				logger::error("\t\t[LLF] couldn't read INI");
				continue;
			}

			ParticleLightConfig data{};
			data.cull = ini.GetBoolValue("Light", "Cull", false);

			const auto filename = GetLowercaseStem(path.c_str());
			if (!filename)
				continue;

			if (configs.contains(*filename)) {
				logger::warn("[LLF] Duplicate config '{}'; keeping first, ignoring {}", *filename, path);
				continue;
			}

			logger::debug("[LLF] Inserting {}", *filename);
			configs.emplace(*filename, data);
		}
	}
}

using LLFArea::ComputeAreaLightTimeFactor;
using LLFArea::ContainsAnySubstring;
using LLFArea::NormalizeLower;
using LLFArea::SanitizeFloat;

namespace
{
	RE::NiPoint3 ReadVec3(const json& a_obj, const char* a_key, RE::NiPoint3 a_default)
	{
		auto it = a_obj.find(a_key);
		if (it == a_obj.end() || !it->is_array() || it->size() < 3)
			return a_default;
		RE::NiPoint3 v{
			(*it)[0].is_number() ? (*it)[0].get<float>() : a_default.x,
			(*it)[1].is_number() ? (*it)[1].get<float>() : a_default.y,
			(*it)[2].is_number() ? (*it)[2].get<float>() : a_default.z
		};
		if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
			return a_default;
		return v;
	}

	RE::NiPoint3 SafeNormalizePoint3(RE::NiPoint3 a_v, RE::NiPoint3 a_fallback)
	{
		const float lenSq = a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z;
		if (lenSq > 1e-8f) {
			const float invLen = 1.0f / std::sqrt(lenSq);
			return { a_v.x * invLen, a_v.y * invLen, a_v.z * invLen };
		}
		return a_fallback;
	}

	void ReadStringList(const json& a_obj, const char* a_key, std::vector<std::string>& a_out, bool a_normalizePath)
	{
		auto it = a_obj.find(a_key);
		if (it == a_obj.end() || !it->is_array())
			return;
		for (const auto& entry : *it) {
			if (entry.is_string()) {
				std::string norm = NormalizeLower(entry.get<std::string>(), a_normalizePath);
				if (!norm.empty())
					a_out.push_back(std::move(norm));
			}
		}
	}

	// Fail closed. A malformed cell filter must never turn a room-specific rule into a global one.
	bool ReadFormList(const json& a_item, const char* a_key, std::vector<std::string>& a_out)
	{
		const auto list = a_item.find(a_key);
		if (list == a_item.end())
			return true;
		if (!list->is_array() || list->empty())
			return false;
		for (const auto& value : *list) {
			if (!value.is_string())
				return false;
			auto key = LLFArea::CanonicalKey(value.get_ref<const std::string&>());
			if (key.empty())
				return false;
			a_out.push_back(std::move(key));
		}
		return true;
	}

	bool ReadPlacedRule(const json& a_item, RoomLighting::Rule& a_rule)
	{
		if (!a_item.is_object())
			return false;
		for (const auto* key : { "cell", "base", "role" })
			if (!a_item.contains(key) || !a_item[key].is_string())
				return false;
		a_rule.cell = LLFArea::CanonicalKey(a_item["cell"].get_ref<const std::string&>());
		a_rule.base = LLFArea::CanonicalKey(a_item["base"].get_ref<const std::string&>());
		const auto& role = a_item["role"].get_ref<const std::string&>();
		a_rule.source = RoomLighting::ParseSource(role);
		return !a_rule.cell.empty() && !a_rule.base.empty() &&
		       (a_rule.source != RoomLighting::Source::Unmanaged || role == "preserve") &&
		       ReadFormList(a_item, "match_refs", a_rule.refs) && !a_rule.refs.empty();
	}

	bool ReadNativeRule(const json& a_item, LightLimitFix::AreaLightRule& a_rule)
	{
		if (a_rule.id.empty() || !ReadFormList(a_item, "match_refs", a_rule.matchRefs) ||
			!ReadFormList(a_item, "match_cells", a_rule.matchCells))
			return false;
		if (auto scope = a_item.find("scope"); scope != a_item.end()) {
			if (*scope == "interior")
				a_rule.scope = NativePolicy::Scope::Interior;
			else if (*scope == "exterior")
				a_rule.scope = NativePolicy::Scope::Exterior;
			else if (*scope != "any")
				return false;
		}
		if (auto group = a_item.find("group"); group != a_item.end() && group->is_string())
			a_rule.group = NormalizeLower(group->get_ref<const std::string&>());
		if (auto priority = a_item.find("priority"); priority != a_item.end() && priority->is_number())
			a_rule.priority = SanitizeFloat(priority->get<float>(), 0.25f, 4.0f, 1.0f);
		if (auto radius = a_item.find("merge_radius"); radius != a_item.end() && radius->is_number())
			a_rule.mergeRadius = SanitizeFloat(radius->get<float>(), 0.0f, 128.0f, 0.0f);
		return true;
	}
}

void LightLimitFix::AreaLightCatalogStore::Load()
{
	rules.clear();
	nativeRules.clear();
	placedRules.clear();
	nativeOverrides.clear();

	const std::array<std::filesystem::path, 2> searchDirs = {
		std::filesystem::path("Data\\SKSE\\Plugins\\CommunityShaders\\AreaLights"),
		std::filesystem::path("Data\\AreaLights")
	};

	ankerl::unordered_dense::set<std::string> seenIds;
	ankerl::unordered_dense::set<std::string> seenNativeIds;

	for (const auto& dir : searchDirs) {
		std::error_code ec;
		if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec))
			continue;

		std::vector<std::filesystem::path> jsonFiles;
		for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
			if (entry.is_regular_file(ec) && NormalizeLower(entry.path().extension().string()) == ".json")
				jsonFiles.push_back(entry.path());
		}
		std::sort(jsonFiles.begin(), jsonFiles.end());

		for (const auto& path : jsonFiles) {
			try {
				std::ifstream file(path);
				if (!file.is_open()) {
					logger::warn("[LLF] Could not open AreaLights catalog: {}", path.string());
					continue;
				}
				json doc = json::parse(file);
				const bool native = doc.is_object() && doc.value("native", false);
				auto& ids = native ? seenNativeIds : seenIds;
				if (native && doc.contains("placed_lights")) {
					const auto& placed = doc["placed_lights"];
					if (placed.is_array()) {
						for (size_t i = 0; i < placed.size(); ++i) {
							RoomLighting::Rule rule;
							if (ReadPlacedRule(placed[i], rule))
								placedRules.push_back(std::move(rule));
							else
								logger::warn("[LLF] Invalid placed_lights[{}] in {}", i, path.string());
						}
					} else {
						logger::warn("[LLF] Expected placed_lights array in {}", path.string());
					}
				}
				if (native && doc.contains("overrides") && doc["overrides"].is_object()) {
					for (const auto& [key, value] : doc["overrides"].items()) {
						if (!LLFArea::ReadOverride(nativeOverrides, key, value))
							logger::warn("[LLF] Invalid override '{}' in {}", key, path.string());
					}
				}
				if (native && !doc.contains("emitters") && (doc.contains("placed_lights") || doc.contains("overrides")))
					continue;
				const json* emitters = nullptr;
				if (doc.is_object() && doc.contains("emitters") && doc["emitters"].is_array())
					emitters = &doc["emitters"];
				else if (doc.is_array())
					emitters = &doc;
				else {
					logger::warn("[LLF] AreaLights catalog {} missing 'emitters' array", path.string());
					continue;
				}

				for (const auto& item : *emitters) {
					if (!item.is_object())
						continue;

					AreaLightRule rule{};
					if (item.contains("id") && item["id"].is_string())
						rule.id = NormalizeLower(item["id"].get<std::string>());
					if (!rule.id.empty() && ids.contains(rule.id))
						continue;
					if (native && !ReadNativeRule(item, rule)) {
						logger::warn("[LLF] Invalid native emitter '{}' in {}", rule.id, path.string());
						continue;
					}

					ReadStringList(item, "match_editor_ids", rule.matchEditorIds, false);
					ReadStringList(item, "match_models", rule.matchModels, true);
					ReadStringList(item, "exclude_editor_ids", rule.excludeEditorIds, false);
					ReadStringList(item, "exclude_models", rule.excludeModels, true);
					if (rule.matchRefs.empty() && rule.matchEditorIds.empty() && rule.matchModels.empty())
						continue;

					if (item.contains("shape") && item["shape"].is_string()) {
						const std::string shape = NormalizeLower(item["shape"].get<std::string>());
						if (shape == "tube" || shape == "capsule")
							rule.shape = AREA_LIGHT_TYPE_TUBE;
						else if (shape == "disk" || shape == "disc")
							rule.shape = AREA_LIGHT_TYPE_DISK;
						else
							rule.shape = AREA_LIGHT_TYPE_QUAD;
					}

					const float width = item.contains("width") && item["width"].is_number() ? item["width"].get<float>() : 64.0f;
					const float height = item.contains("height") && item["height"].is_number() ? item["height"].get<float>() : width;
					rule.halfWidth = SanitizeFloat(width * 0.5f, 1.0f, 512.0f, 32.0f);
					rule.halfHeight = SanitizeFloat(height * 0.5f, 1.0f, 512.0f, 32.0f);
					rule.tubeRadius = SanitizeFloat(
						item.contains("tube_radius") && item["tube_radius"].is_number() ? item["tube_radius"].get<float>() : 6.0f,
						0.5f, 128.0f, 6.0f);

					rule.localOffset = ReadVec3(item, "local_offset", { 0.0f, 0.0f, 0.0f });
					rule.axisU = SafeNormalizePoint3(ReadVec3(item, "axis_u", { 1.0f, 0.0f, 0.0f }), { 1.0f, 0.0f, 0.0f });
					RE::NiPoint3 rawV = SafeNormalizePoint3(ReadVec3(item, "axis_v", { 0.0f, 1.0f, 0.0f }), { 0.0f, 1.0f, 0.0f });
					// Orthogonalize V against U so quad/disk frame is always well-conditioned
					const float uvDot = rule.axisU.x * rawV.x + rule.axisU.y * rawV.y + rule.axisU.z * rawV.z;
					rawV = { rawV.x - rule.axisU.x * uvDot, rawV.y - rule.axisU.y * uvDot, rawV.z - rule.axisU.z * uvDot };
					const RE::NiPoint3 fallbackV = std::abs(rule.axisU.z) < 0.9f ? RE::NiPoint3{ 0.0f, 0.0f, 1.0f } : RE::NiPoint3{ 0.0f, 1.0f, 0.0f };
					rule.axisV = SafeNormalizePoint3(rawV, fallbackV);

					const RE::NiPoint3 col = ReadVec3(item, "color", { 1.0f, 0.7f, 0.35f });
					rule.color = {
						SanitizeFloat(col.x, 0.0f, 4.0f, 1.0f),
						SanitizeFloat(col.y, 0.0f, 4.0f, 0.7f),
						SanitizeFloat(col.z, 0.0f, 4.0f, 0.35f)
					};
					rule.intensity = SanitizeFloat(
						item.contains("intensity") && item["intensity"].is_number() ? item["intensity"].get<float>() : 1.0f,
						0.0f, 20.0f, 1.0f);
					rule.maxDistance = SanitizeFloat(
						item.contains("max_distance") && item["max_distance"].is_number() ? item["max_distance"].get<float>() : 640.0f,
						32.0f, 4096.0f, 640.0f);
					rule.twoSided = item.contains("two_sided") && item["two_sided"].is_boolean() ? item["two_sided"].get<bool>() : true;
					rule.flicker = SanitizeFloat(
						item.contains("flicker") && item["flicker"].is_number() ? item["flicker"].get<float>() : 0.0f,
						0.0f, 0.5f, 0.0f);

					if (item.contains("time_mode") && item["time_mode"].is_string()) {
						const std::string tm = NormalizeLower(item["time_mode"].get<std::string>());
						if (tm == "night")
							rule.timeMode = AreaLightTimeMode::Night;
						else if (tm == "day")
							rule.timeMode = AreaLightTimeMode::Day;
						else if (tm == "interior_window")
							rule.timeMode = AreaLightTimeMode::InteriorWindow;
						else
							rule.timeMode = AreaLightTimeMode::Always;
					}

					if (!rule.id.empty())
						ids.insert(rule.id);
					if (native && rule.group.empty())
						rule.group = rule.timeMode == AreaLightTimeMode::InteriorWindow ? "window" : "fire";
					(native ? nativeRules : rules).push_back(std::move(rule));
				}
				logger::info("[LLF] Loaded AreaLights catalog: {}", path.string());
			} catch (const std::exception& e) {
				logger::warn("[LLF] Failed to parse AreaLights catalog {}: {}", path.string(), e.what());
			}
		}
	}

	logger::info("[LLF] AreaLights catalog ready with {} standard rules, {} native rules, {} placed light groups and {} native overrides", rules.size(), nativeRules.size(), placedRules.size(), nativeOverrides.size());
}

void LightLimitFix::ReloadAreaLightCatalog()
{
	areaLightCatalog.Load();
	if (!nativeOverridesDirty) {
		nativeOverridesLoaded = false;
		nativeOverridesWritable = false;
		nativeUserOverrides.clear();
	}
	areaLightBaseCache.clear();
	trackedAreaLights.clear();
	nativeEmitters.clear();
	nativePanes.clear();
	areaLightCatalogDirty = true;
}

void LightLimitFix::ScanActiveCellAreaLights()
{
	trackedAreaLights.clear();

	if (!settings.EnableLTCAreaLights || globals::state->isLoadingMenuOpen)
		return;

	auto* tes = RE::TES::GetSingleton();
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!tes || !player)
		return;

	const float scanDistance = SanitizeFloat(settings.LTCAreaLightMaxDistance, 512.0f, 6144.0f, 3072.0f);
	if (nativeMode) {
		ScanNativeEmitters(*tes, *player, tes->interiorCell != nullptr, scanDistance);
		return;
	}

	auto matchBaseForm = [&](RE::TESBoundObject* a_base) -> int32_t {
		const auto formId = a_base->GetFormID();
		if (auto it = areaLightBaseCache.find(formId); it != areaLightBaseCache.end())
			return it->second;

		int32_t matchedIndex = -1;
		const auto formType = a_base->GetFormType();
		if (formType == RE::FormType::Static || formType == RE::FormType::MovableStatic ||
			formType == RE::FormType::Activator || formType == RE::FormType::Furniture ||
			formType == RE::FormType::Light || formType == RE::FormType::Misc) {
			const char* rawEdid = a_base->GetFormEditorID();
			const std::string edid = (rawEdid && rawEdid[0] != '\0') ? NormalizeLower(rawEdid, false) : std::string{};

			std::string modelPath;
			if (auto* model = a_base->As<RE::TESModel>(); model && model->GetModel() && model->GetModel()[0] != '\0')
				modelPath = NormalizeLower(model->GetModel(), true);

			if (!edid.empty() || !modelPath.empty()) {
				for (size_t i = 0; i < areaLightCatalog.rules.size(); ++i) {
					const auto& rule = areaLightCatalog.rules[i];
					if (ContainsAnySubstring(edid, rule.excludeEditorIds) || ContainsAnySubstring(modelPath, rule.excludeModels))
						continue;
					if (ContainsAnySubstring(edid, rule.matchEditorIds) || ContainsAnySubstring(modelPath, rule.matchModels)) {
						matchedIndex = static_cast<int32_t>(i);
						break;
					}
				}
			}
		}

		if (areaLightBaseCache.size() > 32768)
			areaLightBaseCache.clear();
		areaLightBaseCache.emplace(formId, matchedIndex);
		return matchedIndex;
	};

	tes->ForEachReferenceInRange(player, scanDistance, [&](RE::TESObjectREFR* a_ref) {
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
			return RE::BSContainer::ForEachResult::kContinue;

		auto* base = a_ref->GetBaseObject();
		if (!base)
			return RE::BSContainer::ForEachResult::kContinue;

		const int32_t ruleIndex = matchBaseForm(base);
		if (ruleIndex < 0 || static_cast<size_t>(ruleIndex) >= areaLightCatalog.rules.size())
			return RE::BSContainer::ForEachResult::kContinue;

		auto* root = a_ref->Get3D();
		if (!root || root->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return RE::BSContainer::ForEachResult::kContinue;

		const auto& rule = areaLightCatalog.rules[static_cast<size_t>(ruleIndex)];
		const float scale = std::clamp(root->world.scale, 0.05f, 10.0f);

		TrackedAreaLight tracked{};
		tracked.refID = a_ref->GetFormID();
		tracked.worldCenter = root->world.translate + (root->world.rotate * rule.localOffset) * scale;
		tracked.worldHalfU = (root->world.rotate * rule.axisU) * (rule.halfWidth * scale);
		tracked.worldHalfV = (root->world.rotate * rule.axisV) * (rule.halfHeight * scale);
		tracked.color = rule.color;
		tracked.intensity = rule.intensity;
		tracked.maxDistance = std::clamp(rule.maxDistance * std::sqrt(scale), 64.0f, 4096.0f);
		tracked.tubeRadius = rule.tubeRadius * scale;
		tracked.type = rule.shape;
		tracked.flags = rule.twoSided ? AREA_LIGHT_FLAG_TWO_SIDED : 0u;
		tracked.flicker = rule.flicker;
		tracked.flickerPhase = static_cast<float>(tracked.refID & 0xFFFFu) * 0.0173f;
		tracked.timeMode = rule.timeMode;
		tracked.boundingRadius = std::max(rule.halfWidth, rule.halfHeight) * scale + tracked.maxDistance;

		trackedAreaLights.push_back(tracked);
		return RE::BSContainer::ForEachResult::kContinue;
	});

	areaLightLastScanPos = player->GetPosition();
	areaLightLastCell = tes->interiorCell ? tes->interiorCell : player->GetParentCell();
	areaLightScanFrame = globals::state->frameCount;
	areaLightCatalogDirty = false;
}

void LightLimitFix::UpdateAreaLights()
{
	activeAreaLightCount = 0;
	decorativeEffectsMask = 0;

	if (!areaLights || !areaLightCB)
		return;

	const float globalIntensity = SanitizeFloat(settings.LTCAreaLightIntensity, 0.0f, 3.0f, 1.0f);
	const bool switching = nativeMode != settings.EnableNativeEmitters || preservePlacedLighting != settings.PreservePlacedLighting;
	nativeMode = settings.EnableNativeEmitters;
	preservePlacedLighting = settings.PreservePlacedLighting;
	const bool noRules = nativeMode ? areaLightCatalog.nativeRules.empty() : areaLightCatalog.rules.empty();
	const bool inactive = !settings.EnableLTCAreaLights || !HasLTCLuts() || globalIntensity <= 1e-4f || noRules || globals::state->isLoadingMenuOpen;
	const bool newGame = areaLightResetPending.exchange(false, std::memory_order_acq_rel);
	if (switching || inactive || newGame) {
		trackedAreaLights.clear();
		nativeEmitters.clear();
		nativePanes.clear();
		nativeRoomCount = nativeMergedCount = nativeBulbCount = 0;
		nativeSummaryCell = 0;
		nativeSummaryDeadline = 0.0f;
		areaLightLastCell = nullptr;
		areaLightBaseCache.clear();
		areaLightCatalogDirty = true;
	}
	if (inactive) {
		AreaLightCB cb{};
		areaLightCB->Update(cb);
		return;
	}

	auto* tes = RE::TES::GetSingleton();
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!tes || !player) {
		trackedAreaLights.clear();
		nativeEmitters.clear();
		nativePanes.clear();
		areaLightCatalogDirty = true;
		AreaLightCB cb{};
		areaLightCB->Update(cb);
		return;
	}

	const uint32_t frame = globals::state->frameCount;
	auto* currentCell = tes->interiorCell ? tes->interiorCell : player->GetParentCell();
	const float maxScanDist = SanitizeFloat(settings.LTCAreaLightMaxDistance, 512.0f, 6144.0f, 3072.0f);
	const float movedSq = player->GetPosition().GetSquaredDistance(areaLightLastScanPos);
	if (areaLightCatalogDirty || nativePlacementDirty || currentCell != areaLightLastCell ||
		frame - areaLightScanFrame >= AREA_LIGHT_SCAN_INTERVAL ||
		movedSq > AREA_LIGHT_RESCAN_DISTANCE * AREA_LIGHT_RESCAN_DISTANCE) {
		ScanActiveCellAreaLights();
		nativePlacementDirty = false;
	}

	if (nativeMode) {
		if (tes->interiorCell)
			decorativeEffectsMask = LLFInteriorEffects::Mask(settings.HideInteriorGlows, settings.HideInteriorLowMist, settings.HideInteriorBeams);
		if (settings.HideEmbersGlow)
			decorativeEffectsMask |= LLFInteriorEffects::FireDisc;
		UpdateNativeAreaLights(tes->interiorCell != nullptr, maxScanDist, globalIntensity);
		return;
	}

	if (trackedAreaLights.empty()) {
		AreaLightCB cb{};
		areaLightCB->Update(cb);
		return;
	}

	const auto* camera = RE::Main::WorldRootCamera();
	RE::NiFrustumPlanes viewFrustum{};
	if (camera)
		Util::ComputeFrustumPlanes(viewFrustum, camera->GetRuntimeData2().viewFrustum, camera->world);

	const float hour = RE::Calendar::GetSingleton() ? RE::Calendar::GetSingleton()->GetHour() : 12.0f;
	const bool interior = Util::IsInterior();
	const float timer = globals::state->timer;

	struct CandidateAreaLight
	{
		AreaLightData data;
		float distSq;
	};
	static eastl::vector<CandidateAreaLight> candidates;
	candidates.clear();
	candidates.reserve(std::min<size_t>(trackedAreaLights.size(), MAX_AREA_LIGHTS * 2));

	auto& linearLighting = globals::features::linearLighting;

	for (const auto& tracked : trackedAreaLights) {
		const float timeWeight = ComputeAreaLightTimeFactor(tracked.timeMode, hour, interior);
		if (timeWeight <= 1e-4f)
			continue;

		const RE::NiPoint3 relCenter = tracked.worldCenter - eyePositionCached;
		const float distSq = relCenter.x * relCenter.x + relCenter.y * relCenter.y + relCenter.z * relCenter.z;
		const float cullRadius = maxScanDist + tracked.boundingRadius;
		if (distSq > cullRadius * cullRadius)
			continue;

		if (camera && !Util::IsSphereInFrustum(viewFrustum, tracked.worldCenter, tracked.boundingRadius))
			continue;

		float flickerMod = 1.0f;
		if (tracked.flicker > 0.0f) {
			const float wave = 0.6f * std::sin(timer * 6.3f + tracked.flickerPhase) +
			                   0.4f * std::sin(timer * 14.1f + tracked.flickerPhase * 2.13f);
			flickerMod = std::max(0.25f, 1.0f + tracked.flicker * wave);
		}

		const float totalIntensity = tracked.intensity * timeWeight * flickerMod;
		if (totalIntensity <= 1e-4f)
			continue;

		float linearRgb[3]{ tracked.color.x, tracked.color.y, tracked.color.z };
		Util::ColorSpace::SRGBToLinear(linearRgb);
		if (linearLighting.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(linearRgb);
		float3 lightColor{ linearRgb[0], linearRgb[1], linearRgb[2] };
		Util::ApplyPointLightOverride(lightColor);
		lightColor *= totalIntensity;

		AreaLightData gpu{};
		gpu.centerWS = { relCenter.x, relCenter.y, relCenter.z };
		gpu.maxDistance = tracked.maxDistance;
		gpu.color = lightColor;
		gpu.tubeRadius = tracked.tubeRadius;
		gpu.halfExtentU = { tracked.worldHalfU.x, tracked.worldHalfU.y, tracked.worldHalfU.z };
		gpu.type = tracked.type;
		gpu.halfExtentV = { tracked.worldHalfV.x, tracked.worldHalfV.y, tracked.worldHalfV.z };
		gpu.flags = tracked.flags;

		candidates.push_back({ gpu, distSq });
	}

	if (candidates.size() > MAX_AREA_LIGHTS) {
		std::partial_sort(candidates.begin(), candidates.begin() + MAX_AREA_LIGHTS, candidates.end(),
			[](const CandidateAreaLight& a_lhs, const CandidateAreaLight& a_rhs) {
				return a_lhs.distSq < a_rhs.distSq;
			});
		candidates.resize(MAX_AREA_LIGHTS);
	}

	static eastl::vector<AreaLightData> uploadBuffer;
	uploadBuffer.clear();
	uploadBuffer.reserve(candidates.size());
	for (const auto& c : candidates)
		uploadBuffer.push_back(c.data);

	AreaLightCB cb{};
	cb.LTCAreaLightIntensity = globalIntensity;
	UploadAreaLights(cb, { uploadBuffer.data(), uploadBuffer.size() });
}

void LightLimitFix::UploadAreaLights(AreaLightCB& a_cb, std::span<const AreaLightData> a_lights)
{
	activeAreaLightCount = static_cast<uint32_t>(std::min<size_t>(a_lights.size(), MAX_AREA_LIGHTS));
	if (activeAreaLightCount > 0) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		DX::ThrowIfFailed(globals::d3d::context->Map(areaLights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		const size_t bytes = sizeof(AreaLightData) * activeAreaLightCount;
		memcpy_s(mapped.pData, sizeof(AreaLightData) * MAX_AREA_LIGHTS, a_lights.data(), bytes);
		globals::d3d::context->Unmap(areaLights->resource.get(), 0);
	}

	a_cb.AreaLightCount = activeAreaLightCount;
	a_cb.EnableLTCAreaLights = activeAreaLightCount > 0 ? 1u : 0u;
	areaLightCB->Update(a_cb);
}

LightLimitFix::VertexColorCacheEntry LightLimitFix::GetParticleLightConfig(RE::BSRenderPass* a_pass)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return {};

	if (!settings.EnableParticleLights)
		return {};

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty || shaderProperty->lightData)
		return {};

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return {};

	auto parent = a_pass->geometry->parent;
	if (!parent || parent->GetRTTI() != globals::rtti::NiBillboardNodeRTTI.get())
		return {};

	auto* node = a_pass->geometry;
	auto& linearLighting = globals::features::linearLighting;
	const bool colorManagementEnabled = linearLighting.IsLinearLightingActive();
	const bool acesCgEnabled = colorManagementEnabled && linearLighting.IsACEScgActive();

	{
		std::shared_lock lock{ particleLightsMutex };
		auto it = vertexColorCache.find(node);
		if (it != vertexColorCache.end() &&
			(!it->second.valid || (it->second.colorManagementEnabled == colorManagementEnabled && it->second.acescgEnabled == acesCgEnabled))) {
			return it->second;
		}
	}

	auto cacheInvalid = [&](RE::BSGeometry* a_node) {
		VertexColorCacheEntry invalid{};
		invalid.valid = false;
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[a_node] = invalid;
		return invalid;
	};

	if (material->sourceTexturePath.empty())
		return cacheInvalid(node);

	auto textureName = GetLowercaseStem(material->sourceTexturePath.c_str());
	if (!textureName)
		return cacheInvalid(node);

	auto& configs = particleLightConfigs.configs;
	auto configIt = configs.find(*textureName);
	if (configIt == configs.end())
		return cacheInvalid(node);

	ParticleLightConfig config = configIt->second;

	VertexColorCacheEntry entry{};
	entry.valid = true;
	entry.colorManagementEnabled = colorManagementEnabled;
	entry.acescgEnabled = acesCgEnabled;
	entry.config = config;
	entry.baseColor = { 1, 1, 1, 1 };
	if (auto rendererData = a_pass->geometry->GetGeometryRuntimeData().rendererData) {
		if (auto triShape = a_pass->geometry->AsTriShape()) {
			const std::uint32_t vertexSize = rendererData->vertexDesc.GetSize();
			if (rendererData->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_COLORS) && rendererData->rawVertexData && vertexSize > 0u) {
				const std::uint32_t offset = rendererData->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_COLOR);
				const std::uint32_t vertexCount = static_cast<std::uint32_t>(triShape->GetTrishapeRuntimeData().vertexCount);

				RE::NiColorA weightedVC{};
				if (TryGetAlphaWeightedVertexColor(rendererData->rawVertexData, vertexSize, offset, vertexCount, weightedVC)) {
					entry.baseColor.red *= weightedVC.red;
					entry.baseColor.green *= weightedVC.green;
					entry.baseColor.blue *= weightedVC.blue;
					if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexAlpha))
						entry.baseColor.alpha *= weightedVC.alpha;
				}
			}
		}
	}

	{
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[node] = entry;
	}
	return entry;
}

bool LightLimitFix::QueueParticleLight(RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return false;

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty)
		return false;

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return false;

	RE::NiColorA color = a_reference.baseColor;
	auto materialColor = globals::features::linearLighting.SRGBToWorking({ material->baseColor.red, material->baseColor.green, material->baseColor.blue });
	color.red *= materialColor.red * material->baseColorScale;
	color.green *= materialColor.green * material->baseColorScale;
	color.blue *= materialColor.blue * material->baseColorScale;

	if (auto emittance = shaderProperty->emittanceColor) {
		auto emittanceColor = globals::features::linearLighting.SRGBToWorking(*emittance);
		color.red *= emittanceColor.red;
		color.green *= emittanceColor.green;
		color.blue *= emittanceColor.blue;
	}

	ResolvedParticleLight resolved;
	resolved.position = a_pass->geometry->world.translate;
	resolved.color = color;
	resolved.radius = a_pass->geometry->worldBound.radius;

	std::unique_lock lock{ particleLightsMutex };
	queuedParticleLights.push_back(resolved);

	return true;
}

bool LightLimitFix::CheckParticleLights(RE::BSRenderPass* a_pass, uint32_t)
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!settings.EnableParticleLights || !a_pass || !a_pass->geometry || !a_pass->shaderProperty ||
		!a_pass->shaderProperty->flags.all(Flag::kSoftEffect, Flag::kZBufferTest))
		return true;

	return CheckParticleLightPass(a_pass);
}

bool LightLimitFix::CheckParticleLightPass(RE::BSRenderPass* a_pass)
{
	auto* alphaProperty = static_cast<RE::NiAlphaProperty*>(a_pass->geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (!alphaProperty || alphaProperty->alphaFlags != 4109)
		return true;

	auto reference = GetParticleLightConfig(a_pass);
	if (reference.valid) {
		if (QueueParticleLight(a_pass, reference))
			return !(settings.EnableParticleLightsCulling && reference.config.cull);
	}
	return true;
}

void LightLimitFix::AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData)
{
	particleLightCount = 0;
	if (!settings.EnableParticleLights)
		return;

	std::unique_lock lock{ particleLightsMutex };

	currentParticleLights.clear();
	std::swap(currentParticleLights, queuedParticleLights);

	for (const auto& pl : currentParticleLights) {
		if (a_lightsData.size() >= MAX_LIGHTS)
			break;

		LightData light{};
		constexpr float invPI = 1.f / std::numbers::pi_v<float>;
		light.color.x = pl.color.red;
		light.color.y = pl.color.green;
		light.color.z = pl.color.blue;

		Util::ApplyPointLightOverride(light.color);

		light.color *= invPI * pl.color.alpha;

		light.radius = pl.radius * 0.5f;

		light.lightFlags.set(LightFlags::Simple);
		SetLightPosition(light, pl.position);

		float distance = (light.positionWS.data.x * light.positionWS.data.x) +
		                 (light.positionWS.data.y * light.positionWS.data.y) +
		                 (light.positionWS.data.z * light.positionWS.data.z) -
		                 (light.radius * light.radius);

		light.fade = GetLightLODDimmer(distance);
		if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
			light.invRadius = 1.f / light.radius;
			a_lightsData.push_back(light);
			particleLightCount++;
		}
	}
}

namespace
{
	using EffectFlags = SIE::ShaderCache::EffectShaderFlags;
	static_assert(LLFEffectPass::Particles == static_cast<uint32_t>(EffectFlags::Particles));
	static_assert(LLFEffectPass::Membrane == static_cast<uint32_t>(EffectFlags::Membrane));
	static_assert(LLFEffectPass::Lighting == static_cast<uint32_t>(EffectFlags::Lighting));

	// A queued effect pass can outlive a scene light during cell changes. The game's
	// BSEffectShader reads NiLight::fade before our upload hook. Drop only this draw.
	[[msvc::noinline]] bool SkipDetachedEffectPass(const RE::BSRenderPass* a_pass, uint32_t a_technique)
	{
		if (!a_pass || !a_pass->shader || a_pass->shader->shaderType.get() != RE::BSShader::Type::Effect)
			return false;
		if (!a_pass->sceneLights || !a_pass->numLights)
			return false;
		auto* accumulator = *globals::game::currentAccumulator.get();
		auto* scene = accumulator ? accumulator->GetRuntimeData().activeShadowSceneNode : nullptr;
		// Use the owning scene arrays, never fields on the queued pointer,
		// to recognize a retired world light. Menu scenes have private lights.
		const auto ownsLight = [&](RE::BSLight* a_light) {
			if (!scene || !globals::game::smState || scene != globals::game::smState->shadowSceneNode[0])
				return true;
			const auto& data = scene->GetRuntimeData();
			const auto matches = [a_light](const auto& entry) { return entry.get() == a_light; };
			return std::ranges::any_of(data.activeLights, matches) || std::ranges::any_of(data.activeShadowLights, matches);
		};
		const int slot = LLFEffectPass::DetachedLightSlot(a_pass->sceneLights, a_pass->numLights, ownsLight);
		if (slot < 0)
			return false;

		static std::atomic_uint32_t skipped{ 0 };
		const auto total = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
		if (std::has_single_bit(total))
			logger::warn("[LLF] Skipped lit effect pass with stale scene light (technique 0x{:08X}, slot {}, light count {}, total {})",
				a_technique, slot, a_pass->numLights, total);
		return true;
	}
}

template <int N>
void LightLimitFix::Hooks::BSBatchRenderer_RenderPassImmediately<N>::thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
{
	if (LLFEffectPass::UsesEffectLights(a_technique) && SkipDetachedEffectPass(a_pass, a_technique))
		return;

	auto& lights = globals::features::lightLimitFix;
	if (lights.CheckParticleLights(a_pass, a_technique)) {
		// Particle lights have already been queued. Omit only the decorative draw.
		if (lights.decorativeEffectsMask && a_pass && a_pass->shader &&
			a_pass->shader->shaderType.get() == RE::BSShader::Type::Effect && lights.HideDecorativeEffect(*a_pass))
			return;
		if (globals::features::sparseVolumetrics.loaded &&
			globals::features::sparseVolumetrics.ShouldSuppressEffectPass(a_pass))
			return;
		func(a_pass, a_technique, a_alphaTest, a_renderFlags);
	}
}

void LightLimitFix::Hooks::BSGeometry_Destroy::thunk(RE::BSGeometry* This)
{
	{
		std::unique_lock lock{ globals::features::lightLimitFix.particleLightsMutex };
		globals::features::lightLimitFix.vertexColorCache.erase(This);
	}
	func(This);
}

namespace
{
	struct LocalShadowRenderInfo
	{
		uint32_t engineSlice = UINT32_MAX;
		uint32_t maskIndex = LightLimitFix::NO_SHADOW_MASK_INDEX;
		int32_t renderTarget = -1;
		float biasScale = 0.0f;
		DirectX::XMFLOAT4X4 lightTransform{};
	};

	/** @brief Typeless parent of a cache format, which is always R16_UNORM or R32_FLOAT. */
	DXGI_FORMAT GetTypelessCacheFormat(DXGI_FORMAT a_cacheFormat)
	{
		assert(a_cacheFormat == DXGI_FORMAT_R16_UNORM || a_cacheFormat == DXGI_FORMAT_R32_FLOAT);
		return a_cacheFormat == DXGI_FORMAT_R16_UNORM ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
	}

	bool ReadLocalShadowRenderInfo(RE::BSShadowLight* a_light, LocalShadowRenderInfo& a_info)
	{
		auto& runtimeData = a_light->GetRuntimeData();
		if (runtimeData.shadowmapDescriptors.empty())
			return false;
		auto& descriptor = runtimeData.shadowmapDescriptors[0];
		a_info.engineSlice = descriptor.shadowmapIndex;
		a_info.renderTarget = static_cast<int32_t>(descriptor.renderTarget);
		a_info.maskIndex = runtimeData.maskIndex;
		a_info.biasScale = runtimeData.shadowBiasScale;
		static_assert(sizeof(a_info.lightTransform) == sizeof(descriptor.lightTransform));
		std::memcpy(&a_info.lightTransform, &descriptor.lightTransform, sizeof(a_info.lightTransform));
		return true;
	}
}

uint32_t LightLimitFix::GetShadowMaskIndex(RE::BSShadowLight* a_shadowLight)
{
	return a_shadowLight ? a_shadowLight->GetRuntimeData().maskIndex : NO_SHADOW_MASK_INDEX;
}

float LightLimitFix::GetLightLODDimmer(float a_distanceSquared)
{
	static float& lightFadeStart = *reinterpret_cast<float*>(REL::RelocationID(527668, 414582).address());
	static float& lightFadeEnd = *reinterpret_cast<float*>(REL::RelocationID(527669, 414583).address());

	if (a_distanceSquared < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
		return 1.0f;
	return a_distanceSquared <= lightFadeEnd ? 1.0f - (a_distanceSquared - lightFadeStart) / (lightFadeEnd - lightFadeStart) : 0.0f;
}

bool LightLimitFix::IsShadowMapRendered(RE::ShadowSceneNode* a_shadowSceneNode, RE::BSShadowLight* a_shadowLight)
{
	if (GetShadowMaskIndex(a_shadowLight) >= SHADOW_MASK_CHANNEL_COUNT)
		return false;
	// RemoveLight nulls a light's accumulator entries without resetting maskIndex, so a re-added light keeps a stale channel.
	const auto& accumulated = a_shadowSceneNode->GetRuntimeData().shadowLightsAccum;
	return std::find(accumulated.begin(), accumulated.end(), a_shadowLight) != accumulated.end();
}

void LightLimitFix::TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight)
{
	const auto maskIndex = GetShadowMaskIndex(a_shadowLight);
	if (maskIndex < SHADOW_MASK_CHANNEL_COUNT) {
		a_light.shadowMaskIndex = maskIndex;
		a_light.lightFlags.set(LightFlags::Shadow);
	}
}

LightLimitFix::LocalShadowCaster* LightLimitFix::FindLocalShadowCaster(RE::BSShadowLight* a_light)
{
	if (auto it = localShadowCasterLookup.find(a_light); it != localShadowCasterLookup.end() && it->second < localShadowCasters.size())
		return &localShadowCasters[it->second];
	return nullptr;
}

uint32_t LightLimitFix::GetEngineLocalShadowBudget()
{
	static const auto& sunShadowSkipped = *reinterpret_cast<const uint8_t*>(REL::RelocationID(528095, 415040).address());
	return sunShadowSkipped ? SHADOW_MASK_CHANNEL_COUNT : SHADOW_MASK_CHANNEL_COUNT - 1;
}

void LightLimitFix::ScheduleLocalShadowCasters()
{
	localShadowAllowed.clear();
	localShadowSelecting = false;

	if (!loaded)
		return;

	if (!IsLocalShadowCacheActive())
		return;

	auto smState = globals::game::smState;
	if (!smState)
		return;
	auto shadowSceneNode = smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;

	ZoneScoped;

	localShadowFrame++;
	const uint32_t frame = localShadowFrame;

	if (frame == 1) {
		auto eyePosition = globals::game::frameBufferCached.GetCameraPosAdjust();
		localShadowCameraPosition = { eyePosition.x, eyePosition.y, eyePosition.z };
	}

	localShadowActors.clear();
	localShadowActorHistoryNext.clear();
	auto addActor = [&](RE::Actor* a_actor) {
		if (!a_actor || !a_actor->Get3D())
			return;
		const auto formID = a_actor->GetFormID();
		const auto position = a_actor->GetPosition();
		float speed = 0.0f;
		if (auto it = localShadowActorHistory.find(formID); it != localShadowActorHistory.end())
			speed = std::min(it->second.GetDistance(position), LOCAL_SHADOW_ACTOR_MAX_SPEED);
		localShadowActorHistoryNext.insert_or_assign(formID, position);
		if (a_actor->IsDead() && speed < LOCAL_SHADOW_ACTOR_REST_SPEED)
			return;
		localShadowActors.push_back({ position, speed });
	};
	addActor(RE::PlayerCharacter::GetSingleton());
	if (auto processLists = RE::ProcessLists::GetSingleton()) {
		for (auto& handle : processLists->highActorHandles) {
			if (auto actor = handle.get())
				addActor(actor.get());
		}
	}
	std::swap(localShadowActorHistory, localShadowActorHistoryNext);

	const auto* camera = RE::Main::WorldRootCamera();
	RE::NiFrustumPlanes viewFrustum{};
	if (camera)
		Util::ComputeFrustumPlanes(viewFrustum, camera->GetRuntimeData2().viewFrustum, camera->world);

	for (auto& entry : shadowSceneNode->GetRuntimeData().activeShadowLights) {
		auto light = entry.get();
		if (!light)
			continue;
		auto niLight = light->light.get();
		if (!niLight)
			continue;

		LocalShadowCaster* caster = FindLocalShadowCaster(light);
		if (!caster) {
			localShadowCasterLookup[light] = static_cast<uint32_t>(localShadowCasters.size());
			caster = &localShadowCasters.emplace_back();
			caster->light = light;
		}

		const float teleportDistance = std::max(LOCAL_SHADOW_TELEPORT_DISTANCE, niLight->GetLightRuntimeData().radius.x * LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION);
		const bool teleported = caster->lastRenderedFrame != 0 &&
		                        caster->renderedPosition.GetSquaredDistance(niLight->world.translate) > teleportDistance * teleportDistance;
		if (caster->niLight != niLight || teleported) {
			const int32_t slice = caster->slice;
			*caster = LocalShadowCaster{};
			caster->light = light;
			caster->slice = slice;
		}
		caster->niLight = niLight;

		caster->lastSeenFrame = frame;
		caster->position = niLight->world.translate;
		caster->rotation = niLight->world.rotate;
		caster->radius = niLight->GetLightRuntimeData().radius.x;
		caster->hidden = niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden);
		if (!camera || Util::IsSphereInFrustum(viewFrustum, caster->position, caster->radius))
			caster->lastOnScreenFrame = frame;

		caster->dynamic = false;
		caster->actorImportance = 0.0f;
		caster->actorSpeed = 0.0f;
		const float radiusSquared = std::max(caster->radius * caster->radius, 1.0f);
		const float actorRange = caster->radius + LOCAL_SHADOW_ACTOR_EXTENT;
		const float actorRangeSquared = actorRange * actorRange;
		for (const auto& actor : localShadowActors) {
			const float distanceSquared = actor.position.GetSquaredDistance(caster->position);
			if (distanceSquared >= actorRangeSquared)
				continue;
			caster->dynamic = true;
			caster->actorSpeed = std::max(caster->actorSpeed, actor.speed);
			const float falloff = std::clamp(1.0f - distanceSquared / radiusSquared, 0.0f, 1.0f);
			const float proximity = LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE / std::max(actor.position.GetDistance(localShadowCameraPosition), LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE);
			caster->actorImportance = std::max(caster->actorImportance, std::lerp(LOCAL_SHADOW_ACTOR_EDGE_WEIGHT, 1.0f, falloff) * proximity);
		}
	}

	for (size_t i = 0; i < localShadowCasters.size();) {
		auto& caster = localShadowCasters[i];
		if (caster.lastSeenFrame == frame) {
			i++;
			continue;
		}
		if (caster.slice >= 0 && static_cast<size_t>(caster.slice) < localShadowSliceOwner.size())
			localShadowSliceOwner[caster.slice] = nullptr;
		localShadowCasterLookup.erase(caster.light);
		if (i + 1 < localShadowCasters.size()) {
			caster = std::move(localShadowCasters.back());
			localShadowCasterLookup[caster.light] = static_cast<uint32_t>(i);
		}
		localShadowCasters.pop_back();
	}

	localShadowStatTracked = static_cast<uint32_t>(localShadowCasters.size());

	const bool limitAdmission = !localShadowSliceOwner.empty();
	size_t admissionBudget = 0;
	bool hasFreeSlice = false;
	for (auto owner : localShadowSliceOwner) {
		auto* ownerCaster = owner ? FindLocalShadowCaster(owner) : nullptr;
		hasFreeSlice |= !ownerCaster;
		if (IsLocalShadowSliceReclaimable(ownerCaster, frame))
			admissionBudget++;
	}

	auto byScore = [&](uint32_t a_lhs, uint32_t a_rhs) {
		const auto& lhs = localShadowCasters[a_lhs];
		const auto& rhs = localShadowCasters[a_rhs];
		if (!settings.EnableNativeEmitters || lhs.score != rhs.score)
			return lhs.score > rhs.score;
		// Saturated importance is common near indoor lights. Resolve ties without depending on the
		// order in which the engine visited rooms or compacted its light list this frame.
		if ((lhs.slice >= 0) != (rhs.slice >= 0))
			return lhs.slice >= 0;
		if (lhs.lastRenderedFrame != rhs.lastRenderedFrame)
			return lhs.lastRenderedFrame < rhs.lastRenderedFrame;
		return std::less<RE::BSShadowLight*>{}(lhs.light, rhs.light);
	};

	static eastl::vector<uint32_t> order;
	static eastl::vector<uint32_t> newcomers;
	order.clear();
	newcomers.clear();
	bool needsSweep = false;
	for (uint32_t i = 0; i < localShadowCasters.size(); i++) {
		auto& caster = localShadowCasters[i];
		caster.score = -1.0f;
		caster.importance = caster.radius / std::max(caster.position.GetDistance(localShadowCameraPosition), caster.radius);
		if (caster.hidden || caster.radius <= 0.0f)
			continue;
		if (caster.lastEvaluatedFrame == 0 || frame - caster.lastEvaluatedFrame > LOCAL_SHADOW_SWEEP_INTERVAL)
			needsSweep = true;
		if (!IsLocalShadowCasterInView(caster, frame))
			continue;

		const bool everRendered = caster.slice >= 0 && caster.lastRenderedFrame != 0;
		const bool onScreen = IsLocalShadowCasterOnScreen(caster, frame);
		// Off-screen casters only pre-warm free slices; cached ones refresh once they are back on screen.
		if (!onScreen && (everRendered || !hasFreeSlice))
			continue;
		const float staleness = everRendered ? static_cast<float>(frame - caster.lastRenderedFrame) : 0.0f;
		const float importance = caster.importance;
		const float moveThreshold = std::max(LOCAL_SHADOW_MOVE_THRESHOLD, caster.radius * LOCAL_SHADOW_MOVE_RADIUS_FRACTION);
		float axisDelta = 0.0f;
		for (uint32_t row = 0; row < 3; row++)
			for (uint32_t column = 0; column < 3; column++)
				axisDelta = std::max(axisDelta, std::abs(caster.rotation.entry[row][column] - caster.renderedRotation.entry[row][column]));
		const bool moved = everRendered &&
		                   (caster.position.GetSquaredDistance(caster.renderedPosition) > moveThreshold * moveThreshold ||
							   caster.radius * axisDelta > moveThreshold);

		if (frame < caster.rejectUntilFrame && !(moved && caster.rejectStreak <= 1))
			continue;

		if (!everRendered) {
			caster.score = (onScreen ? LOCAL_SHADOW_NEWCOMER_SCORE : 0.0f) + importance;
			newcomers.push_back(i);
			continue;
		}
		if (!moved && (fixtureScene || placedScene) && LLFCommon::RuntimeLightDataExt::Get(caster.niLight)->flags.any(LightFlags::NativeFixture) &&
			RoomLighting::ReuseDepth(globals::state->timer - caster.lastRenderedTime, frame - caster.lastRenderedFrame, caster.dynamic, caster.actorSpeed))
			continue;
		if (moved) {
			caster.score = LOCAL_SHADOW_MOVED_SCORE + importance;
		} else if (caster.dynamic) {
			const float sticky = staleness <= 1.0f ? LOCAL_SHADOW_ACTOR_STICKY_BONUS : 0.0f;
			caster.score = LOCAL_SHADOW_ACTOR_SCORE + caster.actorImportance * (1.0f + LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT * staleness + sticky);
		} else {
			const float urgency = LOCAL_SHADOW_AGE_URGENCY * staleness * (LOCAL_SHADOW_STATIC_IMPORTANCE_BASE + importance);
			caster.score = LOCAL_SHADOW_ACTOR_SCORE * urgency / (urgency + LOCAL_SHADOW_ACTOR_SCORE);
		}
		order.push_back(i);
	}

	if (limitAdmission && newcomers.size() > admissionBudget) {
		std::sort(newcomers.begin(), newcomers.end(), byScore);
		const bool staticOwner = std::any_of(localShadowSliceOwner.begin(), localShadowSliceOwner.end(), [&](RE::BSShadowLight* a_owner) {
			auto* ownerCaster = a_owner ? FindLocalShadowCaster(a_owner) : nullptr;
			return ownerCaster && !ownerCaster->dynamic;
		});
		auto preempt = std::find_if(newcomers.begin() + admissionBudget, newcomers.end(), [&](uint32_t a_index) {
			return localShadowCasters[a_index].dynamic && IsLocalShadowCasterOnScreen(localShadowCasters[a_index], frame);
		});
		const bool canPreempt = staticOwner && preempt != newcomers.end();
		if (canPreempt)
			std::swap(newcomers[admissionBudget], *preempt);
		newcomers.resize(admissionBudget + (canPreempt ? 1 : 0));
	}
	order.insert(order.end(), newcomers.begin(), newcomers.end());

	localShadowEngineBudget = GetEngineLocalShadowBudget();
	size_t engineCapacity = localShadowEngineBudget;
	// The engine stops evaluating lights once its budget fills, so a sweep leaves one channel free to reach every light.
	if (needsSweep && order.size() >= engineCapacity && engineCapacity > 1)
		engineCapacity--;
	const size_t allowedCount = std::min<size_t>(order.size(), engineCapacity);
	std::partial_sort(order.begin(), order.begin() + allowedCount, order.end(), byScore);

	if (allowedCount > 1 && order.size() > allowedCount) {
		bool staticAllowed = false;
		for (size_t i = 0; i < allowedCount && !staticAllowed; i++)
			staticAllowed = localShadowCasters[order[i]].score < LOCAL_SHADOW_ACTOR_SCORE;

		auto& lastAllowed = localShadowCasters[order[allowedCount - 1]];
		if (!staticAllowed && lastAllowed.score < LOCAL_SHADOW_MOVED_SCORE) {
			size_t best = order.size();
			uint32_t bestStaleness = LOCAL_SHADOW_STATIC_STARVE_FRAMES - 1;
			for (size_t i = allowedCount; i < order.size(); i++) {
				const auto& caster = localShadowCasters[order[i]];
				if (caster.score >= LOCAL_SHADOW_ACTOR_SCORE || caster.lastRenderedFrame == 0)
					continue;
				const uint32_t staleness = frame - caster.lastRenderedFrame;
				if (staleness > bestStaleness) {
					bestStaleness = staleness;
					best = i;
				}
			}
			if (best != order.size())
				std::swap(order[allowedCount - 1], order[best]);
		}
	}

	for (size_t i = 0; i < allowedCount; i++)
		localShadowAllowed.push_back(localShadowCasters[order[i]].light);

	localShadowSelecting = true;
}

bool LightLimitFix::FilterLocalShadowCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result)
{
	if (!localShadowSelecting || !a_light)
		return a_result;

	if (a_camera)
		localShadowCameraPosition = a_camera->world.translate;

	auto* caster = FindLocalShadowCaster(a_light);
	if (!caster)
		return a_result;

	caster->lastEvaluatedFrame = localShadowFrame;
	if (a_result)
		caster->lastEligibleFrame = localShadowFrame;

	if (!a_result)
		return false;

	for (auto allowed : localShadowAllowed) {
		if (allowed == a_light)
			return true;
	}
	return false;
}

void LightLimitFix::ReleaseLocalShadowResources()
{
	if (localShadowCache || localShadowBuffer) {
		ID3D11ShaderResourceView* nullViews[2] = {};
		globals::d3d::context->PSSetShaderResources(102, ARRAYSIZE(nullViews), nullViews);
	}
	localShadowCache = nullptr;
	localShadowBuffer = nullptr;
	localShadowCacheSlots = 0;
	localShadowRequestedSlots = 0;
	localShadowCacheResolution = 0;
	localShadowEngineResolution = 0;
	localShadowCacheFormat = DXGI_FORMAT_UNKNOWN;
	localShadowSliceOwner.clear();
	for (auto& caster : localShadowCasters) {
		caster.slice = -1;
		caster.lastRenderedFrame = 0;
	}
}

void LightLimitFix::EnsureLocalShadowResources(ID3D11Texture2D* a_engineShadowMaps)
{
	D3D11_TEXTURE2D_DESC engineDesc{};
	a_engineShadowMaps->GetDesc(&engineDesc);

	const uint32_t engineResolution = std::max(engineDesc.Width, 1u);
	const uint32_t requestedResolution = settings.LocalShadowResolution == 0 ? engineResolution : std::max(settings.LocalShadowResolution, LOCAL_SHADOW_MIN_RESOLUTION);
	uint32_t cacheResolution = std::min(requestedResolution, engineResolution);
	// LocalShadowCopyCS tree-reduces, so the downsample ratio must be a power of two.
	if (engineResolution % cacheResolution != 0 || !std::has_single_bit(engineResolution / cacheResolution))
		cacheResolution = engineResolution;
	const uint32_t requestedSlots = std::clamp(settings.LocalShadowSlots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS);

	auto device = globals::d3d::device;

	DXGI_FORMAT cacheFormat = DXGI_FORMAT_R32_FLOAT;
	if (engineDesc.Format == DXGI_FORMAT_R16_TYPELESS || engineDesc.Format == DXGI_FORMAT_D16_UNORM || engineDesc.Format == DXGI_FORMAT_R16_UNORM) {
		UINT formatSupport = 0;
		if (SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R16_UNORM, &formatSupport)) && (formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW))
			cacheFormat = DXGI_FORMAT_R16_UNORM;
	}

	// A typed depth format (D16_UNORM, D32_FLOAT) cannot be copied into a color format, only its typeless parent can.
	localShadowDirectCopy = cacheResolution == engineResolution && engineDesc.Height == engineDesc.Width &&
	                        (engineDesc.Format == cacheFormat || engineDesc.Format == GetTypelessCacheFormat(cacheFormat));
	localShadowEngineMipLevels = std::max(engineDesc.MipLevels, 1u);
	localShadowEngineSlices = engineDesc.ArraySize;

	// Without LocalShadowCopyCS a downsampled cache can never be filled, so don't hold its memory
	if (!localShadowDirectCopy && !EnsureLocalShadowCopyShader()) {
		if (localShadowCache)
			ReleaseLocalShadowResources();
		return;
	}

	const uint32_t renderFrame = globals::state->frameCount;
	const bool retryDue = !localShadowCache && renderFrame - localShadowAllocFailedFrame >= LOCAL_SHADOW_ALLOC_RETRY_FRAMES;
	if (!retryDue && requestedSlots == localShadowRequestedSlots && cacheResolution == localShadowCacheResolution && engineResolution == localShadowEngineResolution && cacheFormat == localShadowCacheFormat)
		return;

	ReleaseLocalShadowResources();

	uint32_t slots = requestedSlots;

	D3D11_TEXTURE2D_DESC texDesc{};
	texDesc.Width = cacheResolution;
	texDesc.Height = cacheResolution;
	texDesc.MipLevels = 1;
	texDesc.Format = cacheFormat;
	texDesc.SampleDesc.Count = 1;
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	ID3D11Texture2D* cacheTexture = nullptr;
	while (true) {
		texDesc.ArraySize = slots;
		cacheTexture = nullptr;
		if (SUCCEEDED(device->CreateTexture2D(&texDesc, nullptr, &cacheTexture)) && cacheTexture)
			break;
		cacheTexture = nullptr;
		if (slots <= MIN_LOCAL_SHADOW_SLOTS)
			break;
		slots = std::max(slots / 2, MIN_LOCAL_SHADOW_SLOTS);
	}

	localShadowRequestedSlots = requestedSlots;
	localShadowCacheResolution = cacheResolution;
	localShadowEngineResolution = engineResolution;
	localShadowCacheFormat = cacheFormat;

	if (!cacheTexture) {
		localShadowAllocFailedFrame = renderFrame;
		logger::warn("[LLF] Local shadow cache: could not allocate {} slots at {}x{}; using the game's shadow masks instead", requestedSlots, cacheResolution, cacheResolution);
		return;
	}

	localShadowCache = eastl::make_unique<Texture2D>(cacheTexture, "LightLimitFix::LocalShadowCache");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = cacheFormat;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	srvDesc.Texture2DArray.MostDetailedMip = 0;
	srvDesc.Texture2DArray.MipLevels = 1;
	srvDesc.Texture2DArray.FirstArraySlice = 0;
	srvDesc.Texture2DArray.ArraySize = slots;
	localShadowCache->CreateSRV(srvDesc);

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = cacheFormat;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
	uavDesc.Texture2DArray.MipSlice = 0;
	uavDesc.Texture2DArray.FirstArraySlice = 0;
	uavDesc.Texture2DArray.ArraySize = slots;
	localShadowCache->CreateUAV(uavDesc);

	D3D11_BUFFER_DESC bufferDesc{};
	bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
	bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	bufferDesc.StructureByteStride = sizeof(LocalShadowData);
	bufferDesc.ByteWidth = slots * sizeof(LocalShadowData);

	D3D11_SHADER_RESOURCE_VIEW_DESC bufferSrvDesc{};
	bufferSrvDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	bufferSrvDesc.Buffer.FirstElement = 0;
	bufferSrvDesc.Buffer.NumElements = slots;

	localShadowBuffer = eastl::make_unique<Buffer>(bufferDesc, nullptr, "LightLimitFix::LocalShadowData");
	localShadowBuffer->CreateSRV(bufferSrvDesc);

	localShadowSliceOwner.assign(slots, nullptr);
	localShadowCacheSlots = slots;

	logger::info("[LLF] Local shadow cache: {} slots (requested {}) at {}x{} ({}), engine shadow maps {}x{} (format {}, {} slices), {}", slots, requestedSlots, cacheResolution, cacheResolution,
		cacheFormat == DXGI_FORMAT_R16_UNORM ? "R16_UNORM" : "R32_FLOAT", engineResolution, engineResolution, static_cast<uint32_t>(engineDesc.Format), engineDesc.ArraySize,
		localShadowDirectCopy ? "direct copy" : "compute copy");
}

bool LightLimitFix::IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame)
{
	return a_caster.lastEligibleFrame != 0 && a_frame - a_caster.lastEligibleFrame <= LOCAL_SHADOW_CAMERA_HOLD_FRAMES;
}

bool LightLimitFix::IsLocalShadowSliceReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame)
{
	if (!a_owner || a_owner->lastRenderedFrame == 0 || !IsLocalShadowCasterOnScreen(*a_owner, a_frame))
		return true;
	if (a_frame - a_owner->lastRenderedFrame < LOCAL_SHADOW_EVICT_AGE)
		return false;
	return !IsLocalShadowCasterInView(*a_owner, a_frame) || a_owner->hidden || a_owner->radius <= 0.0f || a_frame < a_owner->rejectUntilFrame;
}

int32_t LightLimitFix::AcquireLocalShadowSlice(RE::BSShadowLight* a_light, uint32_t a_frame)
{
	int32_t evictSlice = -1;
	uint32_t evictFrame = UINT32_MAX;
	for (size_t slice = 0; slice < localShadowSliceOwner.size(); slice++) {
		auto owner = localShadowSliceOwner[slice];
		auto* ownerCaster = owner ? FindLocalShadowCaster(owner) : nullptr;
		if (!ownerCaster) {
			localShadowSliceOwner[slice] = a_light;
			return static_cast<int32_t>(slice);
		}
		if (!IsLocalShadowSliceReclaimable(ownerCaster, a_frame))
			continue;
		if (ownerCaster->lastRenderedFrame < evictFrame) {
			evictFrame = ownerCaster->lastRenderedFrame;
			evictSlice = static_cast<int32_t>(slice);
		}
	}

	auto* acquirer = FindLocalShadowCaster(a_light);
	if (acquirer && !IsLocalShadowCasterOnScreen(*acquirer, a_frame))
		return -1;
	if (evictSlice < 0 && acquirer && acquirer->dynamic) {
		bool victimInView = true;
		float victimImportance = FLT_MAX;
		for (size_t slice = 0; slice < localShadowSliceOwner.size(); slice++) {
			auto* ownerCaster = FindLocalShadowCaster(localShadowSliceOwner[slice]);
			if (!ownerCaster || ownerCaster->dynamic || ownerCaster->lastRenderedFrame == a_frame)
				continue;
			const bool inView = IsLocalShadowCasterInView(*ownerCaster, a_frame);
			if (evictSlice < 0 || (victimInView && !inView) || (inView == victimInView && ownerCaster->importance < victimImportance)) {
				evictSlice = static_cast<int32_t>(slice);
				victimInView = inView;
				victimImportance = ownerCaster->importance;
			}
		}
	}

	if (evictSlice < 0)
		return -1;

	if (auto* evicted = FindLocalShadowCaster(localShadowSliceOwner[evictSlice])) {
		evicted->slice = -1;
		evicted->lastRenderedFrame = 0;
	}
	localShadowSliceOwner[evictSlice] = a_light;
	return evictSlice;
}

void LightLimitFix::CopyLocalShadowMaps()
{
	localShadowStatRendered = 0;
	localShadowStatCached = 0;

	auto smState = globals::game::smState;
	auto renderer = globals::game::renderer;
	if (!smState || !renderer)
		return;
	auto shadowSceneNode = smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;

	auto& depthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	if (!depthStencil.texture || !depthStencil.depthSRV)
		return;

	EnsureLocalShadowResources(depthStencil.texture);
	if (!localShadowCache || !localShadowBuffer || (!localShadowDirectCopy && (!localShadowCopyCS || !localShadowCopyCB)))
		return;

	auto context = globals::d3d::context;
	const uint32_t frame = localShadowFrame;
	auto& runtimeData = shadowSceneNode->GetRuntimeData();
	auto* sunLight = static_cast<RE::BSShadowLight*>(runtimeData.sunShadowDirLight);
	const uint32_t scale = std::max(localShadowEngineResolution / localShadowCacheResolution, 1u);
	assert(std::has_single_bit(scale));
	const uint32_t threadsPerTexel = std::min(scale, LOCAL_SHADOW_COPY_GROUP_SIZE);
	const uint32_t groups = (localShadowCacheResolution * threadsPerTexel + LOCAL_SHADOW_COPY_GROUP_SIZE - 1) / LOCAL_SHADOW_COPY_GROUP_SIZE;

	bool computeBound = false;
	static Util::OnceFlag loggedMapping;

	const uint32_t engineSliceCount = std::min(ENGINE_SHADOW_MAP_SLICES, localShadowEngineSlices);

	struct PendingLocalShadowCopy
	{
		RE::BSShadowLight* light;
		LocalShadowCaster* caster;
		LocalShadowRenderInfo info;
	};
	static eastl::vector<PendingLocalShadowCopy> pending;
	pending.clear();
	uint32_t sliceClaims[ENGINE_SHADOW_MAP_SLICES] = {};

	for (auto& entry : runtimeData.activeShadowLights) {
		auto* light = entry.get();
		if (!light || light == sunLight || !IsShadowMapRendered(shadowSceneNode, light))
			continue;

		auto* caster = FindLocalShadowCaster(light);
		if (!caster || caster->lastRenderedFrame == frame)
			continue;

		LocalShadowRenderInfo info{};
		if (!ReadLocalShadowRenderInfo(light, info))
			continue;

		if (info.renderTarget != static_cast<int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS))
			continue;

		if (info.engineSlice >= engineSliceCount) {
			static Util::FrameThrottle missingSliceLog{ LOCAL_SHADOW_LOG_INTERVAL_FRAMES };
			if (missingSliceLog.Ready(frame))
				logger::debug("[LLF] Shadow caster without a usable engine slice (shadowmapIndex {}, maskIndex {}, renderTarget {})", info.engineSlice, info.maskIndex, info.renderTarget);
			continue;
		}
		if (loggedMapping.First())
			logger::info("[LLF] Local shadow slice mapping: shadowmapIndex {}, maskIndex {}, renderTarget {}, parabolic {}, shadowMapCount {}", info.engineSlice, info.maskIndex, info.renderTarget, light->GetIsParabolicLight(), light->shadowMapCount);

		sliceClaims[info.engineSlice]++;
		pending.push_back({ light, caster, info });
	}

	for (auto& entry : pending) {
		auto* light = entry.light;
		auto* caster = entry.caster;
		const auto& info = entry.info;
		const uint32_t engineSlice = info.engineSlice;

		if (sliceClaims[engineSlice] > 1) {
			static Util::FrameThrottle collisionLog{ LOCAL_SHADOW_LOG_INTERVAL_FRAMES };
			if (collisionLog.Ready(frame))
				logger::debug("[LLF] Engine shadow slice {} claimed by {} casters this frame; skipping the copy", engineSlice, sliceClaims[engineSlice]);
			continue;
		}

		if (caster->slice < 0) {
			caster->slice = AcquireLocalShadowSlice(light, frame);
			if (caster->slice < 0) {
				caster->slotDeniedFrame = frame;
				continue;
			}
		}
		globals::profiler->BeginPass("LightLimitFix::LocalShadowCopy");
		if (localShadowDirectCopy) {
			context->CopySubresourceRegion(localShadowCache->resource.get(), D3D11CalcSubresource(0, static_cast<UINT>(caster->slice), 1), 0, 0, 0,
				depthStencil.texture, D3D11CalcSubresource(0, engineSlice, localShadowEngineMipLevels), nullptr);
		} else {
			if (!computeBound) {
				ID3D11ShaderResourceView* srv = depthStencil.depthSRV;
				ID3D11UnorderedAccessView* uav = localShadowCache->uav.get();
				ID3D11Buffer* buffer = localShadowCopyCB->CB();
				context->CSSetShaderResources(0, 1, &srv);
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->CSSetConstantBuffers(0, 1, &buffer);
				context->CSSetShader(localShadowCopyCS, nullptr, 0);
				computeBound = true;
			}

			LocalShadowCopyCB copyData{ engineSlice, static_cast<uint32_t>(caster->slice), scale, localShadowCacheResolution };
			localShadowCopyCB->Update(copyData);
			context->Dispatch(groups, groups, 1);
		}
		globals::profiler->EndPass();

		DirectX::XMMATRIX projection = DirectX::XMLoadFloat4x4(&info.lightTransform);
		DirectX::XMStoreFloat4x4(&caster->shadowProj, projection);

		uint32_t type = LOCAL_SHADOW_TYPE_SPOT;
		float spotFalloff = LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF;
		if (light->GetIsParabolicLight()) {
			type = light->shadowMapCount == 2 ? LOCAL_SHADOW_TYPE_OMNI : LOCAL_SHADOW_TYPE_HEMISPHERE;
		} else if (light->GetIsFrustumLight()) {
			const float falloff = static_cast<RE::BSShadowFrustumLight*>(light)->GetShadowFrustumLightRuntimeData().falloff;
			if (std::isfinite(falloff) && falloff > 0.0f)
				spotFalloff = falloff;
		}

		const float biasTexelScale = static_cast<float>(scale);
		caster->shadowParams = { static_cast<float>(type), caster->radius, info.biasScale * LOCAL_SHADOW_DEPTH_BIAS * biasTexelScale, 1.0f };
		caster->shadowParams2 = { spotFalloff, 0.0f, 0.0f, 0.0f };
		if (caster->lastRenderedFrame != 0)
			caster->intervalEma += LOCAL_SHADOW_INTERVAL_EMA_WEIGHT * (std::min(static_cast<float>(frame - caster->lastRenderedFrame), LOCAL_SHADOW_INTERVAL_EMA_MAX) - caster->intervalEma);
		else
			caster->shadowReadyFrame = frame;
		caster->lastRenderedFrame = frame;
		caster->lastRenderedTime = globals::state->timer;
		caster->renderedPosition = caster->position;
		caster->renderedRotation = caster->rotation;
		caster->rejectStreak = 0;
		localShadowStatRendered++;
	}

	if (localShadowStatRendered < localShadowEngineBudget) {
		for (auto* allowed : localShadowAllowed) {
			auto* caster = FindLocalShadowCaster(allowed);
			if (!caster || caster->lastRenderedFrame == frame || caster->slotDeniedFrame == frame)
				continue;
			caster->rejectStreak = std::min(caster->rejectStreak + 1, LOCAL_SHADOW_REJECT_MAX_STREAK);
			caster->rejectUntilFrame = frame + std::min(LOCAL_SHADOW_REJECT_BASE_FRAMES << caster->rejectStreak, LOCAL_SHADOW_REJECT_MAX_FRAMES);
		}
	}

	if (computeBound) {
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetShaderResources(0, 1, &nullSrv);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		context->CSSetConstantBuffers(0, 1, &nullBuffer);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float frameTime = globals::game::deltaTime ? std::clamp(*globals::game::deltaTime, 0.0f, LOCAL_SHADOW_MAX_FRAME_TIME) : 0.0f;
	// Unwritten slots are left undefined by WRITE_DISCARD; no light flagged LocalShadow points at them.
	D3D11_MAPPED_SUBRESOURCE mapped{};
	DX::ThrowIfFailed(context->Map(localShadowBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	auto* upload = static_cast<LocalShadowData*>(mapped.pData);
	for (auto& caster : localShadowCasters) {
		if (caster.slice < 0 || caster.lastRenderedFrame == 0 || static_cast<uint32_t>(caster.slice) >= localShadowCacheSlots)
			continue;
		LocalShadowData data{};
		data.ShadowProj = caster.shadowProj;
		for (int column = 0; column < 4; column++)
			data.ShadowProj.m[3][column] = static_cast<float>(static_cast<double>(eye.x) * caster.shadowProj.m[0][column] + static_cast<double>(eye.y) * caster.shadowProj.m[1][column] + static_cast<double>(eye.z) * caster.shadowProj.m[2][column] + static_cast<double>(caster.shadowProj.m[3][column]));
		data.Params = caster.shadowParams;
		if (static_cast<uint32_t>(caster.shadowParams.x) != LOCAL_SHADOW_TYPE_SPOT)
			data.Params.w = GetLocalShadowFadeIn(caster, frame);
		data.Params2 = caster.shadowParams2;
		if (caster.dynamic) {
			const float expectedInterval = std::max(caster.intervalEma, static_cast<float>(frame - caster.lastRenderedFrame) + 1.0f);
			data.Params2.y = std::min((expectedInterval - 1.0f) * (caster.actorSpeed + LOCAL_SHADOW_ANIMATION_SPEED * frameTime), LOCAL_SHADOW_MAX_SLACK);
		}
		data.Origin = { eye.x, eye.y, eye.z, 0.0f };
		upload[caster.slice] = data;
		localShadowStatCached++;
	}
	context->Unmap(localShadowBuffer->resource.get(), 0);
}

void LightLimitFix::BindLocalShadowResources()
{
	if (!localShadowCache || !localShadowBuffer)
		return;
	ID3D11ShaderResourceView* views[2] = { localShadowBuffer->srv.get(), localShadowCache->srv.get() };
	globals::d3d::context->PSSetShaderResources(102, ARRAYSIZE(views), views);
}

bool LightLimitFix::EnsureLocalShadowCopyShader()
{
	if (!localShadowCopyCSCompiled) {
		localShadowCopyCSCompiled = true;
		std::vector<std::pair<const char*, const char*>> defines;
		localShadowCopyCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\LocalShadowCopyCS.hlsl", defines, "cs_5_0");
		if (!localShadowCopyCB)
			localShadowCopyCB = new ConstantBuffer(ConstantBufferDesc<LocalShadowCopyCB>(), "LightLimitFix::LocalShadowCopyCB");
	}
	return localShadowCopyCS && localShadowCopyCB;
}

void LightLimitFix::EarlyPrepass()
{
	if (!IsLocalShadowsEnabled()) {
		if (localShadowCache)
			ReleaseLocalShadowResources();
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Local Shadows");
	globals::state->BeginPerfEvent("LightLimitFix Local Shadows");
	CopyLocalShadowMaps();
	BindLocalShadowResources();
	globals::state->EndPerfEvent();
}

void LightLimitFix::Hooks::CalculateActiveShadowCasterLights::thunk()
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	lightLimitFix.ScheduleLocalShadowCasters();
	func();
	lightLimitFix.localShadowSelecting = false;
}

void LightLimitFix::Hooks::Main_RenderFirstPersonView::thunk(bool a1, bool a2)
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	lightLimitFix.localShadowFirstPersonPass = lightLimitFix.IsLocalShadowCacheActive();
	func(a1, a2);
	lightLimitFix.localShadowFirstPersonPass = false;
}

bool LightLimitFix::Hooks::BSShadowParabolicLight_UpdateCamera::thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera)
{
	const bool result = func(This, a_camera);
	return globals::features::lightLimitFix.FilterLocalShadowCaster(This, a_camera, result);
}

bool LightLimitFix::Hooks::BSShadowFrustumLight_UpdateCamera::thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera)
{
	const bool result = func(This, a_camera);
	return globals::features::lightLimitFix.FilterLocalShadowCaster(This, a_camera, result);
}

void LightLimitFix::Hooks::Install()
{
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);

	stl::write_thunk_call<ValidLight1>(REL::RelocationID(100994, 107781).address() + 0x92);
	stl::write_thunk_call<ValidLight2>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A));
	stl::write_thunk_call<ValidLight3>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));

	stl::write_thunk_call<RenderPass1>(REL::RelocationID(100877, 107673).address() + REL::Relocate(0x1E5, 0x1EE));
	stl::write_thunk_call<RenderPass2>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
	stl::write_thunk_call<RenderPass3>(REL::RelocationID(100871, 107667).address() + REL::Relocate(0xEE, 0xED));
	// SE's RenderPersistentPassList calls the RenderPass3 function; only AE inlines the draw loop.
	if (REL::Module::IsAE()) {
		if (const auto persistentPassCall = FindPersistentPassListDrawCall(); persistentPassCall && SKSE::GetTrampoline().free_size() >= 14)
			stl::write_thunk_call<RenderPass4>(persistentPassCall);
		else
			logger::warn("[LLF] Persistent pass list hook not installed; particle lights inside alpha groups will not be detected");
	}
	stl::detour_thunk<BSGeometry_Destroy>(REL::RelocationID(69535, 70936));

	logger::info("[LLF] Installed hooks");
}

void LightLimitFix::Hooks::InstallLocalShadows()
{
	stl::detour_thunk<CalculateActiveShadowCasterLights>(REL::RelocationID(100419, 107137));
	stl::write_vfunc<0x10, BSShadowParabolicLight_UpdateCamera>(RE::VTABLE_BSShadowParabolicLight[0]);
	stl::write_vfunc<0x10, BSShadowFrustumLight_UpdateCamera>(RE::VTABLE_BSShadowFrustumLight[0]);
	stl::detour_thunk<Main_RenderFirstPersonView>(REL::RelocationID(100411, 107129));

	logger::info("[LLF] Installed local shadow hooks");
}

#undef I18N_KEY_PREFIX
