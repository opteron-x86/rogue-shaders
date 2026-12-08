#include "TextureStreaming.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <mutex>

#include <ankerl/unordered_dense.h>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "RE/A/ArchiveStream.h"
#include "RE/A/AsyncStream.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/B/BSShaderTextureSet.h"
#include "RE/B/BSTextureSet.h"
#include "RE/C/CompressedArchiveStream.h"
#include "RE/G/GlobalLocations.h"
#include "RE/G/GlobalPaths.h"
#include "RE/L/Location.h"
#include "RE/L/LocationTree.h"
#include "RE/L/LooseFileLocation.h"
#include "RE/L/LooseFileStream.h"
#include "RE/N/NiSourceTexture.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.texture_streaming."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TextureStreaming::Settings,
	Enabled,
	TargetVRAMUsagePercent,
	MinHeadroomMB,
	EnableDynamicBudgetTrim,
	EnableAsyncRestream,
	MaxUploadMBPerFrame,
	MaxResDefault,
	MaxResLandscape,
	MaxResArchitecture,
	MaxResClutter,
	MaxResFoliage,
	MaxResEffects,
	ProtectNormalMaps,
	ProtectCharactersAndWeapons,
	ProtectUIAndFonts,
	ProtectSkyWaterAndLUTs)

namespace
{
	constexpr std::array<uint32_t, 5> kResolutionCaps = { 512u, 1024u, 2048u, 4096u, 8192u };
	constexpr uint64_t kThreadDdsPathStaleMs = 1500ull;
	constexpr uint64_t kHashFingerprintStaleMs = 30000ull;
	constexpr uint64_t kHeaderOrSizeStaleMs = 4000ull;
	constexpr size_t kFingerprintRingSize = 1024u;
	constexpr size_t kAsyncOpenRingSize = 256u;
	constexpr size_t kMaxActiveStreams = 4096u;
	constexpr double kBytesPerMB = 1024.0 * 1024.0;
	constexpr double kBytesPerGB = 1024.0 * 1024.0 * 1024.0;

	constexpr uint32_t kDdsMagic = 0x20534444u;       // 'DDS '
	constexpr uint32_t kDdsHeaderSize = 128u;         // 4-byte magic + 124-byte DDS_HEADER
	constexpr uint32_t kDdsDx10HeaderSize = 148u;     // 128 + 20-byte DDS_HEADER_DXT10
	constexpr uint32_t kDdsPixelFormatFourCC = 0x4u;  // DDPF_FOURCC
	constexpr uint32_t kDdsCaps2Cubemap = 0x200u;     // DDSCAPS2_CUBEMAP
	constexpr uint32_t kDdsDx10MiscCubemap = 0x4u;    // D3D11_RESOURCE_MISC_TEXTURECUBE
	constexpr uint32_t kDdsDx10DimTex2D = 3u;         // D3D11_RESOURCE_DIMENSION_TEXTURE2D

	constexpr uint32_t MakeFourCC(char a, char b, char c, char d) noexcept
	{
		return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
		       (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8u) |
		       (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16u) |
		       (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24u);
	}

	uint32_t ReadU32LE(const uint8_t* a_ptr) noexcept
	{
		uint32_t val = 0u;
		std::memcpy(&val, a_ptr, sizeof(val));
		return val;
	}

	uint64_t HashBytesFnv1a64(const uint8_t* a_data, size_t a_len) noexcept
	{
		uint64_t h = 14695981039346656037ull;
		for (size_t i = 0u; i < a_len; ++i) {
			h ^= static_cast<uint64_t>(a_data[i]);
			h *= 1099511628211ull;
		}
		return (h == 0ull) ? 1ull : h;  // Reserve 0 to mean "not hashed yet"
	}

	std::atomic<bool> g_deviceHooksInstalled{ false };
	std::atomic<bool> g_engineHooksInstalled{ false };
	std::atomic<bool> g_shutdownStarted{ false };
	std::mutex g_hookInstallMutex;

	thread_local bool t_inCreateTexture2DHook = false;
	thread_local bool t_inCreateSRVHook = false;
	thread_local bool t_inStreamNameQuery = false;
	thread_local std::string t_pendingOpenDdsPath;
	thread_local std::string t_lastDdsPath;
	thread_local uint64_t t_lastDdsPathTickMs = 0u;
	thread_local bool t_lastDdsHeaderValid = false;
	thread_local uint32_t t_lastDdsWidth = 0u;
	thread_local uint32_t t_lastDdsHeight = 0u;
	thread_local texture_streaming::BcFormatFamily t_lastDdsBcFamily = texture_streaming::BcFormatFamily::Unknown;

	struct ScopedBoolGuard
	{
		bool& flag;
		bool previous;

		explicit ScopedBoolGuard(bool& a_flag) noexcept :
			flag(a_flag), previous(a_flag)
		{
			flag = true;
		}
		~ScopedBoolGuard() noexcept { flag = previous; }

		ScopedBoolGuard(const ScopedBoolGuard&) = delete;
		ScopedBoolGuard& operator=(const ScopedBoolGuard&) = delete;
	};

	struct ScopedPendingOpenPath
	{
		std::string previous;

		explicit ScopedPendingOpenPath(std::string_view a_path) :
			previous(std::move(t_pendingOpenDdsPath))
		{
			t_pendingOpenDdsPath.assign(a_path);
		}
		~ScopedPendingOpenPath() { t_pendingOpenDdsPath = std::move(previous); }

		ScopedPendingOpenPath(const ScopedPendingOpenPath&) = delete;
		ScopedPendingOpenPath& operator=(const ScopedPendingOpenPath&) = delete;
	};

	struct ScopedStyleColor
	{
		ScopedStyleColor(ImGuiCol a_idx, const ImVec4& a_col) { ImGui::PushStyleColor(a_idx, a_col); }
		~ScopedStyleColor() { ImGui::PopStyleColor(); }

		ScopedStyleColor(const ScopedStyleColor&) = delete;
		ScopedStyleColor& operator=(const ScopedStyleColor&) = delete;
	};

	uint32_t SanitizeResolutionCap(uint32_t a_value, uint32_t a_fallback) noexcept
	{
		for (const uint32_t option : kResolutionCaps) {
			if (a_value == option) {
				return option;
			}
		}
		return a_fallback;
	}

	bool EndsWithDdsInsensitive(std::string_view a_text) noexcept
	{
		if (a_text.size() < 4u) {
			return false;
		}
		const auto suffix = a_text.substr(a_text.size() - 4u);
		return _strnicmp(suffix.data(), ".dds", 4u) == 0;
	}

	bool IsMoreSpecificPath(std::string_view a_candidate, std::string_view a_existing) noexcept
	{
		if (a_existing.empty()) {
			return !a_candidate.empty();
		}
		if (a_candidate.empty()) {
			return false;
		}
		const bool candHasDir = a_candidate.find('\\') != std::string_view::npos;
		const bool existHasDir = a_existing.find('\\') != std::string_view::npos;
		if (candHasDir && !existHasDir) {
			return true;
		}
		if (!candHasDir && existHasDir) {
			return false;
		}
		return a_candidate.size() > a_existing.size();
	}

	void SetThreadDdsPathHint(std::string_view a_normPath)
	{
		if (a_normPath.empty()) {
			return;
		}
		t_lastDdsPath.assign(a_normPath);
		t_lastDdsPathTickMs = GetTickCount64();
		t_lastDdsHeaderValid = false;
	}

	void SetThreadDdsHeaderHint(std::string_view a_normPath, uint32_t a_width, uint32_t a_height, texture_streaming::BcFormatFamily a_bcFamily)
	{
		if (a_normPath.empty()) {
			return;
		}
		t_lastDdsPath.assign(a_normPath);
		t_lastDdsPathTickMs = GetTickCount64();
		t_lastDdsHeaderValid = true;
		t_lastDdsWidth = a_width;
		t_lastDdsHeight = a_height;
		t_lastDdsBcFamily = a_bcFamily;
	}

	void ClearThreadDdsPath() noexcept
	{
		t_lastDdsPath.clear();
		t_lastDdsPathTickMs = 0u;
		t_lastDdsHeaderValid = false;
		t_lastDdsWidth = 0u;
		t_lastDdsHeight = 0u;
		t_lastDdsBcFamily = texture_streaming::BcFormatFamily::Unknown;
	}

	struct ParsedDdsHeader
	{
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t effectiveMips = 0;
		uint32_t headerSize = 0;
		uint32_t expectedRowPitch = 0;
		uint32_t blocksH = 0;
		size_t sampleLen = 0;
		uint64_t mip0MidOffset = 0;
		texture_streaming::BcFormatFamily bcFamily = texture_streaming::BcFormatFamily::Unknown;
		bool valid = false;
		bool needsDx10 = false;
	};

