#pragma once

#include "Utils/AssetPath.h"

#include <string_view>

namespace Effects11Util
{
	/** @brief ENB treats /enbseries/ as a preset-relative resource prefix.
	 *  A leading slash would otherwise resolve to the drive root under Windows. */
	constexpr std::string_view TextureName(std::string_view name)
	{
		for (std::string_view prefix : { "/enbseries/", "./enbseries/", "enbseries/" }) {
			if (AssetPath::PathEquals(name.substr(0, prefix.size()), prefix)) {
				const auto relative = name.substr(prefix.size());
				if (!relative.empty() && relative.front() != '/' && relative.front() != '\\' && relative.find(':') == std::string_view::npos)
					return relative;
			}
		}
		return name;
	}
}
