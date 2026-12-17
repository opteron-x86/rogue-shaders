#include "WeatherContext.h"

#include "CSEditor/SceneManager/SceneSettingsInternal.h"
#include "CSEditor/SceneManager/WeatherTransition.h"
#include "Features/PhysicalSky.h"
#include "Features/SkySync.h"
#include "Features/WetnessEffects.h"
#include "Globals.h"
#include "State.h"
#include "Utils/Climate.h"
#include "Utils/Game.h"
#include "Utils/NativeDaylight.h"

#include <atomic>
#include <numbers>
#include <utility>

namespace WeatherContext
{
	namespace
	{
		History history;
		Snapshot snapshot;
		State published;
		Native::Tint publishedSunTransmittance = published.sunTransmittance;
		std::optional<Native::Tint> liveSunTransmittance;
		Sun sun;
		Optics optics;
		Daylight daylight;
		Native::Conditions conditions;
		std::atomic_bool invalidateDaylight = false;
		std::optional<std::uint32_t> snapshotFrame, sunFrame, opticsFrame, lightningFrame;
		bool lightning = false;

		void ConsumeInvalidation()
		{
			if (invalidateDaylight.exchange(false, std::memory_order_acq_rel)) {
				conditions = {};
				Reset();
			}
		}

		float Unit(float value)
		{
			return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f;
		}

		float LinearStep(float from, float to, float x)
		{
			if (to <= from)
				return x >= to ? 1.f : 0.f;
			return Unit((x - from) / (to - from));
		}

		void ObserveDaylight(const Snapshot& scene, const RE::Sky& sky)
		{
			const auto* calendar = Util::Climate::GetCalendar();
			const float now = calendar ? calendar->GetHoursPassed() : std::numeric_limits<float>::quiet_NaN();
			const bool outside = scene.fullSky && !scene.interior && !scene.interiorCell && scene.weather.currentWeatherId;
			if (outside) {
				Native::SolarHours climate;
				if (sky.currentClimate) {
					const auto h = Util::Climate::GetDayHours(*sky.currentClimate);
					climate = { h.nightEnd, h.dayStart, h.dayEnd, h.nightStart };
				}
				conditions.Observe({ scene.weather, scene.currentFlags, scene.previousFlags, globals::features::physicalSky.GetZenithTransmittance() }, climate, now);
			}
			daylight = conditions.Evaluate(scene.hour, now, outside, [](Id id) -> std::optional<Native::Tint> {
				if (const auto* manager = SceneSettingsManager::GetSingleton())
					return manager->GetWindowTransmission(id);
				return std::nullopt;
			});
		}
	}

	void ClearDaylight()
	{
		// Game notifications can arrive off the render thread. Discard the copy on next observation.
		invalidateDaylight.store(true, std::memory_order_release);
	}

	const Daylight& GetDaylight()
	{
		Get();
		return daylight;
	}

	void PublishState(State state)
	{
		Get();
		state.Sanitize();
		publishedSunTransmittance = state.sunTransmittance;
		published = std::move(state);
	}

	const State& GetState()
	{
		const float altitude = Get().altitude;
		published.altitudeMeters = std::isfinite(altitude) ? Util::Units::GameUnitsToMeters(altitude) : 0.f;
		published.hasPhysicalTransmittance = liveSunTransmittance.has_value();
		published.sunTransmittance = liveSunTransmittance.value_or(publishedSunTransmittance);
		return published;
	}

	void Reset()
	{
		WeatherTransition::Reset();
		history = {};
		published = {};
		publishedSunTransmittance = published.sunTransmittance;
		liveSunTransmittance.reset();
		snapshotFrame.reset();
		sunFrame.reset();
		opticsFrame.reset();
		lightningFrame.reset();
	}

	const Snapshot& Get()
	{
		const auto frame = globals::state->frameCount;
		ConsumeInvalidation();
		if (snapshotFrame == frame)
			return snapshot;
		daylight = {};
		const bool interior = Util::IsInterior();
		if (snapshotFrame && snapshot.interior != interior)
			history = {};
		snapshotFrame = frame;
		snapshot = {};
		if (!globals::state->isMapMenuOpen)
			liveSunTransmittance.reset();
		snapshot.hour = Util::Climate::GetCurrentGameHour();
		snapshot.interior = interior;
		const auto& physicalSky = globals::features::physicalSky;
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			snapshot.worldZ = player->GetPositionZ();
			if (auto* cell = player->GetParentCell()) {
				snapshot.cell = cell->GetFormID();
				snapshot.region = SceneSettingsInternal::GetActiveRegionId(cell);
				snapshot.interiorCell = cell->IsInteriorCell();
				snapshot.skyLitCell = cell->cellFlags.all(RE::TESObjectCELL::Flag::kIsInteriorCell,
					RE::TESObjectCELL::Flag::kShowSky, RE::TESObjectCELL::Flag::kUseSkyLighting);
				if (auto* location = cell->GetLocation())
					snapshot.cellLocation = location->GetFormID();
				if (auto* world = cell->GetRuntimeData().worldSpace)
					snapshot.cellWorldspace = world->GetFormID();
				auto* location = player->GetCurrentLocation();
				snapshot.location = location ? location->GetFormID() : snapshot.cellLocation;
				if (auto* world = player->GetWorldspace())
					snapshot.worldspace = world->GetFormID();
			}
			if (!snapshot.interior && !snapshot.interiorCell)
				snapshot.altitude = snapshot.worldZ - (physicalSky.loaded ? physicalSky.GetActiveWorldspaceZBottom() : 0.f);
		}

