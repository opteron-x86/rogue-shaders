#pragma once

#include <algorithm>
#include <cmath>

namespace ExposureTiming
{
	/// Paused world views and camera tools are valid scenes. Menu art and 3D item previews are not.
	inline bool CanMeter(const auto& state)
	{
		return !state.permutationData.RenderToUI && !state.IsFullScreenMenuOpen();
	}

	/// Integrate only the part of this frame outside a lightning pulse and its afterglow.
	inline float MeteringDelta(float dt, float holdSeconds, bool flash, float& remaining)
	{
		dt = std::isfinite(dt) ? std::max(dt, 0.f) : 0.f;
		if (holdSeconds <= 0.f) {
			remaining = 0.f;
			return dt;
		}
		if (flash) {
			remaining = holdSeconds;
			return 0.f;
		}
		const float held = std::min(remaining, dt);
		remaining -= held;
		return dt - held;
	}

	inline float Response(float dt, float rate)
	{
		return std::clamp(1.f - std::exp(-dt * rate), 0.f, 1.f);
	}
}
