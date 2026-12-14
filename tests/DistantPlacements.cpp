#include "Features/StreamLOD/PlacementSort.h"

#include <cassert>
#include <cstdio>
#include <functional>
#include <random>
#include <utility>

int main()
{
	using Cell = std::pair<std::uint64_t, std::uint32_t>;
	std::mt19937 rng(271433u);
	unsigned tested = 0u;
	for (const auto count : { 0u, 1023u, 2048u, 87112u }) {
		for (unsigned mode = 0; mode < 6; ++mode) {
			std::vector<Cell> cells;
			for (unsigned i = 0; i < count; ++i) {
				const auto x = static_cast<std::uint32_t>(mode == 1 ? rng() : 0x80000000u + rng() % 260 - 130);
				const auto y = static_cast<std::uint32_t>(mode == 2 ? rng() : 0x80000000u + rng() % 256 - 128);
				cells.emplace_back(mode == 3 ? 0 : (static_cast<std::uint64_t>(y) << 32u) | x,
					mode == 4 ? 0 : mode == 5 ? rng() : rng() % 3246);
			}
			auto expected = cells;
			std::sort(expected.begin(), expected.end());
			streamlod::adapter::SortPlacements(cells, std::less<>{},
				[](const Cell& p) { return static_cast<std::uint32_t>(p.first >> 32u); },
				[](const Cell& p) { return static_cast<std::uint32_t>(p.first); },
				[](const Cell& p) { return p.second; });
			assert(cells == expected);
			tested += count;
		}
	}
	std::printf("%u cell and variant pairs match the comparison sort\n", tested);
}
