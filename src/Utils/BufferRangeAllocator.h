#pragma once

#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <utility>

namespace Util
{
	/** @brief Best-fit allocator for element ranges of one shared GPU buffer. */
	class BufferRangeAllocator
	{
	public:
		/** @brief Returns the offset of the smallest free range that fits `count` elements, or UINT32_MAX when none fits. */
		uint32_t Allocate(uint32_t count)
		{
			const auto fit = rangesBySize.lower_bound({ count, 0 });
			if (fit == rangesBySize.end())
				return UINT32_MAX;

			const auto [available, offset] = *fit;
			Erase(freeRanges.find(offset));
			if (available > count)
				Insert(offset + count, available - count);
			return offset;
		}

		/** @brief Grows the range at `offset` to `newCount` in place when the elements after it are free. */
		bool TryExtend(uint32_t offset, uint32_t count, uint32_t newCount)
		{
			const auto next = freeRanges.find(offset + count);
			if (next == freeRanges.end() || next->second < newCount - count)
				return false;
			const uint32_t remaining = next->second - (newCount - count);
			Erase(next);
			if (remaining)
				Insert(offset + newCount, remaining);
			return true;
		}

		/** @brief Returns a range to the free list, merging it with free neighbours. */
		void Free(uint32_t offset, uint32_t count)
		{
			if (!count)
				return;

			auto next = freeRanges.lower_bound(offset);
			if (next != freeRanges.begin()) {
				if (const auto previous = std::prev(next); previous->first + previous->second == offset) {
					offset = previous->first;
					count += previous->second;
					Erase(previous);
				}
			}

			if (next != freeRanges.end() && offset + count == next->first) {
				count += next->second;
				Erase(next);
			}
			Insert(offset, count);
		}

		/** @brief Adds the elements between the current and new capacity as free space. */
		void Grow(uint32_t newCapacity)
		{
			if (newCapacity <= capacity)
				return;
			const uint32_t previous = std::exchange(capacity, newCapacity);
			Free(previous, newCapacity - previous);
		}

		uint32_t Capacity() const { return capacity; }

	private:
		void Insert(uint32_t offset, uint32_t count)
		{
			freeRanges.emplace(offset, count);
			rangesBySize.emplace(count, offset);
		}

		void Erase(std::map<uint32_t, uint32_t>::iterator range)
		{
			rangesBySize.erase({ range->second, range->first });
			freeRanges.erase(range);
		}

		std::map<uint32_t, uint32_t> freeRanges;               // Offset to element count.
		std::set<std::pair<uint32_t, uint32_t>> rangesBySize;  // Element count and offset, so allocation stays logarithmic.
		uint32_t capacity = 0;
	};
}
