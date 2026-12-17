#pragma once

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace BaselineSlotOrder
{
	/** @brief Slot names ignore surrounding whitespace and ASCII case. Pack ids stay exact. */
	inline std::string NormalizeSlot(std::string_view value)
	{
		constexpr std::string_view whitespace = " \t\r\n\f\v";
		const auto first = value.find_first_not_of(whitespace);
		if (first == std::string_view::npos)
			return {};
		std::string slot(value.substr(first, value.find_last_not_of(whitespace) - first + 1));
		for (char& c : slot)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c + ('a' - 'A'));
		return slot;
	}

	/** @brief Keep the last occurrence of each id and non-empty slot, preserving order within each group. */
	template <class SlotLookup>
	void NormalizeBaselineSlotOrder(std::vector<std::string>& enabled, SlotLookup&& slotOf)
	{
		if (enabled.size() < 2)
			return;

		std::unordered_set<std::string_view> ids;
		std::unordered_set<std::string> slots;
		std::vector<std::string> stackable, slotted;
		for (auto it = enabled.rbegin(); it != enabled.rend(); ++it) {
			if (!ids.insert(*it).second)
				continue;
			const auto slot = NormalizeSlot(slotOf(*it));
			if (slot.empty())
				stackable.push_back(*it);
			else if (slots.insert(slot).second)
				slotted.push_back(*it);
		}
		enabled.assign(stackable.rbegin(), stackable.rend());
		enabled.insert(enabled.end(), slotted.rbegin(), slotted.rend());
	}

	/** @brief Appending first makes the selected pack win both id and slot conflicts during normalization. */
	template <class SlotLookup>
	void EnableBaselineWithSlot(std::vector<std::string>& enabled, std::string_view packId, SlotLookup&& slotOf)
	{
		enabled.push_back(std::string(packId));
		NormalizeBaselineSlotOrder(enabled, slotOf);
	}
}
