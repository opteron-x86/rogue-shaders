// Joint Bilateral Spatial Filter + Motion-Vector Variance-Clamped Temporal Stabilization (DX11 SM 5.0).
//
// 1. Applies an optional edge-preserving 3x3 depth- and normal-aware bilateral filter to the single-frame
//    ResolveGI output without bleeding across foliage silhouettes or sharp creases.
// 2. Reprojects the previous frame via Skyrim's motion vectors with a 2x2 bilinear history fetch whose
//    depth and world normal must agree with the reprojected surface. It clamps
//    history against the current 3x3 depth/normal neighborhood variance + min/max AABB in YCoCg + AO + L1 SH.
// 3. Tracks a per-pixel accumulated frame count (up to MaxHistoryFrames) so stable pixels average many
//    frames of jittered rays while newly revealed pixels restart from the current frame.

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
Texture2D<uint> PrevHistoryTexture : register(t11);

RWTexture2D<unorm float> OutAo : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<uint> OutHistory : register(u4);

static const float kKernelWeights[3] = { 0.25, 0.5, 0.25 };

struct FilterSample
{
	float3 normal;
	float linearDepth;
	float4 ilY;
	float2 coCg;
	float ao;
	float stdDepth;
#ifndef RCGI_DIFFUSE_ONLY
	float4 spec;
#endif
};

FilterSample LoadFilterSample(int2 coord)
{
	FilterSample tap = (FilterSample)0;
	tap.stdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(coord, 0)));
	if (tap.stdDepth < 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		tap.normal = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(coord, 0)).xy), float3(0.0, 0.0, -1.0));
		tap.linearDepth = RadianceCascades::StandardDepthToLinear(tap.stdDepth);
		tap.ilY = SrcIlYTexture.Load(int3(coord, 0));
		tap.coCg = SrcIlCoCgTexture.Load(int3(coord, 0));
		tap.ao = SrcAoTexture.Load(int3(coord, 0));
#ifndef RCGI_DIFFUSE_ONLY
		if (RadianceCascades::GlossyEnabled())
			tap.spec = SrcSpecularTexture.Load(int3(coord, 0));
#endif
	}
	return tap;
}

float4 FilterSpecular(FilterSample tap)
{
#ifdef RCGI_DIFFUSE_ONLY
	return 0.0;
#else
	return tap.spec;
#endif
}

