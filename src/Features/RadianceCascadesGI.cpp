#include "RadianceCascadesGI.h"

#include <algorithm>
#include <cmath>

#include "../I18n/I18n.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "HiZPyramid.h"
#include "PhysicalSky.h"
#include "ScreenSpaceGI.h"
#include "Skylighting.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugSection.h"

#define I18N_KEY_PREFIX "feature.radiance_cascades_gi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceCascadesGI::Settings,
	Enabled,
	EnableSpecularGI,
	EnableVanillaSSAO,
	PreferDX12Compute,
	CascadeCount,
	BaseProbeSpacing,
	NearFieldCascades,
	RaySteps,
	BaseIntervalLength,
	Thickness,
	NormalBias,
	DepthFadeRange,
	UseSkylighting,
	UseWorldSceneProxy,
	SkylightingWeight,
	WorldProxyWeight,
	SkyRadianceWeight,
	InteriorFallbackWeight,
	GIStrength,
	GISaturation,
	AOPower,
	SpecularStrength,
	EnableBilateralFilter,
	BilateralDepthSigma,
	BilateralNormalPower,
	TemporalBlend)

namespace
{
	void ClampFloatSetting(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}
}

void RadianceCascadesGI::RestoreDefaultSettings()
{
	settings = {};
	recompileFlag = true;
	queuedResetHistory = true;
	outputReady = false;
}

void RadianceCascadesGI::DrawSettings()
{
	static bool showAdvanced = false;

	if (!ShadersOK())
		Util::Text::Error("%s", T(TKEY("shader_compile_error"), "Compute shaders failed to compile!"));

	if (settings.Enabled && globals::features::screenSpaceGI.loaded && globals::features::screenSpaceGI.settings.Enabled) {
		Util::Text::WrappedInfo("%s", T(TKEY("mutual_exclusion_notice"), "Radiance Cascades GI takes precedence over Screen Space GI while enabled. Toggle Enabled off to compare live against Screen Space GI without restarting."));
	}

	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced"), "Show Advanced Options"), &showAdvanced);

	if (ImGui::BeginTable("##RCGIToggles", 4)) {
		ImGui::TableNextColumn();
		if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
			queuedResetHistory = true;
			outputReady = false;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable 3D Hybrid Radiance Cascades GI. Automatically pauses Screen Space GI when active."));
		}

		ImGui::TableNextColumn();
		{
			auto guard = Util::DisableGuard(!settings.Enabled);
			ImGui::Checkbox(T(TKEY("specular_gi"), "Glossy Specular GI"), &settings.EnableSpecularGI);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("specular_gi_tooltip"), "Extract directional glossy specular radiance from Cascade 0 probes into the deferred specular composite."));
			}
		}

		ImGui::TableNextColumn();
		{
			ImGui::Checkbox(T(TKEY("vanilla_ssao"), "Vanilla SSAO"), &settings.EnableVanillaSSAO);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("vanilla_ssao_tooltip"), "Keep Skyrim's built-in SSAO active. Usually disabled to avoid double-darkening."));
			}
		}

		ImGui::TableNextColumn();
		if (showAdvanced) {
			auto guard = Util::DisableGuard(!settings.Enabled);
			ImGui::Checkbox(T(TKEY("prefer_dx12"), "Prefer DX12 SM 6.6"), &settings.PreferDX12Compute);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("prefer_dx12_tooltip"), "Use wave-intrinsic SM 6.6 compute acceleration via DX12Bridge when available, falling back automatically to DX11 SM 5.0."));
			}
		}

		ImGui::EndTable();
	}

	ImGui::SeparatorText(T(TKEY("quality_performance"), "Quality / Performance"));

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		if (!SceneWidgetInterceptor::IsArmed() && ImGui::BeginTable("##RCGIPresets", 4)) {
			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_performance"), "Performance"), { -1, 0 })) {
				settings.CascadeCount = 4u;
				settings.BaseProbeSpacing = 12u;
				settings.NearFieldCascades = 2u;
				settings.RaySteps = 8u;
				settings.EnableSpecularGI = false;
				settings.EnableBilateralFilter = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_performance_tooltip"), "4 cascades, 12 px probe spacing, 8 steps per cascade. Lowest GPU cost."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_balanced"), "Balanced"), { -1, 0 })) {
				settings.CascadeCount = 5u;
				settings.BaseProbeSpacing = 8u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 12u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_balanced_tooltip"), "5 cascades, 8 px probe spacing, 12 steps per cascade with glossy specular GI."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_high"), "High"), { -1, 0 })) {
				settings.CascadeCount = 5u;
				settings.BaseProbeSpacing = 6u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 16u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_high_tooltip"), "5 cascades, 6 px probe spacing, 16 steps per cascade for crisp local bounce."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_ultra"), "Ultra"), { -1, 0 })) {
				settings.CascadeCount = 6u;
				settings.BaseProbeSpacing = 4u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 20u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_ultra_tooltip"), "6 cascades, 4 px probe spacing, 20 steps per cascade out to distant mountains."));
			}

			ImGui::EndTable();
		}

		ImGui::SliderInt(T(TKEY("cascade_count"), "Cascade Count"), reinterpret_cast<int*>(&settings.CascadeCount), static_cast<int>(kMinCascades), static_cast<int>(kMaxCascades), "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("cascade_count_tooltip"), "Total number of radiance cascades (4-6). Higher counts extend indirect bounce further into the world."));
		}

		ImGui::SliderInt(T(TKEY("base_probe_spacing"), "Base Probe Spacing"), reinterpret_cast<int*>(&settings.BaseProbeSpacing), 4, 16, "%d px", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("base_probe_spacing_tooltip"), "Screen-space pixel spacing between Cascade 0 probes. Smaller values increase contact sharpness at higher GPU cost."));
		}

		ImGui::SliderInt(T(TKEY("ray_steps"), "Ray March Steps"), reinterpret_cast<int*>(&settings.RaySteps), 4, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ray_steps_tooltip"), "Maximum ray march steps evaluated per cascade interval."));
		}

		if (showAdvanced) {
			ImGui::SliderInt(T(TKEY("near_field_cascades"), "Near-Field Cascades"), reinterpret_cast<int*>(&settings.NearFieldCascades), 1, 3, "%d", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("near_field_cascades_tooltip"), "Number of near-field cascades traced via screen-space Hi-Z before handing off to world-space tracing."));
			}

			ImGui::SliderFloat(T(TKEY("base_interval_length"), "Base Interval Length"), &settings.BaseIntervalLength, 16.0f, 128.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> lines = {
					T(TKEY("base_interval_length_tooltip"), "Cascade 0 ray length; each higher cascade grows by 4x to partition near-to-far space seamlessly."),
					Util::Units::FormatDistance(settings.BaseIntervalLength)
				};
				Util::DrawMultiLineTooltip(lines);
			}

			ImGui::SliderFloat(T(TKEY("thickness"), "Surface Thickness"), &settings.Thickness, 4.0f, 128.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> lines = {
					T(TKEY("thickness_tooltip"), "Assumed screen-space thickness of near-field occluders for disocclusion rejection."),
					Util::Units::FormatDistance(settings.Thickness)
				};
				Util::DrawMultiLineTooltip(lines);
			}

			ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.25f, 12.0f, "%.2f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("normal_bias_tooltip"), "Offsets probe origins along the surface normal to prevent self-intersection acne."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("world_field"), "World-Space Far Field"));

	{
		auto worldGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("use_skylighting"), "Use Skylighting 3D Volume"), &settings.UseSkylighting);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_skylighting_tooltip"), "Sample Skylighting's 256x256x128 3D sky-visibility volume in far-field cascades for off-screen overhangs and architecture."));
		}

		{
			auto skyVolGuard = Util::DisableGuard(!settings.UseSkylighting || !globals::features::skylighting.loaded);
			ImGui::SliderFloat(T(TKEY("skylighting_weight"), "Skylighting Occlusion Weight"), &settings.SkylightingWeight, 0.0f, 1.5f, "%.2f");
		}

		ImGui::Checkbox(T(TKEY("use_world_proxy"), "Use StreamLOD World Scene Proxy"), &settings.UseWorldSceneProxy);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_world_proxy_tooltip"), "Trace distant terrain heightfield and coarse mountain/building/tree proxies from StreamLOD when available."));
		}

		{
			auto proxyGuard = Util::DisableGuard(!settings.UseWorldSceneProxy);
			ImGui::SliderFloat(T(TKEY("world_proxy_weight"), "World Proxy Bounce Weight"), &settings.WorldProxyWeight, 0.0f, 2.0f, "%.2f");
		}

		ImGui::SliderFloat(T(TKEY("sky_radiance_weight"), "Sky Radiance Fill"), &settings.SkyRadianceWeight, 0.0f, 2.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("sky_radiance_weight_tooltip"), "Weight for directional Physical Sky / Dynamic Cubemap radiance on escaping far-field rays. Kept subtle by default so primary IBL/ambient is not double-counted."));
		}

		if (showAdvanced) {
			ImGui::SliderFloat(T(TKEY("interior_fallback_weight"), "Interior Environment Fallback"), &settings.InteriorFallbackWeight, 0.0f, 1.5f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("interior_fallback_weight_tooltip"), "Weight for interior Dynamic Cubemap / ambient fallback when rays exit the screen in interior cells."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("visual"), "Visual"));

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SliderFloat(T(TKEY("gi_strength"), "GI Strength"), &settings.GIStrength, 0.0f, 4.0f, "%.2f");
		Util::PercentageSlider(T(TKEY("gi_saturation"), "GI Saturation"), &settings.GISaturation);
		ImGui::SliderFloat(T(TKEY("ao_power"), "AO Power"), &settings.AOPower, 0.0f, 4.0f, "%.2f");

		{
			auto specGuard = Util::DisableGuard(!settings.EnableSpecularGI);
			ImGui::SliderFloat(T(TKEY("specular_strength"), "Specular GI Strength"), &settings.SpecularStrength, 0.0f, 2.0f, "%.2f");
		}

		if (showAdvanced) {
			ImGui::SliderFloat2(T(TKEY("depth_fade_range"), "Depth Fade Range"), &settings.DepthFadeRange.x, 5e3f, 8e4f, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> lines = {
					T(TKEY("depth_fade_range_tooltip"), "View distance range over which Radiance Cascades GI fades smoothly to zero."),
					"Near: " + Util::Units::FormatDistance(settings.DepthFadeRange.x),
					"Far: " + Util::Units::FormatDistance(settings.DepthFadeRange.y)
				};
				Util::DrawMultiLineTooltip(lines);
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("filtering"), "Resolve & Filtering"));

	{
		auto filterGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("bilateral_filter"), "Light-Touch Bilateral Filter"), &settings.EnableBilateralFilter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("bilateral_filter_tooltip"), "Edge-preserving 3x3 depth and normal bilateral pass that softens probe grid transitions without temporal lag."));
		}

		ImGui::SliderFloat(T(TKEY("temporal_blend"), "Temporal Stabilization"), &settings.TemporalBlend, 0.0f, 0.65f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("temporal_blend_tooltip"), "Optional lightweight temporal smoothing (0 = completely lag-free single-frame Radiance Cascades)."));
		}

		if (showAdvanced) {
			auto biGuard = Util::DisableGuard(!settings.EnableBilateralFilter);
			ImGui::SliderFloat(T(TKEY("bilateral_depth_sigma"), "Bilateral Depth Sensitivity"), &settings.BilateralDepthSigma, 1.0f, 40.0f, "%.1f");
			ImGui::SliderFloat(T(TKEY("bilateral_normal_power"), "Bilateral Normal Sharpness"), &settings.BilateralNormalPower, 1.0f, 64.0f, "%.1f");
		}
	}
}

