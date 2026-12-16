#include "Features/SparseVolumetrics/FluidCardPolicy.h"

#include <cassert>
#include <limits>

int main()
{
	using namespace FluidCards;
	Residency cache;
	constexpr Key a{ 1, 0, 42 }, b{ 1, 0, 42, 1 }, c{ 3, 0, 0 };
	cache.Select(std::array{ a, b }, 2, .05f);
	auto& first = cache.slots[0];
	auto& second = cache.slots[1];
	assert(first.clear && second.clear);
	cache.Select(std::array{ b, a }, 2, .05f);
	assert(first.key == a && second.key == b && !second.clear);
	cache.Select(std::array{ b, c, a }, 2, .05f);
	assert(cache.Active(first) && first.fade < second.fade);
	cache.Select(std::array{ b, c, a }, 2, .05f);
	assert(first.key == c && first.clear && !second.clear);
	cache.Select(std::array{ b }, 2, .05f);
	assert(!cache.Active(first) && cache.Active(second));
	cache.Select(std::array{ a }, 2, .05f);
	assert(first.key == a && first.clear);  // LRU, not most recently seen
	cache.Select({}, 2, .05f);
	assert(!cache.Active(first) && !cache.Active(second));
	cache.Select(std::array{ a }, 2, .05f);
	assert(second.key == a && second.clear);
	cache.Select(std::array{ b, a }, 1, .05f);
	assert(first.key == b && !cache.Active(second));

	const auto level = Billboard({ 0, 1, 0 });
	const auto air = level.Project({ 4, 9, 1 }, { 6, 0, -1 });
	assert(air[0] == -2 && air[1] == 2);
	const auto overhead = Billboard({ 0, 0, -1 });
	assert(overhead.up.z > .9f && overhead.up.z < 1.f);
	for (int sheet : { -1, 0, 1 }) {
		const auto cross = Billboard({ 1, 2, 100 }, sheet);
		assert(std::abs(cross.right.Dot(cross.up)) < .0001f);
		assert(std::abs(cross.up.Dot(cross.up) - 1.f) < .0001f);
		assert(cross.up.z > .9f && cross.up.z < .94f);
		if (sheet)
			assert(std::abs(cross.right.Dot(Billboard({ 1, 2, 100 }).right) - .573576f) < .001f);
	}

	Flicker f;
	f.Sample(42, .016f);
	assert(f.scale == 1.f);
	f.Sample(420, .016f);
	assert(f.scale > 1.f && f.scale < 1.1f);
	for (int i = 0; i < 500; ++i) {
		f.Sample(i % 100 < 50 ? 0.f : 10000.f, .05f);
		assert(f.scale >= .72f && f.scale <= 1.28f);
	}
	const float before = f.scale;
	f.Sample(std::numeric_limits<float>::quiet_NaN(), .05f);
	assert(f.scale == before);

	// Only non-overlapping, comparably sized patches may share a dispatch.
	constexpr std::array<Rect, 5> rects{ { { 10, 10, 90, 122 }, { 90, 10, 170, 122 }, { 80, 15, 160, 127 },
		{ 200, 10, 204, 14 }, { 300, 10, 1400, 910 } } };
	HeatBatch batch;
	assert(batch.Add(rects, 0) && batch.Add(rects, 1));
	assert(!batch.Add(rects, 2) && !batch.Add(rects, 3) && !batch.Add(rects, 4));
	assert(batch.count == 2 && batch.columns == 2 && batch.width == 80 && batch.height == 112);
	HeatBatch large;
	assert(large.Add(rects, 4) && !large.Add(rects, 0));

	constexpr auto idle = Schedule(0, false, true, true, 1.f);
	static_assert(!idle.render && !idle.step && !idle.shimmer);
	static_assert(!Schedule(1, false, false, false, 1.f).shimmer);
	static_assert(!Schedule(1, false, false, true, 0.f).shimmer);
	static_assert(!Schedule(1, true, false, true, 1.f).step);
	static_assert(Schedule(1, false, false, true, 1.f).step);
}
