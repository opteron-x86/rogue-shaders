#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace ShadowSplits
{
	struct Range
	{
		float minZ{}, maxZ{};
		bool operator==(const Range&) const = default;
	};

	struct History
	{
		Range filtered{}, stable{};

		// Keep the current bucket through its rounding boundary. An EMA alone
		// can flip a stationary camera between buckets on alternating frames.
		static float Bucket(float value, float previous, float step)
		{
			if (previous > 0 && std::abs(value - previous) < std::max(0.8f * step, previous * 0.04f))
				return previous;
			return std::max(step, step * std::round(value / step));
		}

		bool Update(Range sample)
		{
			if (!(sample.minZ > 0 && sample.maxZ >= sample.minZ && std::isfinite(sample.maxZ)))
				return false;
			if (!stable.maxZ)
				filtered = sample;
			else {
				filtered.minZ = std::lerp(filtered.minZ, sample.minZ, 0.12f);
				filtered.maxZ = std::lerp(filtered.maxZ, sample.maxZ, 0.12f);
			}
			const Range next{ Bucket(filtered.minZ, stable.minZ, 8.0f), Bucket(filtered.maxZ, stable.maxZ, 128.0f) };
			if (next == stable)
				return false;
			stable = next;
			return true;
		}
	};

	// A small projection adjustment still fits inside the padded cached map.
	inline bool SpanChanged(float live, float cached)
	{
		return std::abs(live - cached) > std::max(cached * 0.05f, 1.0f);
	}

	struct Sphere
	{
		float centerDepth;
		float extent;
	};

	// Enclose both corner rings with a single sphere. A quantized, padded
	// diameter keeps the orthographic texel pitch invariant under rotation.
	inline Sphere Fit(float start, float end, float slopeSq)
	{
		const float center = std::min(end, 0.5f * (start + end) * (1.0f + slopeSq));
		const float radius = std::sqrt((end - center) * (end - center) + end * end * slopeSq);
		return { center, std::ceil((radius * 1.06f + 8.0f) / 8.0f) * 8.0f };
	}

	struct Layout
	{
		std::array<float, 3> start{}, end{};
		bool operator==(const Layout&) const = default;
	};

	// The first map still covers the near plane. Keep the last map as a
	// guard for newly visible geometry while the readback is in flight.
	inline Layout Practical(Range bounds, float nearPlane, float shadowDistance, float lambda, uint32_t count)
	{
		Layout result{};
		if (count < 2 || count > 3 || !(nearPlane > 0 && shadowDistance > nearPlane + 1 && std::isfinite(shadowDistance)) || !(bounds.maxZ > 0 && std::isfinite(bounds.minZ) && std::isfinite(bounds.maxZ)))
			return result;
		const float farZ = std::clamp(bounds.maxZ * 1.08f, std::min(nearPlane + 128.0f, shadowDistance), shadowDistance);
		const float nearZ = std::clamp(bounds.minZ, nearPlane, std::max(nearPlane, farZ * 0.5f));
		lambda = std::isfinite(lambda) ? std::clamp(lambda, 0.0f, 1.0f) : 0.75f;
		float previous = nearPlane;
		result.start[0] = nearPlane;
		for (uint32_t i = 1; i < count; ++i) {
			const float t = float(i) / float(count);
			const float split = std::lerp(std::lerp(nearZ, farZ, t), nearZ * std::pow(farZ / nearZ, t), lambda);
			// Limit overlap for short indoor ranges and high logarithmic weights.
			const float overlap = std::min(200.0f, (split - previous) * 0.15f);
			previous = split;
			result.end[i - 1] = split;
			result.start[i] = std::max(nearPlane, split - overlap);
		}
		result.end[count - 1] = shadowDistance;
		return result;
	}
}
