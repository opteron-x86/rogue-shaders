#pragma once

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <vector>

namespace streamlod::adapter
{
	// The integer addresses are only sort keys. Never retain or dereference a
	// texture from an earlier frame, even if a slot was just reassigned.
	struct StaticDrawKey
	{
		std::uint32_t vertexSlab;
		std::uint32_t indexSlab;
		std::uintptr_t diffuse;
		std::uintptr_t normal;

		auto operator<=>(const StaticDrawKey&) const = default;
	};

	class StaticDrawOrder
	{
		struct Draw
		{
			StaticDrawKey key;
			std::uint32_t slot;

			auto operator<=>(const Draw&) const = default;
		};

	public:
		using Bucket = std::vector<Draw>;

		// Merge only new or changed slots into the previous order. Revalidate
		// every survivor against current buffers, textures and membership.
		template <class Lookup>
		void Sort(std::vector<std::uint32_t>& slots, Bucket& previous, std::size_t capacity, Lookup lookup)
		{
			if (slots.size() <= 2u)
				return;

			if (remaining_.size() < capacity)
				remaining_.resize(capacity);
			for (auto slot : slots)
				++remaining_[slot];

			std::size_t retained = 0;
			for (const Draw& draw : previous) {
				if (draw.slot < capacity && remaining_[draw.slot] && lookup(draw.slot) == draw.key) {
					--remaining_[draw.slot];
					previous[retained++] = draw;
				}
			}
			previous.resize(retained);
			if (retained < slots.size()) {
				added_.clear();
				if (slots.size() - retained > added_.capacity())
					added_.reserve((std::max)(slots.size() - retained, 2 * added_.capacity()));
				for (auto slot : slots) {
					if (remaining_[slot]) {
						--remaining_[slot];
						added_.push_back({ lookup(slot), slot });
					}
				}
				std::sort(added_.begin(), added_.end());
				merged_.clear();
				if (slots.size() > merged_.capacity())
					merged_.reserve((std::max)(slots.size(), 2 * merged_.capacity()));
				std::merge(previous.begin(), previous.end(), added_.begin(), added_.end(), std::back_inserter(merged_));
				previous.swap(merged_);
			}

			for (std::size_t i = 0; i < slots.size(); ++i)
				slots[i] = previous[i].slot;
		}

	private:
		std::vector<std::uint32_t> remaining_;
		Bucket added_;
		Bucket merged_;
	};
}
