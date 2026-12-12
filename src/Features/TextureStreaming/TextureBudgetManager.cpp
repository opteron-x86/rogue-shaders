#include "TextureBudgetManager.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>

#include "Menu.h"
#include "Utils/D3D.h"

namespace texture_streaming
{
	namespace
	{
		constexpr uint64_t kBytesPerMB = 1024ull * 1024ull;
		constexpr uint64_t kVramPollThrottleMs = 50ull;
		constexpr uint32_t kMinEligibleDimension = 1024u;
		constexpr uint32_t kMinTrimmedDimension = 512u;
		constexpr uint32_t kMaxAutoLoadTimeSkip = 3u;

		bool IsPathSeparator(char a_ch) noexcept
		{
			return a_ch == '\\' || a_ch == '/';
		}

		bool IsTokenDelimiter(char a_ch) noexcept
		{
			return a_ch == '\\' || a_ch == '/' || a_ch == '_' || a_ch == '-' || a_ch == '.' || a_ch == ' ';
		}

		bool IsAsciiDigit(char a_ch) noexcept
		{
			return a_ch >= '0' && a_ch <= '9';
		}

		bool ContainsPathSegment(std::string_view a_path, const std::initializer_list<std::string_view>& a_segments) noexcept
		{
			for (const auto segment : a_segments) {
				if (segment.empty() || segment.size() > a_path.size()) {
					continue;
				}
				size_t pos = 0u;
				while ((pos = a_path.find(segment, pos)) != std::string_view::npos) {
					const bool leftOk = (pos == 0u) || IsPathSeparator(a_path[pos - 1u]);
					const size_t endPos = pos + segment.size();
					const bool rightOk = (endPos == a_path.size()) || IsPathSeparator(a_path[endPos]);
					if (leftOk && rightOk) {
						return true;
					}
					++pos;
				}
			}
			return false;
		}

		bool ContainsToken(std::string_view a_path, const std::initializer_list<std::string_view>& a_tokens) noexcept
		{
			size_t i = 0u;
			const size_t n = a_path.size();
			while (i < n) {
				while (i < n && IsTokenDelimiter(a_path[i])) {
					++i;
				}
				const size_t start = i;
				while (i < n && !IsTokenDelimiter(a_path[i])) {
					++i;
				}
				if (start == i) {
					break;
				}
				const std::string_view token = a_path.substr(start, i - start);
				for (const auto needle : a_tokens) {
					if (needle.empty() || token.size() < needle.size() || !token.starts_with(needle)) {
						continue;
					}
					bool restAllDigits = true;
					for (size_t k = needle.size(); k < token.size(); ++k) {
						if (!IsAsciiDigit(token[k])) {
							restAllDigits = false;
							break;
						}
					}
					if (restAllDigits) {
						return true;
					}
				}
			}
			return false;
		}

		bool EndsWithAny(std::string_view a_haystack, const std::initializer_list<std::string_view>& a_suffixes) noexcept
		{
			for (const auto suffix : a_suffixes) {
				if (a_haystack.ends_with(suffix)) {
					return true;
				}
			}
			return false;
		}
	}  // namespace

	std::string NormalizeResourcePath(std::string_view a_rawPath)
	{
		if (a_rawPath.empty()) {
			return {};
		}

		std::string out;
		out.reserve(a_rawPath.size());
		bool prevSlash = false;
		for (const char ch : a_rawPath) {
			if (ch == '/' || ch == '\\') {
				if (!prevSlash) {
					out.push_back('\\');
					prevSlash = true;
				}
			} else {
				out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
				prevSlash = false;
			}
		}

		while (out.starts_with(".\\") || out.starts_with("\\")) {
			if (out.starts_with(".\\")) {
				out.erase(0, 2);
			} else {
				out.erase(0, 1);
			}
		}

		constexpr std::string_view kDataPrefix = "data\\";
		if (const auto pos = out.find(kDataPrefix); pos != std::string::npos) {
			// Strip absolute or relative prefix up through "data\\" so paths match BSResourceNiBinaryStream keys.
			if (pos == 0 || out[pos - 1] == '\\') {
				out.erase(0, pos + kDataPrefix.size());
			}
		}

		while (out.starts_with("\\")) {
			out.erase(0, 1);
		}

		return out;
	}

