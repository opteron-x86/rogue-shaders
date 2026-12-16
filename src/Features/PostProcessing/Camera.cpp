#include "Camera.h"

#include "Border.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/HDRDisplay.h"
#include "Features/PostProcessing.h"
#include "Features/Upscaling.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/Fonts.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/UI.h"

#include <algorithm>
#include <array>
#include <cmath>

#define I18N_KEY_PREFIX "feature.post_processing.camera."

namespace
{
	/** @brief Returns true when Upscaling is actively applying FSR or DLSS RCAS sharpening. */
	bool IsUpscalingRCASActive()
	{
		const auto& upscaling = globals::features::upscaling;
		if (!upscaling.loaded)
			return false;

		const auto method = upscaling.GetUpscaleMethod();
		if (method == Upscaling::UpscaleMethod::kFSR)
			return upscaling.settings.sharpnessFSR > 0.0f;
		if (method == Upscaling::UpscaleMethod::kDLSS)
			return upscaling.settings.sharpnessEnabledDLSS && upscaling.settings.sharpnessDLSS > 0.0f;
		if (method == Upscaling::UpscaleMethod::kXeSS)
			return upscaling.settings.sharpnessEnabledXeSS && upscaling.settings.sharpnessXeSS > 0.0f;
		return false;
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Camera::Settings,
	LensDistortion,
	LensFOV,
	ChromaticAberration,
	AberrationFalloff,
	BlurRadius,
	BlurStrength,
	BlurFalloff,
	GrainIntensity,
	GrainSize,
	GrainColor,
	EnableDithering,
	SharpenEnabled,
	SharpenStrength,
	SharpenDepthFade,
	EnableLensRaindrops,
	RaindropStrength,
	RaindropSpeed)

void Camera::DrawSettings()
{
	ImGui::SeparatorText(T(TKEY("lens"), "Lens"));
	ImGui::SliderFloat(T(TKEY("lens_distortion"), "Lens distortion"), &settings.LensDistortion, -0.5f, 0.5f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("lens_distortion_tooltip"), "Positive values create barrel distortion; negative values create pincushion distortion. The mapping crops inward to avoid clamped edges."));

	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	float lensFOV = settings.LensFOV;
	if (cam)
		lensFOV = cam->HorizontalFOVDeg;
	lensFOV = std::clamp(lensFOV, 20.0f, 160.0f);
	if (cam)
		DrawCameraControlledNote(T(TKEY("physical_fov_controlled"), "Projection FOV is currently controlled by Cinematic Camera."));
	ImGui::BeginDisabled(cam != nullptr);
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.LensFOV, 1.0f);
		ImGui::SliderFloat(T(TKEY("lens_fov"), "Projection FOV"), &lensFOV, 20.0f, 160.0f, "%.1f °");
	}
	ImGui::EndDisabled();
	if (!cam && !SceneWidgetInterceptor::IsArmed())
		settings.LensFOV = lensFOV;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("lens_fov_tooltip"), "Horizontal FOV used to scale lens distortion. Follows Cinematic Camera while it is active."));

	ImGui::SeparatorText(T(TKEY("section_chromatic_aberration"), "Chromatic Aberration"));
	ImGui::SliderFloat3(T(TKEY("channel_offsets"), "Channel offsets (R/C, G/M, B/Y)"), &settings.ChromaticAberration.x, -5.0f, 5.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("channel_offsets_tooltip"), "Independent red/cyan, green/magenta and blue/yellow radial sampling offsets."));

	ImGui::SliderFloat(T(TKEY("aberration_falloff"), "Aberration falloff"), &settings.AberrationFalloff, 1.0f, 8.0f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("aberration_falloff_tooltip"), "Higher values keep color fringing out of the center and concentrate it toward the frame edges."));

	ImGui::SeparatorText(T(TKEY("peripheral_softness"), "Peripheral Softness"));
	ImGui::SliderFloat(T(TKEY("blur_radius"), "Disk radius"), &settings.BlurRadius, 0.0f, 50.0f, "%.1f px");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("blur_radius_tooltip"), "Maximum lens-softness radius at 720p. It scales with output height and is independent of depth of field."));

	ImGui::SliderFloat(T(TKEY("blur_strength"), "Softness strength"), &settings.BlurStrength, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("blur_falloff"), "Softness falloff"), &settings.BlurFalloff, 1.0f, 16.0f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("blur_falloff_tooltip"), "Higher values preserve a larger sharp center and restrict softness to the periphery."));

	ImGui::SeparatorText(T(TKEY("sharpening"), "Sharpening (Luma RCAS)"));
	const bool upscalingRCASActive = IsUpscalingRCASActive();
	if (upscalingRCASActive) {
		{
			MenuFonts::FontRoleGuard subtext(Menu::FontRole::Subtext);
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
			ImGui::TextWrapped("%s", T(TKEY("upscaling_rcas_active_note"), "Upscaling RCAS sharpening is currently active. Camera Luma RCAS is paused to prevent double-sharpening; disable sharpening in Upscaling to use it here."));
			ImGui::PopStyleColor();
		}
		ImGui::Spacing();
	}

	ImGui::Checkbox(T(TKEY("sharpen_enabled"), "Enable Luma RCAS sharpening"), &settings.SharpenEnabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("sharpen_enabled_tooltip"), "Luminance-only Robust Contrast-Adaptive Sharpening fused into the camera finish pass. Preserves color ratios and HDR highlights without an extra fullscreen pass."));

	{
		Util::DisableGuard disableSharpen(!settings.SharpenEnabled || upscalingRCASActive);
		ImGui::SliderFloat(T(TKEY("sharpen_strength"), "Sharpen strength"), &settings.SharpenStrength, 0.0f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("sharpen_strength_tooltip"), "Controls luminance contrast-adaptive sharpening intensity without chromatic ringing."));

		ImGui::SliderFloat(T(TKEY("sharpen_depth_fade"), "Depth fade"), &settings.SharpenDepthFade, 0.0f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("sharpen_depth_fade_tooltip"), "Attenuates sharpening across distant terrain and excludes the sky (Reverse-Z aware) to prevent horizon shimmer. Set to 0 for uniform sharpening."));
	}

	ImGui::SeparatorText(T(TKEY("sensor"), "Sensor and Film"));
	ImGui::SliderFloat(T(TKEY("grain_intensity"), "Film grain"), &settings.GrainIntensity, 0.0f, 0.5f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grain_intensity_tooltip"), "Multi-octave silver-halide film grain with shadow toe, highlight rolloff, and paper-white-relative HDR scaling."));

	ImGui::SliderFloat(T(TKEY("grain_size"), "Grain size"), &settings.GrainSize, 0.5f, 4.0f, "%.2f px");
	ImGui::SliderFloat(T(TKEY("grain_color"), "Color grain"), &settings.GrainColor, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grain_color_tooltip"), "Adds dye-cloud chromatic variation correlated with the silver-halide luminance grain."));

	ImGui::Checkbox(T(TKEY("enable_dithering"), "Perceptual dithering"), &settings.EnableDithering);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("enable_dithering_tooltip"), "Applies triangular-PDF interleaved gradient noise scaled for 8-bit SDR or 10-bit HDR10 output to eliminate dark night-sky and fog banding."));

	ImGui::SeparatorText(T(TKEY("weather_optics"), "Lens Raindrops & Condensation"));
	ImGui::Checkbox(T(TKEY("enable_lens_raindrops"), "Enable lens raindrops"), &settings.EnableLensRaindrops);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("enable_lens_raindrops_tooltip"), "Fuses procedural refractive raindrops, gravity streaks, and peripheral condensation into the camera finish pass during exterior rain. Clears smoothly indoors or when looking down."));
	{
		Util::DisableGuard disableRaindrops(!settings.EnableLensRaindrops);
		ImGui::SliderFloat(T(TKEY("raindrop_strength"), "Raindrop strength"), &settings.RaindropStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("raindrop_strength_tooltip"), "Controls droplet refraction intensity, trail visibility, and wet condensation haze."));

		ImGui::SliderFloat(T(TKEY("raindrop_speed"), "Raindrop speed"), &settings.RaindropSpeed, 0.1f, 3.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("raindrop_speed_tooltip"), "Controls how quickly droplets slide down the lens and bead up during rain."));
	}
}

