#include "SunRays.h"

#include "Features/CloudShadows.h"
#include "Features/PhysicalSky.h"
#include "Features/PostProcessing.h"
#include "Features/ReverseZ.h"
#include "Features/SkySync.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Profiler.h"
#include "RasterPass.h"
#include "State.h"
#include "Util.h"
#include "Utils/ColorSpace.h"
#include "Utils/DebugView.h"
#include "Utils/Moon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>

#define I18N_KEY_PREFIX "feature.post_processing.sun_rays."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SunRays::Settings,
	EnableSun,
	EnableMoon,
	SunIntensity,
	MoonIntensity,
	SkyColorMix,
	Density,
	Falloff,
	Quality,
	RayStyle,
	UseLinearMath)

namespace
{
	float SanitizeFloat(float a_value, float a_fallback, float a_min, float a_max)
	{
		return std::clamp(std::isfinite(a_value) ? a_value : a_fallback, a_min, a_max);
	}

	float3 SRGBToLinearSafe(const float3& a_color)
	{
		return {
			Util::ColorSpace::SRGBToLinear(std::max(a_color.x, 0.0f)),
			Util::ColorSpace::SRGBToLinear(std::max(a_color.y, 0.0f)),
			Util::ColorSpace::SRGBToLinear(std::max(a_color.z, 0.0f))
		};
	}

	float ScaleBlurFactor(float a_base, float a_density)
	{
		if (a_base >= 0.999f)
			return std::clamp(a_base * a_density, 0.05f, 1.0f);
		return std::clamp(1.0f - std::pow(1.0f - a_base, a_density), 0.02f, 1.0f);
	}
}

void SunRays::SanitizeSettings()
{
	const Settings defaults{};
	settings.SunIntensity = SanitizeFloat(settings.SunIntensity, defaults.SunIntensity, 0.0f, 10.0f);
	settings.MoonIntensity = SanitizeFloat(settings.MoonIntensity, defaults.MoonIntensity, 0.0f, 10.0f);
	settings.SkyColorMix = SanitizeFloat(settings.SkyColorMix, defaults.SkyColorMix, 0.0f, 1.0f);
	settings.Density = SanitizeFloat(settings.Density, defaults.Density, 0.2f, 3.0f);
	settings.Falloff = SanitizeFloat(settings.Falloff, defaults.Falloff, 0.2f, 4.0f);
	settings.Quality = std::clamp(settings.Quality, kMinQuality, kMaxQuality);
	settings.RayStyle = std::clamp(settings.RayStyle, kMinRayStyle, kMaxRayStyle);
}

void SunRays::DrawSettings()
{
	auto tooltip = [](const char* a_text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(a_text);
	};

	ImGui::SeparatorText(T(TKEY("section_sources"), "Light Sources"));

	ImGui::Checkbox(T(TKEY("enable_sun"), "Enable Sun Shafts"), &settings.EnableSun);
	tooltip(T(TKEY("enable_sun_tooltip"), "Render screen-space light shafts streaming from the sun during the day."));

	ImGui::SliderFloat(T(TKEY("sun_intensity"), "Sun Intensity"), &settings.SunIntensity, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("sun_intensity_tooltip"), "Linear HDR radiance multiplier for daytime sun shafts."));

	ImGui::Checkbox(T(TKEY("enable_moon"), "Enable Moon Shafts"), &settings.EnableMoon);
	tooltip(T(TKEY("enable_moon_tooltip"), "Render screen-space light shafts from Masser or Secunda at night when the sun is hidden."));

	ImGui::SliderFloat(T(TKEY("moon_intensity"), "Moon Intensity"), &settings.MoonIntensity, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("moon_intensity_tooltip"), "Linear HDR radiance multiplier for nighttime moon shafts."));

	ImGui::SliderFloat(T(TKEY("sky_color_mix"), "Sky Color Mix"), &settings.SkyColorMix, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("sky_color_mix_tooltip"), "Amount of horizon sky color blended into sun shafts."));

	ImGui::SeparatorText(T(TKEY("section_shape_quality"), "Shaft Shape & Quality"));

	ImGui::SliderFloat(T(TKEY("density"), "Density"), &settings.Density, 0.2f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("density_tooltip"), "Controls radial blur reach and shaft stretch length."));

	ImGui::SliderFloat(T(TKEY("falloff"), "Falloff"), &settings.Falloff, 0.2f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("falloff_tooltip"), "Controls how tightly light shafts focus around the celestial disc and decay with distance."));

	const char* styleLabels[] = {
		T(TKEY("style_classic"), "Classic"),
		T(TKEY("style_extended"), "Extended"),
		T(TKEY("style_uniform"), "Uniform"),
		T(TKEY("style_dramatic"), "Dramatic"),
		T(TKEY("style_fullscreen"), "Full-Screen")
	};
	ImGui::Combo(T(TKEY("ray_style"), "Ray Style"), &settings.RayStyle, styleLabels, IM_ARRAYSIZE(styleLabels));
	tooltip(T(TKEY("ray_style_tooltip"), "Selects the radial blur stretch profile across the three blur passes."));

	const char* qualityLabels[] = {
		T(TKEY("quality_low"), "Low"),
		T(TKEY("quality_medium"), "Medium"),
		T(TKEY("quality_high"), "High")
	};
	ImGui::Combo(T(TKEY("quality"), "Quality"), &settings.Quality, qualityLabels, IM_ARRAYSIZE(qualityLabels));
	tooltip(T(TKEY("quality_tooltip"), "Controls the radial blur sample count per pass."));

	ImGui::Checkbox(T(TKEY("use_linear_math"), "Use Linear Math"), &settings.UseLinearMath);
	tooltip(T(TKEY("use_linear_math_tooltip"), "Blends sun and horizon sky chromaticity linearly. Turn off for richer, squared-saturation sunset shafts."));
}