	BcFormatFamily GetBcFormatFamily(DXGI_FORMAT a_format) noexcept
	{
		switch (a_format) {
		case DXGI_FORMAT_BC1_TYPELESS:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
			return BcFormatFamily::BC1;
		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
			return BcFormatFamily::BC2;
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
			return BcFormatFamily::BC3;
		case DXGI_FORMAT_BC4_TYPELESS:
			return BcFormatFamily::BC4_TYPELESS;
		case DXGI_FORMAT_BC4_UNORM:
			return BcFormatFamily::BC4_UNORM;
		case DXGI_FORMAT_BC4_SNORM:
			return BcFormatFamily::BC4_SNORM;
		case DXGI_FORMAT_BC5_TYPELESS:
			return BcFormatFamily::BC5_TYPELESS;
		case DXGI_FORMAT_BC5_UNORM:
			return BcFormatFamily::BC5_UNORM;
		case DXGI_FORMAT_BC5_SNORM:
			return BcFormatFamily::BC5_SNORM;
		case DXGI_FORMAT_BC6H_TYPELESS:
			return BcFormatFamily::BC6H_TYPELESS;
		case DXGI_FORMAT_BC6H_UF16:
			return BcFormatFamily::BC6H_UF16;
		case DXGI_FORMAT_BC6H_SF16:
			return BcFormatFamily::BC6H_SF16;
		case DXGI_FORMAT_BC7_TYPELESS:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return BcFormatFamily::BC7;
		default:
			return BcFormatFamily::Unknown;
		}
	}

	bool IsTypelessBcFormat(DXGI_FORMAT a_format) noexcept
	{
		switch (a_format) {
		case DXGI_FORMAT_BC1_TYPELESS:
		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC4_TYPELESS:
		case DXGI_FORMAT_BC5_TYPELESS:
		case DXGI_FORMAT_BC6H_TYPELESS:
		case DXGI_FORMAT_BC7_TYPELESS:
			return true;
		default:
			return false;
		}
	}

	bool AreBcFamiliesCompatible(BcFormatFamily a_lhs, BcFormatFamily a_rhs) noexcept
	{
		if (a_lhs == BcFormatFamily::Unknown || a_rhs == BcFormatFamily::Unknown) {
			return false;
		}
		if (a_lhs == a_rhs) {
			return true;
		}
		switch (a_lhs) {
		case BcFormatFamily::BC4_TYPELESS:
			return a_rhs == BcFormatFamily::BC4_UNORM || a_rhs == BcFormatFamily::BC4_SNORM;
		case BcFormatFamily::BC4_UNORM:
		case BcFormatFamily::BC4_SNORM:
			return a_rhs == BcFormatFamily::BC4_TYPELESS;
		case BcFormatFamily::BC5_TYPELESS:
			return a_rhs == BcFormatFamily::BC5_UNORM || a_rhs == BcFormatFamily::BC5_SNORM;
		case BcFormatFamily::BC5_UNORM:
		case BcFormatFamily::BC5_SNORM:
			return a_rhs == BcFormatFamily::BC5_TYPELESS;
		case BcFormatFamily::BC6H_TYPELESS:
			return a_rhs == BcFormatFamily::BC6H_UF16 || a_rhs == BcFormatFamily::BC6H_SF16;
		case BcFormatFamily::BC6H_UF16:
		case BcFormatFamily::BC6H_SF16:
			return a_rhs == BcFormatFamily::BC6H_TYPELESS;
		default:
			return false;
		}
	}

	bool AreBcFormatsCompatible(DXGI_FORMAT a_ddsFormat, DXGI_FORMAT a_targetFormat) noexcept
	{
		return AreBcFamiliesCompatible(GetBcFormatFamily(a_ddsFormat), GetBcFormatFamily(a_targetFormat));
	}

	uint32_t GetBcFamilyBytesPerBlock(BcFormatFamily a_family) noexcept
	{
		switch (a_family) {
		case BcFormatFamily::BC1:
		case BcFormatFamily::BC4_TYPELESS:
		case BcFormatFamily::BC4_UNORM:
		case BcFormatFamily::BC4_SNORM:
			return 8u;
		case BcFormatFamily::BC2:
		case BcFormatFamily::BC3:
		case BcFormatFamily::BC5_TYPELESS:
		case BcFormatFamily::BC5_UNORM:
		case BcFormatFamily::BC5_SNORM:
		case BcFormatFamily::BC6H_TYPELESS:
		case BcFormatFamily::BC6H_UF16:
		case BcFormatFamily::BC6H_SF16:
		case BcFormatFamily::BC7:
			return 16u;
		case BcFormatFamily::Unknown:
		default:
			return 0u;
		}
	}

