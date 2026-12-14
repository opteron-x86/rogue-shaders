// cl /std:c++20 /EHsc /Isrc DistantMips.cpp DirectXTex.lib
#define NOMINMAX
#include <d3d11.h>

#include "Features/StreamLOD/DistantMips.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace DirectX;
using namespace streamlod::adapter;

namespace
{
	void Check(bool ok, const char* reason)
	{
		if (!ok) {
			std::fprintf(stderr, "Failed %s\n", reason);
			std::exit(1);
		}
	}

	void Compare(const ScratchImage& source, std::span<const std::uint8_t> bytes, std::uint32_t limit)
	{
		const auto image = PrepareDistantMips(bytes, limit);
		const auto& meta = source.GetMetadata();
		std::size_t skip = 0;
		if (limit >= 64 && meta.arraySize == 1 && meta.dimension == TEX_DIMENSION_TEXTURE2D) {
			const auto* levels = source.GetImages();
			while (skip + 1 < meta.mipLevels &&
				   (levels[skip].width > limit || levels[skip].height > limit) &&
				   levels[skip + 1].width >= 4 && levels[skip + 1].height >= 4)
				++skip;
		}
		const auto& actual = image.GetMetadata();
		Check(actual.format == meta.format && actual.arraySize == meta.arraySize &&
				  actual.dimension == meta.dimension && actual.mipLevels == meta.mipLevels - skip &&
				  actual.width == source.GetImages()[skip].width && actual.height == source.GetImages()[skip].height &&
				  actual.miscFlags == meta.miscFlags && actual.miscFlags2 == meta.miscFlags2,
			"changed metadata");
		Check(image.GetImageCount() == source.GetImageCount() - skip, "wrong mip count");
		for (std::size_t i = 0; i < image.GetImageCount(); ++i) {
			const auto& x = image.GetImages()[i];
			const auto& y = source.GetImages()[i + skip];
			Check(x.width == y.width && x.height == y.height && x.rowPitch == y.rowPitch && x.slicePitch == y.slicePitch, "layout");
			Check(std::memcmp(x.pixels, y.pixels, x.slicePitch) == 0, "changed pixels");
		}
	}
}

int main()
{
	Check(PrepareDistantMips({}, 256).GetImageCount() == 0, "empty input");
	const std::array formats{
		DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC5_SNORM,
		DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8_UNORM
	};
	struct Shape
	{
		std::size_t width, height, layers, mips;
	};
	const std::array cases{
		Shape{ 1024, 1024, 1, 0 }, Shape{ 512, 96, 1, 3 }, Shape{ 8, 2048, 1, 0 },
		Shape{ 4, 2048, 1, 0 }, Shape{ 12, 20, 1, 1 }, Shape{ 401, 233, 1, 0 },
		Shape{ 128, 128, 6, 0 }, Shape{ 512, 256, 3, 0 }
	};
	unsigned exact = 0, compressed = 0;
	for (auto fmt : formats) {
		for (auto shape : cases) {
			ScratchImage input;
			const auto created = shape.layers == 6 ? input.InitializeCube(fmt, shape.width, shape.height, 1, shape.mips) :
			                                         input.Initialize2D(fmt, shape.width, shape.height, shape.layers, shape.mips);
			Check(SUCCEEDED(created), "creating fixture");
			std::uint32_t seed = 150;
			for (std::size_t i = 0; i < input.GetPixelsSize(); ++i) {
				seed = seed * 1664525u + 1013904223u;
				input.GetPixels()[i] = static_cast<std::uint8_t>(seed >> 24);
			}
			for (auto flags : { DDS_FLAGS_NONE, DDS_FLAGS_FORCE_DX10_EXT }) {
				Blob blob;
				Check(SUCCEEDED(SaveToDDSMemory(input.GetImages(), input.GetImageCount(), input.GetMetadata(), flags, blob)), "encoding fixture");
				const std::span bytes(static_cast<const std::uint8_t*>(blob.GetBufferPointer()), blob.GetBufferSize());
				ScratchImage reference, fast;
				Check(SUCCEEDED(LoadFromDDSMemory(bytes.data(), bytes.size(), DDS_FLAGS_NONE, nullptr, reference)), "reference");
				if (IsCompressed(fmt) && shape.layers == 1) {
					Check(LoadCompressedMips(bytes, 64, fast), "fast path not exercised");
					++compressed;
				}
				for (auto limit : { 32u, 64u, 127u, 256u, 512u, 1024u }) {
					Compare(reference, bytes, limit);
					++exact;
				}
				for (const auto len : { std::size_t{ 4 }, std::size_t{ 124 }, bytes.size() - 1 })
					Check(!LoadCompressedMips(bytes.first(len), 64, fast), "truncated DDS");
				std::vector<std::uint8_t> padded(bytes.begin(), bytes.end());
				padded.push_back(0);
				Check(!LoadCompressedMips(padded, 64, fast), "unexpected payload length");
				Compare(reference, padded, 128);
			}
		}
	}
	std::printf("%u exact mip comparisons, %u compressed fast path cases\n", exact, compressed);
}
