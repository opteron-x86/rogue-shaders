#pragma once

#include "streamlod/StaticObjectTypes.h"
#include "streamlod/WorldIndex.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace streamlod::adapter
{
	// Published with the immutable WorldIndex by the discovery worker. These
	// values are independent of the active cell, season and BOS swaps. Index
	// them by the final model for each placement, never by its original form.
	struct StaticModelInfo
	{
		static constexpr float defaultMinSpan = 128.0f;

		float radius = 128.0f;
		float cornerReach = 32.0f;
		std::uint32_t flags = InstanceFlags::Active | InstanceFlags::IsStaticMesh;
		bool door = false;
		bool building = false;
		bool excludeWinterSnow = false;
		bool qualifies = false;
		bool hybridFire = false;

		[[nodiscard]] bool Qualifies(const IndexedBaseModel& model, const StaticModelExtra& extra,
			float minSpan, const ResolvedRule* rule) const
		{
			// User rules can force or exclude individual models per worldspace.
			return !rule && minSpan == defaultMinSpan ? qualifies :
			                                            IsQualifyingStaticModel(model, extra, minSpan, rule);
		}
	};

	[[nodiscard]] inline std::vector<StaticModelInfo> ClassifyStaticModels(
		std::span<const IndexedBaseModel> models, std::span<const StaticModelExtra> extras)
	{
		const StaticModelExtra empty{};
		std::vector<StaticModelInfo> result(models.size());
		for (std::size_t i = 0; i < models.size(); ++i) {
			const auto& model = models[i];
			const auto& extra = i < extras.size() ? extras[i] : empty;
			const auto& bounds = model.localBounds;
			const auto& path = model.modelPath;
			auto& info = result[i];

			info.door = model.kind == BaseFormKind::Door;
			info.qualifies = IsQualifyingStaticModel(model, extra, StaticModelInfo::defaultMinSpan, nullptr);
			if (extra.isDirectionalSnow)
				info.flags |= InstanceFlags::DirectionalSnow;
			if (extra.hasDistantLodFlag)
				info.flags |= InstanceFlags::HasDistantLod;

			if (bounds.IsValid()) {
				info.radius = std::max(32.0f, Length(bounds.Extents()));
				const float mx = std::max(std::abs(bounds.min.x), std::abs(bounds.max.x));
				const float my = std::max(std::abs(bounds.min.y), std::abs(bounds.max.y));
				const float mz = std::max(std::abs(bounds.min.z), std::abs(bounds.max.z));
				info.cornerReach = std::max(32.0f, std::sqrt(mx * mx + my * my + mz * mz));

				if (model.kind == BaseFormKind::Static || info.door) {
					for (auto part : { "\\architecture\\", "\\dungeons\\", "bridge", "farmhouse", "fort", "wall",
							 "tower", "house", "dock", "pier", "road" }) {
						if (path.find(part) != std::string::npos) {
							info.building = true;
							break;
						}
					}
				}
			}

			std::string lower = path;
			for (auto& c : lower) {
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
			}
			// Only flame-bearing meshes also need distant VFX. Test the
			// resolved path once, including for modded BOS/season swaps.
			auto has = [&lower](std::string_view s) { return lower.find(s) != std::string::npos; };
			info.hybridFire = !has("off.nif") && !has("unlit") &&
			                  (((has("campfire") || has("bonfire") || has("brazier")) &&
			                       (has("burning") || has("lit"))) ||
			                      has("slighthousefire") || has("giantflame"));

			for (auto part : { "burning", "fire", "flame", "brazier", "water", "ice", "glacier", "snow", "banner", "sign" }) {
				if (lower.find(part) != std::string::npos) {
					info.excludeWinterSnow = true;
					break;
				}
			}
		}
		return result;
	}
}