	bool TryParseDdsHeader(const uint8_t* a_buf, size_t a_avail, ParsedDdsHeader& a_out) noexcept
	{
		a_out = {};
		if (a_buf == nullptr || a_avail < kDdsHeaderSize) {
			return false;
		}
		if (ReadU32LE(a_buf + 0u) != kDdsMagic || ReadU32LE(a_buf + 4u) != 124u) {
			return false;
		}

		const uint32_t height = ReadU32LE(a_buf + 12u);
		const uint32_t width = ReadU32LE(a_buf + 16u);
		const uint32_t mipCountRaw = ReadU32LE(a_buf + 28u);
		const uint32_t pfSize = ReadU32LE(a_buf + 76u);
		const uint32_t pfFlags = ReadU32LE(a_buf + 80u);
		const uint32_t fourCC = ReadU32LE(a_buf + 84u);
		const uint32_t caps2 = ReadU32LE(a_buf + 112u);

		if (pfSize != 32u || (pfFlags & kDdsPixelFormatFourCC) == 0u || (caps2 & kDdsCaps2Cubemap) != 0u) {
			return false;
		}
		if (width == 0u || height == 0u || width > 16384u || height > 16384u || (width % 4u) != 0u || (height % 4u) != 0u) {
			return false;
		}

		texture_streaming::BcFormatFamily family = texture_streaming::BcFormatFamily::Unknown;
		uint32_t headerSize = kDdsHeaderSize;

		if (fourCC == MakeFourCC('D', 'X', '1', '0')) {
			if (a_avail < kDdsDx10HeaderSize) {
				a_out.needsDx10 = true;
				return false;
			}
			const auto dxgiFormat = static_cast<DXGI_FORMAT>(ReadU32LE(a_buf + 128u));
			const uint32_t resDim = ReadU32LE(a_buf + 132u);
			const uint32_t miscFlag = ReadU32LE(a_buf + 136u);
			const uint32_t arraySize = ReadU32LE(a_buf + 140u);
			if (resDim != kDdsDx10DimTex2D || (miscFlag & kDdsDx10MiscCubemap) != 0u || arraySize > 1u) {
				return false;
			}
			family = texture_streaming::GetBcFormatFamily(dxgiFormat);
			headerSize = kDdsDx10HeaderSize;
		} else if (fourCC == MakeFourCC('D', 'X', 'T', '1')) {
			family = texture_streaming::BcFormatFamily::BC1;
		} else if (fourCC == MakeFourCC('D', 'X', 'T', '2') || fourCC == MakeFourCC('D', 'X', 'T', '3')) {
			family = texture_streaming::BcFormatFamily::BC2;
		} else if (fourCC == MakeFourCC('D', 'X', 'T', '4') || fourCC == MakeFourCC('D', 'X', 'T', '5')) {
			family = texture_streaming::BcFormatFamily::BC3;
		} else if (fourCC == MakeFourCC('A', 'T', 'I', '1') || fourCC == MakeFourCC('B', 'C', '4', 'U') || fourCC == MakeFourCC('B', 'C', '4', 'S')) {
			family = texture_streaming::BcFormatFamily::BC4;
		} else if (fourCC == MakeFourCC('A', 'T', 'I', '2') || fourCC == MakeFourCC('B', 'C', '5', 'U') || fourCC == MakeFourCC('B', 'C', '5', 'S')) {
			family = texture_streaming::BcFormatFamily::BC5;
		}

		if (family == texture_streaming::BcFormatFamily::Unknown) {
			return false;
		}

		const uint32_t bytesPerBlock = texture_streaming::GetBcFamilyBytesPerBlock(family);
		const uint32_t blocksW = (width + 3u) / 4u;
		const uint32_t blocksH = (height + 3u) / 4u;
		const uint32_t expectedRowPitch = blocksW * bytesPerBlock;
		const size_t sampleLen = std::min<size_t>(64u, expectedRowPitch);
		if (sampleLen < 8u) {
			return false;
		}

		a_out.width = width;
		a_out.height = height;
		a_out.effectiveMips = texture_streaming::ComputeEffectiveMipLevels(width, height, (mipCountRaw > 0u) ? mipCountRaw : 1u);
		a_out.headerSize = headerSize;
		a_out.expectedRowPitch = expectedRowPitch;
		a_out.blocksH = blocksH;
		a_out.sampleLen = sampleLen;
		a_out.mip0MidOffset = static_cast<uint64_t>(headerSize) + static_cast<uint64_t>(blocksH / 2u) * static_cast<uint64_t>(expectedRowPitch);
		a_out.bcFamily = family;
		a_out.valid = true;
		return true;
	}

	void ComputeMip0Hashes(
		const D3D11_TEXTURE2D_DESC& a_desc,
		const D3D11_SUBRESOURCE_DATA* a_initialData,
		texture_streaming::BcFormatFamily a_bcFamily,
		uint64_t& a_outHashHead,
		uint64_t& a_outHashMid) noexcept
	{
		a_outHashHead = 0u;
		a_outHashMid = 0u;
		if (a_initialData == nullptr || a_initialData[0].pSysMem == nullptr) {
			return;
		}
		const uint32_t bytesPerBlock = texture_streaming::GetBcFamilyBytesPerBlock(a_bcFamily);
		if (bytesPerBlock == 0u || a_desc.Width == 0u || a_desc.Height == 0u) {
			return;
		}
		const uint32_t blocksW = (a_desc.Width + 3u) / 4u;
		const uint32_t blocksH = (a_desc.Height + 3u) / 4u;
		const uint32_t expectedRowPitch = blocksW * bytesPerBlock;
		const size_t sampleLen = std::min<size_t>(64u, expectedRowPitch);
		if (sampleLen < 8u || a_initialData[0].SysMemPitch < expectedRowPitch) {
			return;
		}

		const auto* p0 = static_cast<const uint8_t*>(a_initialData[0].pSysMem);
		a_outHashHead = HashBytesFnv1a64(p0, sampleLen);
		if (blocksH >= 2u) {
			const size_t midRowOffset = static_cast<size_t>(blocksH / 2u) * static_cast<size_t>(a_initialData[0].SysMemPitch);
			a_outHashMid = HashBytesFnv1a64(p0 + midRowOffset, sampleLen);
		}
	}

	/**
	 * @brief Cross-thread BSResource stream & DDS header/Mip-0 fingerprint correlation table.
	 *
	 * Allocated as an immortal heap singleton so background I/O threads can never race against static
	 * destructors during DLL_PROCESS_DETACH. Protected by a leaf mutex that never calls into game/D3D code.
	 */
	class StreamPathTracker
	{
	public:
		struct ActiveStreamState
		{
			uint64_t streamSeq = 0;
			std::string normalizedPath;
			uint32_t totalSize = 0;
			uint64_t streamPos = 0;
			std::array<uint8_t, 256> prefixBuf{};
			uint32_t prefixFilled = 0;
			ParsedDdsHeader header{};
			bool notDds = false;
			uint64_t hashHead = 0;
			uint64_t hashMid = 0;
			uint32_t fingerprintSlot = std::numeric_limits<uint32_t>::max();
			uint64_t fingerprintSeq = 0;
		};

		// Compact 32-byte L1-friendly key scanned during CreateTexture2D correlation.
		struct FingerprintHotKey
		{
			uint64_t hashHead = 0;
			uint64_t hashMid = 0;
			uint32_t width = 0;
			uint32_t height = 0;
			uint16_t effectiveMips = 0;
			uint8_t bcFamily = 0;
			uint8_t consumed = 0;
			uint32_t threadId = 0;
		};
		static_assert(sizeof(FingerprintHotKey) == 32u);

		struct FingerprintMeta
		{
			uint64_t seq = 0;
			uint64_t tickMs = 0;
			std::string normalizedPath;
		};

		struct AsyncOpenEntry
		{
			uint64_t tickMs = 0;
			uint32_t threadId = 0;
			uint32_t totalSize = 0;
			std::string normalizedPath;
			bool consumed = false;
		};

		void RegisterStream(const RE::BSResource::StreamBase* a_stream, std::string_view a_normPath, uint32_t a_totalSize, bool a_isAsync)
		{
			if (a_stream == nullptr || a_normPath.empty() || g_shutdownStarted.load(std::memory_order_acquire)) {
				return;
			}
			const uint64_t nowMs = GetTickCount64();
			const uint32_t tid = GetCurrentThreadId();

			std::scoped_lock lock(mutex_);
			if (!a_isAsync) {
				if (const auto it = activeStreams_.find(a_stream); it != activeStreams_.end()) {
					if (IsMoreSpecificPath(a_normPath, it->second.normalizedPath)) {
						it->second.normalizedPath.assign(a_normPath);
						UpdatePublishedPathLocked(it->second);
					}
					if (a_totalSize != 0u && it->second.totalSize == 0u) {
						it->second.totalSize = a_totalSize;
					}
				} else {
					ActiveStreamState st{};
					st.streamSeq = ++nextStreamSeq_;
					st.normalizedPath.assign(a_normPath);
					st.totalSize = a_totalSize;
					const uint64_t seq = st.streamSeq;
					activeStreams_.emplace(a_stream, std::move(st));
					activeOrder_.emplace_back(a_stream, seq);
					EvictOverflowStreamsLocked();
				}
			}

			if (a_isAsync && a_totalSize >= kDdsHeaderSize) {
				auto& slot = asyncRing_[asyncWriteIdx_ % kAsyncOpenRingSize];
				++asyncWriteIdx_;
				slot.tickMs = nowMs;
				slot.threadId = tid;
				slot.totalSize = a_totalSize;
				slot.normalizedPath.assign(a_normPath);
				slot.consumed = false;
			}
		}

		bool HasTrackedStream(const RE::BSResource::StreamBase* a_stream) const
		{
			if (a_stream == nullptr || g_shutdownStarted.load(std::memory_order_acquire)) {
				return false;
			}
			std::scoped_lock lock(mutex_);
			return activeStreams_.contains(a_stream);
		}

		void OnStreamOpen(const RE::BSResource::StreamBase* a_stream, std::string_view a_fallbackPath, uint32_t a_totalSize)
		{
			if (a_stream == nullptr || g_shutdownStarted.load(std::memory_order_acquire)) {
				return;
			}
			std::scoped_lock lock(mutex_);
			if (const auto it = activeStreams_.find(a_stream); it != activeStreams_.end()) {
				it->second.streamPos = 0u;
				if (a_totalSize != 0u) {
					it->second.totalSize = a_totalSize;
				}
				if (IsMoreSpecificPath(a_fallbackPath, it->second.normalizedPath)) {
					it->second.normalizedPath.assign(a_fallbackPath);
					UpdatePublishedPathLocked(it->second);
				}
				return;
			}
			if (!a_fallbackPath.empty()) {
				ActiveStreamState st{};
				st.streamSeq = ++nextStreamSeq_;
				st.normalizedPath.assign(a_fallbackPath);
				st.totalSize = a_totalSize;
				const uint64_t seq = st.streamSeq;
				activeStreams_.emplace(a_stream, std::move(st));
				activeOrder_.emplace_back(a_stream, seq);
				EvictOverflowStreamsLocked();
			}
		}

		void OnStreamClose(const RE::BSResource::StreamBase* a_stream)
		{
			if (a_stream == nullptr || g_shutdownStarted.load(std::memory_order_acquire)) {
				return;
			}
			std::scoped_lock lock(mutex_);
			activeStreams_.erase(a_stream);
		}

