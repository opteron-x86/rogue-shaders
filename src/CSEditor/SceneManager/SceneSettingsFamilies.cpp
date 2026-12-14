#include "SceneSettingsManager.h"

#include "RoomProfiles.h"
#include "SceneSettingsInternal.h"
#include "SceneSettingsLocationTargets.h"
#include "SceneSettingsOverwrites.h"
#include "Utils/Form.h"
#include "Utils/Format.h"
#include "WeatherFamilies.h"

using namespace SceneSettingsInternal;
using namespace SceneSettingsOverwrites;

std::optional<std::array<float, 3>> SceneSettingsManager::GetWindowTransmission(RE::FormID id) const
{
	const auto found = weatherFamilies.find(id);
	return found != weatherFamilies.end() ? found->second.windowTransmission : std::nullopt;
}

std::string_view SceneSettingsManager::GetWeatherFamilyName(RE::FormID id) const
{
	if (const auto it = weatherFamilies.find(id); it != weatherFamilies.end())
		return it->second.name;
	return {};
}

void SceneSettingsManager::DiscoverWeatherFamilies(const std::filesystem::path& file)
{
	json data;
	auto* handler = RE::TESDataHandler::GetSingleton();
	if (!handler || !ReadBoundedSceneJson(file, data))
		return;

	try {
		const auto isLoaded = [handler](const std::string& plugin) {
			auto* mod = handler->LookupModByName(plugin);
			return mod && mod->compileIndex != 0xFF;
		};
		const auto resolve = [handler, &isLoaded](const std::string& key) -> RE::FormID {
			const auto [local, plugin] = Util::ParseSpid(key);
			WeatherFamilies::Check(local && local <= 0xFFFFFF && !plugin.empty(), "Invalid weather key " + key);
			if (!isLoaded(plugin))
				return 0;
			if (handler->LookupModByName(plugin)->IsLight() && local > 0xFFF)
				throw std::invalid_argument("Out-of-range light plugin weather " + key);
			if (const auto* form = handler->LookupForm<RE::TESWeather>(local, plugin))
				return form->GetFormID();
			logger::warn("[SceneSettings] Weather family form '{}' is missing or has the wrong type", key);
			return 0;
		};
		const auto plan = WeatherFamilies::Compile(data, kPeriodNames, isLoaded, resolve);
		if (!plan.inactiveReason.empty()) {
			weatherFamilySource = file;
			logger::info("[SceneSettings] Skipping weather families. Pack {}", plan.inactiveReason);
			return;
		}

		// Use the standard validation, type conversions and catalog limits. Parse each family once.
		FeatureSettingsCache cache;
		const auto parse = [&](const WeatherFamilies::Profile& profile) {
			std::vector<SettingEntry> profileEntries;
			const auto append = [&](const json& values, TimeOfDayPeriod period) {
				const auto first = profileEntries.size();
				for (const auto& [feature, doc] : plan.Documents(values)) {
					if (!ParseOverwriteFileEntries(doc, file, SceneType::TimeOfDay, true, profileEntries, &cache))
						throw std::invalid_argument("Invalid settings in " + feature + " weather profile");
				}
				if (profileEntries.size() - first != values.size())
					throw std::invalid_argument("One or more weather controls could not be resolved");
				for (auto i = first; i < profileEntries.size(); ++i) {
					auto& entry = profileEntries[i];
					if (!plan.controls.empty()) {
						const auto* setting = FindAllowedCatalogSetting(entry.featureShortName, entry.settingPath, entry.settingKey, true);
						if (!setting || ClampCatalogNumericValue(*setting, entry.value))
							throw std::invalid_argument("Invalid range for " + GetSettingLogName(entry.featureShortName, entry.settingPath, entry.settingKey));
					}
					entry.period = period;
				}
			};
			append(profile.base, TimeOfDayPeriod::Count);
			for (std::size_t i = 0; i < profile.periods.size(); ++i)
				append(profile.periods[i], kPeriods[i]);
			return profileEntries;
		};

		struct Pending
		{
			std::vector<SettingEntry> exterior, window;
		};
		std::vector<Pending> pending;
		for (const auto& family : plan.families) {
			auto& profiles = pending.emplace_back();
			profiles.exterior = parse(family.exterior);
			if (!family.window.base.is_null())
				profiles.window = parse(family.window);
		}

		// Only publish after the whole pack passes. Exact folders choose the mode and win per address.
		weatherFamilySource = file;
		std::size_t windows = 0;
		for (std::size_t i = 0; i < plan.families.size(); ++i) {
			const auto& family = plan.families[i];
			for (const auto& [id, peer] : family.targets) {
				auto& config = GetWeatherConfigMut(id);
				const auto& profileEntries = peer ? pending[i].window : pending[i].exterior;
				const bool periodic = peer ? family.window.periodic : family.exterior.periodic;
				if (!config.overwriteTimeOfDayEnabled)
					config.overwriteTimeOfDayEnabled = WeatherFamilies::InferPeriodMode(
						config.entries, EntrySource::Overwrite, TimeOfDayPeriod::Count)
					                                       .value_or(periodic);
				const auto addDefault = [&](const SettingEntry& entry) {
					if (!HasOverwriteEntryForPeriod(config.entries, entry))
						config.entries.push_back(entry);
				};
				for (const auto& entry : profileEntries) {
					addDefault(entry);
					// A flat family remains available under a user's or exact folder's period edits.
					if (!periodic) {
						auto copy = entry;
						for (auto period : kPeriods) {
							copy.period = period;
							addDefault(copy);
						}
					}
				}
				weatherFamilies.emplace(id, WeatherFamily{ family.name, peer, family.windowTransmission });
				windows += peer != 0;
			}
		}
		logger::info("[SceneSettings] Loaded {} weather families for {} exterior and {} window forms",
			plan.families.size(), weatherFamilies.size() - windows, windows);
	} catch (const std::exception& e) {
		logger::warn("[SceneSettings] Skipping Weather/Families.json. {}", e.what());
	}
}

