#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

/// Numeric profiles for explicit interior CELLs and opt-in matches on new interior locations.
/// Validate the entire document before changing a location.
namespace RoomProfiles
{
	using Json = nlohmann::json;
	using Id = std::uint32_t;
	inline constexpr size_t MaxEntries = 32768;
	inline constexpr size_t MaxCells = 4096;

	struct Profile
	{
		std::string name;
		std::vector<Id> cells;
		Json settings;
		size_t count = 0;
		std::vector<std::string> newCellKeywords;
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
			if (name.empty() || name.size() > 128 || !row.is_object() || row.size() != (row.contains("newCellKeywords") ? 3u : 2u))
				throw std::invalid_argument("Invalid room profile " + name);
			const auto& cells = row.at("cells");
			if (!cells.is_array() || cells.empty())
				throw std::invalid_argument("Missing cells in " + name);
			auto& profile = result.emplace_back();
			profile.name = name;
			profile.settings = row.at("settings");
			profile.count = CountLeaves(profile.settings);
			// A short list of settings shared by many cells can otherwise expand into millions of entries.
			if (profile.count > 64 || cells.size() > MaxCells || (expanded += profile.count * cells.size()) > MaxEntries)
				throw std::invalid_argument("Room profile exceeds the settings budget");
			if (const auto ks = row.find("newCellKeywords"); ks != row.end()) {
				if (!ks->is_array() || ks->empty() || ks->size() > 8)
					throw std::invalid_argument("Expected 1 to 8 location keywords in " + name);
				for (const auto& k : *ks) {
					const auto& key = k.get_ref<const std::string&>();
					if (key.empty() || key.size() > 128 || key.find_first_of(" \t\r\n") != key.npos || key.find('\0') != key.npos ||
						std::ranges::find(profile.newCellKeywords, key) != profile.newCellKeywords.end())
						throw std::invalid_argument("Invalid or duplicate location keyword in " + name);
					profile.newCellKeywords.push_back(key);
				}
			}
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

	struct MatchCounts
	{
		size_t matched = 0;
		size_t skipped = 0;
	};

	// Run once when a pack loads. A specific match beats a broad one.
	// Equally specific matches keep the general indoor grade. Never
	// displace a named cell or exceed the explicit profile memory budget.
	template <class VisitCells>
	MatchCounts MatchNewCells(std::vector<Profile>& profiles, VisitCells visitCells)
	{
		if (std::ranges::none_of(profiles, [](const auto& p) { return !p.newCellKeywords.empty(); }))
			return {};
		std::set<Id> bound;
		size_t entries = 0;
		for (const auto& p : profiles) {
			bound.insert(p.cells.begin(), p.cells.end());
			entries += p.count * p.cells.size();
		}
		MatchCounts counts;
		visitCells([&](Id id, auto hasKeyword) {
			if (!id || bound.contains(id))
				return;
			Profile* chosen = nullptr;
			size_t specificity = 0;
			for (auto& p : profiles) {
				const auto& filter = p.newCellKeywords;
				if (filter.empty() || filter.size() < specificity || !std::ranges::all_of(filter, hasKeyword))
					continue;
				chosen = filter.size() > specificity ? &p : nullptr;
				specificity = filter.size();
			}
			if (!chosen)
				return;
			if (chosen->cells.size() >= MaxCells || entries + chosen->count > MaxEntries) {
				++counts.skipped;
				return;
			}
			bound.insert(id);
			entries += chosen->count;
			chosen->cells.push_back(id);
			++counts.matched;
		});
		return counts;
	}
}