void RadianceCascadesGI::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Inspect direction-first cascade atlases, prefiltered scene radiance, directional AO, and L1 SH outputs."));

	const char* backendLabel = dx12ActiveThisFrame ?
	                               T(TKEY("backend_dx12"), "DX12 SM 6.6 (Wave Ops)") :
	                               T(TKEY("backend_dx11"), "DX11 SM 5.0 (Compute)");
	ImGui::Text(T(TKEY("debug_compute_backend"), "Compute Path: %s"), backendLabel);
	ImGui::Text(T(TKEY("debug_atlas_dims"), "Cascade Atlas: %ux%u | C0 Probes: %ux%u | Cascades: %u"),
		allocatedAtlasWidth, allocatedAtlasHeight, allocatedProbeWidth, allocatedProbeHeight, settings.CascadeCount);
	ImGui::Text(T(TKEY("debug_world_proxy"), "StreamLOD World Proxy: %s (%u primitives)"),
		worldProxyActiveThisFrame ? T(TKEY("active"), "Active") : T(TKEY("inactive"), "Inactive"),
		worldProxyCountThisFrame);

	const int maxCascade = std::max(0, static_cast<int>(settings.CascadeCount) - 1);
	debugCascadeIndex = std::clamp(debugCascadeIndex, 0, maxCascade);
	ImGui::SliderInt(T(TKEY("debug_inspect_cascade"), "Inspect Cascade Level"), &debugCascadeIndex, 0, maxCascade, "%d", ImGuiSliderFlags_AlwaysClamp);

	static float debugRescale = 0.3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.05f, 1.0f, "%.2f");

	BUFFER_VIEWER_NODE(texRadiancePyramid, debugRescale)
	BUFFER_VIEWER_NODE(texCascadeTrace, debugRescale)
	BUFFER_VIEWER_NODE(texCascadeMerged[finalMergedIdx], debugRescale)
	BUFFER_VIEWER_NODE(texDebugCascade, debugRescale)
	BUFFER_VIEWER_NODE(texProbeDepth[finalMergedIdx], debugRescale)
	if (settings.EnableBilateralFilter && texAoFiltered) {
		BUFFER_VIEWER_NODE(texAoFiltered, debugRescale)
		BUFFER_VIEWER_NODE(texIlYFiltered, debugRescale)
		BUFFER_VIEWER_NODE(texIlCoCgFiltered, debugRescale)
		if (settings.EnableSpecularGI)
			BUFFER_VIEWER_NODE(texSpecularFiltered, debugRescale)
	} else {
		BUFFER_VIEWER_NODE(texAo[historyIdx], debugRescale)
		BUFFER_VIEWER_NODE(texIlY[historyIdx], debugRescale)
		BUFFER_VIEWER_NODE(texIlCoCg[historyIdx], debugRescale)
		if (settings.EnableSpecularGI)
			BUFFER_VIEWER_NODE(texSpecular[historyIdx], debugRescale)
	}
}

