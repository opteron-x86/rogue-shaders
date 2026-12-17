#include "SceneSettingsManager.h"

#include "Feature.h"
#include "Features/CloudShadows.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/PhysicalSky.h"
#include "Features/TreeWind.h"
#include "Globals.h"
#include "SceneSettingsInternal.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>

using namespace SceneSettingsInternal;

template <class Resolve>
static json BlendScenePeriods(const json& baseline,
	const std::array<float, SceneSettingsManager::kPeriodCount>& factors, Resolve&& resolve)
{
	std::array<json, SceneSettingsManager::kPeriodCount> values;
	const json* constant = nullptr;
	bool uniform = true;
	for (int index = 0; index < SceneSettingsManager::kPeriodCount; ++index) {
		if (factors[index] <= 0.f)
			continue;
		values[index] = resolve(index);
		if (constant)
			uniform &= values[index] == *constant;
		else
			constant = &values[index];
	}
	// Constant settings must stay bit-exact to avoid invalidating render histories and generated maps.
	if (constant && uniform)
		return *constant;
	json result = SceneBlend::EmptyLike(baseline);
	for (int index = 0; index < SceneSettingsManager::kPeriodCount; ++index)
		if (factors[index] > 0.f)
			SceneBlend::Accumulate(result, values[index], factors[index]);
	return result;
}

/** @brief The entry's value clamped to its control's range, so blends run on the value that is applied. */
static json ClampToControlRange(const SceneSettingsManager::SettingEntry& entry)
{
	json value = entry.value;
	if (!value.is_number())
		return value;
	if (const auto* setting = FindAllowedCatalogSetting(entry.featureShortName, entry.settingPath, entry.settingKey);
		setting && ClampCatalogNumericValue(*setting, value))
		WarnOnceAboutClampedSceneSetting(entry.featureShortName, *setting, entry.value, value);
	return value;
}

// After apply, the feature members hold the resolved values or their restored baselines.
// Reading them directly avoids serializing four features just to sample a handful of floats.
void SceneSettingsManager::PublishWeatherState(const WeatherLayers& layers) const
{
	using namespace globals::features;
	// GetState overlays live sun transmission. Never use it as the next publication's fallback.
	WeatherContext::State state{};
	state.valid = true;
	if (layers.current.family)
		state.currentFamily = layers.current.family->name;
	if (layers.previous.family)
		state.previousFamily = layers.previous.family->name;
	state.usedFallback = layers.current.fallback;
	if (activeWeatherPlan && activeWeatherPlan->biome)
		state.activeBiome = activeWeatherPlan->plan.biomes[*activeWeatherPlan->biome].name;
	state.channelWeights = lastChannelWeights;
	if (exponentialHeightFog.loaded)
		state.fogDensity = exponentialHeightFog.settings.fogDensity;
	if (treeWind.loaded)
		state.windSpeed = treeWind.settings.WindSpeedGain;
	if (cloudShadows.loaded)
		state.cloudCover = std::clamp(cloudShadows.settings.Opacity, 0.f, 1.f);
	if (physicalSky.loaded) {
		const auto& scatter = physicalSky.settings.aerosolScatter;
		// Relative to Physical Sky's neutral RGB scatter. Mixture and humidity also affect this proxy.
		state.aerosolLoading = std::max(0.f, (scatter.x + scatter.y + scatter.z) / (3.f * 39.96f));
		state.stormIntensity = std::clamp(physicalSky.settings.lightningIntensity / 4.f, 0.f, 1.f);
	}
	const auto& optics = WeatherContext::GetOptics();
	state.precipitation = optics.rain;
	state.humidity = optics.wetness;
	WeatherContext::PublishState(std::move(state));
}

void SceneSettingsManager::ResolveAndApply(bool force, bool allowLocationTransitions)
{
	if (resolverSuspended || sceneLayerSuspendDepth > 0)
		return;
	if (baselineSnapshotDeferred && !Util::AreSettingsShowingDefaults()) {
		baselineSnapshotDeferred = false;
		resolverDirty = true;
		// The cached overrides were built without the skipped baselines.
		cachedLocationOverridesValid = false;
		locationOverridesDirty = true;
	}
	if (!locationDataLoaded)
		TryEnsureLocationDataLoaded();
	if (!weatherDataLoaded)
		TryEnsureWeatherDataLoaded();
	// The map can temporarily replace both weather endpoints. Keep the last applied scene and state.
	if (globals::state && globals::state->isMapMenuOpen) {
		mapWasOpen = true;
		return;
	}

	auto* player = RE::PlayerCharacter::GetSingleton();
	if ((globals::state && globals::state->IsMainOrLoadingMenuOpen()) || !player || !player->GetParentCell()) {
		RestoreAppliedSettings();
		WeatherContext::Reset();
		suppressLocationTransitionUntilContextResolved = true;
		resolverDirty = true;
		return;
	}

	const bool hasEntries = HasActiveSceneEntriesCached();
	if (!hasEntries && (!appliedSettings.empty() || resolverDirty)) {
		applyFailures.clear();
		RestoreAppliedSettings();
	}

	const auto& scene = WeatherContext::Get();
	const bool interior = scene.interior;
	const auto hour = scene.hour;
	const auto locationId = scene.location;
	const auto cellId = scene.cell;
	const auto worldspaceId = scene.worldspace;
	const auto regionId = scene.region;
	const bool cellChanged = cellId != lastResolvedCellId;
	// Console teleports can cross several exterior cells without opening a loading screen.
	std::optional<std::array<float, 2>> exteriorXY;
	bool teleported = false;
	if (!interior && !scene.interiorCell) {
		const auto position = player->GetPosition();
		exteriorXY = { position.x, position.y };
		if (lastResolvedExteriorXY) {
			constexpr float twoCells = 8192.f;
			const float dx = position.x - (*lastResolvedExteriorXY)[0];
			const float dy = position.y - (*lastResolvedExteriorXY)[1];
			teleported = dx * dx + dy * dy > twoCells * twoCells;
		}
	}
	const bool snap = teleported || !allowLocationTransitions || suppressLocationTransitionUntilContextResolved ||
	                  interior != lastResolvedInterior || worldspaceId != lastResolvedWorldspaceId ||
	                  (mapWasOpen && (cellChanged || regionId != lastResolvedRegionId));
	mapWasOpen = false;
	// Regions overlap within a cell, so region-scoped settings can go stale without the cell changing.
	const bool locationContextChanged = teleported || locationId != lastResolvedLocationId || cellChanged ||
	                                    regionId != lastResolvedRegionId || worldspaceId != lastResolvedWorldspaceId;
	// Only walking into another exterior cell or region of one worldspace eases; anything behind a
	// loading screen has to be in place by the time the player sees it.
	const bool walkedBetweenWorldspaceCells = !snap &&
	                                          (cellChanged || regionId != lastResolvedRegionId) &&
	                                          !interior && lastResolvedCellId != 0 && worldspaceId != 0;

	if (hasEntries)
		RefreshBlendSnapshot();
	else
		blendSnapshot.weather = GetSceneWeather();
	const auto& weather = blendSnapshot.weather;

	const auto transitionTime = GetPauseAwareTime();
	std::optional<float> altitude;
	bool altitudeChanged = false;
	bool biomeAdvancing = false;
	if (activeWeatherPlan && !interior) {
		const auto& live = *activeWeatherPlan;
		if (live.plan.altitude.enabled && !scene.interiorCell) {
			altitude = WeatherFamilies::QuantizeAltitude(scene.altitude, live.lastResolvedAltitude.value_or(0.f),
				live.plan.altitude.deadband, !snap && live.lastResolvedAltitude.has_value());
			altitudeChanged = altitude != live.lastResolvedAltitude;
		}
		biomeAdvancing = live.biomeDuration > 0.f && transitionTime != live.lastBiomeTick;
	}
	const bool usesGameHour = hasEntries && (!interior || weather.currentWeatherId || weather.previousWeatherId || !cachedLocationPeriodValues.empty());
	const bool blendAdvanced = std::abs(weather.lerp - lastResolvedWeatherLerp) >= kBlendEpsilon ||
	                           std::abs(weather.rawLerp - lastResolvedWeatherRawLerp) >= kBlendEpsilon ||
	                           altitudeChanged || biomeAdvancing ||
	                           (usesGameHour && (lastResolvedHour < 0.0f || std::abs(hour - lastResolvedHour) >= kHourUpdateThreshold));
	// Continuous blends reload every blended feature per resolve, so they share the transition tick rate.
	// The wall clock paces it: the editor moves the hour while the game, and the game timer, is paused.
	const auto now = std::chrono::steady_clock::now();
	const bool blendResolveDue = blendAdvanced &&
	                             now - lastBlendResolveTime >= std::chrono::duration<float>(kLocationTransitionTickInterval);
	const bool flagsChanged = activeWeatherPlan && !activeWeatherPlan->fallbacks.empty() &&
	                          (scene.currentFlags != lastCurrentFlags || scene.previousFlags != lastPreviousFlags);
	const bool contextChanged = interior != lastResolvedInterior || flagsChanged ||
	                            locationContextChanged ||
	                            weather.currentWeatherId != lastResolvedCurrentWeatherId ||
	                            weather.previousWeatherId != lastResolvedPreviousWeatherId ||
	                            blendResolveDue;
	const bool applyRetryDue = std::any_of(applyFailures.begin(), applyFailures.end(),
		[&](const auto& item) { return now >= item.second.retryAfter; });
	if (!force && !resolverDirty && !contextChanged && !applyRetryDue) {
		if (AdvanceLocationTransitions(transitionTime))
			PublishWeatherState(GetWeatherLayers(weather));
		return;
	}

	resolverDirty = false;
	const auto layers = GetWeatherLayers(weather);
	lastChannelWeights.fill(layers.transitioning ? weather.lerp : 1.f);
	if (hasEntries) {
		if (activeWeatherPlan)
			UpdateWeatherModifiers(scene, transitionTime, walkedBetweenWorldspaceCells, snap, altitude);
		const bool reconcileLocationTransitions = locationContextChanged || locationOverridesDirty;
		auto& resolved = BuildResolvedSettings(reconcileLocationTransitions, interior, layers);
		RefreshLocationTransitionEndpoints(resolved);
		if (reconcileLocationTransitions) {
			// Editing a value in place snaps to it, as does arriving from a loading screen.
			StartLocationTransitions(resolved, transitionTime, walkedBetweenWorldspaceCells);
			locationOverridesDirty = false;
		}
		if (!activeLocationTransitions.empty())
			lastLocationTransitionTick = transitionTime;
		for (const auto& [address, transition] : activeLocationTransitions)
			resolved[address] = EaseLocationTransition(transition, transitionTime);
		HoldSketchedValues(resolved);
		ApplyResolvedSettings(resolved, force);
		RetireFinishedLocationTransitions(transitionTime);
	} else {
		resolverDirty = !appliedSettings.empty();
	}
	PublishWeatherState(layers);

	// After a period with no active entries, the first resolve must snap to the new scene.
	suppressLocationTransitionUntilContextResolved = !hasEntries;
	lastResolvedInterior = interior;
	lastResolvedLocationId = locationId;
	lastResolvedCellId = cellId;
	lastResolvedWorldspaceId = worldspaceId;
	lastResolvedRegionId = regionId;
	lastResolvedExteriorXY = exteriorXY;
	lastResolvedHour = hour;
	lastResolvedCurrentWeatherId = weather.currentWeatherId;
	lastResolvedPreviousWeatherId = weather.previousWeatherId;
	lastResolvedWeatherLerp = weather.lerp;
	lastResolvedWeatherRawLerp = weather.rawLerp;
	lastCurrentFlags = scene.currentFlags;
	lastPreviousFlags = scene.previousFlags;
	lastBlendResolveTime = now;
}