void SunRays::DrawDebugSection()
{
	{
		Util::SectionCard card("##SunRaysStatus", ICON_TI_SUN, T(TKEY("debug_card_status"), "Active Light Source"));

		const char* sourceLabel = T(TKEY("debug_source_none"), "None");
		switch (debugState.source) {
		case LightSource::Sun:
			sourceLabel = T(TKEY("debug_source_sun"), "Sun");
			break;
		case LightSource::Masser:
			sourceLabel = T(TKEY("debug_source_masser"), "Masser");
			break;
		case LightSource::Secunda:
			sourceLabel = T(TKEY("debug_source_secunda"), "Secunda");
			break;
		default:
			break;
		}

		const char* statusLabel = T(TKEY("debug_status_active"), "Active");
		if (!debugState.active) {
			switch (debugState.skipReason) {
			case SkipReason::Interior:
				statusLabel = T(TKEY("debug_status_interior"), "Skipped (Interior)");
				break;
			case SkipReason::Menu:
				statusLabel = T(TKEY("debug_status_menu"), "Skipped (Menu)");
				break;
			case SkipReason::NoSky:
				statusLabel = T(TKEY("debug_status_no_sky"), "Skipped (No Sky)");
				break;
			case SkipReason::Disabled:
				statusLabel = T(TKEY("debug_status_disabled"), "Skipped (Sources Disabled)");
				break;
			case SkipReason::NoLight:
				statusLabel = T(TKEY("debug_status_no_light"), "Skipped (No Visible Light)");
				break;
			case SkipReason::ZeroIntensity:
				statusLabel = T(TKEY("debug_status_zero_intensity"), "Skipped (Zero Intensity)");
				break;
			case SkipReason::Offscreen:
				statusLabel = T(TKEY("debug_status_offscreen"), "Skipped (Offscreen)");
				break;
			case SkipReason::NoDepth:
				statusLabel = T(TKEY("debug_status_no_depth"), "Skipped (No Depth)");
				break;
			default:
				statusLabel = T(TKEY("debug_status_inactive"), "Inactive");
				break;
			}
		}

		const std::string uvText = debugState.hasScreenUV ?
		                               std::format("{:.3f}, {:.3f}", debugState.lightUV.x, debugState.lightUV.y) :
		                               std::string(T(TKEY("debug_uv_none"), "N/A"));

		const float peak = std::max({ debugState.raysColor.x, debugState.raysColor.y, debugState.raysColor.z, 1.0f });
		const std::optional<ImVec4> colorSwatch = debugState.active ?
		                                              std::optional<ImVec4>(ImVec4(
														  std::clamp(debugState.raysColor.x / peak, 0.0f, 1.0f),
														  std::clamp(debugState.raysColor.y / peak, 0.0f, 1.0f),
														  std::clamp(debugState.raysColor.z / peak, 0.0f, 1.0f),
														  1.0f)) :
		                                              std::nullopt;

		const std::string colorText = debugState.active ?
		                                  std::format("{:.3f}, {:.3f}, {:.3f}", debugState.raysColor.x, debugState.raysColor.y, debugState.raysColor.z) :
		                                  std::string(T(TKEY("debug_color_none"), "0.000, 0.000, 0.000"));

		Util::DrawDebugValueRows("##SunRaysStatusRows", {
															{ T(TKEY("debug_label_source"), "Source"), sourceLabel },
															{ T(TKEY("debug_label_status"), "Status"), statusLabel },
															{ T(TKEY("debug_label_screen_uv"), "Screen UV"), uvText },
															{ T(TKEY("debug_label_visibility"), "Visibility"), Util::DebugNum(debugState.visibility) },
															{ T(TKEY("debug_label_rays_color"), "Linear Color"), colorText, colorSwatch },
														});
	}

	Util::SectionCard card("##SunRaysBuffers", ICON_TI_EYE, T(TKEY("debug_card_buffers"), "Buffers"));
	static float debugRescale = 0.5f;
	ImGui::SliderFloat(T(TKEY("debug_view_resize"), "View Resize"), &debugRescale, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	BUFFER_VIEWER_NODE_TITLE(texB, T(TKEY("buffer_shafts"), "Blurred Shafts (SunRays::TexB)"), debugRescale);
}

void SunRays::RestoreDefaultSettings()
{
	settings = {};
}

void SunRays::LoadSettings(json& o_json)
{
	settings = o_json;
	SanitizeSettings();
}

void SunRays::SaveSettings(json& o_json)
{
	o_json = settings;
}

bool SunRays::EnsureHalfResTextures(uint32_t a_width, uint32_t a_height)
{
	const uint32_t width = std::max(1u, a_width);
	const uint32_t height = std::max(1u, a_height);

	if (texA && texB && texA->desc.Width == width && texA->desc.Height == height)
		return true;

	try {
		const D3D11_TEXTURE2D_DESC texDesc{
			.Width = width,
			.Height = height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};

		const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};

		const D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{
			.Format = texDesc.Format,
			.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		auto newTexA = std::make_unique<Texture2D>(texDesc, "SunRays::TexA");
		newTexA->CreateSRV(srvDesc);
		newTexA->CreateRTV(rtvDesc);

		auto newTexB = std::make_unique<Texture2D>(texDesc, "SunRays::TexB");
		newTexB->CreateSRV(srvDesc);
		newTexB->CreateRTV(rtvDesc);

		texA = std::move(newTexA);
		texB = std::move(newTexB);
		return true;
	} catch (const std::exception& e) {
		logger::error("[PostProcessing::SunRays] Failed to create {}x{} R16F textures: {}", width, height, e.what());
		texA.reset();
		texB.reset();
		return false;
	}
}

void SunRays::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device)
		return;

	logger::debug("[PostProcessing::SunRays] Creating buffers and sampler...");
	sunRaysCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SunRaysCB>(), "SunRays::Constants");

	const D3D11_SAMPLER_DESC samplerDesc{
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.MipLODBias = 0.0f,
		.MaxAnisotropy = 1,
		.ComparisonFunc = D3D11_COMPARISON_NEVER,
		.BorderColor = { 0.0f, 0.0f, 0.0f, 0.0f },
		.MinLOD = 0.0f,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "SunRays::LinearSampler");

	if (auto* renderer = globals::game::renderer) {
		auto& mainCopy = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_COPY];
		if (mainCopy.texture) {
			D3D11_TEXTURE2D_DESC mainDesc{};
			mainCopy.texture->GetDesc(&mainDesc);
			EnsureHalfResTextures((mainDesc.Width + 1u) / 2u, (mainDesc.Height + 1u) / 2u);
		}
	}

	CompileRasterShaders();
}

