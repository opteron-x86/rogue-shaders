#include "HistogramAutoExposure.h"

#include "ExposureTiming.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "Features/ReverseZ.h"
#ifdef ENABLE_LOOPBACK_SERVER
#	include "FrameTrace.h"
#endif
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/WeatherContext.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HistogramAutoExposure::Settings,
	ExposureCompensation,
	AdaptationRange,
	AdaptArea,
	AdaptSpeed,
	UseEVAdaptation,
	DarkAdaptSpeed,
	LightningHoldSeconds,
	HighlightSuppression,
	HighlightStartEV,
	SkyWeight,
	SunDiscExclusion,
	SunDiscRadius,
	PurkinjeStartEV,
	PurkinjeMaxEV,
	PurkinjeStrength,
	PurkinjeLocalWeight,
	ScotopicDesaturation,
	ScotopicGrainStrength)

bool HistogramAutoExposure::IsActive() const
{
	return enabled || (owner && owner->GetActivePhysicalCameraState());
}

float HistogramAutoExposure::GetPreExposure()
{
	if (owner && owner->ConsumeExposureReset())
		ResetMeterHistory();

	for (size_t i = 0; i < preExposureReadback.size(); ++i) {
		if (!preExposureReadbackPending[i] || !preExposureCopy[i].Ready(globals::d3d::context))
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(globals::d3d::context->Map(preExposureReadback[i].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
			const float luminance = *static_cast<const float*>(mapped.pData);
			if (preExposureReadbackFrames[i] >= preExposureCompletedFrame && std::isfinite(luminance) && luminance > 0.0f) {
				preExposureLuminance = luminance;
				preExposureCompletedFrame = preExposureReadbackFrames[i];
			}
			globals::d3d::context->Unmap(preExposureReadback[i].get(), 0);
			preExposureReadbackPending[i] = false;
		}
	}
#ifdef ENABLE_LOOPBACK_SERVER
	if (FrameTrace::output && FrameTrace::traceWaits)
		fmt::format_to(std::back_inserter(FrameTrace::buffer), "E\t{}\t{}\t{}\t{}\n",
			FrameTrace::submittingFrame, globals::state->frameCount, preExposureCompletedFrame, preExposureLuminance);
#endif
	if (!IsActive())
		return 1.0f;
	const auto parameters = GetExposureParameters();
	return parameters.ExposureTarget * exp2(parameters.CompensationEV) /
	       std::clamp(preExposureLuminance, parameters.LuminanceRange.x, parameters.LuminanceRange.y);
}

HistogramAutoExposure::ExposureParameters HistogramAutoExposure::GetExposureParameters() const
{
	ExposureParameters parameters{
		.LuminanceRange = { exp2(settings.AdaptationRange.x - 3.0f), exp2(settings.AdaptationRange.y - 3.0f) },
		.CompensationEV = settings.ExposureCompensation,
	};
	if (const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr) {
		// With K = 12.5, a correctly metered scene has L = 0.125 * 2^EV100.
		// Saturation-based exposure maps it to 0.125 / 1.2, not to 18% reflectance.
		parameters.ExposureTarget = 0.125f / CinematicCamera::kExposureCalibration;
		parameters.ExposureAtISO100 = cam->ShutterTimeS / (cam->FNumber * cam->FNumber * CinematicCamera::kExposureCalibration);
		if (cam->Exposure == CinematicCamera::ExposureMode::AutoISO) {
			parameters.CompensationEV = cam->ExposureCompensationEV;
			const float targetLuminance = parameters.ExposureTarget * exp2(parameters.CompensationEV);
			const float minExposure = parameters.ExposureAtISO100 * cam->MinISO / 100.0f;
			const float maxExposure = parameters.ExposureAtISO100 * cam->MaxISO / 100.0f;
			parameters.LuminanceRange = { targetLuminance / maxExposure, targetLuminance / minExposure };
		} else {
			parameters.CompensationEV = 0.0f;
			const float meteredLuminance = exp2(cam->EV100 - 3.0f);
			parameters.LuminanceRange = { meteredLuminance, meteredLuminance };
		}
	}
	return parameters;
}

void HistogramAutoExposure::DrawCameraExposureReadout()
{
	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (!cam)
		return;

	const auto parameters = GetExposureParameters();
	float iso = cam->ISO;
	if (cam->Exposure == CinematicCamera::ExposureMode::AutoISO) {
		exposureReadbackRequestFrame = static_cast<int64_t>(globals::state->frameCount);
		if (resetAdaptation || adaptationReadbackFrame < 0 || adaptationReadbackFrame < static_cast<int64_t>(globals::state->frameCount) - 8) {
			ImGui::TextDisabled("%s", T("feature.post_processing.cinematic_camera.metering", "Metering..."));
			return;
		}
		const float requestedISO = 100.0f * parameters.ExposureTarget * exp2(parameters.CompensationEV) /
		                           (std::max(adaptationValue, 1e-5f) * parameters.ExposureAtISO100);
		iso = std::clamp(requestedISO, cam->MinISO, cam->MaxISO);
		ImGui::Text(T("feature.post_processing.cinematic_camera.auto_iso_readout", "Metered ISO: %.0f (range %.0f - %.0f)"), iso, cam->MinISO, cam->MaxISO);
		if (requestedISO < cam->MinISO || requestedISO > cam->MaxISO) {
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextDisabled("%s", requestedISO < cam->MinISO ?
										  T("feature.post_processing.cinematic_camera.iso_at_minimum", "Minimum ISO reached: overexposed. Close the aperture or shorten the shutter time.") :
										  T("feature.post_processing.cinematic_camera.iso_at_maximum", "Maximum ISO reached: underexposed. Open the aperture, lengthen the shutter time or raise the ISO limit."));
			ImGui::PopTextWrapPos();
		}
	}
	const float exposure = parameters.ExposureAtISO100 * iso / 100.0f;
	const float cameraEV100 = cam->EV100 + log2(cam->ISO / iso);
	ImGui::Text(T("feature.post_processing.cinematic_camera.camera_ev100", "Camera Settings: %.2f EV100"), cameraEV100);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.ev100_hint", "EV100 = log2(f-number squared / shutter seconds * 100 / ISO). Exposure gain = 1 / (1.2 * 2^EV100), using saturation-based ISO and lens attenuation q = 0.65. Auto ISO meters scene luminance with K = 12.5; the metered value maps to 0.104167 before tone mapping. Requires Linear Lighting + PBR lighting units."));
	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.final_global_exposure_ev", "Global Exposure Gain: %.6g (%+.2f stops)"), exposure, log2(exposure));
}

void HistogramAutoExposure::DrawMeterHistory() const
{
	if (historyCount < 2)
		return;

	float low = meterHistory[0].x, high = low;
	for (size_t i = 0; i < historyCount; ++i) {
		low = std::min({ low, meterHistory[i].x, meterHistory[i].y });
		high = std::max({ high, meterHistory[i].x, meterHistory[i].y });
	}
	low = std::floor(low - 0.25f);
	high = std::ceil(high + 0.25f);
	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.history", "Metered and adapted brightness (%.0f to %.0f EV100)"), low, high);
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	const ImVec2 size{ std::max(ImGui::GetContentRegionAvail().x, 1.f), 5.f * ImGui::GetTextLineHeight() };
	ImGui::InvisibleButton("##meter_history", size);
	auto* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(origin, { origin.x + size.x, origin.y + size.y }, ImGui::GetColorU32(ImGuiCol_FrameBg));
	const auto point = [&](size_t i, float ev) {
		return ImVec2(origin.x + size.x * static_cast<float>(i) / static_cast<float>(meterHistory.size() - 1),
			origin.y + size.y * (high - ev) / (high - low));
	};
	const size_t first = meterHistory.size() - historyCount;
	for (size_t i = first + 1; i < meterHistory.size(); ++i) {
		const auto& a = meterHistory[(historyNext + i - 1) % meterHistory.size()];
		const auto& b = meterHistory[(historyNext + i) % meterHistory.size()];
		draw->AddLine(point(i - 1, a.x), point(i, b.x), ImGui::GetColorU32(IM_COL32(255, 128, 232, 255)));
		draw->AddLine(point(i - 1, a.y), point(i, b.y), ImGui::GetColorU32(IM_COL32(0, 255, 0, 255)));
	}
}

void HistogramAutoExposure::DrawSettings()
{
	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (cam) {
		DrawCameraControlledNote(T("feature.post_processing.histogram_auto_exposure.cinematic_controlled", "Exposure mode, compensation and limits are controlled by Cinematic Camera. The saved settings below apply again when it is disabled."));
		DrawCameraExposureReadout();
	}

	ImGui::SeparatorText(T("feature.post_processing.histogram_auto_exposure.section_exposure", "Exposure"));
	ImGui::BeginDisabled(cam != nullptr);
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.exposure_compensation", "Exposure Compensation"), &settings.ExposureCompensation, -5.f, 5.f, "%+.2f EV");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.applying_additional_exposure_adjustment_to_the_image", "Applying additional exposure adjustment to the image."));
	ImGui::EndDisabled();

	ImGui::TextWrapped("%s", T("feature.post_processing.histogram_auto_exposure.ev100_units", "Scene EV100 = log2(luminance in cd/m2) + 3 (K = 12.5). 0 EV100 = 0.125 cd/m2. Uses the Physical Sky / Linear Lighting unit scale; other lights are not yet physically calibrated. Exposure compensation is a relative adjustment in stops."));

	ImGui::Checkbox(T("feature.post_processing.histogram_auto_exposure.ev_adaptation", "Adapt in stops"), &settings.UseEVAdaptation);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.ev_adaptation_hint", "Move smoothly in exposure stops. Adaptation Speed controls entry into brighter scenes. Dark Adaptation Speed controls entry into darker scenes."));
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.adaptation_speed", "Adaptation Speed"), &settings.AdaptSpeed, 0.1f, 5.f, "%.2f");
	if (settings.UseEVAdaptation)
		ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.dark_adaptation_speed", "Dark Adaptation Speed"), &settings.DarkAdaptSpeed, 0.1f, 5.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.lightning_hold", "Lightning Hold"), &settings.LightningHoldSeconds, 0.f, 0.5f, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.lightning_hold_hint", "Hold exposure during a lightning flash and for this long afterward. Set to zero to keep metering through flashes."));
	ImGui::SliderFloat2(T("feature.post_processing.histogram_auto_exposure.focus_area", "Focus Area"), &settings.AdaptArea.x, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.specifies_the_proportion_of_the_area_width_height", "Specifies the proportion of the area [width, height] that auto exposure will adapt to."));

	ImGui::BeginDisabled(cam != nullptr);
	ImGui::SliderFloat2(T("feature.post_processing.histogram_auto_exposure.adaptation_range", "Adaptation Range"), &settings.AdaptationRange.x, -10.f, 21.f, "%.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			T("feature.post_processing.histogram_auto_exposure.min_max_the_average_scene_luminance_will_be",
				"[Min, Max] The average scene luminance will be clamped between them when doing auto exposure. "
				"Turning up the minimum, for example, makes it adapt less to darkness and therefore prevents over-brightening of dark scenes."));
	ImGui::EndDisabled();

	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.highlight_suppression", "Highlight Suppression"), &settings.HighlightSuppression, 0.f, 0.95f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.highlight_suppression_hint", "Reduce the influence of bright surfaces such as windows and flames on the meter. Requires depth. Sky pixels use Sky Weight separately."));
	ImGui::BeginDisabled(settings.HighlightSuppression <= 0.f);
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.highlight_start", "Highlight Start"), &settings.HighlightStartEV, -10.f, 18.f, "%.2f EV100", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.highlight_start_hint", "Suppression starts at this scene brightness and reaches full strength three stops above it."));
	ImGui::EndDisabled();
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.sky_weight", "Sky Weight"), &settings.SkyWeight, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.sky_weight_tooltip", "Scales how much sky pixels contribute to exposure metering. Lower values prevent bright skies from darkening foreground terrain."));

	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.sun_disc_exclusion", "Sun Disc Exclusion"), &settings.SunDiscExclusion, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.sun_disc_exclusion_tooltip", "Suppresses sky metering around the projected sun disc so glancing near the sun does not cause abrupt exposure drops."));

	ImGui::BeginDisabled(settings.SunDiscExclusion <= 1e-4f);
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.sun_disc_radius", "Sun Disc Radius"), &settings.SunDiscRadius, 0.5f, 15.f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.sun_disc_radius_tooltip", "Angular radius around the sun center affected by Sun Disc Exclusion, with a smooth outer falloff."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T("feature.post_processing.histogram_auto_exposure.purkinje_effect", "Purkinje Effect"));
	Util::SettingHint(
		T("feature.post_processing.histogram_auto_exposure.the_purkinje_effect_simulates_the_blue_shift_of",
			"The Purkinje effect simulates the blue shift of human vision under low light.\n"
			"If you don't like the effect, you can set the strength to zero."),
		false);

	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.max_strength", "Max Strength"), &settings.PurkinjeStrength, 0.f, 5.f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.fade_in_ev", "Fade In EV100"), &settings.PurkinjeStartEV, -10.f, 3.f, "%.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.the_purkinje_effect_will_start_to_take_place", "The Purkinje effect will start to take place when the average scene luminance falls lower than this."));
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.max_effect_ev", "Max Effect EV100"), &settings.PurkinjeMaxEV, -7.f, 3.f, "%.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.from_this_point_onward_the_purkinje_effect_remains", "From this point onward, the Purkinje effect remains the greatest."));
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.purkinje_local_weight", "Local Adaptation Weight"), &settings.PurkinjeLocalWeight, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.purkinje_local_weight_tooltip", "Blends global scene dark adaptation with per-pixel luminance so torches, fires, and spells stay warm photopic while dark shadows shift into mesopic/scotopic vision. Set to 0 for legacy global-only Purkinje."));
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.scotopic_desaturation", "Scotopic Desaturation"), &settings.ScotopicDesaturation, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.scotopic_desaturation_tooltip", "Attenuates chromatic saturation in deep rod-dominated shadows to match physiological scotopic vision."));
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.scotopic_grain_strength", "Scotopic Grain Strength"), &settings.ScotopicGrainStrength, 0.f, 0.1f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.scotopic_grain_strength_tooltip", "Adds subtle temporally animated low-light photon/neural grain strictly in rod-dominated shadows. Bright sunlit and torchlit pixels receive zero grain."));

	if (ImGui::CollapsingHeader(T("feature.post_processing.histogram_auto_exposure.histogram", "Histogram"))) {
		histogramReadbackRequested = true;
		histogramReadbackRequestFrame = static_cast<int64_t>(globals::state->frameCount);
		if (!historyCount) {
			ImGui::TextDisabled("%s", T("feature.post_processing.cinematic_camera.metering", "Metering..."));
			return;
		}

		constexpr float kMinEV100 = -10.f;
		constexpr float kMaxEV100 = 21.f;
		constexpr int kHistogramBins = 256;
		constexpr int kFirstLuminanceBin = 1;
		constexpr int kLastLuminanceBin = kHistogramBins - 1;

		const float meteredEV100 = log2(std::max(meteredValue, 1e-5f)) + 3.0f;
		const float adaptedLum = std::max(adaptationValue, 1e-5f);
		const float adaptedEV100 = log2(adaptedLum) + 3.0f;
		const auto parameters = GetExposureParameters();
		const float compensationScale = exp2(parameters.CompensationEV);
		const float clampedAdaptedLum = std::clamp(adaptedLum, parameters.LuminanceRange.x, parameters.LuminanceRange.y);
		const float compensatedTargetLum = clampedAdaptedLum / compensationScale;
		const float compensatedTargetEV100 = log2(compensatedTargetLum) + 3.0f;
		const float finalExposure = parameters.ExposureTarget * compensationScale / clampedAdaptedLum;
		const float finalExposureEV = log2(finalExposure);

		ImGui::Text(T("feature.post_processing.histogram_auto_exposure.adapted_luminance_ev", "Adapted Luminance: %.6g cd/m2 (%.2f EV100)"), adaptedLum, adaptedEV100);
		ImGui::Text(T("feature.post_processing.histogram_auto_exposure.compensated_target_ev", "Exposure Target: %.6g cd/m2 (%.2f EV100)"), compensatedTargetLum, compensatedTargetEV100);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.target_hint", "Scene luminance after adaptation limits and exposure compensation. It maps to 0.18 in standalone auto exposure, or 0.104167 with Cinematic Camera (K = 12.5, q = 0.65), before tone mapping. The exposure gain readout is log2(gain) in stops, not EV100."));
		ImGui::Text(T("feature.post_processing.histogram_auto_exposure.final_global_exposure_ev", "Global Exposure Gain: %.6g (%+.2f stops)"), finalExposure, finalExposureEV);

		float maxBin = 1.f;
		for (int i = 0; i < kHistogramBins; i++) {
			maxBin = std::max(maxBin, static_cast<float>(histogramData[i]));
		}

		ImGui::Text(T("feature.post_processing.histogram_auto_exposure.luminance_histogram_ev", "Luminance Histogram (%.0f - %.0f EV100)"), kMinEV100, kMaxEV100);
		const ImVec2 canvasPos = ImGui::GetCursorScreenPos();
		const ImVec2 canvasSize = ImVec2(ImGui::GetContentRegionAvail().x, 120.f);
		ImGui::InvisibleButton("##histogram_canvas", canvasSize);

		auto* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled(canvasPos, ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y), ImGui::GetColorU32(IM_COL32(18, 18, 18, 255)));
		drawList->AddRect(canvasPos, ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y), ImGui::GetColorU32(IM_COL32(80, 80, 80, 255)));

		const float binWidth = canvasSize.x / static_cast<float>(kHistogramBins);
		for (int i = 0; i < kHistogramBins; i++) {
			const float binValue = static_cast<float>(histogramData[i]);
			const float barHeight = canvasSize.y * std::clamp(binValue / maxBin, 0.f, 1.f);
			const float x0 = canvasPos.x + static_cast<float>(i) * binWidth;
			const float x1 = canvasPos.x + static_cast<float>(i + 1) * binWidth;
			const float y0 = canvasPos.y + canvasSize.y - barHeight;
			const ImU32 color = i == 0 ? IM_COL32(90, 90, 90, 180) : IM_COL32(90, 150, 220, 220);
			drawList->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, canvasPos.y + canvasSize.y), ImGui::GetColorU32(color));
		}

		auto evToX = [&](float ev) {
			const float norm = std::clamp((ev - kMinEV100) / (kMaxEV100 - kMinEV100), 0.f, 1.f);
			const float bin = static_cast<float>(kFirstLuminanceBin) + norm * static_cast<float>(kLastLuminanceBin - kFirstLuminanceBin);
			return canvasPos.x + (bin + 0.5f) * binWidth;
		};

		auto drawMarker = [&](float ev, ImU32 color) {
			const float x = evToX(ev);
			drawList->AddLine(ImVec2(x, canvasPos.y), ImVec2(x, canvasPos.y + canvasSize.y), ImGui::GetColorU32(color), 2.f);
		};

		drawMarker(log2(parameters.LuminanceRange.x) + 3.0f, IM_COL32(255, 200, 0, 255));
		drawMarker(log2(parameters.LuminanceRange.y) + 3.0f, IM_COL32(255, 200, 0, 255));
		drawMarker(meteredEV100, IM_COL32(255, 128, 232, 255));
		drawMarker(adaptedEV100, IM_COL32(0, 255, 0, 255));
		drawMarker(compensatedTargetEV100, IM_COL32(0, 220, 255, 255));

		if (ImGui::IsItemHovered()) {
			const float mouseX = ImGui::GetIO().MousePos.x;
			const int bin = std::clamp(static_cast<int>((mouseX - canvasPos.x) / binWidth), 0, kHistogramBins - 1);
			ImGui::BeginTooltip();
			if (bin == 0) {
				ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.bin_0_below_luminance_threshold", "Bin 0: below luminance threshold"));
			} else {
				const float histogramPos = static_cast<float>(bin - kFirstLuminanceBin) / static_cast<float>(kLastLuminanceBin - kFirstLuminanceBin);
				const float ev = histogramPos * (kMaxEV100 - kMinEV100) + kMinEV100;
				ImGui::Text(T("feature.post_processing.histogram_auto_exposure.bin", "Bin: %d"), bin);
				ImGui::Text(T("feature.post_processing.histogram_auto_exposure.luminance", "Luminance: %.6g cd/m2"), exp2(ev - 3.0f));
				ImGui::Text(T("feature.post_processing.histogram_auto_exposure.ev", "EV100: %.2f"), ev);
			}
			ImGui::Text(T("feature.post_processing.histogram_auto_exposure.samples", "Samples: %u"), histogramData[bin]);
			ImGui::EndTooltip();
		}

		ImGui::TextColored(ImVec4(1, 0.5f, 0.91f, 1), T("feature.post_processing.histogram_auto_exposure.metered_ev", "Metered %.2f EV100 (gap %+.2f stops)"), meteredEV100, meteredEV100 - adaptedEV100);
		ImGui::TextColored(ImVec4(0, 1, 0, 1), T("feature.post_processing.histogram_auto_exposure.green_adapted_ev", "Green: Adapted EV100"));
		ImGui::SameLine();
		ImGui::TextColored(ImVec4(0, 0.86f, 1, 1), T("feature.post_processing.histogram_auto_exposure.cyan_compensation_target", "Cyan: Compensation Target"));
		ImGui::SameLine();
		ImGui::TextColored(ImVec4(1, 0.8f, 0, 1), T("feature.post_processing.histogram_auto_exposure.yellow_adaptation_range", "Yellow: Adaptation Range"));
		DrawMeterHistory();
	} else {
		histogramReadbackRequested = false;
	}
}