void SceneSettingsManager::UpdateWeatherModifiers(const WeatherContext::Snapshot& scene, float now, bool walked,
	bool snap, std::optional<float> altitude)
{
	auto& live = *activeWeatherPlan;
	const auto& plan = live.plan;
	std::optional<std::size_t> biome;
	if (!scene.interior)
		if (auto it = live.regionToBiomeIndex.find(scene.region); it != live.regionToBiomeIndex.end())
			biome = it->second;

	// Sample the old curve before retargeting. Crossing another border mid-fade starts
	// from the current modifier, even if the new region has no authored biome.
	if (live.biomeDuration > 0.f) {
		const float elapsed = now - live.biomeStartTime;
		const bool done = snap || elapsed < 0.f || elapsed >= live.biomeDuration;
		const float weight = done ? 1.f : EaseTransition(elapsed / live.biomeDuration);
		for (auto& [_, mod] : live.modifiers)
			mod.biome = done ? mod.target : WeatherFamilies::BlendModifier(mod.start, mod.target, weight);
		if (done)
			live.biomeDuration = 0.f;
	}
	if (biome != live.biome) {
		live.biome = biome;
		live.biomeStartTime = now;
		live.biomeDuration = walked ? GetTransitionControl(TransitionControl::LocationSeconds) : 0.f;
		for (auto& [_, mod] : live.modifiers) {
			mod.start = mod.biome;
			mod.target = {};
		}
		if (biome)
			for (const auto& [parts, target] : plan.biomes[*biome].addressMods)
				live.modifiers.at({ parts.front(), { parts.begin() + 1, parts.end() - 1 }, parts.back() }).target = target;
		if (live.biomeDuration <= 0.f || std::ranges::all_of(live.modifiers, [](const auto& item) {
				const auto& mod = item.second;
				return mod.start.mul == mod.target.mul && mod.start.add == mod.target.add;
			})) {
			live.biomeDuration = 0.f;
			for (auto& [_, mod] : live.modifiers)
				mod.biome = mod.target;
		}
	}
	live.lastBiomeTick = now;

	if (altitude != live.lastResolvedAltitude) {
		live.lastResolvedAltitude = altitude;
		// WeatherContext already subtracts the active world's zBottom when Physical Sky is
		// loaded. Otherwise altitude is raw world Z and the pack supplies the reference.
		const float base = globals::features::physicalSky.loaded ? 0.f : plan.altitude.seaLevel;
		const float factor = altitude ? WeatherFamilies::ComputeAltitudeFactor(*altitude, base, plan.altitude.range) : 0.f;
		for (auto& [_, mod] : live.modifiers)
			mod.altitude = WeatherFamilies::BlendModifier({}, { mod.top.mulAtTop, mod.top.addAtTop }, factor);
	}
}

float SceneSettingsManager::GetPauseAwareTime() const
{
	return globals::state ? globals::state->timer : 0.0f;
}

json SceneSettingsManager::EaseLocationTransition(const LocationTransition& transition, float now) const
{
	const auto linear = transition.duration > 0.0f ?
	                        std::clamp((now - transition.startTime) / transition.duration, 0.0f, 1.0f) :
	                        1.0f;
	// start + (target - start) can miss target by an ulp, which would leave the setting reading as edited.
	if (linear >= 1.0f)
		return transition.targetValue;
	const auto weight = EaseTransition(linear);
	if (transition.startValue.is_number() && transition.targetValue.is_number())
		return transition.startValue.get<float>() +
		       (transition.targetValue.get<float>() - transition.startValue.get<float>()) * weight;
	return SceneBlend::Interpolate(transition.startValue, transition.targetValue, weight);
}

bool SceneSettingsManager::IsLocationTransitionFinished(const LocationTransition& transition, float now)
{
	return transition.duration <= 0.0f || now - transition.startTime >= transition.duration;
}

bool SceneSettingsManager::IsWithinTransitionTolerance(const json& lhs, const json& rhs)
{
	if (lhs == rhs)
		return true;
	if (lhs.is_number() && rhs.is_number()) {
		const auto a = lhs.get<float>();
		const auto b = rhs.get<float>();
		return std::abs(a - b) <= kBlendEpsilon * std::max(std::abs(a), std::abs(b));
	}
	return false;
}

