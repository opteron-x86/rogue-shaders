#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ntc
{
	inline constexpr uint32_t kRntcMagic = 0x43544E52u;  ///< 'RNTC' little-endian container magic
	inline constexpr uint16_t kRntcVersionMajor = 1u;
	inline constexpr uint16_t kRntcVersionMinor = 0u;

	inline constexpr uint32_t kLatentChannels = 8u;
	inline constexpr uint32_t kMlpInputDim = 16u;
	inline constexpr uint32_t kMlpHiddenDim = 16u;
	inline constexpr uint32_t kMaxOutputChannels = 16u;
	inline constexpr uint32_t kMaxMaps = 4u;

	/// 2-layer MLP (16 -> 16 -> 16 max): W0(256) + b0(16) + W1(256) + b1(16) = 544 FP16 values = 1,088 bytes.
	inline constexpr uint32_t kMlpW0HalfCount = kMlpHiddenDim * kMlpInputDim;
	inline constexpr uint32_t kMlpB0HalfCount = kMlpHiddenDim;
	inline constexpr uint32_t kMlpW1HalfCount = kMaxOutputChannels * kMlpHiddenDim;
	inline constexpr uint32_t kMlpB1HalfCount = kMaxOutputChannels;
	inline constexpr uint32_t kMlpWeightHalfCount = kMlpW0HalfCount + kMlpB0HalfCount + kMlpW1HalfCount + kMlpB1HalfCount;
	inline constexpr uint32_t kMlpWeightWordCount = kMlpWeightHalfCount / 2u;
	inline constexpr uint32_t kMlpWeightByteSize = kMlpWeightHalfCount * sizeof(uint16_t);

	inline constexpr uint32_t kMinTextureDimension = 8u;
	inline constexpr uint32_t kMaxTextureDimension = 8192u;
	inline constexpr uint32_t kMaxArchiveBytes = 128u * 1024u * 1024u;

	/** @brief PBR texture slot semantic carried inside a .rntc archive. */
	enum class MapSemantic : uint8_t
	{
		Unused = 0,
		Albedo = 1,
		Normal = 2,
		RMAOS = 3,
		Height = 4,
		Emissive = 5
	};

	/** @brief Per-map decode flags packed into MapDescriptor::flags. */
	enum MapFlags : uint8_t
	{
		MapFlag_None = 0u,
		MapFlag_SRGB = 1u << 0u,                ///< Create SRV as R8G8B8A8_UNORM_SRGB (UAV remains UNORM)
		MapFlag_ReconstructNormalZ = 1u << 1u,  ///< 2-channel XY normal -> compute Z = sqrt(1 - x^2 - y^2)
		MapFlag_GenerateMips = 1u << 2u         ///< Generate full D3D11 mip chain after compute decode
	};

	/** @brief Archive-wide decode flags packed into RntcHeader::flags. */
	enum ArchiveFlags : uint32_t
	{
		ArchiveFlag_None = 0u,
		ArchiveFlag_ClampAddress = 1u << 0u,  ///< Clamp latent grid UVs instead of seamless wrap
		ArchiveFlag_GenerateMips = 1u << 1u   ///< Default mip generation enabled for decoded outputs
	};

#pragma pack(push, 1)
	/**
	 * @brief Fixed 16-byte descriptor mapping a slice of MLP output channels to a resident GPU texture.
	 */
	struct MapDescriptor
	{
		uint8_t semantic = 0u;                   ///< MapSemantic value
		uint8_t channelOffset = 0u;              ///< First MLP output channel [0..15]
		uint8_t channelCount = 0u;               ///< Number of channels consumed [1..4]
		uint8_t flags = 0u;                      ///< Bitmask of MapFlags
		uint32_t dxgiFormat = 0u;                ///< Optional target DXGI_FORMAT (0 = auto from semantic/flags)
		float defaultValue[2] = { 0.0f, 1.0f };  ///< Fill values for unused channels ([0]=B/G fill, [1]=alpha fill)
	};
	static_assert(sizeof(MapDescriptor) == 16);

	/**
	 * @brief Binary header (128 bytes) for a .rntc Rogue Neural Texture Container archive.
	 *
	 * Payload layout immediately following this header (exact size = payloadByteSize):
	 *   1. mlpWeights  : 544 little-endian IEEE-754 binary16 values (1,088 bytes)
	 *                    order: W0[16][16], b0[16], W1[16][16], b1[16]
	 *   2. fineGrid0   : fineWidth * fineHeight * 4 bytes (UNORM8 RGBA, latent ch 0..3)
	 *   3. fineGrid1   : fineWidth * fineHeight * 4 bytes (UNORM8 RGBA, latent ch 4..7)
	 *   4. coarseGrid0 : coarseWidth * coarseHeight * 4 bytes (UNORM8 RGBA, latent ch 8..11)
	 *   5. coarseGrid1 : coarseWidth * coarseHeight * 4 bytes (UNORM8 RGBA, latent ch 12..15)
	 */
	struct RntcHeader
	{
		uint32_t magic = kRntcMagic;
		uint16_t versionMajor = kRntcVersionMajor;
		uint16_t versionMinor = kRntcVersionMinor;
		uint32_t headerSize = 128u;
		uint32_t flags = ArchiveFlag_GenerateMips;

		uint32_t width = 0u;
		uint32_t height = 0u;
		uint16_t fineWidth = 0u;
		uint16_t fineHeight = 0u;
		uint16_t coarseWidth = 0u;
		uint16_t coarseHeight = 0u;

		uint8_t latentChannels = static_cast<uint8_t>(kLatentChannels);
		uint8_t mlpHiddenDim = static_cast<uint8_t>(kMlpHiddenDim);
		uint8_t outChannels = 0u;
		uint8_t mapCount = 0u;

		float leakyReluSlope = 0.0625f;
		float fineScale = 2.0f;
		float fineBias = -1.0f;
		float coarseScale = 2.0f;
		float coarseBias = -1.0f;

		uint32_t payloadCrc32 = 0u;
		uint32_t payloadByteSize = 0u;

		MapDescriptor maps[kMaxMaps]{};
	};
#pragma pack(pop)

	static_assert(sizeof(RntcHeader) == 128);
	static_assert(offsetof(RntcHeader, magic) == 0x00);
	static_assert(offsetof(RntcHeader, width) == 0x10);
	static_assert(offsetof(RntcHeader, fineWidth) == 0x18);
	static_assert(offsetof(RntcHeader, latentChannels) == 0x20);
	static_assert(offsetof(RntcHeader, leakyReluSlope) == 0x24);
	static_assert(offsetof(RntcHeader, payloadCrc32) == 0x38);
	static_assert(offsetof(RntcHeader, maps) == 0x40);

	/** @brief Returns a human-readable ASCII name for a MapSemantic enum value. */
	inline const char* MapSemanticName(MapSemantic a_semantic)
	{
		switch (a_semantic) {
		case MapSemantic::Albedo:
			return "Albedo";
		case MapSemantic::Normal:
			return "Normal";
		case MapSemantic::RMAOS:
			return "RMAOS";
		case MapSemantic::Height:
			return "Height";
		case MapSemantic::Emissive:
			return "Emissive";
		default:
			return "Unused";
		}
	}

	/** @brief Standard IEEE 802.3 CRC32 (matches Python zlib.crc32). */
	inline uint32_t ComputeCRC32(const uint8_t* a_data, size_t a_size)
	{
		static const auto kTable = []() {
			std::array<uint32_t, 256> table{};
			for (uint32_t i = 0u; i < 256u; ++i) {
				uint32_t c = i;
				for (uint32_t bit = 0u; bit < 8u; ++bit) {
					c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
				}
				table[i] = c;
			}
			return table;
		}();

		uint32_t crc = 0xFFFFFFFFu;
		for (size_t i = 0u; i < a_size; ++i) {
			crc = kTable[(crc ^ a_data[i]) & 0xFFu] ^ (crc >> 8u);
		}
		return crc ^ 0xFFFFFFFFu;
	}

	/** @brief Portable IEEE-754 float32 -> binary16 (round-to-nearest-even) encoder. */
	inline uint16_t FloatToHalf(float a_value)
	{
		uint32_t bits = 0u;
		std::memcpy(&bits, &a_value, sizeof(bits));

		const uint32_t sign = (bits >> 16u) & 0x8000u;
		const int32_t exp = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127;
		const uint32_t mant = bits & 0x007FFFFFu;

		if (exp == 128) {
			// Inf or NaN
			return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 0x0200u : 0u));
		}
		if (exp > 15) {
			// Overflow -> clamp to max finite FP16 (65504)
			return static_cast<uint16_t>(sign | 0x7BFFu);
		}
		if (exp >= -14) {
			// Normal FP16 with round-to-nearest-even
			const uint32_t halfExp = static_cast<uint32_t>(exp + 15) << 10u;
			const uint32_t roundBit = (mant >> 12u) & 1u;
			const uint32_t sticky = (mant & 0x0FFFu) != 0u ? 1u : 0u;
			uint32_t halfMant = mant >> 13u;
			if (roundBit && (sticky || (halfMant & 1u))) {
				++halfMant;
				if (halfMant == 0x400u) {
					return static_cast<uint16_t>(sign | (halfExp + 0x0400u));
				}
			}
			return static_cast<uint16_t>(sign | halfExp | halfMant);
		}
		if (exp >= -24) {
			// Subnormal FP16
			const uint32_t shift = static_cast<uint32_t>(-14 - exp);
			const uint32_t fullMant = 0x00800000u | mant;
			const uint32_t halfMant = fullMant >> (shift + 13u);
			return static_cast<uint16_t>(sign | halfMant);
		}
		return static_cast<uint16_t>(sign);
	}

	/** @brief Portable IEEE-754 binary16 -> float32 decoder. */
	inline float HalfToFloat(uint16_t a_half)
	{
		const uint32_t sign = static_cast<uint32_t>(a_half & 0x8000u) << 16u;
		const uint32_t exp = (a_half >> 10u) & 0x1Fu;
		const uint32_t mant = a_half & 0x03FFu;

		uint32_t bits = 0u;
		if (exp == 0u) {
			if (mant == 0u) {
				bits = sign;
			} else {
				uint32_t m = mant;
				int32_t e = -14;
				while ((m & 0x0400u) == 0u) {
					m <<= 1u;
					--e;
				}
				m &= 0x03FFu;
				bits = sign | (static_cast<uint32_t>(e + 127) << 23u) | (m << 13u);
			}
		} else if (exp == 31u) {
			bits = sign | 0x7F800000u | (mant << 13u);
		} else {
			bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
		}

		float out = 0.0f;
		std::memcpy(&out, &bits, sizeof(out));
		return out;
	}

	/** @brief Computes the exact expected payload byte size from a validated RntcHeader. */
	inline uint64_t ExpectedPayloadSize(const RntcHeader& a_header)
	{
		const uint64_t finePlaneBytes = static_cast<uint64_t>(a_header.fineWidth) * static_cast<uint64_t>(a_header.fineHeight) * 4ull;
		const uint64_t coarsePlaneBytes = static_cast<uint64_t>(a_header.coarseWidth) * static_cast<uint64_t>(a_header.coarseHeight) * 4ull;
		return static_cast<uint64_t>(kMlpWeightByteSize) + (finePlaneBytes * 2ull) + (coarsePlaneBytes * 2ull);
	}

	/** @brief Validates header fields, dimensions, channel ranges, and payload size bounds. */
	inline bool ValidateHeader(const RntcHeader& a_header, std::string* a_outError = nullptr)
	{
		auto fail = [&](const char* a_msg) {
			if (a_outError) {
				*a_outError = a_msg;
			}
			return false;
		};

		if (a_header.magic != kRntcMagic) {
			return fail("Invalid RNTC magic header");
		}
		if (a_header.versionMajor != kRntcVersionMajor) {
			return fail("Unsupported RNTC major version");
		}
		if (a_header.headerSize != sizeof(RntcHeader)) {
			return fail("Unexpected RNTC header size");
		}
		if (a_header.width < kMinTextureDimension || a_header.height < kMinTextureDimension ||
			a_header.width > kMaxTextureDimension || a_header.height > kMaxTextureDimension) {
			return fail("RNTC output dimensions out of supported range");
		}
		if (a_header.fineWidth == 0u || a_header.fineHeight == 0u ||
			a_header.coarseWidth == 0u || a_header.coarseHeight == 0u ||
			a_header.fineWidth > kMaxTextureDimension || a_header.fineHeight > kMaxTextureDimension ||
			a_header.coarseWidth > kMaxTextureDimension || a_header.coarseHeight > kMaxTextureDimension) {
			return fail("RNTC latent grid dimensions out of supported range");
		}
		if (a_header.latentChannels != kLatentChannels || a_header.mlpHiddenDim != kMlpHiddenDim) {
			return fail("Unsupported RNTC MLP geometry");
		}
		if (a_header.outChannels == 0u || a_header.outChannels > kMaxOutputChannels) {
			return fail("RNTC output channel count out of range (1..16)");
		}
		if (a_header.mapCount == 0u || a_header.mapCount > kMaxMaps) {
			return fail("RNTC map count out of range (1..4)");
		}
		if (!std::isfinite(a_header.leakyReluSlope) ||
			!std::isfinite(a_header.fineScale) || !std::isfinite(a_header.fineBias) ||
			!std::isfinite(a_header.coarseScale) || !std::isfinite(a_header.coarseBias)) {
			return fail("Non-finite RNTC scale/bias/activation parameter");
		}

		for (uint32_t m = 0u; m < a_header.mapCount; ++m) {
			const auto& desc = a_header.maps[m];
			if (desc.semantic == static_cast<uint8_t>(MapSemantic::Unused)) {
				return fail("Active RNTC map descriptor has Unused semantic");
			}
			if (desc.channelCount == 0u || desc.channelCount > 4u) {
				return fail("RNTC map descriptor channelCount out of range (1..4)");
			}
			if (static_cast<uint32_t>(desc.channelOffset) + static_cast<uint32_t>(desc.channelCount) > kMaxOutputChannels) {
				return fail("RNTC map descriptor channel range exceeds 16");
			}
		}

		const uint64_t expectedPayload = ExpectedPayloadSize(a_header);
		if (expectedPayload != static_cast<uint64_t>(a_header.payloadByteSize) ||
			expectedPayload + sizeof(RntcHeader) > kMaxArchiveBytes) {
			return fail("RNTC payload size mismatch or exceeds archive limit");
		}

		return true;
	}

	/**
	 * @brief Estimates equivalent mipmapped BC7/BC5/BC4 DDS disk footprint for telemetry comparison.
	 *
	 * Assumes 1 byte/pixel for BC7 (Albedo/Normal/RMAOS) and 0.5 bytes/pixel for BC4 (1-channel Height),
	 * scaled by 4/3 for a full mipmap chain.
	 */
	inline uint64_t EstimateEquivalentBC7Bytes(const RntcHeader& a_header)
	{
		const uint64_t pixels = static_cast<uint64_t>(a_header.width) * static_cast<uint64_t>(a_header.height);
		uint64_t totalBytes = 0ull;
		for (uint32_t m = 0u; m < a_header.mapCount; ++m) {
			const auto& desc = a_header.maps[m];
			// 1-channel height maps typically compress as BC4 (4 bpp = 0.5 B/px); others as BC7/BC5 (8 bpp = 1 B/px).
			const uint64_t baseBytes = (desc.channelCount == 1u) ? (pixels / 2ull) : pixels;
			const uint64_t mipBytes = (desc.flags & MapFlag_GenerateMips) ? ((baseBytes * 4ull) / 3ull) : baseBytes;
			totalBytes += mipBytes + 148ull;  // DX10 DDS header
		}
		return totalBytes;
	}

	/** @brief Estimates equivalent uncompressed RGBA8 mipmapped footprint for VRAM/raw comparison. */
	inline uint64_t EstimateUncompressedBytes(const RntcHeader& a_header)
	{
		const uint64_t pixels = static_cast<uint64_t>(a_header.width) * static_cast<uint64_t>(a_header.height);
		uint64_t totalBytes = 0ull;
		for (uint32_t m = 0u; m < a_header.mapCount; ++m) {
			const uint64_t baseBytes = pixels * 4ull;
			totalBytes += (a_header.maps[m].flags & MapFlag_GenerateMips) ? ((baseBytes * 4ull) / 3ull) : baseBytes;
		}
		return totalBytes;
	}

	/**
	 * @brief In-memory parsed representation of a .rntc neural texture archive.
	 */
	struct RntcArchive
	{
		RntcHeader header{};
		std::array<uint32_t, kMlpWeightWordCount> packedWeights{};
		std::vector<uint8_t> fineGrid0;    ///< fineWidth * fineHeight * 4 (RGBA8 UNORM)
		std::vector<uint8_t> fineGrid1;    ///< fineWidth * fineHeight * 4 (RGBA8 UNORM)
		std::vector<uint8_t> coarseGrid0;  ///< coarseWidth * coarseHeight * 4 (RGBA8 UNORM)
		std::vector<uint8_t> coarseGrid1;  ///< coarseWidth * coarseHeight * 4 (RGBA8 UNORM)

		/** @brief Total on-disk archive byte size (header + payload). */
		uint64_t GetArchiveByteSize() const
		{
			return sizeof(RntcHeader) + ExpectedPayloadSize(header);
		}

		/** @brief Parses and CRC-validates raw .rntc bytes into a structured RntcArchive. */
		static bool Parse(const uint8_t* a_bytes, size_t a_size, RntcArchive& a_out, std::string* a_outError = nullptr)
		{
			auto fail = [&](const char* a_msg) {
				if (a_outError) {
					*a_outError = a_msg;
				}
				return false;
			};

			if (!a_bytes || a_size < sizeof(RntcHeader)) {
				return fail("Buffer too small for RNTC header");
			}

			RntcHeader hdr{};
			std::memcpy(&hdr, a_bytes, sizeof(RntcHeader));
			if (!ValidateHeader(hdr, a_outError)) {
				return false;
			}

			const size_t totalRequired = sizeof(RntcHeader) + static_cast<size_t>(hdr.payloadByteSize);
			if (a_size < totalRequired) {
				return fail("Truncated RNTC payload");
			}

			const uint8_t* payload = a_bytes + sizeof(RntcHeader);
			const uint32_t computedCrc = ComputeCRC32(payload, static_cast<size_t>(hdr.payloadByteSize));
			if (computedCrc != hdr.payloadCrc32) {
				return fail("RNTC payload CRC32 mismatch (corrupt archive)");
			}

			const size_t finePlaneBytes = static_cast<size_t>(hdr.fineWidth) * static_cast<size_t>(hdr.fineHeight) * 4u;
			const size_t coarsePlaneBytes = static_cast<size_t>(hdr.coarseWidth) * static_cast<size_t>(hdr.coarseHeight) * 4u;

			size_t offset = 0u;
			a_out.header = hdr;
			std::memcpy(a_out.packedWeights.data(), payload + offset, kMlpWeightByteSize);
			offset += kMlpWeightByteSize;

			a_out.fineGrid0.assign(payload + offset, payload + offset + finePlaneBytes);
			offset += finePlaneBytes;
			a_out.fineGrid1.assign(payload + offset, payload + offset + finePlaneBytes);
			offset += finePlaneBytes;
			a_out.coarseGrid0.assign(payload + offset, payload + offset + coarsePlaneBytes);
			offset += coarsePlaneBytes;
			a_out.coarseGrid1.assign(payload + offset, payload + offset + coarsePlaneBytes);

			return true;
		}

		/** @brief Serializes this archive into canonical .rntc bytes with a freshly computed CRC32. */
		bool Serialize(std::vector<uint8_t>& a_outBytes, std::string* a_outError = nullptr) const
		{
			const size_t finePlaneBytes = static_cast<size_t>(header.fineWidth) * static_cast<size_t>(header.fineHeight) * 4u;
			const size_t coarsePlaneBytes = static_cast<size_t>(header.coarseWidth) * static_cast<size_t>(header.coarseHeight) * 4u;

			if (fineGrid0.size() != finePlaneBytes || fineGrid1.size() != finePlaneBytes ||
				coarseGrid0.size() != coarsePlaneBytes || coarseGrid1.size() != coarsePlaneBytes) {
				if (a_outError) {
					*a_outError = "Latent grid buffer size mismatch during RNTC serialization";
				}
				return false;
			}

			RntcHeader hdr = header;
			hdr.magic = kRntcMagic;
			hdr.versionMajor = kRntcVersionMajor;
			hdr.versionMinor = kRntcVersionMinor;
			hdr.headerSize = static_cast<uint32_t>(sizeof(RntcHeader));
			hdr.payloadByteSize = static_cast<uint32_t>(ExpectedPayloadSize(hdr));

			if (!ValidateHeader(hdr, a_outError)) {
				return false;
			}

			a_outBytes.resize(sizeof(RntcHeader) + static_cast<size_t>(hdr.payloadByteSize));
			uint8_t* payload = a_outBytes.data() + sizeof(RntcHeader);
			size_t offset = 0u;

			std::memcpy(payload + offset, packedWeights.data(), kMlpWeightByteSize);
			offset += kMlpWeightByteSize;
			std::memcpy(payload + offset, fineGrid0.data(), finePlaneBytes);
			offset += finePlaneBytes;
			std::memcpy(payload + offset, fineGrid1.data(), finePlaneBytes);
			offset += finePlaneBytes;
			std::memcpy(payload + offset, coarseGrid0.data(), coarsePlaneBytes);
			offset += coarsePlaneBytes;
			std::memcpy(payload + offset, coarseGrid1.data(), coarsePlaneBytes);

			hdr.payloadCrc32 = ComputeCRC32(payload, static_cast<size_t>(hdr.payloadByteSize));
			std::memcpy(a_outBytes.data(), &hdr, sizeof(RntcHeader));
			return true;
		}
	};

	/**
	 * @brief Constructs a deterministic in-memory 4-map PBR .rntc synthetic test material
	 *        (Dwemer gilded masonry: Albedo + Normal + RMAOS + Height) for live in-game GPU self-testing.
	 *
	 * Exercises both fine (W/4) and coarse (W/8) 8-channel latent grids, all 16 hidden LeakyReLU neurons,
	 * FP16 weight unpacking, multi-map output writes, and tangent-space Normal-Z reconstruction.
	 */
	inline RntcArchive BuildSyntheticTestArchive(uint32_t a_width = 512u, uint32_t a_height = 512u)
	{
		const uint32_t width = std::clamp(a_width, 64u, 2048u);
		const uint32_t height = std::clamp(a_height, 64u, 2048u);
		const uint16_t fineW = static_cast<uint16_t>(std::max(8u, (width + 3u) / 4u));
		const uint16_t fineH = static_cast<uint16_t>(std::max(8u, (height + 3u) / 4u));
		const uint16_t coarseW = static_cast<uint16_t>(std::max(4u, (width + 7u) / 8u));
		const uint16_t coarseH = static_cast<uint16_t>(std::max(4u, (height + 7u) / 8u));

		RntcArchive archive{};
		auto& h = archive.header;
		h.magic = kRntcMagic;
		h.versionMajor = kRntcVersionMajor;
		h.versionMinor = kRntcVersionMinor;
		h.headerSize = sizeof(RntcHeader);
		h.flags = ArchiveFlag_GenerateMips;
		h.width = width;
		h.height = height;
		h.fineWidth = fineW;
		h.fineHeight = fineH;
		h.coarseWidth = coarseW;
		h.coarseHeight = coarseH;
		h.latentChannels = static_cast<uint8_t>(kLatentChannels);
		h.mlpHiddenDim = static_cast<uint8_t>(kMlpHiddenDim);
		h.outChannels = 10u;
		h.mapCount = 4u;
		h.leakyReluSlope = 0.0625f;
		h.fineScale = 2.0f;
		h.fineBias = -1.0f;
		h.coarseScale = 2.0f;
		h.coarseBias = -1.0f;

		// Map 0: Albedo RGB (ch 0..2), sRGB + mipmapped
		h.maps[0] = { static_cast<uint8_t>(MapSemantic::Albedo), 0u, 3u,
			static_cast<uint8_t>(MapFlag_SRGB | MapFlag_GenerateMips), 0u, { 0.0f, 1.0f } };
		// Map 1: Normal XY (ch 3..4) with GPU Z reconstruction
		h.maps[1] = { static_cast<uint8_t>(MapSemantic::Normal), 3u, 2u,
			static_cast<uint8_t>(MapFlag_ReconstructNormalZ | MapFlag_GenerateMips), 0u, { 0.5f, 1.0f } };
		// Map 2: RMAOS RGBA (ch 5..8)
		h.maps[2] = { static_cast<uint8_t>(MapSemantic::RMAOS), 5u, 4u,
			static_cast<uint8_t>(MapFlag_GenerateMips), 0u, { 0.0f, 1.0f } };
		// Map 3: Height R (ch 9)
		h.maps[3] = { static_cast<uint8_t>(MapSemantic::Height), 9u, 1u,
			static_cast<uint8_t>(MapFlag_GenerateMips), 0u, { 0.0f, 1.0f } };

		// Analytical FP16 MLP weights:
		// Layer 0 maps latent inputs x[0..15] in [-1, 1] -> h[0..15] with LeakyReLU.
		// Neurons 0..13 pass scaled/shifted latent channels into [0, 1]; neurons 14..15 compute
		// non-linear metallic wear & specular highlight masks.
		std::array<float, kMlpWeightHalfCount> weights{};
		auto setW0 = [&](uint32_t j, uint32_t i, float v) { weights[j * kMlpInputDim + i] = v; };
		auto setB0 = [&](uint32_t j, float v) { weights[kMlpW0HalfCount + j] = v; };
		auto setW1 = [&](uint32_t k, uint32_t j, float v) { weights[kMlpW0HalfCount + kMlpB0HalfCount + k * kMlpHiddenDim + j] = v; };
		auto setB1 = [&](uint32_t k, float v) { weights[kMlpW0HalfCount + kMlpB0HalfCount + kMlpW1HalfCount + k] = v; };

		for (uint32_t j = 0u; j < 14u; ++j) {
			setW0(j, j, 0.5f);
			setB0(j, 0.5f);
		}
		// Neuron 14: non-linear gilded brass inlay mask (gold_mask - 0.35 * wear)
		setW0(14u, 1u, 0.75f);
		setW0(14u, 4u, -0.25f);
		setW0(14u, 11u, 0.20f);
		setB0(14u, -0.10f);
		// Neuron 15: raised stone highlight mask (brick_mask + coarse_tint - mortar)
		setW0(15u, 0u, 0.65f);
		setW0(15u, 6u, 0.25f);
		setW0(15u, 12u, 0.15f);
		setB0(15u, 0.05f);

		// Output 0..2: Albedo RGB (warm sandstone/slate base + macro tint + Dwemer brass inlay + fine grain)
		// R
		setW1(0u, 0u, 0.24f);   // brick face vs mortar
		setW1(0u, 4u, 0.10f);   // micro grain
		setW1(0u, 8u, 0.16f);   // coarse red/ochre macro variation
		setW1(0u, 14u, 0.52f);  // brass inlay warm gold R
		setW1(0u, 15u, 0.08f);  // stone highlight
		setB1(0u, 0.14f);
		// G
		setW1(1u, 0u, 0.21f);
		setW1(1u, 4u, 0.09f);
		setW1(1u, 9u, 0.15f);   // coarse green/moss patina
		setW1(1u, 14u, 0.38f);  // brass inlay gold G
		setW1(1u, 15u, 0.07f);
		setB1(1u, 0.13f);
		// B
		setW1(2u, 0u, 0.18f);
		setW1(2u, 4u, 0.08f);
		setW1(2u, 10u, 0.16f);  // coarse cool slate variation
		setW1(2u, 14u, 0.08f);  // brass has low B
		setW1(2u, 15u, 0.06f);
		setB1(2u, 0.12f);

		// Output 3..4: Normal XY (centered at 0.5)
		setW1(3u, 2u, 0.80f);
		setW1(3u, 4u, 0.10f);
		setB1(3u, 0.05f);
		setW1(4u, 3u, 0.80f);
		setW1(4u, 7u, 0.10f);
		setB1(4u, 0.05f);

		// Output 5..8: RMAOS (R=Roughness, G=Metallic, B=AO, A=Specular)
		// Roughness: rough mortar (0.85), medium stone (0.55), smooth brass (0.22)
		setW1(5u, 0u, -0.25f);
		setW1(5u, 11u, 0.20f);
		setW1(5u, 14u, -0.45f);
		setB1(5u, 0.78f);
		// Metallic: high on gilded brass inlay
		setW1(6u, 14u, 1.15f);
		setB1(6u, 0.0f);
		// Ambient Occlusion: darkened in mortar crevices
		setW1(7u, 0u, 0.45f);
		setW1(7u, 6u, 0.35f);
		setB1(7u, 0.25f);
		// Specular level (dielectric F0 ~0.5 -> 0.04)
		setW1(8u, 12u, 0.15f);
		setW1(8u, 14u, 0.20f);
		setB1(8u, 0.45f);

		// Output 9: Height / Displacement
		setW1(9u, 0u, 0.48f);
		setW1(9u, 5u, 0.28f);
		setW1(9u, 13u, 0.22f);
		setB1(9u, 0.08f);

		// Pack FP16 weights into uint32 words
		for (uint32_t w = 0u; w < kMlpWeightWordCount; ++w) {
			const uint16_t lo = FloatToHalf(weights[w * 2u]);
			const uint16_t hi = FloatToHalf(weights[w * 2u + 1u]);
			archive.packedWeights[w] = static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16u);
		}

		auto toUnorm8 = [](float v) -> uint8_t {
			const float clamped = std::clamp(v * 0.5f + 0.5f, 0.0f, 1.0f);
			return static_cast<uint8_t>(std::lround(clamped * 255.0f));
		};

		// Populate fine latent grid (W/4 x H/4): tiled masonry bricks + gilded Dwemer medallions + bevel normals
		archive.fineGrid0.resize(static_cast<size_t>(fineW) * static_cast<size_t>(fineH) * 4u);
		archive.fineGrid1.resize(static_cast<size_t>(fineW) * static_cast<size_t>(fineH) * 4u);
		constexpr float kTwoPi = 6.28318530718f;

		for (uint32_t y = 0u; y < fineH; ++y) {
			const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(fineH);
			const float rowF = v * 8.0f;
			const int rowIdx = static_cast<int>(std::floor(rowF));
			const float fy = rowF - std::floor(rowF);

			for (uint32_t x = 0u; x < fineW; ++x) {
				const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(fineW);
				const float colF = u * 4.0f + ((rowIdx & 1) ? 0.5f : 0.0f);
				const float fx = colF - std::floor(colF);

				const float edgeX = std::min(fx, 1.0f - fx);
				const float edgeY = std::min(fy, 1.0f - fy);
				const float mortar = std::min(edgeX * 14.0f, edgeY * 10.0f);
				const float brickMask = std::clamp((mortar - 0.35f) * 3.0f, 0.0f, 1.0f) * 2.0f - 1.0f;

				// Gilded geometric ring inlay centered inside each brick
				const float dx = (fx - 0.5f) * 2.0f;
				const float dy = (fy - 0.5f) * 2.0f;
				const float dist = std::sqrt(dx * dx + dy * dy);
				const float ring = 1.0f - std::clamp(std::abs(dist - 0.42f) * 9.0f, 0.0f, 1.0f);
				const float goldMask = (ring * ((brickMask + 1.0f) * 0.5f)) * 2.0f - 1.0f;

				// Analytic bevel normal XY
				float nx = 0.0f;
				float ny = 0.0f;
				if (edgeX < 0.12f) {
					nx = (fx < 0.5f) ? 0.65f : -0.65f;
				}
				if (edgeY < 0.14f) {
					ny = (fy < 0.5f) ? 0.65f : -0.65f;
				}
				nx += 0.25f * ring * (dx / std::max(dist, 0.1f));
				ny += 0.25f * ring * (dy / std::max(dist, 0.1f));

				// Deterministic high-frequency surface grain (periodic for seamless wrap)
				const float grain = 0.5f * std::sin(kTwoPi * (u * 19.0f + v * 11.0f)) +
				                    0.5f * std::cos(kTwoPi * (u * 13.0f - v * 23.0f));
				const float heightFine = std::clamp(brickMask * 0.7f + ring * 0.35f + grain * 0.15f, -1.0f, 1.0f);
				const float aoCrevice = std::clamp(brickMask * 0.85f + 0.15f * std::cos(kTwoPi * u * 8.0f), -1.0f, 1.0f);
				const float wear = 0.5f * std::sin(kTwoPi * (u * 7.0f - v * 17.0f)) + 0.5f * std::cos(kTwoPi * (u * 29.0f + v * 5.0f));

				const size_t idx = (static_cast<size_t>(y) * fineW + x) * 4u;
				archive.fineGrid0[idx + 0u] = toUnorm8(brickMask);
				archive.fineGrid0[idx + 1u] = toUnorm8(goldMask);
				archive.fineGrid0[idx + 2u] = toUnorm8(std::clamp(nx, -1.0f, 1.0f));
				archive.fineGrid0[idx + 3u] = toUnorm8(std::clamp(ny, -1.0f, 1.0f));

				archive.fineGrid1[idx + 0u] = toUnorm8(grain);
				archive.fineGrid1[idx + 1u] = toUnorm8(heightFine);
				archive.fineGrid1[idx + 2u] = toUnorm8(aoCrevice);
				archive.fineGrid1[idx + 3u] = toUnorm8(wear);
			}
		}

		// Populate coarse latent grid (W/8 x H/8): low-frequency color weathering, roughness & macro height
		archive.coarseGrid0.resize(static_cast<size_t>(coarseW) * static_cast<size_t>(coarseH) * 4u);
		archive.coarseGrid1.resize(static_cast<size_t>(coarseW) * static_cast<size_t>(coarseH) * 4u);

		for (uint32_t y = 0u; y < coarseH; ++y) {
			const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(coarseH);
			for (uint32_t x = 0u; x < coarseW; ++x) {
				const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(coarseW);

				const float macroR = std::sin(kTwoPi * (u * 2.0f + v * 1.0f)) * 0.7f;
				const float macroG = std::cos(kTwoPi * (u * 1.0f - v * 2.0f)) * 0.6f;
				const float macroB = std::sin(kTwoPi * (u * 3.0f - v * 1.0f)) * 0.5f;
				const float macroRough = std::sin(kTwoPi * (u * 2.0f + v * 3.0f)) * 0.6f;
				const float macroSpec = std::cos(kTwoPi * (u * 1.0f + v * 2.0f)) * 0.5f;
				const float macroHeight = std::sin(kTwoPi * u * 2.0f) * std::cos(kTwoPi * v * 2.0f);

				const size_t idx = (static_cast<size_t>(y) * coarseW + x) * 4u;
				archive.coarseGrid0[idx + 0u] = toUnorm8(macroR);
				archive.coarseGrid0[idx + 1u] = toUnorm8(macroG);
				archive.coarseGrid0[idx + 2u] = toUnorm8(macroB);
				archive.coarseGrid0[idx + 3u] = toUnorm8(macroRough);

				archive.coarseGrid1[idx + 0u] = toUnorm8(macroSpec);
				archive.coarseGrid1[idx + 1u] = toUnorm8(macroHeight);
				archive.coarseGrid1[idx + 2u] = toUnorm8(0.3f * macroR);
				archive.coarseGrid1[idx + 3u] = toUnorm8(0.3f * macroB);
			}
		}

		h.payloadByteSize = static_cast<uint32_t>(ExpectedPayloadSize(h));
		std::vector<uint8_t> serialized;
		if (archive.Serialize(serialized)) {
			std::memcpy(&archive.header, serialized.data(), sizeof(RntcHeader));
		}
		return archive;
	}
}  // namespace ntc
