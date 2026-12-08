// Far-to-Near Interval-Preserving Bilinear Cascade Merge Pass (DX11 SM 5.0).
//
// Merges cascade c (near interval) with already-merged cascade c+1 (far interval) using exact
// transmittance composition:
//     L_merged = L_near + T_near * L_far
//     T_merged = T_near * T_far
// Direction-first atlas layout keeps the 2x2 coarse spatial probes contiguous in cache while
// depth- and normal-aware bilateral weights prevent foreground/background foliage halo leaks.

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> NearCascadeAtlas : register(t0);
Texture2D<float4> FarCascadeAtlas : register(t1);
Texture2D<float4> NearProbeDepth : register(t2);  // x = Standard-Z depth, yzw = view-space normal
Texture2D<float4> FarProbeDepth : register(t3);   // x = Standard-Z depth, yzw = view-space normal

RWTexture2D<float4> OutMergedCascade : register(u0);

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 atlasExtent = ProbeGridDim * AngularRes;
	if (any(dtid >= atlasExtent))
		return;

	const float4 nearSample = NearCascadeAtlas.Load(int3(dtid, 0));
	const float nearTrans = saturate(nearSample.a);

	// Fully occluded near interval needs no far-cascade lookup.
	if (nearTrans <= 1e-4) {
		OutMergedCascade[dtid] = float4(RadianceCascades::SanitizeFloat3(nearSample.rgb), 0.0);
		return;
	}

	const uint2 dirCoord = dtid / ProbeGridDim;
	const uint2 probeCoord = dtid - dirCoord * ProbeGridDim;

	const float4 nearMeta = NearProbeDepth.Load(int3(probeCoord, 0));
	const float nearStdZ = nearMeta.x;
	if (nearStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutMergedCascade[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}
	const float nearLinZ = RadianceCascades::StandardDepthToLinear(nearStdZ);
	const float3 nearNormalVS = RadianceCascades::SafeNormalize(nearMeta.yzw, float3(0.0, 0.0, -1.0));

	// Map cascade c integer-aligned probe center onto continuous cascade c+1 probe coordinates (2x coarser grid).
	const uint currSpacing = max(BaseProbeSpacing, 1u) << CascadeIndex;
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

		float4 farMeta = FarProbeDepth.Load(int3(fp, 0));
		float farStdZ = farMeta.x;
		float matchWeight = 0.0;
		if (farStdZ < 1.0 - RadianceCascades::kSkyDepthEpsilon) {
			float farLinZ = RadianceCascades::StandardDepthToLinear(farStdZ);
			float relDiff = abs(nearLinZ - farLinZ) / max(nearLinZ, 1.0);
			if (relDiff < bestRelDiff) {
				bestRelDiff = relDiff;
				bestValidIdx = int(k);
			}

			float depthGate = 1.0 - smoothstep(0.20, 0.40, relDiff);
			float depthWeight = exp(-relDiff * BilateralDepthSigma) * depthGate;
			float3 farNormalVS = RadianceCascades::SafeNormalize(farMeta.yzw, float3(0.0, 0.0, -1.0));
			float ndot = dot(nearNormalVS, farNormalVS);
			float ndotPos = saturate(ndot);
			float normalWeight = (ndot > -0.15) ? lerp(0.20, 1.0, ndotPos * ndotPos) : 0.0;
			matchWeight = depthWeight * normalWeight;
		}
		spatialWeights[k] = bilinearW[k] * matchWeight;
		weightSum += spatialWeights[k];
	}

	// If all 4 coarse probes sit across a silhouette jump, prefer the closest depth-matched non-sky probe
	// rather than blending sky or unrelated background occlusion onto foreground foliage.
	if (weightSum <= 1e-5) {
		if (bestValidIdx >= 0 && bestRelDiff < 0.45) {
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				spatialWeights[k] = (int(k) == bestValidIdx) ? 1.0 : 0.0;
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
	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		spatialWeights[k] *= invWeightSum;
	}

	// Average across the 2x2 angular child cones of cascade c+1 corresponding to dirCoord.
	const uint2 baseFarDir = dirCoord * 2u;
	float4 farMerged = 0.0;

	[unroll] for (uint dy = 0u; dy < 2u; ++dy)
	{
		[unroll] for (uint dx = 0u; dx < 2u; ++dx)
		{
			uint2 farDir = min(baseFarDir + uint2(dx, dy), NextAngularRes - 1u);
			uint2 tileOrigin = farDir * NextProbeGridDim;

			float4 spatialAccum = 0.0;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				if (spatialWeights[k] > 1e-5) {
					spatialAccum += FarCascadeAtlas.Load(int3(tileOrigin + farProbes[k], 0)) * spatialWeights[k];
				}
			}
			farMerged += spatialAccum * 0.25;
		}
	}

	const float3 mergedRadiance = nearSample.rgb + nearTrans * farMerged.rgb;
	const float mergedTrans = nearTrans * saturate(farMerged.a);

	OutMergedCascade[dtid] = float4(
		RadianceCascades::SanitizeFloat3(max(mergedRadiance, 0.0)),
		saturate(RadianceCascades::SanitizeFloat(mergedTrans)));
}