void HistogramAutoExposure::RestoreDefaultSettings()
{
	settings = {};
}

void HistogramAutoExposure::LoadSettings(json& o_json)
{
	settings = o_json;
	if (!std::isfinite(settings.AdaptSpeed))
		settings.AdaptSpeed = Settings{}.AdaptSpeed;
	settings.DarkAdaptSpeed = std::isfinite(settings.DarkAdaptSpeed) ? std::clamp(settings.DarkAdaptSpeed, 0.1f, 5.f) : 0.85f;
	settings.LightningHoldSeconds = std::isfinite(settings.LightningHoldSeconds) ? std::clamp(settings.LightningHoldSeconds, 0.f, 0.5f) : 0.f;
	settings.HighlightSuppression = std::isfinite(settings.HighlightSuppression) ? std::clamp(settings.HighlightSuppression, 0.f, 0.95f) : 0.f;
	settings.HighlightStartEV = std::isfinite(settings.HighlightStartEV) ? std::clamp(settings.HighlightStartEV, -10.f, 18.f) : 2.f;
	settings.SkyWeight = std::isfinite(settings.SkyWeight) ? std::clamp(settings.SkyWeight, 0.f, 1.f) : 1.f;
	settings.SunDiscExclusion = std::isfinite(settings.SunDiscExclusion) ? std::clamp(settings.SunDiscExclusion, 0.f, 1.f) : 0.f;
	settings.SunDiscRadius = std::isfinite(settings.SunDiscRadius) ? std::clamp(settings.SunDiscRadius, 0.5f, 15.f) : 3.f;
	settings.PurkinjeStrength = std::isfinite(settings.PurkinjeStrength) ? std::max(settings.PurkinjeStrength, 0.f) : 0.f;
	settings.PurkinjeLocalWeight = std::isfinite(settings.PurkinjeLocalWeight) ? std::clamp(settings.PurkinjeLocalWeight, 0.f, 1.f) : 0.75f;
	settings.ScotopicDesaturation = std::isfinite(settings.ScotopicDesaturation) ? std::clamp(settings.ScotopicDesaturation, 0.f, 1.f) : 0.35f;
	settings.ScotopicGrainStrength = std::isfinite(settings.ScotopicGrainStrength) ? std::clamp(settings.ScotopicGrainStrength, 0.f, 0.1f) : 0.015f;
}