std::string_view SceneSettingsManager::GetRoomProfileName(RE::FormID id) const
{
	if (const auto it = roomProfileNames.find(id); locationDataLoaded && it != roomProfileNames.end())
		return it->second;
	return {};
}

void SceneSettingsManager::LocationSceneConfig::RefreshLocationMode()
{
	RefreshTimeOfDayMode();
	if (!roomDefaults)
		return;
	// An older user document can predate the explicit timeline switch. Room
	// defaults are available in both modes, so the user's own entries decide.
	if (!userTimeOfDayEnabled.has_value())
		timeOfDayEnabled = WeatherFamilies::InferPeriodMode(entries, EntrySource::User, TimeOfDayPeriod::Count)
		                       .value_or(timeOfDayEnabled);
	if (!timeOfDayEnabled || roomPeriodsAdded)
		return;
	for (const auto& entry : *roomDefaults) {
		auto copy = entry;
		for (auto period : kPeriods) {
			copy.period = period;
			if (!HasOverwriteEntryForPeriod(entries, copy))
				entries.push_back(copy);
		}
	}
	roomPeriodsAdded = true;
}

void SceneSettingsManager::DiscoverRoomProfiles(const std::filesystem::path& file)
{
	json data;
	auto* handler = RE::TESDataHandler::GetSingleton();
	if (!handler || !ReadBoundedSceneJson(file, data)) {
		logger::warn("[SceneSettings] Cannot read Locations/Rooms.json");
		return;
	}
	try {
		const auto resolve = [handler](const std::string& key) -> RE::FormID {
			const auto [local, plugin] = Util::ParseSpid(key);
			if (!local || local > 0xFFFFFF || plugin.empty())
				throw std::invalid_argument("Invalid cell key " + key);
			const auto* mod = handler->LookupModByName(plugin);
			if (!mod || mod->compileIndex == 0xFF)
				return 0;
			if (mod->IsLight() && local > 0xFFF)
				throw std::invalid_argument("Out-of-range light plugin cell " + key);
			const auto* cell = handler->LookupForm<RE::TESObjectCELL>(local, plugin);
			// A location can cover an inn AND the surrounding exterior. Bind only to its actual room.
			if (!cell || !cell->IsInteriorCell() || cell->cellFlags.any(RE::TESObjectCELL::Flag::kUseSkyLighting)) {
				logger::warn("[SceneSettings] Skipping absent, exterior or sky-lit room '{}'", key);
				return 0;
			}
			return cell->GetFormID();
		};
		auto profiles = RoomProfiles::Compile(data, resolve);
		const auto [matched, skipped] = RoomProfiles::MatchNewCells(profiles, [handler](auto visit) {
			// Inspect the original file, not the last lighting patch. A mod
			// overriding a vanilla CELL must not reclassify the base game.
			constexpr std::array baseFiles{ "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm" };
			for (const auto* cell : SceneSettingsLocationTargets::GetInteriorCells(*handler)) {
				if (!cell || !cell->IsInteriorCell() || cell->IsDynamicForm() || cell->IsDeleted() ||
					cell->cellFlags.any(RE::TESObjectCELL::Flag::kUseSkyLighting))
					continue;
				const auto* origin = cell->GetFile(0);
				if (!origin || std::ranges::any_of(baseFiles, [&](auto name) { return Util::IEquals(origin->GetFilename(), name); }))
					continue;
				// A parent can be a city, a dungeon complex or a worldspace.
				// Only use tags from the cell's direct location.
				if (const auto* location = cell->GetLocation())
					visit(cell->GetFormID(), [location](const auto& key) { return location->HasKeywordString(key); });
			}
		});
		if (matched || skipped)
			logger::info("[SceneSettings] Matched {} new interior cells by location keywords, {} beyond the settings budget", matched, skipped);
		FeatureSettingsCache cache;
		std::vector<std::vector<SettingEntry>> pending;
		for (const auto& profile : profiles) {
			auto& roomEntries = pending.emplace_back();
			if (profile.cells.empty())
				continue;
			for (const auto& [feature, values] : profile.settings.items()) {
				auto document = values;
				document["_feature"] = feature;
				if (!ParseOverwriteFileEntries(document, file, SceneType::Location, true, roomEntries, &cache))
					throw std::invalid_argument("Invalid scene settings for " + feature + " in " + profile.name);
			}
			if (roomEntries.size() != profile.count)
				throw std::invalid_argument("Unresolved settings in " + profile.name);
			for (auto& entry : roomEntries) {
				const auto* setting = FindAllowedCatalogSetting(entry.featureShortName, entry.settingPath, entry.settingKey, true);
				if (!setting || ClampCatalogNumericValue(*setting, entry.value))
					throw std::invalid_argument("Out-of-range room setting " + GetSettingLogName(entry.featureShortName, entry.settingPath, entry.settingKey));
			}
		}

		// Reuse the existing cell layer so leaving a room restores the preceding grade, the user's
		// cell edits win, and the normal editor can show exactly which values were applied.
		roomProfileSource = file;
		for (size_t i = 0; i < profiles.size(); ++i) {
			const auto defaults = std::make_shared<const std::vector<SettingEntry>>(std::move(pending[i]));
			for (const auto id : profiles[i].cells) {
				auto& config = GetLocationConfigMut(LocationTargetType::Cell, Util::FormIdToSpid(id));
				if (config.name.empty())
					config.name = Util::GetFormDisplayName(id);
				if (!config.overwriteTimeOfDayEnabled.has_value())
					config.overwriteTimeOfDayEnabled = WeatherFamilies::InferPeriodMode(
						config.entries, EntrySource::Overwrite, TimeOfDayPeriod::Count)
					                                       .value_or(false);
				config.roomDefaults = defaults;
				for (const auto& entry : *defaults)
					if (!HasOverwriteEntryForPeriod(config.entries, entry))
						config.entries.push_back(entry);
				roomProfileNames.emplace(id, profiles[i].name);
			}
		}
		if (!roomProfileNames.empty())
			BumpEntryPresentationRevision();
		logger::info("[SceneSettings] Loaded {} room profiles for {} interior cells", profiles.size(), roomProfileNames.size());
	} catch (const std::exception& e) {
		logger::warn("[SceneSettings] Skipping Locations/Rooms.json. {}", e.what());
	}
}
