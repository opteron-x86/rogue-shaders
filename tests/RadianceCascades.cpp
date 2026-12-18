// c++ -std=c++20 -O2 tests/RadianceCascades.cpp -o build/test-rcgi && build/test-rcgi
#include "../src/Features/RadianceCascadesHistory.h"
#include "../src/Features/RadianceCascadesProxyGrid.h"
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>

namespace
{
	void CheckStepJitter()
	{
		auto jitter = [](uint32_t px, uint32_t py, uint32_t dx, uint32_t dy, uint32_t frame) {
			uint32_t h = (px * 73856093u) ^ (py * 19349663u) ^ (dx * 83492791u) ^ (dy * 2654435761u);
			h = (h ^ (h >> 16)) * 0x7FEB352Du;
			h = (h ^ (h >> 15)) * 0x846CA68Bu;
			h ^= h >> 16;
			const auto phase = (h + (frame & 1023u) * 0x009E377Au) & 0x00FFFFFFu;
			const float mantissa = std::bit_cast<float>(0x3F000000u | (phase & 0x007FFFFFu));
			const float result = mantissa - ((phase & 0x00800000u) ? 0.f : 0.5f);
			assert(result == float(phase) / 16777216.f);
			return result;
		};
		assert(jitter(0, 0, 0, 0, 0) == 0);
		assert(jitter(0, 0, 0, 0, 1) == 0x9E377Au / 16777216.f);
		assert(jitter(1, 2, 3, 4, 23) == 0xAEAF98u / 16777216.f);
		assert(jitter(639, 359, 3, 3, 1023) == 0x8A0AD8u / 16777216.f);
		assert(jitter(123456789, 987654321, 1234, 6543, UINT32_MAX) == 0x82A7BEu / 16777216.f);
		assert(jitter(UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX) == 0x55BFCEu / 16777216.f);

		for (unsigned frame : { 0u, 23u, 1023u }) {
			double sum = 0, sumSq = 0;
			constexpr unsigned count = 64 * 64 * 4 * 4;
			for (unsigned i = 0; i < count; ++i) {
				const auto x = i % 64, y = i / 64 % 64, dx = i / 4096 % 4, dy = i / 16384;
				const double v = jitter(x, y, dx, dy, frame);
				assert(std::isfinite(v) && v >= 0 && v < 1);
				assert(v == jitter(x, y, dx, dy, frame));
				assert(v == jitter(x, y, dx, dy, frame + 1024));
				sum += v;
				sumSq += v * v;
			}
			const double mean = sum / count, variance = sumSq / count - mean * mean;
			assert(mean >= .49 && mean <= .51 && variance >= .078 && variance <= .089);
			const float origin = jitter(0, 0, 0, 0, frame);
			assert(jitter(1, 0, 0, 0, frame) != origin);
			assert(jitter(0, 1, 0, 0, frame) != origin);
			assert(jitter(0, 0, 1, 0, frame) != origin);
			assert(jitter(0, 0, 0, 1, frame) != origin);
		}
	}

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

	void CheckMasks()
	{
		std::mt19937 rng(939);
		const auto random = [&](float limit) { return std::uniform_real_distribution<float>(-limit, limit)(rng); };
		unsigned rejected = 0;
		for (float camera : { -31055.f, 0.f, 100000.f, 4190000.f }) {
			Grid grid;
			std::vector<Sphere> scene{ { { camera, -camera, 0, 65536.f } } };
			for (unsigned i = 0; i < 500; ++i) {
				const float x = camera + random(7500.f), y = -camera + random(7500.f);
				scene.push_back({ { x, y, 0, std::abs(random(900.f)) + .5f } });
			}
			grid.Build(std::span<const Sphere>(scene), camera, -camera);
			const auto masks = grid.BuildMasks(std::span<const Sphere>(scene));
			assert(masks.size() == Grid::kMasks);
			for (unsigned s = 0; s < 5000; ++s) {
				const float x = camera + random(8000.f), y = -camera + random(8000.f);
				const float length = s % 2 ? 4096.f : std::abs(random(4096.f));
				const float dx = std::abs(random(.5f)) * length, dy = std::abs(random(.5f)) * length;
				const auto list = Query(grid, x, y, length);
				const auto tile = (list.data() - grid.words.data() - Grid::kHeader - 1) / Grid::kStride;
				assert(tile < Grid::kFineTiles);
				const auto test = [&](unsigned axis, float midpoint, float span, unsigned j) {
					const float center = (midpoint / 4096.f - std::floor(midpoint / 4096.f)) * 8.f + 4.f;
					const auto bin = [&](float d) {
						const auto slot = static_cast<unsigned>(std::clamp(center + d / 512.f, 0.f, 15.f));
						return masks[(2 * tile + axis) * Grid::kBins + slot];
					};
					const auto both = bin(-span)[j / 32] & bin(span)[2 + j / 32];
					return (both & (1u << (j % 32))) != 0;
				};
				for (unsigned j = 0; j < list.size(); ++j) {
					const auto& c = scene[list[j]].centerRadius;
					if (test(0, x, dx, j) && test(1, y, dy, j))
						continue;
					++rejected;
					assert(std::abs(x - c.x) > dx + c.w || std::abs(y - c.y) > dy + c.w);
				}
			}
		}
		assert(rejected > 0);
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
		key.physicalDirLight = true;
		assert(tick() && !tick());
		key.physicalDirLight = false;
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
		key.nrcFallback = true;
		assert(tick() && !tick());
		key.nrcFallback = false;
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
	CheckStepJitter();
	CheckGrid();
	CheckMasks();
	CheckHistory();
	std::puts("RCGI step jitter, proxy selection and history checks passed");
}
