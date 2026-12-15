#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#	include "Buffer.h"

#	include <format>
#	include <memory>
#	include <span>
#	include <string>
#	include <type_traits>
#endif

namespace streamlod::adapter
{
	// Slab indices remain stable until Clear. All offsets and limits are in elements.
	class SlabRangeAllocator
	{
	public:
		struct Range
		{
			std::uint32_t slabIdx;
			std::uint32_t offset;
			std::uint32_t count;
		};

		/** Budget whole slabs, including unused space and oversized allocations. */
		explicit SlabRangeAllocator(std::uint32_t slabCapacity, std::uint32_t maxSlabs = UINT32_MAX,
			std::uint64_t maxTotalElements = UINT64_MAX) :
			slabCapacity_(slabCapacity), maxSlabs_(maxSlabs), maxTotalElements_(maxTotalElements)
		{}

		/** First fit by slab and offset. Requests larger than a slab get an exact fit. */
		[[nodiscard]] std::optional<Range> Allocate(std::uint32_t count)
		{
			return Allocate(count, [](std::uint32_t) { return true; });
		}

		/** Commit a new slab only if its backing storage was successfully created. */
		template <class CreateSlab>
		[[nodiscard]] std::optional<Range> Allocate(std::uint32_t count, CreateSlab createSlab)
		{
			if (!count || !slabCapacity_)
				return std::nullopt;

			for (std::uint32_t i = 0; i < slabs_.size(); ++i) {
				auto& slab = slabs_[i];
				for (auto it = slab.free.begin(); it != slab.free.end(); ++it) {
					if (it->count < count)
						continue;
					const auto offset = it->offset;
					slab.live.emplace(offset, count);
					it->offset += count;
					it->count -= count;
					if (!it->count)
						slab.free.erase(it);
					return Record(i, offset, count);
				}
			}

			const auto capacity = std::max(slabCapacity_, count);
			if (slabs_.size() >= maxSlabs_ || capacity > maxTotalElements_ - allocatedSlabElements_)
				return std::nullopt;

			Slab slab;
			slab.live.emplace(0u, count);
			if (capacity > count)
				slab.free.push_back({ count, capacity - count });
			slabs_.push_back(std::move(slab));
			if (!createSlab(capacity)) {
				slabs_.pop_back();
				return std::nullopt;
			}
			allocatedSlabElements_ += capacity;
			return Record(SlabCount() - 1u, 0u, count);
		}

		/** Reject partial, overlapping and duplicate frees. Merge adjacent holes in both directions. */
		bool Free(std::uint32_t slabIdx, std::uint32_t offset, std::uint32_t count)
		{
			if (slabIdx >= slabs_.size() || !count)
				return false;
			auto& slab = slabs_[slabIdx];
			const auto live = slab.live.find(offset);
			if (live == slab.live.end() || live->second != count)
				return false;

			auto& holes = slab.free;
			auto right = std::lower_bound(holes.begin(), holes.end(), offset,
				[](Span span, std::uint32_t start) { return span.offset < start; });
			if (right != holes.begin() && std::prev(right)->End() == offset) {
				auto& left = *std::prev(right);
				left.count += count;
				if (right != holes.end() && left.End() == right->offset) {
					left.count += right->count;
					holes.erase(right);
				}
			} else if (right != holes.end() && offset + count == right->offset) {
				right->offset = offset;
				right->count += count;
			} else {
				holes.insert(right, { offset, count });
			}
			slab.live.erase(live);
			usedElements_ -= count;
			return true;
		}

		/** Release all ranges and reset accounting, retaining configured limits. */
		void Clear()
		{
			slabs_.clear();
			usedElements_ = allocatedSlabElements_ = peakUsedElements_ = 0;
		}

		[[nodiscard]] std::uint32_t SlabCount() const noexcept { return static_cast<std::uint32_t>(slabs_.size()); }
		[[nodiscard]] std::uint64_t UsedElements() const noexcept { return usedElements_; }
		[[nodiscard]] std::uint64_t AllocatedSlabElements() const noexcept { return allocatedSlabElements_; }
		[[nodiscard]] std::uint64_t PeakUsedElements() const noexcept { return peakUsedElements_; }

	private:
		struct Span
		{
			std::uint32_t offset;
			std::uint32_t count;
			std::uint32_t End() const { return offset + count; }
		};

		struct Slab
		{
			std::vector<Span> free;
			std::unordered_map<std::uint32_t, std::uint32_t> live;
		};

