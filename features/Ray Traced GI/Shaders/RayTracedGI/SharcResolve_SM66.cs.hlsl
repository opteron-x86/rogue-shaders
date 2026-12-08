// Pass 1B — SHaRC Spatial Hash Cache Resolve, EMA Accumulation, and Frame-Age Eviction (DX12 SM 6.6).
//
// Runs over all 1,048,576 SHaRC hash entries after SharcUpdate_SM66 and RestirDI_SM66:
//   - Blends newly accumulated fixed-point radiance from SharcAccum into persistent FP16 SharcResolved
//   - Clears SharcAccum for the next frame
//   - Evicts stale entries older than SharcMaxAgeFrames (or all entries on ResetSharc)
//   - Uses SM 6.6 WaveActiveCountBits to tally live occupancy/updated/evicted telemetry with minimal atomics

#include "RayTracedGI_SM66.hlsli"

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint slot = dtid.x;
	if (slot >= SharcHashCapacity)
		return;

	const bool resetAll = ((Flags & kFlagResetSharc) != 0u) || (SharcEnabled == 0u);
	if (resetAll) {
		SharcKeys[slot] = uint2(0u, 0u);
		SharcAccum[slot] = uint4(0u, 0u, 0u, 0u);
		SharcResolved[slot] = uint2(0u, 0u);
		return;
	}

	const uint2 key = SharcKeys[slot];
	const uint4 accum = SharcAccum[slot];

	// Always clear transient accumulation slot for next frame
	if (accum.w != 0u || accum.x != 0u || accum.y != 0u || accum.z != 0u) {
		SharcAccum[slot] = uint4(0u, 0u, 0u, 0u);
	}

	bool isOccupied = (key.x != 0u);
	bool wasUpdated = false;
	bool wasEvicted = false;

	if (isOccupied) {
		uint2 resolved = SharcResolved[slot];
		float3 prevRad = float3(
			f16tof32(resolved.x & 0xFFFFu),
			f16tof32((resolved.x >> 16u) & 0xFFFFu),
			f16tof32(resolved.y & 0xFFFFu));
		prevRad = max(SanitizeFloat3(prevRad), 0.0);

		uint prevSamples = (resolved.y >> 16u) & 0xFFu;
		uint age = (resolved.y >> 24u) & 0xFFu;

		if (accum.w > 0u) {
			float invN = rcp(float(accum.w));
			float3 newRad = float3(accum.xyz) * (kSharcInvFixedScale * invN);
			newRad = CompressRadiance(newRad);

			// Exponential moving average capped by SharcAccumulation for responsive dynamic lighting
			float maxHistory = clamp(SharcAccumulation, 2.0, 200.0);
			float effPrev = min(float(prevSamples), maxHistory);
			float alpha = float(accum.w) / max(effPrev + float(accum.w), 1.0);
			alpha = clamp(alpha, rcp(maxHistory + 1.0), 1.0);

			float3 blended = (prevSamples > 0u) ? lerp(prevRad, newRad, alpha) : newRad;
			blended = CompressRadiance(blended);

			uint nextSamples = min(prevSamples + min(accum.w, 16u), uint(maxHistory));
			nextSamples = max(nextSamples, 1u);

			uint packRG = (f32tof16(blended.r) & 0xFFFFu) | ((f32tof16(blended.g) & 0xFFFFu) << 16u);
			uint packB = (f32tof16(blended.b) & 0xFFFFu) | ((nextSamples & 0xFFu) << 16u);  // age = 0
			SharcResolved[slot] = uint2(packRG, packB);
			wasUpdated = true;
		} else {
			age = min(age + 1u, 255u);
			uint maxAge = clamp(SharcMaxAgeFrames, 4u, 250u);
			if (age > maxAge) {
				SharcKeys[slot] = uint2(0u, 0u);
				SharcResolved[slot] = uint2(0u, 0u);
				isOccupied = false;
				wasEvicted = true;
			} else {
				uint packB = (resolved.y & 0x00FFFFFFu) | ((age & 0xFFu) << 24u);
				SharcResolved[slot] = uint2(resolved.x, packB);
			}
		}
	}

	// Wave-aggregated atomic counters for live Debug occupancy diagnostics
	const uint waveOccupied = WaveActiveCountBits(isOccupied);
	const uint waveUpdated = WaveActiveCountBits(wasUpdated);
	const uint waveEvicted = WaveActiveCountBits(wasEvicted);
	if (WaveIsFirstLane()) {
		if (waveOccupied > 0u)
			InterlockedAdd(SharcStats[0], waveOccupied);
		if (waveUpdated > 0u)
			InterlockedAdd(SharcStats[1], waveUpdated);
		if (waveEvicted > 0u)
			InterlockedAdd(SharcStats[2], waveEvicted);
	}
}
