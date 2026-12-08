// Depth-aware bilateral upsample and energy-conserving composite of half-res sparse volumetrics onto kMAIN (SM 5.0).

#include "SparseVolumetrics/Common.hlsli"

cbuffer FluidCompositeCB : register(b0)
{
	float4 HalfDimAndFullDim;
	float4 InvHalfDimAndInvFullDim;
	float4 CameraData;
	float4 CompositeParams;  // x: depthSigma, y: strength, z: active, w: pad
};

Texture2D<float4> HalfVolumetricTex : register(t0);
Texture2D<float> HalfDepthTex : register(t1);
Texture2D<float> FullDepthTex : register(t2);

RWTexture2D<float4> MainColorUAV : register(u0);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	uint2 fullDim = uint2(HalfDimAndFullDim.zw);
	if (any(dtid >= fullDim) || CompositeParams.z < 0.5)
		return;

	int2 halfDim = max(int2(HalfDimAndFullDim.xy), int2(1, 1));
	int2 maxHalf = halfDim - 1;

	float fullRawDepth = FullDepthTex.Load(int3(int2(dtid), 0));
	float fullStdDepth = ToStandardDepthSV(fullRawDepth);
	float fullLinZ = (fullStdDepth < 1.0 - 1e-6) ? StandardDepthToLinearSV(fullStdDepth, CameraData) : 5e5;

	float2 halfPos = (float2(dtid) + 0.5) * 0.5 - 0.5;
	int2 baseHalf = int2(floor(halfPos));
	float2 fracHalf = saturate(halfPos - float2(baseHalf));

	float bilW[4] = {
		(1.0 - fracHalf.x) * (1.0 - fracHalf.y),
		fracHalf.x * (1.0 - fracHalf.y),
		(1.0 - fracHalf.x) * fracHalf.y,
		fracHalf.x * fracHalf.y
	};
	int2 offsets[4] = {
		int2(0, 0),
		int2(1, 0),
		int2(0, 1),
		int2(1, 1)
	};

	float depthSigma = max(CompositeParams.x, 1.0);
	float invRelScale = rcp(max(fullLinZ * 0.025, depthSigma));

	float4 volAccum = float4(0.0, 0.0, 0.0, 0.0);
	float weightSum = 0.0;
	float4 nearestVol = float4(0.0, 0.0, 0.0, 1.0);
	float bestDepthDiff = 1e30;

	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		int2 hCoord = clamp(baseHalf + offsets[i], int2(0, 0), maxHalf);
		float hRawDepth = HalfDepthTex.Load(int3(hCoord, 0));
		float hStdDepth = ToStandardDepthSV(hRawDepth);
		float hLinZ = (hStdDepth < 1.0 - 1e-6) ? StandardDepthToLinearSV(hStdDepth, CameraData) : 5e5;

		float4 hVol = SanitizeFloat4(HalfVolumetricTex.Load(int3(hCoord, 0)));
		float diff = abs(fullLinZ - hLinZ);
		if (diff < bestDepthDiff) {
			bestDepthDiff = diff;
			nearestVol = hVol;
		}

		float depthW = exp(-diff * invRelScale);
		float w = bilW[i] * depthW;
		volAccum += hVol * w;
		weightSum += w;
	}

	float4 resolved = (weightSum > 1e-4) ? (volAccum / weightSum) : nearestVol;
	float3 inScatter = max(SanitizeFloat3(resolved.rgb), 0.0);
	float transmittance = saturate(SanitizeFloat(resolved.a));

	float strength = saturate(CompositeParams.y);
	transmittance = lerp(1.0, transmittance, strength);
	inScatter *= strength;

	if (transmittance >= 0.9995 && dot(inScatter, inScatter) <= 1e-9)
		return;

	float4 dst = MainColorUAV[dtid];
	float3 outRgb = max(SanitizeFloat3(dst.rgb), 0.0) * transmittance + inScatter;
	MainColorUAV[dtid] = float4(SanitizeFloat3(outRgb), dst.a);
}
