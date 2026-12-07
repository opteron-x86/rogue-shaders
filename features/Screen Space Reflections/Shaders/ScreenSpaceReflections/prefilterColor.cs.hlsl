#include "Common/ColorManagement.hlsli"
#include "ScreenSpaceReflections/common.hlsli"

Texture2D<float4> ScreenColorTexture : register(t0);

RWTexture2D<float3> OutColor0 : register(u0);
RWTexture2D<float3> OutColor1 : register(u1);
RWTexture2D<float3> OutColor2 : register(u2);
RWTexture2D<float3> OutColor3 : register(u3);
RWTexture2D<float3> OutColor4 : register(u4);

groupshared float3 g_color[16][16];

float3 LoadLinearColor(int2 coord)
{
	coord = clamp(coord, 0, int2(FrameDim) - 1);
	return ColorManagement::SceneToLinear(PreExposure::Decode(ScreenColorTexture[coord].rgb));
}

float3 ReduceQuad(uint2 tid, uint offset)
{
	return 0.25 * (g_color[tid.x][tid.y] + g_color[tid.x + offset][tid.y] + g_color[tid.x][tid.y + offset] + g_color[tid.x + offset][tid.y + offset]);
}

[numthreads(16, 16, 1)] void main(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID) {
	const int2 src = int2(dtid) * 2;
	float3 color = 0.25 * (LoadLinearColor(src) + LoadLinearColor(src + int2(1, 0)) + LoadLinearColor(src + int2(0, 1)) + LoadLinearColor(src + int2(1, 1)));
	OutColor0[dtid] = color;
	g_color[gtid.x][gtid.y] = color;
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 1u) == 0))
	{
		color = ReduceQuad(gtid, 1);
		OutColor1[dtid >> 1] = color;
		g_color[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 3u) == 0))
	{
		color = ReduceQuad(gtid, 2);
		OutColor2[dtid >> 2] = color;
		g_color[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 7u) == 0))
	{
		color = ReduceQuad(gtid, 4);
		OutColor3[dtid >> 3] = color;
		g_color[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 15u) == 0))
		OutColor4[dtid >> 4] = ReduceQuad(gtid, 8);
}
