#include "Common/PreExposure.hlsli"
/// By ProfJack/五脚猫, 2024-2-17 UTC
/// ref:
/// https://bruop.github.io/exposure/
/// https://knarkowicz.wordpress.com/2016/01/09/automatic-exposure/

#include "PostProcessing/HistogramAutoExposure/common.hlsli"

#include "Common/Color.hlsli"
#include "Common/HorizonFix.hlsli"

RWStructuredBuffer<uint> RWBufferHistogram : register(u0);
RWStructuredBuffer<float> RWBufferAdaptation : register(u1);

Texture2D<float4> TexColor : register(t0);
Texture2D<float> TexDepth : register(t1);

const static float MinLogLum = -13;
const static float LogLumRange = 31;
const static float RcpLogLumRange = rcp(LogLumRange);
const static uint HistogramBins = 256;
const static uint FirstLuminanceBin = 1;
const static uint LastLuminanceBin = HistogramBins - 1;
const static uint SampleStride = 8;
const static uint HistogramWeightScale = 16;
const static uint SampleWeight = SampleStride * SampleStride * HistogramWeightScale;
const static float LowPercent = 0.10;
const static float HighPercent = 0.90;
const static uint MeteringFlagHasDepth = 1u << 0;
const static uint MeteringFlagReverseZ = 1u << 1;
const static uint MeteringFlagEVAdaptation = 1u << 2;
const static uint MeteringFlagReset = 1u << 3;

// Increased thread count per group for better occupancy
groupshared uint histogramShared[256];

// Optimized hash function using fewer operations
float2 hash2D(float2 p)
{
	float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
	p3 += dot(p3, p3.yzx + 33.33);
	return frac((p3.xx + p3.yz) * p3.zy);
}

// Precompute box bounds to avoid per-pixel calculations
float4 ComputeBoxBounds(float2 dims)
{
	float4 box = float4(.5 - AdaptArea * .5, .5 + AdaptArea * .5);
	return float4(
		dims.x * box.r,
		dims.y * box.g,
		dims.x * box.b,
		dims.y * box.a);
}

