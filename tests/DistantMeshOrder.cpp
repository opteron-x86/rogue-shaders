#include "streamlod/MeshSimplifier.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

namespace
{
	using Triangle = std::array<std::uint32_t, 3>;

	// A sorted multiset keeps duplicate triangles and the exact winding.
	auto Triangles(const std::vector<std::uint32_t>& indices)
	{
		std::vector<Triangle> faces;
		for (std::size_t i = 0; i < indices.size(); i += 3)
			faces.push_back({ indices[i], indices[i + 1], indices[i + 2] });
		std::sort(faces.begin(), faces.end());
		return faces;
	}

	// A small FIFO is a regression check for the shuffled case only.
	std::size_t Misses(const std::vector<std::uint32_t>& indices)
	{
		std::array<std::uint32_t, 16> cache;
		cache.fill(UINT32_MAX);
		std::size_t count = 0;
		for (auto index : indices) {
			if (std::find(cache.begin(), cache.end(), index) == cache.end())
				cache[count++ % cache.size()] = index;
		}
		return count;
	}
}

int main()
{
	using streamlod::MeshSimplifier;
	std::mt19937 random(5151);
	std::size_t visited = 0;
	for (unsigned side : { 6u, 29u, 103u, 266u }) {
		std::vector<Triangle> source;
		for (unsigned row = 0; row + 1 < side; ++row) {
			for (unsigned col = 0; col + 1 < side; ++col) {
				auto v = row * side + col;
				source.push_back({ v, v + side, v + 1 });
				source.push_back({ v + 1, v + side, v + side + 1 });
			}
		}
		source.push_back(source.front());
		source.push_back({ 2, 0, 2 });
		std::shuffle(source.begin(), source.end(), random);

		for (unsigned step : { 1u, 2u, 5u }) {
			std::vector<std::uint32_t> tier;
			for (std::size_t i = 0; i < source.size(); i += step)
				tier.insert(tier.end(), source[i].begin(), source[i].end());
			const auto before = tier;
			MeshSimplifier::OptimizeVertexCache(tier, side * side);
			assert(Triangles(before) == Triangles(tier));
			if (step == 1 && side >= 29)
				assert(Misses(tier) < Misses(before) / 2);
			visited += tier.size() / 3;
		}
	}

	using Indices = std::vector<std::uint32_t>;
	for (auto invalid : { Indices{}, Indices{ 2, 0, 1 }, Indices{ 1, 2, 3, 0, 1, 2, 3 },
			 Indices{ 0, 2, 3, 1, 4, 2 }, Indices{ UINT32_MAX, 2, 0, 1, 2, 3 } }) {
		const auto before = invalid;
		MeshSimplifier::OptimizeVertexCache(invalid, 4);
		assert(invalid == before);
	}
	std::printf("%zu triangles across three tiers, vertex order within each triangle preserved\n", visited);
}