void SceneSettingsManager::StartLocationTransitions(
	const ResolvedSettingMap& resolved, float now, bool animateChanges)
{
	ResolvedSettingMap nextOverrideValues;
	for (const auto& [address, _] : pendingLocationTransitionDurations) {
		if (auto resolvedIt = resolved.find(address);
			resolvedIt != resolved.end() && SceneBlend::IsBlendable(resolvedIt->second))
			nextOverrideValues.emplace(address, resolvedIt->second);
	}

	std::set<SettingAddress> candidateAddresses;
	for (const auto* values : { &lastLocationOverrideValues, &nextOverrideValues })
		for (const auto& [address, _] : *values)
			candidateAddresses.insert(address);
	for (const auto& [address, _] : activeLocationTransitions)
		candidateAddresses.insert(address);

	for (const auto& address : candidateAddresses) {
		auto previousIt = lastLocationOverrideValues.find(address);
		auto nextIt = nextOverrideValues.find(address);
		const bool membershipChanged = (previousIt == lastLocationOverrideValues.end()) !=
		                               (nextIt == nextOverrideValues.end());
		const bool valueChanged = previousIt != lastLocationOverrideValues.end() &&
		                          nextIt != nextOverrideValues.end() &&
		                          !ResolvedValuesEqual(previousIt->second, nextIt->second);
		auto previousDurationIt = lastLocationTransitionDurations.find(address);
		auto nextDurationIt = pendingLocationTransitionDurations.find(address);
		const float duration = nextDurationIt != pendingLocationTransitionDurations.end() ?
		                           nextDurationIt->second :
		                           GetTransitionControl(TransitionControl::LocationSeconds);
		const bool durationChanged = previousDurationIt != lastLocationTransitionDurations.end() &&
		                             nextDurationIt != pendingLocationTransitionDurations.end() &&
		                             std::abs(previousDurationIt->second - nextDurationIt->second) >= kBlendEpsilon;
		if (!membershipChanged && !valueChanged &&
			!(durationChanged && activeLocationTransitions.contains(address)))
			continue;
		if (!animateChanges) {
			if (activeLocationTransitions.erase(address) != 0)
				locationTransitionBatchesDirty = true;
			continue;
		}

		auto baselineIt = baselineSettings.find(address);
		if (baselineIt == baselineSettings.end() || !SceneBlend::IsBlendable(baselineIt->second))
			continue;

		// Retarget from wherever the value currently sits so a reversal never snaps.
		json startValue = baselineIt->second;
		if (auto activeIt = activeLocationTransitions.find(address); activeIt != activeLocationTransitions.end())
			startValue = EaseLocationTransition(activeIt->second, now);
		else if (auto appliedIt = appliedSettings.find(address);
			appliedIt != appliedSettings.end() && SceneBlend::IsBlendable(appliedIt->second))
			startValue = appliedIt->second;

		const auto resolvedIt = resolved.find(address);
		const bool restoreAtEnd = nextIt == nextOverrideValues.end() && resolvedIt == resolved.end();
		const auto& targetJson = nextIt != nextOverrideValues.end() ? nextIt->second :
		                         resolvedIt != resolved.end()       ? resolvedIt->second :
		                                                              baselineIt->second;
		if (!SceneBlend::IsBlendable(startValue) || !SceneBlend::IsBlendable(targetJson) ||
			startValue.is_number() != targetJson.is_number())
			continue;
		if (duration <= 0.0f || IsWithinTransitionTolerance(targetJson, startValue)) {
			if (activeLocationTransitions.erase(address) != 0)
				locationTransitionBatchesDirty = true;
			continue;
		}
		activeLocationTransitions.insert_or_assign(address, LocationTransition{
																.startValue = std::move(startValue),
																.targetValue = targetJson,
																.startTime = now,
																.duration = duration,
																.restoreAtEnd = restoreAtEnd,
															});
		locationTransitionBatchesDirty = true;
	}
	lastLocationOverrideValues = std::move(nextOverrideValues);
	lastLocationTransitionDurations = pendingLocationTransitionDurations;
}

void SceneSettingsManager::RefreshLocationTransitionEndpoints(const ResolvedSettingMap& resolved)
{
	for (auto& [address, transition] : activeLocationTransitions) {
		const auto resolvedIt = resolved.find(address);
		// A location can fade out just as a baseline-only biome or altitude modifier
		// appears or reaches identity. Follow that lower layer for the entire fade.
		if (activeWeatherPlan && activeWeatherPlan->modifiers.contains(address)) {
			const bool restore = resolvedIt == resolved.end();
			const auto baseline = baselineSettings.find(address);
			if (restore != transition.restoreAtEnd && baseline != baselineSettings.end()) {
				transition.restoreAtEnd = restore;
				locationTransitionBatchesDirty = true;
				if (restore)
					transition.targetValue = baseline->second;
			}
		}
		if (transition.restoreAtEnd)
			continue;
		if (resolvedIt == resolved.end() || !SceneBlend::IsBlendable(resolvedIt->second) ||
			resolvedIt->second.is_number() != transition.targetValue.is_number())
			continue;
		// Only the endpoint moves: the eased output stays a continuous function of it, so retargeting
		// mid-flight cannot snap, and the transition still lands exactly on the live value.
		transition.targetValue = resolvedIt->second;
	}
}

bool SceneSettingsManager::AdvanceLocationTransitions(float now)
{
	if (activeLocationTransitions.empty())
		return false;
	// A negative delta means the timer restarted, so it must not latch the tick off forever.
	const auto sinceLastTick = now - lastLocationTransitionTick;
	if (sinceLastTick >= 0.0f && sinceLastTick < kLocationTransitionTickInterval)
		return false;
	lastLocationTransitionTick = now;
	if (locationTransitionBatchesDirty)
		RebuildLocationTransitionBatches();

	bool appliedAny = false;
	const auto retryNow = std::chrono::steady_clock::now();
	for (auto& [featureShortName, batch] : locationTransitionBatches) {
		// Compare against the applied value, not the previous tick's candidate. A fixed
		// absolute epsilon can suppress an entire cloud-density fade (e.g. 0.02 -> 0).
		bool valuesMoved = false;
		for (size_t index = 0; index < batch.transitions.size(); ++index) {
			const auto& transition = *batch.transitions[index];
			const auto eased = EaseLocationTransition(transition, now);
			const bool finished = IsLocationTransitionFinished(transition, now);
			const auto appliedIt = appliedSettings.find(batch.addresses[index]);
			valuesMoved = valuesMoved || finished || appliedIt == appliedSettings.end() ||
			              !AppliedValuesEqual(appliedIt->second, eased);
			// A restore lands on the baseline itself, which a float round trip of it need not equal.
			const auto baselineIt = finished && transition.restoreAtEnd ? baselineSettings.find(batch.addresses[index]) :
			                                                              baselineSettings.end();
			batch.updates[index].value = baselineIt != baselineSettings.end() ? baselineIt->second : eased;
		}
		if (!valuesMoved)
			continue;

		auto failureIt = transitionApplyFailures.find(featureShortName);
		if (failureIt != transitionApplyFailures.end() && failureIt->second.signature != batch.signature) {
			transitionApplyFailures.erase(failureIt);
			failureIt = transitionApplyFailures.end();
		}
		if (failureIt != transitionApplyFailures.end() && retryNow < failureIt->second.retryAfter)
			continue;

		// Warn once per distinct batch, then back off, so a stuck feature cannot spam the log.
		const auto recordFailure = [&](std::string_view message) {
			if (transitionApplyFailures[featureShortName].Record(batch.signature, retryNow))
				logger::warn("[SceneSettings] {}", message);
		};

		auto* feature = Feature::FindFeatureByShortName(featureShortName);
		if (!feature) {
			recordFailure(std::format(
				"Cannot apply location transition, feature {} is not loaded", featureShortName));
			continue;
		}
		if (!ApplyCatalogSceneSettings(*feature, batch.updates)) {
			recordFailure(std::format("Failed to apply location transition for {}", featureShortName));
			continue;
		}
		ScheduleApplyVerification(featureShortName, batch.updates, batch.signature, true);
		appliedAny = true;

		bool restoredSetting = false;
		bool retainedSetting = false;
		for (size_t index = 0; index < batch.transitions.size(); ++index) {
			const auto& address = batch.addresses[index];
			const auto& transition = *batch.transitions[index];
			const bool finished = IsLocationTransitionFinished(transition, now);
			if (finished && transition.restoreAtEnd) {
				// As in ApplyResolvedSettings, a queued verification keeps the baseline until it confirms the restore.
				if (!pendingApplyVerifications.contains(featureShortName))
					baselineSettings.erase(address);
				appliedSettings.erase(address);
				restoredSetting = true;
			} else {
				appliedSettings[address] = batch.updates[index].value;
				retainedSetting = true;
			}
			if (finished) {
				activeLocationTransitions.erase(address);
				locationTransitionBatchesDirty = true;
			}
		}
		if (retainedSetting)
			appliedFeatureNames.insert(featureShortName);
		else if (restoredSetting)
			PruneAppliedFeatureName(featureShortName);
	}
	if (activeLocationTransitions.empty()) {
		locationTransitionBatches.clear();
		transitionApplyFailures.clear();
		locationTransitionBatchesDirty = false;
	}
	return appliedAny;
}

