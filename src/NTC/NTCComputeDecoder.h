#pragma once

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <mutex>
#include <string>
#include <winrt/base.h>

#include "Buffer.h"
#include "NTCFormat.h"

namespace ntc
{
	/**
	 * @brief Single decoded resident GPU texture produced from a neural texture archive.
	 *
	 * Owns the D3D11 Texture2D (and SRV) via Community Shaders' Texture2D wrapper and exposes
	 * a lightweight non-owning RE::BSGraphics::Texture descriptor for direct Skyrim shadowState binding.
	 */
	struct DecodedMap
	{
		MapSemantic semantic = MapSemantic::Unused;
		uint32_t width = 0u;
		uint32_t height = 0u;
		uint32_t mipLevels = 1u;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint64_t vramBytes = 0ull;
		eastl::unique_ptr<Texture2D> texture;
		RE::BSGraphics::Texture bsTexture{};

		/** @brief Returns true when this map has a valid resident D3D11 texture and SRV. */
		bool IsValid() const { return texture && texture->resource && texture->srv; }
	};

	/**
	 * @brief Complete decoded PBR material texture set (up to 4 resident GPU maps) with telemetry metadata.
	 */
	struct DecodedMaterialSet
	{
		std::string key;
		std::string backendUsed;
		uint32_t width = 0u;
		uint32_t height = 0u;
		uint64_t archiveBytes = 0ull;
		uint64_t equivalentBc7Bytes = 0ull;
		uint64_t uncompressedBytes = 0ull;
		uint64_t totalVramBytes = 0ull;
		double decodeMs = 0.0;
		uint32_t mapCount = 0u;
		std::array<DecodedMap, kMaxMaps> maps{};

		/** @brief Looks up a decoded map by PBR semantic, or returns nullptr if not present in this archive. */
		const DecodedMap* FindMap(MapSemantic a_semantic) const
		{
			for (uint32_t i = 0u; i < mapCount && i < kMaxMaps; ++i) {
				if (maps[i].semantic == a_semantic && maps[i].IsValid()) {
					return &maps[i];
				}
			}
			return nullptr;
		}
	};

	/**
	 * @brief GPU compute decoder for clean-room .rntc neural texture archives.
	 *
	 * Provides a universal D3D11 SM 5.0 compute pipeline (DecodeRNTC.cs.hlsl) that runs on every
	 * DX11/DX12 GPU, plus an optional DX12 SM 6.6 half-precision wave-optimized path
	 * (DX12/DecodeRNTC_SM66.cs.hlsl) driven through DX12Bridge + DX12ShaderCache when available.
	 */
	class NTCComputeDecoder
	{
	public:
		NTCComputeDecoder();
		~NTCComputeDecoder();

		NTCComputeDecoder(const NTCComputeDecoder&) = delete;
		NTCComputeDecoder& operator=(const NTCComputeDecoder&) = delete;

		/** @brief Initializes D3D11 constant buffer, samplers, and compiles the SM 5.0 compute shader. */
		bool Initialize();

		/** @brief Releases all D3D11 and optional DX12 pipeline resources. */
		void Shutdown();

		/** @brief Drops compiled D3D11 and DX12 shaders so they recompile on next use. */
		void ClearShaderCache();

		/** @brief Returns true when the baseline D3D11 SM 5.0 compute decoder is ready. */
		bool IsD3D11Ready() const { return d3d11Ready; }

		/** @brief Returns true when the optional DX12 SM 6.6 compute pipeline compiled and is ready. */
		bool IsDX12PipelineReady() const;

		/**
		 * @brief Decodes a validated RntcArchive on the GPU into resident D3D11 Texture2D maps with mips.
		 *
		 * @param a_archive Parsed and CRC-verified .rntc archive.
		 * @param a_key Logical identifier used for resource debug naming and logging.
		 * @param a_preferDX12 Attempt DX12 SM 6.6 dispatch via DX12Bridge when available before falling back to D3D11 SM 5.0.
		 * @param a_outSet Receives the newly decoded resident GPU material set on success.
		 * @param a_outError Optional diagnostic message on failure.
		 * @return True if GPU decode succeeded and at least one map was produced.
		 */
		bool DecodeArchive(
			const RntcArchive& a_archive,
			const std::string& a_key,
			bool a_preferDX12,
			std::shared_ptr<DecodedMaterialSet>& a_outSet,
			std::string* a_outError = nullptr);

	private:
		/** @brief Constant buffer layout mirrored in DecodeRNTC.cs.hlsl and DX12/DecodeRNTC_SM66.cs.hlsl (register b0). */
		struct alignas(16) DecodeCB
		{
			uint32_t OutputWidth = 0u;
			uint32_t OutputHeight = 0u;
			uint32_t OutChannels = 0u;
			uint32_t MapCount = 0u;

			float LeakyReluSlope = 0.0625f;
			float FineScale = 2.0f;
			float FineBias = -1.0f;
			float CoarseScale = 2.0f;

			float CoarseBias = -1.0f;
			uint32_t AddressClamp = 0u;
			uint32_t Map0Packed = 0u;
			uint32_t Map1Packed = 0u;

			uint32_t Map2Packed = 0u;
			uint32_t Map3Packed = 0u;
			float InvOutputDimX = 0.0f;
			float InvOutputDimY = 0.0f;

			float MapDefaultXY[4]{};
			float MapDefaultZW[4]{};
		};
		STATIC_ASSERT_ALIGNAS_16(DecodeCB);
		static_assert(sizeof(DecodeCB) == 96);

		struct DX12DecoderState;

		static uint32_t PackMapDescriptor(const MapDescriptor& a_desc);
		static DecodeCB BuildDecodeCB(const RntcHeader& a_header);
		static bool CreateOutputMapTexture(
			const MapDescriptor& a_desc,
			uint32_t a_width,
			uint32_t a_height,
			const std::string& a_debugName,
			bool a_createUav,
			DecodedMap& a_outMap,
			bool& a_outHasMips);

		bool DecodeD3D11(
			const RntcArchive& a_archive,
			const std::string& a_key,
			std::shared_ptr<DecodedMaterialSet>& a_outSet,
			std::string* a_outError);

		bool TryDecodeDX12(
			const RntcArchive& a_archive,
			const std::string& a_key,
			std::shared_ptr<DecodedMaterialSet>& a_outSet);

		mutable std::mutex decodeMutex;
		bool d3d11Ready = false;
		bool d3d11CompileAttempted = false;

		eastl::unique_ptr<ConstantBuffer> decodeCB;
		winrt::com_ptr<ID3D11SamplerState> linearWrapSampler;
		winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
		winrt::com_ptr<ID3D11ComputeShader> decodeCS;

		std::unique_ptr<DX12DecoderState> dx12State;
	};
}  // namespace ntc
