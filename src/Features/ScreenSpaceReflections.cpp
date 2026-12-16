#include "ScreenSpaceReflections.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "DX12/DX12Bridge.h"
#include "DX12/DX12RayTracing.h"
#include "DX12/UniversalDenoiser.h"
#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "FeatureOverridePolicy.h"
#include "HiZPyramid.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "ReverseZ.h"
#include "Skylighting.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugSection.h"

#define I18N_KEY_PREFIX "feature.screen_space_reflections."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceReflections::Settings,
	Enabled,
	HalfRes,
	SpecularMult,
	MaxTraceRoughness,
	SpecMaxSteps,
	SpecThickness,
	NormalBias,
	BRDFBias,
	OcclusionStrength,
	UseDynamicCubemapsAsFallback,
	SpecCubemapMult,
	EnableHybridRTFallback,
	HybridRTMaxRoughness,
	HybridRTMaxDistance,
	UseUniversalDenoiser,
	TemporalBlend,
	SpatialBlurRadius,
	E11AmountScale)

////////////////////////////////////////////////////////////////////////////////////

void ScreenSpaceReflections::RestoreDefaultSettings()
{
	settings = {};
	userSettings = settings;
	appliedOverlay = GetExternalOverlay();
	if (appliedOverlay.active) {
		settings.Enabled = appliedOverlay.enabled;
		settings.SpecularMult = appliedOverlay.specularMult;
	}
	resetHistory = true;
	outputReady = false;
}

