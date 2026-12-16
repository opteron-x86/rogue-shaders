#pragma once

#include "HearthSource.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace FluidCards
{
	using Key = HearthSource::Key;
	constexpr unsigned MaxTiles = 32;

	// The renderer supplies visible, unique keys in decreasing projected size.
	// Protect incumbents before admitting newcomers. A visible loser can keep
	// drawing until faded, but an unseen one never consumes a dispatch.
	struct Residency
	{
		struct Slot
		{
			Key key{};
			uint64_t used = 0;
			uint64_t generation = 0;
			float fade = 0;
			bool clear = false;
		};
		std::array<Slot, MaxTiles> slots{};
		uint64_t tick = 0;

		[[nodiscard]] bool Active(const Slot& slot) const { return slot.used && slot.used == tick; }

		void Select(std::span<const Key> ranked, unsigned budget, float dt)
		{
			++tick;
			budget = std::min(budget, MaxTiles);
			const auto winners = ranked.first(std::min<size_t>(budget, ranked.size()));
			const float step = std::clamp(dt * 8.f, 0.f, 1.f);
			for (auto& slot : std::span(slots).first(budget)) {
				if (!slot.used || slot.used + 1 != tick)
					continue;
				if (std::ranges::find(winners, slot.key) != winners.end())
					slot.fade = std::min(1.f, slot.fade + step);
				else if (std::ranges::find(ranked, slot.key) != ranked.end() && slot.fade > step)
					slot.fade -= step;
				else
					continue;
				slot.used = tick;
				slot.clear = false;
			}
			for (auto key : winners) {
				auto pool = std::span(slots).first(budget);
				if (std::ranges::any_of(pool, [&](const Slot& s) { return Active(s) && s.key == key; }))
					continue;
				auto& victim = *std::ranges::min_element(pool, {}, &Slot::used);
				if (Active(victim))
					break;
				// A gap also invalidates ping-pong parity and motion history.
				victim = { key, tick, tick, std::max(step, .12f), true };
			}
		}
	};

	struct Vector
	{
		float x, y, z;
		[[nodiscard]] float Dot(Vector v) const { return x * v.x + y * v.y + z * v.z; }
	};

	struct Basis
	{
		Vector right, up;

		// Both inputs are in m/s. The moving wick sees relative airflow.
		[[nodiscard]] std::array<float, 2> Project(Vector wind, Vector motion) const
		{
			return { right.Dot(wind) - right.Dot(motion), up.Dot(wind) - up.Dot(motion) };
		}
	};

	// Eye to emitter, in Skyrim's Z-up space. Rotate the side sheets by
	// +/- 55 degrees. At the pole, retaining a small tilt gives each sheet
	// projected area while keeping the plume nearly vertical.
	inline Basis Billboard(Vector toFire, int sheet = 0)
	{
		const float xy = std::hypot(toFire.x, toFire.y);
		const float x = xy > .001f ? toFire.x / xy : 0.f;
		const float y = xy > .001f ? toFire.y / xy : 1.f;
		const float c = sheet ? .57357644f : 1.f;
		const float s = .81915204f * float(sheet);
		const float nx = c * x - s * y;
		const float ny = s * x + c * y;
		const float pitch = toFire.z / std::max(.001f, std::hypot(xy, toFire.z));
		const float tilt = pitch * (.15f + .23f * pitch * pitch);
		return { { ny, -nx, 0.f }, { -nx * tilt, -ny * tilt, std::sqrt(1.f - tilt * tilt) } };
	}

	struct Flicker
	{
		float mean = 0.f;
		float scale = 1.f;
		bool hot = false;

		void Sample(float energy, float dt)
		{
			if (!std::isfinite(energy) || energy < 0.f)
				return;
			hot = energy > .001f;
			if (mean <= .001f)
				mean = std::max(.001f, energy);
			const float target = std::clamp(energy / mean, .72f, 1.28f);
			scale = std::lerp(scale, target, 1.f - std::exp(-15.f * dt));
			mean = std::lerp(mean, energy, 1.f - std::exp(-1.6f * dt));
		}
	};

	// Patches in one dispatch must never race on kMAIN. Keep scratch
	// storage bounded when a close hearth shares the view with tiny fires.
	struct Rect
	{
		unsigned left, top, right, bottom;
		[[nodiscard]] unsigned Width() const { return right - left; }
		[[nodiscard]] unsigned Height() const { return bottom - top; }
		[[nodiscard]] bool Overlaps(Rect b) const
		{
			return left < b.right && b.left < right && top < b.bottom && b.top < bottom;
		}
	};

	struct HeatBatch
	{
		std::array<unsigned, MaxTiles> indices{};
		unsigned count = 0, width = 0, height = 0, columns = 0;

		// Bound wasted threads for disparate patch sizes. A single large
		// rectangle may exceed the packing limit and gets its own dispatch.
		bool Add(std::span<const Rect> rects, unsigned index)
		{
			const auto r = rects[index];
			if (r.right <= r.left || r.bottom <= r.top)
				return false;
			const unsigned w = std::max(width, r.Width());
			const unsigned h = std::max(height, r.Height());
			const unsigned cols = std::max(1u, 768u / w);
			if (count && (count == MaxTiles || (count / cols + 1) * h > 768 ||
							 w > 768 || r.Width() * 2 < w || r.Height() * 2 < h))
				return false;
			for (unsigned i = 0; i < count; ++i) {
				const auto prior = rects[indices[i]];
				if (prior.Overlaps(r) || prior.Width() * 2 < w || prior.Height() * 2 < h)
					return false;
			}
			indices[count++] = index;
			width = w;
			height = h;
			columns = std::min(count, cols);
			return true;
		}
	};

	struct Work
	{
		bool render, step, shimmer;
	};

	[[nodiscard]] constexpr Work Schedule(unsigned active, bool paused, bool needsClear, bool hot, float shimmer)
	{
		return { active != 0, active && (!paused || needsClear), active && hot && shimmer > 0.f };
	}
}
