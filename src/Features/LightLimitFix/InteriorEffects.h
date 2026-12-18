#pragma once

#include "../../Utils/AssetPath.h"

#include <cstdint>
#include <string_view>

namespace LLFInteriorEffects
{
	using AssetPath::PathEquals;

	// Match the originating plugin, local ID and model for stock and Embers XD fires.
	constexpr bool FireModel(std::string_view plugin, uint32_t localID, std::string_view model)
	{
		if (PathEquals(plugin, "skyrim.esm")) {
			if (localID == 0x35F49)
				return PathEquals(model, "clutter/woodfires/campfire01burning.nif");
			switch (localID) {
			case 0x33DA4:
			case 0x106112:
				return PathEquals(model, "effects/fxfirewithembers01.nif");
			case 0xCD823:
				return PathEquals(model, "effects/fxfirewithembers01_lite.nif");
			case 0xCD824:
				return PathEquals(model, "effects/fxfirewithembers01_cheap.nif");
			case 0x33DA9:
				return PathEquals(model, "effects/fxfirewithembers02.nif");
			case 0x4318B:
				return PathEquals(model, "effects/fxfirewithemberslogs01.nif");
			case 0x35F4A:
				return PathEquals(model, "clutter/woodfires/fireplacewood01burning.nif");
			default:
				return false;
			}
		}
		if (!PathEquals(plugin, "embers xd.esp"))
			return false;
		if (localID == 0x135210)
			return PathEquals(model, "effects/fxfirepit01.nif");
		switch (localID) {
		case 0x19F741:
			return PathEquals(model, "effects/fxfirewithembers01_brazier.nif");
		case 0x17C026:
			return PathEquals(model, "effects/fxfirewithembers02.nif");
		case 0x6A956:
			return PathEquals(model, "effects/fxfirewithembers04.nif");
		case 0x19F73F:
			return PathEquals(model, "effects/fxfirewithembers05.nif");
		case 0x982A3:
			return PathEquals(model, "effects/fxfirewithemberslogs02.nif");
		case 0xC5BB1:
			return PathEquals(model, "effects/fxfirewithemberslogs03.nif");
		case 0xE92FF:
			return PathEquals(model, "effects/fxfirewithemberslogs04.nif");
		default:
			return false;
		}
	}
}
