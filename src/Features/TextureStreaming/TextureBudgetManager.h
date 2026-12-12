#pragma once

#include <atomic>
#include <cstdint>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <mutex>
#include <string>
#include <string_view>
#include <winrt/base.h>

namespace texture_streaming
{
	/** @brief Semantic classification used for protection pinning and per-category resolution caps. */
	enum class TextureCategory : uint8_t
	{
		Pinned = 0,
		NormalMap,
		Landscape,
		Architecture,
		Clutter,
		Foliage,
		Effects,
		Other,
		Count
	};

	/** @brief Discrete VRAM pressure regime driving load-time trimming, recovery streaming, and LRU demotion. */
	enum class PressureState : uint8_t
	{
		Recovery = 0,  ///< Comfortably below target (-5%) with spare headroom: safe to stream Mip 0 back in
		Normal,        ///< Within target budget: honor category caps and close-range promotions if headroom permits
		High,          ///< At/above target or below MinHeadroomMB: trim incoming 2K/4K/8K loads by 1 mip
		Critical       ///< Above target + 3% or critically low headroom: aggressive load trim + LRU demote cold 4K/8K textures
	};

	/** @brief Snapshot of local GPU VRAM usage from IDXGIAdapter3::QueryVideoMemoryInfo. */
	struct VramSnapshot
	{
		uint64_t currentUsageBytes = 0;
		uint64_t budgetBytes = 0;
		uint64_t availableForReservationBytes = 0;
		uint64_t currentReservationBytes = 0;
		uint64_t headroomBytes = 0;
		float usagePercent = 0.0f;
		PressureState pressure = PressureState::Normal;
		bool valid = false;
	};

	/** @brief Thread-safe mirror of user settings consumed by load hooks and the async worker. */
	struct BudgetConfig
	{
		bool enabled = true;
		float targetVramUsagePercent = 80.0f;
		uint32_t minHeadroomMB = 2560u;
		bool enableDynamicBudgetTrim = true;
		bool enableAsyncRestream = true;
		uint32_t maxUploadMBPerFrame = 16u;

		uint32_t maxResDefault = 4096u;
		uint32_t maxResLandscape = 4096u;
		uint32_t maxResArchitecture = 4096u;
		uint32_t maxResClutter = 2048u;
		uint32_t maxResFoliage = 2048u;
		uint32_t maxResEffects = 2048u;

		bool protectNormalMaps = true;
		bool protectCharactersAndWeapons = true;
		bool protectUIAndFonts = true;
		bool protectSkyWaterAndLUTs = true;
	};

	/** @brief Canonical BCn compression family distinguishing exact block codec and component signedness. */
	enum class BcFormatFamily : uint8_t
	{
		Unknown = 0,
		BC1,
		BC2,
		BC3,
		BC4_TYPELESS,
		BC4_UNORM,
		BC4_SNORM,
		BC5_TYPELESS,
		BC5_UNORM,
		BC5_SNORM,
		BC6H_TYPELESS,
		BC6H_UF16,
		BC6H_SF16,
		BC7
	};

	/** @brief Normalizes a Skyrim texture path to lowercase, backslash-separated, Data-relative form. */
	std::string NormalizeResourcePath(std::string_view a_rawPath);

	/** @brief Maps a DXGI_FORMAT to its exact BCn family and signedness, or BcFormatFamily::Unknown for non-BCn formats. */
	BcFormatFamily GetBcFormatFamily(DXGI_FORMAT a_format) noexcept;

	/** @brief Returns true if a_format is a typeless BCn format (BC1..BC7 _TYPELESS). */
	bool IsTypelessBcFormat(DXGI_FORMAT a_format) noexcept;

	/** @brief Returns true if two BCn families represent the same codec and compatible signedness (allowing TYPELESS within the same family). */
	bool AreBcFamiliesCompatible(BcFormatFamily a_lhs, BcFormatFamily a_rhs) noexcept;

	/** @brief Returns true if two DXGI BCn formats belong to the same exact BC family and signedness (allowing only TYPELESS/UNORM/UNORM_SRGB within that family). */
	bool AreBcFormatsCompatible(DXGI_FORMAT a_ddsFormat, DXGI_FORMAT a_targetFormat) noexcept;

	/** @brief Returns bytes per 4x4 block for a canonical BCn family (8 for BC1/BC4, 16 for BC2/BC3/BC5/BC6H/BC7). */
	uint32_t GetBcFamilyBytesPerBlock(BcFormatFamily a_family) noexcept;

	/** @brief Returns true if a_format is a DXGI block-compressed format (BC1 through BC7). */
	bool IsBlockCompressedFormat(DXGI_FORMAT a_format) noexcept;

	/** @brief Returns bytes per 4x4 BCn block (8 for BC1/BC4, 16 for BC2/BC3/BC5/BC6H/BC7), or 0 if non-BCn. */
	uint32_t GetBlockCompressedBytesPerBlock(DXGI_FORMAT a_format) noexcept;

	/** @brief Resolves the true mip count (handling MipLevels == 0 full-chain requests). */
	uint32_t ComputeEffectiveMipLevels(uint32_t a_width, uint32_t a_height, uint32_t a_mipLevels) noexcept;

