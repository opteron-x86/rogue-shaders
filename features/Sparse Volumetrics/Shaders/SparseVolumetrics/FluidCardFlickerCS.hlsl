#include "SparseVolumetrics/FluidCardCommon.hlsli"
#include "SparseVolumetrics/FluidCardSim.hlsli"

Texture2D<float4> Gas : register(t0);
RWStructuredBuffer<float> Emission : register(u0);
groupshared float Power[64];

[numthreads(64, 1, 1)]
void main(uint group : SV_GroupID, uint lane : SV_GroupIndex)
{
	uint2 origin = uint2(Tiles[group].offsetSeedClear.xy);
	float sum = 0.0;
	[loop] for (uint y = 0; y < 64; ++y)
		sum += dot(Blackbody(Gas[origin + uint2(lane, y)].y), float3(0.2126, 0.7152, 0.0722));
	Power[lane] = sum;
	[unroll] for (uint stride = 32; stride; stride >>= 1) {
		GroupMemoryBarrierWithGroupSync();
		if (lane < stride)
			Power[lane] += Power[lane + stride];
	}
	if (lane == 0)
		Emission[(origin.y / 64) * uint(1.0 / (64.0 * Time.z)) + origin.x / 64] = Power[0];
}
