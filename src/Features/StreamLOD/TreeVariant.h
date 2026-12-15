#pragma once

#include "streamlod/StaticObjectTypes.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace streamlod::adapter
{
	using TreeTextureSets = std::shared_ptr<const std::unordered_map<FormId, IndexedTextureSet>>;

	/** @brief Canonical identity shared by tree job deduplication and disk caches. */
	[[nodiscard]] inline std::string BuildTreeVariantKey(std::string_view normalizedModelPath, const StaticModelExtra* extra)
	{
		std::string key(normalizedModelPath);
		if (!extra || extra->alternateTextures.empty())
			return key;

		std::vector<const AlternateTextureSlot*> slots;
		slots.reserve(extra->alternateTextures.size());
		for (const auto& slot : extra->alternateTextures)
			slots.push_back(&slot);
		std::sort(slots.begin(), slots.end(), [](const auto* a, const auto* b) {
			return std::tie(a->shapeIndex, a->shapeName, a->textureSetFormId) <
			       std::tie(b->shapeIndex, b->shapeName, b->textureSetFormId);
		});
		for (const auto* slot : slots) {
			key.append("|alt:").append(std::to_string(slot->shapeIndex));
			key.push_back(':');
			key.append(slot->shapeName);
			key.push_back(':');
			key.append(std::to_string(slot->textureSetFormId));
		}
		return key;
	}

	// Only jobs with MODS retain a reference to the source index. Preserve record
	// order for shape matching, and use the sorted identity for cache lookups.
	struct TreeTextureOverrides
	{
		StaticModelExtra extra;
		TreeTextureSets textureSets;
		std::string variantKey;

		/** @brief Retain only the alternate textures and the immutable lookup they reference. */
		void Capture(const StaticModelExtra* source, const TreeTextureSets& sets, const std::string& key)
		{
			if (source && !source->alternateTextures.empty()) {
				extra.alternateTextures = source->alternateTextures;
				textureSets = sets;
				variantKey = key;
			}
		}

		/** @brief Keep the original path bytes for unmodified tree cache entries. */
		[[nodiscard]] std::string_view CacheKey(std::string_view modelPath) const noexcept
		{
			return variantKey.empty() ? modelPath : std::string_view(variantKey);
		}

		/** @brief Apply MODS before material hashing and texture loading. */
		void Apply(NifModel& model, const TruePbrCatalog* pbr) const
		{
			if (textureSets && !extra.alternateTextures.empty())
				(void)ApplyTextureSetOverrides(model, extra, *textureSets, pbr);
		}
	};
}
