#include "WaterEffects.h"

#include <DDSTextureLoader.h>
#include <algorithm>
#include <cmath>

#include "Features/TreeWind.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"
#include "WaterEffects/Rapids.h"

#define I18N_KEY_PREFIX "feature.water_effects."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	WaterEffects::Settings,
	EnableSWE,
	SWEGridResolution,
	SWEWorldExtent,
	SWERippleStrength,
	SWEDamping,
	EnableRainRipples,
	EnableCaustics,
	CausticsIntensity,
	CausticsDispersion,
	CausticsMaxDepth,
	EnableWaterOptics,
	WaterClarity,
	EnableCurrentDetail,
	EnableRapidsFoam)

bool WaterEffects::IsRiverSheet(const RE::BSRenderPass& a_pass) const
{
	if (!loaded || !settings.EnableRapidsFoam || !a_pass.geometry || !a_pass.shaderProperty)
		return false;

	auto* geometry = a_pass.geometry;
	const auto* parent = geometry->parent;
	if (!parent || parent->name.empty() || geometry->name.empty() ||
		geometry->GetType().get() != RE::BSGeometry::Type::kTriShape ||
		a_pass.shaderProperty->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
		return false;

	auto* property = static_cast<RE::BSEffectShaderProperty*>(a_pass.shaderProperty);
	const auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->GetMaterial());
	return material && !material->sourceTexturePath.empty() &&
	       WaterEffectsSim::RiverSheet(parent->name.c_str(), geometry->name.c_str(), material->sourceTexturePath);
}

void WaterEffects::SanitizeSettings()
{
	const Settings defaults{};
	auto clampFinite = [](float a_value, float a_fallback, float a_min, float a_max) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_fallback;
	};

	settings.SWEGridResolution = (settings.SWEGridResolution >= WaterEffectsSim::ShallowWaterSim::kHighGridRes) ?
	                                 WaterEffectsSim::ShallowWaterSim::kHighGridRes :
	                                 WaterEffectsSim::ShallowWaterSim::kDefaultGridRes;
	settings.SWEWorldExtent = clampFinite(settings.SWEWorldExtent, defaults.SWEWorldExtent, 1024.0f, 4096.0f);
	settings.SWERippleStrength = clampFinite(settings.SWERippleStrength, defaults.SWERippleStrength, 0.0f, 3.0f);
	settings.SWEDamping = clampFinite(settings.SWEDamping, defaults.SWEDamping, 0.90f, 0.998f);
	settings.CausticsIntensity = clampFinite(settings.CausticsIntensity, defaults.CausticsIntensity, 0.0f, 3.0f);
	settings.CausticsDispersion = clampFinite(settings.CausticsDispersion, defaults.CausticsDispersion, 0.0f, 3.0f);
	settings.CausticsMaxDepth = clampFinite(settings.CausticsMaxDepth, defaults.CausticsMaxDepth, 128.0f, 2048.0f);
	settings.WaterClarity = clampFinite(settings.WaterClarity, defaults.WaterClarity, 0.5f, 16.0f);
}

WaterEffectsSim::SimConfig WaterEffects::BuildSimConfig() const
{
	WaterEffectsSim::SimConfig cfg{};
	cfg.enableSWE = settings.EnableSWE;
	cfg.gridResolution = settings.SWEGridResolution;
	cfg.worldExtent = settings.SWEWorldExtent;
	cfg.rippleStrength = settings.SWERippleStrength;
	cfg.damping = settings.SWEDamping;
	cfg.enableRainRipples = settings.EnableRainRipples;
	cfg.enableCaustics = settings.EnableCaustics;
	cfg.causticsIntensity = settings.CausticsIntensity;
	cfg.causticsDispersion = settings.CausticsDispersion;
	cfg.causticsMaxDepth = settings.CausticsMaxDepth;
	cfg.enableWaterOptics = settings.EnableWaterOptics;
	cfg.waterClarity = settings.WaterClarity;
	cfg.enableCurrentDetail = settings.EnableCurrentDetail;
	return cfg;
}

void WaterEffects::SetupResources()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	winrt::com_ptr<ID3D11Resource> causticsTexture;
	DirectX::CreateDDSTextureFromFile(device, context, L"Data\\Shaders\\WaterEffects\\watercaustics.dds", causticsTexture.put(), causticsView.put());
	Util::SetResourceName(causticsTexture.get(), "WaterEffects::Caustics");
	Util::SetResourceName(causticsView.get(), "WaterEffects::Caustics SRV");

	SanitizeSettings();
	shallowWaterSim.SetupResources(settings.SWEGridResolution);
}

void WaterEffects::BindPixelShaderResources() const
{
	auto* context = globals::d3d::context;
	if (!context)
		return;

	ID3D11ShaderResourceView* sweSrvs[2] = {
		shallowWaterSim.GetNormalsSRV(),  // t58 WaterSWENormals
		shallowWaterSim.GetParamsSRV(),   // t59 WaterSWEParams
	};
	context->PSSetShaderResources(58, 2, sweSrvs);

	ID3D11ShaderResourceView* causticsSrv = causticsView.get();
	context->PSSetShaderResources(65, 1, &causticsSrv);
}