		auto* sky = globals::game::sky;
		if (!sky || !snapshot.cell || globals::state->IsMainOrLoadingMenuOpen()) {
			history = {};
			return snapshot;
		}
		snapshot.skyMode = sky->mode.underlying();
		snapshot.fullSky = sky->mode.get() == RE::Sky::Mode::kFull;
		// The map can temporarily replace the player's weather. Never retain it as an outgoing scene.
		auto observed = history;
		snapshot.weather = observed.Observe(sky->currentWeather ? sky->currentWeather->GetFormID() : 0,
			sky->lastWeather ? sky->lastWeather->GetFormID() : 0, sky->currentWeatherPct, WeatherTransition::GetRawBlend());
		if (!globals::state->isMapMenuOpen)
			history = observed;
		if (const auto* current = sky->currentWeather) {
			snapshot.currentFlags = current->data.flags.underlying();
			snapshot.sunGlare = current->data.sunGlare / 255.f;
			if (const auto id = snapshot.weather.previousWeatherId) {
				const auto* previous = sky->lastWeather ? sky->lastWeather : RE::TESForm::LookupByID<RE::TESWeather>(id);
				if (previous) {
					snapshot.previousFlags = previous->data.flags.underlying();
					snapshot.sunGlare = std::lerp(previous->data.sunGlare / 255.f, snapshot.sunGlare, snapshot.weather.lerp);
				}
			}
		}
		if (!globals::state->isMapMenuOpen) {
			if (!snapshot.interior && !snapshot.interiorCell)
				liveSunTransmittance = physicalSky.GetSunTransmittance();
			ObserveDaylight(snapshot, *sky);
		}
		return snapshot;
	}

	const Sun& GetSun()
	{
		const auto frame = globals::state->frameCount;
		if (sunFrame == frame)
			return sun;
		sunFrame = frame;
		sun = {};
		const auto* sky = globals::game::sky;
		if (sky && sky->sun && sky->sun->root && sky->root) {
			const auto dir = globals::features::skySync.GetCelestialDirection(sky, SkySync::Caster::Sun);
			if (std::isfinite(dir.x) && std::isfinite(dir.y) && std::isfinite(dir.z))
				sun = { dir.x, dir.y, dir.z, Unit(Util::GetSunVisibility(sky->sun)), true };
		}
		return sun;
	}

	bool LightningActive()
	{
		const auto frame = globals::state->frameCount;
		if (lightningFrame != frame) {
			lightningFrame = frame;
			const auto& scene = Get();
			lightning = scene.fullSky && !scene.interior && !globals::state->isMapMenuOpen &&
			            globals::features::skySync.HasLightningFlash(globals::game::sky);
		}
		return lightning;
	}

	const Optics& GetOptics()
	{
		const auto frame = globals::state->frameCount;
		if (opticsFrame == frame)
			return optics;
		opticsFrame = frame;
		optics = {};
		const auto& scene = Get();
		auto* sky = globals::game::sky;
		if (!sky || !scene.fullSky || scene.interior || globals::state->isMapMenuOpen)
			return optics;

		optics.lightning = LightningActive();
		if (const auto& direction = GetSun(); direction.valid)
			optics.sunAltitudeDegrees = std::asin(std::clamp(direction.z, -1.f, 1.f)) * 180.f / std::numbers::pi_v<float>;

		const auto& wetness = globals::features::wetnessEffects;
		if (wetness.loaded && wetness.settings.EnableWetnessEffects) {
			const auto data = wetness.GetCommonBufferData();
			optics.rain = Unit(data.Raining);
			optics.wetness = Unit(data.Wetness);
		} else if (auto* precip = sky->precip) {
			const float pct = scene.weather.lerp;
			// Match the engine's precipitation timing even when Wetness Effects is disabled.
			const auto intensity = [&](const auto& geometry, RE::TESWeather* weather, bool incoming) {
				if (!geometry || !weather || !weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
					return 0.f;
				const float weight = incoming ? LinearStep(weather->data.precipitationBeginFadeIn / 255.f, 1.f, pct) :
				                                1.f - LinearStep(0.f, weather->data.precipitationEndFadeOut / 255.f, pct);
				return WetnessEffects::GetRainIntensity(geometry, weather) * weight;
			};
			optics.rain = Unit(intensity(precip->currentPrecip, sky->currentWeather, true) +
							   intensity(precip->lastPrecip, sky->lastWeather, false));
			optics.wetness = optics.rain;
		}
		return optics;
	}
}