	bool IsBlockCompressedFormat(DXGI_FORMAT a_format) noexcept
	{
		return GetBcFormatFamily(a_format) != BcFormatFamily::Unknown;
	}

	uint32_t GetBlockCompressedBytesPerBlock(DXGI_FORMAT a_format) noexcept
	{
		return GetBcFamilyBytesPerBlock(GetBcFormatFamily(a_format));
	}

	uint32_t ComputeEffectiveMipLevels(uint32_t a_width, uint32_t a_height, uint32_t a_mipLevels) noexcept
	{
		if (a_width == 0u || a_height == 0u) {
			return 0u;
		}
		const uint32_t maxPossible = Util::MipChainLength(a_width, a_height, 16u);
		if (a_mipLevels == 0u) {
			return maxPossible;
		}
		return std::min(a_mipLevels, maxPossible);
	}

	uint64_t EstimateTexture2DBytes(uint32_t a_width, uint32_t a_height, uint32_t a_mipLevels, DXGI_FORMAT a_format) noexcept
	{
		const uint32_t bytesPerBlock = GetBlockCompressedBytesPerBlock(a_format);
		if (bytesPerBlock == 0u || a_width == 0u || a_height == 0u) {
			return 0u;
		}
		const uint32_t mips = ComputeEffectiveMipLevels(a_width, a_height, a_mipLevels);
		uint64_t totalBytes = 0u;
		uint32_t w = a_width;
		uint32_t h = a_height;
		for (uint32_t mip = 0u; mip < mips; ++mip) {
			const uint64_t blocksW = (static_cast<uint64_t>(w) + 3ull) / 4ull;
			const uint64_t blocksH = (static_cast<uint64_t>(h) + 3ull) / 4ull;
			totalBytes += blocksW * blocksH * bytesPerBlock;
			w = std::max(1u, w >> 1u);
			h = std::max(1u, h >> 1u);
		}
		return totalBytes;
	}

	bool IsDescEligibleForStreaming(const D3D11_TEXTURE2D_DESC& a_desc, bool a_requireInitialData, const D3D11_SUBRESOURCE_DATA* a_initialData) noexcept
	{
		if (IsTiledTexture(a_desc) || (a_requireInitialData && a_initialData == nullptr)) {
			return false;
		}

		// Never touch render targets, depth buffers, or UAV-bound GPU resources.
		constexpr UINT kForbiddenBindFlags =
			D3D11_BIND_RENDER_TARGET |
			D3D11_BIND_DEPTH_STENCIL |
			D3D11_BIND_UNORDERED_ACCESS;
		if ((a_desc.BindFlags & kForbiddenBindFlags) != 0u) {
			return false;
		}

		// Never touch cubemaps, auto-generated mip chains, or cross-API shared textures (DX12Bridge / Streamline).
		constexpr UINT kForbiddenMiscFlags =
			D3D11_RESOURCE_MISC_TEXTURECUBE |
			D3D11_RESOURCE_MISC_GENERATE_MIPS |
			D3D11_RESOURCE_MISC_SHARED |
			D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
			D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		if ((a_desc.MiscFlags & kForbiddenMiscFlags) != 0u) {
			return false;
		}

		if (a_desc.ArraySize != 1u || a_desc.SampleDesc.Count > 1u) {
			return false;
		}

		if (a_desc.Usage == D3D11_USAGE_STAGING || a_desc.Usage == D3D11_USAGE_DYNAMIC) {
			return false;
		}

		if (!IsBlockCompressedFormat(a_desc.Format)) {
			return false;
		}

		if (a_desc.Width < kMinEligibleDimension && a_desc.Height < kMinEligibleDimension) {
			return false;
		}

		if (a_desc.Width == 0u || a_desc.Height == 0u || (a_desc.Width % 4u) != 0u || (a_desc.Height % 4u) != 0u) {
			return false;
		}

		// Reject single-mip textures (MipLevels == 1) and invalid 0-mip requests without full subresource arrays.
		if (a_desc.MipLevels <= 1u) {
			return false;
		}

		const uint32_t effectiveMips = ComputeEffectiveMipLevels(a_desc.Width, a_desc.Height, a_desc.MipLevels);
		if (effectiveMips <= 1u) {
			return false;
		}

		return true;
	}