void HistogramAutoExposure::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HistogramAutoExposure::ResetMeterHistory()
{
	// Ignore any in-flight staging copy from the previous world. The next valid
	// histogram clears its bins and seeds adaptation directly from scene light.
	resetAdaptation = true;
	preExposureReadbackPending.fill(false);
	preExposureCompletedFrame = 0;
	preExposureLuminance = 0.18f;
	lightningHoldRemaining = 0.f;
	adaptationReadbackFrame = -1;
	histogramPending = adaptationPending = false;
	historyCount = historyNext = 0;
}

void HistogramAutoExposure::SetupResources()
{
	ResetMeterHistory();
	logger::debug("Creating buffers...");
	{
		autoExposureCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<AutoExposureCB>(), "HistogramAutoExposure::AutoExposureCB");

		histogramSB = std::make_unique<StructuredBuffer>(StructuredBufferDesc<uint>(256u, true, false), 256, "HistogramAutoExposure::HistogramSB");
		histogramSB->CreateUAV();

		adaptationSB = std::make_unique<StructuredBuffer>(StructuredBufferDesc<float>(2u, true, false), 2, "HistogramAutoExposure::AdaptationSB");
		adaptationSB->CreateSRV();
		adaptationSB->CreateUAV();
	}

	// Create staging buffers for histogram readback
	{
		auto device = globals::d3d::device;

		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = sizeof(uint32_t) * 256;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		histogramCopy.Create(device);
		adaptationCopy.Create(device);
		histogramStagingBuffer = nullptr;
		DX::ThrowIfFailed(device->CreateBuffer(&stagingDesc, nullptr, histogramStagingBuffer.put()));
		Util::SetResourceName(histogramStagingBuffer.get(), "HistogramAutoExposure::HistogramStaging");

		D3D11_BUFFER_DESC adaptDesc{};
		adaptDesc.ByteWidth = 2 * sizeof(float);
		adaptDesc.Usage = D3D11_USAGE_STAGING;
		adaptDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		adaptationStagingBuffer = nullptr;
		DX::ThrowIfFailed(device->CreateBuffer(&adaptDesc, nullptr, adaptationStagingBuffer.put()));
		Util::SetResourceName(adaptationStagingBuffer.get(), "HistogramAutoExposure::AdaptationStaging");
		for (size_t i = 0; i < preExposureReadback.size(); ++i) {
			preExposureCopy[i].Create(device);
			preExposureReadback[i] = nullptr;
			DX::ThrowIfFailed(device->CreateBuffer(&adaptDesc, nullptr, preExposureReadback[i].put()));
			Util::SetResourceName(preExposureReadback[i].get(), "PostProcessing::PreExposureReadback%zu", i);
		}
	}

	CompileComputeShaders();
}

