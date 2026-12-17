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
#ifdef RCGI_SEPARATE_AO
Texture2D<float> NearCascadeAo : register(t4);
Texture2D<float> FarCascadeAo : register(t5);
RWTexture2D<unorm float> OutMergedAo : register(u2);
#endif

#if defined(PHYSICAL_SKY)
Texture2D<float4> PhysSkySvLut : register(t16);
#endif

#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvReflectionsTexture : register(t17);
#endif

RWTexture2D<float4> OutMergedCascade : register(u0);
#ifdef RCGI_EMPTY_INTERVAL
RWTexture2D<float> OutProbeDepth : register(u1);
#endif

// Mirrors TraceCascade's exterior sky closure when thin foreground silhouettes
// (tree trunks, twigs, posts) have no non-sky coarse probes in their 4x4 ring.
float3 EvaluateExteriorSkyFallback(uint2 dirCoord)
{
	if (SharedData::InInterior || SharedData::HideSky || SkyRadianceWeight <= 0.0 || GIStrength <= 0.0)
		return 0.0;

	const float2 octUV = (float2(dirCoord) + 0.5) / float(max(AngularRes, 1u));
	const float3 rayDirWS = RadianceCascades::OctDecode(octUV);
	const float upMask = smoothstep(-0.15, 0.15, rayDirWS.z);
	float3 skyColor = 0.0;
#if defined(PHYSICAL_SKY)
	if ((EnablePhysicalSky & RadianceCascades::kPhysicalSkyLutBit) != 0u) {
		skyColor = RadianceCascades::SamplePhysicalSkyLUT(PhysSkySvLut, SamplerSkyWrapLinear, rayDirWS);
	} else
#endif
#if defined(DYNAMIC_CUBEMAPS)
		if (EnableDynamicCubemaps != 0u) {
		skyColor = ColorManagement::SceneToLinear(max(EnvReflectionsTexture.SampleLevel(SamplerLinearClamp, rayDirWS, 3.0), 0.0));
	} else
#endif
	{
		skyColor = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(rayDirWS))));
	}
	const float3 groundBounce = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0))))) * 0.2;
	return RadianceCascades::CompressRadiance(lerp(groundBounce, skyColor, upMask) * (SkyRadianceWeight * GIStrength));
}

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
	const bool opaque = nearSample.a <= 1e-4;
	const float nearTrans = opaque ? 0.0 : saturate(nearSample.a);
#ifdef RCGI_SEPARATE_AO
#	ifdef RCGI_EMPTY_INTERVAL
	const float nearAo = 1.0;
#	else
	const float nearAo = NearCascadeAo.Load(int3(dtid, 0));
#	endif
	// A world continuation can stop light while a coarser screen interval still contributes AO.
	const bool hasFarAo = CascadeIndex + 1u < NearFieldCascades;
	const bool needsFarAo = hasFarAo && nearAo > 1e-4;
#else
	const bool needsFarAo = false;