	bool CanSafelySkipMips(const D3D11_TEXTURE2D_DESC& a_desc, uint32_t a_skip, const D3D11_SUBRESOURCE_DATA* a_initialData) noexcept
	{
		if (IsTiledTexture(a_desc) || a_skip == 0u || a_skip >= 16u) {
			return false;
		}

		const uint32_t effectiveMips = ComputeEffectiveMipLevels(a_desc.Width, a_desc.Height, a_desc.MipLevels);
		if (effectiveMips <= a_skip) {
			return false;
		}

		const uint32_t newW = a_desc.Width >> a_skip;
		const uint32_t newH = a_desc.Height >> a_skip;
		if (newW < 4u || newH < 4u || (newW % 4u) != 0u || (newH % 4u) != 0u) {
			return false;
		}

		// Ensure the shifted subresource array has valid data pointers for the remaining mip levels.
		if (a_initialData != nullptr) {
			const uint32_t remainingMips = effectiveMips - a_skip;
			for (uint32_t i = 0u; i < remainingMips; ++i) {
				const auto& sub = a_initialData[a_skip + i];
				if (sub.pSysMem == nullptr || sub.SysMemPitch == 0u) {
					return false;
				}
			}
		}

		return true;
	}

	TextureCategory ClassifyTexturePath(std::string_view a_normalizedPath, const BudgetConfig& a_config, bool& a_outPinned) noexcept
	{
		a_outPinned = false;
		if (a_normalizedPath.empty()) {
			return TextureCategory::Other;
		}

		// Strict Protection Pinning: UI / HUD / Fonts
		if (ContainsPathSegment(a_normalizedPath, { "interface", "menus", "hud", "fonts", "font", "loadscreen", "loadscreenart", "loadingscreens" }) ||
			ContainsToken(a_normalizedPath, { "hud", "hudmenu", "font", "fonts", "loadscreen", "loadingscreen" })) {
			a_outPinned = a_config.protectUIAndFonts;
			return a_outPinned ? TextureCategory::Pinned : TextureCategory::Other;
		}

		// Strict Protection Pinning: Characters, Skin, FaceGen, Hair, Eyes, Weapons, 1st-Person
		if (ContainsPathSegment(a_normalizedPath, {
													  "actors\\character",
													  "facegendata",
													  "facetint",
													  "tintmasks",
													  "weapons",
													  "hands",
													  "1stperson",
													  "firstperson",
												  }) ||
			ContainsToken(a_normalizedPath, {
												"facegendata",
												"facetint",
												"tintmasks",
												"tintmask",
												"skin",
												"eyes",
												"eye",
												"hair",
												"hairs",
												"brows",
												"brow",
												"eyebrows",
												"eyebrow",
												"beards",
												"beard",
												"warpaint",
												"scars",
												"scar",
												"1stperson",
												"firstperson",
												"femalebody",
												"malebody",
												"femalehead",
												"malehead",
												"femalehands",
												"malehands",
											})) {
			a_outPinned = a_config.protectCharactersAndWeapons;
			return a_outPinned ? TextureCategory::Pinned : TextureCategory::Other;
		}

		// Strict Protection Pinning: Cubemaps, LUTs, Sky, Water
		if (ContainsPathSegment(a_normalizedPath, { "cubemaps", "cubemap", "lut", "luts", "sky", "water" }) ||
			ContainsToken(a_normalizedPath, { "cubemap", "cubemaps", "lut", "luts", "sky", "water" })) {
			a_outPinned = a_config.protectSkyWaterAndLUTs;
			return a_outPinned ? TextureCategory::Pinned : TextureCategory::Other;
		}

		// Normal maps (_n.dds, _msn.dds, _nm.dds, _normal.dds)
		if (EndsWithAny(a_normalizedPath, { "_n.dds", "_msn.dds", "_nm.dds", "_normal.dds" })) {
			a_outPinned = a_config.protectNormalMaps;
			return TextureCategory::NormalMap;
		}

		// Semantic world texture categories
		if (ContainsPathSegment(a_normalizedPath, { "landscape", "terrain", "roads", "mountains", "rocks", "snow" })) {
			return TextureCategory::Landscape;
		}

		if (ContainsPathSegment(a_normalizedPath, { "architecture", "dungeons", "mines", "forts", "castles", "farmhouse", "nordic", "dwemer", "imperial", "stockade", "whiterun", "solitude", "windhelm", "riften", "markarth" }) ||
			ContainsToken(a_normalizedPath, { "farmhouse", "nordic", "dwemer", "imperial", "stockade", "whiterun", "solitude", "windhelm", "riften", "markarth" })) {
			return TextureCategory::Architecture;
		}

		if (ContainsPathSegment(a_normalizedPath, { "plants", "trees", "foliage", "flora", "grass", "shrubs", "vines" }) ||
			ContainsToken(a_normalizedPath, { "leaves", "leaf", "bark", "foliage", "flora", "grass" })) {
			return TextureCategory::Foliage;
		}

		if (ContainsPathSegment(a_normalizedPath, { "effects", "magic", "particles", "decals", "blood", "spells" }) ||
			ContainsToken(a_normalizedPath, { "smoke", "fire", "sparks", "decal", "decals", "blood", "particle", "particles" })) {
			return TextureCategory::Effects;
		}

		if (ContainsPathSegment(a_normalizedPath, { "clutter", "furniture", "props", "food", "potions", "books", "dishes", "barrels", "crates", "baskets", "jewelry", "armor", "clothes" }) ||
			ContainsToken(a_normalizedPath, { "dishes", "dish", "barrels", "barrel", "crates", "crate", "baskets", "basket", "jewelry", "furniture", "chair", "chairs", "table", "tables" })) {
			return TextureCategory::Clutter;
		}

		return TextureCategory::Other;
	}

