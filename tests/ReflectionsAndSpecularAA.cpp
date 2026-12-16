// Standalone C++20 reference checks for the shader math and the shared TLAS stamp.
#include "../src/DX12/TLASFrame.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <span>

namespace
{
	struct Vec
	{
		float x, y, z;
		Vec operator+(Vec b) const { return { x + b.x, y + b.y, z + b.z }; }
		Vec operator-(Vec b) const { return { x - b.x, y - b.y, z - b.z }; }
		Vec operator*(float s) const { return { x * s, y * s, z * s }; }
		float Dot(Vec b) const { return x * b.x + y * b.y + z * b.z; }
		Vec Unit() const { return *this * (1.f / std::sqrt(Dot(*this))); }
	};

	bool Near(float a, float b) { return std::abs(a - b) < 1e-5f; }
	bool Near(Vec a, Vec b) { return Near(a.x, b.x) && Near(a.y, b.y) && Near(a.z, b.z); }

	float Filter(float r, Vec dx, Vec dy, float scale = 0.15f, float threshold = 0.18f)
	{
		const float variance = scale * (dx.Dot(dx) + dy.Dot(dy));
		return std::sqrt(std::clamp(r * r + std::min(2.f * variance, threshold), 0.f, 1.f));
	}

	void TestVariance()
	{
		for (int i = 0; i <= 100; ++i) {
			const float r = i * 0.01f;
			float previous = Filter(r, {}, {});
			assert(Near(previous, r));
			for (int j = 1; j <= 100; ++j) {
				const float value = Filter(r, { j * 0.01f, 0, 0 }, { 0, 0, j * 0.02f });
				assert(value >= previous && value <= 1.f);
				assert(value * value <= r * r + 0.180001f);
				previous = value;
			}
		}
		assert(Near(Filter(0.2f, { 0.1f, 0, 0 }, { 0, 0.2f, 0 }), std::sqrt(0.055f)));
		assert(Near(Filter(0.2f, { 2, 0, 0 }, {}), std::sqrt(0.22f)));
		assert(Near(Filter(0.2f, { 2, 0, 0 }, {}, 0.f), 0.2f));
		assert(Near(Filter(0.2f, { 2, 0, 0 }, {}, 1.f, 0.f), 0.2f));
		assert(Filter(0.99f, {}, { 0, 1, 0 }) == 1.f);
	}

	struct Room
	{
		Vec center;
		Vec axes[3];  // NativeRoom axes divided by half extent.
	};

	struct Projection
	{
		Vec ray;
		float confidence;
		Vec hit;
	};

	Projection Project(std::span<const Room> rooms, Vec pos, Vec ray, Vec origin, float strength = 1.f)
	{
		for (const auto& room : rooms) {
			float edge = 0.f;
			float exit = std::numeric_limits<float>::max();
			for (Vec axis : room.axes) {
				const float invExtent = std::sqrt(axis.Dot(axis));
				const Vec unit = axis.Unit();
				const float p = (pos - room.center).Dot(unit) * invExtent;
				const float d = ray.Dot(unit) * invExtent;
				edge = std::max(edge, std::abs(p));
				exit = std::min(exit, (1.f - std::copysign(1.f, d) * p) / std::max(std::abs(d), 1e-20f));
			}
			if (edge >= 1.f)
				continue;
			const Vec hit = pos + ray * exit;
			const Vec offset = hit - origin;
			if (offset.Dot(offset) < 1e-8f)
				break;
			const float t = std::clamp((edge - 0.9f) / 0.1f, 0.f, 1.f);
			const float weight = strength * (1.f - t * t * (3.f - 2.f * t));
			const Vec blended = ray * (1.f - weight) + offset.Unit() * weight;
			return { blended.Dot(blended) > 1e-8f ? blended.Unit() : ray, weight, hit };
		}
		return { ray, 0.f, {} };
	}