void WaterEffects::ReflectionsPrepass()
{
	BindPixelShaderResources();
}

void WaterEffects::Prepass()
{
	if (simFrameChecker.IsNewFrame()) {
		if (globals::features::treeWind.loaded) {
			const auto windCB = globals::features::treeWind.GetWindFieldCBData();
			if (windCB.InvExtentAndEnabled.w > 0.5f) {
				const float3 windMPS = globals::features::treeWind.SampleGlobalWindVelocity();
				// Map TreeWind m/s (1.5..20 m/s) to SWE wind-forcing units (0..2.0)
				constexpr float kMpsToSweWind = 0.1f;
				const float2 sweWindVel = {
					std::clamp(windMPS.x * kMpsToSweWind, -2.0f, 2.0f),
					std::clamp(windMPS.y * kMpsToSweWind, -2.0f, 2.0f)
				};
				const float speedNorm = std::hypot(sweWindVel.x, sweWindVel.y);
				const float sweTurb = std::clamp(speedNorm * 0.35f + windCB.GlobalWind.w * 0.65f, 0.0f, 2.0f);
				SetExternalWindField(sweWindVel, sweTurb);
			}
		}
		shallowWaterSim.Simulate(BuildSimConfig());
	}
	BindPixelShaderResources();
}

void WaterEffects::ClearShaderCache()
{
	shallowWaterSim.ClearShaderCache();
}

void WaterEffects::GameReset()
{
	shallowWaterSim.RequestReset();
}

void WaterEffects::GameLoaded()
{
	shallowWaterSim.RequestReset();
}

void WaterEffects::DrawSettings()
{
	ImGui::SeparatorText(T(TKEY("surface"), "Water Surface"));

	ImGui::Checkbox(T(TKEY("optics"), "Depth-Based Water Color"), &settings.EnableWaterOptics);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("optics_tip"), "Keep the riverbed visible near shore and absorb warm colors faster in deep water. Applies to refractive outdoor water viewed from above. ENB water controls take priority."));

	{
		Util::DisableGuard disable(!settings.EnableWaterOptics);
		ImGui::SliderFloat(T(TKEY("clarity"), "Water Clarity"), &settings.WaterClarity, 0.5f, 16.0f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("clarity_tip"), "Sets the distance through water at which roughly a third of the green light from the bed remains. Higher values reveal more of the bottom."));
	}

	ImGui::Checkbox(T(TKEY("current"), "Current Detail"), &settings.EnableCurrentDetail);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("current_tip"), "Adds small waves that follow the local flow map. Does not increase the simulation grid size."));

	ImGui::Checkbox(T(TKEY("rapids"), "River Foam"), &settings.EnableRapidsFoam);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("rapids_tip"), "Breaks large white patches on river rapids into smaller, moving streaks. Leaves waterfalls and splash particles alone."));

	ImGui::SeparatorText(T(TKEY("swe_section"), "Shallow Water Ripples (SWE)"));

	ImGui::Checkbox(T(TKEY("swe_enable"), "Enable Local Water Ripples"), &settings.EnableSWE);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("swe_enable_tooltip"), "Runs a real-time 2D Shallow Water Equations (SWE) compute simulation around the player for interactive wading wakes, splashes, raindrops, and wind ripples."));

	{
		Util::DisableGuard disable(!settings.EnableSWE);

		int gridIndex = (settings.SWEGridResolution >= WaterEffectsSim::ShallowWaterSim::kHighGridRes) ? 1 : 0;
		const char* gridLabels[2] = {
			T(TKEY("swe_grid_256"), "256 x 256 (Default)"),
			T(TKEY("swe_grid_512"), "512 x 512 (High)")
		};
		if (ImGui::Combo(T(TKEY("swe_grid_resolution"), "Simulation Resolution"), &gridIndex, gridLabels, IM_ARRAYSIZE(gridLabels))) {
			settings.SWEGridResolution = (gridIndex == 1) ?
			                                 WaterEffectsSim::ShallowWaterSim::kHighGridRes :
			                                 WaterEffectsSim::ShallowWaterSim::kDefaultGridRes;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("swe_grid_resolution_tooltip"), "Resolution of the camera-snapped 2D SWE simulation grid. Higher resolution produces sharper footsteps and raindrop rings."));

		ImGui::SliderFloat(T(TKEY("swe_world_extent"), "Simulation World Extent"), &settings.SWEWorldExtent, 1024.0f, 4096.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("swe_world_extent_tooltip"), "World-space width and height covered by the local SWE wave grid around the camera, in game units."));

		ImGui::SliderFloat(T(TKEY("swe_ripple_strength"), "Ripple Strength"), &settings.SWERippleStrength, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("swe_ripple_strength_tooltip"), "Controls the amplitude of SWE wave normal perturbation blended onto the water surface."));

		ImGui::SliderFloat(T(TKEY("swe_damping"), "Wave Persistence (Damping)"), &settings.SWEDamping, 0.90f, 0.998f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("swe_damping_tooltip"), "Controls how long ripples travel before dissipating. Higher values let wakes and rings propagate farther."));

		ImGui::Checkbox(T(TKEY("swe_rain_ripples"), "Raindrop Ripples"), &settings.EnableRainRipples);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("swe_rain_ripples_tooltip"), "Injects expanding SWE raindrop wave rings across nearby water surfaces during rainy weather."));
	}

	ImGui::SeparatorText(T(TKEY("caustics_section"), "Snell-Refracted Caustics"));

	ImGui::Checkbox(T(TKEY("caustics_enable"), "Enable Refractive Caustics"), &settings.EnableCaustics);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("caustics_enable_tooltip"), "Projects physically refracted RGB chromatic caustics through dynamic water and SWE normals onto submerged riverbeds, lake floors, and underwater actors."));

	{
		Util::DisableGuard disable(!settings.EnableCaustics);

		ImGui::SliderFloat(T(TKEY("caustics_intensity"), "Caustics Intensity"), &settings.CausticsIntensity, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("caustics_intensity_tooltip"), "Scales the brightness of refracted underwater caustic filaments."));

		ImGui::SliderFloat(T(TKEY("caustics_dispersion"), "Chromatic Dispersion"), &settings.CausticsDispersion, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("caustics_dispersion_tooltip"), "Controls wavelength-dependent RGB prism separation during Snell refraction."));

		ImGui::SliderFloat(T(TKEY("caustics_max_depth"), "Max Caustics Depth"), &settings.CausticsMaxDepth, 128.0f, 2048.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("caustics_max_depth_tooltip"), "Maximum water depth in game units before caustics smoothly attenuate away."));
	}
}