	const char* GetCategoryDebugName(TextureCategory a_category) noexcept
	{
		switch (a_category) {
		case TextureCategory::Pinned:
			return "Pinned";
		case TextureCategory::NormalMap:
			return "NormalMap";
		case TextureCategory::Landscape:
			return "Landscape";
		case TextureCategory::Architecture:
			return "Architecture";
		case TextureCategory::Clutter:
			return "Clutter";
		case TextureCategory::Foliage:
			return "Foliage";
		case TextureCategory::Effects:
			return "Effects";
		case TextureCategory::Other:
		default:
			return "Other";
		}
	}

	void TextureBudgetManager::Initialize(ID3D11Device* a_device)
	{
		{
			std::scoped_lock lock(vramMutex_);
			RefreshAdapterLocked(a_device);
		}
		(void)PollVramInfo(true);
	}

	void TextureBudgetManager::Shutdown(bool a_fromDestructor)
	{
		std::scoped_lock lock(vramMutex_);
		if (a_fromDestructor) {
			(void)dxgiAdapter3_.detach();
		} else {
			dxgiAdapter3_ = nullptr;
		}
		cachedVram_ = {};
		lastPollTickMs_ = 0;
	}

	void TextureBudgetManager::RefreshAdapterLocked(ID3D11Device* a_device)
	{
		if (dxgiAdapter3_) {
			return;
		}

		if (a_device != nullptr) {
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			if (SUCCEEDED(a_device->QueryInterface(dxgiDevice.put())) && dxgiDevice) {
				winrt::com_ptr<IDXGIAdapter> dxgiAdapter;
				if (SUCCEEDED(dxgiDevice->GetAdapter(dxgiAdapter.put())) && dxgiAdapter) {
					(void)dxgiAdapter->QueryInterface(dxgiAdapter3_.put());
				}
			}
		}

		if (!dxgiAdapter3_) {
			if (auto* menu = Menu::GetSingleton()) {
				dxgiAdapter3_ = menu->GetDXGIAdapter3();
			}
		}
	}

	void TextureBudgetManager::UpdateConfig(const BudgetConfig& a_config)
	{
		{
			std::scoped_lock lock(configMutex_);
			config_ = a_config;
		}
		enabledAtomic_.store(a_config.enabled, std::memory_order_release);

		// Re-evaluate pressure state with the updated thresholds immediately.
		std::scoped_lock vramLock(vramMutex_);
		if (cachedVram_.valid) {
			cachedVram_.pressure = EvaluatePressure(cachedVram_.currentUsageBytes, cachedVram_.budgetBytes, a_config);
		}
	}