void ScreenSpaceReflections::DrawSettings()
{
	static bool showAdvanced;
	const auto syncUserSettings = SKSE::stl::scope_exit([this]() noexcept {
		Settings edited = settings;
		if (appliedOverlay.active) {
			edited.Enabled = userSettings.Enabled;
			edited.SpecularMult = userSettings.SpecularMult;
		}
		userSettings = edited;
	});
	const bool managed = appliedOverlay.active;

	if (globals::features::dynamicCubemaps.loaded && !pendingShaders.Pending() && !ShadersOK())
		Util::Text::Error("%s", T(TKEY("compute_shaders_failed_to_compile"), "Compute shaders failed to compile!"));
	if (managed)
		Util::Text::WrappedInfo("%s", T(TKEY("e11_managed"), "The active Effects 11 preset drives Enabled and Specular Multiplier from its [EFFECT] EnableReflection and [REFLECTION] Amount. Hand SSR back on its scene page to use your own values."));
	if (!globals::features::dynamicCubemaps.loaded)
		Util::Text::WrappedWarning("%s", T(TKEY("requires_dynamic_cubemaps"), "Requires Dynamic Cubemaps. Reflections are composited into the cubemap specular, so without it nothing is traced."));

	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced_options"), "Show Advanced Options"), &showAdvanced);

	{
		auto managedGuard = Util::DisableGuard(managed);
		if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled))
			resetHistory = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable screen-space reflections. When disabled, the deferred composite falls back to cubemap-only reflections."));
	}

	{
		auto enabledGuard = Util::DisableGuard(!settings.Enabled);
		if (ImGui::Checkbox(T(TKEY("half_resolution"), "Half Resolution"), &settings.HalfRes))
			resetHistory = true;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("half_resolution_tooltip"), "Trace reflections at half width and half height with a rotating 2x2 subpixel pattern, reconstructed to full resolution by the temporal bilateral denoiser."));
		}
	}

	ImGui::SeparatorText(T(TKEY("visual"), "Visual"));

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);
		{
			auto managedGuard = Util::DisableGuard(managed);
			ImGui::SliderFloat(T(TKEY("specular_multiplier"), "Specular Multiplier"), &settings.SpecularMult, 0.0f, 5.0f, "%.2f");
		}
		if (ImGui::SliderFloat(T(TKEY("max_trace_roughness"), "Max Trace Roughness"), &settings.MaxTraceRoughness, 0.0f, 1.0f, "%.2f"))
			resetHistory = true;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("max_trace_roughness_tooltip"), "Rougher surfaces skip the screen trace and use the cubemap reflection. Lower values keep GPU cost low by tracing only glossy surfaces."));
		}
		ImGui::Checkbox(T(TKEY("use_dynamic_cubemaps_as_fallback"), "Use Dynamic Cubemaps as Fallback"), &settings.UseDynamicCubemapsAsFallback);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_dynamic_cubemaps_as_fallback_tooltip"), "When ray marching misses, fall back to dynamic cubemaps for reflections."));
		}
		{
			auto cubemapGuard = Util::DisableGuard(!settings.UseDynamicCubemapsAsFallback);
			ImGui::SliderFloat(T(TKEY("specular_cubemap_multiplier"), "Specular Cubemap Multiplier"), &settings.SpecCubemapMult, 0.0f, 5.0f, "%.2f");
		}

		if (showAdvanced) {
			ImGui::Separator();
			ImGui::SliderInt(T(TKEY("max_steps"), "Max Steps"), (int*)&settings.SpecMaxSteps, 1, 256, "%d", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.SpecThickness, 0.0f, 50.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.0f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("normal_bias_tooltip"), "Push ray origin along surface normal to avoid self-intersection artifacts."));
			}
			ImGui::SliderFloat(T(TKEY("brdf_bias"), "BRDF Bias"), &settings.BRDFBias, 0.0f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("brdf_bias_tooltip"), "Higher values reduce noise but make reflections more glossy."));
			}
			ImGui::SliderFloat(T(TKEY("occlusion_strength"), "Occlusion Strength"), &settings.OcclusionStrength, 0.0f, 1.0f, "%.2f");
		}
	}

	ImGui::SeparatorText(T(TKEY("hybrid"), "Hybrid Reflections"));
	{
		auto enabledGuard = Util::DisableGuard(!settings.Enabled);
		if (ImGui::Checkbox(T(TKEY("hybrid_rt"), "Hybrid DXR 1.1 Fallback"), &settings.EnableHybridRTFallback))
			resetHistory = true;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("hybrid_rt_tooltip"), "Trace one hardware ray for low-confidence screen reflections. Requires DXR 1.1, Shader Model 6.6 and DXC. Building the scene adds GPU cost when ray-traced GI is off."));
		auto hybridGuard = Util::DisableGuard(!settings.EnableHybridRTFallback);
		ImGui::SliderFloat(T(TKEY("hybrid_roughness"), "Maximum Ray-Traced Roughness"), &settings.HybridRTMaxRoughness, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("hybrid_distance"), "Maximum Ray Distance"), &settings.HybridRTMaxDistance, 1.f, 16384.f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::Checkbox(T(TKEY("universal_denoiser"), "Use Universal Denoiser"), &settings.UseUniversalDenoiser))
			resetHistory = true;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("universal_tooltip"), "Use the full-resolution specular denoiser after bilateral reconstruction. Increases GPU time and memory use."));
	}

	ImGui::SeparatorText(T(TKEY("denoiser"), "Denoiser"));

	{
		auto denoiseGuard = Util::DisableGuard(!settings.Enabled);
		ImGui::SliderFloat(T(TKEY("temporal_blend"), "Temporal Stability"), &settings.TemporalBlend, 0.0f, 0.95f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("temporal_blend_tooltip"), "Weight given to variance-clamped reprojected reflection history. Higher values reduce flicker; 0 disables temporal accumulation."));
		}
		ImGui::SliderFloat(T(TKEY("spatial_blur_radius"), "Spatial Filter Radius"), &settings.SpatialBlurRadius, 0.25f, 2.5f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("spatial_blur_radius_tooltip"), "Radius of the edge-stopping bilateral spatial filter used to reconstruct and smooth reflections."));
		}
	}

	if (FeatureOverride::GetSnapshot().loaded) {
		ImGui::SeparatorText(T(TKEY("e11_calibration"), "Effects 11 Presets"));
		ImGui::SliderFloat(T(TKEY("e11_amount_scale"), "Preset Reflection Scale"), &settings.E11AmountScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_amount_scale_tooltip"), "Specular Multiplier is the preset's [REFLECTION] Amount times this."));
	}
}

