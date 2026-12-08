// Joint Bilateral Spatial Filter + Motion-Vector Variance-Clamped Temporal Stabilization (DX11 SM 5.0).
//
// 1. Applies an optional edge-preserving 3x3 depth- and normal-aware bilateral filter to the single-frame
//    ResolveGI output without bleeding across foliage silhouettes or sharp creases.
// 2. Reprojects the previous frame via Skyrim's motion vectors with depth-aware 2x2 bilinear history fetch
//    and clamps history against the current 3x3 depth/normal neighborhood variance + min/max AABB in
//    YCoCg + AO + L1 SH, eliminating foliage shimmer with zero ghosting on moving cameras.

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<unorm float> SrcAoTexture : register(t2);
Texture2D<float4> SrcIlYTexture : register(t3);
Texture2D<float2> SrcIlCoCgTexture : register(t4);
Texture2D<float4> SrcSpecularTexture : register(t5);
Texture2D<float2> MotionVectorTexture : register(t6);
Texture2D<unorm float> PrevAoTexture : register(t7);
Texture2D<float4> PrevIlYTexture : register(t8);
Texture2D<float2> PrevIlCoCgTexture : register(t9);
Texture2D<float4> PrevSpecularTexture : register(t10);
Texture2D<float> PrevDepthTexture : register(t11);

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
	if (centerLinZ < RadianceCascades::kFirstPersonZ || centerLinZ >= DepthFadeEnd) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}

	const float3 centerNormal = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(dtid, 0)).xy), float3(0.0, 0.0, -1.0));
	const int2 maxCoord = max(int2(activeDim) - 1, int2(0, 0));

	const float centerAo = SrcAoTexture.Load(int3(dtid, 0)).x;
	const float4 centerY = SrcIlYTexture.Load(int3(dtid, 0));
	const float2 centerCoCg = SrcIlCoCgTexture.Load(int3(dtid, 0));
	const float4 centerSpec = (EnableSpecularGI != 0u) ? SrcSpecularTexture.Load(int3(dtid, 0)) : 0.0;

	const float3 centerYCoCg = float3(centerY.x, centerCoCg.x, centerCoCg.y);

	float aoSum = 0.0;
	float4 ilYSum = 0.0;
	float2 ilCoCgSum = 0.0;
	float4 specSum = 0.0;
	float weightSum = 0.0;

	// Depth- and normal-aware 3x3 neighborhood moments + min/max AABB for temporal variance clamping.
	float statWSum = 0.0;
	float aoM1 = 0.0;
	float aoM2 = 0.0;
	float aoMin = centerAo;
	float aoMax = centerAo;

	float3 ycocgM1 = 0.0;
	float3 ycocgM2 = 0.0;
	float3 ycocgMin = centerYCoCg;
	float3 ycocgMax = centerYCoCg;

	float3 shL1M1 = 0.0;
	float3 shL1M2 = 0.0;
	float3 shL1Min = centerY.yzw;
	float3 shL1Max = centerY.yzw;

	float4 specM1 = 0.0;
	float4 specM2 = 0.0;
	float4 specMin = centerSpec;
	float4 specMax = centerSpec;

	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			const int2 tapCoord = clamp(int2(dtid) + int2(ox, oy), int2(0, 0), maxCoord);
			const float tapStdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(tapCoord, 0)).x);
			if (tapStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
				continue;

			const float tapLinZ = RadianceCascades::StandardDepthToLinear(tapStdZ);
			const float3 tapNormal = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(tapCoord, 0)).xy), float3(0.0, 0.0, -1.0));

			const float relDepth = abs(centerLinZ - tapLinZ) / max(centerLinZ, 1.0);
			const float depthGate = 1.0 - smoothstep(0.12, 0.25, relDepth);
			const float depthW = exp(-relDepth * BilateralDepthSigma) * depthGate;
			const float ndot = dot(centerNormal, tapNormal);

			const bool isCenter = (ox == 0 && oy == 0);
			const float normalW = isCenter ? 1.0 : ((ndot > 0.0) ? pow(max(ndot, 1e-5), BilateralNormalPower) : 0.0);
			const float spatialW = kKernelWeights[ox + 1] * kKernelWeights[oy + 1];
			const float bilatW = spatialW * (isCenter ? 1.0 : (depthW * normalW));

			// Softer normal weighting for variance envelope lets crossed foliage blades at the same depth
			// define a stable local AABB while still strictly rejecting sky/background depth jumps.
			const float statNormalW = isCenter ? 1.0 : ((ndot > -0.10) ? lerp(0.25, 1.0, saturate(ndot)) : 0.0);
			const float statW = isCenter ? 1.0 : (depthW * statNormalW);

			if (bilatW <= 1e-5 && statW <= 0.05)
				continue;

			const float tapAo = isCenter ? centerAo : SrcAoTexture.Load(int3(tapCoord, 0)).x;
			const float4 tapY = isCenter ? centerY : SrcIlYTexture.Load(int3(tapCoord, 0));
			const float2 tapCoCg = isCenter ? centerCoCg : SrcIlCoCgTexture.Load(int3(tapCoord, 0));
			const float4 tapSpec = (EnableSpecularGI != 0u) ? (isCenter ? centerSpec : SrcSpecularTexture.Load(int3(tapCoord, 0))) : 0.0;

			if (bilatW > 1e-5) {
				aoSum += tapAo * bilatW;
				ilYSum += tapY * bilatW;
				ilCoCgSum += tapCoCg * bilatW;
				if (EnableSpecularGI != 0u)
					specSum += tapSpec * bilatW;
				weightSum += bilatW;
			}

			if (statW > 0.05) {
				const float3 tapYCoCg = float3(tapY.x, tapCoCg.x, tapCoCg.y);
				statWSum += statW;

				aoM1 += tapAo * statW;
				aoM2 += (tapAo * tapAo) * statW;
				aoMin = min(aoMin, tapAo);
				aoMax = max(aoMax, tapAo);

				ycocgM1 += tapYCoCg * statW;
				ycocgM2 += (tapYCoCg * tapYCoCg) * statW;
				ycocgMin = min(ycocgMin, tapYCoCg);
				ycocgMax = max(ycocgMax, tapYCoCg);

				shL1M1 += tapY.yzw * statW;
				shL1M2 += (tapY.yzw * tapY.yzw) * statW;
				shL1Min = min(shL1Min, tapY.yzw);
				shL1Max = max(shL1Max, tapY.yzw);

				if (EnableSpecularGI != 0u) {
					specM1 += tapSpec * statW;
					specM2 += (tapSpec * tapSpec) * statW;
					specMin = min(specMin, tapSpec);
					specMax = max(specMax, tapSpec);
				}
			}
		}
	}

	float currAo = centerAo;
	float4 currY = centerY;
	float2 currCoCg = centerCoCg;
	float4 currSpec = centerSpec;

	if (EnableBilateralFilter != 0u && weightSum > 1e-5) {
		const float invW = rcp(weightSum);
		currAo = aoSum * invW;
		currY = ilYSum * invW;
		currCoCg = ilCoCgSum * invW;
		currSpec = (EnableSpecularGI != 0u) ? max(specSum * invW, 0.0) : 0.0;
	}

	// Motion-vector reprojected temporal stabilization with depth-aware 2x2 gather and variance AABB clamping.
	[branch] if (TemporalBlend > 1e-3 && ResetHistory == 0u)
	{
		const float2 viewportUV = (float2(dtid) + 0.5) * RcpFrameDim;
		const float2 rawMotionVec = MotionVectorTexture.Load(int3(dtid, 0)).xy;
		const float2 motionVec = RadianceCascades::SanitizeFloat2(rawMotionVec);
		const float2 prevUV = viewportUV + motionVec;

		if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
			const float2 prevPxF = prevUV * FrameDim - 0.5;
			const int2 prevBase = int2(floor(prevPxF));
			const float2 prevFrac = saturate(prevPxF - float2(prevBase));

			const float histBilinW[4] = {
				(1.0 - prevFrac.x) * (1.0 - prevFrac.y),
				prevFrac.x * (1.0 - prevFrac.y),
				(1.0 - prevFrac.x) * prevFrac.y,
				prevFrac.x * prevFrac.y
			};
			const int2 histOffsets[4] = {
				int2(0, 0),
				int2(1, 0),
				int2(0, 1),
				int2(1, 1)
			};

			float prevAoSum = 0.0;
			float4 prevYSum = 0.0;
			float2 prevCoCgSum = 0.0;
			float4 prevSpecSum = 0.0;
			float histWSum = 0.0;

			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				const int2 tapPx = clamp(prevBase + histOffsets[k], int2(0, 0), maxCoord);
				const float prevLinZ = PrevDepthTexture.Load(int3(tapPx, 0)).x;
				if (!isfinite(prevLinZ) || prevLinZ <= RadianceCascades::kFirstPersonZ)
					continue;

				const float relDepthDiff = abs(centerLinZ - prevLinZ) / max(centerLinZ, 1.0);
				const float depthAccept = 1.0 - smoothstep(0.03, 0.10, relDepthDiff);
				const float hw = histBilinW[k] * depthAccept;
				if (hw > 1e-4) {
					prevAoSum += PrevAoTexture.Load(int3(tapPx, 0)).x * hw;
					prevYSum += PrevIlYTexture.Load(int3(tapPx, 0)) * hw;
					prevCoCgSum += PrevIlCoCgTexture.Load(int3(tapPx, 0)) * hw;
					if (EnableSpecularGI != 0u)
						prevSpecSum += PrevSpecularTexture.Load(int3(tapPx, 0)) * hw;
					histWSum += hw;
				}
			}

			if (histWSum > 1e-3) {
				const float invHistW = rcp(histWSum);
				const float prevAo = prevAoSum * invHistW;
				const float4 prevY = prevYSum * invHistW;
				const float2 prevCoCg = prevCoCgSum * invHistW;
				const float4 prevSpec = (EnableSpecularGI != 0u) ? (prevSpecSum * invHistW) : 0.0;

				const float invStatW = rcp(max(statWSum, 1e-5));
				const float aoMean = aoM1 * invStatW;
				const float aoStd = sqrt(max(aoM2 * invStatW - aoMean * aoMean, 0.0));

				const float3 ycocgMean = ycocgM1 * invStatW;
				const float3 ycocgStd = sqrt(max(ycocgM2 * invStatW - ycocgMean * ycocgMean, 0.0));

				const float3 shL1Mean = shL1M1 * invStatW;
				const float3 shL1Std = sqrt(max(shL1M2 * invStatW - shL1Mean * shL1Mean, 0.0));

				const float motionPx = length(motionVec * FrameDim);
				const float motionStillness = saturate(1.0 - motionPx * 0.25);
				const float histConfidence = saturate(histWSum);
				const float gamma = lerp(1.15, 1.50, motionStillness);

				// Small motion-gated slack allows isolated 1-pixel pine needles/grass tips to stabilize
				// when stationary while tightening strictly to the local variance box during camera motion.
				const float slackScale = motionStillness * histConfidence;
				const float aoSlack = 0.10 * slackScale;
				const float ySlack = max(ycocgMean.x * 0.12, 0.015) * slackScale;
				const float cSlack = max(ycocgMean.x * 0.08, 0.010) * slackScale;
				const float shL1Slack = max(ycocgMean.x * 0.15, 0.015) * slackScale;

				float aoLo = saturate(max(aoMin, aoMean - gamma * aoStd) - aoSlack);
				float aoHi = saturate(min(aoMax, aoMean + gamma * aoStd) + aoSlack);
				if (aoLo > aoHi) {
					aoLo = saturate(aoMean - aoSlack);
					aoHi = saturate(aoMean + aoSlack);
				}
				const float clampedPrevAo = clamp(prevAo, aoLo, aoHi);

				const float3 ycocgSlackVec = float3(ySlack, cSlack, cSlack);
				float3 ycocgLo = max(ycocgMin, ycocgMean - gamma * ycocgStd) - ycocgSlackVec;
				float3 ycocgHi = min(ycocgMax, ycocgMean + gamma * ycocgStd) + ycocgSlackVec;
				ycocgLo.x = max(ycocgLo.x, 0.0);
				ycocgHi = max(ycocgHi, ycocgLo);
				const float3 prevYCoCg = float3(prevY.x, prevCoCg.x, prevCoCg.y);
				const float3 clampedPrevYCoCg = clamp(prevYCoCg, ycocgLo, ycocgHi);

				float3 shL1Lo = max(shL1Min, shL1Mean - gamma * shL1Std) - shL1Slack;
				float3 shL1Hi = min(shL1Max, shL1Mean + gamma * shL1Std) + shL1Slack;
				shL1Hi = max(shL1Hi, shL1Lo);
				const float3 clampedPrevShL1 = clamp(prevY.yzw, shL1Lo, shL1Hi);

				const float motionConfidence = lerp(0.50, 1.0, saturate(1.0 - motionPx * 0.04));
				const float alpha = saturate(TemporalBlend * histConfidence * motionConfidence);

				currAo = lerp(currAo, clampedPrevAo, alpha);
				currY = lerp(currY, float4(clampedPrevYCoCg.x, clampedPrevShL1), alpha);
				currCoCg = lerp(currCoCg, clampedPrevYCoCg.yz, alpha);

				if (EnableSpecularGI != 0u) {
					const float4 specMean = specM1 * invStatW;
					const float4 specStd = sqrt(max(specM2 * invStatW - specMean * specMean, 0.0));
					const float4 specSlack = float4(max(specMean.rgb * 0.15, 0.01), 0.08) * slackScale;
					float4 specLo = max(max(specMin, specMean - gamma * specStd) - specSlack, 0.0);
					float4 specHi = max(min(specMax, specMean + gamma * specStd) + specSlack, specLo);
					const float4 clampedPrevSpec = clamp(prevSpec, specLo, specHi);
					currSpec = lerp(currSpec, clampedPrevSpec, alpha);
				}
			}
		}
	}

	const float3 centerNormalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(centerNormal, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	RadianceCascades::EnforceL1SHRealizability(currY, currCoCg, centerNormalWS);

	OutAo[dtid] = saturate(RadianceCascades::SanitizeFloat(currAo));
	OutIlY[dtid] = RadianceCascades::SanitizeFloat4(currY);
	OutIlCoCg[dtid] = RadianceCascades::SanitizeFloat2(currCoCg);
	OutSpecular[dtid] = (EnableSpecularGI != 0u) ? RadianceCascades::SanitizeFloat4(float4(max(currSpec.rgb, 0.0), saturate(currSpec.a))) : 0.0;
}