void SceneSettingsManager::RetireFinishedLocationTransitions(float now)
{
	std::set<std::string> restoredFeatures;
	for (auto transitionIt = activeLocationTransitions.begin(); transitionIt != activeLocationTransitions.end();) {
		const auto& [address, transition] = *transitionIt;
		auto appliedIt = appliedSettings.find(address);
		if (!IsLocationTransitionFinished(transition, now) || appliedIt == appliedSettings.end() ||
			!SceneBlend::IsBlendable(appliedIt->second) ||
			!IsWithinTransitionTolerance(appliedIt->second, transition.targetValue)) {
			++transitionIt;
			continue;
		}
		if (transition.restoreAtEnd) {
			appliedSettings.erase(address);
			baselineSettings.erase(address);
			restoredFeatures.insert(address.featureShortName);
		}
		transitionIt = activeLocationTransitions.erase(transitionIt);
		locationTransitionBatchesDirty = true;
	}
	for (const auto& featureShortName : restoredFeatures)
		PruneAppliedFeatureName(featureShortName);
}

void SceneSettingsManager::RebuildLocationTransitionBatches()
{
	locationTransitionBatches.clear();
	for (auto& [address, transition] : activeLocationTransitions) {
		// A sketch holds its address until dropped; the transition resumes from there once it is.
		if (sketchOriginals.contains(address))
			continue;
		auto& batch = locationTransitionBatches[address.featureShortName];
		if (batch.addresses.empty())
			batch.signature = std::hash<std::string_view>{}(address.featureShortName);
		batch.addresses.push_back(address);
		batch.transitions.push_back(&transition);
		batch.updates.push_back({ address.settingPath, address.settingKey, transition.startValue,
			!transition.restoreAtEnd });
		for (const auto& segment : address.settingPath)
			CombineHash(batch.signature, std::hash<std::string_view>{}(segment));
		CombineHash(batch.signature, std::hash<std::string_view>{}(address.settingKey));
		HashSceneSettingValue(batch.signature, transition.startValue);
		HashSceneSettingValue(batch.signature, transition.targetValue);
		HashSceneSettingValue(batch.signature, json(transition.duration));
		CombineHash(batch.signature, static_cast<size_t>(transition.restoreAtEnd));
	}
	std::erase_if(transitionApplyFailures,
		[&](const auto& item) { return !locationTransitionBatches.contains(item.first); });
	locationTransitionBatchesDirty = false;
}

void SceneSettingsManager::ClearLocationTransitions()
{
	activeLocationTransitions.clear();
	locationTransitionBatches.clear();
	transitionApplyFailures.clear();
	lastLocationOverrideValues.clear();
	lastLocationTransitionDurations.clear();
	pendingLocationTransitionDurations.clear();
	cachedLocationOverrides.clear();
	cachedLocationPeriodValues.clear();
	cachedLocationOverridesValid = false;
	locationTransitionBatchesDirty = false;
	lastLocationTransitionTick = -1.0f;
	locationOverridesDirty = true;
}

void SceneSettingsManager::RefreshBlendSnapshot()
{
	blendSnapshot.weather = GetSceneWeather();
	blendSnapshot.timeOfDayFactors = GetTimeOfDayFactors(WeatherContext::Get().hour);
}

SceneSettingsManager::SettingAddress SceneSettingsManager::GetEntryAddress(const SettingEntry& entry)
{
	return { entry.featureShortName, entry.settingPath, entry.settingKey };
}

bool SceneSettingsManager::IsResolvableEntry(const SettingEntry& entry, SceneType type) const
{
	// A per-period entry blends across periods, so it has to be a transitionable float whatever its layer.
	const bool floatsOnly = type == SceneType::TimeOfDay || entry.period != TimeOfDayPeriod::Count;
	// A tombstone is resolvable on purpose: the mod value it hides may already be applied, and
	// restoring that address needs its baseline collected.
	return IsEntryActive(entry) &&
	       IsSettingAllowedForType(type, entry.featureShortName, entry.settingPath, entry.settingKey, floatsOnly) &&
	       (!floatsOnly || SceneBlend::IsBlendable(entry.value));
}

bool SceneSettingsManager::HasActiveSceneEntriesCached()
{
	if (!activeEntryCacheDirty)
		return hasActiveSceneEntries;

	const auto hasResolvable = [&](const std::vector<SettingEntry>& sourceEntries, SceneType type) {
		return std::any_of(sourceEntries.begin(), sourceEntries.end(),
			[&](const SettingEntry& entry) { return IsResolvableEntry(entry, type); });
	};
	const auto hasResolvableInActiveSet = [&](const PeriodicSceneConfig& config, SceneType flatType) {
		return std::any_of(config.entries.begin(), config.entries.end(), [&](const SettingEntry& entry) {
			return config.IsPeriodActive(entry.period) && IsResolvableEntry(entry, flatType);
		});
	};

	hasActiveSceneEntries =
		activeWeatherPlan.has_value() || !weatherFamilies.empty() ||
		std::any_of(entries.begin(), entries.end(),
			[&](const auto& item) { return hasResolvable(item.second, item.first); }) ||
		std::any_of(weatherSceneConfigs.begin(), weatherSceneConfigs.end(),
			[&](const auto& item) { return hasResolvableInActiveSet(item.second, SceneType::TimeOfDay); }) ||
		std::any_of(locationSceneConfigs.begin(), locationSceneConfigs.end(),
			[&](const auto& item) { return hasResolvableInActiveSet(item.second, SceneType::Location); });

	activeEntryCacheDirty = false;
	return hasActiveSceneEntries;
}

