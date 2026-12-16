#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace FeatureOverride
{
	enum class Slot : uint32_t
	{
		None,
		IBL,
		CloudShadows,
		HeightFog,
		ProceduralAurora,
		PhysicalSky,
		SSR,
		PostDoF,
		PostBloom,
		PostAdaptation,
		PostProcessingPipeline,  // Selected mode, even while rendering is suspended
		ProceduralSun,
		RainRefraction,
		SceneControl,
		SkySync,         // Ambient lighting grade
		HDRDisplay,      // Successful SDR tonemap requiring AutoHDR this frame
		LinearLighting,  // Active shader permutation
		LightLimitFix,
		HearthFlames,
		// These integrations have no ownership gate in the current preset format.
		DynamicLOD,
		ProceduralLightning,
		CinematicCamera,
		Count
	};
	static_assert(static_cast<uint32_t>(Slot::Count) <= 64);

	/** @brief A slot's mask bit. The default feature slot can never be owned. */
	constexpr uint64_t Bit(Slot slot) noexcept
	{
		return slot > Slot::None && slot < Slot::Count ? uint64_t{ 1 } << static_cast<uint32_t>(slot) : 0;
	}

	inline constexpr uint64_t PostStages = Bit(Slot::PostDoF) | Bit(Slot::PostBloom) | Bit(Slot::PostAdaptation);
	inline constexpr uint64_t HandoffSlots = Bit(Slot::IBL) | Bit(Slot::CloudShadows) | Bit(Slot::HeightFog) |
	                                         Bit(Slot::ProceduralAurora) | Bit(Slot::PhysicalSky) | Bit(Slot::SSR) | PostStages;

	/** @brief Resolve frame ownership separately from pipeline selection and shader activation. */
	constexpr uint64_t ResolveMask(bool selected, bool active, bool enabled, bool proceduralSun, uint64_t handedOff) noexcept
	{
		uint64_t mask = selected ? Bit(Slot::PostProcessingPipeline) : 0;
		if (active)
			mask |= Bit(Slot::LinearLighting);
		if (enabled) {
			mask |= (HandoffSlots & ~handedOff) | Bit(Slot::RainRefraction) | Bit(Slot::LightLimitFix) | Bit(Slot::SkySync) | Bit(Slot::SceneControl);
			if (active)
				mask |= Bit(Slot::HearthFlames);
			else
				mask &= ~Bit(Slot::SSR);
			if (proceduralSun)
				mask |= Bit(Slot::ProceduralSun);
		}
		return mask;
	}

	// All fields occupy whole 32-bit words for atomic publication. The SSR multiplier
	// is the raw preset amount. The user's calibration stays with the SSR settings.
	struct ExternalOverlaySnapshot
	{
		uint32_t loaded;
		uint32_t float16Output;
		uint32_t postProcessingHandoff;
		float cloudOpacity;
		struct
		{
			uint32_t enabled;
			float skyScale;
		} ibl;
		struct
		{
			uint32_t active;
			uint32_t enabled;
			float specularMult;
		} ssr;
		struct
		{
			float intensity;
			float curve;
		} fire;
		struct
		{
			uint32_t enabled;
			float motionStretch;
			float motionTransparency;
		} rain;
		struct
		{
			float curve;
			float desaturation;
			float intensity;
		} pointLighting;
	};

	namespace detail
	{
		using Words = std::array<uint32_t, sizeof(ExternalOverlaySnapshot) / sizeof(uint32_t)>;
		static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);
		inline std::atomic<uint64_t> ownedMask{};
		inline std::atomic<uint64_t> sequence{};
		inline std::array<std::atomic<uint32_t>, Words{}.size()> overlay{};
		inline std::mutex publishMutex{};
	}

	/** @brief Hot path. Ownership alone never requires reading the overlay. */
	[[nodiscard]] inline bool IsOwned(Slot slot) noexcept
	{
		return (detail::ownedMask.load(std::memory_order_relaxed) & Bit(slot)) != 0;
	}

	/** @brief Publish from the frame/preset owner. Serializes concurrent writers (UI + render thread)
	 * while keeping readers lock-free via the seqlock generation counter. */
	inline void Publish(uint64_t mask, const ExternalOverlaySnapshot& snapshot) noexcept
	{
		std::scoped_lock lock(detail::publishMutex);
		const auto words = std::bit_cast<detail::Words>(snapshot);
		const auto version = detail::sequence.load(std::memory_order_relaxed);
		detail::sequence.store(version + 1, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		for (std::size_t i = 0; i < words.size(); ++i)
			detail::overlay[i].store(words[i], std::memory_order_relaxed);
		detail::ownedMask.store(mask, std::memory_order_relaxed);
		detail::sequence.store(version + 2, std::memory_order_release);
	}

	/** @brief Copy a consistent overlay without retaining a pointer into a reusable frame buffer. */
	[[nodiscard]] inline ExternalOverlaySnapshot GetSnapshot() noexcept
	{
		// Repeated calls (particularly per light) only check the generation on this thread.
		static thread_local uint64_t cachedVersion{};
		static thread_local ExternalOverlaySnapshot cached{};
		for (;;) {
			const auto version = detail::sequence.load(std::memory_order_acquire);
			if (version == cachedVersion)
				return cached;
			if (version & 1)
				continue;
			detail::Words words;
			for (std::size_t i = 0; i < words.size(); ++i)
				words[i] = detail::overlay[i].load(std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_acquire);
			if (version == detail::sequence.load(std::memory_order_relaxed)) {
				cached = std::bit_cast<ExternalOverlaySnapshot>(words);
				cachedVersion = version;
				return cached;
			}
		}
	}

	/** @brief The render result is known only after dispatch. Clear it after Present. */
	inline void SetAutoHDR(bool enabled) noexcept
	{
		if (enabled)
			detail::ownedMask.fetch_or(Bit(Slot::HDRDisplay), std::memory_order_relaxed);
		else
			detail::ownedMask.fetch_and(~Bit(Slot::HDRDisplay), std::memory_order_relaxed);
	}

	/** @brief Localized provider name, empty when this slot is unowned. */
	const char* GetOwnerDisplayName(Slot slot);
}
