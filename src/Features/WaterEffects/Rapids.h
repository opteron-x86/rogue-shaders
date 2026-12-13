#pragma once

#include "../../Utils/AssetPath.h"

namespace WaterEffectsSim
{
	// The whitewater atlas also appears in waterfalls, splashes and
	// rock meshes. Only mark the scrolling sheets on the open river.
	constexpr bool RiverSheet(std::string_view parent, std::string_view shape, std::string_view texture)
	{
		using AssetPath::PathEquals;
		return PathEquals(texture, "textures/effects/fxwhitewater01.dds") &&
		       ((PathEquals(parent, "fxrapidsbig01") && (PathEquals(shape, "bigwhitewater01") || PathEquals(shape, "bigwhitewater03"))) ||
				   (PathEquals(parent, "fxrapids") && (PathEquals(shape, "plane07") || PathEquals(shape, "plane08"))) ||
				   (PathEquals(parent, "fxrapids02") && (PathEquals(shape, "plane10") || PathEquals(shape, "plane11"))));
	}
}