void Camera::RestoreDefaultSettings()
{
	settings = {};
}

void Camera::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.LensDistortion = std::clamp(settings.LensDistortion, -0.5f, 0.5f);
	settings.LensFOV = std::clamp(settings.LensFOV, 20.0f, 160.0f);
	settings.ChromaticAberration.x = std::clamp(settings.ChromaticAberration.x, -5.0f, 5.0f);
	settings.ChromaticAberration.y = std::clamp(settings.ChromaticAberration.y, -5.0f, 5.0f);
	settings.ChromaticAberration.z = std::clamp(settings.ChromaticAberration.z, -5.0f, 5.0f);
	settings.AberrationFalloff = std::clamp(settings.AberrationFalloff, 1.0f, 8.0f);
	settings.BlurRadius = std::clamp(settings.BlurRadius, 0.0f, 50.0f);
	settings.BlurStrength = std::clamp(settings.BlurStrength, 0.0f, 1.0f);
	settings.BlurFalloff = std::clamp(settings.BlurFalloff, 1.0f, 16.0f);
	settings.GrainIntensity = std::clamp(settings.GrainIntensity, 0.0f, 0.5f);
	settings.GrainSize = std::clamp(settings.GrainSize, 0.5f, 4.0f);
	settings.GrainColor = std::clamp(settings.GrainColor, 0.0f, 1.0f);
	settings.SharpenStrength = std::clamp(settings.SharpenStrength, 0.0f, 1.0f);
	settings.SharpenDepthFade = std::clamp(settings.SharpenDepthFade, 0.0f, 1.0f);
	settings.RaindropStrength = std::isfinite(settings.RaindropStrength) ? std::clamp(settings.RaindropStrength, 0.0f, 1.0f) : 0.5f;
	settings.RaindropSpeed = std::isfinite(settings.RaindropSpeed) ? std::clamp(settings.RaindropSpeed, 0.1f, 3.0f) : 1.0f;
}

