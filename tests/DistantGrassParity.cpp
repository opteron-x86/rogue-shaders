// Standalone C++20 test. Supply only the platform default and localization
// services so the same path validation and draw layout run on a Linux host.
#include <cassert>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#ifndef _WIN32
namespace streamlod::host
{
	const char* T(const char*, const char* fallback) { return fallback; }
	std::filesystem::path GetDefaultStreamLODCacheDir() { return std::filesystem::temp_directory_path() / "StreamLOD"; }
}
#endif

#include "../src/Features/StreamLOD/GpuDistantGrassManager.h"
#include "../src/Features/StreamLOD/HostBridge.h"

namespace
{
	using streamlod::adapter::DistantGrassDrawParamsCB;
	static_assert(sizeof(DistantGrassDrawParamsCB) == 80);
	static_assert(alignof(DistantGrassDrawParamsCB) == 16);
	static_assert(offsetof(DistantGrassDrawParamsCB, blendStart) == 16);
	static_assert(offsetof(DistantGrassDrawParamsCB, invBlendRange) == 20);
	static_assert(offsetof(DistantGrassDrawParamsCB, bladeWidthScale) == 36);
	static_assert(offsetof(DistantGrassDrawParamsCB, rootAO) == 60);
	static_assert(offsetof(DistantGrassDrawParamsCB, brightness) == 64);
	static_assert(offsetof(DistantGrassDrawParamsCB, saturation) == 68);
	static_assert(offsetof(DistantGrassDrawParamsCB, terrainBlend) == 72);
	static_assert(offsetof(DistantGrassDrawParamsCB, subsurfaceScale) == 76);

	void TestComplexGrass()
	{
		using streamlod::adapter::IsComplexGrass;
		constexpr float threshold = 0.15f;
		assert(IsComplexGrass(128.0f / 255, 128.0f / 255, 1.0f, false, threshold));
		assert(IsComplexGrass(0.8f, 0.5f, 0.9f, false, threshold));
		assert(!IsComplexGrass(0.5f, 0.5f, 1.0f, true, threshold));
		assert(!IsComplexGrass(1.0f, 1.0f, 1.0f, false, threshold));
		assert(!IsComplexGrass(0.2f, 0.6f, 0.1f, false, threshold));
		assert(!IsComplexGrass(0.5f, 0.5f, 0.0f, false, threshold));
		assert(!IsComplexGrass(1.0f, 0.5f, 0.5f, false, threshold));
		assert(!IsComplexGrass(0.5f, 0.5f, 0.9375f, false, 0.125f));
		assert(IsComplexGrass(0.5f, 0.5f, 0.9375f, false, threshold));
	}

	void TestAppearance()
	{
		struct Controls
		{
			float DistantGrassBrightness, DistantGrassSaturation, DistantGrassTerrainBlend;
			float DistantGrassSubsurfaceScale, DistantGrassRootAO, DistantGrassWidthScale;
			std::uint32_t DistantGrassCardResolution;
		};
		const auto check = [](float input, std::uint32_t resolution, const Controls& expected) {
			Controls values{ input, input, input, input, input, input, resolution };
			streamlod::adapter::ClampGrassAppearance(values);
			assert(values.DistantGrassBrightness == expected.DistantGrassBrightness);
			assert(values.DistantGrassSaturation == expected.DistantGrassSaturation);
			assert(values.DistantGrassTerrainBlend == expected.DistantGrassTerrainBlend);
			assert(values.DistantGrassSubsurfaceScale == expected.DistantGrassSubsurfaceScale);
			assert(values.DistantGrassRootAO == expected.DistantGrassRootAO);
			assert(values.DistantGrassWidthScale == expected.DistantGrassWidthScale);
			assert(values.DistantGrassCardResolution == expected.DistantGrassCardResolution);
		};
		check(-1, 256, { 0.25f, 0, 0, 0, 0, 0.5f, 256 });
		check(3, 512, { 2, 2, 1, 2, 1, 2, 512 });
		check(0.75f, 1024, { 0.75f, 0.75f, 0.75f, 0.75f, 0.75f, 0.75f, 256 });
		check(std::numeric_limits<float>::quiet_NaN(), 0, { 1, 1, 0.35f, 1, 0.40f, 1.12f, 256 });
	}

	void TestCacheDirectory()
	{
		namespace fs = std::filesystem;
		using namespace streamlod::host;
		const auto base = fs::temp_directory_path() /
		                  ("grass-parity-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		assert(fs::create_directory(base));
		const auto folder = base / "grass";
		const auto candidate = base / "unused" / ".." / "grass" / ".";
		std::string error;
		assert(!ValidateWritableCacheDir({}, error) && !error.empty());
		assert(!ValidateWritableCacheDir("relative/folder", error) && !error.empty());
		assert(ValidateWritableCacheDir(candidate, error) && error.empty());
		assert(fs::is_directory(folder) && fs::is_empty(folder));
		assert(!fs::exists(base / "unused"));
		SetStreamLODCacheDirOverride(candidate);
		assert(GetStreamLODCacheDirOverride() == folder && GetStreamLODCacheDir() == folder);

		const auto existing = folder / ".streamlod_write_test";
		std::ofstream(existing) << "preserve";
		assert(!ValidateWritableCacheDir(folder, error) && !error.empty());
		assert(fs::file_size(existing) == 8);
		assert(!ValidateWritableCacheDir(existing / "bad", error));
		assert(GetStreamLODCacheDir() == folder && GetStreamLODCacheDirOverride() == folder);
#ifdef __linux__
		assert(!ValidateWritableCacheDir("/proc", error) && !error.empty());
#endif
		SetStreamLODCacheDirOverride(existing);
		assert(GetStreamLODCacheDirOverride() == existing);
		assert(GetStreamLODCacheDir() == GetDefaultStreamLODCacheDir());
		SetStreamLODCacheDirOverride({});
		assert(GetStreamLODCacheDirOverride().empty());
		assert(GetStreamLODCacheDir() == GetDefaultStreamLODCacheDir());
		assert(fs::file_size(existing) == 8);
		fs::remove_all(base);
	}
}

int main()
{
	TestComplexGrass();
	TestAppearance();
	TestCacheDirectory();
}
