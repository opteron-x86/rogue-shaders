#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

/// Compile the optional pack file once, before publishing any of its entries to Scene Manager.
/// Kept independent of Skyrim so the shipped manifest and failure cases can run in host tests.
namespace WeatherFamilies
{
	using Json = nlohmann::json;
	using Id = std::uint32_t;

	/// Infer the mode for just one source, ignoring the defaults and edits from other layers.
	template <class Entries, class Source, class Period>
	std::optional<bool> InferPeriodMode(const Entries& entries, Source source, Period flat)
	{
		bool found = false;
		for (const auto& entry : entries) {
			if (entry.source != source)
				continue;
			if (entry.period == flat)
				return false;
			found = true;
		}
		return found ? std::optional{ true } : std::nullopt;
	}

	struct Profile
	{
		Json base;
		std::vector<Json> periods;
		bool periodic = false;
	};

	struct Target
	{
		Id weather;
		Id exteriorPeer;  // Nonzero only for a window weather.
	};

	struct Family
	{
		std::string name;
		Profile exterior;
		Profile window;
		std::optional<std::array<float, 3>> windowTransmission;
		std::vector<Target> targets;
	};

	struct Plan
	{
		// Version 1 maps every key to a single group. Version 2 gives each
		// slider a short name and a full catalog address, including the leaf.
		std::string feature;
		std::vector<std::string> path;
		std::map<std::string, std::vector<std::string>> controls;
		std::vector<Family> families;
		std::string inactiveReason;

		std::map<std::string, Json> Documents(const Json& values) const
		{
			std::map<std::string, Json> documents;
			for (const auto& [key, value] : values.items()) {
				const auto& address = controls.empty() ? path : controls.at(key);
				const auto& owner = controls.empty() ? feature : address.front();
				auto& document = documents[owner];
				document["_feature"] = owner;
				auto* setting = &document;
				for (std::size_t i = controls.empty() ? 0 : 1; i < address.size(); ++i)
					setting = &(*setting)[address[i]];
				if (controls.empty())
					(*setting)[key] = value;
				else
					*setting = value;
			}
			return documents;
		}
	};

	inline void Check(bool condition, const std::string& message)
	{
		if (!condition)
			throw std::invalid_argument(message);
	}

	template <class PeriodNames>
	Profile ReadProfile(const Json& data, const PeriodNames& names, const Plan& plan)
	{
		Check(data.is_object() && data.contains("base"), "Expected a base setting group");
		for (const auto& [period, settings] : data.items()) {
			Check(period == "base" || std::find(names.begin(), names.end(), period) != names.end(), "Unknown period " + period);
			Check(settings.is_object() && !settings.empty(), "Expected settings for " + period);
			for (const auto& [key, value] : settings.items()) {
				Check(plan.controls.empty() || plan.controls.contains(key), "Unknown weather control " + key);
				Check(plan.controls.empty() || data.at("base").contains(key), "Missing base value for " + key);
				Check(!key.empty() && key.front() != '_' && value.is_number() && std::isfinite(value.get<float>()),
					"Expected a finite numeric value for " + key);
			}
		}

		Profile result;
		result.base = data.at("base");
		result.periodic = data.size() > 1;
		if (result.periodic) {
			for (const auto& name : names) {
				Json values = result.base;
				if (auto period = data.find(name); period != data.end())
					values.update(*period);
				result.periods.push_back(std::move(values));
			}
		}
		return result;
	}