		Range Record(std::uint32_t slabIdx, std::uint32_t offset, std::uint32_t count)
		{
			usedElements_ += count;
			peakUsedElements_ = std::max(peakUsedElements_, usedElements_);
			return { slabIdx, offset, count };
		}

		std::vector<Slab> slabs_;
		std::uint32_t slabCapacity_;
		std::uint32_t maxSlabs_;
		std::uint64_t maxTotalElements_;
		std::uint64_t usedElements_ = 0;
		std::uint64_t allocatedSlabElements_ = 0;
		std::uint64_t peakUsedElements_ = 0;
	};

#ifdef _WIN32
	// Render-thread storage for structured vertex pulls or R32_UINT index draws.
	template <class Element>
	class GpuBufferSlabPool
	{
	public:
		/** Set the normal slab size, RenderDoc name prefix and optional VRAM ceiling. */
		GpuBufferSlabPool(std::uint32_t capacity, const char* name, std::uint64_t maxBytes = UINT64_MAX) :
			ranges_(capacity, UINT32_MAX, maxBytes / sizeof(Element)), name_(name)
		{}

		/** Upload an element-aligned region. Output indices change only on success. */
		bool Upload(ID3D11Device* device, ID3D11DeviceContext* ctx, std::span<const Element> data,
			std::uint32_t& slabIdx, std::uint32_t& offset)
		{
			if (!device || !ctx || data.empty() || data.size() > UINT32_MAX / kStride)
				return false;
			const auto range = ranges_.Allocate(static_cast<UINT>(data.size()),
				[this, device](UINT capacity) { return CreateSlab(device, capacity); });
			if (!range)
				return false;

			slabIdx = range->slabIdx;
			offset = range->offset;
			const D3D11_BOX box{ offset * kStride, 0u, 0u, (offset + range->count) * kStride, 1u, 1u };
			ctx->UpdateSubresource(Resource(slabIdx), 0u, &box, data.data(), 0u, 0u);
			return true;
		}

		/** Return a complete uploaded slice for reuse by the next upload. */
		bool Free(std::uint32_t slabIdx, std::uint32_t offset, std::uint32_t count)
		{
			return ranges_.Free(slabIdx, offset, count);
		}

		/** Release all buffers and their allocation records. */
		void Clear()
		{
			buffers_.clear();
			ranges_.Clear();
		}

		[[nodiscard]] std::uint32_t SlabCount() const noexcept { return ranges_.SlabCount(); }
		[[nodiscard]] std::uint64_t UsedBytes() const noexcept { return ranges_.UsedElements() * kStride; }
		[[nodiscard]] ID3D11Buffer* Resource(std::uint32_t idx) const noexcept
		{
			return idx < buffers_.size() ? buffers_[idx]->resource.get() : nullptr;
		}
		[[nodiscard]] ID3D11ShaderResourceView* SRV(std::uint32_t idx) const noexcept
		{
			return idx < buffers_.size() ? buffers_[idx]->srv.get() : nullptr;
		}

	private:
		static constexpr UINT kStride = sizeof(Element);
		static constexpr bool kIndices = std::is_same_v<Element, std::uint32_t>;

		bool CreateSlab(ID3D11Device* device, UINT capacity)
		{
			if (capacity > UINT32_MAX / kStride)
				return false;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = capacity * kStride;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if constexpr (kIndices) {
				desc.BindFlags |= D3D11_BIND_INDEX_BUFFER;
			} else {
				desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				desc.StructureByteStride = kStride;
			}
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = kIndices ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_UNKNOWN;
			view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = capacity;
			try {
				const auto name = std::format("{}[{}]", name_, buffers_.size());
				auto buffer = std::make_unique<Buffer>(desc, nullptr, name.c_str());
				if constexpr (kIndices) {
					// Compaction needs the SRV, but indexed fallback draws need only the buffer.
					if (SUCCEEDED(device->CreateShaderResourceView(buffer->resource.get(), &view, buffer->srv.put())))
						Util::SetResourceName(buffer->srv.get(), "%s SRV", name.c_str());
				} else {
					buffer->CreateSRV(view);
				}
				buffers_.push_back(std::move(buffer));
				return true;
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate {} slab ({} elements)", name_, capacity);
				return false;
			}
		}

		SlabRangeAllocator ranges_;
		const char* name_;
		std::vector<std::unique_ptr<Buffer>> buffers_;
	};
#endif
}
