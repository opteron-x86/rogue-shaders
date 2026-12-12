#pragma once

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

/// Numeric profiles for explicit interior CELLs. Validate the entire document before changing
/// a location. A missing optional master is allowed, but cannot cause a match in another plugin.
namespace RoomProfiles
{
	using Json = nlohmann::json;
	using Id = std::uint32_t;

	struct Profile
	{
		std::string name;
		std::vector<Id> cells;
		Json settings;
		size_t count = 0;
	};

	inline size_t CountLeaves(const Json& data, unsigned depth = 0)
	{
		if (depth > 16 || !data.is_object() || data.empty())
			throw std::invalid_argument("Expected a nonempty settings group");
		size_t count = 0;
		for (const auto& [key, value] : data.items()) {
			if (key.empty() || key.front() == '_' || key.find('/') != std::string::npos)
				throw std::invalid_argument("Invalid room setting key " + key);
			if (value.is_object())
				count += CountLeaves(value, depth + 1);
			else if (depth && value.is_number() && std::isfinite(value.get<float>()))
				++count;
			else
				throw std::invalid_argument("Expected numeric room setting " + key);
		}
		return count;
	}

	template <class ResolveCell>
	std::vector<Profile> Compile(const Json& data, ResolveCell resolve)
	{
		if (!data.is_object() || data.size() != 2 || !data.at("version").is_number_integer() || data.at("version") != 1)
			throw std::invalid_argument("Unsupported room profile document");
		const auto& rows = data.at("profiles");
		if (!rows.is_object() || rows.empty() || rows.size() > 64)
			throw std::invalid_argument("Expected 1 to 64 room profiles");

		std::vector<Profile> result;
		std::set<Id> bound;
		std::set<std::string> declared;
		size_t expanded = 0;
		for (const auto& [name, row] : rows.items()) {
			if (name.empty() || name.size() > 128 || !row.is_object() || row.size() != 2)
				throw std::invalid_argument("Invalid room profile " + name);
			const auto& cells = row.at("cells");
			if (!cells.is_array() || cells.empty())
				throw std::invalid_argument("Missing cells in " + name);
			auto& profile = result.emplace_back();
			profile.name = name;
			profile.settings = row.at("settings");
			profile.count = CountLeaves(profile.settings);
			// A short list of settings shared by many cells can otherwise expand into millions of entries.
			if (profile.count > 64 || cells.size() > 4096 || (expanded += profile.count * cells.size()) > 32768)
				throw std::invalid_argument("Room profile exceeds the settings budget");
			for (const auto& cell : cells) {
				const auto key = cell.get<std::string>();
				if (key.empty() || !declared.insert(key).second)
					throw std::invalid_argument("Empty or duplicate cell " + key);
				if (const Id id = resolve(key)) {
					if (!bound.insert(id).second)
						throw std::invalid_argument("More than one profile for " + key);
					profile.cells.push_back(id);
				}
			}
		}
		return result;
	}
}
