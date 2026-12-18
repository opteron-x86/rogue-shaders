#ifndef __RADIANCE_CASCADES_GI_STEP_JITTER_HLSLI__
#define __RADIANCE_CASCADES_GI_STEP_JITTER_HLSLI__

namespace RadianceCascades
{
	// FXC 10.1 /O3 eliminates the spatial hash in frac(float(u) * (1.0 / 16777216.0) + ...).
	// Advance the golden-ratio phase modulo 2^24 in integers and unpack all 24 bits exactly.
	float StepJitter(uint2 probeCoord, uint2 dirCoord, uint frameIndex)
	{
		uint h = (probeCoord.x * 73856093u) ^ (probeCoord.y * 19349663u) ^
			(dirCoord.x * 83492791u) ^ (dirCoord.y * 2654435761u);
		h = (h ^ (h >> 16u)) * 0x7FEB352Du;
		h = (h ^ (h >> 15u)) * 0x846CA68Bu;
		h = h ^ (h >> 16u);
		const uint phase = (h + (frameIndex & 1023u) * 0x009E377Au) & 0x00FFFFFFu;
		const float mantissa = asfloat(0x3F000000u | (phase & 0x007FFFFFu));
		return mantissa - ((phase & 0x00800000u) == 0u ? 0.5f : 0.0f);
	}
}

#endif  // __RADIANCE_CASCADES_GI_STEP_JITTER_HLSLI__
