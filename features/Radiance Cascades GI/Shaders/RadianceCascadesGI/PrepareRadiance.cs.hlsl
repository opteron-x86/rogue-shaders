// Builds a 5-mip half-resolution linear surface radiance pyramid from kMAIN, masking sky pixels
// so the sun disc and sky gradient cannot bleed into near-field screen-space bounce samples.

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);

RWTexture2D<float3> OutRadianceMip0 : register(u0);
RWTexture2D<float3> OutRadianceMip1 : register(u1);
RWTexture2D<float3> OutRadianceMip2 : register(u2);
RWTexture2D<float3> OutRadianceMip3 : register(u3);
RWTexture2D<float3> OutRadianceMip4 : register(u4);
RWTexture2D<float> OutDepthCopy : register(u5);  // Optional R32_FLOAT native depth copy for DX12 SM 6.6 interop

groupshared float3 gsRadiance[16][16];

float3 LoadLinearSurfaceRadiance(int2 fullCoord, int2 maxCoord)
{
	int2 clamped = clamp(fullCoord, int2(0, 0), maxCoord);
	float rawDepth = DepthTexture.Load(int3(clamped, 0)).x;
	if (ActiveBackendMode != 0u && all(fullCoord <= maxCoord)) {
		OutDepthCopy[fullCoord] = rawDepth;
	}
	float stdDepth = FrameBuffer::ToStandardDepth(rawDepth);
	if (stdDepth >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
		return 0.0;

	float3 decoded = PreExposure::Decode(MainColorTexture.Load(int3(clamped, 0)).rgb);
	float3 lin = ColorManagement::SceneToLinear(decoded);
	return RadianceCascades::CompressRadiance(lin);
}

float3 Reduce2x2(uint2 gtid, uint stride)
{
	return 0.25 * (gsRadiance[gtid.x][gtid.y] +
					  gsRadiance[gtid.x + stride][gtid.y] +
					  gsRadiance[gtid.x][gtid.y + stride] +
					  gsRadiance[gtid.x + stride][gtid.y + stride]);
}

[numthreads(16, 16, 1)] void main(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID) {
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 base = int2(dtid) * 2;

	float3 color = 0.25 * (LoadLinearSurfaceRadiance(base + int2(0, 0), maxFull) +
							  LoadLinearSurfaceRadiance(base + int2(1, 0), maxFull) +
							  LoadLinearSurfaceRadiance(base + int2(0, 1), maxFull) +
							  LoadLinearSurfaceRadiance(base + int2(1, 1), maxFull));

	uint2 mip0Dim;
	OutRadianceMip0.GetDimensions(mip0Dim.x, mip0Dim.y);
	if (all(dtid < mip0Dim))
		OutRadianceMip0[dtid] = color;

	gsRadiance[gtid.x][gtid.y] = color;
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 1u) == 0u))
	{
		color = Reduce2x2(gtid, 1u);
		uint2 mip1Dim;
		OutRadianceMip1.GetDimensions(mip1Dim.x, mip1Dim.y);
		uint2 dst = dtid >> 1u;
		if (all(dst < mip1Dim))
			OutRadianceMip1[dst] = color;
		gsRadiance[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 3u) == 0u))
	{
		color = Reduce2x2(gtid, 2u);
		uint2 mip2Dim;
		OutRadianceMip2.GetDimensions(mip2Dim.x, mip2Dim.y);
		uint2 dst = dtid >> 2u;
		if (all(dst < mip2Dim))
			OutRadianceMip2[dst] = color;
		gsRadiance[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 7u) == 0u))
	{
		color = Reduce2x2(gtid, 4u);
		uint2 mip3Dim;
		OutRadianceMip3.GetDimensions(mip3Dim.x, mip3Dim.y);
		uint2 dst = dtid >> 3u;
		if (all(dst < mip3Dim))
			OutRadianceMip3[dst] = color;
		gsRadiance[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 15u) == 0u))
	{
		color = Reduce2x2(gtid, 8u);
		uint2 mip4Dim;
		OutRadianceMip4.GetDimensions(mip4Dim.x, mip4Dim.y);
		uint2 dst = dtid >> 4u;
		if (all(dst < mip4Dim))
			OutRadianceMip4[dst] = color;
	}
}