[numthreads(32, 32, 1)] void CS_Histogram(uint2 tid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
	uint2 texDims;
	TexColor.GetDimensions(texDims.x, texDims.y);
	uint2 activeDims = (MeterWidth > 0 && MeterHeight > 0) ? min(uint2(MeterWidth, MeterHeight), texDims) : texDims;

	// Initialize shared memory - only need to do this once per group
	if (gidx < 256) {
		histogramShared[gidx] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	uint2 baseCoord = tid * SampleStride;
	bool validSample = !any(baseCoord >= activeDims);

	// Jitter inside each sampled cell to reduce structured aliasing while avoiding edge duplication.
	uint2 jitter = uint2(hash2D(tid) * SampleStride);
	uint2 pxCoord = min(baseCoord + jitter, activeDims - 1);

	// Precompute box bounds
	float4 boxBounds = ComputeBoxBounds(float2(activeDims));

	// Optimized box check using precomputed bounds
	bool inBox = validSample &&
	             (float(pxCoord.x) > boxBounds.x) && (float(pxCoord.x) < boxBounds.z) &&
	             (float(pxCoord.y) > boxBounds.y) && (float(pxCoord.y) < boxBounds.w);

	if (inBox) {
		const bool hasDepth = (MeteringFlags & MeteringFlagHasDepth) != 0u;
		const bool isReverseZ = (MeteringFlags & MeteringFlagReverseZ) != 0u;
		const bool needsSkyCheck = hasDepth && (SkyWeight < 1.0 - 1e-4 || SunExclusionStrength > 1e-4 || HighlightSuppression > 0.0);

		bool isSky = !hasDepth;
		if (needsSkyCheck) {
			uint2 depthDims;
			TexDepth.GetDimensions(depthDims.x, depthDims.y);
			uint2 depthCoord = all(depthDims == texDims) ?
			                       pxCoord :
			                       min(uint2((float2(pxCoord) + 0.5) * (float2(depthDims) / float2(texDims))), max(depthDims, uint2(1, 1)) - 1);
			float rawDepth = TexDepth.Load(int3(int2(depthCoord), 0));
			isSky = isReverseZ ? (rawDepth < HorizonFix::SkyDepthThresholdReversed) : (rawDepth > HorizonFix::SkyDepthThreshold);
		}

		float pixelWeight = 1.0;
		if (hasDepth && isSky) {
			pixelWeight *= saturate(SkyWeight);
		}
		if (SunExclusionStrength > 1e-4 && isSky && pixelWeight > 0.0) {
			float2 screenUV = (float2(pxCoord) + 0.5) / float2(activeDims);
			float2 pixelNDC = float2(screenUV.x * 2.0 - 1.0, 1.0 - screenUV.y * 2.0);
			float3 pixelDir = normalize(float3(pixelNDC * InvProjScale, 1.0));
			float3 sunDir = normalize(float3(SunNDC * InvProjScale, 1.0));
			float cosTheta = dot(pixelDir, sunDir);
			float sunMask = smoothstep(SunOuterCos, SunInnerCos, cosTheta);
			pixelWeight *= saturate(1.0 - SunExclusionStrength * sunMask);
		}

		float effectiveWeight = float(SampleWeight) * pixelWeight;
		if (effectiveWeight > 0.0) {
			float3 color = TexColor[pxCoord].rgb;
			float luma = PreExposure::Decode(Color::RGBToLuminance(color));

			// Optimized bin calculation - avoid unnecessary saturate
			if (luma > 1e-10) {
				float logLum = log2(luma);
				// A fixed scene EV100 knee avoids exposure feedback. Never suppress the sky twice.
				if (hasDepth && !isSky && HighlightSuppression > 0.0) {
					float highlight = smoothstep(HighlightStartEV, HighlightStartEV + 3.0, logLum + 3.0);
					effectiveWeight *= 1.0 - HighlightSuppression * highlight;
				}
				float histogramPos = saturate((logLum - MinLogLum) * RcpLogLumRange);
				float fBin = FirstLuminanceBin + histogramPos * (LastLuminanceBin - FirstLuminanceBin);
				uint bin0 = min((uint)fBin, LastLuminanceBin);
				uint bin1 = min(bin0 + 1, LastLuminanceBin);
				float weight1 = frac(fBin);
				float weight0 = 1.0 - weight1;

				uint w0 = (uint)(weight0 * effectiveWeight + 0.5);
				uint w1 = (uint)(weight1 * effectiveWeight + 0.5);
				if (w0 > 0)
					InterlockedAdd(histogramShared[bin0], w0);
				if (w1 > 0)
					InterlockedAdd(histogramShared[bin1], w1);
			}
		}
	}

	GroupMemoryBarrierWithGroupSync();

	// Save to texture - only need to do this once per group
	if (gidx < 256) {
		InterlockedAdd(RWBufferHistogram[gidx], histogramShared[gidx]);
	}
};

[numthreads(256, 1, 1)] void CS_Average(uint gidx : SV_GroupIndex) {
	if (gidx == 0) {
		float totalWeight = 0.0;
		[loop] for (uint i = FirstLuminanceBin; i < HistogramBins; ++i)
		{
			totalWeight += (float)RWBufferHistogram[i];
		}

		bool reset = (MeteringFlags & MeteringFlagReset) != 0u;
		float previous = reset ? 0.18 : max(1e-5, RWBufferAdaptation[0]);
		float avgLum = previous;
		if (totalWeight > 0.0) {
			float lowCut = totalWeight * LowPercent;
			float highCut = totalWeight * HighPercent;
			float weightedLogLum = 0.0;
			float keptWeight = 0.0;

			[loop] for (uint bin = FirstLuminanceBin; bin < HistogramBins; ++bin)
			{
				float binWeight = (float)RWBufferHistogram[bin];

				float lowDiscard = min(binWeight, lowCut);
				binWeight -= lowDiscard;
				lowCut -= lowDiscard;
				highCut = max(highCut - lowDiscard, 0.0);

				binWeight = min(binWeight, max(highCut, 0.0));
				highCut -= binWeight;

				float histogramPos = ((float)bin - FirstLuminanceBin) / (LastLuminanceBin - FirstLuminanceBin);
				float logLum = histogramPos * LogLumRange + MinLogLum;
				weightedLogLum += logLum * binWeight;
				keptWeight += binWeight;
			}

			if (keptWeight > 0.0)
				avgLum = exp2(weightedLogLum / keptWeight);
		}

		[loop] for (uint clearBin = 0; clearBin < HistogramBins; ++clearBin)
		{
			RWBufferHistogram[clearBin] = 0;
		}

		float adaptedLum = avgLum;
		if (!reset && avgLum != previous) {
			if ((MeteringFlags & MeteringFlagEVAdaptation) != 0u) {
				float response = avgLum < previous ? DarkAdaptLerp : AdaptLerp;
				adaptedLum = response > 0.0 ? exp2(lerp(log2(previous), log2(avgLum), response)) : previous;
			} else {
				adaptedLum = lerp(previous, avgLum, AdaptLerp);
			}
		}
		RWBufferAdaptation[0] = adaptedLum;
		RWBufferAdaptation[1] = avgLum;
	}
}