void ScreenSpaceReflections::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	const auto& caps = DX12Bridge::GetSingleton()->GetCapabilities();
	ImGui::Text("%s", caps.dxr11 && caps.sm66 ? T(TKEY("dxr_ready"), "DXR 1.1 and SM 6.6 available") : T(TKEY("dxr_missing"), "DXR 1.1 or SM 6.6 unavailable"));
	const char* status = nullptr;
	switch (hybridStatus) {
	case HybridStatus::Active:
		status = T(TKEY("hybrid_active"), "Hybrid RT active");
		break;
	case HybridStatus::Disabled:
		status = T(TKEY("hybrid_disabled"), "Hybrid RT disabled");
		break;
	case HybridStatus::Unsupported:
		status = T(TKEY("hybrid_unsupported"), "Fallback due to unsupported hardware, runtime or VR");
		break;
	case HybridStatus::NoDXC:
		status = T(TKEY("hybrid_no_dxc"), "Fallback because DXC is unavailable");
		break;
	case HybridStatus::Compiling:
		status = T(TKEY("hybrid_compiling"), "Compiling hybrid shaders");
		break;
	case HybridStatus::ShaderFailure:
		status = T(TKEY("hybrid_shader_failure"), "Hybrid shader or pipeline creation failed");
		break;
	case HybridStatus::InteropFailure:
		status = T(TKEY("hybrid_interop_failure"), "DX11 and DX12 texture sharing failed");
		break;
	case HybridStatus::NoTLAS:
		status = T(TKEY("hybrid_no_scene"), "Ray tracing scene unavailable");
		break;
	case HybridStatus::SubmissionFailure:
		status = T(TKEY("hybrid_submit_failure"), "DX12 command submission failed");
		break;
	default:
		status = T(TKEY("hybrid_inactive"), "Screen trace inactive");
	}
	ImGui::TextUnformatted(status);
	if (universalFailed)
		ImGui::TextUnformatted(T(TKEY("universal_failed"), "Universal Denoiser unavailable. Using the built-in filter."));

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);

	if (texColorPyramid)
		BUFFER_VIEWER_NODE(texColorPyramid, debugRescale)
	if (texRawTrace)
		BUFFER_VIEWER_NODE(texRawTrace, debugRescale)
	if (texHistory[historyIdx])
		BUFFER_VIEWER_NODE(texHistory[historyIdx], debugRescale)
	if (texPrevDepth[historyIdx])
		BUFFER_VIEWER_NODE(texPrevDepth[historyIdx], debugRescale)
}

#undef I18N_KEY_PREFIX

namespace
{
	void ClampSetting(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}
}

void ScreenSpaceReflections::LoadSettings(json& o_json)
{
	const auto previous = settings;
	const Settings defaults{};
	settings = o_json;
	settings.SpecMaxSteps = std::clamp(settings.SpecMaxSteps, 1u, 256u);
	ClampSetting(settings.SpecularMult, 0.0f, 5.0f, defaults.SpecularMult);
	ClampSetting(settings.MaxTraceRoughness, 0.0f, 1.0f, defaults.MaxTraceRoughness);
	ClampSetting(settings.SpecCubemapMult, 0.0f, 5.0f, defaults.SpecCubemapMult);
	ClampSetting(settings.SpecThickness, 0.0f, 50.0f, defaults.SpecThickness);
	ClampSetting(settings.NormalBias, 0.0f, 1.0f, defaults.NormalBias);
	ClampSetting(settings.BRDFBias, 0.0f, 1.0f, defaults.BRDFBias);
	ClampSetting(settings.OcclusionStrength, 0.0f, 1.0f, defaults.OcclusionStrength);
	ClampSetting(settings.HybridRTMaxRoughness, 0.f, 1.f, defaults.HybridRTMaxRoughness);
	ClampSetting(settings.HybridRTMaxDistance, 1.f, 16384.f, defaults.HybridRTMaxDistance);
	ClampSetting(settings.TemporalBlend, 0.0f, 0.95f, defaults.TemporalBlend);
	ClampSetting(settings.SpatialBlurRadius, 0.25f, 2.5f, defaults.SpatialBlurRadius);
	ClampSetting(settings.E11AmountScale, 0.0f, 4.0f, defaults.E11AmountScale);
	userSettings = settings;
	appliedOverlay = GetExternalOverlay();
	if (appliedOverlay.active) {
		settings.Enabled = appliedOverlay.enabled;
		settings.SpecularMult = appliedOverlay.specularMult;
	}
	if (settings.HalfRes != previous.HalfRes ||
		settings.Enabled != previous.Enabled ||
		settings.EnableHybridRTFallback != previous.EnableHybridRTFallback ||
		settings.UseUniversalDenoiser != previous.UseUniversalDenoiser ||
		settings.SpecMaxSteps != previous.SpecMaxSteps ||
		settings.UseDynamicCubemapsAsFallback != previous.UseDynamicCubemapsAsFallback)
		resetHistory = true;
	outputReady = false;
}