void RadianceCascadesGI::LoadSettings(json& o_json)
{
	const Settings defaults{};
	settings = o_json;

	settings.CascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	settings.BaseProbeSpacing = std::clamp(settings.BaseProbeSpacing, 4u, 16u);
	settings.NearFieldCascades = std::clamp(settings.NearFieldCascades, 1u, std::min(3u, settings.CascadeCount));
	settings.RaySteps = std::clamp(settings.RaySteps, 4u, 32u);

	ClampFloatSetting(settings.BaseIntervalLength, 16.0f, 128.0f, defaults.BaseIntervalLength);
	ClampFloatSetting(settings.Thickness, 4.0f, 128.0f, defaults.Thickness);
	ClampFloatSetting(settings.NormalBias, 0.25f, 12.0f, defaults.NormalBias);
	ClampFloatSetting(settings.DepthFadeRange.x, 1e3f, 8e4f, defaults.DepthFadeRange.x);
	ClampFloatSetting(settings.DepthFadeRange.y, settings.DepthFadeRange.x + 1e3f, 1e5f, defaults.DepthFadeRange.y);
	ClampFloatSetting(settings.SkylightingWeight, 0.0f, 1.5f, defaults.SkylightingWeight);
	ClampFloatSetting(settings.WorldProxyWeight, 0.0f, 2.0f, defaults.WorldProxyWeight);
	ClampFloatSetting(settings.SkyRadianceWeight, 0.0f, 2.0f, defaults.SkyRadianceWeight);
	ClampFloatSetting(settings.InteriorFallbackWeight, 0.0f, 1.5f, defaults.InteriorFallbackWeight);
	ClampFloatSetting(settings.GIStrength, 0.0f, 4.0f, defaults.GIStrength);
	ClampFloatSetting(settings.GISaturation, 0.0f, 2.0f, defaults.GISaturation);
	ClampFloatSetting(settings.AOPower, 0.0f, 4.0f, defaults.AOPower);
	ClampFloatSetting(settings.SpecularStrength, 0.0f, 2.0f, defaults.SpecularStrength);
	ClampFloatSetting(settings.BilateralDepthSigma, 1.0f, 40.0f, defaults.BilateralDepthSigma);
	ClampFloatSetting(settings.BilateralNormalPower, 1.0f, 64.0f, defaults.BilateralNormalPower);
	ClampFloatSetting(settings.TemporalBlend, 0.0f, 0.65f, defaults.TemporalBlend);

	queuedResetHistory = true;
}

void RadianceCascadesGI::SaveSettings(json& o_json)
{
	o_json = settings;
}

RE::BSEventNotifyControl RadianceCascadesGI::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME && !a_event->opening)
		globals::features::radianceCascadesGI.queuedResetHistory = true;

	return RE::BSEventNotifyControl::kContinue;
}

bool RadianceCascadesGI::MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = globals::game::ui;
	if (!ui) {
		logger::error("[RadianceCascadesGI] UI event source not found");
		return false;
	}

	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);
	return true;
}

void RadianceCascadesGI::PostPostLoad()
{
	MenuOpenCloseEventHandler::Register();
}

RadianceCascadesGI::CascadeDims RadianceCascadesGI::ComputeCascadeDims(uint32_t a_cascadeIdx, uint32_t a_activeW, uint32_t a_activeH) const
{
	const uint32_t spacing = std::max(1u, settings.BaseProbeSpacing) << a_cascadeIdx;
	const uint32_t probeW = std::max(1u, (a_activeW + spacing - 1u) / spacing);
	const uint32_t probeH = std::max(1u, (a_activeH + spacing - 1u) / spacing);
	const uint32_t angularRes = kBaseAngularRes << a_cascadeIdx;
	return CascadeDims{
		.probeW = probeW,
		.probeH = probeH,
		.angularRes = angularRes,
		.atlasW = probeW * angularRes,
		.atlasH = probeH * angularRes,
	};
}