SceneSettingsManager::ResolvedSettingMap& SceneSettingsManager::BuildResolvedSettings(
	bool collectLocationTransitionDurations, bool interior, const WeatherLayers& layers)
{
	// Reuse the map's nodes across frames; null marks a slot the current resolve did not fill.
	auto& resolved = resolvedSettingsScratch;
	for (auto& [_, value] : resolved)
		value = nullptr;

	std::vector<SettingAddress> requiredBaselines;
	const auto collectBaselines = [&](const std::vector<SettingEntry>& sourceEntries, SceneType type) {
		for (const auto& entry : sourceEntries)
			if (IsResolvableEntry(entry, type))
				if (auto address = GetEntryAddress(entry); !baselineSettings.contains(address))
					requiredBaselines.push_back(std::move(address));
	};
	const auto collectGroupedBaselines = [&](const PeriodSettingMap& values) {
		for (const auto& [address, _] : values)
			if (!baselineSettings.contains(address))
				requiredBaselines.push_back(address);
	};

	const PeriodSettingMap* timeOfDayValues = nullptr;
	const auto& weather = blendSnapshot.weather;
	if (interior) {
		collectBaselines(GetEntries(SceneType::InteriorOnly), SceneType::InteriorOnly);
	} else {
		timeOfDayValues = &BuildTimeOfDayValueGroups();
		collectGroupedBaselines(*timeOfDayValues);
	}
	collectGroupedBaselines(layers.current.values);
	collectGroupedBaselines(layers.previous.values);
	if (!interior && activeWeatherPlan) {
		for (const auto& [address, mod] : activeWeatherPlan->modifiers)
			if (mod.Active() && !baselineSettings.contains(address))
				requiredBaselines.push_back(address);
	}

	const auto& locationTargets = GetCurrentLocationTargetKeys();
	const bool rebuildLocationOverrides = collectLocationTransitionDurations || !cachedLocationOverridesValid;
	if (rebuildLocationOverrides) {
		for (const auto& target : locationTargets) {
			const auto* config = FindLocationConfig(target.type, target.formKey);
			if (!config)
				continue;
			for (const auto& entry : config->entries)
				if (config->IsPeriodActive(entry.period) &&
					IsResolvableEntry(entry, SceneType::Location))
					if (auto address = GetEntryAddress(entry); !baselineSettings.contains(address))
						requiredBaselines.push_back(std::move(address));
		}
	}
	std::sort(requiredBaselines.begin(), requiredBaselines.end());
	requiredBaselines.erase(
		std::unique(requiredBaselines.begin(), requiredBaselines.end()), requiredBaselines.end());
	EnsureBaselines(requiredBaselines);

	if (interior) {
		ResolveInteriorSettings(resolved);
		// Only explicitly mapped sky-lit interiors reach this point with a weather. Never import outdoor periods.
		if (weather.currentWeatherId || weather.previousWeatherId) {
			static const PeriodSettingMap noExteriorPeriods;
			ResolveWeatherSettings(resolved, noExteriorPeriods, layers, &lastChannelWeights);
		}
	} else {
		ResolveTimeOfDaySettings(resolved, *timeOfDayValues);
		ResolveWeatherSettings(resolved, *timeOfDayValues, layers, &lastChannelWeights);
	}

	if (rebuildLocationOverrides) {
		pendingLocationTransitionDurations.clear();
		cachedLocationOverrides.clear();
		cachedLocationPeriodValues.clear();
		ResolveLocationSettings(cachedLocationOverrides, cachedLocationPeriodValues, locationTargets, true);
		cachedLocationOverridesValid = true;
	}
	BlendLocationPeriodValues(resolved, cachedLocationPeriodValues);
	for (const auto& [address, value] : cachedLocationOverrides)
		resolved[address] = value;
	std::erase_if(resolved, [](const auto& item) { return item.second.is_null(); });
	return resolved;
}

void SceneSettingsManager::ApplyResolvedSettings(const ResolvedSettingMap& resolved, bool forceRetry)
{
	struct PendingUpdate
	{
		const SettingAddress* address = nullptr;
		const json* value = nullptr;
		bool restore = false;
	};

	std::map<std::string, std::vector<PendingUpdate>> pendingByFeature;
	for (const auto& [address, _] : appliedSettings) {
		if (resolved.contains(address))
			continue;
		auto baselineIt = baselineSettings.find(address);
		if (baselineIt != baselineSettings.end())
			pendingByFeature[address.featureShortName].push_back({ &address, &baselineIt->second, true });
	}

	for (const auto& [address, value] : resolved) {
		auto appliedIt = appliedSettings.find(address);
		if (appliedIt != appliedSettings.end() && ResolvedValuesEqual(appliedIt->second, value))
			continue;
		pendingByFeature[address.featureShortName].push_back({ &address, &value, false });
	}
	std::erase_if(applyFailures, [&](const auto& item) { return !pendingByFeature.contains(item.first); });

	for (const auto& [featureShortName, pending] : pendingByFeature) {
		std::vector<CatalogSceneSettingUpdate> updates;
		updates.reserve(pending.size());
		for (const auto& update : pending)
			updates.push_back({ update.address->settingPath, update.address->settingKey, *update.value,
				!update.restore });

		// Memoized: the backoff check, the failure record and the verification all want the same hash.
		std::optional<size_t> signature;
		const auto getSignature = [&]() {
			if (!signature) {
				signature = GetCatalogUpdateSignature(featureShortName, updates);
				for (const auto& update : pending)
					CombineHash(*signature, static_cast<size_t>(update.restore));
			}
			return *signature;
		};
		// Warn once per distinct failure signature, then back off, so a stuck feature cannot spam the log.
		const auto recordApplyFailure = [&](std::chrono::steady_clock::time_point now, std::string_view message) {
			if (applyFailures[featureShortName].Record(getSignature(), now))
				logger::warn("[SceneSettings] {}", message);
		};

		auto failureIt = applyFailures.find(featureShortName);
		if (failureIt != applyFailures.end() && failureIt->second.signature != getSignature()) {
			applyFailures.erase(failureIt);
			failureIt = applyFailures.end();
		}
		const auto now = std::chrono::steady_clock::now();
		if (!forceRetry && failureIt != applyFailures.end() && now < failureIt->second.retryAfter)
			continue;

		auto* feature = Feature::FindFeatureByShortName(featureShortName);
		if (!feature) {
			recordApplyFailure(now,
				std::format("Cannot apply resolved settings, feature {} is not loaded", featureShortName));
			continue;
		}
		if (!ApplyCatalogSceneSettings(*feature, updates)) {
			recordApplyFailure(now, std::format("Failed to apply resolved settings for {}", featureShortName));
			continue;
		}
		ScheduleApplyVerification(featureShortName, updates, getSignature(), false);
		restoreFailureWarnings.erase(featureShortName);

		bool restoredSetting = false;
		bool appliedSetting = false;
		for (const auto& update : pending) {
			if (update.restore) {
				// A queued verification keeps the baseline until it confirms the restore, so a rejected one can retry.
				if (!pendingApplyVerifications.contains(featureShortName))
					baselineSettings.erase(*update.address);
				// Erase the applied entry last: the address points at its key.
				appliedSettings.erase(*update.address);
				restoredSetting = true;
			} else {
				appliedSettings[*update.address] = *update.value;
				appliedSetting = true;
			}
		}
		if (appliedSetting)
			appliedFeatureNames.insert(featureShortName);
		else if (restoredSetting)
			PruneAppliedFeatureName(featureShortName);
	}
}

void SceneSettingsManager::RestoreAppliedSettings()
{
	ClearLocationTransitions();

	struct PendingRestore
	{
		SettingAddress address;
		CatalogSceneSettingUpdate update;
	};

	std::map<std::string, std::vector<PendingRestore>> updatesByFeature;
	for (const auto& [address, _] : appliedSettings) {
		auto baselineIt = baselineSettings.find(address);
		if (baselineIt != baselineSettings.end())
			updatesByFeature[address.featureShortName].push_back({ address, { address.settingPath, address.settingKey, baselineIt->second, false } });
	}

	for (const auto& [featureShortName, pending] : updatesByFeature) {
		const auto now = std::chrono::steady_clock::now();
		if (auto retryIt = restoreRetryAfter.find(featureShortName);
			retryIt != restoreRetryAfter.end() && now < retryIt->second)
			continue;
		const auto recordRestoreFailure = [&](std::string_view message) {
			if (restoreFailureWarnings.insert(featureShortName).second)
				logger::warn("[SceneSettings] {}", message);
			restoreRetryAfter[featureShortName] = now + kApplyRetryDelay;
		};

		auto* feature = Feature::FindFeatureByShortName(featureShortName);
		if (!feature) {
			recordRestoreFailure(std::format("Cannot restore {}, feature is not loaded", featureShortName));
			continue;
		}

		std::vector<CatalogSceneSettingUpdate> updates;
		updates.reserve(pending.size());
		for (const auto& item : pending)
			updates.push_back(item.update);
		if (!ApplyCatalogSceneSettings(*feature, updates)) {
			recordRestoreFailure(std::format("Failed to restore base settings for {}", featureShortName));
			continue;
		}
		// Verify before dropping the baseline: erasing it on an unverified restore strands the
		// user's original value with nothing left to retry from.
		if (!FeatureRetainedUpdates(*feature, featureShortName, updates)) {
			recordRestoreFailure(std::format("{} did not retain restored base settings", featureShortName));
			featureApplyDocuments.erase(featureShortName);
			continue;
		}
		restoreFailureWarnings.erase(featureShortName);
		restoreRetryAfter.erase(featureShortName);
		// The restore deliberately undoes whatever the last apply put there.
		pendingApplyVerifications.erase(featureShortName);

		for (const auto& item : pending) {
			appliedSettings.erase(item.address);
			baselineSettings.erase(item.address);
		}
		appliedFeatureNames.erase(featureShortName);
		featureApplyDocuments.erase(featureShortName);
	}

	if (appliedSettings.empty()) {
		baselineSettings.clear();
		appliedFeatureNames.clear();
		featureApplyDocuments.clear();
		restoreFailureWarnings.clear();
		restoreRetryAfter.clear();
	} else {
		resolverDirty = true;
	}
}

