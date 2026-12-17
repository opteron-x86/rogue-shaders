#include "SceneSettingsManager.h"

#include "Features/PhysicalSky/Aerosol.h"
#include "RoomProfiles.h"
#include "SceneSettingsInternal.h"
#include "SceneSettingsLocationTargets.h"
#include "SceneSettingsOverwrites.h"
#include "Utils/FeatureSettingsMigration.h"
#include "Utils/Form.h"
#include "Utils/Format.h"
#include "WeatherFamilies.h"

using namespace SceneSettingsInternal;
using namespace SceneSettingsOverwrites;

namespace
{
	WeatherFamilies::AerosolOptics EvaluateAerosol(const WeatherFamilies::AerosolSpec& spec)
	{
		// Compile canonicalizes continental_clean and maritime_clean before calling us.
		const auto type = spec.type == "maritime" ? Aerosol::Type::Maritime :
		                  spec.type == "urban"    ? Aerosol::Type::Urban :
		                  spec.type == "desert"   ? Aerosol::Type::Desert :
		                                            Aerosol::Type::Continental;
		const auto optics = Aerosol::Evaluate(type, spec.loading, spec.humidity);
		return { { optics.scatter.x, optics.scatter.y, optics.scatter.z },
			{ optics.absorption.x, optics.absorption.y, optics.absorption.z }, optics.phaseG };
	}

	// Match ParseOverwriteFileEntries, including retired features now nested under a parent group.
	WeatherFamilies::Address NormalizeWeatherAddress(const WeatherFamilies::Address& source)
	{
		const auto* merge = Util::Settings::FindFeatureMerge(source.front());
		if (!merge)
			return source;
		WeatherFamilies::Address address{ merge->parentName };
		if (merge->group)
			address.emplace_back(merge->group);
		if (source.size() > 1) {
			const auto key = merge->TargetKey(source.back());
			WeatherFamilies::Check(source.size() == 2 && !key.empty(), "Invalid legacy weather control for " + source.front());
			address.emplace_back(key);
		}
		return address;
	}
}

const SceneSettingsManager::FallbackProfile* SceneSettingsManager::FindFallback(std::uint8_t flags) const
{
	if (activeWeatherPlan) {
		if (const auto kind = WeatherFamilies::ClassifyWeatherFlags(flags)) {
			const auto& name = activeWeatherPlan->plan.fallbacks[static_cast<std::size_t>(*kind)];
			const auto it = activeWeatherPlan->fallbacks.find(name);
			if (it != activeWeatherPlan->fallbacks.end())
				return &it->second;
		}
	}
	return nullptr;
}

const SceneSettingsManager::WeatherFamily* SceneSettingsManager::FindWeatherFamily(RE::FormID id) const
{
	if (const auto it = weatherFamilies.find(id); it != weatherFamilies.end())
		return &it->second;
	if (id && activeWeatherPlan && !activeWeatherPlan->fallbacks.empty())
		if (const auto* weather = RE::TESForm::LookupByID<RE::TESWeather>(id))
			if (const auto* profile = FindFallback(weather->data.flags.underlying()))
				return &profile->family;
	return nullptr;
}

