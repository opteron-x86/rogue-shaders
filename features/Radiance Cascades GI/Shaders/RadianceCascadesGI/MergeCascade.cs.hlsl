// Far-to-Near Interval-Preserving Bilinear Cascade Merge Pass (DX11 SM 5.0).
//
// Merges cascade c (near interval) with already-merged cascade c+1 (far interval) using exact
// transmittance composition:
//     L_merged = L_near + T_near * L_far
//     T_merged = T_near * T_far
// Direction-first atlas layout keeps the 2x2 coarse spatial probes contiguous in cache while
// depth-aware bilateral weights prevent foreground/background halo light leaks without
// rejecting omnidirectional probes across curved arches or crossed foliage normals.

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> NearCascadeAtlas : register(t0);
Texture2D<float4> FarCascadeAtlas : register(t1);
Texture2D<float> NearProbeDepth : register(t2);
Texture2D<float> FarProbeDepth : register(t3);

RWTexture2D<float4> OutMergedCascade : register(u0);
#ifdef RCGI_EMPTY_INTERVAL
RWTexture2D<float> OutProbeDepth : register(u1);
#endif

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 atlasExtent = ProbeGridDim * AngularRes;
	if (any(dtid >= atlasExtent))
		return;

	const uint2 dirCoord = dtid / ProbeGridDim;
	const uint2 probeCoord = dtid - dirCoord * ProbeGridDim;
	const uint currSpacing = max(BaseProbeSpacing, 1u) << CascadeIndex;
#ifdef RCGI_EMPTY_INTERVAL
	// A non-terminal world interval without proxy geometry is transparent. Preserve its
	// spatial depth gate and every direction of the terminal sky/cubemap sample.
	const float4 nearSample = float4(0.0, 0.0, 0.0, 1.0);
	const int2 center = RadianceCascades::ComputeProbePixel(probeCoord, currSpacing, int2(FrameDim) - 1);
	const float nearStdZ = FrameBuffer::ToStandardDepth(NearProbeDepth.Load(int3(center, 0)).x);
	if (all(dirCoord == 0u))
		OutProbeDepth[probeCoord] = nearStdZ;
#else
	const float4 nearSample = NearCascadeAtlas.Load(int3(dtid, 0));
	const float nearStdZ = NearProbeDepth.Load(int3(probeCoord, 0)).x;
#endif
	const float nearTrans = saturate(nearSample.a);

	// Fully occluded near interval needs no far-cascade lookup.
	if (nearTrans <= 1e-4) {
		OutMergedCascade[dtid] = float4(RadianceCascades::SanitizeFloat3(nearSample.rgb), 0.0);
		return;
	}

	if (nearStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutMergedCascade[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}
	const float nearLinZ = RadianceCascades::StandardDepthToLinear(nearStdZ);

	// Map cascade c integer-aligned probe center onto continuous cascade c+1 probe coordinates (2x coarser grid).
	const uint farSpacing = currSpacing << 1u;
	const float2 currCenter = float2(probeCoord * currSpacing + (currSpacing >> 1u));
	const float2 farProbeF = (currCenter - float(farSpacing >> 1u)) / float(farSpacing);
	const int2 baseFar = int2(floor(farProbeF));
	const float2 fracFar = saturate(farProbeF - float2(baseFar));
	const int2 maxFarProbe = max(int2(NextProbeGridDim) - 1, int2(0, 0));

	const float bilinearW[4] = {
		(1.0 - fracFar.x) * (1.0 - fracFar.y),
		fracFar.x * (1.0 - fracFar.y),
		(1.0 - fracFar.x) * fracFar.y,
		fracFar.x * fracFar.y
	};
	const int2 offsets[4] = {
		int2(0, 0),
		int2(1, 0),
		int2(0, 1),
		int2(1, 1)
	};

	uint2 farProbes[4];
	float spatialWeights[4];
	float weightSum = 0.0;
	int bestValidIdx = -1;
	float bestRelDiff = 1e6;

	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		int2 fp = clamp(baseFar + offsets[k], int2(0, 0), maxFarProbe);
		farProbes[k] = uint2(fp);

		float farStdZ = FarProbeDepth.Load(int3(fp, 0)).x;
		float depthWeight = 0.0;
		if (farStdZ < 1.0 - RadianceCascades::kSkyDepthEpsilon) {
			float farLinZ = RadianceCascades::StandardDepthToLinear(farStdZ);
			float relDiff = abs(nearLinZ - farLinZ) / max(nearLinZ, 1.0);
			if (relDiff < bestRelDiff) {
				bestRelDiff = relDiff;
				bestValidIdx = int(k);
			}
			depthWeight = exp(-relDiff * BilateralDepthSigma);
		}
		spatialWeights[k] = bilinearW[k] * depthWeight;
		weightSum += spatialWeights[k];
	}

	// If all 4 coarse probes sit on sky or across a large silhouette jump, prefer the closest
	// depth-matched non-sky probe when close in depth, or keep the near interval cleanly so
	// distant background probes never bleed dark halos onto foreground arches or foliage.
	if (weightSum <= 1e-5) {
		if (bestValidIdx >= 0 && bestRelDiff < 0.50) {
			[unroll] for (uint j = 0u; j < 4u; ++j)
			{
				spatialWeights[j] = (int(j) == bestValidIdx) ? 1.0 : 0.0;
			}
			weightSum = 1.0;
		} else {
			OutMergedCascade[dtid] = float4(
				RadianceCascades::SanitizeFloat3(max(nearSample.rgb, 0.0)),
				saturate(RadianceCascades::SanitizeFloat(nearTrans)));
			return;
		}
	}

	const float invWeightSum = rcp(max(weightSum, 1e-5));
	[unroll] for (uint m = 0u; m < 4u; ++m)
	{
		spatialWeights[m] *= invWeightSum;
	}

	float4 farMerged = 0.0;
#ifdef RCGI_REDUCED_INPUT
	const uint2 tileOrigin = dirCoord * NextProbeGridDim;
	[unroll] for (uint p = 0u; p < 4u; ++p)
	{
		if (spatialWeights[p] > 1e-5)
			farMerged += FarCascadeAtlas.Load(int3(tileOrigin + farProbes[p], 0)) * spatialWeights[p];
	}
#else
	// Direct 16-tap reference and fallback if the reduced-input shaders are unavailable.
	const uint2 baseFarDir = dirCoord * 2u;
	[unroll] for (uint dy = 0u; dy < 2u; ++dy)
	{
		[unroll] for (uint dx = 0u; dx < 2u; ++dx)
		{
			uint2 farDir = min(baseFarDir + uint2(dx, dy), NextAngularRes - 1u);
			uint2 tileOrigin = farDir * NextProbeGridDim;

			float4 spatialAccum = 0.0;
			[unroll] for (uint p = 0u; p < 4u; ++p)
			{
				if (spatialWeights[p] > 1e-5) {
					spatialAccum += FarCascadeAtlas.Load(int3(tileOrigin + farProbes[p], 0)) * spatialWeights[p];
				}
			}
			farMerged += spatialAccum * 0.25;
		}
	}

#endif
	const float3 mergedRadiance = nearSample.rgb + nearTrans * farMerged.rgb;
	const float mergedTrans = nearTrans * saturate(farMerged.a);

	OutMergedCascade[dtid] = float4(
		RadianceCascades::SanitizeFloat3(max(mergedRadiance, 0.0)),
		saturate(RadianceCascades::SanitizeFloat(mergedTrans)));
}
