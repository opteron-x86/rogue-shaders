#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace streamlod::adapter
{
	// World indices have many placements but typically only hundreds of
	// distinct coordinates and a few thousand variants. Sort the three
	// integer fields from least to most significant. Keep the original
	// comparison for small worlds and for unusually sparse coordinate ranges.
	template <class T, class Compare, class Major, class Middle, class Minor>
	void SortPlacements(std::vector<T>& items, Compare less, Major major, Middle middle, Minor minor)
	{
		if (items.size() < 2048u || items.size() > UINT32_MAX) {
			std::sort(items.begin(), items.end(), less);
			return;
		}

		std::vector<T> scratch;
		std::vector<std::uint32_t> next;
		const auto pass = [&](auto field) {
			std::uint32_t lo = UINT32_MAX, hi = 0;
			for (const auto& item : items) {
				const std::uint32_t id = field(item);
				lo = std::min(lo, id);
				hi = std::max(hi, id);
			}
			if (lo == hi)
				return true;
			if (hi - lo >= std::min<std::size_t>(items.size(), 65536u))
				return false;

			next.assign(hi - lo + 1u, 0u);
			for (const auto& item : items)
				++next[field(item) - lo];

			std::uint32_t offset = 0;
			for (auto& index : next) {
				const auto count = index;
				index = offset;
				offset += count;
			}

			scratch.resize(items.size());
			for (const auto& item : items)
				scratch[next[field(item) - lo]++] = item;
			items.swap(scratch);
			return true;
		};

		if (!pass(minor) || !pass(middle) || !pass(major))
			std::sort(items.begin(), items.end(), less);
	}
}
