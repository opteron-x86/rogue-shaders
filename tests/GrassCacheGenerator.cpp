#include "streamlod/GrassCacheGenerator.h"
#include "streamlod/BsaArchive.h"

#include <cassert>
#include <chrono>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <numbers>

using namespace streamlod;
using Generator = GrassCacheGenerator;
using Reader = GrassCacheReader;
namespace fs = std::filesystem;

namespace
{
	constexpr CellCoord farCell{ 30, -25 };
	constexpr float originX = 122880.0f;
	constexpr float originY = -102400.0f;

	struct Scene
	{
		WorldIndex index;
		std::shared_ptr<WorldspaceSection> world = std::make_shared<WorldspaceSection>();

		Scene()
		{
			world->worldspaceId = 42;
			world->editorId = "Tamriel";
			world->defaultWaterHeight = -10;
			auto& land = world->landCells.emplace_back();
			land.cell = farCell;
			land.hasHeights = true;
			land.heights.fill(100);
			land.baseTextures.fill(1);
			auto& texture = index.landTextures[1];
			texture.formId = 1;
			texture.editorId = "Meadow";
			texture.grassFormIds = { 50 };
			auto& grass = index.grassForms.emplace_back();
			grass.formId = 50;
			grass.modelPath = "meshes\\grass\\test.nif";
			grass.density = 100;
			grass.flags = GrassFlags::FitToSlope | GrassFlags::UniformScaling;
			grass.posRange = 0.75f;
			grass.heightRange = 0.3f;
			grass.colorRange = 0.25f;
		}

		GrassCacheWorldContext Context(Season season = Season::Default, const SeasonSwapCatalog* swaps = nullptr) const
		{
			return Generator::BuildContext(index, world, season, swaps);
		}

		CachedCellGrass Generate() const
		{
			return Generator::GenerateCell(Context(), farCell).value();
		}
	};

	template <class F>
	void Each(const CachedCellGrass& data, F check)
	{
		assert(data.TotalInstanceCount() > 0);
		for (auto& shape : data.shapes)
			for (auto& group : shape.groups)
				for (auto& blade : group.instances)
					check(blade);
	}

	void Binary()
	{
		Scene scene;
		auto& land = scene.world->landCells.front();
		land.hasColors = land.hasNormals = true;
		land.colors.fill(160);
		for (unsigned i = 0; i < kLandVertCount; ++i) {
			land.normals[i * 3] = -45;
			land.normals[i * 3 + 1] = 67;
			land.normals[i * 3 + 2] = 104;
		}
		auto data = scene.Generate();
		assert(data.shapes.size() == 1 && data.shapes.front().groups.size() == 4);
		const auto bytes = Reader::SerializeCgidBytes(data);
		auto decoded = Reader::ParseCgidBytes(bytes);
		assert(decoded && bytes == Reader::SerializeCgidBytes(*decoded));
		assert(!Reader::ParseCgidBytes(std::span(bytes).first(bytes.size() - 1)));

		// Walk the binary independently of ParseCgidBytes using the live 32-byte instance layout.
		std::size_t offset = 0;
		const auto read = [&]<class T>(T& value) {
			assert(offset + sizeof(T) <= bytes.size());
			std::memcpy(&value, bytes.data() + offset, sizeof(T));
			offset += sizeof(T);
		};
		std::uint32_t count, len;
		read(count);
		read(len);
		assert(count == 1 && bytes[offset + len - 1] == 0);
		offset += len + 4 + 4 + 3;
		read(count);
		assert(count == 4);
		for (const auto& group : data.shapes.front().groups) {
			Vec3 center, extent;
			std::uint32_t quad, lanes;
			read(center);
			read(extent);
			read(quad);
			read(count);
			read(lanes);
			assert(quad == group.quadOrFlags && lanes == 16 && count == group.instances.size());
			assert(center.x == originX + ((quad & 1) ? 3072 : 1024));
			assert(center.y == originY + ((quad & 2) ? 3072 : 1024));
			assert(extent.x <= 1024 && extent.y <= 1024 && center.z == 100);
			for (const auto& inst : group.instances) {
				std::uint16_t h[16];
				read(h);
				const auto f = [&](int k) { return HalfToFloat(h[k]); };
				const Vec3 p = center + Vec3{ f(0), f(1), f(2) };
				assert(Length(p - inst.position) < 0.4f);
				assert(std::abs(f(3) - inst.brightness) < 0.001f && f(3) < 0.64f);
				assert(std::abs(1 + f(13) - inst.scale) < 0.001f);
				const Vec3 x{ f(4), f(5), f(6) }, y{ f(8), f(9), f(10) }, n{ f(12), f(7), f(11) };
				assert(std::abs(Dot(x, y)) < 0.001f && Length(Cross(x, y) - n) < 0.002f);
				assert(Length(n - Normalize({ -45, 67, 104 })) < 0.001f);
			}
		}
		assert(offset == bytes.size());
		auto& group = data.shapes.front().groups.front();
		group.center = {};
		group.instances.back().position.x += 12000;
		const auto split = Reader::ParseCgidBytes(Reader::SerializeCgidBytes(data)).value();
		assert(split.shapes.front().groups.size() > 4);
		assert(split.TotalInstanceCount() == data.TotalInstanceCount());
		for (const auto& cluster : split.shapes.front().groups)
			for (const auto& blade : cluster.instances)
				assert(std::abs(blade.position.x - cluster.center.x) <= 2048);
		group.instances.front().position.z = std::numeric_limits<float>::infinity();
		assert(Reader::SerializeCgidBytes(data).empty());
	}