bool RadianceCascadesGI::EnsureCascadeAtlases(uint32_t a_fullW, uint32_t a_fullH)
{
	uint32_t reqAtlasW = 1u;
	uint32_t reqAtlasH = 1u;
	const uint32_t cascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	for (uint32_t c = 0u; c < cascadeCount; ++c) {
		const auto dims = ComputeCascadeDims(c, a_fullW, a_fullH);
		reqAtlasW = std::max(reqAtlasW, dims.atlasW);
		reqAtlasH = std::max(reqAtlasH, dims.atlasH);
	}
	const auto c0Dims = ComputeCascadeDims(0u, a_fullW, a_fullH);

	if (texCascadeTrace && texCascadeMerged[0] && texCascadeMerged[1] &&
		texProbeDepth[0] && texProbeDepth[1] && texDebugCascade &&
		allocatedAtlasWidth == reqAtlasW && allocatedAtlasHeight == reqAtlasH &&
		allocatedProbeWidth == c0Dims.probeW && allocatedProbeHeight == c0Dims.probeH) {
		return true;
	}

	try {
		D3D11_TEXTURE2D_DESC atlasDesc{
			.Width = reqAtlasW,
			.Height = reqAtlasH,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC atlasSrvDesc{
			.Format = atlasDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC atlasUavDesc{
			.Format = atlasDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		auto newTrace = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::CascadeTrace");
		newTrace->CreateSRV(atlasSrvDesc);
		newTrace->CreateUAV(atlasUavDesc);

		auto newMerged0 = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::CascadeMerged[0]");
		newMerged0->CreateSRV(atlasSrvDesc);
		newMerged0->CreateUAV(atlasUavDesc);

		auto newMerged1 = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::CascadeMerged[1]");
		newMerged1->CreateSRV(atlasSrvDesc);
		newMerged1->CreateUAV(atlasUavDesc);

		auto newDebug = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::DebugCascade");
		newDebug->CreateSRV(atlasSrvDesc);
		newDebug->CreateUAV(atlasUavDesc);

		D3D11_TEXTURE2D_DESC probeDesc = atlasDesc;
		probeDesc.Width = c0Dims.probeW;
		probeDesc.Height = c0Dims.probeH;
		probeDesc.Format = DXGI_FORMAT_R32_FLOAT;
		D3D11_SHADER_RESOURCE_VIEW_DESC probeSrvDesc = atlasSrvDesc;
		probeSrvDesc.Format = probeDesc.Format;
		D3D11_UNORDERED_ACCESS_VIEW_DESC probeUavDesc = atlasUavDesc;
		probeUavDesc.Format = probeDesc.Format;

		auto newProbeDepth0 = eastl::make_unique<Texture2D>(probeDesc, "RadianceCascadesGI::ProbeDepth[0]");
		newProbeDepth0->CreateSRV(probeSrvDesc);
		newProbeDepth0->CreateUAV(probeUavDesc);

		auto newProbeDepth1 = eastl::make_unique<Texture2D>(probeDesc, "RadianceCascadesGI::ProbeDepth[1]");
		newProbeDepth1->CreateSRV(probeSrvDesc);
		newProbeDepth1->CreateUAV(probeUavDesc);

		texCascadeTrace = std::move(newTrace);
		texCascadeMerged[0] = std::move(newMerged0);
		texCascadeMerged[1] = std::move(newMerged1);
		texDebugCascade = std::move(newDebug);
		texProbeDepth[0] = std::move(newProbeDepth0);
		texProbeDepth[1] = std::move(newProbeDepth1);

		allocatedAtlasWidth = reqAtlasW;
		allocatedAtlasHeight = reqAtlasH;
		allocatedProbeWidth = c0Dims.probeW;
		allocatedProbeHeight = c0Dims.probeH;
		logger::debug("[RadianceCascadesGI] Allocated direction-first cascade atlases {}x{} (C0 probes {}x{})",
			reqAtlasW, reqAtlasH, c0Dims.probeW, c0Dims.probeH);
		return true;
	} catch (...) {
		logger::error("[RadianceCascadesGI] Failed to allocate cascade atlas textures");
		return false;
	}
}

bool RadianceCascadesGI::EnsureWorkingTextures(uint32_t a_fullW, uint32_t a_fullH)
{
	if (a_fullW == 0u || a_fullH == 0u)
		return false;

	auto device = globals::d3d::device;
	if (!device)
		return false;

	if (!texRadiancePyramid || !texAo[0] || !texAo[1] || !texIlY[0] || !texIlY[1] ||
		!texIlCoCg[0] || !texIlCoCg[1] || !texSpecular[0] || !texSpecular[1] ||
		!texPrevDepth[0] || !texPrevDepth[1] || !texAoFiltered || !texIlYFiltered ||
		!texIlCoCgFiltered || !texSpecularFiltered ||
		fullWidth != a_fullW || fullHeight != a_fullH) {
		try {
			fullWidth = a_fullW;
			fullHeight = a_fullH;

			// Prefiltered half-res 5-mip linear scene radiance pyramid
			const uint32_t pyrW = std::max(1u, (a_fullW + 1u) / 2u);
			const uint32_t pyrH = std::max(1u, (a_fullH + 1u) / 2u);
			const uint32_t mipCount = Util::MipChainLength(pyrW, pyrH, kRadiancePyramidMips);

			D3D11_TEXTURE2D_DESC pyrDesc{
				.Width = pyrW,
				.Height = pyrH,
				.MipLevels = mipCount,
				.ArraySize = 1,
				.Format = DXGI_FORMAT_R11G11B10_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = 0
			};
			texRadiancePyramid = eastl::make_unique<Texture2D>(pyrDesc, "RadianceCascadesGI::RadiancePyramid");
			texRadiancePyramid->CreateSRV({ .Format = pyrDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = 0, .MipLevels = mipCount } });

			for (uint32_t i = 0u; i < kRadiancePyramidMips; ++i)
				uavRadiancePyramid[i] = nullptr;
			for (uint32_t i = 0u; i < mipCount; ++i) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC mipUavDesc{
					.Format = pyrDesc.Format,
					.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MipSlice = i }
				};
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texRadiancePyramid->resource.get(), &mipUavDesc, uavRadiancePyramid[i].put()));
				Util::SetResourceName(uavRadiancePyramid[i].get(), "RadianceCascadesGI::RadiancePyramid UAV mip%u", i);
			}

			auto makeFullRes = [&](DXGI_FORMAT a_fmt, const char* a_name) {
				D3D11_TEXTURE2D_DESC desc{
					.Width = a_fullW,
					.Height = a_fullH,
					.MipLevels = 1,
					.ArraySize = 1,
					.Format = a_fmt,
					.SampleDesc = { 1, 0 },
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
					.CPUAccessFlags = 0,
					.MiscFlags = 0
				};
				auto tex = eastl::make_unique<Texture2D>(desc, a_name);
				tex->CreateSRV({ .Format = a_fmt,
					.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
				tex->CreateUAV({ .Format = a_fmt,
					.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MipSlice = 0 } });
				return tex;
			};

			// Outputs matching DeferredCompositeCS t10-t13 contract:
			// AO (R8_UNORM), L1 SH Y (R16G16B16A16_FLOAT), CoCg (R16G16_FLOAT), Glossy Specular (R16G16B16A16_FLOAT)
			texAo[0] = makeFullRes(DXGI_FORMAT_R8_UNORM, "RadianceCascadesGI::AO[0]");
			texAo[1] = makeFullRes(DXGI_FORMAT_R8_UNORM, "RadianceCascadesGI::AO[1]");
			texAoFiltered = makeFullRes(DXGI_FORMAT_R8_UNORM, "RadianceCascadesGI::AOFiltered");

			texIlY[0] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::IlY[0]");
			texIlY[1] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::IlY[1]");
			texIlYFiltered = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::IlYFiltered");

			texIlCoCg[0] = makeFullRes(DXGI_FORMAT_R16G16_FLOAT, "RadianceCascadesGI::IlCoCg[0]");
			texIlCoCg[1] = makeFullRes(DXGI_FORMAT_R16G16_FLOAT, "RadianceCascadesGI::IlCoCg[1]");
			texIlCoCgFiltered = makeFullRes(DXGI_FORMAT_R16G16_FLOAT, "RadianceCascadesGI::IlCoCgFiltered");

			texSpecular[0] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::Specular[0]");
			texSpecular[1] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::Specular[1]");
			texSpecularFiltered = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::SpecularFiltered");

			texPrevDepth[0] = makeFullRes(DXGI_FORMAT_R16_FLOAT, "RadianceCascadesGI::PrevDepth[0]");
			texPrevDepth[1] = makeFullRes(DXGI_FORMAT_R16_FLOAT, "RadianceCascadesGI::PrevDepth[1]");

			historyIdx = 0u;
			queuedResetHistory = true;
			outputReady = false;
		} catch (...) {
			logger::error("[RadianceCascadesGI] Failed to allocate full-res GI output textures");
			ReleaseWorkingTextures();
			return false;
		}
	}

	return EnsureCascadeAtlases(a_fullW, a_fullH);
}