void SceneSettingsManager::ResolveInteriorSettings(ResolvedSettingMap& resolved) const
{
	OverlayAllEntries(resolved, GetEntries(SceneType::InteriorOnly), SceneType::InteriorOnly);
}

void SceneSettingsManager::CollectPeriodValueGroups(
	const std::vector<SettingEntry>& sourceEntries, bool timeOfDayEnabled, SceneType type,
	PeriodSettingMap& values, const std::filesystem::path* periodicFamilySource) const
{
	WeatherFamilies::ForEachPeriodEntry(sourceEntries, timeOfDayEnabled, periodicFamilySource,
		[&](const SettingEntry& entry, int firstPeriod, int lastPeriod) {
			if (!IsEntryActive(entry))
				return;
			// A tombstone clears its periods so the layer beneath shows through.
			if (entry.deleted) {
				if (auto valuesIt = values.find(GetEntryAddress(entry)); valuesIt != values.end())
					for (int slot = firstPeriod; slot < lastPeriod; ++slot) {
						valuesIt->second[slot].reset();
						valuesIt->second.user.reset(slot);
					}
				return;
			}
			if (!IsResolvableEntry(entry, type))
				return;
			const auto value = ClampToControlRange(entry);
			if (!SceneBlend::IsBlendable(value))
				return;
			auto& periodValues = values[GetEntryAddress(entry)];
			for (int slot = firstPeriod; slot < lastPeriod; ++slot) {
				periodValues[slot].emplace(value);
				periodValues.user.set(slot, entry.source == EntrySource::User);
			}
		});
}

const SceneSettingsManager::PeriodSettingMap& SceneSettingsManager::BuildTimeOfDayValueGroups() const
{
	if (timeOfDayValueGroups.revision == sceneValueRevision)
		return timeOfDayValueGroups.values;
	timeOfDayValueGroups.values.clear();
	CollectPeriodValueGroups(GetEntries(SceneType::TimeOfDay), true, SceneType::TimeOfDay, timeOfDayValueGroups.values);
	timeOfDayValueGroups.revision = sceneValueRevision;
	return timeOfDayValueGroups.values;
}

const SceneSettingsManager::PeriodSettingMap& SceneSettingsManager::BuildWeatherValueGroups(
	RE::FormID weatherId) const
{
	auto& cached = weatherValueGroups[weatherId];
	if (cached.revision == sceneValueRevision)
		return cached.values;
	cached.values.clear();
	if (auto configIt = weatherSceneConfigs.find(weatherId); configIt != weatherSceneConfigs.end()) {
		const auto family = weatherFamilies.find(weatherId);
		const bool periodicV3 = activeWeatherPlan && family != weatherFamilies.end() && family->second.periodic;
		CollectPeriodValueGroups(configIt->second.entries, configIt->second.timeOfDayEnabled, SceneType::TimeOfDay,
			cached.values, periodicV3 ? &weatherFamilySource : nullptr);
	}
	cached.revision = sceneValueRevision;
	return cached.values;
}

SceneSettingsManager::WeatherLayers SceneSettingsManager::GetWeatherLayers(const WeatherBlend& weather) const
{
	const auto& scene = WeatherContext::Get();
	const auto endpoint = [&](RE::FormID id, std::uint8_t flags) -> WeatherEndpoint {
		static const PeriodSettingMap empty;
		if (!id)
			return { empty };
		if (const auto family = weatherFamilies.find(id); family != weatherFamilies.end())
			return { BuildWeatherValueGroups(id), &family->second };
		if (const auto config = weatherSceneConfigs.find(id); config != weatherSceneConfigs.end() && !config->second.entries.empty())
			return { BuildWeatherValueGroups(id) };
		if (!scene.interior)
			if (const auto* profile = FindFallback(flags))
				return { profile->values, &profile->family, true };
		return { empty };
	};
	// Either endpoint can be absent during a blend, including the first observation
	// after loading and a window weather fading to or from the interior layer.
	return { endpoint(weather.currentWeatherId, scene.currentFlags), endpoint(weather.previousWeatherId, scene.previousFlags),
		(weather.lerp < 1.f || weather.rawLerp < 1.f) && (weather.currentWeatherId || weather.previousWeatherId) };
}

void SceneSettingsManager::ResolveTimeOfDaySettings(
	ResolvedSettingMap& resolved, const PeriodSettingMap& values) const
{
	const auto& factors = blendSnapshot.timeOfDayFactors;
	for (const auto& [address, periodValues] : values) {
		auto baselineIt = baselineSettings.find(address);
		if (baselineIt == baselineSettings.end() || !SceneBlend::IsBlendable(baselineIt->second))
			continue;
		const auto baseline = baselineIt->second;
		resolved[address] = BlendScenePeriods(baseline, factors, [&](int periodIndex) {
			return periodValues[periodIndex].value_or(baseline);
		});
	}
}

json SceneSettingsManager::WeatherModifier::Apply(const SettingAddress& address, const json& value,
	const Contributions& from, const Contributions& to, float weight) const
{
	const float userWeight = std::lerp(from.userWeight, to.userWeight, weight);
	if (userWeight >= 1.f)
		return value;
	// Each offset applies only to the inherited share. Keep the original constant-preserving
	// blend when no edit contributes, and clamp only after adding the pinned share back.
	const float inherited = userWeight > 0.f ? std::lerp(from.inherited, to.inherited, weight) : value.get<float>();
	const float inheritedWeight = 1.f - userWeight;
	const float local = inherited * biome.mul + biome.add * inheritedWeight;
	float result = local * altitude.mul + altitude.add * inheritedWeight + std::lerp(from.pinned, to.pinned, weight);
	if (!std::isfinite(result))
		return value;
	if (address.featureShortName == "PhysicalSky" && !address.settingPath.empty() &&
		(address.settingPath.front() == "aerosolScatter" || address.settingPath.front() == "aerosolAbsorption"))
		result = std::max(0.f, result);
	json bounded = result;
	if (const auto* setting = FindAllowedCatalogSetting(address.featureShortName, address.settingPath, address.settingKey, true))
		ClampCatalogNumericValue(*setting, bounded);
	return bounded;
}