	void Terrain()
	{
		Scene scene;
		auto& land = scene.world->landCells.front();
		auto& grass = scene.index.grassForms.front();
		land.heights[34] = 228;
		assert(scene.Context().HeightAt(originX + 96, originY + 32) == 132);
		assert(scene.Context().HeightAt(originX + 32, originY + 96) == 132);
		land.waterHeight = 256;
		for (unsigned i = 0; i < kLandVertCount; ++i)
			land.heights[i] = 16.0f * (i % 33u);
		grass.unitsFromWater = 32;
		grass.minSlope = 7;
		grass.maxSlope = 8;
		for (unsigned mode = 0; mode < 8; ++mode) {
			grass.unitsFromWaterType = mode;
			Each(scene.Generate(), [&](const auto& inst) {
				const float dz = inst.position.z - 256;
				const bool allowed[]{ dz >= 32, dz >= 0 && dz <= 32, dz <= -32, dz <= 0 && dz >= -32,
					std::abs(dz) >= 32, std::abs(dz) <= 32, dz <= 32, dz >= -32 };
				assert(allowed[mode]);
				assert(std::abs(inst.position.z - (inst.position.x - originX) / 8) < 0.002f);
			});
		}
		grass.unitsFromWaterType = 0;
		grass.maxSlope = 6;
		grass.minSlope = 0;
		assert(scene.Generate().shapes.empty());
		grass.minSlope = 8;
		grass.maxSlope = 90;
		assert(scene.Generate().shapes.empty());
		grass.minSlope = 0;
		grass.flags = GrassFlags::None;
		Each(scene.Generate(), [](const auto& blade) { assert(blade.normal.z == 1.0f); });
		land.waterHeight = std::numeric_limits<float>::quiet_NaN();
		scene.world->defaultWaterHeight = 512;
		assert(scene.Generate().shapes.empty());
		scene.world->defaultWaterHeight = -100;
		for (unsigned i = 0; i < kLandVertCount; ++i)
			land.heights[i] = i % 33u < 8u ? 10.0f : 3600.0f;
		const auto cliff = scene.Generate();
		assert(cliff.shapes.front().groups.size() > 4);
		for (const auto& group : cliff.shapes.front().groups)
			assert(group.halfExtent.z <= 1024.0f);
	}

