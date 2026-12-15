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
		Halo,
		Smoke
	};

	enum class Attachment
	{
		None,
		Hand,
		Sconce,
		Torches,
		Candles,
		TorchHalo
	};

	constexpr bool AddOnName(std::string_view name, bool candle)
	{
		// Skyrim suffixes duplicated nodes in a multi-wick mesh with
		// "@#0", "@#1" etc. Do not accept arbitrary partial matches.
		constexpr std::size_t length = std::string_view("addonnode49").size();
		if (!AssetPath::PathEquals(name.substr(0, length), candle ? "addonnode49" : "addonnode46"))
			return false;
		const auto suffix = name.substr(length);
		return suffix.empty() || (suffix.starts_with("@#") && suffix.size() > 2 && suffix.size() <= 8 &&
									 suffix.find_first_not_of("0123456789", 2) == std::string_view::npos);
	}

	/// Recognize individual wicks within a verified MPSTorchFire01 master.
	constexpr bool MasterTorchEmitterName(std::string_view name)
	{
		if (AssetPath::PathEquals(name, "torchfire"))
			return true;
		constexpr std::string_view prefix = "addonnode46";
		if (!AssetPath::PathEquals(name.substr(0, prefix.size()), prefix))
			return false;
		auto suffix = name.substr(prefix.size());
		if (suffix.empty())
			return true;
		if (suffix.starts_with("@#"))
			suffix.remove_prefix(2);
		else if (suffix.starts_with(':'))
			suffix.remove_prefix(1);
		else
			return false;
		return !suffix.empty() && suffix.find_first_not_of("0123456789") == std::string_view::npos;
	}

	// A fire atlas and an actor alone are not evidence of a torch.
	// The caller must also verify the equipped light or the master
	// particle system that owns these emitters.
	constexpr Attachment Attached(std::string_view texture, std::string_view parent,
		std::string_view shape, std::string_view palette, bool particles)
	{
		using AssetPath::PathEquals;
		if (!particles) {
			if (PathEquals(texture, "textures/effects/fxglowwhite01.dds") &&
				PathEquals(parent, "glowmesh") && PathEquals(shape, "glowmesh:1"))
				return Attachment::TorchHalo;
			return Attachment::None;
		}
		if (PathEquals(texture, "textures/effects/fxfireatlas04.dds")) {
			if (PathEquals(shape, "pfireballcore04")) {
				if (PathEquals(parent, "billboardnode") && PathEquals(palette, "textures/effects/gradients/gradfireexplosion.dds"))
					return Attachment::Hand;
				if (PathEquals(parent, "pfireballcore04-emitter"))
					return Attachment::Sconce;
			}
			if (PathEquals(shape, "pfireballcore05") && PathEquals(parent, "pfireballcore05-emitter") &&
				PathEquals(palette, "textures/effects/gradients/gradflame01.dds"))
				return Attachment::Torches;
		}
		if (PathEquals(texture, "textures/effects/glowsoft01.dds") && PathEquals(parent, "billboardnode") &&
			PathEquals(shape, "pfireembercloud01"))
			return Attachment::Hand;
		if (PathEquals(texture, "textures/embershd/mx_torchfire01.dds") && PathEquals(parent, "torchfire") &&
			PathEquals(shape, "torchfire01"))
			return Attachment::Sconce;
		if (PathEquals(texture, "textures/effects/candleflame01.dds") && PathEquals(parent, "candleflame01-emitter") &&
			PathEquals(shape, "candleflame01"))
			return Attachment::Candles;
		return Attachment::None;
	}

	// PG generates numbered directories for otherwise unchanged meshes.
	// Accept only its complete prefix, never an arbitrary matching suffix.
	constexpr std::string_view ModelPath(std::string_view path)
	{
		using AssetPath::PathEquals;
		if (PathEquals(path.substr(0, 7), "meshes/"))
			path.remove_prefix(7);
		constexpr std::string_view pg = "_pgpatcher_dups/";
		if (PathEquals(path.substr(0, pg.size()), pg)) {
			path.remove_prefix(pg.size());
			auto end = path.find_first_not_of("0123456789");
			if (!end || end > 6 || (path[end] != '/' && path[end] != '\\'))
				return {};
			path.remove_prefix(end + 1);
		}
		return path;
	}

	constexpr bool Contains(std::string_view path, std::string_view lower)
	{
		for (; path.size() >= lower.size(); path.remove_prefix(1))
			if (AssetPath::PathEquals(path.substr(0, lower.size()), lower))
				return true;
		return false;
	}

	/// Held models also require a carryable light in the actor's equipment.
	constexpr bool IsTorchModelPath(std::string_view path, bool held)
	{
		path = ModelPath(path);
		if (!Contains(path, "torch") || Contains(path, "lantern") || Contains(path, "lamp") || Contains(path, "candle"))
			return false;
		if (held)
			return !Contains(path, "sconce");
		return Contains(path, "torchsconce") || Contains(path, "torchpermanent") || Contains(path, "removabletorch") ||
		       Contains(path, "walltorch") || Contains(path, "weapons/torch/");
	}

	/// For verified TorchFire descendants only. Exact vanilla matches take precedence.
	constexpr bool IsTorchFlameFallback(std::string_view texture, std::string_view shape, bool particles)
	{
		// EmbersHD and Embers XD are also directory names for ordinary flames.
		const auto filename = texture.substr(texture.find_last_of("/\\") + 1);
		if (Contains(filename, "ember") || Contains(shape, "ember"))
			return false;
		for (auto token : { "smoke", "ash", "spark", "distort", "refract", "heat", "vapor", "magic", "spell", "ward", "water" })
			if (Contains(texture, token) || Contains(shape, token))
				return false;
		const auto flame = [](std::string_view text) {
			return Contains(text, "fire") || Contains(text, "flame") || Contains(text, "glow");
		};
		return (flame(filename) || Contains(filename, "torch")) &&
		       (particles || flame(shape) || Contains(shape, "billboard"));
	}

	constexpr bool IndexedShape(std::string_view parent, std::string_view shape, std::string_view stem, char last)
	{
		return AssetPath::PathEquals(parent, stem) && shape.size() == stem.size() + 2 &&
		       AssetPath::PathEquals(shape.substr(0, stem.size()), stem) && shape[stem.size()] == ':' &&
		       shape.back() >= '0' && shape.back() <= last;
	}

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
				for (auto stem : { "fxfirewithembers:1", "fxfirewithembers:2", "fxfirewithembers:3", "fxfirewithembers:4",
						 "fxfirewithembers:5", "fxfirewithembers:6", "fxfirewithembers:7", "fxfirewithembers:8" }) {
					if (!PathEquals(parent, stem))
						continue;
					if (PathEquals(name, stem) || (!name.empty() && (name[0] == 'p' || name[0] == 'P') && PathEquals(name.substr(1), stem)))
						return Layer::Flame;
					// Logs04 has a second copy of the :2 system under :3.
					if (PathEquals(parent, "fxfirewithembers:3") && PathEquals(name, "pfxfirewithembers:2"))
						return Layer::Flame;
				}
				// The nine lighthouse emitters form three tiers of one beacon.
				for (auto stem : { "flames01-", "flames02-", "flames03-" }) {
					if (PathEquals(parent.substr(0, 9), stem) &&
						((PathEquals(parent.substr(9), "02") && name == ":84") ||
							((PathEquals(parent.substr(9), "01") || PathEquals(parent.substr(9), "03")) &&
								PathEquals(name, "flamessmall03"))))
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
					(PathEquals(parent, "flamessmall02-emitter") && PathEquals(name, "flamessmall02")) ||
					(PathEquals(parent, "flamessmall03-emitter") && PathEquals(name, "flamessmall03"))))
				return Layer::Flame;
			if (PathEquals(texture, "textures/effects/fxfirecolumnanimloop.dds") &&
				((PathEquals(parent, "firearticles-emitter") && PathEquals(name, "firearticles")) ||
					(PathEquals(parent, "firearticles01-emitter") && PathEquals(name, "firearticles01"))))
				return Layer::Flame;
			if (PathEquals(texture, "textures/effects/fxfireanim04loop.dds") &&
				((PathEquals(parent, "pfireball-emitter") && PathEquals(name, "pfireball")) ||
					(PathEquals(parent, "pfireball01-emitter") && PathEquals(name, "pfireball01")) ||
					(PathEquals(parent, "fireball-emitter") && PathEquals(name, "fireball"))))
				return Layer::Flame;
			if (PathEquals(texture, "textures/effects/smokeparticles01.dds") &&
				((PathEquals(parent, "smoke-emitter") && PathEquals(name, "smoke")) ||
					(PathEquals(parent, "smoke01-emitter") && PathEquals(name, "smoke01")) ||
					(PathEquals(parent, "smoke02-emitter") && PathEquals(name, "smoke02"))))
				return Layer::Smoke;
		} else if (PathEquals(texture, "textures/effects/fxfireatlas04.dds")) {
			for (std::string_view stem : { "l2_flames02grant", "l2_flames02grant07", "flames02grant03", "flames02grant04", "flames02grant05", "flames", "m_flames" }) {
				if (IndexedShape(parent, name, stem, '1'))
					return Layer::Flame;
			}
			if (IndexedShape(parent, name, "l2_flames", '2') || IndexedShape(parent, name, "l2_flames01", '3'))
				return Layer::Flame;
		} else if (PathEquals(texture, "textures/effects/fxfirescrolltile02.dds") &&
				   ((PathEquals(parent, "orderedrenderingnode") && PathEquals(name, "flames")) ||
					   (PathEquals(parent, "orderedrenderingnode01") && PathEquals(name, "flames02")))) {
			return Layer::Flame;
		} else if (PathEquals(texture, "textures/effects/glowslightflash.dds")) {
			if (IndexedShape(parent, name, "glow", '0') || IndexedShape(parent, name, "glow01", '0') || IndexedShape(parent, name, "glow02", '0') ||
				IndexedShape(parent, name, "hot_center", '0') || IndexedShape(parent, name, "hot_center01", '0') ||
				(PathEquals(parent, "orderedrenderingnode") && PathEquals(name, "glow")))
				return Layer::Halo;
		} else if ((PathEquals(texture, "textures/embershd/mx_lightglow05.dds") ||
					   PathEquals(texture, "textures/embershd/mx_lightglow04.dds")) &&
				   IndexedShape(parent, name, "glow02", '0')) {
			return Layer::Halo;
		}
		return Layer::Other;
	}

	// A reference can have multiple independent fire beds. The address is
	// an identity token only. Never keep a borrowed scene pointer alive.
	struct Key
	{
		uint32_t reference;
		uint32_t base;
		uintptr_t root;
		uint32_t bed = 0;
		bool operator==(const Key&) const = default;
	};

	enum class Kind
	{
		Unknown,
		Hearth,
		Lite,
		Campfire,
		Pit,
		Giant,
		Beacon,
		Forge,
		Oven
	};

	struct Dimensions
	{
		float radius;
		float height;
		float z;
		Kind kind = Kind::Hearth;

		// Keep the largest world-space footprint we budgeted for a 3x
		// log pile. A smaller fire can be scaled further and still fit.
		constexpr bool Fits(float scale) const
		{
			if (kind == Kind::Unknown || !(scale >= 0.25f))
				return false;
			if (kind == Kind::Giant || kind == Kind::Beacon)
				return radius * scale <= 330.f && height * scale <= 960.f;
			return radius * scale <= 75.f && height * scale <= 219.f;
		}
	};

	// Verify the exact mesh as well as the effect pass. Multiple vanilla
	// and mod-added records reuse a single burning model with different
	// ground materials. Never infer an active fire from the record name.
	constexpr Dimensions Size(std::string_view path, std::string_view texture = {})
	{
		using AssetPath::PathEquals;
		path = ModelPath(path);
		if (PathEquals(path, "effects/fxfirewithembers01.nif") ||
			PathEquals(path, "effects/fxfirewithembers01_cheap.nif") ||
			PathEquals(path, "effects/fxfirewithembers01_brazier.nif"))
			return { 24.f, 70.f, 0.f };
		if (PathEquals(path, "effects/fxfirewithembers01_lite.nif"))
			return { 24.f, 70.f, 0.f, Kind::Lite };
		if (PathEquals(path, "effects/fxfirewithembers02.nif"))
			return { 18.f, 49.f, 0.f };
		if (PathEquals(path, "effects/fxfirewithembers04.nif") || PathEquals(path, "effects/fxfirewithembers05.nif"))
			return { 16.f, 42.f, 2.f };
		if (PathEquals(path, "effects/fxfirewithemberslogs04.nif"))
			return { 25.f, 73.f, 22.f };
		if (PathEquals(path, "effects/fxfirewithemberslogs01.nif") || PathEquals(path, "effects/fxfirewithemberslogs02.nif") ||
			PathEquals(path, "effects/fxfirewithemberslogs03.nif") || PathEquals(path, "dlc02/effects/fxfirewithemberslogs01.nif"))
			return { 23.f, 68.f, 5.f };
		if (PathEquals(path, "clutter/woodfires/campfire01burning.nif") ||
			PathEquals(path, "clutter/woodfires/campfire01landburning.nif")) {
			// The original crossed logs stand taller than the Embers bed at
			// the same path. Both stock flame passes need identical bounds.
			if (PathEquals(texture, "textures/effects/fxfireatlas02.dds") ||
				PathEquals(texture, "textures/effects/fxfirecolumnanimloop.dds"))
				return { 31.f, 86.f, 11.f, Kind::Campfire };
			return { 24.f, 68.f, 7.f, Kind::Campfire };
		}
		if (PathEquals(path, "clutter/woodfires/fireplacewood01burning.nif"))
			return { 24.f, 68.f, 7.f, Kind::Campfire };
		if (PathEquals(path, "effects/fxfirepit01.nif"))
			return { 23.f, 72.f, 0.f, Kind::Pit };
		if (PathEquals(path, "clutter/giant/giantcampfire01burning.nif") ||
			PathEquals(path, "clutter/giant/giantcampfire01burningnoland.nif")) {
			// Both stock piles reach 385 units. The Embers no-land stack
			// tops out at 299, with a much narrower base.
			if (PathEquals(path, "clutter/giant/giantcampfire01burningnoland.nif") &&
				(PathEquals(texture, "textures/embershd/mx_fireatlas02.dds") ||
					PathEquals(texture, "textures/embershd/mx_fireatlas02sm.dds")))
				return { 128.f, 365.f, 10.f, Kind::Giant };
			return { 168.f, 464.f, 18.f, Kind::Giant };
		}
		if (PathEquals(path, "architecture/solitude/clutter/slighthousefire.nif"))
			return { 185.f, 670.f, 60.f, Kind::Beacon };
		if (PathEquals(path, "clutter/blacksmith/blacksmithforge01/blacksmithforge01.nif"))
			return { 34.f, 70.f, 18.f, Kind::Forge };
		if (PathEquals(path, "dlc01/furniture/oven01.nif"))
			return { 17.f, 37.f, 48.f, Kind::Oven };
		return { 0.f, 0.f, 0.f, Kind::Unknown };
	}
}
