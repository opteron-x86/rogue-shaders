#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <string_view>

// Admission is independent of engine shadow scheduling. A native emitter never consumes a shadow slice.
namespace NativePolicy
{
	inline constexpr int MaxLights = 32;
	enum class Scope : uint8_t
	{
		Any,
		Interior,
		Exterior
	};

	// Checked against the original opaque triangles. Exclude doors, stairs, windows and
	// railings. The Whiterun loft has narrow plank gaps, so retain some transmitted light.
	struct SolidPanel
	{
		uint32_t baseID;
		std::string_view filename;
		float opacity = 1.0f;
		float trimX = 0.0f;  // Model-space units at either end of the freestanding wall's decorative trim.
	};

	inline constexpr std::array<SolidPanel, 15> SolidPanels{ { { 0x5D17A, "wrintwallstr01.nif" },
		{ 0x5D1B1, "wrintloftmid01.nif", 0.88f },
		{ 0x5D618, "wrintfreewallstr01.nif", 1.0f, 7.0f },
		{ 0x79037, "whintwoodwallstone01.nif" },
		{ 0x7903C, "whintwoodwallwood01.nif" },
		{ 0x7903E, "whintwoodwallwoodsupport01.nif" },
		{ 0x79042, "whintwoodfloormid01.nif" },
		{ 0x7BA7A, "whintwoodwallkitwall01.nif" },
		{ 0x96FA7, "rifrmsmsecondfloor01.nif" },
		{ 0x9A0EB, "wrintcastlewalltallfreestr01.nif" },
		{ 0x9CD5D, "rifrmsmpartitiontall01.nif" },
		{ 0x9CD7C, "rifrmsmpartitionfirst01.nif" },
		{ 0x9CDC6, "rifrmsmpartitionbase01.nif" },
		{ 0xB2353, "orclonghousepartitionwall01.nif" },
		{ 0xC8307, "wrintfreewallstr01low.nif", 1.0f, 7.0f } } };

	inline const SolidPanel* LookupPanel(uint32_t a_baseID)
	{
		if (a_baseID < SolidPanels.front().baseID || a_baseID > SolidPanels.back().baseID)
			return nullptr;
		const auto it = std::lower_bound(SolidPanels.begin(), SolidPanels.end(), a_baseID, [](const auto& panel, uint32_t id) {
			return panel.baseID < id;
		});
		return it != SolidPanels.end() && it->baseID == a_baseID ? &*it : nullptr;
	}

	/** @brief Prefer a nearby partition facing the emitter. Ignore fixtures embedded in the panel. */
	inline float PanelScore(float a_normal, float a_u, float a_v, float a_thickness, float a_halfU, float a_halfV, float a_reach, bool a_floor)
	{
		const float d = std::abs(a_normal) - a_thickness;
		if (d <= 6.0f || d >= a_reach)
			return 0.0f;
		const float u = std::max(std::abs(a_u) - a_halfU, 0.0f);
		const float v = std::max(std::abs(a_v) - a_halfV, 0.0f);
		const float edgeSq = u * u + v * v;
		const float distanceSq = d * d + edgeSq;
		if (distanceSq >= 0.95f * 0.95f * a_reach * a_reach)
			return 0.0f;
		const float weight = a_floor ? (a_normal > 0 ? 1.25f : 0.8f) : 1.7f;
		return weight * (a_reach * a_reach - distanceSq) / (36.0f * 36.0f + distanceSq + 1.5f * edgeSq);
	}

	/** @brief Exact diffuse paths on emissive glass within the supported stock architectural meshes. */
	inline bool IsWindowTexture(std::string_view a_normalized)
	{
		constexpr std::array<std::string_view, 8> panes{
			"architecture\\farmhouse\\farmwindowinterior01.dds",
			"architecture\\riften\\riftenwindows02.dds",
			"architecture\\solitude\\swindow01.dds",
			"architecture\\solitude\\swindow02.dds",
			"architecture\\solitude\\swindow03.dds",
			"architecture\\whiterun\\wrwindows01.dds",
			"architecture\\windhelm\\whwindowmaps.dds",
			"architecture\\winterhold\\winterholdwindow02.dds"
		};
		if (a_normalized.starts_with('\\'))
			a_normalized.remove_prefix(1);
		if (a_normalized.starts_with("data\\"))
			a_normalized.remove_prefix(5);
		if (a_normalized.starts_with("textures\\"))
			a_normalized.remove_prefix(9);
		return std::find(panes.begin(), panes.end(), a_normalized) != panes.end();
	}