#ifndef RCGI_REFERENCE_FILTER
// Each 8x8 group uses a one-pixel border. Fetch and decode 100 shared
// samples instead of up to 576 overlapping samples for the 3x3 filter.
groupshared FilterSample gsSamples[100];
#endif

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID, uint2 local : SV_GroupThreadID, uint lane : SV_GroupIndex) {
	const uint2 activeDim = uint2(FrameDim);
	const int2 maxCoord = max(int2(activeDim) - 1, int2(0, 0));
#ifndef RCGI_REFERENCE_FILTER
	const int2 origin = int2(dtid - local) - 1;
	[unroll] for (uint index = lane; index < 100; index += 64)
	{
		const int2 coord = origin + int2(index % 10, index / 10);
		gsSamples[index] = LoadFilterSample(clamp(coord, 0, maxCoord));
	}
	// The last partial group must also reach the barrier before returning.
	GroupMemoryBarrierWithGroupSync();
#endif
	if (any(dtid >= activeDim))
		return;

#ifdef RCGI_REFERENCE_FILTER
	const FilterSample center = LoadFilterSample(int2(dtid));
#else
	const int centerIndex = (int(local.y) + 1) * 10 + int(local.x) + 1;
	const FilterSample center = gsSamples[centerIndex];
#endif
	const float centerStdZ = center.stdDepth;
	const float centerLinZ = center.linearDepth;
	if (centerLinZ < RadianceCascades::kFirstPersonZ || centerLinZ >= DepthFadeEnd) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		if (RadianceCascades::GlossyEnabled())
			OutSpecular[dtid] = 0.0;
		OutHistory[dtid] = 0u;
		return;
	}

	const float3 centerNormal = center.normal;
	const float3 centerNormalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(centerNormal, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float centerAo = center.ao;
	const float4 centerY = center.ilY;
	const float2 centerCoCg = center.coCg;
	const float4 centerSpec = FilterSpecular(center);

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
#ifdef RCGI_REFERENCE_FILTER
			const FilterSample tap = LoadFilterSample(clamp(int2(dtid) + int2(ox, oy), 0, maxCoord));
#else
			const FilterSample tap = gsSamples[centerIndex + oy * 10 + ox];
#endif
			if (tap.linearDepth <= 0.0)
				continue;

			const float tapLinZ = tap.linearDepth;
			const float3 tapNormal = tap.normal;
			const float relDepth = abs(centerLinZ - tapLinZ) / max(centerLinZ, 1.0);
			const float depthGate = 1.0 - smoothstep(0.15, 0.30, relDepth);
			const float depthW = exp(-relDepth * BilateralDepthSigma) * depthGate;
			const float ndot = dot(centerNormal, tapNormal);

			const bool isCenter = (ox == 0 && oy == 0);
			const float normalW = isCenter ? 1.0 : ((ndot > 0.0) ? pow(max(ndot, 1e-5), BilateralNormalPower) : 0.0);
			const float spatialW = kKernelWeights[ox + 1] * kKernelWeights[oy + 1];
			const float bilatW = spatialW * (isCenter ? 1.0 : (depthW * normalW));

			// Gentle depth-only neighborhood envelope for temporal AABB clamping preserves crossed grass
			// and pine-needle AO contrast while rejecting true background/sky depth jumps.
			const float statW = isCenter ? 1.0 : depthW;

			if (bilatW <= 1e-5 && statW <= 0.05)
				continue;

			const float tapAo = tap.ao;
			const float4 tapY = tap.ilY;
			const float2 tapCoCg = tap.coCg;
			const float4 tapSpec = FilterSpecular(tap);

			if (bilatW > 1e-5) {
				aoSum += tapAo * bilatW;
				ilYSum += tapY * bilatW;
				ilCoCgSum += tapCoCg * bilatW;
				if (RadianceCascades::GlossyEnabled())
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

				if (RadianceCascades::GlossyEnabled()) {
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
		currSpec = (RadianceCascades::GlossyEnabled()) ? max(specSum * invW, 0.0) : 0.0;
	}

	// Motion-vector reprojected temporal accumulation with depth-aware 2x2 gather and variance AABB clamping.
	float histLen = 1.0;
	[branch] if (TemporalBlend > 1e-3 && ResetHistory == 0u)
	{
		const float2 viewportUV = (float2(dtid) + 0.5) * RcpFrameDim;

		// This pixel's linear depth as last frame's camera saw it: moving the camera along the view axis
		// changes every pixel's depth, so comparing against the current depth would reject valid history.
		const float3 currWS = RadianceCascades::ReconstructWorldPos(viewportUV, centerStdZ);
		const float3 prevRelWS = currWS + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float3 prevClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(prevRelWS, 1.0)).xyw;
		const float predictedPrevLinZ = prevClip.z;
		const float2 rawMotionVec = MotionVectorTexture.Load(int3(dtid, 0)).xy;
		const float2 motionVec = RadianceCascades::SanitizeFloat2(rawMotionVec);
		const float2 prevUV = viewportUV + motionVec;

		if (RadianceCascades::IsFiniteFloat(rawMotionVec.x) && RadianceCascades::IsFiniteFloat(rawMotionVec.y) && all(prevUV >= 0.0) && all(prevUV < 1.0)) {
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
			float prevLenSum = 0.0;
			float histWSum = 0.0;

			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				const int2 tapPx = clamp(prevBase + histOffsets[k], int2(0, 0), maxCoord);
#ifndef RCGI_DIFFUSE_ONLY
				if (histBilinW[k] <= 1e-4)
					continue;
#endif
				const uint packed = PrevHistoryTexture.Load(int3(tapPx, 0));
				const float hw = histBilinW[k] * RadianceCascades::HistoryConfidence(packed, predictedPrevLinZ, centerNormalWS);
#ifdef RCGI_DIFFUSE_ONLY
				// Confidence is in [0, 1], so the final cutoff also rejects
				// tiny bilinear weights. Issue the four diffuse taps together.
				// Keep the early outs when the additional glossy texture is bound.
				[flatten]
#endif
				if (hw > 1e-4) {
					prevAoSum += PrevAoTexture.Load(int3(tapPx, 0)).x * hw;
					prevYSum += PrevIlYTexture.Load(int3(tapPx, 0)) * hw;
					prevCoCgSum += PrevIlCoCgTexture.Load(int3(tapPx, 0)) * hw;
					if (RadianceCascades::GlossyEnabled())
						prevSpecSum += PrevSpecularTexture.Load(int3(tapPx, 0)) * hw;
					prevLenSum += RadianceCascades::HistoryFrames(packed) * hw;
					histWSum += hw;
				}
			}

			if (histWSum > 1e-3) {
				const float invHistW = rcp(histWSum);
				const float prevAo = prevAoSum * invHistW;
				const float4 prevY = prevYSum * invHistW;
				const float2 prevCoCg = prevCoCgSum * invHistW;
				const float4 prevSpec = (RadianceCascades::GlossyEnabled()) ? (prevSpecSum * invHistW) : 0.0;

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
				// Compare the object's motion vector with a fixed point projected by the
				// previous camera. A pan over a wall changes every pixel's velocity,
				// but the wall can still use history after the depth and normal checks.
				const float2 cameraUV = (prevClip.xy / predictedPrevLinZ) * float2(0.5, -0.5) + 0.5;
				const float2 errorPx = (prevUV - cameraUV) * FrameDim;
				const float cameraConfidence = 1.0 - smoothstep(1.5 * 1.5, 3.5 * 3.5, dot(errorPx, errorPx));
				const float gamma = lerp(1.15, 1.50, cameraConfidence);
				const float slackScale = cameraConfidence * histConfidence;
				const float aoSlack = 0.10 * slackScale;
				// A single probe covers more than the 3x3 statistics window. Leave
				// space for different ray samples of the same incident light.
				const float ySlack = max(ycocgMean.x * 0.25, 0.025) * slackScale;
				const float cSlack = max(ycocgMean.x * 0.08, 0.010) * slackScale;
				const float shL1Slack = ySlack;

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

				// History weight 1 - 1/N over N accumulated frames: converges like a running average after a
				// disocclusion, then settles at TemporalBlend once N reaches MaxHistoryFrames.
				// Compare the unclipped incident light with the current local signal. Leave
				// ordinary weather blends alone and shorten history for sudden lighting changes.
				const float signal = max(max(ycocgMean.x, currY.x), 0.05);
				const float residual = max(abs(prevY.x - currY.x) - 2.0 * ycocgStd.x, 0.0);
				const float lightConfidence = 1.0 - smoothstep(0.20, 0.75, residual / signal);
				const float prevLen = prevLenSum * invHistW;
				histLen = clamp(prevLen * histConfidence * lightConfidence + 1.0, 1.0, MaxHistoryFrames);
				const float motionConfidence = 1.0 - min(motionPx * 0.02, 0.50) * (1.0 - cameraConfidence);
				const float alpha = GIStrength > 0.0 ? saturate((1.0 - rcp(histLen)) * motionConfidence) : 0.0;

				// A moving blocker can leave a shadow on an otherwise unchanged wall.
				// Reject large visibility changes separately from changes in incident light.
				const float aoResidual = abs(prevAo - currAo) - 2.0 * aoStd;
				const float aoConfidence = 1.0 - smoothstep(0.20, 0.50, aoResidual);
				const float aoLen = min(prevLen * histConfidence * aoConfidence + 1.0, MaxHistoryFrames);
				currAo = AOPower > 0.0 ? lerp(currAo, clampedPrevAo, (1.0 - rcp(aoLen)) * motionConfidence) : 0.0;
				currY = lerp(currY, float4(clampedPrevYCoCg.x, clampedPrevShL1), alpha);
				currCoCg = lerp(currCoCg, clampedPrevYCoCg.yz, alpha);

				if (RadianceCascades::GlossyEnabled()) {
					const float4 specMean = specM1 * invStatW;
					const float4 specStd = sqrt(max(specM2 * invStatW - specMean * specMean, 0.0));
					const float4 specSlack = float4(max(specMean.rgb * 0.15, 0.01), 0.08) * (motionStillness * slackScale);
					float4 specLo = max(max(specMin, specMean - gamma * specStd) - specSlack, 0.0);
					float4 specHi = max(min(specMax, specMean + gamma * specStd) + specSlack, specLo);
					const float4 clampedPrevSpec = clamp(prevSpec, specLo, specHi);
					currSpec = lerp(currSpec, clampedPrevSpec, alpha);
				}
			}
		}
	}

	RadianceCascades::EnforceL1SHRealizability(currY, currCoCg, centerNormalWS);

	OutAo[dtid] = saturate(RadianceCascades::SanitizeFloat(currAo));
	OutIlY[dtid] = RadianceCascades::SanitizeFloat4(currY);
	OutIlCoCg[dtid] = RadianceCascades::SanitizeFloat2(currCoCg);
	if (RadianceCascades::GlossyEnabled())
		OutSpecular[dtid] = RadianceCascades::SanitizeFloat4(float4(max(currSpec.rgb, 0.0), saturate(currSpec.a)));
	OutHistory[dtid] = RadianceCascades::PackHistory(centerLinZ, centerNormalWS, histLen);
}