void ScreenSpaceReflections::SaveSettings(json& o_json)
{
	o_json = userSettings;
}

ScreenSpaceReflections::ReflectionOverlay ScreenSpaceReflections::GetExternalOverlay() const
{
	ReflectionOverlay overlay;
	if (!IsExternallyManaged())
		return overlay;
	const auto preset = FeatureOverride::GetSnapshot().ssr;
	overlay.active = preset.active;
	overlay.enabled = preset.enabled;
	const float specularMult = preset.specularMult * userSettings.E11AmountScale;
	overlay.specularMult = std::isfinite(specularMult) ? std::clamp(specularMult, 0.0f, 5.0f) : 1.0f;
	return overlay;
}

void ScreenSpaceReflections::RefreshExternalOverlay()
{
	if (GetExternalOverlay() == appliedOverlay)
		return;
	json document = userSettings;
	LoadSettings(document);
}

void ScreenSpaceReflections::SetupTraceTexture(uint32_t a_fullW, uint32_t a_fullH, bool a_halfRes)
{
	ReleaseHybrid();
	const uint32_t traceW = a_halfRes ? std::max(1u, (a_fullW + 1u) / 2u) : a_fullW;
	const uint32_t traceH = a_halfRes ? std::max(1u, (a_fullH + 1u) / 2u) : a_fullH;

	D3D11_TEXTURE2D_DESC traceDesc{
		.Width = traceW,
		.Height = traceH,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
		.SampleDesc = { 1, 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
		.Format = traceDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 },
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{
		.Format = traceDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 },
	};

	texRawTrace = eastl::make_unique<Texture2D>(traceDesc, "SSR::RawTrace");
	texRawTrace->CreateSRV(srvDesc);
	texRawTrace->CreateUAV(uavDesc);
}

void ScreenSpaceReflections::SetupWorkingTextures(uint32_t a_fullW, uint32_t a_fullH)
{
	auto device = globals::d3d::device;
	fullWidth = a_fullW;
	fullHeight = a_fullH;

	{
		D3D11_TEXTURE2D_DESC pyramidDesc{
			.Width = std::max(1u, (a_fullW + 1u) / 2u),
			.Height = std::max(1u, (a_fullH + 1u) / 2u),
			.MipLevels = kColorPyramidMips,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		};
		texColorPyramid = eastl::make_unique<Texture2D>(pyramidDesc, "SSR::ColorPyramid");
		texColorPyramid->CreateSRV({
			.Format = pyramidDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = kColorPyramidMips },
		});

		for (uint i = 0; i < kColorPyramidMips; i++) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC mipUavDesc{
				.Format = pyramidDesc.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = i },
			};
			colorPyramidUAVs[i] = nullptr;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(texColorPyramid->resource.get(), &mipUavDesc, colorPyramidUAVs[i].put()));
			Util::SetResourceName(colorPyramidUAVs[i].get(), "SSR::ColorPyramid UAV mip%u", i);
		}
	}

	SetupTraceTexture(a_fullW, a_fullH, settings.HalfRes);

	{
		D3D11_TEXTURE2D_DESC histDesc{
			.Width = a_fullW,
			.Height = a_fullH,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = histDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 },
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{
			.Format = histDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 },
		};

		for (uint i = 0; i < 2; ++i) {
			texHistory[i] = eastl::make_unique<Texture2D>(histDesc, i == 0 ? "SSR::History0" : "SSR::History1");
			texHistory[i]->CreateSRV(srvDesc);
			texHistory[i]->CreateUAV(uavDesc);
		}
	}

	{
		D3D11_TEXTURE2D_DESC depthDesc{
			.Width = a_fullW,
			.Height = a_fullH,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = depthDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 },
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{
			.Format = depthDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 },
		};

		for (uint i = 0; i < 2; ++i) {
			texPrevDepth[i] = eastl::make_unique<Texture2D>(depthDesc, i == 0 ? "SSR::PrevDepth0" : "SSR::PrevDepth1");
			texPrevDepth[i]->CreateSRV(srvDesc);
			texPrevDepth[i]->CreateUAV(uavDesc);
		}
	}

	historyIdx = 0;
	resetHistory = true;
	outputReady = false;
}

