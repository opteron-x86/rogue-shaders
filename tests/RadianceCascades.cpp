// c++ -std=c++20 -O2 tests/RadianceCascades.cpp -o build/test-rcgi && build/test-rcgi
#include "../src/Features/RadianceCascadesHistory.h"
#include "../src/Features/RadianceCascadesProxyGrid.h"
#include <cassert>
#include <cstdio>
#include <limits>
#include <random>

namespace
{
	struct Sphere
	{
		struct Vector
		{
			float x, y, z, w;
		};
		Vector centerRadius;
		Vector albedoEmissive{};
	};
	using Grid = RCGI::ProxyGrid;

	std::span<const unsigned> Query(const Grid& grid, float midX, float midY, float length)
	{
		unsigned tile = Grid::kTiles;
		for (unsigned level = 0, dim = 32, offset = 0; level < 3; offset += dim * dim, ++level, dim /= 4) {
			const float size = 131072.f / dim;
			if (length > size)
				continue;
			auto tileCoord = [&](float coord, unsigned axis) {
				return static_cast<int>(std::floor(coord / size)) - static_cast<int>(grid.words[2 * level + axis]);
			};
			const auto x = tileCoord(midX, 0), y = tileCoord(midY, 1);
			if (static_cast<unsigned>(x) < dim && static_cast<unsigned>(y) < dim)
				tile = offset + y * dim + x;
			break;
		}
		unsigned index = Grid::kHeader + Grid::kStride * tile;
		return { &grid.words[index + 1], grid.words[index] };
	}

	void CheckGrid()
	{
		Grid grid;
		std::mt19937 rng(239);
		std::uniform_real_distribution<float> coordinate(-30000, 30000);
		std::vector<Sphere> scene;
		for (unsigned i = 0; i < 48; ++i)
			scene.push_back({ { coordinate(rng), coordinate(rng), 0, 500.f } });
		scene[0].centerRadius = { 0, 0, 0, 100 };
		scene[1].centerRadius = { -4096, 4096, 0, 11 };
		scene[2].centerRadius = { 16384, -16384, 0, 1048 };
		grid.Build(std::span<const Sphere>(scene), -12, 27);
		assert(!grid.overflowTiles);
		for (unsigned i = 0; i < scene.size(); ++i) {
			const auto& c = scene[i].centerRadius;
			for (float length : { 1.f, 48.f, 3072.f, 4096.f, 4097.f, 16384.f, 49152.f, 65536.f, 90000.f }) {
				for (float sign : { -1.f, 1.f }) {
					auto list = Query(grid, c.x + sign * (0.5f * length + c.w), c.y, length);
					assert(std::ranges::find(list, i) != list.end());
				}
			}
		}
		scene.assign(80, { { 40000, 40000, 100, 100 } });
		scene.push_back({ { -500, -700, 0, 120 } });
		scene.push_back({ { std::numeric_limits<float>::quiet_NaN(), 0, 0, 128 } });
		grid.Build(std::span<const Sphere>(scene), 0, 0);
		auto local = Query(grid, -512, -512, 2048);
		assert(local.size() == 1 && local.front() == 80);
		assert(grid.overflowTiles > 0);
		auto crowded = Query(grid, 40000, 40000, 4096);
		assert(crowded.size() == 48);
		for (unsigned j = 0; j < crowded.size(); ++j)
			assert(crowded[j] == j);
		const auto previous = grid.words;
		grid.Build(std::span<const Sphere>(scene), 0, 0);
		assert(previous == grid.words);
		// A later, larger object wins even when the tile is already full.
		scene.push_back({ { 40000, 40000, 0, 5000 } });
		grid.Build(std::span<const Sphere>(scene), 0, 0);
		assert(Query(grid, 40000, 40000, 1).front() == scene.size() - 1);
		grid.Build(std::span<const Sphere>(), 0, 0);
		assert(!grid.overflowTiles && Query(grid, 0, 0, 1).empty());
		for (float invalid : { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::max() }) {
			try {
				grid.Build(std::span<const Sphere>(scene), 0, invalid);
				assert(false);
			} catch (const std::invalid_argument&) {
				assert(grid.words[Grid::kHeader] == 0);
			}
		}
	}

	void CheckHistory()
	{
		RCGI::History history;
		RCGI::HistoryKey key{ 2560, 1440, 1, 4, 2, 8, false, false, true, true };
		unsigned frame = 0;
		auto tick = [&](bool flash = false) { return history.Advance(++frame, key, flash); };
		assert(tick());
		assert(!tick());
		assert(tick(true) && tick(true) && tick() && !tick());
		++frame;
		assert(tick() && !tick());
		key.width = 1920;
		assert(tick() && !tick());
		key.height = 1080;
		assert(tick() && !tick());
		key.interior = true;
		assert(tick() && !tick());
		++key.space;
		assert(tick() && !tick());
		key.hideSky = true;
		assert(tick() && !tick());
		key.proxy = false;
		assert(tick() && !tick());
		key.postPass = false;
		assert(tick() && !tick());
		++key.nearCascades;
		assert(tick() && !tick());
		++key.spacing;
		assert(tick() && !tick());
		key.grid = true;
		assert(tick() && !tick());
		key.skylighting = true;
		assert(tick() && !tick());
		key.glossy = true;
		assert(tick() && !tick());
		key.preferDX12 = true;
		assert(tick() && !tick());
		++key.steps;
		assert(tick() && !tick());
		key.bounce = 0.2f;
		assert(tick() && !tick());
		key.interval = 32.f;
		assert(tick() && !tick());
		key.bias = 0.05f;
		assert(tick() && !tick());
		key.thickness = 5.f;
		assert(tick() && !tick());
		key.interiorCache = true;
		assert(tick() && !tick());
		key.interiorCubemap = true;
		assert(tick() && !tick());
		assert(!RCGI::InteriorCameraCut(0, 0, 0));
		assert(!RCGI::InteriorCameraCut(192, 0, 0));
		assert(RCGI::InteriorCameraCut(0, -193, 0));
		assert(RCGI::InteriorCameraCut(128, 128, 128));
		assert(RCGI::InteriorCameraCut(std::numeric_limits<float>::quiet_NaN(), 0, 0));
		frame = UINT32_MAX - 1;
		assert(tick() && !tick());
	}
}
int main()
{
	CheckGrid();
	CheckHistory();
	std::puts("RCGI proxy selection and history checks passed");
}
