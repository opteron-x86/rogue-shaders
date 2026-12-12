#pragma once

#include <cstdint>

namespace RCGI
{
	// History uses active viewport coordinates. Exterior cell crossings and weather blends
	// remain continuous. A different room, worldspace or lighting source starts fresh.
	struct HistoryKey
	{
		std::uint32_t width, height, space;
		std::uint32_t cascades, nearCascades, spacing;
		bool interior, hideSky, proxy, postPass;
		bool grid = false, skylighting = false, glossy = false, preferDX12 = false;
		std::uint32_t steps = 0;
		float interval = 0, thickness = 0, bias = 0, bounce = 0;

		bool operator==(const HistoryKey&) const = default;
	};

	struct History
	{
		HistoryKey previous{};
		std::uint32_t frame = 0;
		bool lightning = false;

		bool Advance(std::uint32_t a_frame, const HistoryKey& a_key, bool a_lightning)
		{
			const bool reset = a_frame != frame + 1u || previous != a_key || lightning || a_lightning;
			previous = a_key;
			frame = a_frame;
			lightning = a_lightning;
			return reset;
		}
	};
}