void ScreenSpaceReflections::ReleaseWorkingTextures()
{
	ReleaseHybrid();
	texColorPyramid = nullptr;
	for (auto& uav : colorPyramidUAVs)
		uav = nullptr;
	texRawTrace = nullptr;
	texHistory[0] = nullptr;
	texHistory[1] = nullptr;
	texPrevDepth[0] = nullptr;
	texPrevDepth[1] = nullptr;
	resetHistory = true;
	outputReady = false;
}

void ScreenSpaceReflections::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;
	resetHistory = true;
	outputReady = false;

	logger::debug("ScreenSpaceReflections: creating buffers");
	{
		ssrCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<SSRCB>(), "SSR::CB");
	}

	logger::debug("ScreenSpaceReflections: creating textures");
	{
		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		D3D11_TEXTURE2D_DESC texDesc;
		mainTex.texture->GetDesc(&texDesc);
		fullWidth = texDesc.Width;
		fullHeight = texDesc.Height;

		if (settings.Enabled)
			SetupWorkingTextures(fullWidth, fullHeight);
		else
			ReleaseWorkingTextures();
	}

	logger::debug("ScreenSpaceReflections: creating samplers");
	{
		D3D11_SAMPLER_DESC samplerDesc{
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX,
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "SSR::LinearClampSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
		Util::SetResourceName(pointClampSampler.get(), "SSR::PointClampSampler");
	}

	CompileComputeShaders();
}

void ScreenSpaceReflections::ClearShaderCache()
{
	if (hybridShadersRequested)
		DX12RayTracing::GetSingleton()->ClearShaderCache();
	ReleaseHybrid();
	resetHistory = true;
	outputReady = false;
	CompileComputeShaders();
}

void ScreenSpaceReflections::CompileComputeShaders()
{
	pendingShaders.Cancel();
	hybridShadersRequested = false;
	prefilterColorCompute = nullptr;
	traceShaders = {};
	if (!globals::features::dynamicCubemaps.loaded)
		return;

	// Compile the selected pair first. A live resolution change needs only a
	// new trace target and a history reset, even with an empty disk cache.
	pendingShaders.Add(prefilterColorCompute, L"Data\\Shaders\\ScreenSpaceReflections\\prefilterColor.cs.hlsl");
	for (bool half : { settings.HalfRes, !settings.HalfRes }) {
		Util::AsyncShaderSet::Defines defines;
		if (half)
			defines.push_back({ "SSR_HALF", "" });
		auto& shaders = traceShaders[half];
		pendingShaders.Add(shaders.denoise, L"Data\\Shaders\\ScreenSpaceReflections\\denoise.cs.hlsl", defines);
		defines.push_back({ "DYNAMIC_CUBEMAPS", "" });
		if (globals::features::skylighting.loaded)
			defines.push_back({ "SKYLIGHTING", "" });
		if (globals::features::ibl.loaded)
			defines.push_back({ "IBL", "" });
		pendingShaders.Add(shaders.trace, L"Data\\Shaders\\ScreenSpaceReflections\\specularGI.cs.hlsl", std::move(defines));
	}
}

bool ScreenSpaceReflections::ShadersOK() const
{
	const auto& shaders = traceShaders[settings.HalfRes];
	return prefilterColorCompute && shaders.trace && shaders.denoise;
}