	void Obstacles()
	{
		Scene scene;
		auto& model = scene.index.models.emplace_back();
		model.modelPath = "meshes\\architecture\\FortWall.nif";
		model.localBounds = { { -300, -60, -10 }, { 500, 60, 30 } };
		auto& pl = scene.world->staticPlacements.emplace_back();
		pl.position = { originX + 2048, originY + 2048, 100 };
		pl.rotation.z = std::numbers::pi_v<float> / 4;
		pl.scale = 2;
		GrassGenOptions opts;
		opts.exclusionPadding = 0;
		auto generate = [&]() { return Generator::GenerateCell(scene.Context(), farCell, opts).value(); };
		const auto blocked = generate();
		int corners = 0;
		Each(blocked, [&](const auto& blade) {
			const auto p = blade.position - pl.position;
			// Invert the clockwise REFR yaw used by the static mesh renderer.
			const float u = (p.x - p.y) / std::sqrt(2.0f);
			const float v = (p.y + p.x) / std::sqrt(2.0f);
			assert(u < -600 || u > 1000 || std::abs(v) > 120);
			if (u > 800 && u < 1000 && std::abs(v) > 120 && std::abs(v) < 260)
				++corners;
		});
		assert(corners > 0);
		opts.exclusionPadding = 96;
		assert(generate().TotalInstanceCount() < blocked.TotalInstanceCount());
		opts.exclusionPadding = 0;
		model.modelPath = "meshes\\rockboulder.nif";
		assert(generate().TotalInstanceCount() == blocked.TotalInstanceCount());
		model.modelPath = "meshes\\bridge.nif";
		assert(generate().TotalInstanceCount() == blocked.TotalInstanceCount());
		pl.position.z = 900;
		const auto overhead = generate();
		assert(overhead.TotalInstanceCount() > blocked.TotalInstanceCount());
		pl.position.z = -200;
		assert(generate().TotalInstanceCount() == overhead.TotalInstanceCount());
	}