#endif
	if (opaque && !needsFarAo) {
#ifdef RCGI_SEPARATE_AO
		OutMergedAo[dtid] = nearAo;
#endif
		OutMergedCascade[dtid] = float4(RadianceCascades::SanitizeFloat3(nearSample.rgb), 0.0);
		return;
	}

	if (nearStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutMergedCascade[dtid] = float4(0.0, 0.0, 0.0, 1.0);
#ifdef RCGI_SEPARATE_AO
		OutMergedAo[dtid] = 1.0;
#endif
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

	// If all 4 immediate coarse probes sit on sky or across a large silhouette jump,
	// search the surrounding 4x4 coarse ring before falling back to distant far radiance
	// or open-sky closure so thin tree trunks, foliage, and posts never strobe to black.
	bool useFallbackTransmittance = false;
	float fallbackRelDiff = 1e6;
	[branch] if (weightSum <= 1e-5) {
		uint2 bestCoord = farProbes[0];
		bool foundMatched = false;
		bool foundAny = false;
		uint2 fallbackCoord = farProbes[0];
		float bestScore = 0.0;
		float fallbackDistSq = 1e6;

		if (bestValidIdx >= 0) {
			if (bestRelDiff < 0.50) {
				bestCoord = farProbes[bestValidIdx];
				foundMatched = true;
			} else {
				fallbackCoord = farProbes[bestValidIdx];
				fallbackRelDiff = bestRelDiff;
				float2 d = float2(offsets[bestValidIdx]) - fracFar;
				fallbackDistSq = dot(d, d);
				foundAny = true;
			}
		}

		if (!foundMatched) {
			[unroll] for (int oy = -1; oy <= 2; ++oy)
			{
				[unroll] for (int ox = -1; ox <= 2; ++ox)
				{
					if (ox >= 0 && ox <= 1 && oy >= 0 && oy <= 1)
						continue;

					int2 nc = clamp(baseFar + int2(ox, oy), int2(0, 0), maxFarProbe);
					float nStdZ = FarProbeDepth.Load(int3(nc, 0)).x;
					if (nStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
						continue;

					float nLinZ = RadianceCascades::StandardDepthToLinear(nStdZ);
					float relDiff = abs(nearLinZ - nLinZ) / max(nearLinZ, 1.0);
					float2 d = float2(ox, oy) - fracFar;
					float distSq = dot(d, d);
					if (relDiff < 0.50) {
						float score = exp(-relDiff * 6.0) * rcp(1.0 + 0.5 * distSq);
						if (score > bestScore) {
							bestScore = score;
							bestCoord = uint2(nc);
							foundMatched = true;
						}
					} else if (!foundAny || distSq < fallbackDistSq) {
						fallbackDistSq = distSq;
						fallbackCoord = uint2(nc);
						fallbackRelDiff = relDiff;
						foundAny = true;
					}
				}
			}
		}

		if (foundMatched || foundAny) {
			farProbes[0] = foundMatched ? bestCoord : fallbackCoord;
			spatialWeights[0] = 1.0;
			spatialWeights[1] = 0.0;
			spatialWeights[2] = 0.0;
			spatialWeights[3] = 0.0;
			weightSum = 1.0;
			useFallbackTransmittance = !foundMatched;
		} else {
			const float3 skyFallback = EvaluateExteriorSkyFallback(dirCoord);
			OutMergedCascade[dtid] = float4(
				RadianceCascades::SanitizeFloat3(max(nearSample.rgb + nearTrans * skyFallback, 0.0)),
				saturate(RadianceCascades::SanitizeFloat(nearTrans)));
#ifdef RCGI_SEPARATE_AO
			OutMergedAo[dtid] = nearAo;
#endif
			return;
		}
	}

	const float invWeightSum = rcp(max(weightSum, 1e-5));
	[unroll] for (uint m = 0u; m < 4u; ++m)
	{
		spatialWeights[m] *= invWeightSum;
	}

	float4 farMerged = 0.0;
#ifdef RCGI_SEPARATE_AO
	float farAo = 0.0;
#endif
#ifdef RCGI_REDUCED_INPUT
	const uint2 tileOrigin = dirCoord * NextProbeGridDim;
	[unroll] for (uint p = 0u; p < 4u; ++p)
	{
		if (spatialWeights[p] > 1e-5) {
			const int3 coord = int3(tileOrigin + farProbes[p], 0);
			farMerged += FarCascadeAtlas.Load(coord) * spatialWeights[p];
#	ifdef RCGI_SEPARATE_AO
			if (hasFarAo)
				farAo += FarCascadeAo.Load(coord) * spatialWeights[p];
#	endif
		}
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
					const int3 coord = int3(tileOrigin + farProbes[p], 0);
					spatialAccum += FarCascadeAtlas.Load(coord) * spatialWeights[p];
#	ifdef RCGI_SEPARATE_AO
					if (hasFarAo)
						farAo += FarCascadeAo.Load(coord) * (0.25 * spatialWeights[p]);
#	endif
				}
			}
			farMerged += spatialAccum * 0.25;
		}
	}

#endif
	// When inheriting far radiance across a silhouette depth jump, relax transmittance
	// toward 1 so distant occluded background probes never stamp dark AO halos onto trees.
	const float farTrans = useFallbackTransmittance ?
	                           lerp(1.0, saturate(farMerged.a), exp(-fallbackRelDiff * 1.5)) :
	                           saturate(farMerged.a);
	const float3 mergedRadiance = nearSample.rgb + nearTrans * farMerged.rgb;
	const float mergedTrans = nearTrans * farTrans;
#ifdef RCGI_SEPARATE_AO
	// World-only levels have implicit unit visibility and no companion texture.
	farAo = hasFarAo ? saturate(farAo) : 1.0;
	if (useFallbackTransmittance)
		farAo = lerp(1.0, farAo, exp(-fallbackRelDiff * 1.5));
	OutMergedAo[dtid] = nearAo * farAo;
#endif

	OutMergedCascade[dtid] = float4(
		RadianceCascades::SanitizeFloat3(max(mergedRadiance, 0.0)),
		saturate(RadianceCascades::SanitizeFloat(mergedTrans)));
}
