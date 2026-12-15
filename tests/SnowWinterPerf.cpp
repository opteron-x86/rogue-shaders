// C++20 reference checks for the snow draw and shader math.
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>

namespace
{
	struct Point
	{
		float x, y, z;
	};

	// Mirrors SnowDeformationHS with the eye at the origin.
	float EdgeFactor(Point a, Point b, float pixels, float activity, bool blanket, float scale = 1.0f)
	{
		if (a.x > b.x || (a.x == b.x && a.y > b.y))
			std::swap(a, b);

		const float distance = 0.5f * std::hypot(a.x + b.x, a.y + b.y, a.z + b.z);
		const float edge = std::hypot(b.x - a.x, b.y - a.y, b.z - a.z);
		const float pixelsPerUnit = 960.0f / std::max(distance, 1.0f);
		const float screen = pixelsPerUnit / (pixels * scale);
		const float world = 1.0f / (32.0f * scale * std::max(1.0f, distance / 512.0f));
		const float ratio = world / std::max(screen, 1e-8f);
		const float density = world / std::sqrt(1.0f + ratio * ratio);
		assert(density <= std::min(world, screen) + 1e-6f);
		const float coarse = blanket ? std::clamp(edge * density, 1.0f, 64.0f) : 1.0f;
		const float fine = std::clamp(edge * std::min(0.5f / scale, screen), 1.0f, 64.0f);
		const float blend = std::clamp(activity * std::min(0.5f, pixelsPerUnit / 4.0f), 0.0f, 1.0f);
		return std::lerp(coarse, fine, blend);
	}

	void CheckEdges()
	{
		for (float distance : { 0.0f, 64.0f, 512.0f, 600.0f, 1024.0f, 3968.0f }) {
			const Point a{ distance, -64, -8 }, b{ distance, 64, 8 };
			for (float scale : { 1.0f, 2.0f }) {
				for (float activity : { 0.0f, 1.0f, 32.0f }) {
					float previous = 64.0f;
					for (float pixels = 2; pixels <= 32; ++pixels) {
						const float factor = EdgeFactor(a, b, pixels, activity, true, scale);
						assert(factor == EdgeFactor(b, a, pixels, activity, true, scale));
						assert(factor >= 1.0f && factor <= previous);
						assert(factor >= EdgeFactor(a, b, pixels, 0, true, scale));
						previous = factor;
					}
				}
			}
		}
		const Point a{ -64, 610, 0 }, b{ 64, 610, 0 };
		// Cross a fractional_odd boundary from five segments to three.
		assert(EdgeFactor(a, b, 24, 0, true) > 3.0f);
		assert(EdgeFactor(b, a, 32, 0, true) < 3.0f);
		assert(EdgeFactor(a, b, 24, 0, false) == 1.0f);
		assert(EdgeFactor(a, b, 24, 32, true) == EdgeFactor(a, b, 24, 32, false));
		assert(EdgeFactor(a, b, 24, 32, true) > EdgeFactor(a, b, 24, 0, true));
	}

	using Rows = std::array<uint32_t, 16>;
	bool Route(const Rows& rows, double x, double y, double radius, bool activity = false)
	{
		if (activity || !(radius > 0.0) || !std::isfinite(radius))
			return true;
		radius += 65.0;
		if (x + radius < 0 || y + radius < 0 || x - radius >= 8192 || y - radius >= 8192)
			return false;
		const auto block = [](double v) { return static_cast<int>(std::clamp(v / 512.0, 0.0, 15.0)); };
		const uint32_t mask = (1u << (block(x + radius) + 1)) - (1u << block(x - radius));
		for (int row = block(y - radius); row <= block(y + radius); ++row)
			if (rows[row] & mask)
				return true;
		return false;
	}

	void CheckCoverage()
	{
		const auto possible = [](float top, float peak, float time, bool native) {
			const float height = top + (peak + 2.0f / 255.0f - 0.5f) * 75000.0f;
			return native || time > 0.0f || !(height < -0.01f * 5000.0f);
		};
		assert(!possible(-2000, 0.5f, 0, false));
		assert(possible(-2000, 0.5f, 0.001f, false));
		assert(possible(-2000, 0.5f, -1, true));
		assert(possible(-2000, 0.6f, -1, false));
		assert(possible(0, 0.5f, 0, false));
		assert(possible(-2000, std::numeric_limits<float>::quiet_NaN(), 0, false));

		Rows rows{};
		rows[15] = 1u << 15;
		assert(Route(rows, 7936, 7936, 256));
		assert(!Route(rows, 4096, 4096, 1500));
		assert(Route(rows, 4096, 4096, 1500, true));
		assert(Route(rows, 4096, 4096, 0));
		rows.fill(0xffffu);
		assert(Route(rows, 4096, 4096, 1500));
		assert(!Route(rows, -1024, 4096, 64));

		// A texel can influence either side of a shared edge across the texture wrap.
		for (int origin : { -157, -64, 0, 93 }) {
			for (int i = 0; i < 128; ++i) {
				const int slot = (origin + i) & 127;
				const int local = (slot - origin) & 127;
				rows.fill(0);
				rows[local / 8] = 1u << (local / 8);
				const double texel = i * 64.0;
				assert(Route(rows, texel - 128, texel, 64));
				assert(Route(rows, texel + 128, texel, 64));
				assert(Route(rows, texel, texel - 128, 64));
				assert(Route(rows, texel, texel + 128, 64));
			}
		}
	}

	void CheckDepth()
	{
		for (bool reverse : { false, true }) {
			const auto nearer = [reverse](float a, float b) { return reverse ? std::max(a, b) : std::min(a, b); };
			for (float nearPlane : { 2.0f, 10.0f, 15.0f, 32.0f }) {
				constexpr float farPlane = 100000.0f;
				const float a = (reverse ? -nearPlane : farPlane) / (farPlane - nearPlane);
				const float b = (reverse ? 1.0f : -1.0f) * farPlane * nearPlane / (farPlane - nearPlane);
				float previous = reverse ? 1.0f : 0.0f;
				for (float w : { nearPlane, 40.0f, 64.0f, 512.0f, 4096.0f, farPlane }) {
					const float z = a * w + b;
					const float depth = std::clamp(z / w, 0.0f, 1.0f);
					const float offset = std::clamp(depth + (a - depth) * (10.0f / std::abs(b)), 0.0f, 1.0f);
					const float raster = std::clamp((z + (reverse ? -10.0f : 10.0f)) / w, 0.0f, 1.0f);
					assert(std::abs(offset - raster) < 2e-7f);
					assert(nearer(previous, offset) == previous);
					assert(nearer(depth, offset) == depth);
					for (float object : { 0.0f, 0.25f, 0.75f, 1.0f })
						assert(nearer(nearer(object, offset), depth) == nearer(object, depth));
					previous = offset;
				}
			}
		}
	}
}

int main()
{
	CheckEdges();
	CheckCoverage();
	CheckDepth();
}
