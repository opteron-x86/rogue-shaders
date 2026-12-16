#pragma once

#include "ShadowSplits.h"

#include <d3d11.h>
#include <winrt/base.h>

/** @brief Render-thread depth reduction and delayed, nonblocking split selection. */
class ShadowSDSM
{
public:
	/** @brief Consume the oldest result and queue one reduction of the current shared pyramid. */
	void Reduce();
	/** @brief Discard stale observations without recycling an outstanding GPU copy. */
	void ResetHistory();
	/** @brief Fit the native orthographic cameras and publish matching receiver intervals. */
	bool Override(RE::BSShadowDirectionalLight* light, const RE::NiCamera* view, float* starts, float* ends, float lambda) const;
	/** @brief Latest linear scene range for the debug panel. */
	ShadowSplits::Range Measured() const { return measured; }

private:
	struct Slot
	{
		winrt::com_ptr<ID3D11Buffer> staging;
		bool pending{}, discard{};
	};
	bool Initialize();
	std::array<Slot, 3> ring{};
	size_t cursor{};
	winrt::com_ptr<ID3D11ComputeShader> shader;
	winrt::com_ptr<ID3D11Buffer> result;
	winrt::com_ptr<ID3D11UnorderedAccessView> output;
	ShadowSplits::History history{};
	ShadowSplits::Range measured{};
	bool failed{};
};
