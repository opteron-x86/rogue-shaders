#pragma once

#include "streamlod/SeasonSwapCatalog.h"
#include "streamlod/WorldIndex.h"

#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace streamlod::adapter
{
	// A worldspace can have hundreds of thousands of placements referencing
	// only a few thousand forms. After BOS has adjusted each placement, the
	// seasonal result depends on its model, the worldspace and the season.
	// Scope this lookup to one activation so none of those inputs can drift.
	class SeasonalModels
	{
	public:
		SeasonalModels(std::span<const IndexedBaseModel> models, const SeasonSwapCatalog* catalog, Season season, std::string_view world) :
			models_(models), catalog_(catalog), season_(season), world_(world),
			results_(catalog && season != Season::Default && catalog->RuleCount() ? models.size() : 0) {}

		[[nodiscard]] Season GetSeason() const { return season_; }

		[[nodiscard]] bool ApplyWinterSnow() const
		{
			return season_ == Season::Winter && catalog_ && catalog_->HasSnowOverSkyrimPlugin() &&
			       catalog_->Config().IsWorldspaceEnabledForSeason(Season::Winter, world_);
		}

		// nullopt means remove the placement. An unresolved target keeps
		// the input model, as does a world without seasonal swaps.
		std::optional<std::uint32_t> Resolve(std::uint32_t index)
		{
			if (index >= results_.size())
				return index;

			auto& result = results_[index];
			if (!result.known) {
				result.target = Lookup(index);
				result.known = true;
			}
			return result.target;
		}

	private:
		struct Result
		{
			std::optional<std::uint32_t> target;
			bool known = false;
		};

		static std::string Lower(std::string text)
		{
			for (auto& c : text) {
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
			}
			return text;
		}

		std::optional<std::uint32_t> Lookup(std::uint32_t index)
		{
			const auto& model = models_[index];
			const auto swap = catalog_->ResolveFormSwap(season_, model.baseFormId, model.editorId, world_);
			if (!swap)
				return index;
			if (swap->remove)
				return std::nullopt;

			// Build the reverse indices only if this season actually needs
			// them. Keep the first match in model order for duplicate IDs.
			if (byForm_.empty()) {
				byForm_.reserve(models_.size());
				byEditor_.reserve(models_.size());
				for (std::uint32_t i = 0; i < models_.size(); ++i) {
					const auto& base = models_[i];
					byForm_.emplace(base.baseFormId, i);
					if (!base.editorId.empty())
						byEditor_.emplace(Lower(base.editorId), i);
				}
			}
			if (swap->targetFormId != kInvalidFormId) {
				if (auto it = byForm_.find(swap->targetFormId); it != byForm_.end())
					return it->second;
			} else if (!swap->targetEditorId.empty()) {
				if (auto it = byEditor_.find(Lower(swap->targetEditorId)); it != byEditor_.end())
					return it->second;
			}
			return index;
		}

		std::span<const IndexedBaseModel> models_;
		const SeasonSwapCatalog* catalog_;
		Season season_;
		std::string_view world_;
		std::vector<Result> results_;
		std::unordered_map<FormId, std::uint32_t> byForm_;
		std::unordered_map<std::string, std::uint32_t> byEditor_;
	};
}