void WaterEffects::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Live telemetry and GPU texture inspection for the 2D Shallow Water Equations simulation and underwater caustics."));

	const auto& st = shallowWaterSim.GetStats();
	ImGui::Text(T(TKEY("debug_status"), "SWE Shaders: %s | Grid: %ux%u | Substeps: %u"),
		st.shadersValid ? T("common.yes", "Yes") : T("common.no", "No"),
		st.gridResolution,
		st.gridResolution,
		st.substeps);
	ImGui::Text(T(TKEY("debug_impulses"), "Active Impulses: %u (Actors: %u, Rain: %u)"),
		st.activeImpulses,
		st.actorImpulses,
		st.rainImpulses);
	ImGui::Text(T(TKEY("debug_origin"), "Snapped Origin XY: (%.1f, %.1f)"),
		st.worldOriginXY.x,
		st.worldOriginXY.y);
	ImGui::Text(T(TKEY("debug_weather"), "Rain Intensity: %.2f | Wind: (%.2f, %.2f) turb %.2f (%s)"),
		st.rainIntensity,
		st.windVelocity.x,
		st.windVelocity.y,
		st.windTurbulence,
		st.externalWindActive ? T(TKEY("debug_wind_external"), "External") : T(TKEY("debug_wind_sky"), "Sky"));
	ImGui::Text(T(TKEY("debug_underwater"), "Camera Underwater: %s | Water Height (rel): %.1f"),
		st.cameraUnderwater ? T("common.yes", "Yes") : T("common.no", "No"),
		st.cameraWaterHeightRel > -1.0e5f ? st.cameraWaterHeightRel : 0.0f);

	if (Util::Button(T(TKEY("debug_inject_splash"), "Inject Test Splash")))
		shallowWaterSim.QueueTestSplash();
	ImGui::SameLine();
	if (Util::Button(T(TKEY("debug_reset_sim"), "Reset SWE Grid")))
		shallowWaterSim.RequestReset();

	const float previewScale = (st.gridResolution >= WaterEffectsSim::ShallowWaterSim::kHighGridRes) ? 0.5f : 1.0f;
	auto* stateTex = shallowWaterSim.GetStateTexture();
	auto* normalsTex = shallowWaterSim.GetNormalsTexture();
	BUFFER_VIEWER_NODE_TITLE(stateTex, T(TKEY("debug_buffer_state"), "SWE Height / Velocity State"), previewScale);
	BUFFER_VIEWER_NODE_TITLE(normalsTex, T(TKEY("debug_buffer_normals"), "SWE Wave Normals / Foam"), previewScale);
}

void WaterEffects::LoadSettings(json& o_json)
{
	settings = o_json;
	SanitizeSettings();
}

void WaterEffects::SaveSettings(json& o_json)
{
	o_json = settings;
}

void WaterEffects::RestoreDefaultSettings()
{
	settings = {};
}

bool WaterEffects::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

#undef I18N_KEY_PREFIX
