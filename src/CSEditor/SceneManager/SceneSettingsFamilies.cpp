#include "SceneSettingsManager.h"

#include "SceneSettingsInternal.h"
#include "SceneSettingsOverwrites.h"
#include "Utils/Form.h"
#include "WeatherFamilies.h"

using namespace SceneSettingsInternal;
using namespace SceneSettingsOverwrites;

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
			std::vector<SettingEntry> entries;
			const auto append = [&](const json& values, TimeOfDayPeriod period) {
				const auto first = entries.size();
				for (const auto& [feature, doc] : plan.Documents(values)) {
					if (!ParseOverwriteFileEntries(doc, file, SceneType::TimeOfDay, true, entries, &cache))
						throw std::invalid_argument("Invalid settings in " + feature + " weather profile");
				}
				if (entries.size() - first != values.size())
					throw std::invalid_argument("One or more weather controls could not be resolved");
				for (auto i = first; i < entries.size(); ++i) {
					auto& entry = entries[i];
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
			return entries;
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
				const auto& entries = peer ? pending[i].window : pending[i].exterior;
				const bool periodic = peer ? family.window.periodic : family.exterior.periodic;
				if (!config.overwriteTimeOfDayEnabled)
					config.overwriteTimeOfDayEnabled = WeatherFamilies::InferPeriodMode(
						config.entries, EntrySource::Overwrite, TimeOfDayPeriod::Count)
					                                       .value_or(periodic);
				const auto addDefault = [&](const SettingEntry& entry) {
					if (!HasOverwriteEntryForPeriod(config.entries, entry))
						config.entries.push_back(entry);
				};
				for (const auto& entry : entries) {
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
				weatherFamilies.emplace(id, WeatherFamily{ family.name, peer });
				windows += peer != 0;
			}
		}
		logger::info("[SceneSettings] Loaded {} weather families for {} exterior and {} window forms",
			plan.families.size(), weatherFamilies.size() - windows, windows);
	} catch (const std::exception& e) {
		logger::warn("[SceneSettings] Skipping Weather/Families.json. {}", e.what());
	}
}
