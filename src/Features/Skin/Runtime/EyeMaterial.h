#pragma once

#include "Utils/AssetPath.h"

namespace SkinSurfaces
{
	// Vanilla FaceGen usually puts the cornea on an environment-mapped shape.
	// Orc teeth use that technique too. Require both the shape and its diffuse.
	constexpr bool MatchesEyeMaterial(std::string_view a_shape, std::string_view a_diffuse)
	{
		using AssetPath::PathEquals;
		if (!PathEquals(a_shape.substr(0, 8), "maleeyes") &&
			!PathEquals(a_shape.substr(0, 10), "femaleeyes") &&
			!PathEquals(a_shape, "childeyes"))
			return false;
		constexpr std::string_view folder = "textures/actors/character/eyes/";
		if (!PathEquals(a_diffuse.substr(0, folder.size()), folder))
			return false;
		a_diffuse.remove_prefix(folder.size());
		return a_diffuse.size() > 7 && PathEquals(a_diffuse.substr(0, 3), "eye") &&
		       a_diffuse.find_first_of("\\/") == std::string_view::npos &&
		       PathEquals(a_diffuse.substr(a_diffuse.size() - 4), ".dds");
	}
}