	BudgetConfig TextureBudgetManager::GetConfig() const
	{
		std::scoped_lock lock(configMutex_);
		return config_;
	}

	PressureState TextureBudgetManager::EvaluatePressure(uint64_t a_usageBytes, uint64_t a_budgetBytes, const BudgetConfig& a_config) noexcept
	{
		if (a_budgetBytes == 0u) {
			return PressureState::Normal;
		}

		const float usagePercent = (static_cast<float>(a_usageBytes) / static_cast<float>(a_budgetBytes)) * 100.0f;
		const uint64_t headroomBytes = (a_budgetBytes > a_usageBytes) ? (a_budgetBytes - a_usageBytes) : 0u;
		const uint64_t minHeadroomBytes = static_cast<uint64_t>(a_config.minHeadroomMB) * kBytesPerMB;

		if (usagePercent >= (a_config.targetVramUsagePercent + 3.0f) || headroomBytes < (minHeadroomBytes / 2ull)) {
			return PressureState::Critical;
		}
		if (usagePercent >= a_config.targetVramUsagePercent || headroomBytes < minHeadroomBytes) {
			return PressureState::High;
		}
		if (usagePercent <= (a_config.targetVramUsagePercent - 5.0f) && headroomBytes >= (minHeadroomBytes + 512ull * kBytesPerMB)) {
			return PressureState::Recovery;
		}
		return PressureState::Normal;
	}

	VramSnapshot TextureBudgetManager::PollVramInfo(bool a_force)
	{
		const BudgetConfig cfg = GetConfig();
		const uint64_t nowMs = GetTickCount64();

		std::scoped_lock lock(vramMutex_);
		if (!a_force && cachedVram_.valid && (nowMs - lastPollTickMs_) < kVramPollThrottleMs) {
			return cachedVram_;
		}

		if (!dxgiAdapter3_) {
			RefreshAdapterLocked(globals::d3d::device);
		}

		if (!dxgiAdapter3_) {
			return cachedVram_;
		}

		DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
		const HRESULT hr = dxgiAdapter3_->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo);
		if (SUCCEEDED(hr) && memInfo.Budget > 0u) {
			cachedVram_.currentUsageBytes = memInfo.CurrentUsage;
			cachedVram_.budgetBytes = memInfo.Budget;
			cachedVram_.availableForReservationBytes = memInfo.AvailableForReservation;
			cachedVram_.currentReservationBytes = memInfo.CurrentReservation;
			cachedVram_.headroomBytes = (memInfo.Budget > memInfo.CurrentUsage) ? (memInfo.Budget - memInfo.CurrentUsage) : 0u;
			cachedVram_.usagePercent = (static_cast<float>(memInfo.CurrentUsage) / static_cast<float>(memInfo.Budget)) * 100.0f;
			cachedVram_.pressure = EvaluatePressure(memInfo.CurrentUsage, memInfo.Budget, cfg);
			cachedVram_.valid = true;
			lastPollTickMs_ = nowMs;
		}