void Camera::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Camera::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("Creating buffers...");
	{
		cameraCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CameraCB>(), "PostProcessing::Camera::Constants");
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};

		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, colorSampler.put()));
		Util::SetResourceName(colorSampler.get(), "PostProcessing::Camera::ColorSampler");
	}

	logger::debug("Compiling shaders...");
	{
		CompileRasterShaders();
	}
}

void Camera::ClearShaderCache()
{
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&cameraPS,
		&finishPS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto shader : shaderPtrs)
			if ((*shader)) {
				(*shader)->Release();
				shader->detach();
			}
	}

	CompileRasterShaders();
}

void Camera::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &cameraPS, "camera.ps.hlsl" },
		{ &finishPS, "camera_finish.ps.hlsl" }
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\Camera", {}, shaderInfos);
}

void Camera::Draw(TextureInfo& inout_tex)
{
	if (!owner)
		return;

	// Clear any prior fusion flag up front so early exits cleanly fall back to standalone Border::Draw.
	auto* border = owner->GetPipelineFeature<Border>(PostProcessing::FeaturePipelineIndex::Border);
	if (border)
		border->SetFusedInCamera(false);

	if (!owner->GetFullscreenVS())
		return;

	const bool inMainLoadingMenu = globals::state->IsMainOrLoadingMenuOpen();
	const bool borderEligible = border && border->IsActive() && !(inMainLoadingMenu && border->DisableInMainLoadingMenu());
	const bool borderHasArea = borderEligible && border->HasActiveBorder();

	// Post-upscale, kMAIN depth has been upscaled to display resolution by Upscaling::UpscaleDepth,
	// whereas kPOST_ZPREPASS_COPY stays at pre-upscale render resolution. Fall back to GetCurrentSceneDepthSRV if null.
	auto* renderer = globals::game::renderer;
	ID3D11ShaderResourceView* depthSRV = renderer ?
	                                         renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV :
	                                         nullptr;
	if (!depthSRV)
		depthSRV = Util::GetCurrentSceneDepthSRV(false);

	const bool borderNeedsDepth = borderHasArea && border->settings.DepthThreshold > 0.0f;
	const bool canFuseBorder = borderEligible && (!borderNeedsDepth || depthSRV != nullptr);
	const bool borderDrawActive = canFuseBorder && borderHasArea;

	const bool upscalingRCASActive = IsUpscalingRCASActive();
	const bool sharpenActive = settings.SharpenEnabled && settings.SharpenStrength > 0.0f && !upscalingRCASActive;
	const float sharpenDepthFade = (sharpenActive && depthSRV != nullptr) ? settings.SharpenDepthFade : 0.0f;

	CinematicCamera::WeatherOpticalState weatherState{};
	if (settings.EnableLensRaindrops && !inMainLoadingMenu) {
		const bool resetWeather = lastRainFrame == ~0u || globals::state->frameCount != lastRainFrame + 1 || globals::state->ShouldResetHistory();
		weatherState = CinematicCamera::SampleExteriorRainWetness();
		const float dt = std::clamp(*globals::game::deltaTime, 0.0f, 0.25f);
		smoothedRainWetness = CinematicCamera::SmoothWeatherExposure(smoothedRainWetness, weatherState.targetExposure, dt, resetWeather);
		if (smoothedRainWetness > 1e-4f && (!globals::game::ui || !globals::game::ui->GameIsPaused())) {
			raindropTime = std::fmod(raindropTime + dt * std::clamp(settings.RaindropSpeed, 0.1f, 3.0f), 10000.0f);
		}
		lastRainFrame = globals::state->frameCount;
	} else {
		smoothedRainWetness = 0.0f;
		lastRainFrame = ~0u;
	}
	const float effectiveRaindropStrength = (settings.EnableLensRaindrops && !inMainLoadingMenu) ?
	                                            std::clamp(settings.RaindropStrength * smoothedRainWetness, 0.0f, 1.0f) :
	                                            0.0f;
	const float condensationHaze = effectiveRaindropStrength > 1e-4f ?
	                                   std::clamp(std::max(smoothedRainWetness, weatherState.wetness * 0.65f), 0.0f, 1.0f) :
	                                   0.0f;

	const bool needsLensPass =
		std::abs(settings.LensDistortion) > 1e-6f ||
		std::abs(settings.ChromaticAberration.x) > 1e-6f ||
		std::abs(settings.ChromaticAberration.y) > 1e-6f ||
		std::abs(settings.ChromaticAberration.z) > 1e-6f;

	const bool needsSoftness = settings.BlurRadius > 0.0f && settings.BlurStrength > 0.0f;
	const bool needsRaindrops = effectiveRaindropStrength > 1e-4f;
	const bool needsFinishPass =
		needsSoftness ||
		needsRaindrops ||
		sharpenActive ||
		settings.GrainIntensity > 0.0f ||
		settings.EnableDithering ||
		borderDrawActive;

	if (!needsLensPass && !needsFinishPass) {
		if (canFuseBorder)
			border->SetFusedInCamera(true);
		return;
	}

	if (needsLensPass && !AllShadersReady({ &cameraPS }))
		return;
	if (needsFinishPass && !AllShadersReady({ &finishPS }))
		return;

	Texture2D* texLens = nullptr;
	Texture2D* texOutput = nullptr;
	if (needsLensPass && needsFinishPass) {
		texLens = owner->GetColorTarget(inout_tex.tex);
		if (!texLens)
			return;
		texOutput = owner->GetColorTarget(texLens->resource.get());
		if (!texOutput)
			return;
	} else {
		texOutput = owner->GetColorTarget(inout_tex.tex);
		if (!texOutput)
			return;
	}

	globals::profiler->BeginPass("PostProcessing::Camera");
	auto context = globals::d3d::context;
	float2 res = { (float)texOutput->desc.Width, (float)texOutput->desc.Height };
	res = Util::ConvertToDynamic(res);
	const float aspect = res.x / res.y;
	const float cornerRadius = std::sqrt(aspect * aspect * 0.25f + 0.25f);
	const auto* cam = owner->GetActivePhysicalCameraState();
	const float lensFOV = std::clamp(cam ? cam->HorizontalFOVDeg : settings.LensFOV, 20.0f, 160.0f);

	const auto& hdr = globals::features::hdrDisplay;
	const bool hdrActive = hdr.loaded && hdr.settings.enableHDR && !inMainLoadingMenu;
	const float hdrPaperWhite = hdrActive ? std::max(static_cast<float>(hdr.settings.hdrPaperWhite), 1.0f) : 203.0f;

	// Smooth exponential RCAS attenuation curve: exact 0 at strength 0, reaching full AMD RCAS limit (1.0) at strength 1.
	const float sharpenWeight = sharpenActive ? ((std::exp2(2.0f * settings.SharpenStrength) - 1.0f) / 3.0f) : 0.0f;
	const float ditherStep = settings.EnableDithering ? (hdrActive ? (1.0f / 1023.0f) : (1.0f / 255.0f)) : 0.0f;

	const float4 borderColorData = borderDrawActive ?
	                                   float4{ border->settings.BorderColor.x, border->settings.BorderColor.y, border->settings.BorderColor.z, border->settings.DepthThreshold } :
	                                   float4{ 0.0f, 0.0f, 0.0f, 0.0f };
	const float4 borderScaleData = borderDrawActive ? border->settings.Scale : float4{ 0.0f, 0.0f, 0.0f, 0.0f };

	CameraCB data = {
		.Screen = { res.x, res.y, 1.0f / res.x, 1.0f / res.y },
		.Lens = { settings.LensDistortion, aspect, cornerRadius, lensFOV },
		.Aberration = { settings.ChromaticAberration.x, settings.ChromaticAberration.y, settings.ChromaticAberration.z, settings.AberrationFalloff },
		.Softness = { settings.BlurRadius, settings.BlurStrength, settings.BlurFalloff, hdrActive ? 1.0f : 0.0f },
		.Grain = { settings.GrainSize, settings.GrainColor, settings.GrainIntensity, hdrPaperWhite },
		.Sharpen = { sharpenWeight, sharpenDepthFade, ditherStep, borderDrawActive ? 1.0f : 0.0f },
		.BorderColor = borderColorData,
		.BorderScale = borderScaleData,
		.Raindrops = { effectiveRaindropStrength, raindropTime, condensationHaze, weatherState.cameraPitchSin }
	};

	cameraCB->Update(data);

	const bool finishNeedsDepth = (sharpenDepthFade > 0.0f) || borderNeedsDepth;

	{
		PostProcessingRaster::RasterPass pass(context);

		ID3D11Buffer* cb = cameraCB->CB();
		ID3D11Buffer* sharedDataBuf = globals::state->sharedDataCB->CB();
		ID3D11SamplerState* sampler = colorSampler.get();

		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetConstantBuffers(5, 1, &sharedDataBuf);
		context->PSSetSamplers(0, 1, &sampler);

		if (needsLensPass && needsFinishPass) {
			// Pass 1: lens distortion + chromatic aberration into intermediate scratch target
			// so peripheral softness and RCAS never re-evaluate distortion/CA per tap.
			ID3D11ShaderResourceView* lensInput = inout_tex.srv;
			pass.SetTargets({ texLens->rtv.get() }, res.x, res.y);
			context->PSSetShaderResources(0, 1, &lensInput);
			pass.SetShaders(owner->GetFullscreenVS(), cameraPS.get());
			pass.Draw();

			// Pass 2: finish pass (RCAS, softness, silver-halide grain, dither, fused border)
			// can safely reuse Pass 1's input slot as its output after unbinding t0.
			ID3D11ShaderResourceView* nullSRV = nullptr;
			context->PSSetShaderResources(0, 1, &nullSRV);
			pass.SetTargets({ texOutput->rtv.get() }, res.x, res.y);
			std::array<ID3D11ShaderResourceView*, 2> finishSRVs = { texLens->srv.get(), finishNeedsDepth ? depthSRV : nullptr };
			context->PSSetShaderResources(0, 2, finishSRVs.data());
			pass.SetShaders(owner->GetFullscreenVS(), finishPS.get());
			pass.Draw();
		} else if (needsLensPass) {
			ID3D11ShaderResourceView* lensInput = inout_tex.srv;
			pass.SetTargets({ texOutput->rtv.get() }, res.x, res.y);
			context->PSSetShaderResources(0, 1, &lensInput);
			pass.SetShaders(owner->GetFullscreenVS(), cameraPS.get());
			pass.Draw();
		} else {
			// Lens distortion & CA are neutral: skip camera.ps.hlsl and run finish pass directly.
			pass.SetTargets({ texOutput->rtv.get() }, res.x, res.y);
			std::array<ID3D11ShaderResourceView*, 2> finishSRVs = { inout_tex.srv, finishNeedsDepth ? depthSRV : nullptr };
			context->PSSetShaderResources(0, 2, finishSRVs.data());
			pass.SetShaders(owner->GetFullscreenVS(), finishPS.get());
			pass.Draw();
		}

		std::array<ID3D11ShaderResourceView*, 2> nullSRVs = { nullptr, nullptr };
		cb = nullptr;
		sharedDataBuf = nullptr;
		sampler = nullptr;
		context->PSSetShaderResources(0, 2, nullSRVs.data());
		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetConstantBuffers(5, 1, &sharedDataBuf);
		context->PSSetSamplers(0, 1, &sampler);
	}

	if (canFuseBorder)
		border->SetFusedInCamera(true);

	inout_tex = { texOutput->resource.get(), texOutput->srv.get() };
	globals::profiler->EndPass();
}

#undef I18N_KEY_PREFIX
