#pragma once

#include <cstdint>
#include <optional>

/** @brief Render-frame stamp for the TLAS and its matching instance upload slot.
 * Protected by DX12RayTracing's state mutex. Frame zero and UINT32_MAX are valid. */
class TLASFrame
{
public:
	bool Current(uint32_t a_frame) const { return recorded == a_frame; }
	bool Valid() const { return recorded.has_value(); }
	void Publish(uint32_t a_frame) { recorded = a_frame; }
	void Invalidate() { recorded.reset(); }

private:
	std::optional<uint32_t> recorded;
};