		void OnStreamClone(const RE::BSResource::StreamBase* a_src, const RE::BSResource::StreamBase* a_dst, bool a_dstIsAsync)
		{
			if (a_src == nullptr || a_dst == nullptr || g_shutdownStarted.load(std::memory_order_acquire)) {
				return;
			}
			std::string copiedPath;
			uint32_t totalSize = 0u;
			{
				std::scoped_lock lock(mutex_);
				const auto it = activeStreams_.find(a_src);
				if (it == activeStreams_.end() || it->second.normalizedPath.empty()) {
					return;
				}
				copiedPath = it->second.normalizedPath;
				totalSize = (a_dst->totalSize != 0u) ? a_dst->totalSize : it->second.totalSize;
			}
			RegisterStream(a_dst, copiedPath, totalSize, a_dstIsAsync);
		}

		void OnStreamSeek(const RE::BSResource::StreamBase* a_stream, uint64_t a_newPos)
		{
			if (a_stream == nullptr || g_shutdownStarted.load(std::memory_order_acquire)) {
				return;
			}
			std::scoped_lock lock(mutex_);
			if (const auto it = activeStreams_.find(a_stream); it != activeStreams_.end()) {
				it->second.streamPos = a_newPos;
			}
		}

		void OnStreamRead(
			const RE::BSResource::StreamBase* a_stream,
			const uint8_t* a_buf,
			uint64_t a_read,
			std::string_view a_fallbackPath,
			std::string& a_outThreadPath,
			ParsedDdsHeader& a_outHeader)
		{
			a_outThreadPath.clear();
			a_outHeader = {};
			if (a_stream == nullptr || a_buf == nullptr || a_read == 0u || g_shutdownStarted.load(std::memory_order_acquire)) {
				return;
			}

			const uint64_t nowMs = GetTickCount64();
			const uint32_t tid = GetCurrentThreadId();

			std::scoped_lock lock(mutex_);
			auto it = activeStreams_.find(a_stream);
			if (it == activeStreams_.end()) {
				if (a_fallbackPath.empty()) {
					return;
				}
				ActiveStreamState st{};
				st.streamSeq = ++nextStreamSeq_;
				st.normalizedPath.assign(a_fallbackPath);
				st.totalSize = a_stream->totalSize;
				const uint64_t seq = st.streamSeq;
				auto [insIt, inserted] = activeStreams_.emplace(a_stream, std::move(st));
				activeOrder_.emplace_back(a_stream, seq);
				EvictOverflowStreamsLocked();
				it = insIt;
			}

			auto& st = it->second;
			if (IsMoreSpecificPath(a_fallbackPath, st.normalizedPath)) {
				st.normalizedPath.assign(a_fallbackPath);
				UpdatePublishedPathLocked(st);
			}

			const uint64_t readOffset = st.streamPos;
			st.streamPos += a_read;

			if (st.notDds || st.normalizedPath.empty()) {
				return;
			}

			// Accumulate the first 256 bytes across arbitrary chunked or split header reads.
			if (readOffset < st.prefixBuf.size()) {
				const size_t dstOff = static_cast<size_t>(readOffset);
				const size_t copyLen = static_cast<size_t>(std::min<uint64_t>(a_read, st.prefixBuf.size() - dstOff));
				std::memcpy(st.prefixBuf.data() + dstOff, a_buf, copyLen);
				if (dstOff <= st.prefixFilled) {
					st.prefixFilled = std::max<uint32_t>(st.prefixFilled, static_cast<uint32_t>(dstOff + copyLen));
				}
			}

			bool fingerprintChanged = false;
			if (!st.header.valid && st.prefixFilled >= kDdsHeaderSize) {
				ParsedDdsHeader parsed{};
				if (TryParseDdsHeader(st.prefixBuf.data(), st.prefixFilled, parsed)) {
					st.header = parsed;
					fingerprintChanged = true;
				} else if (!parsed.needsDx10) {
					st.notDds = true;
					return;
				}
			}

			if (st.header.valid) {
				const uint64_t readEnd = readOffset + a_read;
				const uint64_t headStart = st.header.headerSize;
				const uint64_t headEnd = headStart + st.header.sampleLen;

				if (st.hashHead == 0u) {
					if (st.prefixFilled >= headEnd) {
						st.hashHead = HashBytesFnv1a64(st.prefixBuf.data() + headStart, st.header.sampleLen);
						fingerprintChanged = true;
					} else if (readOffset <= headStart && readEnd >= headEnd) {
						st.hashHead = HashBytesFnv1a64(a_buf + (headStart - readOffset), st.header.sampleLen);
						fingerprintChanged = true;
					}
				}

				if (st.hashMid == 0u && st.header.blocksH >= 2u) {
					const uint64_t midStart = st.header.mip0MidOffset;
					const uint64_t midEnd = midStart + st.header.sampleLen;
					if (readOffset <= midStart && readEnd >= midEnd) {
						st.hashMid = HashBytesFnv1a64(a_buf + (midStart - readOffset), st.header.sampleLen);
						fingerprintChanged = true;
					}
				}

				if (fingerprintChanged) {
					PublishFingerprintLocked(st, tid, nowMs);
					a_outThreadPath = st.normalizedPath;
					a_outHeader = st.header;
				}
			}
		}

		std::string ResolveHashMatch(
			uint32_t a_width,
			uint32_t a_height,
			uint32_t a_effectiveMips,
			texture_streaming::BcFormatFamily a_bcFamily,
			uint64_t a_hashHead,
			uint64_t a_hashMid,
			uint32_t a_threadId)
		{
			if (a_hashHead == 0u || g_shutdownStarted.load(std::memory_order_acquire)) {
				return {};
			}

			const uint64_t nowMs = GetTickCount64();
			const uint8_t familyByte = static_cast<uint8_t>(a_bcFamily);

			std::scoped_lock lock(mutex_);

			// Tier 1 & Tier 2: Scan compact L1-resident hot keys for exact Mip 0 pixel hash matches across any thread.
			size_t bestDualSlot = kFingerprintRingSize;
			int bestDualScore = -1;
			size_t bestHeadSlot = kFingerprintRingSize;
			int bestHeadScore = -1;
			uint64_t bestDualSeq = 0u;
			uint64_t bestHeadSeq = 0u;

			for (size_t i = 0u; i < kFingerprintRingSize; ++i) {
				const auto& key = hotKeys_[i];
				if (key.hashHead != a_hashHead ||
					key.width != a_width ||
					key.height != a_height ||
					key.bcFamily != familyByte ||
					key.effectiveMips != static_cast<uint16_t>(a_effectiveMips)) {
					continue;
				}
				const auto& meta = metas_[i];
				if (meta.seq == 0u || (nowMs - meta.tickMs) > kHashFingerprintStaleMs || meta.normalizedPath.empty()) {
					continue;
				}

				const int baseScore = (key.consumed == 0u ? 4 : 0) + (key.threadId == a_threadId ? 2 : 0);

				// Tier 1: Dual hash match (head + middle row of Mip 0).
				if (a_hashMid != 0u && key.hashMid != 0u) {
					if (key.hashMid == a_hashMid) {
						const int score = baseScore + 10;
						if (score > bestDualScore || (score == bestDualScore && meta.seq > bestDualSeq)) {
							bestDualScore = score;
							bestDualSeq = meta.seq;
							bestDualSlot = i;
						}
					}
					// Reject entries whose middle-row hash explicitly contradicts this texture (prevents black-corner collisions).
					continue;
				}

				// Tier 2: Head hash match when one side did not hash the middle row.
				if (baseScore > bestHeadScore || (baseScore == bestHeadScore && meta.seq > bestHeadSeq)) {
					bestHeadScore = baseScore;
					bestHeadSeq = meta.seq;
					bestHeadSlot = i;
				}
			}

			const size_t chosen = (bestDualSlot < kFingerprintRingSize) ? bestDualSlot : bestHeadSlot;
			if (chosen < kFingerprintRingSize) {
				hotKeys_[chosen].consumed = 1u;
				return metas_[chosen].normalizedPath;
			}
			return {};
		}

		std::string ResolveHeaderOrSizeFallback(
			uint32_t a_width,
			uint32_t a_height,
			uint32_t a_effectiveMips,
			texture_streaming::BcFormatFamily a_bcFamily,
			uint64_t a_origBytes)
		{
			if (g_shutdownStarted.load(std::memory_order_acquire)) {
				return {};
			}

			const uint64_t nowMs = GetTickCount64();
			const uint8_t familyByte = static_cast<uint8_t>(a_bcFamily);

			std::scoped_lock lock(mutex_);

			// Tier 4: Unambiguous cross-thread DDS header match (only when exactly one recent unconsumed header matches).
			{
				size_t uniqueSlot = kFingerprintRingSize;
				bool ambiguous = false;
				for (size_t i = 0u; i < kFingerprintRingSize; ++i) {
					const auto& key = hotKeys_[i];
					if (key.consumed != 0u ||
						key.hashHead != 0u ||
						key.width != a_width ||
						key.height != a_height ||
						key.bcFamily != familyByte ||
						key.effectiveMips != static_cast<uint16_t>(a_effectiveMips)) {
						continue;
					}
					const auto& meta = metas_[i];
					if (meta.seq == 0u || (nowMs - meta.tickMs) > kHeaderOrSizeStaleMs || meta.normalizedPath.empty()) {
						continue;
					}
					if (uniqueSlot == kFingerprintRingSize) {
						uniqueSlot = i;
					} else if (metas_[uniqueSlot].normalizedPath != meta.normalizedPath) {
						ambiguous = true;
						break;
					}
				}
				if (!ambiguous && uniqueSlot < kFingerprintRingSize) {
					hotKeys_[uniqueSlot].consumed = 1u;
					return metas_[uniqueSlot].normalizedPath;
				}
			}

			// Tier 5: Unambiguous AsyncStream totalSize match (128 + origBytes or 148 + origBytes).
			if (a_origBytes > 0u) {
				const uint64_t expectedStd = kDdsHeaderSize + a_origBytes;
				const uint64_t expectedDx10 = kDdsDx10HeaderSize + a_origBytes;
				size_t uniqueAsync = kAsyncOpenRingSize;
				bool ambiguous = false;
				for (size_t i = 0u; i < kAsyncOpenRingSize; ++i) {
					const auto& entry = asyncRing_[i];
					if (entry.consumed || entry.normalizedPath.empty() || (nowMs - entry.tickMs) > kHeaderOrSizeStaleMs) {
						continue;
					}
					const uint64_t sz = entry.totalSize;
					if (sz != expectedStd && sz != expectedDx10) {
						continue;
					}
					if (uniqueAsync == kAsyncOpenRingSize) {
						uniqueAsync = i;
					} else if (asyncRing_[uniqueAsync].normalizedPath != entry.normalizedPath) {
						ambiguous = true;
						break;
					}
				}
				if (!ambiguous && uniqueAsync < kAsyncOpenRingSize) {
					asyncRing_[uniqueAsync].consumed = true;
					return asyncRing_[uniqueAsync].normalizedPath;
				}
			}

			return {};
		}

