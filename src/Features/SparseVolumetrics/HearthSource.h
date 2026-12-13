#pragma once

#include "../LightLimitFix/InteriorEffects.h"

#include <cstdint>
#include <string_view>

namespace HearthSource
{
	enum class Layer
	{
		Other,
		Flame,
		Smoke
	};

	// The vanilla lite model uses a palette-mapped tile for its only
	// flame. The same tile is also used for unrelated heat distortion.
	constexpr bool LiteFlame(std::string_view texture, std::string_view parent, std::string_view shape, std::string_view palette)
	{
		using LLFInteriorEffects::PathEquals;
		return PathEquals(texture, "textures/effects/vaportile01.dds") &&
		       PathEquals(parent, "flames02grant07") && PathEquals(shape, "flames02grant07:0") &&
		       PathEquals(palette, "textures/effects/gradients/gradflame01.dds");
	}

	// Called only for a depth-tested effect. Require the particle system's
	// actual emitter name as well as its sprite. Some stock fires use
	// textured triangles and a separate distortion draw on the same node.
	constexpr Layer Classify(std::string_view texture, std::string_view parent,
		std::string_view name, bool particles)
	{
		using LLFInteriorEffects::PathEquals;
		if (particles) {
			if (PathEquals(texture, "textures/embershd/mx_fireatlas02.dds")) {
				for (auto stem : { "fxfirewithembers:1", "fxfirewithembers:2", "fxfirewithembers:3", "fxfirewithembers:4" }) {
					if (!PathEquals(parent, stem))
						continue;
					if (PathEquals(name, stem) || (!name.empty() && (name[0] == 'p' || name[0] == 'P') && PathEquals(name.substr(1), stem)))
						return Layer::Flame;
					// Logs04 has a second copy of the :2 system under :3.
					if (PathEquals(parent, "fxfirewithembers:3") && PathEquals(name, "pfxfirewithembers:2"))
						return Layer::Flame;
				}
			}
			if (PathEquals(texture, "textures/embershd/mx_fireatlas02sm.dds") &&
				PathEquals(parent, "fxfirewithemberssmall:1") && PathEquals(name, "pfxfirewithemberssmall:1"))
				return Layer::Flame;
			if (PathEquals(texture, "textures/embershd/mx_smoke02.dds") &&
				((PathEquals(parent, "smoke02") && PathEquals(name, "smoke")) ||
					(PathEquals(parent, "smokesm01") && PathEquals(name, "smokesm")) ||
					(PathEquals(parent, "smoke01") && PathEquals(name, "smoke01"))))
				return Layer::Smoke;
			if (PathEquals(texture, "textures/effects/fxfireatlas02.dds") &&
				((PathEquals(parent, "flamessmall01-emitter") && PathEquals(name, "flamessmall01")) ||
					(PathEquals(parent, "flamessmall03-emitter") && PathEquals(name, "flamessmall03"))))
				return Layer::Flame;
			if (PathEquals(texture, "textures/effects/fxfirecolumnanimloop.dds") &&
				PathEquals(parent, "firearticles-emitter") && PathEquals(name, "firearticles"))
				return Layer::Flame;
			if (PathEquals(texture, "textures/effects/smokeparticles01.dds") &&
				((PathEquals(parent, "smoke-emitter") && PathEquals(name, "smoke")) ||
					(PathEquals(parent, "smoke01-emitter") && PathEquals(name, "smoke01")) ||
					(PathEquals(parent, "smoke02-emitter") && PathEquals(name, "smoke02"))))
				return Layer::Smoke;
		} else if (PathEquals(texture, "textures/effects/fxfireatlas04.dds")) {
			for (std::string_view stem : { "l2_flames02grant", "l2_flames02grant07", "flames02grant03", "flames02grant04", "flames02grant05", "flames" }) {
				if (PathEquals(parent, stem) && name.size() == stem.size() + 2 && PathEquals(name.substr(0, stem.size()), stem) &&
					(name.ends_with(":0") || name.ends_with(":1")))
					return Layer::Flame;
			}
		}
		return Layer::Other;
	}

	// A reference may have many flame systems, smoke and sparks. One
	// dispatch owns all matched draws on precisely one loaded scene root.
	struct Key
	{
		uint32_t reference;
		uint32_t base;
		uintptr_t root;
		bool operator==(const Key&) const = default;
	};

	struct Dimensions
	{
		float radius;
		float height;
		float z;

		// Keep the largest world-space footprint we budgeted for a 3x
		// log pile. A smaller fire can be scaled further and still fit.
		constexpr bool Fits(float scale) const
		{
			return scale >= 0.25f && radius * scale <= 75.f && height * scale <= 219.f;
		}
	};

	constexpr Dimensions Size(uint32_t id)
	{
		switch (id) {
		case 0x33DA9:
		case 0x17C026:
			return { 18.f, 49.f, 0.f };
		case 0x6A956:
		case 0x19F73F:
			return { 16.f, 42.f, 2.f };
		case 0xE92FF:
			return { 25.f, 73.f, 22.f };
		case 0x4318B:
		case 0x982A3:
		case 0xC5BB1:
			return { 23.f, 68.f, 5.f };
		case 0x35F49:
		case 0x35F4A:
			return { 24.f, 68.f, 7.f };
		default:
			return { 24.f, 70.f, 0.f };
		}
	}
}