void ScreenSpaceReflections::UpdateSB(bool a_spatialOnly)
{
	const float2 res{ (float)fullWidth, (float)fullHeight };
	float2 dynres = Util::ConvertToDynamic(res);
	dynres = { floor(dynres.x), floor(dynres.y) };
	dynres.x = std::max(dynres.x, 1.0f);
	dynres.y = std::max(dynres.y, 1.0f);

	// SSR mip 0 = full-res depth, mip 1 = 2x2 quad reduction, mips 2.. = shared HiZPyramid mips 0..
	const uint hizMips = globals::hiZPyramid ? globals::hiZPyramid->GetMipCount() : 1u;
	const uint totalMips = hizMips + 2u;

	SSRCB data{};
	data.TexDim = res;
	data.RcpTexDim = float2(1.0f) / res;
	data.FrameDim = dynres;
	data.RcpFrameDim = float2(1.0f) / dynres;

	data.HiZTexDim = {
		globals::hiZPyramid ? globals::hiZPyramid->GetPaddedWidth() : 1u,
		globals::hiZPyramid ? globals::hiZPyramid->GetPaddedHeight() : 1u,
	};
	data.FrameIndex = globals::state->frameCount;
	data.ResetHistory = resetHistory ? 1u : 0u;

	data.SpecMaxSteps = settings.SpecMaxSteps;
	data.SpecMaxMips = std::min(settings.SpecMaxSteps, totalMips);
	data.SpecThickness = settings.SpecThickness;
	data.NormalBias = settings.NormalBias;

	data.BRDFBias = settings.BRDFBias;
	data.OcclusionStrength = settings.OcclusionStrength;
	data.SpecUseDynamicCubemap = (settings.UseDynamicCubemapsAsFallback && globals::features::dynamicCubemaps.loaded) ? 1u : 0u;
	data.SpecCubemapMult = settings.SpecCubemapMult;

	data.MaxTraceRoughness = settings.MaxTraceRoughness;
	data.TemporalBlend = a_spatialOnly ? 0.f : settings.TemporalBlend;
	data.SpatialBlurRadius = settings.SpatialBlurRadius;
	data.HalfRes = settings.HalfRes ? 1u : 0u;

	ssrCB->Update(data);
}

