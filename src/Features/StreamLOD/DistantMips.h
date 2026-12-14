#pragma once

#include <DirectXTex.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>

namespace streamlod::adapter
{
	// Keep at least one mip. Preserve the original floor of four texels on
	// both axes, including long, narrow textures with a partial chain.
	inline std::size_t ClampMipChain(DirectX::TexMetadata& meta, std::uint32_t maxDim)
	{
		if (maxDim < 64 || meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1)
			return 0;

		std::size_t skip = 0;
		while (meta.mipLevels > 1 && (meta.width > maxDim || meta.height > maxDim) &&
			   meta.width >= 8 && meta.height >= 8) {
			meta.width >>= 1;
			meta.height >>= 1;
			--meta.mipLevels;
			++skip;
		}
		return skip;
	}

	// Block-compressed 2D DDS files store complete mip levels sequentially.
	// Use DirectXTex to parse both headers, compute pitches and own the
	// retained pixels. Leave conversions and nonstandard layouts to its loader.
	inline bool LoadCompressedMips(std::span<const std::uint8_t> bytes, std::uint32_t maxDim, DirectX::ScratchImage& result)
	{
		using namespace DirectX;
		TexMetadata meta{};
		DDSMetaData header{};
		if (FAILED(GetMetadataFromDDSMemoryEx(bytes.data(), bytes.size(), DDS_FLAGS_NONE, meta, &header)) ||
			!IsCompressed(meta.format) || meta.dimension != TEX_DIMENSION_TEXTURE2D ||
			meta.arraySize != 1 || meta.depth != 1 || meta.mipLevels == 0 || meta.mipLevels > 15 ||
			meta.width > 16384 || meta.height > 16384)
			return false;

		constexpr std::size_t baseSize = 4 + 124;  // Magic plus DDS_HEADER.
		constexpr std::size_t dx10Size = 20;
		std::size_t offset = baseSize + (header.IsDX10() ? dx10Size : 0);
		if (offset > bytes.size())
			return false;

		auto tail = meta;
		const auto skip = ClampMipChain(tail, maxDim);
		std::size_t start = offset;
		for (std::size_t mip = 0; mip < meta.mipLevels; ++mip) {
			std::size_t row = 0, slice = 0;
			if (FAILED(ComputePitch(meta.format, std::max<std::size_t>(1, meta.width >> mip),
					std::max<std::size_t>(1, meta.height >> mip), row, slice)) ||
				slice > bytes.size() - offset)
				return false;
			offset += slice;
			if (mip < skip)
				start = offset;
		}

		if (offset != bytes.size() || FAILED(result.Initialize(tail)) || result.GetPixelsSize() != offset - start)
			return false;
		std::memcpy(result.GetPixels(), bytes.data() + start, offset - start);
		return true;
	}

	inline DirectX::ScratchImage PrepareDistantMips(std::span<const std::uint8_t> bytes, std::uint32_t maxDim)
	{
		DirectX::ScratchImage result;
		if (bytes.empty() || LoadCompressedMips(bytes, maxDim, result))
			return result;

		DirectX::ScratchImage source;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
			return {};

		auto tail = source.GetMetadata();
		const auto skip = ClampMipChain(tail, maxDim);
		if (skip == 0 || FAILED(result.Initialize(tail)))
			return source;
		for (std::size_t i = 0; i < tail.mipLevels; ++i) {
			const auto* src = source.GetImage(i + skip, 0, 0);
			const auto* dst = result.GetImage(i, 0, 0);
			if (!src || !dst || dst->slicePitch != src->slicePitch || dst->rowPitch != src->rowPitch)
				return source;
			std::memcpy(dst->pixels, src->pixels, src->slicePitch);
		}
		return result;
	}
}
