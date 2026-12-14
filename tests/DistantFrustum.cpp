#include "Features/StreamLOD/BoxFrustum.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <random>

using namespace streamlod;
using adapter::BoxFrustum;

int main()
{
	FrustumPlanes cube{};
	cube.planes = { Vec4{ 1, 0, 0, -1 }, Vec4{ -1, 0, 0, -1 },
		Vec4{ 0, 1, 0, -1 }, Vec4{ 0, -1, 0, -1 },
		Vec4{ 0, 0, 1, 0 }, Vec4{ 0, 0, -1, -1 } };
	const BoxFrustum clip(cube);
	assert(!clip.Intersects({ { 1, 1, 1 }, { 0, 0, 0 } }));
	assert(clip.Intersects({ { 0, 0, 0 }, { 0, 0, 0 } }));
	assert(clip.Intersects({ { 1, 1, 1 }, { 1, 1, 1 } }));
	assert(clip.Intersects({ { -2, -2, -2 }, { 2, 2, 2 } }));
	for (const auto& plane : cube.planes) {
		const float offset = plane.w - 0.0001f;
		const Vec3 point{ offset * plane.x, offset * plane.y, offset * plane.z };
		assert(!clip.Intersects({ point, point }));
	}

	std::mt19937 random(0xADC115u);
	std::uniform_real_distribution<float> value(-1.0f, 1.0f);
	std::uint32_t visible = 0, hidden = 0;
	for (int frame = 0; frame < 512; ++frame) {
		const float a = value(random) * 3.14f;
		const float b = value(random) * 1.54f;
		const Vec3 eye{ value(random) * 204800, value(random) * 204800, value(random) * 4096 };
		const Vec3 forward{ std::sin(a) * std::cos(b), std::cos(a) * std::cos(b), std::sin(b) };
		const Vec3 right{ std::cos(a), -std::sin(a), 0 };
		const Vec3 up{ -std::sin(a) * std::sin(b), -std::cos(a) * std::sin(b), std::cos(b) };
		auto view = BuildCameraFrustumPlanes(eye, forward, right, up, -1.13f, 1.08f, -0.65f, 0.66f, 4, 165000, 0.01f);
		if ((frame & 7) == 0)
			view.planes[5] = { 0, 0, 0, -1 };  // infinite far plane
		const BoxFrustum fast(view);
		for (int i = 0; i < 4096; ++i) {
			const float range = (i & 1) ? 20480.0f : 240000.0f;
			const float size = i % 5 == 0 ? 0.0f : (i % 3 == 0 ? 4096.0f : 50000.0f);
			const Vec3 p{ eye.x + range * value(random), eye.y + range * value(random), range * value(random) };
			Aabb box{ p, { p.x + size, p.y + size * 0.62f, p.z + size * 0.21f } };
			const bool reference = view.IntersectsAabb(box);
			assert(fast.Intersects(box) == reference);
			reference ? ++visible : ++hidden;
		}
	}
	assert(visible > 100000 && hidden > 100000);
}