void ScreenSpaceReflections::DrawSSR()
{
	hybridStatus = HybridStatus::Inactive;
	outputReady = false;

	pendingShaders.Publish();
	if (queuedEnabledChange.exchange(false))
		resetHistory = true;

	if (!settings.Enabled || !globals::features::dynamicCubemaps.loaded) {
		if (texHistory[0])
			ReleaseWorkingTextures();
		return;
	}

	if (fullWidth > 0 && fullHeight > 0) {
		if (!texHistory[0] || !texColorPyramid || !texRawTrace) {
			SetupWorkingTextures(fullWidth, fullHeight);
		} else {
			const uint32_t wantW = settings.HalfRes ? std::max(1u, (fullWidth + 1u) / 2u) : fullWidth;
			const uint32_t wantH = settings.HalfRes ? std::max(1u, (fullHeight + 1u) / 2u) : fullHeight;
			if (texRawTrace->desc.Width != wantW || texRawTrace->desc.Height != wantH) {
				SetupTraceTexture(fullWidth, fullHeight, settings.HalfRes);
				resetHistory = true;
			}
		}
	}

	if (!(ShadersOK() && ssrCB && texColorPyramid && texRawTrace && texHistory[0] && texHistory[1] && texPrevDepth[0] && texPrevDepth[1]))
		return;

	if (globals::state->isMapMenuOpen)
		return;

	auto device = globals::d3d::device;
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;

	// Refresh CS's shared dual-channel HiZPyramid after opaque depth is finalized (closest depth in .g).
	if (!globals::hiZPyramid || !globals::hiZPyramid->Build(device, context, true))
		return;

	ID3D11ShaderResourceView* hiZSRV = globals::hiZPyramid->GetSRV();
	if (!hiZSRV)
		return;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "SSR");

	const uint frame = globals::state->frameCount;
	if (globals::state->ShouldResetHistory() || frame != lastDrawnFrame + 1u)
		resetHistory = true;
	lastDrawnFrame = frame;

	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("SSR");

	std::array<ID3D11UnorderedAccessView*, 4> specUAVs{};
	const bool useHybrid = PrepareHybrid(specUAVs);
	UpdateSB(universalWasActive);

	auto rts = renderer->GetRuntimeData().renderTargets;
	auto main = rts[globals::deferred->forwardRenderTargets[0]];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto normal = rts[NORMALROUGHNESS];
	auto motionVectors = rts[RE::RENDER_TARGETS::kMOTION_VECTOR];

	float2 size{ (float)fullWidth, (float)fullHeight };
	size = Util::ConvertToDynamic(size);
	const uint activeW = std::max(1u, (uint)floor(size.x));
	const uint activeH = std::max(1u, (uint)floor(size.y));

	std::array<ID3D11SamplerState*, 2> samplers = { pointClampSampler.get(), linearClampSampler.get() };
	auto cb = ssrCB->CB();
	auto* sharedDataBuf = globals::state->sharedDataCB->CB();

	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetConstantBuffers(5, 1, &sharedDataBuf);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());

	auto resetViews = [&]() {
		ID3D11ShaderResourceView* nullSRVs[8] = {};
		ID3D11UnorderedAccessView* nullUAVs[8] = {};
		context->CSSetShaderResources(0, 8, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	};

	// Pass 1: half-res 5-mip linear scene color pyramid
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSR - Color Pyramid");
		globals::profiler->BeginPass("ScreenSpaceReflections::ColorPyramid");
		resetViews();
		auto* srv = main.SRV;
		context->CSSetShaderResources(0, 1, &srv);
		std::array<ID3D11UnorderedAccessView*, kColorPyramidMips> uavs;
		for (uint i = 0; i < kColorPyramidMips; ++i)
			uavs[i] = colorPyramidUAVs[i].get();
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(prefilterColorCompute.get(), nullptr, 0);
		const uint halfW = (activeW + 1u) / 2u;
		const uint halfH = (activeH + 1u) / 2u;
		context->Dispatch((halfW + 15u) / 16u, (halfH + 15u) / 16u, 1);
		resetViews();
		globals::profiler->EndPass();
	}

	// Pass 2: hierarchical Hi-Z specular ray march (roughness-gated)
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSR - Specular Trace");
		if (globals::state->frameAnnotations)
			globals::state->BeginPerfEvent("SSR - Specular Trace");

		auto& dynamicCubemaps = globals::features::dynamicCubemaps;
		auto& ibl = globals::features::ibl;
		auto& skylighting = globals::features::skylighting;

		resetViews();
		std::array<ID3D11ShaderResourceView*, 8> specSRVs = { nullptr };
		specSRVs[0] = depth.depthSRV;
		specSRVs[1] = normal.SRV;
		specSRVs[2] = main.SRV;
		specSRVs[3] = hiZSRV;
		specSRVs[4] = dynamicCubemaps.loaded && dynamicCubemaps.envTexture ? dynamicCubemaps.envTexture->srv.get() : nullptr;
		specSRVs[5] = dynamicCubemaps.loaded && dynamicCubemaps.envReflectionsTexture ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr;
		specSRVs[6] = dynamicCubemaps.loaded && skylighting.loaded && skylighting.texProbeArray ? skylighting.texProbeArray->srv.get() : nullptr;
		specSRVs[7] = texColorPyramid->srv.get();
		ID3D11ShaderResourceView* envIBLSrv = ibl.loaded && ibl.envIBLTexture ? ibl.envIBLTexture->srv.get() : nullptr;

		specUAVs[0] = texRawTrace->uav.get();
		auto& shaders = traceShaders[settings.HalfRes];

		context->CSSetShaderResources(0, (uint)specSRVs.size(), specSRVs.data());
		context->CSSetShaderResources(76, 1, &envIBLSrv);
		context->CSSetUnorderedAccessViews(0, useHybrid ? 4u : 1u, specUAVs.data(), nullptr);
		context->CSSetShader(useHybrid ? shaders.hybridTrace.get() : shaders.trace.get(), nullptr, 0);

		const uint specDispatchW = settings.HalfRes ? (activeW + 1u) / 2u : activeW;
		const uint specDispatchH = settings.HalfRes ? (activeH + 1u) / 2u : activeH;
		globals::profiler->BeginPass("ScreenSpaceReflections::SpecularTrace");
		context->Dispatch((specDispatchW + 7u) >> 3, (specDispatchH + 7u) >> 3, 1);
		globals::profiler->EndPass();

		envIBLSrv = nullptr;
		context->CSSetShaderResources(76, 1, &envIBLSrv);
		resetViews();

		if (useHybrid) {
			globals::profiler->BeginPass("ScreenSpaceReflections::HybridRT");
			DispatchHybrid(activeW, activeH);
			globals::profiler->EndPass();
		}

		if (globals::state->frameAnnotations)
			globals::state->EndPerfEvent();
	}

	const bool hybridActive = hybridStatus == HybridStatus::Active;
	const bool useUniversal = hybridActive && settings.UseUniversalDenoiser && !universalFailed;
	if (hybridWasActive != hybridActive || universalWasActive != useUniversal) {
		resetHistory = true;
		UpdateSB(useUniversal);
	}
	hybridWasActive = hybridActive;

	// Pass 3: lightweight bilateral upsample/filter + variance-clamped temporal denoiser
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSR - Denoise");
		if (globals::state->frameAnnotations)
			globals::state->BeginPerfEvent("SSR - Denoise");

		const uint32_t prevIdx = historyIdx;
		const uint32_t currIdx = historyIdx ^ 1u;

		resetViews();
		std::array<ID3D11ShaderResourceView*, 6> denoiseSRVs = {
			depth.depthSRV,
			normal.SRV,
			texRawTrace->srv.get(),
			texHistory[prevIdx]->srv.get(),
			motionVectors.SRV,
			texPrevDepth[prevIdx]->srv.get(),
		};
		std::array<ID3D11UnorderedAccessView*, 2> denoiseUAVs = {
			texHistory[currIdx]->uav.get(),
			texPrevDepth[currIdx]->uav.get(),
		};

		context->CSSetShaderResources(0, (uint)denoiseSRVs.size(), denoiseSRVs.data());
		context->CSSetUnorderedAccessViews(0, (uint)denoiseUAVs.size(), denoiseUAVs.data(), nullptr);
		context->CSSetShader(traceShaders[settings.HalfRes].denoise.get(), nullptr, 0);

		globals::profiler->BeginPass("ScreenSpaceReflections::Denoise");
		context->Dispatch((activeW + 7u) >> 3, (activeH + 7u) >> 3, 1);
		globals::profiler->EndPass();

		resetViews();
		historyIdx = currIdx;
		universalWasActive = false;
		if (useUniversal) {
			// The bilateral pass reconstructs the Bayer samples at full resolution
			// with temporal blending disabled. The previous SSR slot is now free.
			DenoiserInputDesc input{};
			input.noisySpecular = texHistory[currIdx]->srv.get();
			input.outSpecularUAV = texHistory[prevIdx]->uav.get();
			input.depthSRV = depth.depthSRV;
			input.normalRoughnessSRV = normal.SRV;
			input.motionVectorSRV = motionVectors.SRV;
			input.width = activeW;
			input.height = activeH;
			input.frameIndex = frame;
			input.reverseZ = globals::features::reverseZ.loaded;
			input.resetHistory = resetHistory;
			input.temporalAlpha = 1.f - settings.TemporalBlend;
			universalWasActive = UniversalDenoiser::GetReflections()->Denoise(input);
			if (universalWasActive)
				historyIdx = prevIdx;
			else
				universalFailed = true;
		}
		resetHistory = false;

		if (globals::state->frameAnnotations)
			globals::state->EndPerfEvent();
	}

	// Cleanup
	resetViews();
	samplers.fill(nullptr);
	cb = nullptr;

	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
	context->CSSetShader(nullptr, nullptr, 0);
	outputReady = true;

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

ID3D11ShaderResourceView* ScreenSpaceReflections::GetOutputTexture()
{
	if (!outputReady || !loaded || !settings.Enabled || !texHistory[historyIdx])
		return nullptr;
	return texHistory[historyIdx]->srv.get();
}

ScreenSpaceReflections::SharedData ScreenSpaceReflections::GetCommonBufferData()
{
	SharedData data{};
	data.Enabled = (loaded && settings.Enabled && globals::features::dynamicCubemaps.loaded && ShadersOK() && texColorPyramid && texRawTrace && texHistory[0] && !globals::state->isMapMenuOpen) ? 1u : 0u;
	data.SpecularMult = settings.SpecularMult;
	data.SpecCubemapMult = settings.UseDynamicCubemapsAsFallback && globals::features::dynamicCubemaps.loaded ? settings.SpecCubemapMult : 0.0f;
	data.pad0 = 0;
	return data;
}