	void ParallelWorldspace()
	{
		Scene scene;
		auto& lands = scene.world->landCells;
		lands.resize(24, lands.front());
		for (std::size_t i = 0; i < lands.size(); ++i) {
			lands[i].cell = { farCell.x + static_cast<int>(i % 6), farCell.y + static_cast<int>(i / 6) };
			lands[i].heights.fill(100.0f + static_cast<float>(i));
		}
		lands.back().waterHeight = 500.0f;
		const auto ctx = scene.Context(Season::Summer);
		const GrassGenOptions options{ 0.6f };
		const auto root = fs::temp_directory_path() / ("grass-parallel-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		const auto dir = Generator::CacheDirectory(root, ctx, options);
		const auto exports = root / "Grass";
		GrassCacheProgress progress;
		Generator::GenerateWorldspace(ctx, options, dir, exports, progress, {});
		assert(progress.done == lands.size() && progress.failed == 0);
		for (const auto& land : lands) {
			const auto file = Reader::BuildCgidFilename(ctx.editorId, land.cell.x, land.cell.y, ctx.season);
			const auto expected = Reader::SerializeCgidBytes(Generator::GenerateCell(ctx, land.cell, options).value());
			for (const auto& folder : { dir, exports }) {
				std::ifstream input(folder / file, std::ios::binary);
				assert(input);
				const std::vector<std::uint8_t> actual(std::istreambuf_iterator<char>{ input }, {});
				assert(actual == expected);
			}
		}

		// Use a regular file as the export directory to force a failure per cached cell.
		const auto blocked = root / "blocked";
		std::ofstream(blocked).put('x');
		GrassCacheProgress failures;
		Generator::GenerateWorldspace(ctx, options, dir, blocked, failures, {});
		assert(failures.done == lands.size() && failures.failed == lands.size());
		fs::remove_all(root);
	}

	void LayersAndDisk()
	{
		Scene scene;
		auto& road = scene.index.landTextures[2];
		road = scene.index.landTextures[1];
		road.formId = 2;
		road.editorId = "CobbleRoad";
		auto& land = scene.world->landCells.front();
		land.baseTextures[0] = 2;
		auto& layer = land.alphaLayers.emplace_back();
		layer.landTextureFormId = 2;
		layer.quadrant = 1;
		layer.weights.fill(128);
		const auto ctx = scene.Context();
		const auto generated = Generator::GenerateCell(ctx, farCell).value();
		assert(!Generator::GenerateCell(ctx, { 0, 0 }));
		Each(generated, [](const auto& blade) { assert(blade.position.y >= originY + 2048); });
		const auto bytes = Reader::SerializeCgidBytes(generated);
		auto concurrent = std::async(std::launch::async, [&] { return Generator::GenerateCell(ctx, farCell); });
		assert(bytes == Reader::SerializeCgidBytes(Generator::GenerateCell(ctx, farCell).value()));
		assert(bytes == Reader::SerializeCgidBytes(concurrent.get().value()));

		SeasonSwapCatalog swaps;
		swaps.ParseIni("[Winter]\nMeadow|CobbleRoad\n");
		const auto winter = scene.Context(Season::Winter, &swaps);
		assert(Generator::GenerateCell(winter, farCell)->shapes.empty());
		const auto root = fs::temp_directory_path() / ("grass-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		const auto dir = Generator::CacheDirectory(root, ctx, {});
		assert(dir.parent_path() == root / "grass" / "Tamriel");
		const auto composite = Generator::BuildContext(scene.index, scene.world, Season::Default, nullptr, "ParentLand");
		assert(composite.editorId == "Tamriel" && composite.landEditorId == "ParentLand");
		assert(dir != Generator::CacheDirectory(root, composite, {}));
		assert(dir != Generator::CacheDirectory(root, scene.Context(Season::Winter), {}));
		assert(dir != Generator::CacheDirectory(root, ctx, { 0.5f }));
		assert(dir != Generator::CacheDirectory(root, ctx, { 1, 20 }));
		scene.index.loadOrderFingerprint.bytes[0]++;
		assert(dir != Generator::CacheDirectory(root, scene.Context(), {}));
		for (const auto season : { Season::Spring, Season::Summer, Season::Autumn, Season::Winter })
			assert(Reader::BuildCgidFilename("Tamriel", 30, -25, season) ==
				   "Tamrielx0030y-025" + std::string(SeasonFileSuffix(season)) + ".cgid");
		const auto name = Reader::BuildCgidFilename(ctx.editorId, 30, -25);
		const auto path = dir / name;
		assert(Generator::SaveAtomic(path, generated));
		assert(!Generator::SaveAtomic(path, {}, false));
		assert(Reader::SerializeCgidBytes(Reader::LoadCellFromFile(path).value()) == bytes);
		assert(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}) == 1);
		fs::remove(path);
		GrassCacheProgress progress;
		std::stop_source cancel;
		cancel.request_stop();
		Generator::GenerateWorldspace(ctx, {}, dir, {}, progress, cancel.get_token());
		assert(progress.done == 0 && !fs::exists(path));
		Generator::GenerateWorldspace(ctx, {}, dir, root / "Grass", progress, {});
		assert(progress.done == 1 && progress.failed == 0 && fs::exists(path));
		assert(Reader::SerializeCgidBytes(Reader::LoadCellFromFile(root / "Grass" / name).value()) == bytes);
		VirtualFileSystem vfs;
		vfs.AddLooseRoot(root);
		assert(Generator::SaveAtomic(root / "grass" / "tamrielx0030y-025.cgid", generated));
		const auto fallback = Reader::LoadCellFromVfs(vfs, ctx.editorId, 30, -25, Season::Winter);
		assert(fallback && fallback->TotalInstanceCount() == generated.TotalInstanceCount());
		assert(Generator::SaveAtomic(root / "grass" / "tamrielx0030y-025.win.cgid", {}));
		const auto seasonal = Reader::LoadCellFromVfs(vfs, ctx.editorId, 30, -25, Season::Winter);
		assert(seasonal && seasonal->shapes.empty());
		fs::remove_all(root);
	}
}

int main()
{
	Binary();
	Terrain();
	Obstacles();
	LayersAndDisk();
	ParallelWorldspace();
	std::cout << "Grass binary, terrain, exclusions, seasons, repeatability and cache tests passed.\n";
}
