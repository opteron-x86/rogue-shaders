#pragma once

#include "streamlod/Types.h"

#include <emmintrin.h>

namespace streamlod::adapter
{
	// A plane distance at a point P changes by
	// dot(deltaNormal, P - oldEye) + dot(deltaNormal, oldEye) - deltaOffset.
	// Limit both terms to the padded half spaces in CullStatics.cs.hlsl.
	// Include all six planes and the offsets (zoom and near/far changes).
	[[nodiscard]] inline bool CoversCameraMotion(
		const Vec3& oldEye, const FrustumPlanes& previous,
		const Vec3& eye, const FrustumPlanes& current, float maxTurn = 0.12f) noexcept
	{
		const auto squared = [](float x, float y, float z) { return x * x + y * y + z * z; };
		if (!(squared(eye.x - oldEye.x, eye.y - oldEye.y, eye.z - oldEye.z) <= 96.0f * 96.0f))
			return false;
		for (int i = 0; i < 6; ++i) {
			const auto& a = previous.planes[i];
			const auto& b = current.planes[i];
			const float x = b.x - a.x, y = b.y - a.y, z = b.z - a.z;
			const float offset = x * oldEye.x + y * oldEye.y + z * oldEye.z - (b.w - a.w);
			if (!(squared(x, y, z) <= maxTurn * maxTurn && offset >= -160.0f && offset <= 160.0f))
				return false;
		}
		return true;
	}

	// Transpose once per pass. The renderer checks thousands of independent
	// model and cluster bounds against the same planes. Keep the scalar
	// positive-vertex convention and addition order even for touching boxes.
	class BoxFrustum
	{
	public:
		explicit BoxFrustum(const FrustumPlanes& view) noexcept :
			sides_(view.planes[0], view.planes[1], view.planes[2], view.planes[3]),
			depth_(view.planes[4], view.planes[5], view.planes[4], view.planes[5])
		{}

		[[nodiscard]] bool Intersects(const Aabb& box) const noexcept
		{
			return box.IsValid() && !sides_.Outside(box) && !depth_.Outside(box);
		}

	private:
		struct Group
		{
			Group(Vec4 a, Vec4 b, Vec4 c, Vec4 d) noexcept :
				x(_mm_set_ps(d.x, c.x, b.x, a.x)),
				y(_mm_set_ps(d.y, c.y, b.y, a.y)),
				z(_mm_set_ps(d.z, c.z, b.z, a.z)),
				w(_mm_set_ps(d.w, c.w, b.w, a.w))
			{}

			static __m128 Support(__m128 component, float lo, float hi) noexcept
			{
				return _mm_max_ps(_mm_mul_ps(component, _mm_set1_ps(lo)), _mm_mul_ps(component, _mm_set1_ps(hi)));
			}

			[[nodiscard]] bool Outside(const Aabb& box) const noexcept
			{
				const auto xy = _mm_add_ps(Support(x, box.min.x, box.max.x), Support(y, box.min.y, box.max.y));
				const auto dist = _mm_sub_ps(_mm_add_ps(xy, Support(z, box.min.z, box.max.z)), w);
				return _mm_movemask_ps(_mm_cmplt_ps(dist, _mm_setzero_ps())) != 0;
			}

			__m128 x, y, z, w;
		};

		Group sides_, depth_;
	};
}