	private:
		void EvictOverflowStreamsLocked()
		{
			while (activeOrder_.size() > kMaxActiveStreams) {
				const auto [oldest, oldestSeq] = activeOrder_.front();
				activeOrder_.pop_front();
				if (const auto it = activeStreams_.find(oldest);
					it != activeStreams_.end() && it->second.streamSeq == oldestSeq) {
					activeStreams_.erase(it);
				}
			}
		}

		void UpdatePublishedPathLocked(const ActiveStreamState& a_st)
		{
			if (a_st.fingerprintSlot < kFingerprintRingSize &&
				metas_[a_st.fingerprintSlot].seq == a_st.fingerprintSeq) {
				metas_[a_st.fingerprintSlot].normalizedPath = a_st.normalizedPath;
			}
		}

		void PublishFingerprintLocked(ActiveStreamState& a_st, uint32_t a_threadId, uint64_t a_nowMs)
		{
			uint32_t slot = a_st.fingerprintSlot;
			if (slot >= kFingerprintRingSize || metas_[slot].seq != a_st.fingerprintSeq) {
				slot = static_cast<uint32_t>(fingerprintWriteIdx_ % kFingerprintRingSize);
				++fingerprintWriteIdx_;
				a_st.fingerprintSlot = slot;
				a_st.fingerprintSeq = ++nextSeq_;
			}

			auto& key = hotKeys_[slot];
			key.hashHead = a_st.hashHead;
			key.hashMid = a_st.hashMid;
			key.width = a_st.header.width;
			key.height = a_st.header.height;
			key.effectiveMips = static_cast<uint16_t>(a_st.header.effectiveMips);
			key.bcFamily = static_cast<uint8_t>(a_st.header.bcFamily);
			key.consumed = 0u;
			key.threadId = a_threadId;

			auto& meta = metas_[slot];
			meta.seq = a_st.fingerprintSeq;
			meta.tickMs = a_nowMs;
			meta.normalizedPath = a_st.normalizedPath;
		}

		mutable std::mutex mutex_;
		ankerl::unordered_dense::map<const RE::BSResource::StreamBase*, ActiveStreamState> activeStreams_;
		std::deque<std::pair<const RE::BSResource::StreamBase*, uint64_t>> activeOrder_;
		uint64_t nextStreamSeq_ = 0u;

		std::array<FingerprintHotKey, kFingerprintRingSize> hotKeys_{};
		std::array<FingerprintMeta, kFingerprintRingSize> metas_{};
		size_t fingerprintWriteIdx_ = 0u;
		uint64_t nextSeq_ = 0u;

		std::array<AsyncOpenEntry, kAsyncOpenRingSize> asyncRing_{};
		size_t asyncWriteIdx_ = 0u;
	};

	StreamPathTracker& GetStreamTracker()
	{
		static auto* s_tracker = new StreamPathTracker();
		return *s_tracker;
	}

	std::string BuildLocationNormalizedPath(RE::BSResource::Location* a_this, int a_locationKind, const char* a_path)
	{
		if (a_path == nullptr || a_path[0] == '\0' || !EndsWithDdsInsensitive(a_path)) {
			return {};
		}

		std::string norm = texture_streaming::NormalizeResourcePath(a_path);
		if (a_locationKind == 2 && a_this != nullptr &&
			!norm.starts_with("textures\\") &&
			!norm.starts_with("interface\\") &&
			!norm.starts_with("menus\\")) {
			const auto* looseLoc = static_cast<const RE::BSResource::LooseFileLocation*>(a_this);
			if (const char* pfx = looseLoc->prefix.c_str(); pfx != nullptr && pfx[0] != '\0') {
				std::string combined;
				combined.reserve(std::strlen(pfx) + 1u + std::strlen(a_path));
				combined.append(pfx);
				combined.push_back('\\');
				combined.append(a_path);
				norm = texture_streaming::NormalizeResourcePath(combined);
			}
		}
		return norm;
	}

	std::string TryFallbackStreamDdsPath(const RE::BSResource::Stream* a_stream)
	{
		if (!t_pendingOpenDdsPath.empty()) {
			return t_pendingOpenDdsPath;
		}
		if (a_stream == nullptr || t_inStreamNameQuery) {
			return {};
		}
		ScopedBoolGuard guard(t_inStreamNameQuery);
		RE::BSFixedString name;
		if (a_stream->DoGetName(name) && name.c_str() != nullptr && name.c_str()[0] != '\0') {
			const std::string_view sv(name.c_str());
			if (EndsWithDdsInsensitive(sv)) {
				return texture_streaming::NormalizeResourcePath(sv);
			}
		}
		return {};
	}

	std::string ResolveDdsPathForTexture(
		uint32_t a_width,
		uint32_t a_height,
		uint32_t a_effectiveMips,
		texture_streaming::BcFormatFamily a_bcFamily,
		uint64_t a_origBytes,
		uint64_t a_hashHead,
		uint64_t a_hashMid,
		texture_streaming::PathMatchSource& a_outSource)
	{
		a_outSource = texture_streaming::PathMatchSource::None;
		const uint32_t tid = GetCurrentThreadId();
		auto& tracker = GetStreamTracker();

		// Tier 1 & 2: Exact cross-thread Mip 0 pixel hash match.
		if (std::string matched = tracker.ResolveHashMatch(
				a_width, a_height, a_effectiveMips, a_bcFamily, a_hashHead, a_hashMid, tid);
			!matched.empty()) {
			a_outSource = texture_streaming::PathMatchSource::HashMatch;
			return matched;
		}

		// Tier 3: Fresh same-thread path hint (checked before Tier 4/5 so we never consume an unrelated fallback slot).
		if (!t_lastDdsPath.empty()) {
			const uint64_t nowMs = GetTickCount64();
			if ((nowMs - t_lastDdsPathTickMs) <= kThreadDdsPathStaleMs) {
				const bool headerMatches = !t_lastDdsHeaderValid ||
				                           (t_lastDdsWidth == a_width && t_lastDdsHeight == a_height && t_lastDdsBcFamily == a_bcFamily);
				if (headerMatches) {
					a_outSource = texture_streaming::PathMatchSource::ThreadLocal;
					return t_lastDdsPath;
				}
			} else {
				ClearThreadDdsPath();
			}
		}

		// Tier 4 & 5: Unambiguous cross-thread DDS header or AsyncStream totalSize fallback.
		if (std::string fallback = tracker.ResolveHeaderOrSizeFallback(
				a_width, a_height, a_effectiveMips, a_bcFamily, a_origBytes);
			!fallback.empty()) {
			a_outSource = texture_streaming::PathMatchSource::HeaderOrSize;
			return fallback;
		}

		return {};
	}