std::optional<std::array<float, 3>> SceneSettingsManager::GetWindowTransmission(RE::FormID id) const
{
	// Called from WeatherContext::Get itself, including for a retained exterior weather indoors.
	if (const auto* family = FindWeatherFamily(id))
		return family->windowTransmission;
	return std::nullopt;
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
		const auto resolve = [handler, &isLoaded]<class Form>(const std::string& key, const char* kind) -> RE::FormID {
			const auto [local, plugin] = Util::ParseSpid(key);
			WeatherFamilies::Check(local && local <= 0xFFFFFF && !plugin.empty(), std::format("Invalid {} key {}", kind, key));
			if (!isLoaded(plugin))
				return 0;
			if (handler->LookupModByName(plugin)->IsLight() && local > 0xFFF)
				throw std::invalid_argument(std::format("Out-of-range light plugin {} {}", kind, key));
			if (const auto* form = handler->LookupForm<Form>(local, plugin))
				return form->GetFormID();
			logger::warn("[SceneSettings] Weather family {} '{}' is missing or has the wrong type", kind, key);
			return 0;
		};
		const auto resolveWeather = [&](const std::string& key) { return resolve.operator()<RE::TESWeather>(key, "weather"); };
		const auto resolveRegion = [&](const std::string& key) { return resolve.operator()<RE::TESRegion>(key, "region"); };
		auto plan = WeatherFamilies::Compile(data, kPeriodNames, isLoaded, resolveWeather, resolveRegion, EvaluateAerosol);
		if (!plan.inactiveReason.empty()) {
			weatherFamilySource = file;
			logger::info("[SceneSettings] Skipping weather families. Pack {}", plan.inactiveReason);
			return;
		}

		// Use the standard validation, type conversions and catalog limits. Parse each family once.
		FeatureSettingsCache cache;
		std::set<std::string> unavailableFeatures, unavailableControls;
		const auto loadedFeature = [&](const std::string& name) {
			const auto* merge = Util::Settings::FindFeatureMerge(name);
			auto* feature = Feature::FindFeatureByShortName(merge ? merge->parentName : name);
			if (!feature && unavailableFeatures.insert(name).second)
				logger::info("[SceneSettings] Skipping weather controls for unloaded feature '{}'", name);
			return feature;
		};

		// A loaded feature can omit a known sub-setting from its current serialization. Only
		// discount such controls after checking the catalog, so a typo still rejects the pack.
		std::map<WeatherFamilies::Address, WeatherFamilies::Address> addresses;
		std::set<WeatherFamilies::Address> unique;
		for (const auto& [key, source] : plan.controls) {
			auto* feature = loadedFeature(source.front());
			if (!feature)
				continue;
			auto address = NormalizeWeatherAddress(source);
			WeatherFamilies::Check(unique.insert(address).second, "Duplicate normalized weather control " + key);
			const std::vector<std::string> path(address.begin() + 1, address.end() - 1);
			const auto* setting = FindAllowedCatalogSetting(address.front(), path, address.back(), true);
			WeatherFamilies::Check(setting && IsCatalogSettingAllowedForSceneType(SceneType::TimeOfDay, *setting),
				"Invalid weather control " + GetSettingLogName(address.front(), path, address.back()));
			json current;
			if (!GetFeatureSettingValueForValidation(*feature, address.front(), *setting, &cache, current)) {
				logger::info("[SceneSettings] Skipping unavailable weather control '{}'", key);
				unavailableControls.insert(key);
				continue;
			}
			addresses.emplace(source, std::move(address));
		}

		const auto parse = [&](const WeatherFamilies::Profile& profile) {
			std::vector<SettingEntry> profileEntries;
			const auto append = [&](const json& values, TimeOfDayPeriod period) {
				const auto first = profileEntries.size();
				json filtered;
				if (!unavailableControls.empty()) {
					filtered = values;
					for (const auto& key : unavailableControls)
						filtered.erase(key);
				}
				const auto& available = unavailableControls.empty() ? values : filtered;
				auto expected = available.size();
				for (const auto& [feature, doc] : plan.Documents(available)) {
					if (!loadedFeature(feature)) {
						// Count scalar leaves, including all six OPAC components and phase.
						CollectOverwriteEntries(doc, {}, [&](const auto&, const auto&, const auto&) { --expected; });
						continue;
					}
					if (!ParseOverwriteFileEntries(doc, file, SceneType::TimeOfDay, true, profileEntries, &cache))
						throw std::invalid_argument("Invalid settings in " + feature + " weather profile");
				}
				if (profileEntries.size() - first != expected)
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

		// Keep the compiled lookups, dropping the source profiles and JSON after validation.
		std::optional<WeatherRuntime> runtime;
		if (data.at("version") == 3) {
			auto& live = runtime.emplace();
			live.plan.channels = std::move(plan.channels);
			std::set<WeatherFamilies::Address> prefixes;
			for (auto& [name, channel] : live.plan.channels) {
				for (auto& prefix : channel.prefixes) {
					prefix = NormalizeWeatherAddress(prefix);
					WeatherFamilies::Check(prefixes.insert(prefix).second, "Duplicate normalized channel prefix in " + name);
				}
			}
			for (const auto& [source, channel] : plan.addressChannels)
				if (const auto it = addresses.find(source); it != addresses.end())
					live.plan.addressChannels.emplace(it->second, channel);

			// Prefixes also cover exact seeds and future user edits outside the family's controls.
			// Channel nodes stay at stable addresses when the completed plan moves into place.
			if (!live.plan.channels.empty()) {
				for (const auto& setting : SceneSettingsCatalog::GetSettings()) {
					if (!IsCatalogSettingAllowedForSceneType(SceneType::TimeOfDay, setting))
						continue;
					auto path = SplitCatalogPath(setting.settingPath);
					WeatherFamilies::Address parts{ std::string(setting.featureShortName) };
					parts.insert(parts.end(), path.begin(), path.end());
					parts.emplace_back(setting.settingKey);
					if (auto name = WeatherFamilies::ResolveChannelForAddress(live.plan, parts)) {
						SettingAddress address{ parts.front(), std::move(path), parts.back() };
						live.channelsByAddress.emplace(std::move(address), &live.plan.channels.at(std::string(*name)));
					}
				}
			}

			live.plan.fallbacks = std::move(plan.fallbacks);
			for (std::size_t i = 0; i < plan.families.size(); ++i) {
				const auto& family = plan.families[i];
				if (std::ranges::find(live.plan.fallbacks, family.name) == live.plan.fallbacks.end())
					continue;
				auto& profile = live.fallbacks[family.name];
				profile.family = { family.name, 0, family.windowTransmission, family.severity, family.exterior.periodic };
				CollectPeriodValueGroups(pending[i].exterior, family.exterior.periodic, SceneType::TimeOfDay, profile.values);
			}

			const auto modifierFor = [&](const WeatherFamilies::Address& address) -> WeatherModifier& {
				auto& mod = live.modifiers[{ address.front(), { address.begin() + 1, address.end() - 1 }, address.back() }];
				mod.nonNegative |= WeatherFamilies::detail::IsAerosolCoefficient(address);
				return mod;
			};
			for (const auto& biome : plan.biomes) {
				for (const auto id : biome.regions)
					live.regionToBiomeIndex.emplace(id, live.plan.biomes.size());
				auto& compiled = live.plan.biomes.emplace_back();
				compiled.name = biome.name;
				for (const auto& [source, mod] : biome.addressMods) {
					if (const auto it = addresses.find(source); it != addresses.end()) {
						compiled.addressMods.emplace(it->second, mod);
						modifierFor(it->second);
					}
				}
			}
			auto& altitude = live.plan.altitude;
			altitude.seaLevel = plan.altitude.seaLevel;
			altitude.range = plan.altitude.range;
			altitude.deadband = plan.altitude.deadband;
			for (const auto& [source, mod] : plan.altitude.addressMods) {
				if (const auto it = addresses.find(source); it != addresses.end()) {
					modifierFor(it->second).top = mod;
					altitude.enabled = plan.altitude.enabled;
				}
			}
		}

		// Only publish after the whole pack passes. Exact folders take priority over family values.
		weatherFamilySource = file;
		activeWeatherPlan = std::move(runtime);
		std::size_t windows = 0;
		for (std::size_t i = 0; i < plan.families.size(); ++i) {
			const auto& family = plan.families[i];
			for (const auto& [id, peer] : family.targets) {
				auto& config = GetWeatherConfigMut(id);
				const auto& profileEntries = peer ? pending[i].window : pending[i].exterior;
				const bool periodic = peer ? family.window.periodic : family.exterior.periodic;
				config.overwriteTimeOfDayEnabled = WeatherFamilies::FamilyPeriodMode(
					config.entries, config.overwriteTimeOfDayEnabled, periodic, activeWeatherPlan.has_value(), pinnedWeatherModes.contains(id));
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
				weatherFamilies.emplace(id, WeatherFamily{ family.name, peer, family.windowTransmission, family.severity, periodic });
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
