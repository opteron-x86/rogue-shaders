// Interior world intervals are transparent. The terminal environment depends
// only on direction, so integrate the same outermost octahedral bins once for
// each direction at the last screen-space level, independent of probe count.
#include "RadianceCascadesGI/Common.hlsli"
#include "RadianceCascadesGI/InteriorEnvironment.hlsli"

RWStructuredBuffer<float4> OutEnvironment : register(u0);
groupshared float3 sums[64];

[numthreads(8, 8, 1)] void main(uint2 group : SV_GroupID, uint lane : SV_GroupIndex) {
	const uint width = BaseAngularRes << (NearFieldCascades - 1u);
	const uint ratio = 1u << (CascadeCount - NearFieldCascades);
	const uint count = ratio * ratio;
	float3 total = 0.0;
	[loop] for (uint i = lane; i < count; i += 64u)
	{
		const uint2 bin = group * ratio + uint2(i % ratio, i / ratio);
		const float2 uv = (float2(bin) + 0.5) / float(width * ratio);
		total += InteriorEnvironmentRadiance(RadianceCascades::OctDecode(uv));
	}
	sums[lane] = total;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride = 32u; stride > 0u; stride >>= 1u)
	{
		if (lane < stride)
			sums[lane] += sums[lane + stride];
		GroupMemoryBarrierWithGroupSync();
	}
	if (lane == 0u)
		OutEnvironment[group.y * width + group.x] = float4(sums[0] / float(count), 1.0);
}
