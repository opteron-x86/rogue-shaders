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
		Candle,
		Practical,
		PracticalCandle,
		Chandelier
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

	// Reserve at least four maps. Overhauls, handheld lights and spells
	// always get first claim, even in cells with more than four casters.
	inline constexpr uint32_t ShadowBudget(uint32_t slots, uint32_t existing)
	{
		const auto reserve = std::max(existing, 4u);
		return std::min(slots > reserve ? slots - reserve : 0u, static_cast<uint32_t>(StairFires.size()));
	}

	inline constexpr int MaxPlacedShadows = 8;

	// Light Placer names include the source config's relative path, then
	// the light ID. Match the CS Light window series only. File names can
	// have one or two spaces after the dash and arbitrary ASCII case.
	inline constexpr bool IsCSLightWindow(std::string_view name)
	{
		constexpr std::string_view marker = "LP_Light[";
		if (!name.starts_with(marker))
			return false;
		name.remove_prefix(marker.size());
		const auto end = name.find('|');
		if (end == name.npos)
			return false;
		const auto path = name.substr(0, end);
		const auto slash = path.find_last_of("/\\");
		auto file = slash == path.npos ? path : path.substr(slash + 1);
		for (const char wanted : std::string_view("cs light - interior windows ")) {
			if (file.empty())
				return false;
			const char c = file.front();
			if ((c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c) != wanted)
				return false;
			file.remove_prefix(1);
			if (wanted == ' ') {
				while (file.starts_with(' '))
					file.remove_prefix(1);
			}
		}
		return !file.empty();
	}

	// Leave room for at least four existing casters and the staircase.
	// An overhaul with more shadow lights always gets first claim.
	inline constexpr uint32_t PlacedBudget(uint32_t slots, uint32_t existing, uint32_t stairs, int requested)
	{
		const auto reserve = std::max(existing, 4u);
		if (reserve >= slots || stairs >= slots - reserve)
			return 0;
		return std::min(slots - reserve - stairs, static_cast<uint32_t>(std::clamp(requested, 0, MaxPlacedShadows)));
	}

	inline constexpr bool IsPractical(Source source)
	{
		return source == Source::Practical || source == Source::PracticalCandle || source == Source::Chandelier;
	}

	// ISL recomputes reach from animated intensity. Give a projection a
	// little extra range so flicker does not invalidate a warm shadow map.
	inline constexpr float ProjectionRadius(float radius, bool inverseSquare)
	{
		return inverseSquare ? std::min(radius * 1.15f, 1600.f) : radius;
	}

	// Some Nordic fires and Dwemer lamps use steady bulbs. These two
	// stock bases are also used for fill, so require a live matching mesh.
	inline constexpr std::string_view SteadyFixtureGroup(uint32_t base)
	{
		switch (base) {
		case 0x2EDF5:  // BleakFallsTorchlight01NS
			return "fire";
		case 0xF7CC2:  // DefaultGreen01NS
			return "dwemer";
		default:
			return {};
		}
	}

	inline constexpr bool AboveFire(uint32_t bulbRoom, uint32_t fixtureRoom, float distanceSq, float height)
	{
		const float lateralSq = distanceSq - height * height;
		return bulbRoom == fixtureRoom && height >= 0.f && height <= 136.f &&
		       lateralSq >= 0.f && lateralSq <= 36.f * 36.f;
	}

	inline constexpr bool MatchesFixture(uint32_t bulbRoom, uint32_t fixtureRoom, float distanceSq, float height)
	{
		if (bulbRoom != fixtureRoom || !(distanceSq >= 0.f))
			return false;
		if (bulbRoom)
			return distanceSq <= 112.f * 112.f;
		// In unmarked rooms Lux often offsets the source vertically above
		// a table or below a chandelier. Keep the horizontal limit tight.
		return distanceSq <= 56.f * 56.f ||
		       (distanceSq <= 96.f * 96.f && distanceSq - height * height <= 40.f * 40.f);
	}

	// Large suspended fixtures can have a single authored shadow bulb
	// offset below the ring, where the frame cannot block its light.
	inline constexpr bool BelowChandelier(uint32_t bulbRoom, uint32_t fixtureRoom, float distanceSq, float height)
	{
		return bulbRoom == fixtureRoom && height < -12.f && height >= -96.f && distanceSq <= 144.f * 144.f;
	}

	// Use a softened inverse square response inside the original sphere.
	// The bias is a distance squared, so at this distance the contribution
	// is half its peak. A larger chandelier can still illuminate the table.
	inline constexpr float CandleBias(float radius, bool chandelier)
	{
		const auto half = chandelier ? std::clamp(0.42f * radius, 56.f, 158.f) :
		                               std::clamp(0.35f * radius, 40.f, 96.f);
		return half * half;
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
