#pragma once

#include "LutBlend.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <d3d11.h>

namespace LutBlend
{
	struct alignas(16) Slot
	{
		std::array<float, 3> DomainMin{};
		int LutType = -1;
		std::array<float, 3> DomainMax{};
		float Weight = 0.f;

		bool operator==(const Slot&) const = default;
	};
	static_assert(sizeof(Slot) == 32);
	static_assert(offsetof(Slot, Weight) == 28);

	/// Mirrors ExternalLUTCB in LutEval.hlsli for both the bake and standalone passes.
	struct alignas(16) ExternalLUTCB
	{
		std::array<Slot, kMaxSlots> Slots{};
		float Intensity = 0.f;
		int Placement = 0;
		uint32_t EnableHDR = 0u;
		uint32_t Count = 0u;

		bool operator==(const ExternalLUTCB&) const = default;
	};
	static_assert(alignof(ExternalLUTCB) == 16);
	static_assert(sizeof(ExternalLUTCB) == 272);
	static_assert(offsetof(ExternalLUTCB, Intensity) == 256);

	/// Include every slot's domain, weight, type and texture generation in the 64³ bake cache key.
	struct BakeKey
	{
		ExternalLUTCB cb{};
		std::array<uint64_t, kMaxSlots> generations{};

		bool operator==(const BakeKey&) const = default;
	};

	using OverlapViews = std::array<ID3D11ShaderResourceView*, (kMaxSlots - 2) * 2>;

	/// The common one- and two-LUT paths keep their original four SRV slots.
	struct BakeState
	{
		BakeKey key{};
		std::array<ID3D11ShaderResourceView*, 4> srvs{};
		OverlapViews overlap{};

		/** @brief Adds a loaded source to its matching texture register and records its cache generation. */
		void Add(const Slot& slot, ID3D11ShaderResourceView* srv, uint64_t generation)
		{
			if (!srv || slot.LutType < 0 || slot.LutType > 3 || !std::isfinite(slot.Weight) || slot.Weight <= 0.f || key.cb.Count >= kMaxSlots)
				return;
			const auto index = key.cb.Count++;
			key.cb.Slots[index] = slot;
			key.generations[index] = generation;
			if (index < 2)
				srvs[index * 2 + (slot.LutType == 3)] = srv;
			else
				overlap[index - 2 + (slot.LutType == 3 ? kMaxSlots - 2 : 0)] = srv;
		}

		/** @brief Normalizes valid sources and fades missing or unassigned coverage to identity. */
		void Finalize(float intensity, int placement, bool hdrEnabled)
		{
			auto& cb = key.cb;
			float coverage = 0.f;
			for (uint32_t i = 0; i < cb.Count; ++i)
				coverage += cb.Slots[i].Weight;
			cb.Intensity = std::clamp(intensity, 0.f, 1.f) * std::clamp(coverage, 0.f, 1.f);
			if (!std::isfinite(cb.Intensity) || cb.Intensity <= 1e-5f) {
				*this = {};
				return;
			}
			for (uint32_t i = 0; i < cb.Count; ++i)
				cb.Slots[i].Weight /= coverage;
			cb.EnableHDR = hdrEnabled ? 1u : 0u;
			cb.Placement = std::clamp(placement, 0, 1);
		}
	};

	/// Additional SRVs are transient and deliberately skip shared depth at t17.
	class ScopedOverlap
	{
	public:
		/** @brief Binds t24–t35 only for blends using three or more sources. */
		ScopedOverlap(ID3D11DeviceContext* a_context, const BakeState& bake, bool a_compute);
		/** @brief Restores the previous views and releases their saved references. */
		~ScopedOverlap();
		ScopedOverlap(const ScopedOverlap&) = delete;
		ScopedOverlap& operator=(const ScopedOverlap&) = delete;

	private:
		static constexpr UINT kStartSlot = 24;
		ID3D11DeviceContext* context;
		bool compute;
		OverlapViews previous;
	};

	inline ScopedOverlap::ScopedOverlap(ID3D11DeviceContext* a_context, const BakeState& bake, bool a_compute) :
		context(bake.key.cb.Count > 2 ? a_context : nullptr), compute(a_compute)
	{
		if (!context)
			return;
		constexpr auto count = static_cast<UINT>(std::tuple_size_v<OverlapViews>);
		if (compute) {
			context->CSGetShaderResources(kStartSlot, count, previous.data());
			context->CSSetShaderResources(kStartSlot, count, bake.overlap.data());
		} else {
			context->PSGetShaderResources(kStartSlot, count, previous.data());
			context->PSSetShaderResources(kStartSlot, count, bake.overlap.data());
		}
	}

	inline ScopedOverlap::~ScopedOverlap()
	{
		if (!context)
			return;
		constexpr auto count = static_cast<UINT>(std::tuple_size_v<OverlapViews>);
		if (compute)
			context->CSSetShaderResources(kStartSlot, count, previous.data());
		else
			context->PSSetShaderResources(kStartSlot, count, previous.data());
		for (auto* srv : previous)
			if (srv)
				srv->Release();
	}
}
