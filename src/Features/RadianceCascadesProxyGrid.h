#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace RCGI
{
	// Each ray uses the tile containing the middle of its interval. Choose a tile
	// at least as wide as the interval, so expanding it by half a tile on each side
	// covers every possible hit along that interval, including across tile edges.
	// Layout shared with RadianceCascadesGI/TraceCascade.cs.hlsl.
	struct ProxyGrid
	{
		static constexpr unsigned kCapacity = 48;
		static constexpr unsigned kHeader = 6;
		static constexpr unsigned kStride = kCapacity + 1;
		static constexpr unsigned kTiles = 32 * 32 + 8 * 8 + 2 * 2;
		static constexpr unsigned kWords = kHeader + (kTiles + 1) * kStride;
		std::vector<std::uint32_t> words;
		unsigned overflowTiles = 0;

		/** @brief Builds bounded importance lists without changing the shared primitive order. */
		template <class Primitive>
		void Build(std::span<const Primitive> primitives, float cameraX, float cameraY)
		{
			// Even a temporary invalid origin during a load cannot be converted to a tile index.
			constexpr float worldLimit = 2147483648.f;
			if (!(std::abs(cameraX) < worldLimit && std::abs(cameraY) < worldLimit))
				throw std::invalid_argument("Invalid world proxy camera position");

			struct Candidate
			{
				float score;
				unsigned index;
			};
			struct Bucket
			{
				std::array<Candidate, kCapacity> items;
				unsigned count = 0;
			};

			const auto better = [](const Candidate& a, const Candidate& b) {
				return a.score != b.score ? a.score > b.score : a.index < b.index;
			};
			std::vector<Bucket> buckets(kTiles + 1);
			overflowTiles = 0;
			const auto insert = [&](unsigned tile, unsigned id, float score) {
				auto& bucket = buckets[tile];
				auto& items = bucket.items;
				if (bucket.count < kCapacity) {
					items[bucket.count++] = { score, id };
					return;
				}
				if (bucket.count++ == kCapacity) {
					std::make_heap(items.begin(), items.end(), better);
					if (tile < kTiles)
						++overflowTiles;
				}
				const Candidate next{ score, id };
				if (better(next, items.front())) {
					std::pop_heap(items.begin(), items.end(), better);
					items.back() = next;
					std::push_heap(items.begin(), items.end(), better);
				}
			};

			words.assign(kWords, 0);
			constexpr float extent = 131072.f;
			unsigned offset = 0;
			for (unsigned level = 0; level < 3; ++level) {
				const int dim = 32 >> (2 * level);
				const float size = extent / dim;
				const float baseX = std::floor(cameraX / size) - dim / 2;
				const float baseY = std::floor(cameraY / size) - dim / 2;
				words[2 * level] = static_cast<std::uint32_t>(static_cast<std::int32_t>(baseX));
				words[2 * level + 1] = static_cast<std::uint32_t>(static_cast<std::int32_t>(baseY));
				for (unsigned i = 0; i < primitives.size(); ++i) {
					const auto& p = primitives[i];
					const auto& sphere = p.centerRadius;
					if (!(sphere.w > 0.f && sphere.w < worldLimit &&
							std::abs(sphere.x) < worldLimit && std::abs(sphere.y) < worldLimit && std::abs(sphere.z) < worldLimit))
						continue;
					const float x = sphere.x / size - baseX;
					const float y = sphere.y / size - baseY;
					const float r = sphere.w / size;
					const float weight = r * r * (p.albedoEmissive.w > 0.01f ? 2.25f : 1.f);
					const auto score = [=](float dx, float dy) {
						return weight / std::max(dx * dx + dy * dy, 0.0625f);
					};
					if (level == 0)
						insert(kTiles, i, score((sphere.x - cameraX) / size, (sphere.y - cameraY) / size));
					const auto bound = [dim](float edge) {
						return static_cast<int>(std::clamp(std::floor(edge), 0.f, static_cast<float>(dim)));
					};
					const int endX = bound(x + r + 1.5f);
					const int endY = bound(y + r + 1.5f);
					for (int ty = bound(y - r - 0.5f); ty < endY; ++ty)
						for (int tx = bound(x - r - 0.5f); tx < endX; ++tx)
							insert(offset + ty * dim + tx, i, score(x - tx - 0.5f, y - ty - 0.5f));
				}
				offset += dim * dim;
			}

			for (unsigned tile = 0; tile <= kTiles; ++tile) {
				auto& bucket = buckets[tile];
				const auto n = std::min(kCapacity, bucket.count);
				const unsigned start = kHeader + tile * kStride;
				words[start] = n;
				// Stable tie-breaking for coincident geometry, independent of heap order.
				std::sort(bucket.items.begin(), bucket.items.begin() + n, better);
				for (unsigned j = 0; j < n; ++j)
					words[start + 1 + j] = bucket.items[j].index;
			}
		}
	};
}
