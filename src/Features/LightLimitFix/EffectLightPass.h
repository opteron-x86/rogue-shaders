#pragma once

#include <algorithm>
#include <cstdint>

namespace LLFEffectPass
{
	inline constexpr std::uint32_t EffectStart = 0x4000002C;
	inline constexpr std::uint32_t Particles = 1u << 12;
	inline constexpr std::uint32_t Membrane = 1u << 15;
	inline constexpr std::uint32_t Lighting = 1u << 16;

	/** @brief Decode the incoming batch technique before SetupGeometry sets the current descriptor. */
	constexpr bool IsLitParticle(std::uint32_t a_technique)
	{
		const auto descriptor = a_technique - EffectStart;
		return descriptor < (1u << 27) && (descriptor & (Particles | Membrane | Lighting)) == (Particles | Lighting);
	}

	/** @brief Effect.hlsl packs one directional light and four point lights. Match EffectGeometryUpload's slot bounds. */
	template <class Light>
	constexpr int DetachedLightSlot(Light* const* a_lights, std::uint32_t a_count)
	{
		if (!a_count || !a_lights || !a_lights[0])
			return -1;
		// Empty slots are allowed. A present BSLight without its NiLight cannot supply the fade value.
		for (std::uint32_t i = 0; i < std::min(a_count, 5u); ++i) {
			if (a_lights[i] && !a_lights[i]->light)
				return static_cast<int>(i);
		}
		return -1;
	}
}