void SceneSettingsManager::ResolveWeatherSettings(
	ResolvedSettingMap& resolved, const PeriodSettingMap& timeOfDayValues,
	const WeatherLayers& layers, ChannelWeights* weights) const
{
	const auto& weather = blendSnapshot.weather;
	const auto& scene = WeatherContext::Get();
	const auto& factors = blendSnapshot.timeOfDayFactors;
	const auto& [current, previous, transitioning] = layers;
	const auto* plan = activeWeatherPlan ? &activeWeatherPlan->plan : nullptr;
	const auto channelWeight = [&](const WeatherFamilies::ChannelSpec& channel,
								   std::optional<float> from = {}, std::optional<float> to = {}) {
		// History reports rawLerp = 1 until an outgoing form is known. A filtered or
		// unconfigured outgoing form still has valid raw progress in the original snapshot.
		if (!scene.weather.previousWeatherId && weather.lerp < 1.f)
			return weather.lerp;
		const bool rising = WeatherFamilies::IsRisingTransition(
			previous.family ? std::optional{ previous.family->severity } : std::nullopt,
			current.family ? std::optional{ current.family->severity } : std::nullopt, from, to);
		return EaseTransition(WeatherFamilies::EvaluateChannelProgress(rising ? channel.rise : channel.fall, weather.rawLerp));
	};
	// Channels with no authored addresses still have a useful progress for consumers.
	if (weights && transitioning && plan)
		for (const auto& [name, channel] : plan->channels)
			if (const auto slot = WeatherContext::ParseChannel(name))
				(*weights)[static_cast<std::size_t>(*slot)] = channelWeight(channel);

	const auto periods = [](const PeriodSettingMap& values, const SettingAddress& address) -> const PeriodValues* {
		const auto it = values.find(address);
		return it != values.end() ? &it->second : nullptr;
	};
	std::bitset<WeatherContext::kChannelCount> sampled;
	WeatherFamilies::Address parts;
	const auto blendAddress = [&](const SettingAddress& address) {
		auto baselineIt = baselineSettings.find(address);
		if (baselineIt == baselineSettings.end() || !SceneBlend::IsBlendable(baselineIt->second))
			return;
		const auto& baseline = baselineIt->second;
		const auto lower = resolved.find(address);
		const auto& lowerValue = lower != resolved.end() && SceneBlend::IsBlendable(lower->second) ? lower->second : baseline;
		const auto* tod = periods(timeOfDayValues, address);
		const auto* incoming = periods(current.values, address);
		const auto* outgoing = periods(previous.values, address);

		const WeatherModifier* mod = nullptr;
		if (activeWeatherPlan && !scene.interior) {
			const auto it = activeWeatherPlan->modifiers.find(address);
			if (it != activeWeatherPlan->modifiers.end() && it->second.Active() && baseline.is_number())
				mod = &it->second;
		}
		if (!incoming && !outgoing && !mod)
			return;

		const auto endpoint = [&](const PeriodValues* values, WeatherModifier::Contributions& contributions) -> json {
			if (!values && !mod)
				return lowerValue;
			// An unset period inherits TOD outdoors and the interior layer behind a window.
			const auto& base = tod ? baseline : lowerValue;
			return BlendScenePeriods(base, factors, [&](int index) {
				const auto* source = values && (*values)[index] ? values : tod;
				const auto& value = source && (*source)[index] ? *(*source)[index] : base;
				if (mod) {
					const float share = value.get<float>() * factors[index];
					if (source && source->user[index]) {
						contributions.userWeight += factors[index];
						contributions.pinned += share;
					} else {
						contributions.inherited += share;
					}
				}
				return value;
			});
		};

		WeatherModifier::Contributions fromParts, toParts;
		const auto from = endpoint(outgoing, fromParts);
		const auto to = endpoint(incoming, toParts);
		float weight = weather.lerp;
		if (plan && !plan->channels.empty() && transitioning && (incoming || outgoing)) {
			parts.clear();
			parts.push_back(address.featureShortName);
			parts.insert(parts.end(), address.settingPath.begin(), address.settingPath.end());
			parts.push_back(address.settingKey);
			if (auto name = WeatherFamilies::ResolveChannelForAddress(*plan, parts)) {
				const auto& channel = plan->channels.at(std::string(*name));
				weight = channelWeight(channel, from.is_number() ? std::optional{ from.get<float>() } : std::nullopt,
					to.is_number() ? std::optional{ to.get<float>() } : std::nullopt);
				// On severity ties scalars can travel in opposite directions. Report the first
				// changing address in stable map order, ignoring constant controls.
				if (weights && from != to) {
					if (const auto slot = WeatherContext::ParseChannel(*name)) {
						const auto index = static_cast<std::size_t>(*slot);
						if (!sampled.test(index))
							(*weights)[index] = weight;
						sampled.set(index);
					}
				}
			}
		}

		auto value = SceneBlend::Interpolate(from, to, weight);
		resolved[address] = mod ? mod->Apply(address, value, fromParts, toParts, weight) : std::move(value);
	};

	for (const auto& [address, _] : current.values)
		blendAddress(address);
	for (const auto& [address, _] : previous.values)
		if (!current.values.contains(address))
			blendAddress(address);
	// A modifier can own a baseline-only setting. Drop its scratch slot at identity so
	// ApplyResolvedSettings restores the captured value without a float round trip.
	if (activeWeatherPlan && !scene.interior)
		for (const auto& [address, mod] : activeWeatherPlan->modifiers)
			if (mod.Active() && !current.values.contains(address) && !previous.values.contains(address))
				blendAddress(address);
}

void SceneSettingsManager::ResolveLocationSettings(ResolvedSettingMap& resolved, PeriodSettingMap& periodValues,
	const std::vector<LocationTarget>& locationTargets, bool collectTransitionDurations)
{
	auto* transitionDurations = collectTransitionDurations ? &pendingLocationTransitionDurations : nullptr;
	for (const auto& target : locationTargets) {
		if (const auto* config = FindLocationConfig(target.type, target.formKey))
			ResolveLocationLink(config->entries, config->timeOfDayEnabled, resolved, periodValues,
				transitionDurations);
	}
}

void SceneSettingsManager::ResolveLocationLink(const std::vector<SettingEntry>& linkEntries, bool timeOfDayEnabled,
	ResolvedSettingMap& resolved, PeriodSettingMap& periodValues,
	std::map<SettingAddress, float>* transitionDurations) const
{
	if (!timeOfDayEnabled) {
		OverlayAllEntries(resolved, linkEntries, SceneType::Location, transitionDurations);
		// A narrower flat link replaces any blend a broader per-period link started.
		std::erase_if(periodValues, [&](const auto& item) { return resolved.contains(item.first); });
		return;
	}
	for (const auto& entry : linkEntries) {
		if (entry.period == TimeOfDayPeriod::Count || !IsResolvableEntry(entry, SceneType::Location))
			continue;
		auto address = GetEntryAddress(entry);
		// A broader flat value is what this link's unset periods keep.
		if (auto flatIt = resolved.find(address); flatIt != resolved.end()) {
			auto baselineIt = baselineSettings.find(address);
			const auto* seed = SceneBlend::IsBlendable(flatIt->second) ? &flatIt->second :
			                   baselineIt != baselineSettings.end()    ? &baselineIt->second :
			                                                             nullptr;
			if (seed && SceneBlend::IsBlendable(*seed))
				periodValues[address].fill(std::optional<json>{ std::in_place, *seed });
			resolved.erase(flatIt);
		}
		if (transitionDurations && !entry.deleted)
			RecordLocationTransitionDuration(entry, address, *transitionDurations);
	}
	CollectPeriodValueGroups(linkEntries, true, SceneType::Location, periodValues);
}

void SceneSettingsManager::BlendLocationPeriodValues(ResolvedSettingMap& resolved,
	const PeriodSettingMap& periodValues) const
{
	const auto& factors = blendSnapshot.timeOfDayFactors;
	for (const auto& [address, values] : periodValues) {
		auto baselineIt = baselineSettings.find(address);
		if (baselineIt == baselineSettings.end() || !SceneBlend::IsBlendable(baselineIt->second))
			continue;
		// Unset periods fall through to whatever time of day and weather resolved beneath.
		json lowerValue = baselineIt->second;
		if (auto resolvedIt = resolved.find(address);
			resolvedIt != resolved.end() && SceneBlend::IsBlendable(resolvedIt->second))
			lowerValue = resolvedIt->second;
		resolved[address] = BlendScenePeriods(lowerValue, factors, [&](int periodIndex) {
			return values[periodIndex].value_or(lowerValue);
		});
	}
}

void SceneSettingsManager::RecordLocationTransitionDuration(const SettingEntry& entry,
	const SettingAddress& address, std::map<SettingAddress, float>& transitionDurations) const
{
	if (entry.deleted) {
		transitionDurations.erase(address);
		return;
	}
	if (!SceneBlend::IsBlendable(entry.value))
		return;
	const auto globalSeconds = GetTransitionControl(TransitionControl::LocationSeconds);
	const auto duration = entry.transitionSeconds.value_or(globalSeconds);
	transitionDurations[address] = std::clamp(std::isfinite(duration) ? duration : globalSeconds,
		0.0f, kMaxLocationTransitionSeconds);
}

