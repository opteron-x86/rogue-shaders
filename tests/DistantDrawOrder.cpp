// c++ -std=c++20 -O2 -Isrc tests/DistantDrawOrder.cpp -o order && ./order
#include "Features/StreamLOD/StaticDrawOrder.h"

#include <array>
#include <cstdio>
#include <random>
#include <tuple>

int main()
{
	using namespace streamlod::adapter;
	std::mt19937 rng(72747);
	StaticDrawOrder sorter;
	std::array<StaticDrawOrder::Bucket, 12> buckets;
	std::vector<StaticDrawKey> keys;
	std::vector<std::uint32_t> slots;
	unsigned checked = 0;
	for (int frame = 0; frame < 1040; ++frame) {
		if (frame % 65 == 0) {
			keys.resize(4 * (3 + rng() % 1740));
			slots.clear();
			for (std::uint32_t slot = 0; slot < keys.size(); ++slot) {
				if ((slot & 3u) != 3u)
					slots.push_back(slot);
			}
		}
		const auto changes = frame % 65 == 0 ? keys.size() : rng() % 40;
		for (std::size_t k = 0; k < changes; ++k) {
			auto& key = keys[changes == keys.size() ? k : rng() % keys.size()];
			key = {
				static_cast<std::uint32_t>(rng() % 5), static_cast<std::uint32_t>(rng() % 10),
				rng() % 7, rng() % 3
			};
		}
		const auto bucket = frame % 12;
		const bool nullPS = bucket < 2;
		auto lookup = [&](std::uint32_t s) {
			auto key = keys.at(s);
			if (nullPS)
				key.diffuse = key.normal = 0;
			return key;
		};
		std::shuffle(slots.begin(), slots.end(), rng);
		auto actual = slots;
		if (frame % 25 <= 2)
			actual.resize(frame % 25);
		else if (frame % 4 == 0)
			actual.resize(rng() % slots.size());
		if (frame % 5 == 0 && actual.size() > 3)
			actual.push_back(actual.front());
		auto expected = actual;
		if (expected.size() > 2) {
			auto key = [&](std::uint32_t s) {
				const auto v = lookup(s);
				return std::tuple{ v.vertexSlab, v.indexSlab, v.diffuse, v.normal, s >> 2u, s & 3u };
			};
			std::sort(expected.begin(), expected.end(), [&](auto a, auto b) { return key(a) < key(b); });
		}
		sorter.Sort(actual, buckets[bucket], keys.size(), lookup);
		if (expected != actual) {
			std::fprintf(stderr, "Order mismatch at frame %d\n", frame);
			return 1;
		}
		checked += static_cast<unsigned>(actual.size());
	}
	std::printf("%u draw positions match the full sort\n", checked);
	return 0;
}