	template <int LocationKind>
	struct BSResourceLocation_DoCreateStream
	{
		static RE::BSResource::ErrorCode thunk(
			RE::BSResource::Location* a_this,
			const char* a_path,
			RE::BSTSmartPointer<RE::BSResource::Stream>& a_stream,
			RE::BSResource::Location*& a_location,
			bool a_readOnly)
		{
			if (texture_streaming::ScopedInternalCallGuard::IsActive() ||
				g_shutdownStarted.load(std::memory_order_acquire)) {
				return func(a_this, a_path, a_stream, a_location, a_readOnly);
			}

			const std::string normPath = BuildLocationNormalizedPath(a_this, LocationKind, a_path);
			if (normPath.empty()) {
				return func(a_this, a_path, a_stream, a_location, a_readOnly);
			}

			ScopedPendingOpenPath pendingGuard(normPath);
			SetThreadDdsPathHint(normPath);

			const auto result = func(a_this, a_path, a_stream, a_location, a_readOnly);
			if (result == RE::BSResource::ErrorCode::kNone && a_stream.get() != nullptr) {
				GetStreamTracker().RegisterStream(a_stream.get(), normPath, a_stream->totalSize, false);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int LocationKind>
	struct BSResourceLocation_DoCreateAsyncStream
	{
		static RE::BSResource::ErrorCode thunk(
			RE::BSResource::Location* a_this,
			const char* a_path,
			RE::BSTSmartPointer<RE::BSResource::AsyncStream>& a_out,
			RE::BSResource::Location*& a_location,
			bool a_readOnly)
		{
			if (texture_streaming::ScopedInternalCallGuard::IsActive() ||
				g_shutdownStarted.load(std::memory_order_acquire)) {
				return func(a_this, a_path, a_out, a_location, a_readOnly);
			}

			const std::string normPath = BuildLocationNormalizedPath(a_this, LocationKind, a_path);
			if (normPath.empty()) {
				return func(a_this, a_path, a_out, a_location, a_readOnly);
			}

			SetThreadDdsPathHint(normPath);
			const auto result = func(a_this, a_path, a_out, a_location, a_readOnly);
			if (result == RE::BSResource::ErrorCode::kNone && a_out.get() != nullptr) {
				GetStreamTracker().RegisterStream(a_out.get(), normPath, a_out->totalSize, true);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoOpen
	{
		static RE::BSResource::ErrorCode thunk(RE::BSResource::Stream* a_this)
		{
			const auto result = func(a_this);
			if (result == RE::BSResource::ErrorCode::kNone &&
				a_this != nullptr &&
				!texture_streaming::ScopedInternalCallGuard::IsActive() &&
				!g_shutdownStarted.load(std::memory_order_acquire)) {
				auto& tracker = GetStreamTracker();
				std::string fallbackPath;
				if (!tracker.HasTrackedStream(a_this)) {
					fallbackPath = TryFallbackStreamDdsPath(a_this);
				}
				tracker.OnStreamOpen(a_this, fallbackPath, a_this->totalSize);
				if (!fallbackPath.empty()) {
					SetThreadDdsPathHint(fallbackPath);
				}
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoClose
	{
		static void thunk(RE::BSResource::Stream* a_this)
		{
			if (a_this != nullptr && !g_shutdownStarted.load(std::memory_order_acquire)) {
				GetStreamTracker().OnStreamClose(a_this);
			}
			func(a_this);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoClone
	{
		static void thunk(const RE::BSResource::Stream* a_this, RE::BSTSmartPointer<RE::BSResource::Stream>& a_out)
		{
			func(a_this, a_out);
			if (a_this != nullptr &&
				a_out.get() != nullptr &&
				!texture_streaming::ScopedInternalCallGuard::IsActive() &&
				!g_shutdownStarted.load(std::memory_order_acquire)) {
				GetStreamTracker().OnStreamClone(a_this, a_out.get(), false);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoRead
	{
		static RE::BSResource::ErrorCode thunk(const RE::BSResource::Stream* a_this, void* a_buffer, std::uint64_t a_toRead, std::uint64_t& a_read)
		{
			const auto result = func(a_this, a_buffer, a_toRead, a_read);
			if (result == RE::BSResource::ErrorCode::kNone &&
				a_this != nullptr &&
				a_buffer != nullptr &&
				a_read > 0u &&
				!texture_streaming::ScopedInternalCallGuard::IsActive() &&
				!g_shutdownStarted.load(std::memory_order_acquire)) {
				auto& tracker = GetStreamTracker();
				std::string fallbackPath;
				if (!tracker.HasTrackedStream(a_this)) {
					fallbackPath = TryFallbackStreamDdsPath(a_this);
				}
				std::string parsedPath;
				ParsedDdsHeader parsedHeader{};
				tracker.OnStreamRead(a_this, static_cast<const uint8_t*>(a_buffer), a_read, fallbackPath, parsedPath, parsedHeader);
				if (!parsedPath.empty() && parsedHeader.valid) {
					SetThreadDdsHeaderHint(parsedPath, parsedHeader.width, parsedHeader.height, parsedHeader.bcFamily);
				}
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoSeek
	{
		static RE::BSResource::ErrorCode thunk(const RE::BSResource::Stream* a_this, std::uint64_t a_toSeek, RE::BSResource::SeekMode a_mode, std::uint64_t& a_sought)
		{
			const auto result = func(a_this, a_toSeek, a_mode, a_sought);
			if (result == RE::BSResource::ErrorCode::kNone &&
				a_this != nullptr &&
				!texture_streaming::ScopedInternalCallGuard::IsActive() &&
				!g_shutdownStarted.load(std::memory_order_acquire)) {
				GetStreamTracker().OnStreamSeek(a_this, a_sought);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoCreateAsync
	{
		static RE::BSResource::ErrorCode thunk(const RE::BSResource::Stream* a_this, RE::BSTSmartPointer<RE::BSResource::AsyncStream>& a_streamOut)
		{
			const auto result = func(a_this, a_streamOut);
			if (result == RE::BSResource::ErrorCode::kNone &&
				a_this != nullptr &&
				a_streamOut.get() != nullptr &&
				!texture_streaming::ScopedInternalCallGuard::IsActive() &&
				!g_shutdownStarted.load(std::memory_order_acquire)) {
				GetStreamTracker().OnStreamClone(a_this, a_streamOut.get(), true);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int SetKind>
	struct BSTextureSet_SetTexture
	{
		static void thunk(RE::BSTextureSet* a_this, RE::BSTextureSet::Texture a_texture, RE::NiSourceTexturePtr& a_srcTexture)
		{
			if (a_this == nullptr ||
				texture_streaming::ScopedInternalCallGuard::IsActive() ||
				g_shutdownStarted.load(std::memory_order_acquire)) {
				func(a_this, a_texture, a_srcTexture);
				return;
			}

			std::string normHint;
			if (static_cast<uint32_t>(a_texture) < static_cast<uint32_t>(RE::BSTextureSet::Texture::kTotal)) {
				if (const char* rawPath = a_this->GetTexturePath(a_texture); rawPath != nullptr && rawPath[0] != '\0' && EndsWithDdsInsensitive(rawPath)) {
					normHint = texture_streaming::NormalizeResourcePath(rawPath);
					SetThreadDdsPathHint(normHint);
				}
			}

			if (!normHint.empty()) {
				ScopedPendingOpenPath pendingGuard(normHint);
				func(a_this, a_texture, a_srcTexture);
			} else {
				func(a_this, a_texture, a_srcTexture);
			}

			if (auto* srcTex = a_srcTexture.get()) {
				std::string bestPath;
				if (srcTex->name.c_str() != nullptr && srcTex->name.c_str()[0] != '\0') {
					bestPath = texture_streaming::NormalizeResourcePath(srcTex->name.c_str());
				} else {
					bestPath = normHint;
				}

				if (!bestPath.empty() && srcTex->resourceStream != nullptr) {
					GetStreamTracker().RegisterStream(srcTex->resourceStream, bestPath, srcTex->resourceStream->totalSize, false);
				}

				if (srcTex->rendererTexture != nullptr && srcTex->rendererTexture->texture != nullptr) {
					if (auto* instance = TextureStreaming::GetSingleton()) {
						const bool isNormalSlot = (a_texture == RE::BSTextureSet::Texture::kNormal);
						const bool forcePin = isNormalSlot && instance->GetBudgetManager().GetConfig().protectNormalMaps;
						if (!bestPath.empty() || forcePin) {
							instance->GetStreamWorker().ObserveNiSourceTexturePath(srcTex, bestPath, forcePin);
						}
					}
				}
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct NiSourceTexture_Dtor
	{
		// MSVC x64 scalar deleting destructor takes (this, flags) and returns this.
		static void* thunk(RE::NiSourceTexture* a_this, std::uint32_t a_flags)
		{
			if (!g_shutdownStarted.load(std::memory_order_acquire)) {
				if (auto* instance = TextureStreaming::GetSingleton()) {
					instance->GetStreamWorker().OnNiSourceTextureDestroyed(a_this);
				}
			}
			return func(a_this, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void EraseStalePendingIfNonTrimmed(TextureStreaming* a_instance, HRESULT a_hr, ID3D11Texture2D** a_outTexture)
	{
		if (SUCCEEDED(a_hr) && a_outTexture != nullptr && *a_outTexture != nullptr && a_instance != nullptr) {
			a_instance->GetStreamWorker().ErasePendingCreatedTexture(*a_outTexture);
		}
	}

	struct ID3D11Device_CreateTexture2D
	{
		static HRESULT STDMETHODCALLTYPE thunk(
			ID3D11Device* a_this,
			const D3D11_TEXTURE2D_DESC* a_desc,
			const D3D11_SUBRESOURCE_DATA* a_initialData,
			ID3D11Texture2D** a_outTexture)
		{
			auto* instance = TextureStreaming::GetSingleton();
			if (instance == nullptr ||
				!instance->IsActive() ||
				!instance->GetBudgetManager().IsEnabledFast() ||
				g_shutdownStarted.load(std::memory_order_acquire) ||
				a_desc == nullptr ||
				a_initialData == nullptr ||
				a_outTexture == nullptr ||
				t_inCreateTexture2DHook ||
				texture_streaming::ScopedInternalCallGuard::IsActive()) {
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			ScopedBoolGuard reentrancyGuard(t_inCreateTexture2DHook);

			// Fast pass-through for render targets, cubemaps, arrays, small (<1K), non-BCn, and 1-mip textures.
			if (!texture_streaming::IsDescEligibleForStreaming(*a_desc, true, a_initialData)) {
				if (texture_streaming::IsBlockCompressedFormat(a_desc->Format) && (a_desc->Width >= 1024u || a_desc->Height >= 1024u)) {
					instance->GetStreamWorker().RecordLoadTimePinned();
				}
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			const uint32_t origMips = texture_streaming::ComputeEffectiveMipLevels(a_desc->Width, a_desc->Height, a_desc->MipLevels);
			const uint64_t origBytes = texture_streaming::EstimateTexture2DBytes(a_desc->Width, a_desc->Height, origMips, a_desc->Format);
			const auto bcFamily = texture_streaming::GetBcFormatFamily(a_desc->Format);

			uint64_t hashHead = 0u;
			uint64_t hashMid = 0u;
			ComputeMip0Hashes(*a_desc, a_initialData, bcFamily, hashHead, hashMid);

			texture_streaming::PathMatchSource matchSource = texture_streaming::PathMatchSource::None;
			const std::string resolvedPath = ResolveDdsPathForTexture(
				a_desc->Width, a_desc->Height, origMips, bcFamily, origBytes, hashHead, hashMid, matchSource);
			instance->GetStreamWorker().RecordLoadTimePathMatch(matchSource);

			texture_streaming::TextureCategory category = texture_streaming::TextureCategory::Other;
			bool pinned = false;
			const uint32_t skip = instance->GetBudgetManager().ComputeLoadTimeMipSkip(*a_desc, a_initialData, resolvedPath, category, pinned);

			if (matchSource == texture_streaming::PathMatchSource::ThreadLocal) {
				ClearThreadDdsPath();
			}

			if (pinned) {
				instance->GetStreamWorker().RecordLoadTimePinned();
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			if (skip == 0u) {
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				if (SUCCEEDED(hr) && *a_outTexture != nullptr) {
					texture_streaming::CreatedTextureRecord rec{};
					rec.normalizedPath = resolvedPath;
					rec.category = category;
					rec.pinned = false;
					rec.originalWidth = a_desc->Width;
					rec.originalHeight = a_desc->Height;
					rec.originalMipLevels = origMips;
					rec.actualWidth = a_desc->Width;
					rec.actualHeight = a_desc->Height;
					rec.actualMipLevels = origMips;
					rec.mipSkip = 0u;
					rec.textureFormat = a_desc->Format;
					rec.originalBytes = origBytes;
					rec.actualBytes = origBytes;
					rec.savedBytes = 0u;
					instance->GetStreamWorker().RecordCreatedTexture(*a_outTexture, rec);
				} else {
					EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				}
				return hr;
			}

			D3D11_TEXTURE2D_DESC trimmedDesc = *a_desc;
			trimmedDesc.Width = a_desc->Width >> skip;
			trimmedDesc.Height = a_desc->Height >> skip;
			trimmedDesc.MipLevels = origMips - skip;

			HRESULT hr = func(a_this, &trimmedDesc, a_initialData + skip, a_outTexture);
			if (FAILED(hr) || *a_outTexture == nullptr) {
				// Fail-safe fallback: never break texture loading if the driver rejects the shifted descriptor.
				hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			const uint64_t actualBytes = texture_streaming::EstimateTexture2DBytes(trimmedDesc.Width, trimmedDesc.Height, trimmedDesc.MipLevels, trimmedDesc.Format);

			texture_streaming::CreatedTextureRecord rec{};
			rec.normalizedPath = resolvedPath;
			rec.category = category;
			rec.pinned = false;
			rec.originalWidth = a_desc->Width;
			rec.originalHeight = a_desc->Height;
			rec.originalMipLevels = origMips;
			rec.actualWidth = trimmedDesc.Width;
			rec.actualHeight = trimmedDesc.Height;
			rec.actualMipLevels = trimmedDesc.MipLevels;
			rec.mipSkip = skip;
			rec.textureFormat = a_desc->Format;
			rec.originalBytes = origBytes;
			rec.actualBytes = actualBytes;
			rec.savedBytes = (origBytes > actualBytes) ? (origBytes - actualBytes) : 0u;

			instance->GetStreamWorker().RecordCreatedTexture(*a_outTexture, rec);
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ID3D11Device_CreateShaderResourceView
	{
		static HRESULT STDMETHODCALLTYPE thunk(
			ID3D11Device* a_this,
			ID3D11Resource* a_resource,
			const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
			ID3D11ShaderResourceView** a_outSRV)
		{
			auto* instance = TextureStreaming::GetSingleton();
			if (instance == nullptr ||
				a_resource == nullptr ||
				a_desc == nullptr ||
				a_desc->ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
				t_inCreateSRVHook ||
				texture_streaming::ScopedInternalCallGuard::IsActive()) {
				return func(a_this, a_resource, a_desc, a_outSRV);
			}

			uint32_t cachedMips = 0u;
			if (!instance->GetStreamWorker().TryGetTrimmedMipLevels(a_resource, cachedMips) || cachedMips == 0u) {
				return func(a_this, a_resource, a_desc, a_outSRV);
			}

			ScopedBoolGuard reentrancyGuard(t_inCreateSRVHook);

			if (a_desc->Texture2D.MipLevels != static_cast<UINT>(-1)) {
				// Verify live resource mip count via pure-CPU GetDesc() so address reuse (ABA) can never clamp an untrimmed texture.
				winrt::com_ptr<ID3D11Texture2D> liveTex;
				if (SUCCEEDED(a_resource->QueryInterface(liveTex.put())) && liveTex) {
					D3D11_TEXTURE2D_DESC liveDesc{};
					liveTex->GetDesc(&liveDesc);
					const uint32_t liveMips = liveDesc.MipLevels;
					if (liveMips > 0u) {
						const bool needsClamp = (a_desc->Texture2D.MostDetailedMip >= liveMips) ||
						                        (a_desc->Texture2D.MipLevels > (liveMips - a_desc->Texture2D.MostDetailedMip));
						if (needsClamp) {
							D3D11_SHADER_RESOURCE_VIEW_DESC clamped = *a_desc;
							clamped.Texture2D.MostDetailedMip = std::min(clamped.Texture2D.MostDetailedMip, liveMips - 1u);
							const UINT remaining = liveMips - clamped.Texture2D.MostDetailedMip;
							clamped.Texture2D.MipLevels = std::min(clamped.Texture2D.MipLevels, remaining);
							return func(a_this, a_resource, &clamped, a_outSRV);
						}
					}
				}
			}

			return func(a_this, a_resource, a_desc, a_outSRV);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	const char* LocalizedPressureLabel(texture_streaming::PressureState a_state)
	{
		switch (a_state) {
		case texture_streaming::PressureState::Recovery:
			return T(TKEY("pressure_recovery"), "Recovery (Streaming Mip 0)");
		case texture_streaming::PressureState::Normal:
			return T(TKEY("pressure_normal"), "Normal");
		case texture_streaming::PressureState::High:
			return T(TKEY("pressure_high"), "High (Trimming Loads)");
		case texture_streaming::PressureState::Critical:
			return T(TKEY("pressure_critical"), "Critical (Trim + LRU Demote)");
		default:
			return T(TKEY("pressure_unknown"), "Unknown");
		}
	}

	const char* LocalizedActionLabel(texture_streaming::StreamAction a_action)
	{
		switch (a_action) {
		case texture_streaming::StreamAction::LoadTrim:
			return T(TKEY("action_trim"), "TRIM");
		case texture_streaming::StreamAction::Promote:
			return T(TKEY("action_promote"), "PROMOTE");
		case texture_streaming::StreamAction::Demote:
			return T(TKEY("action_demote"), "DEMOTE");
		default:
			return T(TKEY("action_unknown"), "OTHER");
		}
	}

	bool DrawResolutionCapCombo(const char* a_label, uint32_t& a_value)
	{
		int currentIdx = 3;  // Default 4096
		for (int i = 0; i < static_cast<int>(kResolutionCaps.size()); ++i) {
			if (a_value == kResolutionCaps[static_cast<size_t>(i)]) {
				currentIdx = i;
				break;
			}
		}

		const std::array<const char*, 5> labels = {
			T(TKEY("cap_512"), "512 x 512"),
			T(TKEY("cap_1024"), "1024 x 1024"),
			T(TKEY("cap_2048"), "2048 x 2048"),
			T(TKEY("cap_4096"), "4096 x 4096"),
			T(TKEY("cap_8192"), "8192 x 8192 (Uncapped)")
		};

		if (ImGui::Combo(a_label, &currentIdx, labels.data(), static_cast<int>(labels.size()))) {
			a_value = kResolutionCaps[static_cast<size_t>(currentIdx)];
			return true;
		}
		return false;
	}
}  // namespace

TextureStreaming::TextureStreaming()
{
	if (s_instance == nullptr) {
		s_instance = this;
	}
	streamWorker_.BindBudgetManager(&budgetManager_);
	SyncBudgetConfig();
}

TextureStreaming::~TextureStreaming()
{
	Shutdown(true);
	if (s_instance == this) {
		s_instance = nullptr;
	}
}

TextureStreaming* TextureStreaming::GetSingleton()
{
	if (s_instance != nullptr) {
		return s_instance;
	}
	static TextureStreaming fallbackInstance;
	return &fallbackInstance;
}

bool TextureStreaming::AreDeviceHooksInstalled() noexcept
{
	return g_deviceHooksInstalled.load(std::memory_order_acquire);
}

bool TextureStreaming::AreEngineHooksInstalled() noexcept
{
	return g_engineHooksInstalled.load(std::memory_order_acquire);
}

void TextureStreaming::InstallEngineHooks()
{
	std::scoped_lock lock(g_hookInstallMutex);
	if (g_engineHooksInstalled.load(std::memory_order_acquire)) {
		return;
	}

	logger::info("[TextureStreaming] Installing BSResource location/stream, BSTextureSet, and NiSourceTexture hooks");
	// BSResource::Location: 0x03 = DoCreateStream, 0x04 = DoCreateAsyncStream.
	stl::write_vfunc<0x03, BSResourceLocation_DoCreateStream<0>>(RE::VTABLE_BSResource____GlobalLocations[0]);
	stl::write_vfunc<0x04, BSResourceLocation_DoCreateAsyncStream<0>>(RE::VTABLE_BSResource____GlobalLocations[0]);

	stl::write_vfunc<0x03, BSResourceLocation_DoCreateStream<1>>(RE::VTABLE_BSResource____GlobalPaths[0]);
	stl::write_vfunc<0x04, BSResourceLocation_DoCreateAsyncStream<1>>(RE::VTABLE_BSResource____GlobalPaths[0]);

	stl::write_vfunc<0x03, BSResourceLocation_DoCreateStream<2>>(RE::VTABLE_BSResource__LooseFileLocation[0]);
	stl::write_vfunc<0x04, BSResourceLocation_DoCreateAsyncStream<2>>(RE::VTABLE_BSResource__LooseFileLocation[0]);

	stl::write_vfunc<0x03, BSResourceLocation_DoCreateStream<3>>(RE::VTABLE_BSResource____LocationTree[0]);
	stl::write_vfunc<0x04, BSResourceLocation_DoCreateAsyncStream<3>>(RE::VTABLE_BSResource____LocationTree[0]);

	// BSResource::Stream: 0x01 = DoOpen, 0x02 = DoClose, 0x05 = DoClone, 0x06 = DoRead, 0x08 = DoSeek, 0x0B = DoCreateAsync.
	stl::write_vfunc<0x01, BSResourceStream_DoOpen<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);
	stl::write_vfunc<0x02, BSResourceStream_DoClose<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);
	stl::write_vfunc<0x05, BSResourceStream_DoClone<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);
	stl::write_vfunc<0x06, BSResourceStream_DoRead<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);
	stl::write_vfunc<0x08, BSResourceStream_DoSeek<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);
	stl::write_vfunc<0x0B, BSResourceStream_DoCreateAsync<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);

	stl::write_vfunc<0x01, BSResourceStream_DoOpen<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);
	stl::write_vfunc<0x02, BSResourceStream_DoClose<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);
	stl::write_vfunc<0x05, BSResourceStream_DoClone<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);
	stl::write_vfunc<0x06, BSResourceStream_DoRead<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);
	stl::write_vfunc<0x08, BSResourceStream_DoSeek<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);
	stl::write_vfunc<0x0B, BSResourceStream_DoCreateAsync<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);

	stl::write_vfunc<0x01, BSResourceStream_DoOpen<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);
	stl::write_vfunc<0x02, BSResourceStream_DoClose<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);
	stl::write_vfunc<0x05, BSResourceStream_DoClone<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);
	stl::write_vfunc<0x06, BSResourceStream_DoRead<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);
	stl::write_vfunc<0x08, BSResourceStream_DoSeek<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);
	stl::write_vfunc<0x0B, BSResourceStream_DoCreateAsync<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);

	// BSTextureSet: 0x26 = SetTexture (captures texture path hints, resourceStream tags, and NiSourceTexture backfills).
	stl::write_vfunc<0x26, BSTextureSet_SetTexture<0>>(RE::VTABLE_BSShaderTextureSet[0]);
	stl::write_vfunc<0x26, BSTextureSet_SetTexture<1>>(RE::VTABLE_BGSTextureSet[1]);

	stl::write_vfunc<0x00, NiSourceTexture_Dtor>(RE::VTABLE_NiSourceTexture[0]);
	g_engineHooksInstalled.store(true, std::memory_order_release);
}

void TextureStreaming::InstallDeviceHooks(ID3D11Device* a_device)
{
	if (a_device == nullptr) {
		return;
	}

	InstallEngineHooks();

	std::scoped_lock lock(g_hookInstallMutex);
	if (g_deviceHooksInstalled.load(std::memory_order_acquire)) {
		return;
	}

	logger::info("[TextureStreaming] Installing ID3D11Device CreateTexture2D and CreateShaderResourceView vtable hooks");
	// ID3D11DeviceVtbl: 5 = CreateTexture2D, 7 = CreateShaderResourceView.
	stl::detour_vfunc<5, ID3D11Device_CreateTexture2D>(a_device);
	stl::detour_vfunc<7, ID3D11Device_CreateShaderResourceView>(a_device);
	g_deviceHooksInstalled.store(true, std::memory_order_release);

	if (auto* instance = GetSingleton()) {
		instance->GetBudgetManager().Initialize(a_device);
	}
}

void TextureStreaming::ClampSettings()
{
	settings.TargetVRAMUsagePercent = std::isfinite(settings.TargetVRAMUsagePercent) ?
	                                      std::clamp(settings.TargetVRAMUsagePercent, 50.0f, 95.0f) :
	                                      80.0f;
	settings.MinHeadroomMB = std::clamp(settings.MinHeadroomMB, 256u, 8192u);
	settings.MaxUploadMBPerFrame = std::clamp(settings.MaxUploadMBPerFrame, 2u, 64u);

	settings.MaxResDefault = SanitizeResolutionCap(settings.MaxResDefault, 4096u);
	settings.MaxResLandscape = SanitizeResolutionCap(settings.MaxResLandscape, 4096u);
	settings.MaxResArchitecture = SanitizeResolutionCap(settings.MaxResArchitecture, 4096u);
	settings.MaxResClutter = SanitizeResolutionCap(settings.MaxResClutter, 2048u);
	settings.MaxResFoliage = SanitizeResolutionCap(settings.MaxResFoliage, 2048u);
	settings.MaxResEffects = SanitizeResolutionCap(settings.MaxResEffects, 2048u);
}

void TextureStreaming::SyncBudgetConfig()
{
	texture_streaming::BudgetConfig cfg{};
	cfg.enabled = loaded && settings.Enabled;
	cfg.targetVramUsagePercent = settings.TargetVRAMUsagePercent;
	cfg.minHeadroomMB = settings.MinHeadroomMB;
	cfg.enableDynamicBudgetTrim = settings.EnableDynamicBudgetTrim;
	cfg.enableAsyncRestream = settings.EnableAsyncRestream;
	cfg.maxUploadMBPerFrame = settings.MaxUploadMBPerFrame;

	cfg.maxResDefault = settings.MaxResDefault;
	cfg.maxResLandscape = settings.MaxResLandscape;
	cfg.maxResArchitecture = settings.MaxResArchitecture;
	cfg.maxResClutter = settings.MaxResClutter;
	cfg.maxResFoliage = settings.MaxResFoliage;
	cfg.maxResEffects = settings.MaxResEffects;

	cfg.protectNormalMaps = settings.ProtectNormalMaps;
	cfg.protectCharactersAndWeapons = settings.ProtectCharactersAndWeapons;
	cfg.protectUIAndFonts = settings.ProtectUIAndFonts;
	cfg.protectSkyWaterAndLUTs = settings.ProtectSkyWaterAndLUTs;

	budgetManager_.UpdateConfig(cfg);
}

void TextureStreaming::Load()
{
	InstallEngineHooks();
	SyncBudgetConfig();
}

void TextureStreaming::SetupResources()
{
	SyncBudgetConfig();
	if (auto* device = globals::d3d::device) {
		InstallDeviceHooks(device);
		budgetManager_.Initialize(device);
		streamWorker_.Initialize(device, &budgetManager_);
	}
}

void TextureStreaming::Prepass()
{
	if (!loaded) {
		return;
	}
	const auto vram = budgetManager_.PollVramInfo(true);
	streamWorker_.ProcessFrame(vram);
}

void TextureStreaming::Reset()
{
	SyncBudgetConfig();
	if (auto* device = globals::d3d::device) {
		budgetManager_.Initialize(device);
	}
}

void TextureStreaming::GameReset()
{
	streamWorker_.OnGameReset();
}

void TextureStreaming::Shutdown(bool a_fromDestructor)
{
	g_shutdownStarted.store(true, std::memory_order_release);
	const bool detachForExit = a_fromDestructor || globals::game::quitGame.load(std::memory_order_acquire);
	texture_streaming::BudgetConfig disabled{};
	disabled.enabled = false;
	budgetManager_.UpdateConfig(disabled);
	streamWorker_.Shutdown(detachForExit);
	budgetManager_.Shutdown(detachForExit);
}

void TextureStreaming::RestoreDefaultSettings()
{
	settings = {};
	ClampSettings();
	SyncBudgetConfig();
}

void TextureStreaming::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampSettings();
	SyncBudgetConfig();
}

void TextureStreaming::SaveSettings(json& o_json)
{
	o_json = settings;
}

void TextureStreaming::DrawSettings()
{
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const auto vram = budgetManager_.GetCachedVramSnapshot();
	const auto telemetry = streamWorker_.GetTelemetry();

	bool changed = false;

	if (ImGui::Checkbox(T(TKEY("enabled"), "Enable Texture Streaming"), &settings.Enabled)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"),
									 "Dynamically trims high-resolution BCn mip chains when GPU VRAM approaches your target threshold and streams Mip 0 back asynchronously as headroom recovers."));
	}

	// Compact live VRAM summary bar
	if (vram.valid && vram.budgetBytes > 0u) {
		const double usedGB = static_cast<double>(vram.currentUsageBytes) / kBytesPerGB;
		const double budgetGB = static_cast<double>(vram.budgetBytes) / kBytesPerGB;
		const double savedMB = static_cast<double>(telemetry.loadTimeBytesSaved) / kBytesPerMB;
		const float fraction = std::clamp(vram.usagePercent / 100.0f, 0.0f, 1.0f);

		ImVec4 barColor = palette.SuccessColor;
		if (vram.pressure == texture_streaming::PressureState::Critical) {
			barColor = palette.Error;
		} else if (vram.pressure == texture_streaming::PressureState::High) {
			barColor = palette.Warning;
		}

		ImGui::TextColored(barColor,
			T(TKEY("vram_summary_line"), "Local VRAM: %.2f / %.2f GB (%.1f%%) | %s | Load Trim Saved: %.1f MB"),
			usedGB,
			budgetGB,
			vram.usagePercent,
			LocalizedPressureLabel(vram.pressure),
			savedMB);

		{
			ScopedStyleColor barStyle(ImGuiCol_PlotHistogram, barColor);
			ImGui::ProgressBar(fraction, ImVec2(-FLT_MIN, 0.0f), "");
		}
	}

	{
		auto disableGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SeparatorText(T(TKEY("section_vram_budget"), "VRAM Budget & Async Streaming"));

		if (ImGui::SliderFloat(T(TKEY("target_vram_percent"), "Target VRAM Usage (%)"), &settings.TargetVRAMUsagePercent, 50.0f, 95.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("target_vram_percent_tooltip"),
										 "GPU local VRAM usage percentage at which load-time mip trimming activates. Mip 0 recovery begins below Target - 5%, and cold LRU demotion activates above Target + 3%."));
		}

		int headroomMB = static_cast<int>(settings.MinHeadroomMB);
		if (ImGui::SliderInt(T(TKEY("min_headroom_mb"), "Minimum VRAM Headroom (MB)"), &headroomMB, 256, 8192, "%d MB", ImGuiSliderFlags_AlwaysClamp)) {
			settings.MinHeadroomMB = static_cast<uint32_t>(headroomMB);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("min_headroom_mb_tooltip"),
										 "Minimum free VRAM reserve kept available for render targets, frame generation, and DX12 buffers before trimming engages."));
		}

		if (ImGui::Checkbox(T(TKEY("dynamic_budget_trim"), "Dynamic Load-Time Budget Trimming"), &settings.EnableDynamicBudgetTrim)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("dynamic_budget_trim_tooltip"),
										 "Drops top BCn mip levels at CreateTexture2D load time when VRAM exceeds target pressure, cutting 4K->2K memory by 75% with zero frame hitch."));
		}

		if (ImGui::Checkbox(T(TKEY("async_restream"), "Async Background Mip 0 Re-Streaming & LRU Demotion"), &settings.EnableAsyncRestream)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("async_restream_tooltip"),
										 "Streams full-resolution Mip 0 back from disk/BSA on a background thread when VRAM recovers or you approach trimmed objects, and LRU-demotes cold 4K/8K textures during spikes."));
		}

		int uploadMB = static_cast<int>(settings.MaxUploadMBPerFrame);
		if (ImGui::SliderInt(T(TKEY("max_upload_mb"), "Async Upload Budget (MB / Frame)"), &uploadMB, 2, 64, "%d MB", ImGuiSliderFlags_AlwaysClamp)) {
			settings.MaxUploadMBPerFrame = static_cast<uint32_t>(uploadMB);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("max_upload_mb_tooltip"),
										 "Maximum GPU texture upload budget per frame for background Mip 0 promotions and demotions to prevent frame-time spikes."));
		}

		ImGui::SeparatorText(T(TKEY("section_category_caps"), "Per-Category Resolution Caps"));

		if (DrawResolutionCapCombo(T(TKEY("cap_default"), "Default / Other Cap"), settings.MaxResDefault)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_landscape"), "Landscape & Terrain Cap"), settings.MaxResLandscape)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_architecture"), "Architecture & Dungeons Cap"), settings.MaxResArchitecture)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_clutter"), "Clutter & Props Cap"), settings.MaxResClutter)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_foliage"), "Foliage & Flora Cap"), settings.MaxResFoliage)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_effects"), "Effects & Decals Cap"), settings.MaxResEffects)) {
			changed = true;
		}

		ImGui::SeparatorText(T(TKEY("section_protection_pins"), "Strict Protection Pinning"));

		if (ImGui::Checkbox(T(TKEY("protect_normals"), "Protect Normal Maps (_n.dds / _msn.dds)"), &settings.ProtectNormalMaps)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_normals_tooltip"),
										 "Prevents normal maps from being trimmed or demoted, preserving crisp surface lighting and specular micro-detail."));
		}

