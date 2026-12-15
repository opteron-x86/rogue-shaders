#include "Features/StreamLOD/GpuMeshSlabPool.h"

#include <array>
#include <cassert>
#include <random>

namespace
{
	using streamlod::adapter::SlabRangeAllocator;
	using Range = SlabRangeAllocator::Range;

	void Expect(SlabRangeAllocator& pool, std::uint32_t count, std::uint32_t slabIdx, std::uint32_t offset)
	{
		const auto range = pool.Allocate(count);
		assert(range && range->slabIdx == slabIdx && range->offset == offset && range->count == count);
	}

	void TestLimits()
	{
		SlabRangeAllocator pool(10, 4, 37);
		assert(!pool.Allocate(0));
		assert(!pool.Allocate(38));
		assert(!SlabRangeAllocator(0).Allocate(1));
		assert(!SlabRangeAllocator(1, 0).Allocate(1));
		assert(!SlabRangeAllocator(10, 1, 9).Allocate(1));
		assert(!pool.Allocate(4, [](std::uint32_t capacity) { assert(capacity == 10); return false; }));
		assert(pool.SlabCount() == 0 && pool.PeakUsedElements() == 0 && pool.AllocatedSlabElements() == 0);

		Expect(pool, 2, 0, 0);
		Expect(pool, 7, 0, 2);
		Expect(pool, 4, 1, 0);
		Expect(pool, 17, 2, 0);
		assert(pool.SlabCount() == 3 && pool.AllocatedSlabElements() == 37);
		assert(!pool.Allocate(7));
		Expect(pool, 1, 0, 9);
		Expect(pool, 6, 1, 4);
		assert(pool.Free(2, 0, 17));
		assert(pool.UsedElements() == 20 && pool.PeakUsedElements() == 37);
		assert(!pool.Allocate(18));
		Expect(pool, 17, 2, 0);
		pool.Clear();
		assert(!pool.SlabCount() && !pool.UsedElements() && !pool.PeakUsedElements() && !pool.AllocatedSlabElements());
		assert(!pool.Free(2, 0, 17));
		Expect(pool, 37, 0, 0);
		assert(!pool.Allocate(1));

		SlabRangeAllocator large(UINT32_MAX, 2);
		Expect(large, UINT32_MAX - 1, 0, 0);
		Expect(large, 1, 0, UINT32_MAX - 1);
		Expect(large, UINT32_MAX, 1, 0);
		assert(large.UsedElements() == 2ull * UINT32_MAX);
		assert(large.AllocatedSlabElements() == large.UsedElements());
		assert(!large.Allocate(1));
		assert(!large.Free(0, UINT32_MAX - 1, 2));
		assert(large.Free(0, UINT32_MAX - 1, 1));
		assert(large.Free(0, 0, UINT32_MAX - 1));
		Expect(large, UINT32_MAX, 0, 0);
	}

	void TestFree()
	{
		SlabRangeAllocator pool(12, 1);
		for (unsigned i = 0; i < 12; i += 3)
			Expect(pool, 3, 0, i);

		assert(!pool.Free(1, 0, 3));
		assert(!pool.Free(0, 0, 0));
		assert(!pool.Free(0, 0, 1));
		assert(!pool.Free(0, 0, 6));
		assert(!pool.Free(0, 1, 3));
		assert(!pool.Free(0, 9, 4));
		assert(!pool.Free(0, UINT32_MAX, 2));
		assert(pool.UsedElements() == 12 && !pool.Allocate(1));

		assert(pool.Free(0, 3, 3));
		assert(!pool.Free(0, 3, 3));
		assert(pool.UsedElements() == 9);
		assert(pool.Free(0, 6, 3));  // Merge left.
		Expect(pool, 6, 0, 3);
		assert(pool.Free(0, 9, 3));
		assert(pool.Free(0, 3, 6));  // Merge right.
		Expect(pool, 4, 0, 3);
		assert(pool.Free(0, 0, 3));
		assert(!pool.Allocate(6));
		assert(pool.Free(0, 3, 4));  // Merge both.
		Expect(pool, 12, 0, 0);
	}

	void TestFragmentation()
	{
		constexpr unsigned capacity = 127, maxSlabs = 8;
		SlabRangeAllocator pool(capacity, maxSlabs);
		std::array<std::array<bool, capacity>, maxSlabs> occupied{};
		std::vector<Range> live;
		unsigned used = 0, peak = 0;
		std::mt19937 rng(0x5A17);
		const auto release = [&](std::size_t idx) {
			const auto [slab, offset, count] = live[idx];
			assert(pool.Free(slab, offset, count));
			for (auto i = offset; i < offset + count; ++i) {
				assert(occupied[slab][i]);
				occupied[slab][i] = false;
			}
			used -= count;
			live[idx] = live.back();
			live.pop_back();
		};

		for (unsigned step = 0; step < 50000; ++step) {
			if (!live.empty() && rng() % 100 < 47) {
				release(rng() % live.size());
			} else {
				const unsigned count = 1 + rng() % 31;
				const auto range = pool.Allocate(count);
				// Independent bitmap oracle for first fit, including failure due to fragmentation.
				bool found = false;
				for (unsigned s = 0; s < maxSlabs && !found; ++s) {
					unsigned run = 0;
					for (unsigned i = 0; i < capacity; ++i) {
						run = occupied[s][i] ? 0 : run + 1;
						if (run == count) {
							assert(range && range->count == count && range->slabIdx == s && range->offset == i + 1 - count);
							for (unsigned j = range->offset; j <= i; ++j)
								occupied[s][j] = true;
							live.push_back(*range);
							used += count;
							peak = std::max(peak, used);
							found = true;
							break;
						}
					}
				}
				assert(found == range.has_value());
			}
			assert(pool.UsedElements() == used && pool.PeakUsedElements() == peak);
			assert(pool.AllocatedSlabElements() == pool.SlabCount() * capacity);
		}
		while (!live.empty())
			release(rng() % live.size());
		assert(pool.UsedElements() == 0 && pool.SlabCount() == maxSlabs);
		for (unsigned s = 0; s < maxSlabs; ++s)
			Expect(pool, capacity, s, 0);
		assert(!pool.Allocate(1));
	}
}

int main()
{
	TestLimits();
	TestFree();
	TestFragmentation();
}