	/// A missing optional window plugin resolves to zero. Never infer an ID from a name or a flag.
	template <class PeriodNames, class IsLoaded, class ResolveWeather>
	Plan Compile(const Json& data, const PeriodNames& names, IsLoaded isLoaded, ResolveWeather resolveWeather)
	{
		const auto& version = data.at("version");
		Check(version.is_number_integer() && (version == 1 || version == 2), "Unsupported weather family version");
		Plan plan;
		for (const auto& [key, value] : data.items())
			Check(key == "version" || key == "requires" || key == "excludes" || key == "families" ||
					  (version == 1 ? key == "feature" || key == "path" : key == "controls"),
				"Unknown manifest key " + key);
		for (const std::string key : { "requires", "excludes" }) {
			if (!data.contains(key))
				continue;
			Check(data.at(key).is_array(), "Expected a plugin array for " + key);
			for (const auto& plugin : data.at(key)) {
				const auto name = plugin.get<std::string>();
				Check(!name.empty(), "Empty plugin name");
				if (isLoaded(name) != (key == "requires")) {
					plan.inactiveReason = key + " " + name;
					return plan;
				}
			}
		}
		if (version == 1) {
			plan.feature = data.at("feature").get<std::string>();
			plan.path = data.at("path").get<std::vector<std::string>>();
			Check(!plan.feature.empty() && plan.path.size() <= 16, "Invalid setting address");
			for (const auto& component : plan.path)
				Check(!component.empty() && component.front() != '_', "Invalid setting path");
		} else {
			const auto& controls = data.at("controls");
			Check(controls.is_object() && !controls.empty(), "Expected named weather controls");
			std::set<std::vector<std::string>> addresses;
			for (const auto& [key, parts] : controls.items()) {
				Check(!key.empty() && key.front() != '_' && parts.is_array() && parts.size() >= 2 && parts.size() <= 18,
					"Invalid address for " + key);
				auto address = parts.get<std::vector<std::string>>();
				for (const auto& part : address)
					Check(!part.empty() && part.front() != '_' && part.find('/') == std::string::npos, "Invalid path for " + key);
				Check(addresses.insert(address).second, "Duplicate address for " + key);
				plan.controls.emplace(key, std::move(address));
			}
			// A scalar cannot be a parent. Sorted addresses put each prefix next to its first child.
			const std::vector<std::string>* previous = nullptr;
			for (const auto& address : addresses) {
				Check(!previous || previous->size() >= address.size() ||
						  !std::equal(previous->begin(), previous->end(), address.begin()),
					"Overlapping weather controls");
				previous = &address;
			}
		}
		const auto& groups = data.at("families");
		Check(groups.is_object() && !groups.empty(), "Expected weather families");
		std::set<Id> assigned;
		for (const auto& [name, group] : groups.items()) {
			Check(!name.empty() && group.is_object(), "Invalid weather family");
			for (const auto& [key, value] : group.items())
				Check(key == "forms" || key == "exterior" || key == "window" ||
						  (version == 2 && key == "windowTransmission"),
					"Unknown family key " + key);
			Family family;
			family.name = name;
			if (auto transmission = group.find("windowTransmission"); transmission != group.end()) {
				Check(transmission->is_array() && transmission->size() == 3, "Expected an RGB triplet in " + name);
				for (const auto& c : *transmission)
					Check(c.is_number() && c >= 0.f && c <= 2.f, "Invalid window transmission in " + name);
				family.windowTransmission = transmission->get<std::array<float, 3>>();
			}
			family.exterior = ReadProfile(group.at("exterior"), names, plan);
			if (group.contains("window"))
				family.window = ReadProfile(group.at("window"), names, plan);
			const auto& forms = group.at("forms");
			Check(forms.is_object() && !forms.empty(), "Expected weather forms in " + name);
			for (const auto& [key, peer] : forms.items()) {
				const Id exterior = resolveWeather(key);
				if (exterior) {
					Check(assigned.insert(exterior).second, "Duplicate weather " + key);
					family.targets.push_back({ exterior, 0 });
				}
				if (peer.is_null())
					continue;
				Check(group.contains("window") && peer.is_string(), "Expected a window profile and form for " + key);
				const auto windowKey = peer.get<std::string>();
				const Id window = resolveWeather(windowKey);
				if (exterior && window) {
					Check(assigned.insert(window).second, "Duplicate weather " + windowKey);
					family.targets.push_back({ window, exterior });
				}
			}
			if (!family.targets.empty())
				plan.families.push_back(std::move(family));
		}
		return plan;
	}
}