	/** @brief Estimates exact GPU memory footprint in bytes for a single-slice 2D BCn mip chain. */
	uint64_t EstimateTexture2DBytes(uint32_t a_width, uint32_t a_height, uint32_t a_mipLevels, DXGI_FORMAT a_format) noexcept;

	/** @brief A tiled texture's owner manages its mip residency and views. RESOURCE_CLAMP alone is valid. */
	constexpr bool IsTiledTexture(const D3D11_TEXTURE2D_DESC& a_desc) noexcept
	{
		return (a_desc.MiscFlags & D3D11_RESOURCE_MISC_TILED) != 0u;
	}

	/** @brief Checks descriptor-level safety invariants (rejects tiled, RT/DS/UAV, cubes, arrays, staging/dynamic, non-BCn, small textures). */
	bool IsDescEligibleForStreaming(const D3D11_TEXTURE2D_DESC& a_desc, bool a_requireInitialData, const D3D11_SUBRESOURCE_DATA* a_initialData = nullptr) noexcept;

	/** @brief Verifies shifting a BCn Texture2D descriptor by a_skip mips produces a valid D3D11 BCn mip chain. */
	bool CanSafelySkipMips(const D3D11_TEXTURE2D_DESC& a_desc, uint32_t a_skip, const D3D11_SUBRESOURCE_DATA* a_initialData = nullptr) noexcept;

	/** @brief Classifies a normalized Data-relative texture path into a category and determines strict protection pinning. */
	TextureCategory ClassifyTexturePath(std::string_view a_normalizedPath, const BudgetConfig& a_config, bool& a_outPinned) noexcept;

	/** @brief Returns a short ASCII category name for diagnostics/logging. */
	const char* GetCategoryDebugName(TextureCategory a_category) noexcept;

	/**
	 * @brief Dynamic VRAM budget monitor, texture classifier, and mip-skip policy engine.
	 *
	 * Polls IDXGIAdapter3::QueryVideoMemoryInfo for live local VRAM pressure, enforces strict
	 * pinning on UI, character skin/face/hair/eyes, weapons, cubemaps, sky/water, LUTs, and
	 * optional normal maps, and computes safe load-time mip skips and runtime promotion budgets.
	 */
	class TextureBudgetManager
	{
	public:
		/** @brief Acquires IDXGIAdapter3 from the D3D11 device for live VRAM telemetry. */
		void Initialize(ID3D11Device* a_device);

		/**
		 * @brief Releases DXGI adapter references on shutdown.
		 * @param a_fromDestructor When true, detaches the COM pointer instead of invoking Release() under DLL_PROCESS_DETACH.
		 */
		void Shutdown(bool a_fromDestructor = false);

		/** @brief Replaces active budget configuration thread-safely. */
		void UpdateConfig(const BudgetConfig& a_config);

		/** @brief Returns a consistent copy of the active budget configuration. */
		BudgetConfig GetConfig() const;

		/** @brief Lock-free fast check for CreateTexture2D hook pass-through when disabled. */
		bool IsEnabledFast() const noexcept { return enabledAtomic_.load(std::memory_order_acquire); }

		/**
		 * @brief Polls IDXGIAdapter3::QueryVideoMemoryInfo and updates the cached VRAM snapshot.
		 * @param a_force When false, throttles DXGI calls to at most once every 50 ms for load-burst efficiency.
		 */
		VramSnapshot PollVramInfo(bool a_force = false);

		/** @brief Returns the most recently polled VRAM snapshot without querying DXGI. */
		VramSnapshot GetCachedVramSnapshot() const;

		/** @brief Returns the configured maximum resolution cap for a_category. */
		uint32_t GetCategoryMaxResolution(TextureCategory a_category, const BudgetConfig& a_config) const noexcept;

		/** @brief Computes the minimum mip bias required to satisfy the configured per-category resolution cap. */
		uint32_t ComputeCategoryMinMipBias(uint32_t a_origWidth, uint32_t a_origHeight, TextureCategory a_category, const BudgetConfig& a_config) const noexcept;

		/**
		 * @brief Decides how many top mip levels to skip when creating a Texture2D at load time.
		 * @return 0 if untouched/pinned, otherwise 1..3 validated safe mip levels to skip.
		 */
		uint32_t ComputeLoadTimeMipSkip(
			const D3D11_TEXTURE2D_DESC& a_desc,
			const D3D11_SUBRESOURCE_DATA* a_initialData,
			std::string_view a_normalizedPath,
			TextureCategory& a_outCategory,
			bool& a_outPinned);

		/** @brief Returns true if adding a_additionalBytes keeps VRAM safely below target usage and MinHeadroomMB. */
		bool CanAffordPromotion(uint64_t a_additionalBytes) const;

		/** @brief Computes the pressure state from usage, budget, and configuration thresholds. */
		static PressureState EvaluatePressure(uint64_t a_usageBytes, uint64_t a_budgetBytes, const BudgetConfig& a_config) noexcept;

	private:
		void RefreshAdapterLocked(ID3D11Device* a_device);

		mutable std::mutex configMutex_;
		BudgetConfig config_{};
		std::atomic<bool> enabledAtomic_{ true };

		mutable std::mutex vramMutex_;
		winrt::com_ptr<IDXGIAdapter3> dxgiAdapter3_;
		VramSnapshot cachedVram_{};
		uint64_t lastPollTickMs_ = 0;
	};
}  // namespace texture_streaming
