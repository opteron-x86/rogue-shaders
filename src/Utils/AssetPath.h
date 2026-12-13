#pragma once

#include <cstddef>
#include <string_view>

namespace AssetPath
{
	// Paths come from a BSFixedString or a TESModel. Avoid allocations in the draw hook.
	constexpr bool PathEquals(std::string_view a_path, std::string_view a_lower)
	{
		if (a_path.size() != a_lower.size())
			return false;
		for (std::size_t i = 0; i < a_path.size(); ++i) {
			char c = a_path[i];
			if (c == '\\')
				c = '/';
			else if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
			if (c != a_lower[i])
				return false;
		}
		return true;
	}
}
