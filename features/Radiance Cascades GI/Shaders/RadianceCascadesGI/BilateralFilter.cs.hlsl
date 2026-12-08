// Light-Touch Edge-Preserving 3x3 Joint Bilateral Filter Pass (DX11 SM 5.0).
//
// Smooths subtle spatial probe quantization across flat surfaces while stopping strictly on
// depth silhouettes and normal creases, preserving zero temporal lag.

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<unorm float> SrcAoTexture : register(t2);
Texture2D<float4> SrcIlYTexture : register(t3);
Texture2D<float2> SrcIlCoCgTexture : register(t4);
Texture2D<float4> SrcSpecularTexture : register(t5);

RWTexture2D<unorm float> OutAo : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);

static const float kKernelWeights[3] = { 0.25, 0.5, 0.25 };

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 activeDim = uint2(FrameDim);
	if (any(dtid >= activeDim))
		return;

	const float centerStdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(dtid, 0)).x);
	if (centerStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}

	const float centerLinZ = RadianceCascades::StandardDepthToLinear(centerStdZ);
	const float3 centerNormal = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(dtid, 0)).xy);
	const int2 maxCoord = max(int2(activeDim) - 1, int2(0, 0));

	// Stride of 2 pixels bridges small probe-grid cells cleanly without over-blurring contact crevices.
	const int stepPx = (BaseProbeSpacing >= 8u) ? 2 : 1;

	float aoSum = 0.0;
	float4 ilYSum = 0.0;
	float2 ilCoCgSum = 0.0;
	float4 specSum = 0.0;
	float weightSum = 0.0;

	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			const int2 tapCoord = clamp(int2(dtid) + int2(ox, oy) * stepPx, int2(0, 0), maxCoord);
			const float tapStdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(tapCoord, 0)).x);
			if (tapStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
				continue;

			const float tapLinZ = RadianceCascades::StandardDepthToLinear(tapStdZ);
			const float3 tapNormal = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(tapCoord, 0)).xy);

			const float spatialW = kKernelWeights[ox + 1] * kKernelWeights[oy + 1];
			const float relDepth = abs(centerLinZ - tapLinZ) / max(centerLinZ, 1.0);
			const float depthW = exp(-relDepth * BilateralDepthSigma);
			const float normalW = pow(max(dot(centerNormal, tapNormal), 1e-5), BilateralNormalPower);
			const float w = spatialW * depthW * normalW;

			aoSum += SrcAoTexture.Load(int3(tapCoord, 0)).x * w;
			ilYSum += SrcIlYTexture.Load(int3(tapCoord, 0)) * w;
			ilCoCgSum += SrcIlCoCgTexture.Load(int3(tapCoord, 0)) * w;
			if (EnableSpecularGI != 0u)
				specSum += SrcSpecularTexture.Load(int3(tapCoord, 0)) * w;
			weightSum += w;
		}
	}

	if (weightSum <= 1e-5) {
		OutAo[dtid] = SrcAoTexture.Load(int3(dtid, 0)).x;
		OutIlY[dtid] = SrcIlYTexture.Load(int3(dtid, 0));
		OutIlCoCg[dtid] = SrcIlCoCgTexture.Load(int3(dtid, 0));
		OutSpecular[dtid] = (EnableSpecularGI != 0u) ? SrcSpecularTexture.Load(int3(dtid, 0)) : 0.0;
		return;
	}

	const float invW = rcp(weightSum);
	OutAo[dtid] = saturate(RadianceCascades::SanitizeFloat(aoSum * invW));
	OutIlY[dtid] = RadianceCascades::SanitizeFloat4(ilYSum * invW);
	OutIlCoCg[dtid] = RadianceCascades::SanitizeFloat2(ilCoCgSum * invW);
	OutSpecular[dtid] = (EnableSpecularGI != 0u) ? RadianceCascades::SanitizeFloat4(max(specSum * invW, 0.0)) : 0.0;
}