void RadianceCascadesGI::ReleaseWorkingTextures()
{
	texRadiancePyramid = nullptr;
	for (auto& uav : uavRadiancePyramid)
		uav = nullptr;

	texCascadeTrace = nullptr;
	texCascadeMerged[0] = nullptr;
	texCascadeMerged[1] = nullptr;
	texProbeDepth[0] = nullptr;
	texProbeDepth[1] = nullptr;
	texDebugCascade = nullptr;

	texAo[0] = nullptr;
	texAo[1] = nullptr;
	texIlY[0] = nullptr;
	texIlY[1] = nullptr;
	texIlCoCg[0] = nullptr;
	texIlCoCg[1] = nullptr;
	texSpecular[0] = nullptr;
	texSpecular[1] = nullptr;
	texPrevDepth[0] = nullptr;
	texPrevDepth[1] = nullptr;

	texAoFiltered = nullptr;
	texIlYFiltered = nullptr;
	texIlCoCgFiltered = nullptr;
	texSpecularFiltered = nullptr;

	allocatedAtlasWidth = 0u;
	allocatedAtlasHeight = 0u;
	allocatedProbeWidth = 0u;
	allocatedProbeHeight = 0u;
	outputReady = false;
	queuedResetHistory = true;
}

void RadianceCascadesGI::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	logger::debug("[RadianceCascadesGI] Creating constant buffer and samplers");
	cascadeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<RadianceCascadesCB>(), "RadianceCascadesGI::CB");

	{
		D3D11_SAMPLER_DESC samplerDesc{
			.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0.0f,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
		Util::SetResourceName(pointClampSampler.get(), "RadianceCascadesGI::PointClampSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "RadianceCascadesGI::LinearClampSampler");

		// PhysicalSky sky-view LUT wraps azimuth (U) and clamps zenith (V)
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, skyWrapLinearSampler.put()));
		Util::SetResourceName(skyWrapLinearSampler.get(), "RadianceCascadesGI::SkyWrapLinearSampler");
	}

	if (renderer) {
		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		if (mainTex.texture) {
			D3D11_TEXTURE2D_DESC mainDesc{};
			mainTex.texture->GetDesc(&mainDesc);
			fullWidth = mainDesc.Width;
			fullHeight = mainDesc.Height;
			if (settings.Enabled)
				EnsureWorkingTextures(fullWidth, fullHeight);
		}
	}

	CompileComputeShaders();
}

void RadianceCascadesGI::ClearShaderCache()
{
	queuedResetHistory = true;
	outputReady = false;
	prepareRadianceCS = nullptr;
	traceCascadeCS = nullptr;
	mergeCascadeCS = nullptr;
	resolveGICS = nullptr;
	bilateralFilterCS = nullptr;
	CompileComputeShaders();
}

void RadianceCascadesGI::CompileComputeShaders()
{
	std::vector<std::pair<const char*, const char*>> traceDefines;
	if (globals::features::skylighting.loaded)
		traceDefines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::physicalSky.loaded)
		traceDefines.push_back({ "PHYSICAL_SKY", "" });
	if (globals::features::dynamicCubemaps.loaded)
		traceDefines.push_back({ "DYNAMIC_CUBEMAPS", "" });

	auto compile = [](const wchar_t* a_relPath, const std::vector<std::pair<const char*, const char*>>& a_defines, winrt::com_ptr<ID3D11ComputeShader>& a_out) {
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_relPath, a_defines, "cs_5_0")))
			a_out.attach(raw);
	};

	compile(L"Data\\Shaders\\RadianceCascadesGI\\PrepareRadiance.cs.hlsl", {}, prepareRadianceCS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\TraceCascade.cs.hlsl", traceDefines, traceCascadeCS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\MergeCascade.cs.hlsl", {}, mergeCascadeCS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\ResolveGI.cs.hlsl", {}, resolveGICS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\BilateralFilter.cs.hlsl", {}, bilateralFilterCS);

	recompileFlag = false;
}

bool RadianceCascadesGI::ShadersOK() const
{
	return prepareRadianceCS && traceCascadeCS && mergeCascadeCS && resolveGICS && bilateralFilterCS;
}

RadianceCascadesGI::WorldSceneProxyBindings RadianceCascadesGI::QueryWorldSceneProxy() const
{
	if (!settings.UseWorldSceneProxy)
		return {};

	if (worldSceneProxyProvider)
		return worldSceneProxyProvider();

#if defined(ROGUE_STREAMLOD_WORLD_PROXY_AVAILABLE)
	// Phase 2A integration connects StreamLOD::GetWorldSceneProxy() here.
	if (globals::features::streamLOD.loaded) {
		const auto snap = globals::features::streamLOD.GetWorldSceneProxy();
		return WorldSceneProxyBindings{
			.valid = snap.valid,
			.terrainHeightSRV = snap.terrainHeightSRV,
			.terrainAlbedoSRV = snap.terrainAlbedoSRV,
			.terrainOriginAndScale = snap.terrainOriginAndScale,
			.terrainHeightMinMax = snap.terrainHeightMinMax,
			.proxyBoundsSRV = snap.proxyBoundsSRV,
			.proxyPrimitiveCount = snap.proxyPrimitiveCount
		};
	}
#endif

	return {};
}

bool RadianceCascadesGI::TryExecuteDX12CascadeTrace(const DX12TraceDispatchDesc& a_desc)
{
	(void)a_desc;
#if defined(ROGUE_DX12_BRIDGE_AVAILABLE)
	// Phase 2A integration hooks DX12Bridge::GetSingleton() + DX12ShaderCache::GetSingleton()
	// to dispatch Data\Shaders\RadianceCascadesGI\DX12\RadianceCascadeTrace_SM66.cs.hlsl (cs_6_6).
	if (!settings.PreferDX12Compute)
		return false;
#endif
	return false;
}

void RadianceCascadesGI::ClearInactiveOutputs()
{
	outputReady = false;
	queuedResetHistory = true;
	dx12ActiveThisFrame = false;
	worldProxyActiveThisFrame = false;
	worldProxyCountThisFrame = 0u;

	if (texAo[0])
		ReleaseWorkingTextures();
}

GIOutputs RadianceCascadesGI::GetGIOutputs() const
{
	GIOutputs outputs{};
	if (!outputReady || !IsGIActive() || GetActiveGIBackend() != this || globals::state->IsFlatWorldMapOpen())
		return outputs;

	const bool useFiltered = settings.EnableBilateralFilter && texAoFiltered && texIlYFiltered && texIlCoCgFiltered;
	if (useFiltered) {
		outputs.ao = texAoFiltered->srv.get();
		outputs.ilYSh = texIlYFiltered->srv.get();
		outputs.ilCoCg = texIlCoCgFiltered->srv.get();
		outputs.specular = (settings.EnableSpecularGI && texSpecularFiltered) ? texSpecularFiltered->srv.get() : nullptr;
		outputs.valid = true;
		return outputs;
	}

	if (!texAo[historyIdx] || !texIlY[historyIdx] || !texIlCoCg[historyIdx])
		return outputs;

	outputs.ao = texAo[historyIdx]->srv.get();
	outputs.ilYSh = texIlY[historyIdx]->srv.get();
	outputs.ilCoCg = texIlCoCg[historyIdx]->srv.get();
	outputs.specular = (settings.EnableSpecularGI && texSpecular[historyIdx]) ? texSpecular[historyIdx]->srv.get() : nullptr;
	outputs.valid = true;
	return outputs;
}