		if (ImGui::Checkbox(T(TKEY("protect_characters"), "Protect Characters, Skin, Face, Hair, Eyes & Weapons"), &settings.ProtectCharactersAndWeapons)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_characters_tooltip"),
										 "Strictly pins character skin, FaceGen, eyes, hair, brows, beards, warpaint, scars, 1st-person hands, and weapon textures at native resolution."));
		}

		if (ImGui::Checkbox(T(TKEY("protect_ui"), "Protect UI, HUD & Fonts"), &settings.ProtectUIAndFonts)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_ui_tooltip"),
										 "Strictly pins interface, HUD, menu, loading screen, and font textures so text and icons stay razor-sharp."));
		}

		if (ImGui::Checkbox(T(TKEY("protect_sky_water_luts"), "Protect Sky, Water, Cubemaps & LUTs"), &settings.ProtectSkyWaterAndLUTs)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_sky_water_luts_tooltip"),
										 "Strictly pins sky domes, water maps, reflection cubemaps, and color-grading LUTs."));
		}
	}

	if (changed) {
		ClampSettings();
		SyncBudgetConfig();
	}
}

void TextureStreaming::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed()) {
		return;
	}

	Util::DebugSection section;
	if (!section) {
		return;
	}

	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const auto vram = budgetManager_.GetCachedVramSnapshot();
	const auto telemetry = streamWorker_.GetTelemetry();
	const float labelColWidth = 240.0f * Util::GetUIScale();

	section.Hint(T(TKEY("debug_hint"),
		"Inspect live DXGI VRAM budget pressure, D3D11 hook state, resident vs. trimmed texture counts, async mip worker queues, and recent streaming operations."));

	// Live VRAM progress bar
	if (vram.valid && vram.budgetBytes > 0u) {
		const double usedGB = static_cast<double>(vram.currentUsageBytes) / kBytesPerGB;
		const double budgetGB = static_cast<double>(vram.budgetBytes) / kBytesPerGB;
		const double headroomMB = static_cast<double>(vram.headroomBytes) / kBytesPerMB;
		const float fraction = std::clamp(vram.usagePercent / 100.0f, 0.0f, 1.0f);

		ImVec4 barColor = palette.SuccessColor;
		if (vram.pressure == texture_streaming::PressureState::Critical) {
			barColor = palette.Error;
		} else if (vram.pressure == texture_streaming::PressureState::High) {
			barColor = palette.Warning;
		}

		ImGui::TextColored(barColor,
			T(TKEY("debug_vram_detail"), "VRAM: %.2f / %.2f GB (%.1f%%) | Headroom: %.0f MB | Regime: %s"),
			usedGB,
			budgetGB,
			vram.usagePercent,
			headroomMB,
			LocalizedPressureLabel(vram.pressure));

		{
			ScopedStyleColor barStyle(ImGuiCol_PlotHistogram, barColor);
			ImGui::ProgressBar(fraction, ImVec2(-FLT_MIN, 0.0f), "");
		}
	} else {
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("debug_vram_unavailable"), "DXGI VRAM telemetry unavailable (adapter not initialized)."));
	}

	if (ImGui::BeginTable("##TextureStreamingTelemetry", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
		ImGui::TableSetupColumn(T(TKEY("col_metric"), "Metric"), ImGuiTableColumnFlags_WidthFixed, labelColWidth);
		ImGui::TableSetupColumn(T(TKEY("col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_hook_status"), "Hook Status"));
		ImGui::TableNextColumn();
		const bool hooksReady = AreDeviceHooksInstalled() && AreEngineHooksInstalled();
		ImGui::TextColored(hooksReady ? palette.SuccessColor : palette.Warning,
			T(TKEY("value_hook_status"), "D3D11 VTable: %s | BSResource/NiSourceTexture: %s"),
			AreDeviceHooksInstalled() ? T(TKEY("status_active"), "Active") : T(TKEY("status_inactive"), "Inactive"),
			AreEngineHooksInstalled() ? T(TKEY("status_active"), "Active") : T(TKEY("status_inactive"), "Inactive"));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_vram_saved"), "Estimated VRAM Saved"));
		ImGui::TableNextColumn();
		const double loadSavedMB = static_cast<double>(telemetry.loadTimeBytesSaved) / kBytesPerMB;
		const double runtimeSavedMB = static_cast<double>(-telemetry.runtimeNetBytesDelta) / kBytesPerMB;
		const double trackedActiveMB = static_cast<double>(telemetry.activeTrackedBytes) / kBytesPerMB;
		const double trackedOrigMB = static_cast<double>(telemetry.activeOriginalBytes) / kBytesPerMB;
		ImGui::Text(T(TKEY("value_vram_saved"), "%.2f MB load-trimmed | %.2f MB runtime net | Tracked: %.1f / %.1f MB"),
			loadSavedMB,
			runtimeSavedMB,
			trackedActiveMB,
			trackedOrigMB);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_texture_counts"), "Tracked Textures"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_texture_counts"), "%llu total (%llu resident / %llu trimmed / %llu pinned)"),
			static_cast<unsigned long long>(telemetry.totalTracked),
			static_cast<unsigned long long>(telemetry.residentCount),
			static_cast<unsigned long long>(telemetry.trimmedCount),
			static_cast<unsigned long long>(telemetry.pinnedTrackedCount));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_load_counts"), "Load-Time Decisions"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_load_counts"), "%llu trimmed | %llu pinned"),
			static_cast<unsigned long long>(telemetry.loadTimeTrimmedTotal),
			static_cast<unsigned long long>(telemetry.loadTimePinnedTotal));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_path_tagging"), "Path Tagging"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_path_tagging"), "Tagged: %llu (Hash: %llu, Thread: %llu, Backfill: %llu) | Untagged: %llu | Pinned Restored: %llu"),
			static_cast<unsigned long long>(telemetry.loadTimeTaggedTotal),
			static_cast<unsigned long long>(telemetry.loadTimeHashMatchTotal),
			static_cast<unsigned long long>(telemetry.loadTimeThreadMatchTotal + telemetry.loadTimeHeaderMatchTotal),
			static_cast<unsigned long long>(telemetry.retroactivelyTaggedTotal),
			static_cast<unsigned long long>(telemetry.loadTimeUntaggedTotal),
			static_cast<unsigned long long>(telemetry.pinnedRestoredCount));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_async_queues"), "Async Worker Queues"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_async_queues"), "Queued: %llu | Ready Swaps: %llu | Deferred Release Ring: %llu"),
			static_cast<unsigned long long>(telemetry.asyncQueueDepth),
			static_cast<unsigned long long>(telemetry.readySwapDepth),
			static_cast<unsigned long long>(telemetry.deferredReleaseCount));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_stream_counters"), "Runtime Stream Counters"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_stream_counters"), "Promoted: %llu | Demoted: %llu | Failed DDS Reads: %llu"),
			static_cast<unsigned long long>(telemetry.promotedCount),
			static_cast<unsigned long long>(telemetry.demotedCount),
			static_cast<unsigned long long>(telemetry.failedLoadsCount));

		ImGui::EndTable();
	}

	if (Util::Button(T(TKEY("btn_manual_demote"), "Run Cold 4K/8K Demote Sweep"))) {
		streamWorker_.RequestManualDemoteSweep();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("btn_manual_demote_tooltip"),
									 "Queues a single-pass LRU demotion of the coldest eligible 4K/8K non-pinned tracked textures on the next frame."));
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("btn_clear_log"), "Clear Stream Log"))) {
		streamWorker_.ClearEventLog();
	}

	ImGui::SeparatorText(T(TKEY("section_recent_log"), "Recent Stream Activity"));

	if (telemetry.recentEvents.empty()) {
		ImGui::TextDisabled("%s", T(TKEY("recent_log_empty"), "No trim, promote, or demote events recorded yet."));
	} else if (ImGui::BeginTable("##TextureStreamingLog", 4, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
		const float uiScale = Util::GetUIScale();
		ImGui::TableSetupColumn(T(TKEY("col_action"), "Action"), ImGuiTableColumnFlags_WidthFixed, 85.0f * uiScale);
		ImGui::TableSetupColumn(T(TKEY("col_resolution"), "Transition"), ImGuiTableColumnFlags_WidthFixed, 175.0f * uiScale);
		ImGui::TableSetupColumn(T(TKEY("col_delta"), "Delta"), ImGuiTableColumnFlags_WidthFixed, 95.0f * uiScale);
		ImGui::TableSetupColumn(T(TKEY("col_path"), "Texture Path"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableHeadersRow();

		for (const auto& ev : telemetry.recentEvents) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImVec4 actionColor = palette.InfoColor;
			if (ev.action == texture_streaming::StreamAction::Promote) {
				actionColor = palette.SuccessColor;
			} else if (ev.action == texture_streaming::StreamAction::Demote) {
				actionColor = palette.Warning;
			}
			ImGui::TextColored(actionColor, "%s", LocalizedActionLabel(ev.action));

			ImGui::TableNextColumn();
			ImGui::Text(T(TKEY("log_res_transition"), "%ux%u -> %ux%u"), ev.oldWidth, ev.oldHeight, ev.newWidth, ev.newHeight);

			ImGui::TableNextColumn();
			const double deltaMB = static_cast<double>(ev.deltaBytes) / kBytesPerMB;
			ImGui::Text(T(TKEY("log_delta_mb"), "%+.2f MB"), deltaMB);

			ImGui::TableNextColumn();
			ImGui::TextUnformatted(ev.path.c_str());
		}

		ImGui::EndTable();
	}
}

#undef I18N_KEY_PREFIX