void SunRays::ClearShaderCache()
{
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&maskPS,
		&blurPS,
		&compositePS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto* shader : shaderPtrs) {
			if (*shader) {
				(*shader)->Release();
				shader->detach();
			}
		}
	}

	CompileRasterShaders();
}

void SunRays::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &maskPS, "sunrays.ps.hlsl", {}, "PS_Mask" },
		{ &blurPS, "sunrays.ps.hlsl", {}, "PS_Blur" },
		{ &compositePS, "sunrays.ps.hlsl", {}, "PS_Composite" },
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\SunRays", {}, shaderInfos);
}

bool SunRays::SelectLight(RE::Sky* a_sky, CelestialLight& a_outLight) const
{
	// The sun disc mask falls off sharply compared to the larger, softer moon discs.
	static constexpr float kSunMaskExponent = 32.0f;
	static constexpr float kMoonMaskExponent = 4.0f;
	static constexpr float kDefaultSunBillboardTan = 425.0f / 400.0f;

	if (!a_sky || !a_sky->root)
		return false;

	const auto& skySync = globals::features::skySync;
	const auto& viewer = a_sky->root->world.translate;

	if (settings.EnableSun && a_sky->sun && a_sky->sun->sunBase) {
		const float sunVisibility = Util::GetSunVisibility(a_sky->sun);
		if (sunVisibility > 0.0f) {
			if (const auto* prop = skyrim_cast<RE::BSSkyShaderProperty*>(a_sky->sun->sunBase->GetGeometryRuntimeData().shaderProperty.get())) {
				const auto& blend = prop->kBlendColor;
				const float sunTan = Util::GetBillboardHalfTan(a_sky->sun->sunBase.get(), viewer, kDefaultSunBillboardTan);
				a_outLight = {
					.source = LightSource::Sun,
					.color = float3(blend.red, blend.green, blend.blue) * blend.alpha,
					.direction = skySync.GetCelestialDirection(a_sky, SkySync::Caster::Sun),
					.billboardTan = sunTan,
					.baseMaskExponent = kSunMaskExponent,
					.visibility = sunVisibility
				};
				return true;
			}
		}
	}

	if (!settings.EnableMoon)
		return false;

	const auto caster = skySync.GetMoonLightCaster(a_sky);
	if (caster != SkySync::Caster::Masser && caster != SkySync::Caster::Secunda)
		return false;

	const bool isMasser = caster == SkySync::Caster::Masser;
	const RE::Moon* moon = isMasser ? a_sky->masser : a_sky->secunda;
	if (!moon || !moon->moonMesh)
		return false;

	const auto& baseColor = isMasser ? Util::Moon::MasserBaseColor : Util::Moon::SecundaBaseColor;
	const auto lightColor = Util::Moon::GetLightColor(
		moon, baseColor,
		skySync.settings.NewMoonIntensity,
		skySync.settings.CrescentMoonIntensity,
		skySync.settings.FullMoonIntensity);
	const float4 rgba = lightColor.GetColor();
	const float moonTan = Util::GetBillboardHalfTan(moon->moonMesh.get(), viewer, 0.0f);

	a_outLight = {
		.source = isMasser ? LightSource::Masser : LightSource::Secunda,
		.color = { rgba.x, rgba.y, rgba.z },
		.direction = skySync.GetCelestialDirection(a_sky, caster),
		.billboardTan = moonTan,
		.baseMaskExponent = kMoonMaskExponent,
		.visibility = std::clamp(lightColor.alpha, 0.0f, 1.0f)
	};
	return true;
}

