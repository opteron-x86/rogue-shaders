#pragma once

#include "streamlod/Types.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <utility>

namespace streamlod::adapter
{
	struct SpatialCellEntry
	{
		std::int32_t cellX = 0;
		std::int32_t cellY = 0;
		std::uint32_t firstVariant = 0u;
		std::uint32_t variantCount = 0u;
	};

	// Newly attached cells hidden only from depth. A zero result
	// leaves the caller on the independent dispatch path during handoff.
	[[nodiscard]] inline std::uint64_t SharedCullHandoffMask(const ActiveCellGrid& depth, const ActiveCellGrid& color)
	{
		if (!depth.valid || !color.valid || !depth.gridLength || depth.gridLength > ActiveCellGrid::kMaxGridLength ||
			depth.gridLength != color.gridLength || depth.originCellX != color.originCellX ||
			depth.originCellY != color.originCellY || (color.attachedMask & ~depth.attachedMask))
			return 0;
		return depth.attachedMask & ~color.attachedMask;
	}

	// The spatial index uses the same placement origin as the vertex shader.
	// Skip a depth occluder if any instance is in a cell still attaching.
	inline void MarkHandoffVariants(const ActiveCellGrid& grid, std::uint64_t mask,
		std::span<const SpatialCellEntry> cells, std::span<const std::uint32_t> ids,
		std::span<std::uint8_t> fading)
	{
		if (!grid.valid || grid.gridLength == 0 || grid.gridLength > ActiveCellGrid::kMaxGridLength) {
			std::ranges::fill(fading, 1u);
			return;
		}

		std::ranges::fill(fading, 0u);
		for (auto bits = mask; bits; bits &= bits - 1u) {
			const auto bit = static_cast<std::uint32_t>(std::countr_zero(bits));
			const auto x = grid.originCellX + static_cast<std::int32_t>(bit % grid.gridLength);
			const auto y = grid.originCellY + static_cast<std::int32_t>(bit / grid.gridLength);
			// PackCellKey sorts signed rows first, then columns.
			const auto it = std::lower_bound(cells.begin(), cells.end(), std::pair{ y, x },
				[](const auto& cell, const auto& key) { return std::pair{ cell.cellY, cell.cellX } < key; });
			if (it != cells.end() && it->cellX == x && it->cellY == y)
				for (const auto id : ids.subspan(it->firstVariant, it->variantCount))
					fading[id] = 1u;
		}
	}
}
