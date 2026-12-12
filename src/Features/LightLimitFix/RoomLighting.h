#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace RoomLighting
{
	inline constexpr uint32_t Dragonsreach = 0x165A3;
	enum class Source
	{
		Unmanaged,
		Daylight,
		Window,
		SkyFill,
		Fill,
		Unlit,
		Candle
	};

	// Classify a particular placement in a particular cell. The same light
	// type may represent a fireplace or a candle on the next table.
	struct Rule
	{
		std::string cell;
		std::string base;
		std::vector<std::string> refs;
		Source source = Source::Unmanaged;
	};

	inline constexpr Source ParseSource(std::string_view role)
	{
		if (role == "daylight")
			return Source::Daylight;
		if (role == "window")
			return Source::Window;
		if (role == "sky_fill")
			return Source::SkyFill;
		if (role == "fill")
			return Source::Fill;
		if (role == "unlit")
			return Source::Unlit;
		if (role == "candle")
			return Source::Candle;
		return Source::Unmanaged;
	}

	// A generic candle bulb is often used to light an entire hall. Require
	// corroborating mesh evidence before reducing it outside reviewed rooms.
	inline constexpr Source NearbySource(uint32_t base)
	{
		switch (base) {
		case 0x3611F:
		case 0xB9BE7:
		case 0x88238:
		case 0x88241:
		case 0x2EE05:
			return Source::Candle;
		case 0xB9522:
		case 0xD4809:
		case 0x57A43:
		case 0xC65CA:
			return Source::Window;
		default:
			return Source::Unmanaged;
		}
	}

	// Authored emittance can already be dark at midnight. Cap excess light
	// without applying the day/night curve a second time to dim sources.
	inline float WindowScale(float peak, float sky, float blend)
	{
		if (blend <= 0.f || !(peak > sky && peak > 0.f))
			return 1.0f;
		return std::lerp(1.f, std::max(sky, 0.f) / peak, blend);
	}

	inline float Flicker(float timer, float phase, float amplitude)
	{
		if (amplitude <= 0.f)
			return 1.f;
		const float wave = 0.6f * std::sin(timer * 6.3f + phase) + 0.4f * std::sin(timer * 14.1f + phase * 2.13f);
		return 1.f + amplitude * wave;
	}

	inline float CandleReach(float radius, float strength)
	{
		return std::lerp(std::min(136.f, radius), radius, strength);
	}

	// These six fire effects sit directly above the bowls. Do not light an empty bowl.
	inline constexpr std::array<uint32_t, 6> StairFires{ 0xDCBAA, 0xD06C7, 0xD06BF, 0xD06C9, 0xD06C1, 0xD06CB };
	inline constexpr std::array<uint32_t, 6> StairBowls{ 0xD06B7, 0xD06C8, 0xD06C0, 0xD06CA, 0xD06C2, 0xD06CC };
	inline constexpr uint8_t NoFixture = 0xFF;

	inline constexpr uint8_t StairSlot(uint32_t cell, uint32_t ref, uint32_t base)
	{
		if (cell != Dragonsreach || base != 0xCD823)
			return NoFixture;
		const auto it = std::find(StairFires.begin(), StairFires.end(), ref);
		return it == StairFires.end() ? NoFixture : static_cast<uint8_t>(it - StairFires.begin());
	}

	inline constexpr uint32_t ShadowBudget(uint32_t slots)
	{
		return std::min<uint32_t>(slots > 4 ? slots - 4 : 0, StairFires.size());
	}

	// A change in flame intensity does not change visibility. Reuse an
	// unchanged projection briefly, keeping updates for idle animations,
	// doors and clutter. Never defer movement or the first render.
	inline constexpr bool ReuseDepth(float seconds, uint32_t frames, bool nearActor, float movement)
	{
		return movement == 0.f && seconds >= 0.f && frames > 0 &&
		       (nearActor ? frames < 6 && seconds < 1.f / 30.f : frames < 15 && seconds < 1.f / 10.f);
	}
}
