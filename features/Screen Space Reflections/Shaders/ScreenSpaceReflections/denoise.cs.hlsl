// Lightweight joint bilateral spatial upsample/filter + variance-clipped temporal
// denoiser for Screen Space Reflections. Roughness-gated early-out keeps GPU cost <1 ms.

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "ScreenSpaceReflections/common.hlsli"

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<float4> RawSSRTexture : register(t2);
Texture2D<float4> PrevHistoryTexture : register(t3);
Texture2D<float2> MotionVectorTexture : register(t4);
Texture2D<float> PrevDepthTexture : register(t5);

RWTexture2D<float4> OutHistoryTexture : register(u0);
RWTexture2D<float> OutDepthTexture : register(u1);

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	const uint2 activeScreenSize = max(uint2(FrameDim), uint2(1, 1));
	if (any(DTid.xy >= activeScreenSize))
		return;

	const float rawDepth = DepthTexture[DTid.xy].x;
	const float stdDepth = FrameBuffer::ToStandardDepth(rawDepth);
	if (stdDepth >= 1.0 - 1e-6) {
		OutHistoryTexture[DTid.xy] = 0;
		OutDepthTexture[DTid.xy] = 65000.0;
		return;
	}

	const float centerViewZ = clamp(SharedData::GetScreenDepth(rawDepth), 0.01, 65000.0);
	OutDepthTexture[DTid.xy] = centerViewZ;

	const float3 centerNG = NormalRoughnessTexture[DTid.xy];
	const float3 centerNormal = GBuffer::DecodeNormal(centerNG.xy);
	const float roughness = clamp(1.0 - centerNG.z, 0.02, 1.0);
	const float traceWeight = saturate((MaxTraceRoughness - roughness) * 10.0);

	if (traceWeight <= 0.0) {
		OutHistoryTexture[DTid.xy] = 0;
		return;
	}

	// Edge-stopping 3x3 bilateral spatial filter (and half-res -> full-res upsample when SSR_HALF).
	const float normalExp = lerp(64.0, 8.0, roughness);
	const float depthNorm = max(centerViewZ * 0.025, 1.5);
	const float spatialSigma = max(0.35, SpatialBlurRadius * lerp(0.55, 1.35, roughness));
	const float invTwoSigmaSq = 1.0 / max(2.0 * spatialSigma * spatialSigma, 0.25);

#if defined(SSR_HALF)
	const int2 halfDim = max(int2((activeScreenSize + 1u) >> 1), int2(1, 1));
	const int2 baseCoord = int2(DTid.xy >> 1);
	const int2 subOffset = int2(kSSRBayer2x2[FrameIndex & 3u]);
#else
	const int2 baseCoord = int2(DTid.xy);
#endif
	const int2 maxFullCoord = int2(activeScreenSize) - 1;

	float3 colorSum = 0.0;
	float wSum = 0.0;
	float3 m1 = 0.0;
	float3 m2 = 0.0;
	float mW = 0.0;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
#if defined(SSR_HALF)
			const int2 tapRaw = clamp(baseCoord + int2(dx, dy), int2(0, 0), halfDim - 1);
			const int2 tapFull = min(tapRaw * 2 + subOffset, maxFullCoord);
#else
			const int2 tapFull = clamp(baseCoord + int2(dx, dy), int2(0, 0), maxFullCoord);
			const int2 tapRaw = tapFull;
#endif
			const float4 tapSSR = RawSSRTexture[tapRaw];
			if (tapSSR.a <= 1e-4)
				continue;

			const float tapRawDepth = DepthTexture[tapFull].x;
			const float tapViewZ = clamp(SharedData::GetScreenDepth(tapRawDepth), 0.01, 65000.0);
			const float depthRel = abs(tapViewZ - centerViewZ) / depthNorm;
			const float wDepth = exp2(-depthRel * depthRel);

			const float3 tapNG = NormalRoughnessTexture[tapFull];
			const float3 tapNormal = GBuffer::DecodeNormal(tapNG.xy);
			const float tapRough = clamp(1.0 - tapNG.z, 0.02, 1.0);

			const float wNormal = pow(saturate(dot(centerNormal, tapNormal)), normalExp);
			const float wRough = exp2(-abs(tapRough - roughness) * 20.0);

			const float2 dpx = float2(tapFull - int2(DTid.xy));
			const float wSpatial = exp2(-dot(dpx, dpx) * invTwoSigmaSq);

			const float wGeom = wDepth * wNormal * tapSSR.a;
			const float w = wGeom * wRough * wSpatial;

			colorSum += tapSSR.rgb * w;
			wSum += w;

			m1 += tapSSR.rgb * wGeom;
			m2 += tapSSR.rgb * tapSSR.rgb * wGeom;
			mW += wGeom;
		}
	}

	const bool hasSpatial = wSum > 1e-5;
	float3 finalColor = hasSpatial ? (colorSum / wSum) : 0.0;
	float finalAvail = hasSpatial ? traceWeight : 0.0;

	// Temporal reprojection with depth disocclusion rejection and variance clamping.
	if (ResetHistory == 0 && TemporalBlend > 0.0) {
		const float2 uv = (float2(DTid.xy) + 0.5) * RcpFrameDim;
		const float2 mv = MotionVectorTexture[DTid.xy];
		const float2 prevUV = uv + mv;

		if (all(prevUV >= 0.0) && all(prevUV <= 1.0)) {
			const float2 frameScale = FrameDim * RcpTexDim;
			const float2 prevTexUV = clamp(prevUV * frameScale, 0.5 * RcpTexDim, frameScale - 0.5 * RcpTexDim);

			const float prevViewZ = PrevDepthTexture.SampleLevel(samplerPointClamp, prevTexUV, 0);
			const float depthDiff = abs(prevViewZ - centerViewZ) / max(centerViewZ * 0.05, 2.0);
			const float depthAccept = saturate(1.0 - depthDiff);

			const float4 prevSample = PrevHistoryTexture.SampleLevel(samplerLinearClamp, prevTexUV, 0);
			if (depthAccept > 0.01 && prevSample.a > 0.05 && all(isfinite(prevSample.rgb))) {
				if (hasSpatial) {
					const float3 mean = m1 / max(mW, 1e-5);
					const float3 variance = max(m2 / max(mW, 1e-5) - mean * mean, 0.0);
					const float3 stddev = sqrt(variance);
					const float gamma = lerp(1.0, 1.85, roughness);
					const float3 clampedPrev = clamp(prevSample.rgb, max(mean - gamma * stddev, 0.0), mean + gamma * stddev);

					const float motionPx = length(mv * FrameDim);
					const float motionFactor = saturate(1.0 - motionPx * 0.025);
					const float alpha = saturate(TemporalBlend * depthAccept * lerp(0.5, 1.0, motionFactor));
					finalColor = lerp(finalColor, clampedPrev, alpha);
				} else if (depthAccept > 0.5) {
					// Thin glossy features skipped on this Bayer subpixel frame reuse validated history.
					finalColor = prevSample.rgb;
					finalAvail = min(traceWeight, prevSample.a);
				}
			}
		}
	}

	OutHistoryTexture[DTid.xy] = float4(all(isfinite(finalColor)) ? max(finalColor, 0.0) : 0.0, finalAvail);
}
