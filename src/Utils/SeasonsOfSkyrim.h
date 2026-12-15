#pragma once

#include <cstdint>
#include <optional>

#ifdef _WIN32
#	include <bit>
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <windows.h>
#endif

namespace Util::SeasonsOfSkyrim
{
	struct LiveSeasonState
	{
		bool pluginLoaded = false;
		std::uint32_t currentSeason = 0u;
		std::uint32_t seasonOverride = 0u;
	};

	/** @brief Read po3's live values. SKSE plugins stay loaded for the lifetime of the process. */
	[[nodiscard]] inline LiveSeasonState QuerySeasonsOfSkyrimLive() noexcept
	{
#ifdef _WIN32
		// Delay initialization until the DLL appears, even if our plugin loaded first.
		if (const auto module = GetModuleHandleW(L"po3_SeasonsOfSkyrim.dll")) {
			using Getter = std::uint32_t (*)();
			static const auto current = std::bit_cast<Getter>(GetProcAddress(module, "GetCurrentSeason"));
			static const auto overrideSeason = std::bit_cast<Getter>(GetProcAddress(module, "GetSeasonOverride"));
			const auto read = [](Getter getter) {
				const auto value = getter ? getter() : 0u;
				return value <= 4u ? value : 0u;
			};
			return { true, read(current), read(overrideSeason) };
		}
#endif
		return {};
	}

	/** @brief Map an explicit po3 season to Snow Cover's peaks or the midpoint from winter to summer. */
	[[nodiscard]] constexpr std::optional<float> ResolveForcedSeasonMonth(
		std::uint32_t maxSummerMonth, std::uint32_t maxWinterMonth, std::uint32_t forcedPo3Season) noexcept
	{
		if (maxSummerMonth >= 12u || maxWinterMonth >= 12u)
			return std::nullopt;

		switch (forcedPo3Season) {
		case 1u:
			return static_cast<float>(maxWinterMonth);
		case 3u:
			return static_cast<float>(maxSummerMonth);
		case 2u:
		case 4u:
			{
				const auto span = (maxSummerMonth + 12u - maxWinterMonth) % 12u;
				const float midpoint = static_cast<float>(maxWinterMonth) + 0.5f * static_cast<float>(span);
				return midpoint >= 12.0f ? midpoint - 12.0f : midpoint;
			}
		default:
			return std::nullopt;
		}
	}
}
