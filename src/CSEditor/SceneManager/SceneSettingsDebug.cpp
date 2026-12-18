#include "SceneSettingsManager.h"

#include "Features/Effects11.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/Effects11/WeatherManager.h"
#include "Globals.h"
#include "SceneSettingsInternal.h"
#include "State.h"
#include "Utils/Form.h"
#include "Utils/Game.h"

#include <algorithm>
#include <format>
#include <set>

using namespace SceneSettingsInternal;

/** @brief Renders a stored setting value as a short debug string. */
static std::string FormatDebugValue(const json& value)
{
	if (value.is_null())
		return "-";
	return value.is_string() ? value.get<std::string>() : value.dump();
}

/** @brief Display name for a form, or "-" when the id is unset. */
static std::string FormatDebugFormName(RE::FormID formId)
{
	return formId ? Util::GetFormDisplayName(formId) : "-";
}

SceneSettingsManager::DebugSnapshot SceneSettingsManager::GetDebugSnapshot() const
{
	DebugSnapshot snapshot;

	snapshot.dataLoaded = dataLoaded;
	snapshot.weatherDataLoaded = weatherDataLoaded;
	snapshot.locationDataLoaded = locationDataLoaded;
	snapshot.gameDataReady = gameDataReady;
	snapshot.resolverSuspended = resolverSuspended;
	snapshot.resolverDirty = resolverDirty;
	snapshot.activeEntryCacheDirty = activeEntryCacheDirty;
	snapshot.hasActiveSceneEntries = hasActiveSceneEntries;
	snapshot.deferredSceneChangesPending = deferredSceneChangesPending;
	snapshot.sceneLayerSuspendDepth = sceneLayerSuspendDepth;

	snapshot.lastInterior = lastResolvedInterior;
	snapshot.lastCellId = lastResolvedCellId;
	snapshot.lastLocationId = lastResolvedLocationId;
	snapshot.lastHour = lastResolvedHour;
	snapshot.lastWeather = { lastResolvedCurrentWeatherId, lastResolvedPreviousWeatherId, lastResolvedWeatherLerp, lastResolvedWeatherRawLerp };
	snapshot.blendFactors = blendSnapshot.timeOfDayFactors;

	snapshot.menuOpen = globals::state && globals::state->IsMainOrLoadingMenuOpen();
	const auto& scene = WeatherContext::Get();
	snapshot.interior = scene.interior;
	snapshot.gameHour = scene.hour;
	snapshot.period = GetCurrentPeriod();
	snapshot.timeOfDayFactors = GetTimeOfDayFactors(scene.hour);

	// Show what the sky reported even when the scene resolver rejects an indoor endpoint.
	const auto appliedWeather = GetSceneWeather();
	snapshot.weather = scene.weather;
	snapshot.mappedWeatherCount = weatherFamilies.size();
	if (scene.worldspace)
		snapshot.worldspaceKey = Util::FormIdToSpid(scene.worldspace);
	snapshot.optics = WeatherContext::GetOptics();
	snapshot.skyLitCell = scene.skyLitCell;
	snapshot.windowWeather = scene.interior && (appliedWeather.currentWeatherId || appliedWeather.previousWeatherId);
	const auto describeWeather = [&](RE::FormID id, std::string& key, std::string& family, std::string& effect) {
		if (!id)
			return;
		key = Util::FormIdToSpid(id);
		if (auto it = weatherFamilies.find(id); it != weatherFamilies.end()) {
			family = it->second.name;
			if (it->second.exteriorPeer)
				family += std::format(" ({})", Util::FormIdToSpid(it->second.exteriorPeer));
		}
		if (!globals::features::effects11.loaded || !EffectManager::GetSingleton().IsInitialized())
			return;
		const auto& manager = WeatherManager::GetSingleton();
		const auto mapped = manager.GetEffectiveWeatherID(id, scene);
		effect = std::format("{:06X} / {}", mapped, manager.GetWeatherIndex(mapped));
		snapshot.legacyLightPlugin |= (id >> 24) == 0xFE;
		if (auto* handler = RE::TESDataHandler::GetSingleton(); handler && gameDataReady) {
			for (const auto* form : handler->GetFormArray<RE::TESWeather>()) {
				if (form && form->GetFormID() != id && ((id ^ form->GetFormID()) & WeatherManager::LocalFormIDMask) == 0) {
					snapshot.legacyWeatherAmbiguous = true;
					break;
				}
			}
		}
	};
	describeWeather(scene.weather.currentWeatherId, snapshot.currentKey, snapshot.currentFamily, snapshot.currentEffectWeather);
	describeWeather(scene.weather.previousWeatherId, snapshot.previousKey, snapshot.previousFamily, snapshot.previousEffectWeather);
	// The Weather table renders these two fields as multiline, unformatted text inside DebugSection.
	if (const auto& state = WeatherContext::GetState(); state.valid) {
		if (state.currentFamily != GetWeatherFamilyName(scene.weather.currentWeatherId) || state.usedFallback)
			snapshot.currentFamily = state.currentFamily;
		if (state.previousFamily != GetWeatherFamilyName(scene.weather.previousWeatherId) || state.previousUsedFallback)
			snapshot.previousFamily = state.previousFamily;
		if (snapshot.currentFamily.empty())
			snapshot.currentFamily = T("cs_editor.debug.weather_unmapped", "Unmapped");
		if (state.usedFallback)
			snapshot.currentFamily += std::format(" {}", T("cs_editor.debug.weather_fallback", "(fallback)"));
		if (state.previousUsedFallback)
			snapshot.previousFamily += std::format(" {}", T("cs_editor.debug.weather_fallback", "(fallback)"));
		snapshot.currentFamily += std::format("\n{} {}   {} {:.1f}",
			T("cs_editor.debug.weather_biome", "Biome"), state.activeBiome.empty() ? T("cs_editor.debug.weather_no_biome", "None") : state.activeBiome,
			T("cs_editor.debug.weather_altitude_m", "Altitude (m)"), state.altitudeMeters);
		// Use the pack's channel identifiers so authors can match them to Families.json.
		for (std::size_t i = 0; i < state.channelWeights.size(); ++i)
			snapshot.currentFamily += std::format("{}{}={:.2f}", i % 3 == 0 ? "\n" : "  ",
				WeatherContext::kChannelNames[i], state.channelWeights[i]);
	}
	snapshot.currentWeatherName = FormatDebugFormName(snapshot.weather.currentWeatherId);
	snapshot.previousWeatherName = FormatDebugFormName(snapshot.weather.previousWeatherId);

	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* cell = player ? player->GetParentCell() : nullptr;
	snapshot.playerReady = player && cell;
	if (cell) {
		snapshot.cellId = cell->GetFormID();
		snapshot.cellName = FormatDebugFormName(snapshot.cellId);
		snapshot.cellEditorId = Util::GetFormEditorID(cell);
	}
	auto* location = player ? player->GetCurrentLocation() : nullptr;
	if (!location && cell)
		location = cell->GetLocation();
	if (location) {
		snapshot.locationId = location->GetFormID();
		snapshot.locationName = FormatDebugFormName(snapshot.locationId);
	}
	snapshot.locationTargets = GetCurrentLocationTargets();

	const auto buildEntries = [&](const std::vector<SettingEntry>& sourceEntries, SceneType type) {
		std::vector<DebugEntry> debugEntries;
		debugEntries.reserve(sourceEntries.size());
		for (const auto& entry : sourceEntries) {
			debugEntries.push_back({
				.feature = entry.featureShortName,
				.path = JoinDisplayParts(entry.settingPath, {}),
				.key = entry.settingKey,
				.value = FormatDebugValue(entry.value),
				.period = entry.period == TimeOfDayPeriod::Count ? std::string() : GetPeriodName(entry.period),
				.transitionSeconds = entry.transitionSeconds,
				.overwrite = entry.source == EntrySource::Overwrite,
				.paused = entry.paused,
				.active = IsEntryActive(entry),
				.resolvable = IsResolvableEntry(entry, type),
			});
		}
		return debugEntries;
	};

	for (auto type : { SceneType::InteriorOnly, SceneType::TimeOfDay }) {
		snapshot.sceneLayers.push_back({
			.name = GetSceneTypeName(type),
			.matchesCurrentScene = type == (snapshot.interior ? SceneType::InteriorOnly : SceneType::TimeOfDay),
			.entries = buildEntries(GetEntries(type), type),
		});
	}

	for (const auto& [weatherId, config] : weatherSceneConfigs) {
		snapshot.weatherLayers.push_back({
			.name = FormatDebugFormName(weatherId),
			.detail = std::format("{:08X}", weatherId),
			.matchesCurrentScene = weatherId == appliedWeather.currentWeatherId ||
			                       weatherId == appliedWeather.previousWeatherId,
			.entries = buildEntries(config.entries, SceneType::TimeOfDay),
		});
	}

	std::set<std::string> activeLocationKeys;
	for (const auto& target : snapshot.locationTargets)
		activeLocationKeys.insert(GetLocationConfigKey(target.type, target.formKey));
	for (const auto& [configKey, config] : locationSceneConfigs) {
		snapshot.locationLayers.push_back({
			.name = config.name.empty() ? configKey : config.name,
			.detail = configKey,
			.matchesCurrentScene = activeLocationKeys.contains(configKey),
			.entries = buildEntries(config.entries, SceneType::Location),
		});
	}

	const auto periodValuesFor = [](const PeriodSettingMap& values, const SettingAddress& address) {
		auto it = values.find(address);
		return it != values.end() ? it->second : PeriodValues{};
	};
	// Each group build is revision-gated, but they are loop-invariant, so hoist the lookups too.
	const auto& timeOfDayValues = BuildTimeOfDayValueGroups();
	const auto weatherLayers = GetWeatherLayers(appliedWeather);
	for (const auto& [address, value] : appliedSettings) {
		DebugResolvedSetting resolvedSetting{
			.feature = address.featureShortName,
			.path = JoinDisplayParts(address.settingPath, {}),
			.key = address.settingKey,
			.baseline = "-",
			.applied = FormatDebugValue(value),
		};
		if (auto baselineIt = baselineSettings.find(address); baselineIt != baselineSettings.end())
			resolvedSetting.baseline = FormatDebugValue(baselineIt->second);
		resolvedSetting.timeOfDayValues = periodValuesFor(timeOfDayValues, address);
		resolvedSetting.currentWeatherValues = periodValuesFor(weatherLayers.current.values, address);
		resolvedSetting.previousWeatherValues = periodValuesFor(weatherLayers.previous.values, address);
		snapshot.resolvedSettings.push_back(std::move(resolvedSetting));
	}

	snapshot.transitionTime = GetPauseAwareTime();
	snapshot.lastTransitionTick = lastLocationTransitionTick;
	snapshot.globalTransitionSeconds = GetTransitionControl(TransitionControl::LocationSeconds);
	snapshot.transitionBatchesDirty = locationTransitionBatchesDirty;
	snapshot.transitionBatchCount = locationTransitionBatches.size();
	const auto formatTransitionValue = [](const json& value) {
		if (value.is_number())
			return std::format("{:.4f}", value.get<float>());
		return FormatDebugValue(value);
	};
	for (const auto& [address, transition] : activeLocationTransitions) {
		const auto elapsed = snapshot.transitionTime - transition.startTime;
		snapshot.locationTransitions.push_back({
			.feature = address.featureShortName,
			.path = JoinDisplayParts(address.settingPath, {}),
			.key = address.settingKey,
			.startValue = formatTransitionValue(transition.startValue),
			.targetValue = formatTransitionValue(transition.targetValue),
			.currentValue = formatTransitionValue(EaseLocationTransition(transition, snapshot.transitionTime)),
			.progress = transition.duration > 0.0f ? std::clamp(elapsed / transition.duration, 0.0f, 1.0f) : 1.0f,
			.duration = transition.duration,
			.restoreAtEnd = transition.restoreAtEnd,
		});
	}
	for (const auto& [featureShortName, _] : transitionApplyFailures)
		snapshot.transitionApplyFailures.push_back(featureShortName);

	for (const auto& [featureShortName, _] : applyFailures)
		snapshot.applyFailures.push_back(featureShortName);
	snapshot.restoreFailures.assign(restoreFailureWarnings.begin(), restoreFailureWarnings.end());

	return snapshot;
}