void HistogramAutoExposure::ClearShaderCache()
{
	resetAdaptation = true;
	histogramPending = adaptationPending = false;
	historyCount = historyNext = 0;
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&histogramCS, &histogramAvgCS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto shader : shaderPtrs)
			if ((*shader)) {
				(*shader)->Release();
				shader->detach();
			}
	}

	CompileComputeShaders();
}

void HistogramAutoExposure::CompileComputeShaders()
{
	const std::vector<ComputeShaderCompileInfo> shaderInfos = {
		{ &histogramCS, "histogram.cs.hlsl", {}, "CS_Histogram" },
		{ &histogramAvgCS, "histogram.cs.hlsl", {}, "CS_Average" },
	};

	CompileComputeShadersAsync(L"Data\\Shaders\\PostProcessing\\HistogramAutoExposure", shaderInfos);
}

void HistogramAutoExposure::PollMeterReadback(bool histogramActive, bool cameraActive)
{
	if (!histogramActive) {
		historyCount = historyNext = 0;
		histogramPending = false;
		if (!cameraActive) {
			adaptationPending = false;
			return;
		}
	}

	// Leave an in-flight copy alone. The UI can reuse its last sample without stalling the render thread.
	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (histogramPending && histogramCopy.Ready(context) && SUCCEEDED(context->Map(histogramStagingBuffer.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
		memcpy(histogramData.data(), mapped.pData, sizeof(histogramData));
		context->Unmap(histogramStagingBuffer.get(), 0);
		histogramPending = false;
	}
	if (adaptationPending && adaptationCopy.Ready(context) && SUCCEEDED(context->Map(adaptationStagingBuffer.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
		const auto* values = static_cast<const float*>(mapped.pData);
		adaptationValue = values[0];
		meteredValue = values[1];
		context->Unmap(adaptationStagingBuffer.get(), 0);
		adaptationPending = false;
		adaptationReadbackFrame = static_cast<int64_t>(globals::state->frameCount);
		if (histogramActive) {
			meterHistory[historyNext] = { std::log2(std::max(meteredValue, 1e-5f)) + 3.f, std::log2(std::max(adaptationValue, 1e-5f)) + 3.f };
			historyNext = (historyNext + 1) % meterHistory.size();
			historyCount = std::min(historyCount + 1, meterHistory.size());
		}
	}
}

void HistogramAutoExposure::Draw(TextureInfo& inout_tex)
{
	auto context = globals::d3d::context;
	auto state = globals::state;

	// The non-linear and handed-off paths can run without GetPreExposure.
	if (owner && owner->ConsumeExposureReset())
		ResetMeterHistory();
	if (!ExposureTiming::CanMeter(*state) || !AllShadersReady({ &histogramCS, &histogramAvgCS }))
		return;

	// Resolve active render dimensions (before upscaling, kMAIN stores the rendered scene
	// inside its dynamic-resolution top-left sub-rectangle).
	D3D11_TEXTURE2D_DESC desc;
	inout_tex.tex->GetDesc(&desc);
	const float2 dynamicSize = Util::ConvertToDynamic(float2{ static_cast<float>(desc.Width), static_cast<float>(desc.Height) });
	const uint32_t activeWidth = std::clamp(static_cast<uint32_t>(std::lround(dynamicSize.x)), 1u, desc.Width);
	const uint32_t activeHeight = std::clamp(static_cast<uint32_t>(std::lround(dynamicSize.y)), 1u, desc.Height);

	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV();
	const uint32_t meteringFlags =
		(depthSRV ? kMeteringFlagHasDepth : 0u) |
		(globals::features::reverseZ.IsActive() ? kMeteringFlagReverseZ : 0u) |
		(settings.UseEVAdaptation ? kMeteringFlagEVAdaptation : 0u) |
		(resetAdaptation ? kMeteringFlagReset : 0u);

	float2 sunNDC = { 0.f, 0.f };
	float2 invProjScale = { 1.f, 1.f };
	float sunExclusionStrength = 0.f;
	float sunInnerCos = 1.f;
	float sunOuterCos = 0.99f;

	const float sunExclusionSetting = std::clamp(settings.SunDiscExclusion, 0.f, 1.f);
	const auto& scene = WeatherContext::Get();
	if (sunExclusionSetting > 1e-4f && scene.fullSky && !scene.interior) {
		const auto& sunDir = WeatherContext::GetSun();
		const float sunVisibility = sunDir.visibility;
		if (sunVisibility > 1e-4f) {
			const auto& fb = globals::game::frameBufferCached;
			const auto& proj = fb.GetCameraProjUnjittered();
			const float projX = std::abs(proj.m[0][0]);
			const float projY = std::abs(proj.m[1][1]);
			if (std::isfinite(projX) && std::isfinite(projY) && projX > 1e-4f && projY > 1e-4f) {
				const auto viewProj = fb.GetCameraViewProjUnjittered().Transpose();
				const auto clip = DirectX::SimpleMath::Vector4::Transform(
					DirectX::SimpleMath::Vector4(sunDir.x, sunDir.y, sunDir.z, 0.0f), viewProj);
				if (std::isfinite(clip.x) && std::isfinite(clip.y) && std::isfinite(clip.w) && clip.w > 1e-3f) {
					const float ndcX = clip.x / clip.w;
					const float ndcY = clip.y / clip.w;
					if (std::isfinite(ndcX) && std::isfinite(ndcY) && std::abs(ndcX) < 8.f && std::abs(ndcY) < 8.f) {
						const float innerRad = DirectX::XMConvertToRadians(std::clamp(settings.SunDiscRadius, 0.5f, 15.f));
						const float outerRad = std::min(innerRad * 1.75f, DirectX::XMConvertToRadians(30.f));
						sunNDC = { ndcX, ndcY };
						invProjScale = { 1.0f / projX, 1.0f / projY };
						sunExclusionStrength = sunExclusionSetting * sunVisibility;
						sunInnerCos = std::cos(innerRad);
						sunOuterCos = std::cos(outerRad);
					}
				}
			}
		}
	}

	const auto parameters = GetExposureParameters();

	const float hold = settings.LightningHoldSeconds > 0.f && !resetAdaptation && !scene.interior ? settings.LightningHoldSeconds : 0.f;
	const bool flash = hold > 0.f && WeatherContext::LightningActive();
	const float dt = ExposureTiming::MeteringDelta(RE::BSTimer::GetSingleton()->realTimeDelta, hold, flash, lightningHoldRemaining);
	AutoExposureCB cbData = {
		.AdaptArea = settings.AdaptArea,
		.AdaptationRange = parameters.LuminanceRange,
		.AdaptLerp = resetAdaptation ? 1.f : ExposureTiming::Response(dt, settings.AdaptSpeed),
		.ExposureCompensation = exp2(parameters.CompensationEV),
		.PurkinjeStartEV = settings.PurkinjeStartEV,
		.PurkinjeMaxEV = settings.PurkinjeMaxEV,
		.PurkinjeStrength = std::max(settings.PurkinjeStrength, 0.f),
		.ExposureTarget = parameters.ExposureTarget,
		.PurkinjeLocalWeight = std::clamp(settings.PurkinjeLocalWeight, 0.f, 1.f),
		.ScotopicDesaturation = std::clamp(settings.ScotopicDesaturation, 0.f, 1.f),
		.ScotopicGrainStrength = std::clamp(settings.ScotopicGrainStrength, 0.f, 0.1f),
		.AutoExposureFrameCount = state->frameCount,
		.SkyWeight = std::clamp(settings.SkyWeight, 0.f, 1.f),
		.SunExclusionStrength = sunExclusionStrength,
		.SunNDC = sunNDC,
		.InvProjScale = invProjScale,
		.SunInnerCos = sunInnerCos,
		.SunOuterCos = sunOuterCos,
		.MeterWidth = activeWidth,
		.MeterHeight = activeHeight,
		.MeteringFlags = meteringFlags,
		.DarkAdaptLerp = settings.UseEVAdaptation ? ExposureTiming::Response(dt, settings.DarkAdaptSpeed) : 0.f,
		.HighlightSuppression = settings.HighlightSuppression,
		.HighlightStartEV = settings.HighlightStartEV,
	};
	autoExposureCB->Update(cbData);

	std::array<ID3D11ShaderResourceView*, 2> srvs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 2> uavs = { nullptr };
	ID3D11Buffer* cb = autoExposureCB->CB();

	auto resetViews = [&]() {
		srvs.fill(nullptr);
		uavs.fill(nullptr);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	};

	context->CSSetConstantBuffers(1, 1, &cb);
	globals::profiler->BeginPass("PostProcessing::HistogramAutoExposure");
	state->BeginPerfEvent("Histogram Auto Exposure");

	const bool histogramReadbackActive =
		histogramReadbackRequested &&
		ImGui::GetCurrentContext() &&
		histogramReadbackRequestFrame >= static_cast<int64_t>(globals::state->frameCount) - 1;
	if (!histogramReadbackActive)
		histogramReadbackRequested = false;
	const bool exposureReadbackActive =
		ImGui::GetCurrentContext() &&
		exposureReadbackRequestFrame >= 0 &&
		exposureReadbackRequestFrame >= static_cast<int64_t>(globals::state->frameCount) - 1;
	PollMeterReadback(histogramReadbackActive, exposureReadbackActive);

	{
		state->BeginPerfEvent("Calculate Histogram");
		srvs[0] = inout_tex.srv;
		srvs[1] = depthSRV;
		uavs[0] = histogramSB->UAV();
		uavs[1] = adaptationSB->UAV();
		if (resetAdaptation) {
			constexpr UINT zeros[4]{};
			context->ClearUnorderedAccessViewUint(uavs[0], zeros);
		}

		context->CSSetShaderResources(0, (UINT)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (UINT)uavs.size(), uavs.data(), nullptr);

		// Calculate histogram over the active render region (each 32x32 group samples 256x256 pixels).
		context->CSSetShader(histogramCS.get(), nullptr, 0);
		const uint32_t sampleCellsX = (activeWidth + 7u) >> 3;
		const uint32_t sampleCellsY = (activeHeight + 7u) >> 3;
		const uint32_t dispatchX = (sampleCellsX + 31u) >> 5;
		const uint32_t dispatchY = (sampleCellsY + 31u) >> 5;

		context->Dispatch(dispatchX, dispatchY, 1);

		if (histogramReadbackActive && histogramStagingBuffer && !histogramPending) {
			uavs.fill(nullptr);
			context->CSSetUnorderedAccessViews(0, (UINT)uavs.size(), uavs.data(), nullptr);

			ID3D11Resource* histResource = nullptr;
			histogramSB->UAV()->GetResource(&histResource);
			context->CopyResource(histogramStagingBuffer.get(), histResource);
			histogramCopy.Signal(context);
			histogramPending = true;
			histResource->Release();

			uavs[0] = histogramSB->UAV();
			uavs[1] = adaptationSB->UAV();
			context->CSSetUnorderedAccessViews(0, (UINT)uavs.size(), uavs.data(), nullptr);
		}

		// Calculate average
		context->CSSetShader(histogramAvgCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		resetAdaptation = false;
		state->EndPerfEvent();
	}

	// Clean up
	resetViews();
	cb = nullptr;
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetShader(nullptr, nullptr, 0);

	// NOTE: We intentionally do NOT modify inout_tex here.
	// The adaptation result is stored in adaptationSB and will be consumed
	// by the Composite pass which applies exposure before color grading.
	state->EndPerfEvent();
	globals::profiler->EndPass();

	// Queue metering for a later frame. GetPreExposure never waits for the GPU.
	if (globals::features::linearLighting.IsLinearLightingActive()) {
		for (size_t i = 0; i < preExposureReadback.size(); ++i) {
			if (preExposureReadbackPending[i])
				continue;
			winrt::com_ptr<ID3D11Resource> resource;
			adaptationSB->SRV()->GetResource(resource.put());
			context->CopyResource(preExposureReadback[i].get(), resource.get());
			preExposureCopy[i].Signal(context);
			preExposureReadbackPending[i] = true;
			preExposureReadbackFrames[i] = state->frameCount;
			break;
		}
	}
	if ((histogramReadbackActive || exposureReadbackActive) && adaptationStagingBuffer && !adaptationPending) {
		ID3D11Resource* adaptResource = nullptr;
		adaptationSB->SRV()->GetResource(&adaptResource);
		context->CopyResource(adaptationStagingBuffer.get(), adaptResource);
		adaptResource->Release();
		adaptationCopy.Signal(context);
		adaptationPending = true;
	}
}