		return cachedVram_;
	}

	VramSnapshot TextureBudgetManager::GetCachedVramSnapshot() const
	{
		std::scoped_lock lock(vramMutex_);
		return cachedVram_;
	}

	uint32_t TextureBudgetManager::GetCategoryMaxResolution(TextureCategory a_category, const BudgetConfig& a_config) const noexcept
	{
		switch (a_category) {
		case TextureCategory::Landscape:
			return a_config.maxResLandscape;
		case TextureCategory::Architecture:
			return a_config.maxResArchitecture;
		case TextureCategory::Clutter:
			return a_config.maxResClutter;
		case TextureCategory::Foliage:
			return a_config.maxResFoliage;
		case TextureCategory::Effects:
			return a_config.maxResEffects;
		case TextureCategory::NormalMap:
		case TextureCategory::Other:
		case TextureCategory::Pinned:
		default:
			return a_config.maxResDefault;
		}
	}

	uint32_t TextureBudgetManager::ComputeCategoryMinMipBias(uint32_t a_origWidth, uint32_t a_origHeight, TextureCategory a_category, const BudgetConfig& a_config) const noexcept
	{
		const uint32_t maxRes = GetCategoryMaxResolution(a_category, a_config);
		if (maxRes == 0u) {
			return 0u;
		}
		uint32_t maxDim = std::max(a_origWidth, a_origHeight);
		uint32_t bias = 0u;
		while (maxDim > maxRes && bias < kMaxAutoLoadTimeSkip) {
			maxDim >>= 1u;
			++bias;
		}
		return bias;
	}

	uint32_t TextureBudgetManager::ComputeLoadTimeMipSkip(
		const D3D11_TEXTURE2D_DESC& a_desc,
		const D3D11_SUBRESOURCE_DATA* a_initialData,
		std::string_view a_normalizedPath,
		TextureCategory& a_outCategory,
		bool& a_outPinned)
	{
		a_outCategory = TextureCategory::Other;
		a_outPinned = false;

		if (!IsEnabledFast()) {
			return 0u;
		}

		if (!IsDescEligibleForStreaming(a_desc, true, a_initialData)) {
			a_outCategory = TextureCategory::Pinned;
			a_outPinned = true;
			return 0u;
		}

		const BudgetConfig cfg = GetConfig();
		if (!cfg.enabled) {
			return 0u;
		}

		a_outCategory = ClassifyTexturePath(a_normalizedPath, cfg, a_outPinned);
		if (a_outPinned) {
			return 0u;
		}

		const uint32_t maxDim = std::max(a_desc.Width, a_desc.Height);
		uint32_t desiredSkip = ComputeCategoryMinMipBias(a_desc.Width, a_desc.Height, a_outCategory, cfg);

		if (cfg.enableDynamicBudgetTrim) {
			const VramSnapshot vram = PollVramInfo(false);
			if (vram.valid) {
				uint32_t pressureSkip = 0u;
				if (vram.pressure == PressureState::Critical) {
					// Critical VRAM spike: aggressively step down 8K->2K (2 mips), 4K->1K/2K (2 mips if known path, 1 if untagged), 2K->1K (1 mip).
					if (maxDim >= 8192u) {
						pressureSkip = 2u;
					} else if (maxDim >= 4096u) {
						pressureSkip = a_normalizedPath.empty() ? 1u : 2u;
					} else if (maxDim >= 2048u) {
						pressureSkip = 1u;
					}
				} else if (vram.pressure == PressureState::High) {
					// Over target budget: trim 8K->4K/2K, 4K->2K (75% savings), 2K->1K (75% savings) on non-pinned loads.
					if (maxDim >= 8192u) {
						pressureSkip = 2u;
					} else if (maxDim >= 2048u) {
						pressureSkip = 1u;
					}
				}

				// Keep dynamic pressure trimming above 512px unless a category cap explicitly asks for less.
				while (pressureSkip > desiredSkip && (maxDim >> pressureSkip) < kMinTrimmedDimension) {
					--pressureSkip;
				}
				desiredSkip = std::max(desiredSkip, pressureSkip);
			}
		}

		desiredSkip = std::min(desiredSkip, kMaxAutoLoadTimeSkip);

		// Walk down until the shifted mip chain passes strict D3D11 BCn validation.
		while (desiredSkip > 0u && !CanSafelySkipMips(a_desc, desiredSkip, a_initialData)) {
			--desiredSkip;
		}

		return desiredSkip;
	}

	bool TextureBudgetManager::CanAffordPromotion(uint64_t a_additionalBytes) const
	{
		const BudgetConfig cfg = GetConfig();
		if (!cfg.enabled || !cfg.enableAsyncRestream) {
			return false;
		}

		const VramSnapshot vram = GetCachedVramSnapshot();
		if (!vram.valid || vram.budgetBytes == 0u) {
			return true;
		}

		const uint64_t projectedUsage = vram.currentUsageBytes + a_additionalBytes;
		const float projectedPercent = (static_cast<float>(projectedUsage) / static_cast<float>(vram.budgetBytes)) * 100.0f;
		const uint64_t projectedHeadroom = (vram.budgetBytes > projectedUsage) ? (vram.budgetBytes - projectedUsage) : 0u;
		const uint64_t minHeadroomBytes = static_cast<uint64_t>(cfg.minHeadroomMB) * kBytesPerMB;

		// Require comfortable headroom (at least 2% below target and above MinHeadroomMB) so promotions don't oscillate with demotions.
		return projectedPercent < (cfg.targetVramUsagePercent - 2.0f) && projectedHeadroom >= minHeadroomBytes;
	}
}  // namespace texture_streaming