float3 SunRays::ComputeRaysColor(const CelestialLight& a_light, float a_lightPeak, const float3& a_skyColor) const
{
	static constexpr float kSunGain = 1.5f;
	static constexpr float kSkyGain = 0.5f;
	static constexpr float kSunAmountScale = 3.0f;

	if (a_light.source != LightSource::Sun)
		return SRGBToLinearSafe(a_light.color) * settings.MoonIntensity;

	const float3 tint = (a_light.color + float3(1e-5f)) / a_lightPeak;
	const float multiplier = settings.SunIntensity;
	const float skyMix = settings.SkyColorMix;

	if (settings.UseLinearMath)
		return (SRGBToLinearSafe(tint) + SRGBToLinearSafe(a_skyColor) * skyMix) * multiplier;

	const float sunAmount = std::clamp((a_light.color.x + a_light.color.y + a_light.color.z) * kSunAmountScale, 0.0f, 1.0f);
	const float3 stylizedBase = a_light.color * tint * kSunGain + a_skyColor * tint * (sunAmount * skyMix * kSkyGain);
	return SRGBToLinearSafe(stylizedBase) * multiplier;
}

void SunRays::Draw(TextureInfo& inout_tex)
{
	debugState = {};

	if (!owner || !owner->GetFullscreenVS() || !inout_tex.tex || !inout_tex.srv)
		return;
	if (!AllShadersReady({ &maskPS, &blurPS, &compositePS }))
		return;
	if (!linearSampler || !sunRaysCB)
		return;

	if (Util::IsInterior()) {
		debugState.skipReason = SkipReason::Interior;
		return;
	}

	if (globals::state->IsFullScreenMenuOpen()) {
		debugState.skipReason = SkipReason::Menu;
		return;
	}

	auto* sky = globals::game::sky;
	if (!sky || sky->flags.any(RE::Sky::Flags::kHideSky)) {
		debugState.skipReason = SkipReason::NoSky;
		return;
	}

	if (!settings.EnableSun && !settings.EnableMoon) {
		debugState.skipReason = SkipReason::Disabled;
		return;
	}

	CelestialLight light;
	if (!SelectLight(sky, light)) {
		debugState.skipReason = SkipReason::NoLight;
		return;
	}

	debugState.source = light.source;
	debugState.visibility = light.visibility;

	const float activeIntensity = light.source == LightSource::Sun ? settings.SunIntensity : settings.MoonIntensity;
	const float lightPeak = std::max({ light.color.x, light.color.y, light.color.z });
	if (activeIntensity <= 1e-5f || lightPeak <= 1e-4f || light.billboardTan <= 1e-6f) {
		debugState.skipReason = SkipReason::ZeroIntensity;
		return;
	}

	const auto& fb = globals::game::frameBufferCached;
	const auto viewProj = fb.GetCameraViewProj().Transpose();
	const auto clip = DirectX::SimpleMath::Vector4::Transform(
		DirectX::SimpleMath::Vector4(light.direction.x, light.direction.y, light.direction.z, 0.0f), viewProj);
	if (!std::isfinite(clip.x) || !std::isfinite(clip.y) || !std::isfinite(clip.w) || clip.w <= 1e-6f) {
		debugState.skipReason = SkipReason::Offscreen;
		return;
	}

	// Past this NDC radius the radial blur no longer reaches the visible viewport.
	static constexpr float kMaxLightNdcOffset = 2.5f;
	const float2 lightNdc = { clip.x / clip.w, clip.y / clip.w };
	if (!std::isfinite(lightNdc.x) || !std::isfinite(lightNdc.y)) {
		debugState.skipReason = SkipReason::Offscreen;
		return;
	}

	const float2 lightUV = { lightNdc.x * 0.5f + 0.5f, 0.5f - lightNdc.y * 0.5f };
	debugState.lightUV = lightUV;
	debugState.hasScreenUV = true;

	if (std::max(std::abs(lightNdc.x), std::abs(lightNdc.y)) >= kMaxLightNdcOffset) {
		debugState.skipReason = SkipReason::Offscreen;
		return;
	}

	// Post-upscale, kMAIN depth is upscaled to display resolution; fall back to the pre-upscale depth SRV if null.
	bool depthIsUpscaled = false;
	ID3D11ShaderResourceView* depthSRV = nullptr;
	if (auto* renderer = globals::game::renderer) {
		depthSRV = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV;
		depthIsUpscaled = depthSRV != nullptr;
	}
	if (!depthSRV)
		depthSRV = Util::GetCurrentSceneDepthSRV(false);
	if (!depthSRV) {
		debugState.skipReason = SkipReason::NoDepth;
		return;
	}

	auto* texOutput = owner->GetColorTarget(inout_tex.tex);
	if (!texOutput)
		return;

	const float2 fullSize = { static_cast<float>(texOutput->desc.Width), static_cast<float>(texOutput->desc.Height) };
	const float2 dynSize = Util::ConvertToDynamic(fullSize);
	const uint32_t activeWidth = std::clamp(static_cast<uint32_t>(std::lround(dynSize.x)), 1u, texOutput->desc.Width);
	const uint32_t activeHeight = std::clamp(static_cast<uint32_t>(std::lround(dynSize.y)), 1u, texOutput->desc.Height);
	const uint32_t halfTexWidth = std::max(1u, (texOutput->desc.Width + 1u) / 2u);
	const uint32_t halfTexHeight = std::max(1u, (texOutput->desc.Height + 1u) / 2u);
	const uint32_t halfDynWidth = std::clamp((activeWidth + 1u) / 2u, 1u, halfTexWidth);
	const uint32_t halfDynHeight = std::clamp((activeHeight + 1u) / 2u, 1u, halfTexHeight);

	if (!EnsureHalfResTextures(halfTexWidth, halfTexHeight))
		return;

	// Optional cloud occlusion: vanilla CloudShadows cubemap and/or PhysicalSky volumetric cloud transmittance.
	ID3D11ShaderResourceView* cloudOccSRV = nullptr;
	if (auto& cs = globals::features::cloudShadows;
		cs.loaded && cs.texCubemapCloudOccCopy && cs.texCubemapCloudOccCopy->srv &&
		cs.captureWindow.IsCurrent(globals::state->frameCount)) {
		cloudOccSRV = cs.texCubemapCloudOccCopy->srv.get();
	}

	ID3D11ShaderResourceView* volCloudTrSRV = nullptr;
	if (auto& physSky = globals::features::physicalSky;
		physSky.IsRendering() && physSky.VolumetricCloudsEnabled() && physSky.texVolTr && physSky.texVolTr->srv) {
		volCloudTrSRV = physSky.texVolTr->srv.get();
	}

	const auto& horizon = sky->skyColor[static_cast<size_t>(RE::TESWeather::ColorTypes::kHorizon)];
	const float3 horizonColor = { horizon.red, horizon.green, horizon.blue };
	const float3 raysColor = ComputeRaysColor(light, lightPeak, horizonColor);

	debugState.raysColor = raysColor;
	debugState.active = true;
	debugState.skipReason = SkipReason::None;

	// Quality levels (0 = Low, 1 = Medium, 2 = High) control per-pass radial sample counts.
	static constexpr uint32_t kBlurSteps[3][3] = {
		{ 4u, 5u, 5u },
		{ 5u, 6u, 6u },
		{ 7u, 7u, 7u }
	};
	static constexpr uint32_t kCompositeSteps[3] = { 6u, 7u, 8u };
	static constexpr float kShortBlur[5] = { 0.15f, 0.30f, 0.60f, 0.30f, 0.90f };
	static constexpr float kLongBlur[5] = { 0.40f, 0.70f, 0.60f, 1.00f, 0.90f };

	const int qualityIdx = std::clamp(settings.Quality, kMinQuality, kMaxQuality);
	const int styleIdx = std::clamp(settings.RayStyle, kMinRayStyle, kMaxRayStyle);
	const float density = std::clamp(settings.Density, 0.2f, 3.0f);
	const float falloff = std::clamp(settings.Falloff, 0.2f, 4.0f);
	const float shortBlur = ScaleBlurFactor(kShortBlur[styleIdx], density);
	const float longBlur = ScaleBlurFactor(kLongBlur[styleIdx], density);

	const uint32_t baseFlags =
		(globals::features::reverseZ.IsActive() ? kFlagReverseZ : 0u) |
		(cloudOccSRV ? kFlagHasCloudOcclusion : 0u) |
		(volCloudTrSRV ? kFlagHasVolumetricClouds : 0u);

	const float2 depthUVScale = Util::ConvertToDynamic(float2(1.0f, 1.0f), !depthIsUpscaled);
	const float2 volCloudUVScale = Util::ConvertToDynamic(float2(1.0f, 1.0f), true);

	SunRaysCB cbData{};
	cbData.CameraViewProjInverse = fb.GetCameraViewProjInverse();
	cbData.LightUV = lightUV;
	cbData.UVScale = {
		static_cast<float>(halfDynWidth) / static_cast<float>(halfTexWidth),
		static_cast<float>(halfDynHeight) / static_cast<float>(halfTexHeight)
	};
	cbData.UVMax = {
		(static_cast<float>(halfDynWidth) - 0.5f) / static_cast<float>(halfTexWidth),
		(static_cast<float>(halfDynHeight) - 0.5f) / static_cast<float>(halfTexHeight)
	};
	cbData.LightDirection = { light.direction.x, light.direction.y, light.direction.z };
	cbData.LightBillboardTan = light.billboardTan;
	cbData.RaysColor = raysColor;
	cbData.MaskBrightness = lightPeak;
	cbData.MaskExponent = light.baseMaskExponent * falloff;
	cbData.RadialFalloff = falloff;
	cbData.InvScreenWidth = 1.0f / static_cast<float>(activeWidth);
	cbData.CompositeStepScale = 6.0f * density;
	cbData.DepthUVScale = depthUVScale;
	cbData.VolCloudUVScale = volCloudUVScale;
	cbData.Flags = baseFlags;

	globals::profiler->BeginPass("PostProcessing::SunRays");
	auto* context = globals::d3d::context;
	auto* vs = owner->GetFullscreenVS();

	{
		PostProcessingRaster::RasterPass pass(context);

		ID3D11Buffer* cb = sunRaysCB->CB();
		ID3D11Buffer* sharedDataBuf = globals::state->sharedDataCB->CB();
		ID3D11SamplerState* sampler = linearSampler.get();

		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetConstantBuffers(5, 1, &sharedDataBuf);
		context->PSSetSamplers(0, 1, &sampler);

		std::array<ID3D11ShaderResourceView*, 5> nullSRVs = {};
		const float halfW = static_cast<float>(halfDynWidth);
		const float halfH = static_cast<float>(halfDynHeight);

		// Pass 1: Occluded celestial sky disc mask (half-res -> TexA)
		context->PSSetShaderResources(0, static_cast<UINT>(nullSRVs.size()), nullSRVs.data());
		pass.SetTargets({ texA->rtv.get() }, halfW, halfH);
		sunRaysCB->Update(cbData);
		std::array<ID3D11ShaderResourceView*, 5> maskSRVs = { nullptr, nullptr, depthSRV, cloudOccSRV, volCloudTrSRV };
		context->PSSetShaderResources(0, static_cast<UINT>(maskSRVs.size()), maskSRVs.data());
		pass.SetShaders(vs, maskPS.get());
		pass.Draw();

		// Pass 2: Radial blur 1 (TexA -> TexB)
		cbData.BlurFactor = shortBlur;
		cbData.StepCount = kBlurSteps[qualityIdx][0];
		cbData.Flags = baseFlags;
		sunRaysCB->Update(cbData);
		context->PSSetShaderResources(0, static_cast<UINT>(nullSRVs.size()), nullSRVs.data());
		pass.SetTargets({ texB->rtv.get() }, halfW, halfH);
		ID3D11ShaderResourceView* texASRV = texA->srv.get();
		context->PSSetShaderResources(0, 1, &texASRV);
		pass.SetShaders(vs, blurPS.get());
		pass.Draw();

		// Pass 3: Radial blur 2, weighted & temporally dithered (TexB -> TexA)
		cbData.BlurFactor = longBlur;
		cbData.StepCount = kBlurSteps[qualityIdx][1];
		cbData.Flags = baseFlags | kFlagWeightedSteps | kFlagUseNoise;
		sunRaysCB->Update(cbData);
		context->PSSetShaderResources(0, 1, nullSRVs.data());
		pass.SetTargets({ texA->rtv.get() }, halfW, halfH);
		ID3D11ShaderResourceView* texBSRV = texB->srv.get();
		context->PSSetShaderResources(0, 1, &texBSRV);
		pass.Draw();

		// Pass 4: Radial blur 3, temporally dithered (TexA -> TexB)
		cbData.BlurFactor = shortBlur;
		cbData.StepCount = kBlurSteps[qualityIdx][2];
		cbData.Flags = baseFlags | kFlagUseNoise;
		sunRaysCB->Update(cbData);
		context->PSSetShaderResources(0, 1, nullSRVs.data());
		pass.SetTargets({ texB->rtv.get() }, halfW, halfH);
		context->PSSetShaderResources(0, 1, &texASRV);
		pass.Draw();

		// Pass 5: Full-res additive HDR composite (TexB + Scene -> texOutput)
		cbData.StepCount = kCompositeSteps[qualityIdx];
		cbData.Flags = baseFlags | (qualityIdx == kMinQuality ? kFlagUseNoise : 0u);
		sunRaysCB->Update(cbData);
		context->PSSetShaderResources(0, 1, nullSRVs.data());
		pass.SetTargets({ texOutput->rtv.get() }, static_cast<float>(activeWidth), static_cast<float>(activeHeight));
		std::array<ID3D11ShaderResourceView*, 2> compositeSRVs = { texB->srv.get(), inout_tex.srv };
		context->PSSetShaderResources(0, static_cast<UINT>(compositeSRVs.size()), compositeSRVs.data());
		pass.SetShaders(vs, compositePS.get());
		pass.Draw();

		context->PSSetShaderResources(0, static_cast<UINT>(nullSRVs.size()), nullSRVs.data());
	}

	inout_tex = { texOutput->resource.get(), texOutput->srv.get() };
	globals::profiler->EndPass();
}

#undef I18N_KEY_PREFIX