void SceneSettingsManager::OverlayEntries(ResolvedSettingMap& resolved, const std::vector<SettingEntry>& sourceEntries,
	SceneType type, EntrySource source, std::map<SettingAddress, float>* transitionDurations) const
{
	for (const auto& entry : sourceEntries) {
		// Per-period entries blend through the period maps instead.
		if (entry.source != source || entry.period != TimeOfDayPeriod::Count || !IsEntryActive(entry) ||
			!IsSettingAllowedForType(type, entry.featureShortName, entry.settingPath, entry.settingKey))
			continue;
		auto address = GetEntryAddress(entry);
		if (!baselineSettings.contains(address))
			continue;
		if (transitionDurations)
			RecordLocationTransitionDuration(entry, address, *transitionDurations);
		// A tombstone empties the address in this layer, so whatever resolved beneath it shows through.
		if (entry.deleted)
			resolved.erase(address);
		else
			resolved[std::move(address)] = ClampToControlRange(entry);
	}
}

void SceneSettingsManager::OverlayAllEntries(ResolvedSettingMap& resolved,
	const std::vector<SettingEntry>& sourceEntries, SceneType type,
	std::map<SettingAddress, float>* transitionDurations) const
{
	// Shipped overwrites are the layer's defaults; the user's own entry for the same address wins.
	OverlayEntries(resolved, sourceEntries, type, EntrySource::Overwrite, transitionDurations);
	OverlayEntries(resolved, sourceEntries, type, EntrySource::User, transitionDurations);
}

const json* SceneSettingsManager::GetFeatureBaseSnapshot(const std::string& featureShortName)
{
	if (auto snapshotIt = featureBaseSnapshots.find(featureShortName); snapshotIt != featureBaseSnapshots.end())
		return &snapshotIt->second;

	// Saving now would capture guard-shown defaults and cache them as the base.
	if (Util::AreSettingsShowingDefaults()) {
		baselineSnapshotDeferred = true;
		return nullptr;
	}

	auto* feature = Feature::FindFeatureByShortName(featureShortName);
	json snapshot;
	if (!feature || !TrySaveFeatureSettings(*feature, "snapshot settings", snapshot))
		return nullptr;

	RestoreBaselineInCopy(featureShortName, snapshot);
	return &featureBaseSnapshots.emplace(featureShortName, std::move(snapshot)).first->second;
}

json SceneSettingsManager::ReadFeatureBaseline(Feature& feature)
{
	// The resolver's snapshot may predate edits to unrelated settings. Start
	// with a fresh serialization and restore only fields driven by the scene.
	json snapshot;
	feature.SaveSettings(snapshot);
	if (auto* manager = GetSingleton(); manager && !manager->RestoreBaselineInCopy(feature.GetShortName(), snapshot)) {
		// A feature may serialize different fields depending on its mode.
		// Preserve the old read/edit/write contract for incomplete documents.
		SceneLayerGuard suspend;
		snapshot = nullptr;
		feature.SaveSettings(snapshot);
	}
	return snapshot;
}

bool SceneSettingsManager::RestoreBaselineInCopy(const std::string& featureShortName, json& snapshot) const
{
	bool complete = true;
	for (auto appliedIt = appliedSettings.lower_bound({ featureShortName, {}, {} });
		appliedIt != appliedSettings.end() && appliedIt->first.featureShortName == featureShortName;
		++appliedIt) {
		const auto& address = appliedIt->first;
		auto baselineIt = baselineSettings.find(address);
		auto* setting = FindAllowedCatalogSetting(
			address.featureShortName, address.settingPath, address.settingKey);
		auto* value = setting ? GetCatalogSerializedValue(snapshot, *setting) : nullptr;
		if (value && baselineIt != baselineSettings.end() && IsCompatibleSceneSettingValue(*value, baselineIt->second))
			*value = baselineIt->second;
		else
			complete = false;
	}
	return complete;
}

void SceneSettingsManager::EnsureBaselines(std::span<const SettingAddress> addresses)
{
	std::map<std::string, std::vector<const SettingAddress*>> missingByFeature;
	for (const auto& address : addresses)
		if (!baselineSettings.contains(address))
			missingByFeature[address.featureShortName].push_back(&address);

	for (const auto& [featureShortName, missing] : missingByFeature) {
		const auto* snapshot = GetFeatureBaseSnapshot(featureShortName);
		if (!snapshot)
			continue;
		for (const auto* address : missing) {
			auto* setting = FindAllowedCatalogSetting(
				address->featureShortName, address->settingPath, address->settingKey);
			const auto* value = setting ? GetCatalogSerializedValue(*snapshot, *setting) : nullptr;
			if (value && IsSceneSettingPrimitive(*value))
				baselineSettings.try_emplace(*address, *value);
		}
	}
}

void SceneSettingsManager::InvalidateFeatureSnapshot(std::string_view featureShortName)
{
	cachedLocationOverridesValid = false;
	locationOverridesDirty = true;
	if (featureShortName.empty()) {
		featureBaseSnapshots.clear();
		featureApplyDocuments.clear();
		pendingApplyVerifications.clear();
		verifiedApplySignatures.clear();
		std::erase_if(baselineSettings,
			[&](const auto& item) { return !appliedSettings.contains(item.first); });
		return;
	}
	const auto featureName = std::string(featureShortName);
	featureBaseSnapshots.erase(featureName);
	featureApplyDocuments.erase(featureName);
	pendingApplyVerifications.erase(featureName);
	verifiedApplySignatures.erase(featureName);
	std::erase_if(baselineSettings, [&](const auto& item) {
		return item.first.featureShortName == featureName && !appliedSettings.contains(item.first);
	});
}

void SceneSettingsManager::PruneAppliedFeatureName(const std::string& featureShortName)
{
	if (std::none_of(appliedSettings.begin(), appliedSettings.end(),
			[&](const auto& item) { return item.first.featureShortName == featureShortName; })) {
		appliedFeatureNames.erase(featureShortName);
		// The base settings are editable again from here, so the next apply has to re-snapshot them:
		// replaying this document would revert anything changed while the layer was off the feature.
		featureApplyDocuments.erase(featureShortName);
	}
}

json SceneSettingsManager::GetBaselineValue(const SettingAddress& address)
{
	if (!FindAllowedCatalogSetting(address.featureShortName, address.settingPath, address.settingKey))
		return {};
	EnsureBaselines(std::span{ &address, 1 });
	if (auto it = baselineSettings.find(address); it != baselineSettings.end())
		return it->second;
	return {};
}

const json* SceneSettingsManager::FindAppliedBaseline(const SettingIdentity& setting) const
{
	if (!appliedSettings.contains(setting))
		return nullptr;
	const auto found = baselineSettings.find(setting);
	return found != baselineSettings.end() ? &found->second : nullptr;
}

bool SceneSettingsManager::ResolvedValuesEqual(const json& lhs, const json& rhs)
{
	return lhs == rhs;
}

bool SceneSettingsManager::AppliedValuesEqual(const json& lhs, const json& rhs)
{
	if (lhs == rhs)
		return true;
	if (!lhs.is_number() || !rhs.is_number())
		return false;
	return static_cast<float>(lhs.get<double>()) == static_cast<float>(rhs.get<double>());
}

bool SceneSettingsManager::FeatureRetainedUpdates(Feature& feature, std::string_view featureShortName,
	const std::vector<CatalogSceneSettingUpdate>& updates, std::vector<json>* observed)
{
	json actualSettings;
	if (!TrySaveFeatureSettings(feature, "verify applied settings", actualSettings))
		return false;

	bool retained = true;
	if (observed)
		observed->reserve(updates.size());
	for (const auto& update : updates) {
		auto* setting = FindAllowedCatalogSetting(featureShortName, update.settingPath, update.key);
		const auto* actual = setting ? GetCatalogSerializedValue(actualSettings, *setting) : nullptr;
		// The apply handed the feature the clamped value, so that is what it should hold.
		auto expected = update.value;
		if (setting && update.clampToControlRange)
			ClampCatalogNumericValue(*setting, expected);
		retained = retained && actual && AppliedValuesEqual(*actual, expected);
		if (observed)
			observed->push_back(actual ? *actual : json{});
	}
	return retained;
}