void RadianceCascadesGI::DrawRadianceCascades()
{
	outputReady = false;
	dx12ActiveThisFrame = false;

	auto* imageSpaceManager = globals::game::imageSpaceManager;
	if (imageSpaceManager) {
		if (auto* ssaoBlur = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH)
			ssaoBlur->enableSAO = settings.EnableVanillaSSAO;
	}

	if (recompileFlag)
		ClearShaderCache();

	if (!IsGIActive() || globals::state->IsFlatWorldMapOpen()) {
		queuedResetHistory = true;
		if (!settings.Enabled && texAo[0])
			ReleaseWorkingTextures();
		return;
	}

	auto* device = globals::d3d::device;
	auto* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	if (!device || !context || !renderer || !cascadeCB || !globals::state || !globals::state->sharedDataCB || !globals::state->featureDataCB)
		return;

	auto rts = renderer->GetRuntimeData().renderTargets;
	auto mainTarget = rts[globals::deferred->forwardRenderTargets[0]];
	if (!mainTarget.texture || !mainTarget.SRV)
		return;

	D3D11_TEXTURE2D_DESC mainDesc{};
	mainTarget.texture->GetDesc(&mainDesc);
	if (!EnsureWorkingTextures(mainDesc.Width, mainDesc.Height))
		return;

	// Build/refresh the shared dual-channel Hi-Z pyramid (closest depth in .g) for near-field cascades.
	const bool hiZReady = globals::hiZPyramid && globals::hiZPyramid->Build(device, context, true);
	ID3D11ShaderResourceView* hiZSRV = hiZReady ? globals::hiZPyramid->GetSRV() : nullptr;
	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	if (!depthSRV)
		return;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI");

	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("RadianceCascadesGI");

	const uint32_t frame = globals::state->frameCount;
	bool resetHistory = queuedResetHistory.exchange(false);
	if (globals::state->ShouldResetHistory() || frame != lastDrawnFrame + 1u)
		resetHistory = true;
	lastDrawnFrame = frame;

	const float2 texRes{ static_cast<float>(fullWidth), static_cast<float>(fullHeight) };
	float2 dynRes = Util::ConvertToDynamic(texRes);
	dynRes.x = std::max(1.0f, std::floor(dynRes.x));
	dynRes.y = std::max(1.0f, std::floor(dynRes.y));
	const uint32_t activeW = static_cast<uint32_t>(dynRes.x);
	const uint32_t activeH = static_cast<uint32_t>(dynRes.y);

	const auto& skylighting = globals::features::skylighting;
	const auto& physSky = globals::features::physicalSky;
	const auto& dynamicCubemaps = globals::features::dynamicCubemaps;

	const bool skylightingReady = settings.UseSkylighting && skylighting.loaded && skylighting.texProbeArray && skylighting.texProbeCoverage && skylighting.texZenithOcclusion;
	const bool physSkyReady = physSky.loaded && physSky.IsRendering() && physSky.texSvLut;
	const bool dynCubeReady = dynamicCubemaps.loaded && dynamicCubemaps.envTexture && dynamicCubemaps.envReflectionsTexture;

	const WorldSceneProxyBindings worldProxy = QueryWorldSceneProxy();
	worldProxyActiveThisFrame = worldProxy.valid && (worldProxy.terrainHeightSRV || (worldProxy.proxyBoundsSRV && worldProxy.proxyPrimitiveCount > 0u));
	worldProxyCountThisFrame = worldProxyActiveThisFrame ? worldProxy.proxyPrimitiveCount : 0u;

	const uint32_t cascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	const uint32_t nearCascades = std::clamp(settings.NearFieldCascades, 1u, std::min(3u, cascadeCount));
	const uint32_t hizMips = hiZReady ? globals::hiZPyramid->GetMipCount() : 1u;

	RadianceCascadesCB cbData{};
	cbData.PrevViewProjUnjittered = globals::game::frameBufferCached.GetCameraPreviousViewProjUnjittered();
	cbData.TexDim = texRes;
	cbData.RcpTexDim = float2{ 1.0f / texRes.x, 1.0f / texRes.y };
	cbData.FrameDim = dynRes;
	cbData.RcpFrameDim = float2{ 1.0f / dynRes.x, 1.0f / dynRes.y };
	cbData.HiZTexDim = DirectX::XMUINT2{
		hiZReady ? globals::hiZPyramid->GetPaddedWidth() : 1u,
		hiZReady ? globals::hiZPyramid->GetPaddedHeight() : 1u
	};
	cbData.HiZMipCount = hiZReady ? (hizMips + 2u) : 1u;
	cbData.FrameIndex = frame;
	cbData.CascadeCount = cascadeCount;
	cbData.BaseProbeSpacing = settings.BaseProbeSpacing;
	cbData.BaseAngularRes = kBaseAngularRes;
	cbData.NearFieldCascades = nearCascades;
	cbData.RaySteps = settings.RaySteps;
	cbData.AtlasTexDim = float2{ static_cast<float>(allocatedAtlasWidth), static_cast<float>(allocatedAtlasHeight) };
	cbData.RcpAtlasTexDim = float2{ 1.0f / static_cast<float>(allocatedAtlasWidth), 1.0f / static_cast<float>(allocatedAtlasHeight) };
	cbData.BaseIntervalLength = settings.BaseIntervalLength;
	cbData.Thickness = settings.Thickness;
	cbData.NormalBias = settings.NormalBias;
	cbData.DepthFadeStart = settings.DepthFadeRange.x;
	cbData.DepthFadeEnd = std::max(settings.DepthFadeRange.y, settings.DepthFadeRange.x + 1.0f);
	cbData.GIStrength = settings.GIStrength;
	cbData.GISaturation = settings.GISaturation;
	cbData.AOPower = settings.AOPower;
	cbData.SpecularStrength = settings.SpecularStrength;
	cbData.SkyRadianceWeight = settings.SkyRadianceWeight;
	cbData.SkylightingWeight = settings.SkylightingWeight;
	cbData.WorldProxyWeight = settings.WorldProxyWeight;
	cbData.TemporalBlend = settings.TemporalBlend;
	cbData.BilateralDepthSigma = settings.BilateralDepthSigma;
	cbData.BilateralNormalPower = settings.BilateralNormalPower;
	cbData.InteriorFallbackWeight = settings.InteriorFallbackWeight;
	cbData.EnableSpecularGI = settings.EnableSpecularGI ? 1u : 0u;
	cbData.EnableSkylighting = skylightingReady ? 1u : 0u;
	cbData.EnablePhysicalSky = physSkyReady ? 1u : 0u;
	cbData.EnableDynamicCubemaps = dynCubeReady ? 1u : 0u;
	cbData.UseWorldSceneProxy = worldProxyActiveThisFrame ? 1u : 0u;
	cbData.WorldProxyPrimitiveCount = worldProxyCountThisFrame;
	cbData.ResetHistory = resetHistory ? 1u : 0u;
	cbData.ActiveBackendMode = 0u;
	cbData.TerrainOriginAndScale = worldProxy.terrainOriginAndScale;
	cbData.TerrainHeightMinMax = worldProxy.terrainHeightMinMax;
	cbData.DepthFadeScaleConst = 1.0f / (cbData.DepthFadeEnd - cbData.DepthFadeStart);
	cbData.Pad0 = 0.0f;

	auto normalRoughness = rts[NORMALROUGHNESS];
	auto motionVectors = rts[RE::RENDER_TARGET::kMOTION_VECTOR];

	auto* cbPtr = cascadeCB->CB();
	ID3D11Buffer* sharedBuffers[2] = {
		globals::state->sharedDataCB->CB(),
		globals::state->featureDataCB->CB()
	};
	auto* perFrameBuf = *globals::game::perFrame;
	std::array<ID3D11SamplerState*, 3> samplers = {
		pointClampSampler.get(),
		linearClampSampler.get(),
		skyWrapLinearSampler.get()
	};

	context->CSSetConstantBuffers(1, 1, &cbPtr);
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	context->CSSetConstantBuffers(12, 1, &perFrameBuf);
	context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());

	auto resetViews = [&]() {
		ID3D11ShaderResourceView* nullSRVs[10] = {};
		ID3D11UnorderedAccessView* nullUAVs[6] = {};
		context->CSSetShaderResources(0, 10, nullSRVs);
		context->CSSetShaderResources(16, 3, nullSRVs);
		context->CSSetShaderResources(21, 2, nullSRVs);
		context->CSSetShaderResources(25, 3, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 6, nullUAVs, nullptr);
	};

	// Pass 1: Build half-res 5-mip sky-masked linear radiance pyramid from kMAIN.
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - PrepareRadiance");
		globals::profiler->BeginPass("RadianceCascadesGI::PrepareRadiance");

		cascadeCB->Update(cbData);
		resetViews();

		std::array<ID3D11ShaderResourceView*, 2> srvs = { mainTarget.SRV, depthSRV };
		std::array<ID3D11UnorderedAccessView*, kRadiancePyramidMips> uavs{};
		for (uint32_t i = 0u; i < kRadiancePyramidMips; ++i)
			uavs[i] = uavRadiancePyramid[i].get();

		context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
		context->CSSetShader(prepareRadianceCS.get(), nullptr, 0);

		const uint32_t halfW = (activeW + 1u) / 2u;
		const uint32_t halfH = (activeH + 1u) / 2u;
		context->Dispatch((halfW + 15u) / 16u, (halfH + 15u) / 16u, 1u);

		resetViews();
		globals::profiler->EndPass();
	}

	// Pass 2 & 3: Trace cascades far-to-near (C-1 -> 0) and merge into interval-preserving merged atlas.
	uint32_t mergedReadIdx = 0u;
	uint32_t mergedWriteIdx = 1u;
	uint32_t depthReadIdx = 0u;
	uint32_t depthWriteIdx = 1u;

	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - Trace & Merge Cascades");
		globals::profiler->BeginPass("RadianceCascadesGI::TraceAndMerge");

		const uint32_t inspectedCascade = static_cast<uint32_t>(std::clamp(debugCascadeIndex, 0, static_cast<int>(cascadeCount) - 1));

		for (int c = static_cast<int>(cascadeCount) - 1; c >= 0; --c) {
			const uint32_t cascadeIdx = static_cast<uint32_t>(c);
			const CascadeDims currDims = ComputeCascadeDims(cascadeIdx, activeW, activeH);
			const CascadeDims nextDims = (cascadeIdx + 1u < cascadeCount) ?
			                                 ComputeCascadeDims(cascadeIdx + 1u, activeW, activeH) :
			                                 currDims;

			cbData.CascadeIndex = cascadeIdx;
			cbData.ProbeGridDim = DirectX::XMUINT2{ currDims.probeW, currDims.probeH };
			cbData.NextProbeGridDim = DirectX::XMUINT2{ nextDims.probeW, nextDims.probeH };
			cbData.AngularRes = currDims.angularRes;
			cbData.NextAngularRes = nextDims.angularRes;
			cascadeCB->Update(cbData);

			const bool isOutermost = (cascadeIdx == cascadeCount - 1u);
			Texture2D* traceOutputTex = isOutermost ? texCascadeMerged[mergedWriteIdx].get() : texCascadeTrace.get();

			// Try optional DX12 SM 6.6+ compute acceleration hook first; fall back seamlessly to DX11 SM 5.0.
			DX12TraceDispatchDesc dx12Desc{
				.cascadeIndex = cascadeIdx,
				.probeGridX = currDims.probeW,
				.probeGridY = currDims.probeH,
				.angularRes = currDims.angularRes,
				.constantBuffer = cbPtr,
				.depthSRV = depthSRV,
				.normalRoughnessSRV = normalRoughness.SRV,
				.hiZSRV = hiZSRV,
				.radiancePyramidSRV = texRadiancePyramid->srv.get(),
				.outCascadeAtlasTex = traceOutputTex->resource.get(),
				.outProbeDepthTex = texProbeDepth[depthWriteIdx]->resource.get()
			};

			if (settings.PreferDX12Compute && TryExecuteDX12CascadeTrace(dx12Desc)) {
				dx12ActiveThisFrame = true;
			} else {
				resetViews();

				std::array<ID3D11ShaderResourceView*, 9> traceSRVs = {
					depthSRV,                                                          // t0 DepthTexture
					normalRoughness.SRV,                                               // t1 NormalRoughnessTexture
					hiZSRV,                                                            // t2 HiZPyramidTexture
					texRadiancePyramid->srv.get(),                                     // t3 RadiancePyramidTexture
					nullptr,                                                           // t4 reserved
					nullptr,                                                           // t5 reserved
					nullptr,                                                           // t6 reserved
					nullptr,                                                           // t7 reserved
					skylightingReady ? skylighting.texProbeArray->srv.get() : nullptr  // t8 SkylightingProbeArray
				};
				std::array<ID3D11ShaderResourceView*, 3> skySRVs = {
					physSkyReady ? physSky.texSvLut->srv.get() : nullptr,                       // t16 PhysSkySvLut
					dynCubeReady ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr,  // t17 EnvReflectionsTexture
					dynCubeReady ? dynamicCubemaps.envTexture->srv.get() : nullptr              // t18 EnvTexture
				};
				std::array<ID3D11ShaderResourceView*, 2> skyCoverageSRVs = {
					skylightingReady ? skylighting.texProbeCoverage->srv.get() : nullptr,   // t21 SkylightingProbeCoverage
					skylightingReady ? skylighting.texZenithOcclusion->srv.get() : nullptr  // t22 SkylightingZenithDepth
				};
				std::array<ID3D11ShaderResourceView*, 3> proxySRVs = {
					worldProxyActiveThisFrame ? worldProxy.terrainHeightSRV : nullptr,  // t25 WorldTerrainHeight
					worldProxyActiveThisFrame ? worldProxy.terrainAlbedoSRV : nullptr,  // t26 WorldTerrainAlbedo
					worldProxyActiveThisFrame ? worldProxy.proxyBoundsSRV : nullptr     // t27 WorldProxyPrimitives
				};

				std::array<ID3D11UnorderedAccessView*, 2> traceUAVs = {
					traceOutputTex->uav.get(),
					texProbeDepth[depthWriteIdx]->uav.get()
				};

				context->CSSetShaderResources(0, static_cast<UINT>(traceSRVs.size()), traceSRVs.data());
				context->CSSetShaderResources(16, static_cast<UINT>(skySRVs.size()), skySRVs.data());
				context->CSSetShaderResources(21, static_cast<UINT>(skyCoverageSRVs.size()), skyCoverageSRVs.data());
				context->CSSetShaderResources(25, static_cast<UINT>(proxySRVs.size()), proxySRVs.data());
				context->CSSetUnorderedAccessViews(0, static_cast<UINT>(traceUAVs.size()), traceUAVs.data(), nullptr);
				context->CSSetShader(traceCascadeCS.get(), nullptr, 0);

				context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				resetViews();
			}

			// Merge cascade c (texCascadeTrace) with already-merged cascade c+1 (texCascadeMerged[mergedReadIdx])
			if (!isOutermost) {
				std::array<ID3D11ShaderResourceView*, 4> mergeSRVs = {
					texCascadeTrace->srv.get(),
					texCascadeMerged[mergedReadIdx]->srv.get(),
					texProbeDepth[depthWriteIdx]->srv.get(),
					texProbeDepth[depthReadIdx]->srv.get()
				};
				ID3D11UnorderedAccessView* mergeUAV = texCascadeMerged[mergedWriteIdx]->uav.get();

				context->CSSetShaderResources(0, static_cast<UINT>(mergeSRVs.size()), mergeSRVs.data());
				context->CSSetUnorderedAccessViews(0, 1, &mergeUAV, nullptr);
				context->CSSetShader(mergeCascadeCS.get(), nullptr, 0);

				context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				resetViews();
			}

			if (cascadeIdx == inspectedCascade && texDebugCascade) {
				context->CopyResource(texDebugCascade->resource.get(), texCascadeMerged[mergedWriteIdx]->resource.get());
			}

			std::swap(mergedReadIdx, mergedWriteIdx);
			std::swap(depthReadIdx, depthWriteIdx);
		}

		finalMergedIdx = mergedReadIdx;
		globals::profiler->EndPass();
	}

	// Pass 4: Integrate Cascade 0 probes into L1 SH Y, CoCg, Directional AO, and Glossy Specular.
	const uint32_t prevHistIdx = historyIdx;
	const uint32_t currHistIdx = historyIdx ^ 1u;
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - ResolveGI");
		globals::profiler->BeginPass("RadianceCascadesGI::ResolveGI");

		const CascadeDims c0Dims = ComputeCascadeDims(0u, activeW, activeH);
		cbData.CascadeIndex = 0u;
		cbData.ProbeGridDim = DirectX::XMUINT2{ c0Dims.probeW, c0Dims.probeH };
		cbData.AngularRes = c0Dims.angularRes;
		cbData.ActiveBackendMode = dx12ActiveThisFrame ? 1u : 0u;
		cascadeCB->Update(cbData);

		resetViews();
		std::array<ID3D11ShaderResourceView*, 10> resolveSRVs = {
			texCascadeMerged[finalMergedIdx]->srv.get(),  // t0 Cascade0Merged
			texProbeDepth[depthReadIdx]->srv.get(),       // t1 Cascade0ProbeDepth
			depthSRV,                                     // t2 DepthTexture
			normalRoughness.SRV,                          // t3 NormalRoughnessTexture
			motionVectors.SRV,                            // t4 MotionVectorTexture
			texAo[prevHistIdx]->srv.get(),                // t5 PrevAo
			texIlY[prevHistIdx]->srv.get(),               // t6 PrevIlY
			texIlCoCg[prevHistIdx]->srv.get(),            // t7 PrevIlCoCg
			texSpecular[prevHistIdx]->srv.get(),          // t8 PrevSpecular
			texPrevDepth[prevHistIdx]->srv.get()          // t9 PrevDepth
		};
		std::array<ID3D11UnorderedAccessView*, 5> resolveUAVs = {
			texAo[currHistIdx]->uav.get(),
			texIlY[currHistIdx]->uav.get(),
			texIlCoCg[currHistIdx]->uav.get(),
			texSpecular[currHistIdx]->uav.get(),
			texPrevDepth[currHistIdx]->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(resolveSRVs.size()), resolveSRVs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(resolveUAVs.size()), resolveUAVs.data(), nullptr);
		context->CSSetShader(resolveGICS.get(), nullptr, 0);

		context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);
		resetViews();
		historyIdx = currHistIdx;

		globals::profiler->EndPass();
	}

	// Pass 5: Light-touch edge-preserving joint bilateral filter (zero temporal lag).
	if (settings.EnableBilateralFilter) {
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - BilateralFilter");
		globals::profiler->BeginPass("RadianceCascadesGI::BilateralFilter");

		resetViews();
		std::array<ID3D11ShaderResourceView*, 6> filterSRVs = {
			depthSRV,
			normalRoughness.SRV,
			texAo[historyIdx]->srv.get(),
			texIlY[historyIdx]->srv.get(),
			texIlCoCg[historyIdx]->srv.get(),
			texSpecular[historyIdx]->srv.get()
		};
		std::array<ID3D11UnorderedAccessView*, 4> filterUAVs = {
			texAoFiltered->uav.get(),
			texIlYFiltered->uav.get(),
			texIlCoCgFiltered->uav.get(),
			texSpecularFiltered->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(filterSRVs.size()), filterSRVs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(filterUAVs.size()), filterUAVs.data(), nullptr);
		context->CSSetShader(bilateralFilterCS.get(), nullptr, 0);

		context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);
		resetViews();

		globals::profiler->EndPass();
	}

	// Cleanup compute pipeline state
	resetViews();
	ID3D11Buffer* nullCB = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullCB);
	samplers.fill(nullptr);
	context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
	context->CSSetShader(nullptr, nullptr, 0);

	outputReady = true;

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

#undef I18N_KEY_PREFIX