	void TestRooms()
	{
		const Vec right{ 1, 0, 0 };
		const Vec origin{ 1, 1, 0 };
		const Room room{ { 2, 0, 0 }, { { 0.25f, 0, 0 }, { 0, 0.5f, 0 }, { 0, 0, 1 } } };
		const std::array rooms{ room };
		auto p = Project(rooms, { 3, -1, 0 }, right, origin);
		assert(Near(p.hit, { 6, -1, 0 }) && Near(p.ray, Vec{ 5, -2, 0 }.Unit()) && p.confidence == 1.f);
		p = Project(rooms, room.center, Vec{ -1, 1, -1 }.Unit(), origin);
		assert(Near(p.hit, { 1, 1, -1 }) && Near(p.ray, { 0, 0, -1 }));

		const Vec u = Vec{ 1, 1, 0 }.Unit();
		const Vec v = Vec{ -1, 1, 0 }.Unit();
		const Vec center{ -12, 8, 2 };
		const Room rotated{ center, { u * 0.25f, v * 0.5f, { 0, 0, 1 } } };
		const std::array pair{ room, rotated };
		p = Project(pair, center + u, v * -1.f, center);
		assert(Near(p.hit, center + u - v * 2.f));
		assert(Near(p.ray, (u - v * 2.f).Unit()) && Near(p.confidence, 1.f));

		p = Project(rooms, { 2, 1.9f, 0 }, right, room.center);
		assert(Near(p.confidence, 0.5f));
		assert(Near(p.ray, (right + Vec{ 4, 1.9f, 0 }.Unit()).Unit()));
		assert(Near(Project(rooms, { 2, 1, 0 }, right, origin, 0.25f).confidence, 0.25f));
		for (const auto& sample : { Project({}, room.center, right, origin),
				 Project(rooms, { 2, 2, 0 }, right, origin), Project(rooms, { 2, 3, 0 }, right, origin),
				 Project(rooms, room.center, right, { 6, 0, 0 }), Project(rooms, room.center, right, origin, 0.f) }) {
			assert(Near(sample.ray, right) && sample.confidence == 0.f);
		}
	}

	void TestHybrid()
	{
		// The trace alpha here is hit confidence, not the roughness fade.
		auto cast = [](float confidence, float roughness, float depth, bool reverseZ = false, bool dxr = true,
						bool dxc = true, float maxTraceRoughness = 0.45f) {
			const float standardDepth = reverseZ ? 1.f - depth : depth;
			return dxr && dxc && standardDepth < 1.f - 1e-6f && roughness <= 0.40f &&
			       roughness < maxTraceRoughness && confidence < 0.85f;
		};
		assert(cast(0.f, 0.4f, 0.3f));
		assert(cast(0.849f, 0.3f, 0.3f, true));
		assert(!cast(0.85f, 0.1f, 0.3f));
		assert(!cast(1.f, 0.1f, 0.3f));
		assert(!cast(0.f, 0.401f, 0.3f));
		assert(!cast(0.f, 0.1f, 1.f));
		assert(!cast(0.f, 0.1f, 0.f, true));
		assert(!cast(0.f, 0.1f, 0.3f, false, false));
		assert(!cast(0.f, 0.1f, 0.3f, false, true, false));

		assert(!cast(0.f, 0.25f, 0.3f, false, true, true, 0.25f));

		// The default roughness fade is only 0.6 at 0.39. Multiplying hit
		// confidence by it before the gate would cast a ray on every lane.
		std::array<float, 32> wave;
		wave.fill(1.f);
		auto rays = [&]() {
			return std::count_if(wave.begin(), wave.end(), [&](float hit) { return cast(hit, 0.39f, 0.3f); });
		};
		assert(rays() == 0);
		wave[3] = 0.f;
		wave[4] = 0.85f;
		wave[5] = 0.1f;
		assert(rays() == 2);

		TLASFrame stamp;
		uint32_t builds = 0;
		auto consume = [&](uint32_t frame) {
			if (!stamp.Current(frame)) {
				++builds;
				stamp.Publish(frame);
			}
		};
		assert(!stamp.Valid() && !stamp.Current(0));
		consume(0);  // SSR alone
		consume(1);  // GI, then SSR
		consume(1);
		assert(builds == 2);
		stamp.Invalidate();  // scene reset or submission failure
		assert(!stamp.Valid());
		consume(1);
		consume(UINT32_MAX);
		consume(UINT32_MAX);
		consume(0);
		assert(builds == 5 && stamp.Current(0));
	}
}

int main()
{
	TestVariance();
	TestRooms();
	TestHybrid();
	std::puts("Specular AA, room projection, hybrid gates and TLAS frame reuse passed");
}
