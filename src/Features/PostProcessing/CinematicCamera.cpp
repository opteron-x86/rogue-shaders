#include "CinematicCamera.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PhysicalSky.h"
#include "Features/SkySync.h"
#include "Features/WetnessEffects.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "PhysicalLens.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace CinematicCamera
{
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::FilmbackSettings,
		Preset,
		SensorWidthMM,
		SensorHeightMM,
		GateFit)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::LensSettings,
		FocalLengthMM,
		FNumber,
		ApertureBladeCount,
		ApertureBladeRotationDeg,
		ApertureRoundness,
		AnamorphicSqueeze)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::FocusSettings,
		Mode,
		ManualDistanceM,
		ScreenPointUV,
		TransitionSpeed,
		ClickToFocus)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::ExposureSettings,
		Mode,
		ISO,
		MinISO,
		MaxISO,
		FrameRate,
		ShutterAngleDeg,
		ExposureCompensationEV)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		CinematicCamera::CameraSettings,
		Enabled,
		Filmback,
		Lens,
		Focus,
		Exposure)

	// FOV write bounds; matches what the game UI accepts.
	constexpr float kMinFOVDeg = 5.0f;
	constexpr float kMaxFOVDeg = 150.0f;
	// FOV comparisons use a small epsilon so float round-trips through the
	// game never look like an external takeover.
	constexpr float kFovEpsilon = 1e-3f;

	bool PollViewportClick(float2& a_uv)
	{
		// Same visibility and capture rules as Effects11's EffectManager::UpdateCursorData:
		// the cursor is only on screen while the menu is open, and clicks over any ImGui
		// window belong to that window.
		const auto* menu = globals::menu;
		if (!menu || !menu->IsOpen() || !ImGui::GetCurrentContext() || SceneWidgetInterceptor::IsArmed())
			return false;

		const auto& io = ImGui::GetIO();
		if (io.WantCaptureMouse || !io.MouseClicked[0] || io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f)
			return false;
		if (!std::isfinite(io.MousePos.x) || !std::isfinite(io.MousePos.y))
			return false;

		a_uv = float2(std::clamp(io.MousePos.x / io.DisplaySize.x, 0.0f, 1.0f),
			std::clamp(io.MousePos.y / io.DisplaySize.y, 0.0f, 1.0f));
		return true;
	}

	namespace
	{
		float SmoothStepScalar(float a_edge0, float a_edge1, float a_x)
		{
			if (a_edge1 <= a_edge0)
				return a_x >= a_edge1 ? 1.0f : 0.0f;
			const float t = std::clamp((a_x - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}

		float LinearStepScalar(float a_edge0, float a_edge1, float a_x)
		{
			if (a_edge1 <= a_edge0)
				return a_x >= a_edge1 ? 1.0f : 0.0f;
			return std::clamp((a_x - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
		}

		float3 GetCameraForwardWorld()
		{
			const auto invViewT = globals::game::frameBufferCached.GetCameraViewInverse().Transpose();
			float3 fwd = { invViewT._31, invViewT._32, invViewT._33 };
			const float lenSq = fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z;
			if (!std::isfinite(lenSq) || lenSq <= 1e-8f)
				return { 0.0f, 1.0f, 0.0f };
			const float invLen = 1.0f / std::sqrt(lenSq);
			return { fwd.x * invLen, fwd.y * invLen, fwd.z * invLen };
		}

		// Mirrors PhysSky::TrLutUv in features/Physical Sky/Shaders/PhysicalSky/Common.hlsli.
		float2 ComputePhysicalSkyTrLutUV(float a_radius, float a_cosSunZenith, float a_rPlanet, float a_rAtmosphere)
		{
			const float rPlanet = std::max(a_rPlanet, 1.0f);
			const float rAtmosphere = std::max(a_rAtmosphere, rPlanet + 1.0f);
			const float r = std::clamp(a_radius, rPlanet, rAtmosphere);
			const float atmHorizon = std::sqrt((rAtmosphere - rPlanet) * (rAtmosphere + rPlanet));
			const float localHorizon = std::sqrt(std::max(0.0f, (r - rPlanet) * (r + rPlanet)));
			const float mu = std::max(a_cosSunZenith, -localHorizon / r);
			const float rMu = r * mu;
			const float dist = std::max(0.0f, std::sqrt(std::max(0.0f, rMu * rMu + (rAtmosphere - r) * (rAtmosphere + r))) - rMu);
			const float nearest = rAtmosphere - r;
			const float farthest = localHorizon + atmHorizon;
			const float uUnit = std::clamp((dist - nearest) / std::max(farthest - nearest, 1.0f), 0.0f, 1.0f);
			const float vUnit = std::clamp(localHorizon / std::max(atmHorizon, 1.0f), 0.0f, 1.0f);
			constexpr float texelX = 1.0f / static_cast<float>(PhysicalSky::kTrLutW);
			constexpr float texelY = 1.0f / static_cast<float>(PhysicalSky::kTrLutH);
			return {
				0.5f * texelX + uUnit * (1.0f - texelX),
				0.5f * texelY + vUnit * (1.0f - texelY)
			};
		}
	}

	WeatherOpticalState SampleExteriorRainWetness()
	{
		WeatherOpticalState out{};
		const float3 camForward = GetCameraForwardWorld();
		out.cameraPitchSin = std::clamp(camForward.z, -1.0f, 1.0f);

		if (Util::IsInterior())
			return out;

		auto* sky = globals::game::sky;
		if (!sky || sky->mode.get() != RE::Sky::Mode::kFull)
			return out;

		out.exterior = true;

		float rawRain = 0.0f;
		float rawWetness = 0.0f;
		const auto& wetnessEffects = globals::features::wetnessEffects;
		if (wetnessEffects.loaded && wetnessEffects.settings.EnableWetnessEffects) {
			const auto wetData = wetnessEffects.GetCommonBufferData();
			rawRain = std::isfinite(wetData.Raining) ? std::clamp(wetData.Raining, 0.0f, 1.0f) : 0.0f;
			rawWetness = std::isfinite(wetData.Wetness) ? std::clamp(wetData.Wetness, 0.0f, 1.0f) : 0.0f;
		} else if (auto* precip = sky->precip) {
			// Fallback when WetnessEffects is disabled: mirror Sky::IsRaining() fade thresholds.
			float currentRaining = 0.0f;
			float lastRaining = 0.0f;
			if (precip->currentPrecip && sky->currentWeather)
				currentRaining = WetnessEffects::GetRainIntensity(precip->currentPrecip, sky->currentWeather);
			if (precip->lastPrecip && sky->lastWeather)
				lastRaining = WetnessEffects::GetRainIntensity(precip->lastPrecip, sky->lastWeather);

			float currentWeight = 0.0f;
			if (sky->currentWeather && sky->currentWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
				const float fadeIn = sky->currentWeather->data.precipitationBeginFadeIn * (1.0f / 255.0f);
				currentWeight = LinearStepScalar(fadeIn, 1.0f, sky->currentWeatherPct);
			}
			float lastWeight = 0.0f;
			if (sky->lastWeather && sky->lastWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
				const float fadeOut = sky->lastWeather->data.precipitationEndFadeOut * (1.0f / 255.0f);
				lastWeight = 1.0f - LinearStepScalar(0.0f, fadeOut, sky->currentWeatherPct);
			}
			rawRain = std::clamp(currentRaining * currentWeight + lastRaining * lastWeight, 0.0f, 1.0f);
			rawWetness = rawRain;
		}

		out.rainIntensity = rawRain;
		out.wetness = rawWetness;

		// Looking down shields the front lens element from falling rain; level catches
		// wind-driven spray and looking up takes full precipitation exposure.
		const float upwardWeight = SmoothStepScalar(-0.55f, 0.35f, out.cameraPitchSin);
		const float downwardDryMask = SmoothStepScalar(-0.75f, -0.30f, out.cameraPitchSin);
		const float precipitationDrive = rawRain > 1e-3f ? std::max(rawRain, rawWetness * 0.35f) : 0.0f;
		out.targetExposure = std::clamp(precipitationDrive * (0.30f + 0.70f * upwardWeight) * downwardDryMask, 0.0f, 1.0f);
		return out;
	}

	float SmoothWeatherExposure(float a_current, float a_target, float a_dt, bool a_reset)
	{
		const float clampedTarget = std::isfinite(a_target) ? std::clamp(a_target, 0.0f, 1.0f) : 0.0f;
		if (a_reset || !std::isfinite(a_current))
			return clampedTarget;

		const float dt = std::clamp(a_dt, 0.0f, 0.25f);
		// Build up wetting over ~2.5 s in rain; dry cleanly over ~3.5 s indoors or when looking down.
		const float tau = clampedTarget > a_current ? 2.5f : 3.5f;
		const float alpha = 1.0f - std::exp(-dt / tau);
		float next = a_current + (clampedTarget - a_current) * alpha;
		if (clampedTarget <= 0.0f && next < 1e-4f)
			next = 0.0f;
		return std::clamp(next, 0.0f, 1.0f);
	}

	SunOpticalState SampleSunOpticalState(float a_offscreenMargin)
	{
		SunOpticalState out{};
		if (Util::IsInterior())
			return out;

		auto* sky = globals::game::sky;
		if (!sky || sky->mode.get() != RE::Sky::Mode::kFull || !sky->sun || !sky->sun->root || !sky->root)
			return out;

		const float sunVis = Util::GetSunVisibility(sky->sun);
		if (sunVis <= 1e-4f)
			return out;

		const auto rawDir = globals::features::skySync.GetCelestialDirection(sky, SkySync::Caster::Sun);
		const float dirLenSq = rawDir.x * rawDir.x + rawDir.y * rawDir.y + rawDir.z * rawDir.z;
		if (!std::isfinite(dirLenSq) || dirLenSq <= 1e-8f)
			return out;
		const float invDirLen = 1.0f / std::sqrt(dirLenSq);
		out.sunDir = { rawDir.x * invDirLen, rawDir.y * invDirLen, rawDir.z * invDirLen };

		const float3 camForward = GetCameraForwardWorld();
		out.forwardDot = std::clamp(
			camForward.x * out.sunDir.x + camForward.y * out.sunDir.y + camForward.z * out.sunDir.z,
			-1.0f, 1.0f);

		// Compute horizon & weather attenuation before screen projection so PhysicalLens can also
		// consume forward-hemisphere visibility even when the sun is near/past the border.
		const auto& physSky = globals::features::physicalSky;
		const bool physSkyRendering = physSky.IsRendering();
		float horizonVis = SmoothStepScalar(-0.02f, 0.08f, out.sunDir.z);
		if (physSkyRendering) {
			const float rPlanet = std::max(physSky.cbData.rPlanet, 1.0f);
			const float obsRadius = std::max(physSky.cbData.zCameraPlanet, rPlanet);
			const float sinHorizon = std::clamp(rPlanet / obsRadius, 0.0f, 1.0f);
			const float cosHorizon = -std::sqrt(std::max(0.0f, 1.0f - sinHorizon * sinHorizon));
			const float discWidth = std::max(std::sin(physSky.cbData.diskAngularRadius.x) * sinHorizon, 0.005f);
			horizonVis = SmoothStepScalar(-discWidth, discWidth * 2.5f, out.sunDir.z - cosHorizon);

			if (physSky.texTrLut && physSky.texTrLut->srv) {
				out.trLutUV = ComputePhysicalSkyTrLutUV(obsRadius, out.sunDir.z, rPlanet, physSky.cbData.rAtmosphere);
				out.hasTrLut = true;
			}
			out.hasVolClouds = physSky.VolumetricCloudsEnabled() && physSky.texVolTr && physSky.texVolTr->srv;

			// Preserve solar working-gamut chromaticity from PhysicalSky while normalizing peak luminance.
			const float3 sc = physSky.cbData.sunlightColor;
			const float maxComp = std::max({ sc.x, sc.y, sc.z, 0.0f });
			if (std::isfinite(maxComp) && maxComp > 1e-4f)
				out.color = { std::max(sc.x, 0.0f) / maxComp, std::max(sc.y, 0.0f) / maxComp, std::max(sc.z, 0.0f) / maxComp };
		}

		// Attenuate smoothly under overcast / rainy weather when volumetric clouds are not active
		// (volumetric cloud occlusion is sampled directly from TexVolTr on the GPU when active).
		float weatherAtten = 1.0f;
		if (!out.hasVolClouds) {
			float sunGlare = 1.0f;
			if (sky->currentWeather || sky->lastWeather) {
				const float pct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
				const float curGlare = sky->currentWeather ? (sky->currentWeather->data.sunGlare * (1.0f / 255.0f)) : 0.0f;
				const float lastGlare = sky->lastWeather ? (sky->lastWeather->data.sunGlare * (1.0f / 255.0f)) : curGlare;
				sunGlare = std::lerp(lastGlare, curGlare, pct);
			}
			// Many clear weather mods author sunGlare in 0.25..1.0; keep full strength above 0.35
			// and fade smoothly toward zero in heavily overcast/stormy weather.
			weatherAtten = SmoothStepScalar(0.02f, 0.35f, sunGlare);
		}
		const auto weather = SampleExteriorRainWetness();
		weatherAtten *= (1.0f - 0.85f * weather.rainIntensity);

		out.visibility = std::clamp(sunVis * horizonVis * weatherAtten, 0.0f, 1.0f);
		if (out.visibility <= 1e-4f)
			return out;

		const auto viewProj = globals::game::frameBufferCached.GetCameraViewProjUnjittered().Transpose();
		const auto clip = DirectX::SimpleMath::Vector4::Transform(
			DirectX::SimpleMath::Vector4(out.sunDir.x, out.sunDir.y, out.sunDir.z, 0.0f), viewProj);
		if (!std::isfinite(clip.x) || !std::isfinite(clip.y) || !std::isfinite(clip.w) || clip.w <= 1e-3f)
			return out;

		const float ndcX = clip.x / clip.w;
		const float ndcY = clip.y / clip.w;
		if (!std::isfinite(ndcX) || !std::isfinite(ndcY))
			return out;

		const float margin = std::max(a_offscreenMargin, 1.05f);
		const float maxAxis = std::max(std::abs(ndcX), std::abs(ndcY));
		if (maxAxis >= margin)
			return out;

		out.ndc = { ndcX, ndcY };
		out.uv = { ndcX * 0.5f + 0.5f, 0.5f - ndcY * 0.5f };
		out.offscreenFade = 1.0f - SmoothStepScalar(0.95f, margin, maxAxis);
		out.valid = out.offscreenFade > 1e-4f;
		return out;
	}

	/////////////////////////////////////////////////////////////////////////////////
	// FocusResolver
	/////////////////////////////////////////////////////////////////////////////////

	bool FocusResolver::GetTargetLockEnabled()
	{
		return g_TDM && g_TDM->GetCurrentTarget();
	}

	bool FocusResolver::GetInDialogue()
	{
		return RE::MenuTopicManager::GetSingleton()->speaker || RE::MenuTopicManager::GetSingleton()->lastSpeaker;
	}

	// Thanks Ershin!
	RE::NiPoint3 FocusResolver::GetCameraPos()
	{
		auto player = RE::PlayerCharacter::GetSingleton();
		auto playerCamera = RE::PlayerCamera::GetSingleton();
		RE::NiPoint3 ret;

		if (playerCamera->currentState == playerCamera->GetRuntimeData().cameraStates[RE::CameraStates::kFirstPerson] ||
			playerCamera->currentState == playerCamera->GetRuntimeData().cameraStates[RE::CameraStates::kThirdPerson] ||
			playerCamera->currentState == playerCamera->GetRuntimeData().cameraStates[RE::CameraStates::kMount]) {
			RE::NiNode* root = playerCamera->cameraRoot.get();
			if (root) {
				ret.x = root->world.translate.x;
				ret.y = root->world.translate.y;
				ret.z = root->world.translate.z;
			}
		} else if (playerCamera->IsInFreeCameraMode()) {
			auto freeCameraState = static_cast<RE::FreeCameraState*>(playerCamera->currentState.get());
			ret = freeCameraState->translation;
		} else {
			RE::NiPoint3 playerPos = player->GetLookingAtLocation();

			ret.z = playerPos.z;
			ret.x = player->GetPositionX();
			ret.y = player->GetPositionY();
		}

		return ret;
	}

	RE::NiPoint3 FocusResolver::GetReferenceFocusPosition(RE::TESObjectREFR* a_ref)
	{
		RE::NiPoint3 targetPosition = a_ref->GetPosition();
		if (a_ref->IsActor()) {
			auto head = a_ref->GetNodeByName("NPC Head [Head]");
			if (head)
				targetPosition = head->world.translate;
		}
		return targetPosition;
	}

	float FocusResolver::GetDistanceToReference(RE::TESObjectREFR* a_ref)
	{
		auto* camera = RE::Main::WorldRootCamera();
		RE::NiPoint3 cameraPosition = camera ? camera->world.translate : GetCameraPos();
		return cameraPosition.GetDistance(GetReferenceFocusPosition(a_ref));
	}

	bool FocusResolver::GetReferenceFocusCoord(RE::TESObjectREFR* a_ref, float2& a_focusCoord)
	{
		auto* camera = RE::Main::WorldRootCamera();
		if (!camera)
			return false;

		float screenX = 0.0f;
		float screenY = 0.0f;
		float screenZ = 0.0f;
		if (!camera->WorldPtToScreenPt3(GetReferenceFocusPosition(a_ref), screenX, screenY, screenZ, 1e-5f) ||
			!std::isfinite(screenX) || !std::isfinite(screenY) || screenZ <= 0.0f ||
			screenX < 0.0f || screenX > 1.0f || screenY < 0.0f || screenY > 1.0f) {
			return false;
		}

		// WorldPtToScreenPt3 uses a bottom-left origin; texture UVs use a top-left origin.
		a_focusCoord = float2(screenX, 1.0f - screenY);
		return true;
	}

	RE::TESObjectREFR* FocusResolver::FindTarget(bool a_allowConsoleSelection, uint& a_currentRef)
	{
		RE::TESObjectREFR* target = nullptr;
		const auto consoleRef = RE::Console::GetSelectedRef();
		if (a_allowConsoleSelection) {
			if (consoleRef && !consoleRef->IsDisabled() && !consoleRef->IsDeleted() && consoleRef->Is3DLoaded()) {
				a_currentRef = consoleRef->formID;
				target = consoleRef.get();
			} else {
				a_currentRef = 0;
			}
		}

		if (GetTargetLockEnabled()) {
			target = g_TDM->GetCurrentTarget().get().get();
		}

		if (GetInDialogue()) {
			if (RE::MenuTopicManager::GetSingleton()->speaker) {
				target = RE::MenuTopicManager::GetSingleton()->speaker.get().get();
			} else {
				target = RE::MenuTopicManager::GetSingleton()->lastSpeaker.get().get();
			}
		}

		return target;
	}

	FocusResolver::TargetFocusResult FocusResolver::ResolveTarget(bool a_allowConsoleSelection, uint& a_currentRef)
	{
		TargetFocusResult result;

		RE::TESObjectREFR* target = FindTarget(a_allowConsoleSelection, a_currentRef);
		if (!target) {
			// Target lost: hold the last valid input.
			if (hasValidHistory) {
				result.hasTarget = true;
				result.projected = historyProjected;
				result.focusCoord = historyCoord;
				result.distanceM = historyDistanceM;
			}
			return result;
		}

		const float distanceGameUnits = GetDistanceToReference(target);
		result.hasTarget = true;
		result.distanceM = Util::Units::GameUnitsToMeters(distanceGameUnits);
		result.projected = GetReferenceFocusCoord(target, result.focusCoord);

		hasValidHistory = true;
		historyProjected = result.projected;
		historyCoord = result.focusCoord;
		historyDistanceM = result.distanceM;
		return result;
	}

	/////////////////////////////////////////////////////////////////////////////////
	// Controller: serialization
	/////////////////////////////////////////////////////////////////////////////////

	void Controller::LoadSettings(json& o_json)
	{
		settings = o_json;
		ValidateSettings();
	}

	void Controller::SaveSettings(json& o_json)
	{
		o_json = settings;
	}

	void Controller::RestoreDefaultSettings()
	{
		settings = CameraSettings{};
		ValidateSettings();
	}

	void Controller::ValidateSettings()
	{
		auto& fb = settings.Filmback;
		fb.Preset = std::clamp(fb.Preset, (int)FilmbackPreset::FullFrame, (int)FilmbackPreset::Custom);
		fb.GateFit = std::clamp(fb.GateFit, (int)GateFit::Horizontal, (int)GateFit::Vertical);
		// Non-custom presets own the sensor dimensions.
		switch ((FilmbackPreset)fb.Preset) {
		case FilmbackPreset::Super35:
			fb.SensorWidthMM = 24.89f;
			fb.SensorHeightMM = 18.66f;
			break;
		case FilmbackPreset::APSC:
			fb.SensorWidthMM = 23.6f;
			fb.SensorHeightMM = 15.7f;
			break;
		case FilmbackPreset::Custom:
			fb.SensorWidthMM = std::clamp(fb.SensorWidthMM, 1.0f, 100.0f);
			fb.SensorHeightMM = std::clamp(fb.SensorHeightMM, 1.0f, 100.0f);
			break;
		case FilmbackPreset::FullFrame:
		default:
			fb.SensorWidthMM = 36.0f;
			fb.SensorHeightMM = 24.0f;
			break;
		}

		auto& lens = settings.Lens;
		lens.FocalLengthMM = std::clamp(lens.FocalLengthMM, 1.0f, 300.0f);
		lens.FNumber = std::clamp(lens.FNumber, 0.7f, 32.0f);
		lens.ApertureBladeCount = std::clamp(lens.ApertureBladeCount, 4, 10);
		lens.ApertureBladeRotationDeg = std::clamp(lens.ApertureBladeRotationDeg, 0.0f, 360.0f);
		lens.ApertureRoundness = std::clamp(lens.ApertureRoundness, 0.0f, 1.0f);
		lens.AnamorphicSqueeze = SanitizeAnamorphicSqueeze(lens.AnamorphicSqueeze);

		auto& focus = settings.Focus;
		focus.Mode = std::clamp(focus.Mode, (int)FocusMode::Manual, (int)FocusMode::Target);
		focus.ManualDistanceM = std::clamp(focus.ManualDistanceM, 0.01f, 10000.0f);
		focus.ScreenPointUV.x = std::clamp(focus.ScreenPointUV.x, 0.0f, 1.0f);
		focus.ScreenPointUV.y = std::clamp(focus.ScreenPointUV.y, 0.0f, 1.0f);
		focus.TransitionSpeed = std::clamp(focus.TransitionSpeed, 0.1f, 1.0f);

		auto& exp = settings.Exposure;
		exp.Mode = std::clamp(exp.Mode, (int)ExposureMode::AutoISO, (int)ExposureMode::Manual);
		exp.ISO = std::clamp(exp.ISO, 25.0f, 12800.0f);
		exp.MinISO = std::clamp(exp.MinISO, 25.0f, 12800.0f);
		exp.MaxISO = std::clamp(exp.MaxISO, exp.MinISO, 12800.0f);
		exp.FrameRate = std::clamp(exp.FrameRate, 1.0f, 240.0f);
		exp.ShutterAngleDeg = std::clamp(exp.ShutterAngleDeg, 1.0f, 360.0f);
		exp.ExposureCompensationEV = std::clamp(exp.ExposureCompensationEV, -5.0f, 5.0f);
	}

	/////////////////////////////////////////////////////////////////////////////////
	// Controller: per-frame state
	/////////////////////////////////////////////////////////////////////////////////

	PhysicalCameraState Controller::BuildState(float viewportAspect) const
	{
		PhysicalCameraState s{};

		const auto& fb = settings.Filmback;
		const auto& lens = settings.Lens;
		const auto& focus = settings.Focus;
		const auto& exp = settings.Exposure;

		s.SensorWidthMM = fb.SensorWidthMM;
		s.SensorHeightMM = fb.SensorHeightMM;

		// The horizontal sensor extent that matches the game FOV under the gate fit.
		if ((GateFit)fb.GateFit == GateFit::Vertical) {
			s.EffectiveSensorWidthMM = fb.SensorHeightMM * viewportAspect;
			s.VerticalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(fb.SensorHeightMM / (2.0f * lens.FocalLengthMM)));
			s.HorizontalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(
																		std::tan(DirectX::XMConvertToRadians(s.VerticalFOVDeg) / 2.0f) * viewportAspect));
		} else {
			s.EffectiveSensorWidthMM = fb.SensorWidthMM;
			s.HorizontalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(fb.SensorWidthMM / (2.0f * lens.FocalLengthMM)));
			s.VerticalFOVDeg = DirectX::XMConvertToDegrees(2.0f * std::atan(
																	  fb.SensorWidthMM / (viewportAspect * 2.0f * lens.FocalLengthMM)));
		}

		s.FocalLengthMM = lens.FocalLengthMM;
		s.FNumber = lens.FNumber;
		s.ApertureBladeCount = lens.ApertureBladeCount;
		s.ApertureBladeRotationDeg = lens.ApertureBladeRotationDeg;
		s.ApertureRoundness = lens.ApertureRoundness;
		s.EntrancePupilMM = lens.FocalLengthMM / std::max(lens.FNumber, 0.1f);
		s.AnamorphicSqueeze = SanitizeAnamorphicSqueeze(lens.AnamorphicSqueeze);

		s.Mode = (FocusMode)focus.Mode;
		s.ManualDistanceM = focus.ManualDistanceM;
		s.ScreenPointUV = focus.ScreenPointUV;
		s.TransitionSpeed = focus.TransitionSpeed;

		s.Exposure = (ExposureMode)exp.Mode;
		s.ISO = exp.ISO;
		s.MinISO = exp.MinISO;
		s.MaxISO = exp.MaxISO;
		s.ExposureCompensationEV = exp.ExposureCompensationEV;
		s.ShutterAngleDeg = exp.ShutterAngleDeg;
		s.ShutterTimeS = exp.ShutterAngleDeg / (360.0f * exp.FrameRate);
		s.EV100 = std::log2(lens.FNumber * lens.FNumber / s.ShutterTimeS) - std::log2(exp.ISO / 100.0f);

		s.Valid = std::isfinite(s.HorizontalFOVDeg) && std::isfinite(s.EV100) &&
		          std::isfinite(s.EffectiveSensorWidthMM) && s.EffectiveSensorWidthMM > 0.0f &&
		          s.HorizontalFOVDeg > 0.0f;
		return s;
	}

	void Controller::Update(bool runnable, float viewportAspect)
	{
		if (!settings.Enabled || !runnable) {
			// Conditional restore: only when nothing else has taken the value
			// since our last write.
			if (fovState == FovState::Applied || fovState == FovState::ExternallyModified) {
				if (auto playerCamera = RE::PlayerCamera::GetSingleton()) {
					float& worldFOV = playerCamera->GetRuntimeData2().worldFOV;
					if (std::abs(worldFOV - lastAppliedFOV) < kFovEpsilon)
						worldFOV = restoreFOV;
				}
			}
			fovState = settings.Enabled ? FovState::Suspended : FovState::Inactive;
			stateValid = false;
			return;
		}

		const bool resumed = fovState != FovState::Applied && fovState != FovState::ExternallyModified;

		// Click-to-focus: a viewport click moves the Screen Point focus before the
		// state is published, so every adapter sees the new point this frame.
		if (settings.Focus.ClickToFocus && (FocusMode)settings.Focus.Mode == FocusMode::ScreenPoint) {
			float2 clicked;
			if (PollViewportClick(clicked))
				settings.Focus.ScreenPointUV = clicked;
		}

		PhysicalCameraState s = BuildState(viewportAspect);
		if (s.Valid) {
			activeState = s;
			stateValid = true;
			++stateRevision;
		} else if (!stateValid) {
			// Invalid parameters with no valid history: suspend.
			fovState = FovState::Invalid;
			return;
		}

		if (resumed)
			fovWritePending = true;

		ApplyFOV(viewportAspect);
	}

	void Controller::ApplyFOV(float viewportAspect)
	{
		auto playerCamera = RE::PlayerCamera::GetSingleton();
		if (!playerCamera) {
			fovState = FovState::Unavailable;
			fovWritePending = true;
			return;
		}
		float& worldFOV = playerCamera->GetRuntimeData2().worldFOV;

		const float target = std::clamp(activeState.HorizontalFOVDeg, kMinFOVDeg, kMaxFOVDeg);

		// Detect an external FOV writer since our last write.
		if (fovState == FovState::Applied && std::abs(worldFOV - lastAppliedFOV) >= kFovEpsilon)
			fovState = FovState::ExternallyModified;

		// Write only when the desired value (or aspect under Vertical fit)
		// changed, or a write is pending — never per frame.
		const bool targetChanged = std::abs(target - lastAppliedFOV) >= kFovEpsilon;
		const bool aspectChanged = std::abs(viewportAspect - lastAppliedAspect) >= 1e-4f;
		if (!fovWritePending && !targetChanged && !aspectChanged) {
			if (fovState == FovState::ExternallyModified)
				return;  // unchanged target: never fight an external writer
			if (fovState == FovState::Applied)
				return;  // still correct
		}

		// New transaction: the restore baseline is the value being replaced.
		if (fovState != FovState::Applied || std::abs(worldFOV - lastAppliedFOV) >= kFovEpsilon)
			restoreFOV = worldFOV;

		worldFOV = target;
		lastAppliedFOV = target;
		lastAppliedAspect = viewportAspect;
		fovWritePending = false;
		fovState = FovState::Applied;
	}

	/////////////////////////////////////////////////////////////////////////////////
	// Controller: UI
	/////////////////////////////////////////////////////////////////////////////////

	const char* Controller::GetFilmbackPresetName() const
	{
		switch ((FilmbackPreset)settings.Filmback.Preset) {
		case FilmbackPreset::Super35:
			return T("feature.post_processing.cinematic_camera.preset_super_35", "Super 35");
		case FilmbackPreset::APSC:
			return T("feature.post_processing.cinematic_camera.preset_aps_c", "APS-C");
		case FilmbackPreset::Custom:
			return T("feature.post_processing.cinematic_camera.custom", "Custom");
		case FilmbackPreset::FullFrame:
		default:
			return T("feature.post_processing.cinematic_camera.preset_full_frame", "Full Frame");
		}
	}

	const char* Controller::GetFovStateText() const
	{
		switch (fovState) {
		case FovState::Applied:
			return T("feature.post_processing.cinematic_camera.status_applied", "Applied");
		case FovState::ExternallyModified:
			return T("feature.post_processing.cinematic_camera.status_externally_modified", "Externally Modified");
		case FovState::Suspended:
			return T("feature.post_processing.cinematic_camera.status_suspended", "Suspended");
		case FovState::Unavailable:
			return T("feature.post_processing.cinematic_camera.status_unavailable", "Unavailable");
		case FovState::Invalid:
			return T("feature.post_processing.cinematic_camera.status_invalid", "Invalid");
		case FovState::Inactive:
		default:
			return T("feature.post_processing.cinematic_camera.status_inactive", "Inactive");
		}
	}

	void Controller::DrawSettings(PhysicalLens* physicalLens)
	{
		if (!settings.Enabled)
			return;

		auto& fb = settings.Filmback;
		auto& lens = settings.Lens;
		auto& focus = settings.Focus;
		auto& exp = settings.Exposure;

		constexpr auto logSliderFlags = ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic;
		Util::SettingHint(T("feature.post_processing.cinematic_camera.slider_input_hint", "Ctrl+click a slider to enter an exact value."), false);
		ImGui::Spacing();

		if (ImGui::CollapsingHeader(T("feature.post_processing.cinematic_camera.filmback", "Filmback"))) {
			const char* presetNames[] = {
				T("feature.post_processing.cinematic_camera.preset_full_frame", "Full Frame"),
				T("feature.post_processing.cinematic_camera.preset_super_35", "Super 35"),
				T("feature.post_processing.cinematic_camera.preset_aps_c", "APS-C"),
				T("feature.post_processing.cinematic_camera.custom", "Custom"),
			};
			if (ImGui::Combo(T("feature.post_processing.cinematic_camera.preset", "Filmback Preset"), &fb.Preset, presetNames, (int)std::size(presetNames))) {
				ValidateSettings();
			}

			if ((FilmbackPreset)fb.Preset == FilmbackPreset::Custom) {
				ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.sensor_width", "Sensor Width"), &fb.SensorWidthMM, 1.0f, 100.0f, "%.2f mm", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.sensor_height", "Sensor Height"), &fb.SensorHeightMM, 1.0f, 100.0f, "%.2f mm", ImGuiSliderFlags_AlwaysClamp);
			} else {
				ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.sensor_size_readout", "Sensor: %.2f x %.2f mm"), fb.SensorWidthMM, fb.SensorHeightMM);
			}

			const char* gateFitNames[] = {
				T("feature.post_processing.cinematic_camera.gate_fit_horizontal", "Horizontal"),
				T("feature.post_processing.cinematic_camera.gate_fit_vertical", "Vertical"),
			};
			ImGui::Combo(T("feature.post_processing.cinematic_camera.gate_fit", "Gate Fit"), &fb.GateFit, gateFitNames, (int)std::size(gateFitNames));
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.gate_fit_desc",
					"Which sensor dimension maps to the game FOV. Horizontal keeps the horizontal angle of view; Vertical keeps the vertical angle and derives the horizontal FOV from the viewport aspect."));
		}

		ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.lens", "Lens"));
		if (physicalLens && physicalLens->IsActive())
			physicalLens->DrawLensPresetCombo();
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.focal_length", "Focal Length"), &lens.FocalLengthMM, 1.0f, 300.0f, "%.1f mm", logSliderFlags);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focal_length_desc", "Shorter focal lengths give a wider view; longer focal lengths zoom in. Uses a logarithmic scale for finer control at short focal lengths."));
		if (physicalLens && physicalLens->IsActive()) {
			const auto range = PhysicalLens::GetPresetFocalLengthRange(physicalLens->settings.LensPreset);
			if (range.isZoom) {
				if (lens.FocalLengthMM < range.minMM - 1e-3f || lens.FocalLengthMM > range.maxMM + 1e-3f) {
					Util::Text::WrappedWarning(
						T("feature.post_processing.cinematic_camera.focal_length_out_of_zoom_range",
							"Focal length is outside the %.0f-%.0f mm zoom range; Physical Lens uses equivalent scaling."),
						range.minMM, range.maxMM);
				}
			} else {
				constexpr float kPrimeFocalTolerance = 0.2f;
				if (std::abs(lens.FocalLengthMM - range.minMM) > range.minMM * kPrimeFocalTolerance) {
					Util::Text::WrappedWarning(
						T("feature.post_processing.cinematic_camera.focal_length_far_from_prime",
							"Focal length differs significantly from the %.0f mm prime lens; Physical Lens uses equivalent scaling."),
						range.minMM);
				}
			}
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.f_number", "F-Number"), &lens.FNumber, 0.7f, 32.0f, "f/%.2f", logSliderFlags);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.f_number_desc", "Lower f-numbers give a shallower depth of field and let in more light. Auto ISO compensates for aperture changes within its ISO limits."));
		if (ImGui::TreeNode(T("feature.post_processing.cinematic_camera.aperture_shape", "Aperture Shape"))) {
			ImGui::SliderInt(T("feature.post_processing.cinematic_camera.aperture_blades", "Aperture Blades"), &lens.ApertureBladeCount, 4, 10, "%d", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.aperture_rotation", "Aperture Rotation"), &lens.ApertureBladeRotationDeg, 0.0f, 360.0f, "%.1f°", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.aperture_roundness", "Aperture Roundness"), &lens.ApertureRoundness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::TreePop();
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.anamorphic_squeeze", "Anamorphic Squeeze"), &lens.AnamorphicSqueeze, kMinAnamorphicSqueeze, kMaxAnamorphicSqueeze, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.anamorphic_squeeze_desc",
				"Horizontal squeeze of the lens. 1 is a spherical lens; 0.75 matches a 1.33x and 0.5 a 2x anamorphic. "
				"Drives oval bokeh in Depth of Field, the vignette shape, and horizontally stretched lens flare ghosts, halos and bloom."));
		if (lens.AnamorphicSqueeze < 0.999f)
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.anamorphic_readout", "Desqueeze: %.2fx"), 1.0f / std::max(lens.AnamorphicSqueeze, kMinAnamorphicSqueeze));

		if (const auto* state = GetState()) {
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.fov_readout", "FOV: %.2f° H / %.2f° V"),
				state->HorizontalFOVDeg, state->VerticalFOVDeg);
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.entrance_pupil_readout", "Entrance Pupil: %.2f mm"),
				state->EntrancePupilMM);
		}

		ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.focus", "Focus"));
		const char* modeNames[] = {
			T("feature.post_processing.cinematic_camera.focus_manual", "Manual"),
			T("feature.post_processing.cinematic_camera.focus_screen_point", "Screen Point"),
			T("feature.post_processing.cinematic_camera.focus_target", "Target"),
		};
		ImGui::Combo(T("feature.post_processing.cinematic_camera.focus_mode", "Focus Mode"), &focus.Mode, modeNames, (int)std::size(modeNames));

		if ((FocusMode)focus.Mode != FocusMode::ScreenPoint) {
			const char* distanceLabel = (FocusMode)focus.Mode == FocusMode::Target ?
			                                T("feature.post_processing.cinematic_camera.fallback_distance", "Fallback Distance") :
			                                T("feature.post_processing.cinematic_camera.focus_distance", "Focus Distance");
			ImGui::SliderFloat(distanceLabel, &focus.ManualDistanceM, 0.01f, 10000.0f, "%.3f m", logSliderFlags | ImGuiSliderFlags_NoRoundToFormat);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focus_distance_desc", "Logarithmic scale for precise close-range focus while retaining the full distance range. In Target mode, this is used until a target is found; losing the target holds the last focus input."));
		}
		if ((FocusMode)focus.Mode == FocusMode::ScreenPoint) {
			Util::PercentageSlider(T("feature.post_processing.cinematic_camera.focus_point_x", "Horizontal Focus Position"), &focus.ScreenPointUV.x, 0.f, 100.f, "%.1f%%", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focus_point_x_desc", "0% is the left edge; 100% is the right edge."));
			Util::PercentageSlider(T("feature.post_processing.cinematic_camera.focus_point_y", "Vertical Focus Position"), &focus.ScreenPointUV.y, 0.f, 100.f, "%.1f%%", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.focus_point_y_desc", "0% is the top edge; 100% is the bottom edge."));
			ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
			if (Util::Button(T("feature.post_processing.cinematic_camera.center_focus_point", "Center Focus Point")))
				focus.ScreenPointUV = float2(0.5f, 0.5f);
			ImGui::EndDisabled();
			ImGui::Checkbox(T("feature.post_processing.cinematic_camera.click_to_focus", "Click to Focus"), &focus.ClickToFocus);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.click_to_focus_desc", "While this menu is open, left-click anywhere in the scene outside the menu windows to move the focus point there."));
			if (focus.ClickToFocus)
				Util::SettingHint(T("feature.post_processing.cinematic_camera.click_to_focus_hint", "Click the scene outside the menu to focus on that point."), false);
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.transition_speed", "Transition Speed"), &focus.TransitionSpeed, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.transition_speed_desc", "Lower values make focus changes smoother; 1 snaps to the new focus distance immediately. Applies to all focus modes."));

		if ((FocusMode)focus.Mode == FocusMode::Target) {
			Util::SettingHint(T("feature.post_processing.cinematic_camera.target_source_note",
								  "Target priority (highest first): dialogue speaker, True Directional Movement lock, console selection (if enabled in Depth of Field)."),
				false);
		}

		ImGui::SeparatorText(T("feature.post_processing.cinematic_camera.exposure", "Exposure"));
		const char* exposureModes[] = {
			T("feature.post_processing.cinematic_camera.exposure_auto_iso", "Auto ISO"),
			T("feature.post_processing.cinematic_camera.exposure_manual", "Manual"),
		};
		ImGui::Combo(T("feature.post_processing.cinematic_camera.exposure_mode", "Exposure Mode"), &exp.Mode, exposureModes, (int)std::size(exposureModes));
		const bool autoISO = (ExposureMode)exp.Mode == ExposureMode::AutoISO;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(autoISO ?
									   T("feature.post_processing.cinematic_camera.auto_iso_desc", "Aperture and shutter stay fixed. Metering adjusts ISO within the selected limits; exposure compensation shifts the metering target. At the limits, the image may remain too dark or too bright.") :
									   T("feature.post_processing.cinematic_camera.manual_exposure_desc", "Aperture, shutter and ISO determine exposure. Scene brightness does not change it automatically; exposure compensation is only used in Auto ISO mode."));
		if (autoISO) {
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.iso_min", "Minimum ISO"), &exp.MinISO, 25.0f, exp.MaxISO, "%.0f", logSliderFlags);
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.iso_max", "Maximum ISO"), &exp.MaxISO, exp.MinISO, 12800.0f, "%.0f", logSliderFlags);
		} else {
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.iso", "ISO"), &exp.ISO, 25.0f, 12800.0f, "%.0f", logSliderFlags);
		}
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.frame_rate", "Frame Rate"), &exp.FrameRate, 1.0f, 240.0f, "%.2f fps", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.frame_rate_desc", "Virtual camera frame rate used with the shutter angle to calculate exposure time. Does not change or limit the game's frame rate."));
		ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.shutter_angle", "Shutter Angle"), &exp.ShutterAngleDeg, 1.0f, 360.0f, "%.0f°", ImGuiSliderFlags_AlwaysClamp);
		if (autoISO)
			ImGui::SliderFloat(T("feature.post_processing.cinematic_camera.exposure_compensation", "Exposure Compensation"), &exp.ExposureCompensationEV, -5.0f, 5.0f, "%+.2f EV", ImGuiSliderFlags_AlwaysClamp);

		if (const auto* state = GetState()) {
			ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.shutter_readout", "Shutter: 1/%.2f s"), 1.0f / std::max(state->ShutterTimeS, 1e-6f));
		}
		Util::SettingHint(T("feature.post_processing.cinematic_camera.exposure_note",
							  "Exposure processing is active while Cinematic Camera is active. Metering area and adaptation speed are configured in Histogram Auto Exposure. Motion Blur follows the shutter angle."),
			false);

		// FOV ownership status.
		ImGui::Spacing();
		ImGui::TextDisabled(T("feature.post_processing.cinematic_camera.fov_status", "Camera FOV: %s"), GetFovStateText());
		if (fovState == FovState::ExternallyModified) {
			Util::SettingHint(T("feature.post_processing.cinematic_camera.fov_external_note",
								  "Another mod changed the FOV after the last write. Cinematic Camera keeps the external value; changing focal length or filmback starts a new write."),
				false);
		}
	}
}