	/** @brief Preserve the artist's glow map and a little moonlight, with unity gain at neutral midday. */
	inline float PaneTransmission(float a_daylight)
	{
		return std::isfinite(a_daylight) ? std::clamp(0.12f + 0.88f * a_daylight, 0.12f, 1.35f) : 1.0f;
	}

	/** @brief Stock Skyrim.esm FX sunlight regions each contain one 100% weather. Other sources own their glow. */
	inline constexpr uint32_t StockWindowWeather(uint32_t a_region)
	{
		switch (a_region) {
		case 0x7548E:
			return 0x7548F;  // FXLightRegionSunlight
		case 0x75492:
			return 0x75491;  // FXLightRegionSunlightWhite
		default:
			return 0;
		}
	}

	/** @brief Attenuation of a supplemental fixture when a placed game bulb already serves its center. */
	inline float BulbTransmission(float a_distanceSquared, float a_bulbRadius, float a_fixtureRadius)
	{
		// The lamp's reach is not its physical size. Never suppress an entire hall for one large fill.
		const float radius = std::clamp(a_bulbRadius * 0.12f, 12.0f, 48.0f) + std::min(0.5f * a_fixtureRadius, 24.0f);
		const float t = std::clamp((a_distanceSquared / (radius * radius) - 0.09f) / 0.91f, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	/** @brief Smooth the edge of the reference scan so a distant light cannot pop on during motion. */
	inline float ScanFade(float a_distanceSquared, float a_scanDistance)
	{
		const float t = std::clamp((1.0f - a_distanceSquared / (a_scanDistance * a_scanDistance)) / 0.36f, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	/** @brief Radius enclosing the full rectangle, including rotated corners and attenuation reach. */
	inline float QuadBounds(float a_u, float a_v, float a_reach)
	{
		return std::sqrt(a_u * a_u + a_v * a_v) + a_reach;
	}

	/** @brief Estimate projected contribution. Deliberately omit flicker so a flame cannot evict its neighbor. */
	inline float Score(float a_distanceSquared, float a_area, float a_energy, float a_priority, bool a_incumbent)
	{
		return a_priority * std::sqrt(a_energy) * (a_area / (a_distanceSquared + a_area)) * (a_incumbent ? 1.2f : 1.0f);
	}

	struct Candidate
	{
		uint32_t index;
		uint32_t refID;
		uint32_t room;
		float score;
		float intensity = 1.0f;
		float fade = 0.0f;
		bool admitted = false;
	};

	/** @brief Reserve up to a third of a busy room's share for other visible rooms. Reclaim unused slots. */
	inline void Admit(std::span<Candidate> a_candidates, int a_budget)
	{
		const int budget = std::clamp(a_budget, 1, MaxLights);
		const int roomLimit = (budget * 2 + 2) / 3;
		std::sort(a_candidates.begin(), a_candidates.end(), [](const Candidate& a_left, const Candidate& a_right) {
			return a_left.score != a_right.score ? a_left.score > a_right.score : a_left.refID < a_right.refID;
		});
		int count = 0;
		uint32_t rooms[MaxLights]{};
		for (auto& c : a_candidates) {
			c.admitted = false;
			if (count == budget || std::count(rooms, rooms + count, c.room) >= roomLimit)
				continue;
			rooms[count++] = c.room;
			c.admitted = true;
		}
		for (auto& c : a_candidates) {
			if (count == budget)
				break;
			if (!c.admitted) {
				c.admitted = true;
				++count;
			}
		}
	}

	/** @brief Retire a displaced light before admitting its replacement, respecting a strict GPU cap. */
	inline void Advance(std::span<Candidate> a_ranked, int a_budget, float a_seconds)
	{
		int remaining = std::clamp(a_budget, 1, MaxLights);
		const float step = std::min(a_seconds * 10.0f, 1.0f);
		for (auto& c : a_ranked) {
			if (c.fade <= 0.0f)
				continue;
			c.fade = remaining ? std::clamp(c.fade + (c.admitted ? step : -step), 0.0f, 1.0f) : 0.0f;
			remaining -= c.fade > 0.0f;
		}
		for (auto& c : a_ranked) {
			if (!remaining)
				break;
			if (c.admitted && c.fade <= 0.0f) {
				c.fade = step;
				--remaining;
			}
		}
	}
}
