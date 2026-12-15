#include "streamlod/Decompress.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace streamlod
{
	namespace
	{
		// ---------------------------------------------------------------------------
		// RFC 1951 DEFLATE Inflate implementation (clean, bounds-checked, zero-dep)
		// ---------------------------------------------------------------------------
		class BitReader
		{
		public:
			explicit BitReader(std::span<const std::uint8_t> data) noexcept
				: data_(data)
			{
			}

			[[nodiscard]] bool EnsureBits(int count) noexcept
			{
				while (bitCount_ < count) {
					if (bytePos_ >= data_.size()) {
						return false;
					}
					bitBuf_ |= static_cast<std::uint64_t>(data_[bytePos_++]) << bitCount_;
					bitCount_ += 8;
				}
				return true;
			}

			void DropBits(int count) noexcept
			{
				bitBuf_ >>= count;
				bitCount_ -= count;
			}

			[[nodiscard]] bool ReadBits(int count, std::uint32_t& out) noexcept
			{
				if (count == 0) {
					out = 0u;
					return true;
				}
				if (!EnsureBits(count)) {
					return false;
				}
				out = static_cast<std::uint32_t>(bitBuf_ & ((1ull << count) - 1ull));
				DropBits(count);
				return true;
			}

			[[nodiscard]] std::span<const std::uint8_t> ReadAlignedBytes(std::size_t count) noexcept
			{
				// ReadBits fetches only the bytes it needs, leaving at most seven padding bits.
				DropBits(bitCount_);
				if (count > data_.size() - bytePos_) {
					return {};
				}
				const auto bytes = data_.subspan(bytePos_, count);
				bytePos_ += count;
				return bytes;
			}

			[[nodiscard]] bool AtEnd() const noexcept { return bytePos_ == data_.size(); }

		private:
			std::span<const std::uint8_t> data_;
			std::size_t bytePos_ = 0u;
			std::uint64_t bitBuf_ = 0ull;
			int bitCount_ = 0;
		};

		struct HuffmanTree
		{
			static constexpr int kMaxBits = 15;
			static constexpr int kMaxSymbols = 288;

			std::array<std::uint16_t, kMaxBits + 1> count{};
			std::array<std::uint16_t, kMaxSymbols> symbols{};

			[[nodiscard]] bool Build(std::span<const std::uint8_t> lengths, bool requireComplete = false) noexcept
			{
				count.fill(0u);
				for (const std::uint8_t len : lengths) {
					if (len > kMaxBits) {
						return false;
					}
					++count[len];
				}
				if (count[0] == lengths.size()) {
					// A literal-only block can omit the distance alphabet.
					return !requireComplete;
				}

				// Verify code tree is not over-subscribed.
				int left = 1;
				for (int len = 1; len <= kMaxBits; ++len) {
					left <<= 1;
					left -= count[len];
					if (left < 0) {
						return false;
					}
				}

				// Only a single one-bit literal/length or distance code may be incomplete.
				if (left != 0 && (requireComplete || count[0] + 1u != lengths.size() || count[1] != 1u)) {
					return false;
				}

				std::array<std::uint16_t, kMaxBits + 1> offsets{};
				for (int len = 1; len < kMaxBits; ++len) {
					offsets[len + 1] = static_cast<std::uint16_t>(offsets[len] + count[len]);
				}

				for (std::size_t sym = 0; sym < lengths.size(); ++sym) {
					const std::uint8_t len = lengths[sym];
					if (len != 0u) {
						symbols[offsets[len]++] = static_cast<std::uint16_t>(sym);
					}
				}
				return true;
			}

			[[nodiscard]] bool Decode(BitReader& br, std::uint16_t& outSym) const noexcept
			{
				int code = 0;
				int first = 0;
				int index = 0;
				for (int len = 1; len <= kMaxBits; ++len) {
					std::uint32_t bit = 0u;
					if (!br.ReadBits(1, bit)) {
						return false;
					}
					code |= static_cast<int>(bit);
					const int cnt = count[len];
					if (code - cnt < first) {
						outSym = symbols[static_cast<std::size_t>(index + (code - first))];
						return true;
					}
					index += cnt;
					first += cnt;
					first <<= 1;
					code <<= 1;
				}
				return false;
			}
		};

		[[nodiscard]] bool DecodeCompressedBlock(
			BitReader& br,
			const HuffmanTree& litLenTree,
			const HuffmanTree& distTree,
			std::vector<std::uint8_t>& out,
			std::size_t maxOutputBytes)
		{
			static constexpr std::uint16_t kLenBase[29] = {
				3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
				35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
			};
			static constexpr std::uint8_t kLenExtra[29] = {
				0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
				3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
			};
			static constexpr std::uint16_t kDistBase[30] = {
				1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
				257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
				8193, 12289, 16385, 24577
			};
			static constexpr std::uint8_t kDistExtra[30] = {
				0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
				7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
			};

			while (true) {
				std::uint16_t sym = 0u;
				if (!litLenTree.Decode(br, sym)) {
					return false;
				}
				if (sym < 256u) {
					if (out.size() >= maxOutputBytes) {
						return false;
					}
					out.push_back(static_cast<std::uint8_t>(sym));
				} else if (sym == 256u) {
					return true;
				} else {
					const std::uint32_t lenIdx = sym - 257u;
					if (lenIdx >= 29u) {
						return false;
					}
					std::uint32_t extra = 0u;
					if (!br.ReadBits(kLenExtra[lenIdx], extra)) {
						return false;
					}
					const std::size_t length = static_cast<std::size_t>(kLenBase[lenIdx]) + extra;

					std::uint16_t distSym = 0u;
					if (!distTree.Decode(br, distSym) || distSym >= 30u) {
						return false;
					}
					std::uint32_t distExtra = 0u;
					if (!br.ReadBits(kDistExtra[distSym], distExtra)) {
						return false;
					}
					const std::size_t distance = static_cast<std::size_t>(kDistBase[distSym]) + distExtra;
					if (distance == 0u || distance > out.size() || length > maxOutputBytes - out.size()) {
						return false;
					}

					const std::size_t startOut = out.size();
					out.resize(startOut + length);
					std::uint8_t* dst = out.data() + startOut;
					const std::uint8_t* src = dst - distance;
					for (std::size_t i = 0; i < length; ++i) {
						dst[i] = src[i];
					}
				}
			}
		}

		[[nodiscard]] std::uint32_t ReadLe32(const std::uint8_t* p) noexcept
		{
			return static_cast<std::uint32_t>(p[0]) |
			       (static_cast<std::uint32_t>(p[1]) << 8u) |
			       (static_cast<std::uint32_t>(p[2]) << 16u) |
			       (static_cast<std::uint32_t>(p[3]) << 24u);
		}

		// Size fields in archives and cache files are untrusted. Grow larger buffers only
		// as data arrives and enforce the expected size throughout decoding.
		constexpr std::size_t kInitialReserve = 64u * 1024u;

		[[nodiscard]] bool ReadLz4Length(
			std::span<const std::uint8_t>& src,
			std::size_t nibble,
			std::size_t limit,
			std::size_t& length) noexcept
		{
			length = nibble;
			if (length > limit) {
				return false;
			}
			if (nibble == 15u) {
				for (;;) {
					if (src.empty() || src.front() > limit - length) {
						return false;
					}
					const auto extra = src.front();
					src = src.subspan(1);
					length += extra;
					if (extra != 255u) {
						break;
					}
				}
			}
			return true;
		}

		[[nodiscard]] bool DecompressLz4BlockAppend(
			std::span<const std::uint8_t> src,
			std::vector<std::uint8_t>& out,
			std::size_t maxOutputBytes,
			std::size_t historyStart)
		{
			while (!src.empty()) {
				const auto token = src.front();
				src = src.subspan(1);
				std::size_t litLen = 0u;
				if (!ReadLz4Length(src, token >> 4u, maxOutputBytes - out.size(), litLen) || litLen > src.size()) {
					return false;
				}
				if (litLen != 0u) {
					out.insert(out.end(), src.data(), src.data() + litLen);
					src = src.subspan(litLen);
				}
				if (src.empty()) {
					return true;  // The final sequence contains only literals.
				}

				if (src.size() < 2u) {
					return false;
				}
				const std::size_t offset = static_cast<std::size_t>(src[0]) | (static_cast<std::size_t>(src[1]) << 8u);
				src = src.subspan(2);
				if (offset == 0u || offset > out.size() - historyStart) {
					return false;
				}

				constexpr std::size_t kMinMatch = 4u;
				const std::size_t remaining = maxOutputBytes - out.size();
				std::size_t matchLen = 0u;
				if (remaining < kMinMatch || !ReadLz4Length(src, token & 0x0Fu, remaining - kMinMatch, matchLen)) {
					return false;
				}
				matchLen += kMinMatch;
				const std::size_t base = out.size();
				out.resize(base + matchLen);
				std::uint8_t* dst = out.data() + base;
				const std::uint8_t* ref = dst - offset;
				for (std::size_t i = 0; i < matchLen; ++i) {
					dst[i] = ref[i];
				}
			}
			return false;  // Missing the final literal sequence.
		}

		[[nodiscard]] std::uint32_t Adler32(std::span<const std::uint8_t> data) noexcept
		{
			std::uint32_t a = 1u;
			std::uint32_t b = 0u;
			// Reduce in batches small enough to keep both sums within 32 bits.
			while (!data.empty()) {
				const auto batch = data.first(std::min<std::size_t>(4096u, data.size()));
				for (const auto byte : batch) {
					a += byte;
					b += a;
				}
				a %= 65521u;
				b %= 65521u;
				data = data.subspan(batch.size());
			}
			return (b << 16u) | a;
		}
	}  // namespace

	static std::optional<std::vector<std::uint8_t>> InflateStream(
		BitReader& br,
		std::size_t expectedSize,
		std::size_t maxOutputBytes)
	{
		std::vector<std::uint8_t> out;
		maxOutputBytes = std::min(maxOutputBytes, out.max_size());
		if (expectedSize > maxOutputBytes) {
			return std::nullopt;
		}
		if (expectedSize != 0u) {
			maxOutputBytes = expectedSize;
			out.reserve(std::min(expectedSize, kInitialReserve));
		}

		// Build fixed Huffman trees lazily on first use.
		HuffmanTree fixedLitLen{};
		HuffmanTree fixedDist{};
		bool fixedBuilt = false;

		bool isFinal = false;

		while (!isFinal) {
			std::uint32_t bfinal = 0u;
			std::uint32_t btype = 0u;
			if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype)) {
				return std::nullopt;
			}
			isFinal = bfinal != 0u;

			if (btype == 0u) {
				// Stored (uncompressed) block
				const auto hdr = br.ReadAlignedBytes(4u);
				if (hdr.empty()) {
					return std::nullopt;
				}
				const std::uint16_t len = static_cast<std::uint16_t>(hdr[0] | (hdr[1] << 8u));
				const std::uint16_t nlen = static_cast<std::uint16_t>(hdr[2] | (hdr[3] << 8u));
				if (static_cast<std::uint16_t>(len ^ 0xFFFFu) != nlen) {
					return std::nullopt;
				}
				if (len > maxOutputBytes - out.size()) {
					return std::nullopt;
				}
				const auto bytes = br.ReadAlignedBytes(len);
				if (bytes.size() != len) {
					return std::nullopt;
				}
				out.insert(out.end(), bytes.begin(), bytes.end());
			} else if (btype == 1u) {
				// Fixed Huffman codes
				if (!fixedBuilt) {
					std::array<std::uint8_t, 288> litLens{};
					for (std::size_t i = 0; i <= 143; ++i) litLens[i] = 8u;
					for (std::size_t i = 144; i <= 255; ++i) litLens[i] = 9u;
					for (std::size_t i = 256; i <= 279; ++i) litLens[i] = 7u;
					for (std::size_t i = 280; i <= 287; ++i) litLens[i] = 8u;

					std::array<std::uint8_t, 32> distLens{};
					distLens.fill(5u);

					if (!fixedLitLen.Build(litLens) || !fixedDist.Build(distLens)) {
						return std::nullopt;
					}
					fixedBuilt = true;
				}

				if (!DecodeCompressedBlock(br, fixedLitLen, fixedDist, out, maxOutputBytes)) {
					return std::nullopt;
				}
			} else if (btype == 2u) {
				// Dynamic Huffman codes
				std::uint32_t hlit = 0u;
				std::uint32_t hdist = 0u;
				std::uint32_t hclen = 0u;
				if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen)) {
					return std::nullopt;
				}
				const std::size_t numLit = static_cast<std::size_t>(hlit) + 257u;
				const std::size_t numDist = static_cast<std::size_t>(hdist) + 1u;
				const std::size_t numCode = static_cast<std::size_t>(hclen) + 4u;
				if (numLit > 286u || numDist > 30u) {
					return std::nullopt;
				}

				static constexpr std::uint8_t kCodeOrder[19] = {
					16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
				};
				std::array<std::uint8_t, 19> codeLens{};
				for (std::size_t i = 0; i < numCode; ++i) {
					std::uint32_t v = 0u;
					if (!br.ReadBits(3, v)) {
						return std::nullopt;
					}
					codeLens[kCodeOrder[i]] = static_cast<std::uint8_t>(v);
				}

				HuffmanTree codeTree{};
				if (!codeTree.Build(codeLens, true)) {
					return std::nullopt;
				}

				std::array<std::uint8_t, 286 + 30> lengths{};
				const std::size_t totalLens = numLit + numDist;
				std::size_t idx = 0u;
				while (idx < totalLens) {
					std::uint16_t sym = 0u;
					if (!codeTree.Decode(br, sym)) {
						return std::nullopt;
					}
					if (sym < 16u) {
						lengths[idx++] = static_cast<std::uint8_t>(sym);
					} else {
						std::uint32_t repeat = 0u;
						std::uint8_t fillVal = 0u;
						if (sym == 16u) {
							if (idx == 0u || !br.ReadBits(2, repeat)) {
								return std::nullopt;
							}
							repeat += 3u;
							fillVal = lengths[idx - 1u];
						} else if (sym == 17u) {
							if (!br.ReadBits(3, repeat)) {
								return std::nullopt;
							}
							repeat += 3u;
						} else if (sym == 18u) {
							if (!br.ReadBits(7, repeat)) {
								return std::nullopt;
							}
							repeat += 11u;
						} else {
							return std::nullopt;
						}

						if (idx + repeat > totalLens) {
							return std::nullopt;
						}
						for (std::uint32_t r = 0; r < repeat; ++r) {
							lengths[idx++] = fillVal;
						}
					}
				}

				HuffmanTree litLenTree{};
				HuffmanTree distTree{};
				if (lengths[256] == 0u || !litLenTree.Build({ lengths.data(), numLit }) ||
					!distTree.Build({ lengths.data() + numLit, numDist })) {
					return std::nullopt;
				}

				if (!DecodeCompressedBlock(br, litLenTree, distTree, out, maxOutputBytes)) {
					return std::nullopt;
				}
			} else {
				return std::nullopt;
			}
		}

		if (expectedSize > 0u && out.size() != expectedSize) {
			return std::nullopt;
		}
		return out;
	}

	std::optional<std::vector<std::uint8_t>> InflateRaw(
		std::span<const std::uint8_t> compressed,
		std::size_t expectedSize,
		std::size_t maxOutputBytes)
	{
		BitReader br(compressed);
		auto out = InflateStream(br, expectedSize, maxOutputBytes);
		if (!br.AtEnd()) {
			return std::nullopt;
		}
		return out;
	}

	std::optional<std::vector<std::uint8_t>> DecompressZlib(
		std::span<const std::uint8_t> compressed,
		std::size_t expectedSize,
		std::size_t maxOutputBytes)
	{
		if (compressed.size() < 6u) {
			return std::nullopt;
		}

		const std::uint8_t cmf = compressed[0];
		const std::uint8_t flg = compressed[1];
		// RFC 1950 header check: CM == 8 (DEFLATE), CINFO <= 7, (CMF*256 + FLG) % 31 == 0
		if ((cmf & 0x0Fu) != 8u || (cmf >> 4u) > 7u || (((cmf << 8u) | flg) % 31u) != 0u) {
			return std::nullopt;
		}

		if ((flg & 0x20u) != 0u) {
			return std::nullopt;  // FDICT requires a preset dictionary, which we do not supply.
		}

		BitReader br(compressed.subspan(2u));
		auto out = InflateStream(br, expectedSize, maxOutputBytes);
		if (!out) {
			return std::nullopt;
		}

		// RFC 1950 places Adler-32 immediately after the final block. ESP/BSA padding may follow it.
		const auto trailer = br.ReadAlignedBytes(4u);
		if (trailer.size() != 4u) {
			return std::nullopt;
		}
		const auto checksum = (static_cast<std::uint32_t>(trailer[0]) << 24u) |
		                      (static_cast<std::uint32_t>(trailer[1]) << 16u) |
		                      (static_cast<std::uint32_t>(trailer[2]) << 8u) | trailer[3];
		if (Adler32(*out) != checksum) {
			return std::nullopt;
		}
		return out;
	}

	std::vector<std::uint8_t> CompressLz4Block(std::span<const std::uint8_t> uncompressed)
	{
		std::vector<std::uint8_t> out;
		const std::size_t srcSize = uncompressed.size();
		if (srcSize == 0u) {
			return out;
		}

		const std::uint8_t* src = uncompressed.data();
		out.reserve(srcSize + (srcSize / 255u) + 16u);

		auto appendExtendedLength = [&](std::size_t extraLen) {
			while (extraLen >= 255u) {
				out.push_back(255u);
				extraLen -= 255u;
			}
			out.push_back(static_cast<std::uint8_t>(extraLen));
		};

		auto emitLiterals = [&](std::size_t anchor, std::size_t litLen, bool isLastSequence, std::size_t matchLen) {
			const std::uint8_t litNibble = static_cast<std::uint8_t>(std::min<std::size_t>(litLen, 15u));
			const std::uint8_t matchNibble = isLastSequence ? std::uint8_t{ 0 } : static_cast<std::uint8_t>(std::min<std::size_t>(matchLen - 4u, 15u));
			out.push_back(static_cast<std::uint8_t>((litNibble << 4u) | matchNibble));
			if (litLen >= 15u) {
				appendExtendedLength(litLen - 15u);
			}
			if (litLen > 0u) {
				out.insert(out.end(), src + anchor, src + anchor + litLen);
			}
		};

		constexpr std::size_t kMinMatch = 4u;
		constexpr std::size_t kLastLiterals = 5u;
		constexpr std::size_t kMfLimit = 12u;
		constexpr std::size_t kMaxDistance = 65535u;
		constexpr std::uint32_t kHashBits = 14u;
		constexpr std::size_t kHashTableSize = 1u << kHashBits;

		if (srcSize <= kMfLimit) {
			emitLiterals(0u, srcSize, true, 0u);
			return out;
		}

		std::vector<std::uint32_t> hashTable(kHashTableSize, 0xFFFFFFFFu);

		auto hash4 = [&](std::size_t p) noexcept -> std::uint32_t {
			std::uint32_t v = 0u;
			std::memcpy(&v, src + p, sizeof(v));
			return (v * 2654435761u) >> (32u - kHashBits);
		};

		const std::size_t matchLimit = srcSize - kLastLiterals;
		const std::size_t mfLimit = srcSize - kMfLimit;

		std::size_t anchor = 0u;
		std::size_t ip = 0u;
		hashTable[hash4(0u)] = 0u;
		++ip;

		while (ip <= mfLimit) {
			// Search for a 4-byte match using step acceleration on incompressible runs.
			std::size_t ref = 0u;
			bool found = false;
			std::size_t step = 1u;
			std::size_t searchMatchNb = 1u << 6u;

			while (ip <= mfLimit) {
				const std::uint32_t h = hash4(ip);
				const std::uint32_t candidate = hashTable[h];
				hashTable[h] = static_cast<std::uint32_t>(ip);

				if (candidate != 0xFFFFFFFFu &&
					ip > candidate &&
					(ip - candidate) <= kMaxDistance &&
					std::memcmp(src + candidate, src + ip, kMinMatch) == 0) {
					ref = candidate;
					found = true;
					break;
				}

				ip += step;
				step = searchMatchNb >> 6u;
				++searchMatchNb;
			}

			if (!found) {
				break;
			}

			// Extend match backwards while literals allow.
			while (ip > anchor && ref > 0u && src[ip - 1u] == src[ref - 1u]) {
				--ip;
				--ref;
			}

			// Extend match forwards up to matchLimit.
			std::size_t matchLen = kMinMatch;
			while (ip + matchLen < matchLimit && src[ref + matchLen] == src[ip + matchLen]) {
				++matchLen;
			}

			const std::size_t litLen = ip - anchor;
			const std::uint16_t offset = static_cast<std::uint16_t>(ip - ref);
			emitLiterals(anchor, litLen, false, matchLen);
			out.push_back(static_cast<std::uint8_t>(offset & 0xFFu));
			out.push_back(static_cast<std::uint8_t>((offset >> 8u) & 0xFFu));
			if (matchLen - kMinMatch >= 15u) {
				appendExtendedLength((matchLen - kMinMatch) - 15u);
			}

			ip += matchLen;
			anchor = ip;

			if (ip <= mfLimit && ip >= 2u) {
				hashTable[hash4(ip - 2u)] = static_cast<std::uint32_t>(ip - 2u);
			}
		}

		// Final literal-only sequence.
		emitLiterals(anchor, srcSize - anchor, true, 0u);
		return out;
	}

	std::optional<std::vector<std::uint8_t>> DecompressLz4Block(
		std::span<const std::uint8_t> compressed,
		std::size_t expectedSize)
	{
		std::vector<std::uint8_t> out;
		if (expectedSize > out.max_size()) {
			return std::nullopt;
		}
		// The cache compressor encodes an empty input as an empty buffer.
		out.reserve(std::min(expectedSize, kInitialReserve));
		if ((!compressed.empty() && !DecompressLz4BlockAppend(compressed, out, expectedSize, 0u)) ||
			out.size() != expectedSize) {
			return std::nullopt;
		}
		return out;
	}

	std::optional<std::vector<std::uint8_t>> DecompressLz4Frame(
		std::span<const std::uint8_t> compressed,
		std::size_t expectedSize,
		std::size_t maxOutputBytes)
	{
		std::vector<std::uint8_t> out;
		maxOutputBytes = std::min(maxOutputBytes, out.max_size());
		if (expectedSize > maxOutputBytes) {
			return std::nullopt;
		}

		// Skip optional metadata frames before the single data frame in a BSA entry.
		while (compressed.size() >= 8u && (ReadLe32(compressed.data()) & 0xFFFFFFF0u) == 0x184D2A50u) {
			const auto skipLen = ReadLe32(compressed.data() + 4u);
			compressed = compressed.subspan(8u);
			if (skipLen > compressed.size()) {
				return std::nullopt;
			}
			compressed = compressed.subspan(skipLen);
		}
		if (compressed.size() < 7u || ReadLe32(compressed.data()) != 0x184D2204u) {
			return std::nullopt;
		}
		const auto flg = compressed[4];
		const auto bd = compressed[5];
		// Version 1, reserved bits clear, no external dictionary, block size code 4..7.
		if ((flg & 0xC3u) != 0x40u || (bd & 0x8Fu) != 0u || bd < 0x40u) {
			return std::nullopt;
		}
		const std::size_t blockLimit = std::size_t{ 1 } << (8u + 2u * (bd >> 4u));
		const bool independent = (flg & 0x20u) != 0u;
		const bool blockChecksum = (flg & 0x10u) != 0u;
		const bool contentSize = (flg & 0x08u) != 0u;
		const bool contentChecksum = (flg & 0x04u) != 0u;
		compressed = compressed.subspan(6u);
		if (contentSize) {
			if (compressed.size() < 9u) {
				return std::nullopt;
			}
			const std::uint64_t size = ReadLe32(compressed.data()) |
			                           (static_cast<std::uint64_t>(ReadLe32(compressed.data() + 4u)) << 32u);
			if (size > maxOutputBytes || (expectedSize != 0u && size != expectedSize)) {
				return std::nullopt;
			}
			expectedSize = static_cast<std::size_t>(size);
			compressed = compressed.subspan(8u);
		}
		// Checksum fields are bounds-checked and skipped. This decoder does not compute XXH32.
		compressed = compressed.subspan(1u);
		if (contentSize || expectedSize != 0u) {
			maxOutputBytes = expectedSize;
			out.reserve(std::min(expectedSize, kInitialReserve));
		}

		while (compressed.size() >= 4u) {
			const auto header = ReadLe32(compressed.data());
			compressed = compressed.subspan(4u);
			if (header == 0u) {
				if ((contentChecksum && compressed.size() < 4u) || (expectedSize != 0u && out.size() != expectedSize)) {
					return std::nullopt;
				}
				return out;
			}

			const bool uncompressed = (header & 0x80000000u) != 0u;
			const std::size_t blockSize = header & 0x7FFFFFFFu;
			if (blockSize > blockLimit || blockSize > compressed.size()) {
				return std::nullopt;
			}
			const auto block = compressed.first(blockSize);
			compressed = compressed.subspan(blockSize);
			const auto remaining = std::min(blockLimit, maxOutputBytes - out.size());
			if (uncompressed) {
				if (blockSize > remaining) {
					return std::nullopt;
				}
				out.insert(out.end(), block.begin(), block.end());
			} else if (!DecompressLz4BlockAppend(block, out, out.size() + remaining, independent ? out.size() : 0u)) {
				return std::nullopt;
			}

			if (blockChecksum) {
				if (compressed.size() < 4u) {
					return std::nullopt;
				}
				compressed = compressed.subspan(4u);
			}
		}
		return std::nullopt;  // Missing EndMark.
	}

}  // namespace streamlod
