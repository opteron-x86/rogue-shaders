// Pass 3 — Primary GI Resolve (DX12 SM 6.6 Inline Ray Tracing + SHaRC Lookup + ReSTIR Spatial Reuse).
//
// Traces 1-2 primary cosine-weighted diffuse hemisphere rays + optional GGX glossy specular ray
// per trace pixel (half-res or full-res) via DXR 1.1 RayQuery<RAY_FLAG_CULL_NON_OPAQUE>,
// queries the persistent world-space SHaRC cache on secondary hits for noise-free multi-bounce GI,
// performs spatial ReSTIR DI reservoir reuse over neighboring trace pixels, blends optional
// Online NRC multi-bounce radiance, and writes DeferredCompositeCS's unified t10-t13 contract:
//   u6 (t10): Directional Ambient Occlusion (R8_UNORM, 0 = unoccluded, 1 = occluded)
//   u7 (t11): L1 Spherical Harmonics indirect luminance Y (R16G16B16A16_FLOAT)
//   u8 (t12): Indirect chrominance CoCg (R16G16_FLOAT)
//   u9 (t13): Glossy specular excess RGB + specular occlusion excess A (R16G16B16A16_FLOAT)

#include "RayTracedGI_SM66.hlsli"

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 traceDimU = uint2(TraceDim);
	const bool inBounds = all(dtid < traceDimU);
	if (WaveActiveAllTrue(!inBounds))
		return;
	if (!inBounds)
		return;

	const float2 viewportUV = (float2(dtid) + 0.5) * RcpTraceDim;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 fullPx = clamp(int2(viewportUV * FrameDim), int2(0, 0), maxFull);

	const float stdDepth = ToStandardDepth(DepthTexture.Load(int3(fullPx, 0)).x);
	const float linZ = (stdDepth < 1.0 - kSkyDepthEpsilon) ? StandardDepthToLinear(stdDepth) : 0.0;
	const bool active = (stdDepth < 1.0 - kSkyDepthEpsilon) && (linZ >= kFirstPersonZ) && (linZ <= DepthFadeEnd);

	if (WaveActiveAllTrue(!active)) {
		OutAO[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}
	if (!active) {
		OutAO[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}

	const float3 normalGloss = NormalRoughnessTexture.Load(int3(fullPx, 0)).xyz;
	const float3 normalVS = DecodeGBufferNormalVS(normalGloss.xy);
	const float3 normalWS = SafeNormalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float roughness = clamp(1.0 - normalGloss.z, 0.04, 1.0);
	const float3 posCamRel = ReconstructWorldPosCamRel(viewportUV, stdDepth);
	const float3 viewDirWS = SafeNormalize(-posCamRel, float3(0.0, 0.0, 1.0));
	const float3 rayOrigin = posCamRel + normalWS * (NormalBias * (1.0 + linZ * 0.002));

	uint rng = InitRng(dtid, FrameIndex, 709u);
	const uint rayCount = clamp(RaysPerPixel, 1u, 4u);
	const float invRays = rcp(float(rayCount));

	float4 shY = 0.0;
	float2 coCgSum = 0.0;
	float aoOccSum = 0.0;
	float3 diffuseTotal = 0.0;

	// 1. Primary Diffuse Hemisphere Rays (DXR 1.1 RayQuery + Hi-Z Contact Refinement + SHaRC Multi-Bounce)
	[loop] for (uint r = 0u; r < rayCount; ++r)
	{
		float2 r2 = R2Sequence((FrameIndex & 0xFFFFu) * rayCount + r);
		float2 u = frac(r2 + float2(NextRand(rng), NextRand(rng)));
		float3 rayDir = SampleCosineHemisphere(normalWS, u);

		bool hit = false;
		float hitT = MaxRayDistance;
		uint hitInstId = 0xFFFFFFFFu;
		bool hitFrontFace = true;

		if ((Flags & kFlagUseDXR) != 0u && InstanceCount > 0u) {
			RayDesc ray;
			ray.Origin = rayOrigin;
			ray.Direction = rayDir;
			ray.TMin = max(NormalBias * 0.5, 0.5);
			ray.TMax = MaxRayDistance;

			RayQuery<RAY_FLAG_CULL_NON_OPAQUE> q;
			q.TraceRayInline(SceneTLAS, RAY_FLAG_NONE, 0xFFu, ray);
			q.Proceed();

			if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
				hit = true;
				hitT = q.CommittedRayT();
				hitInstId = q.CommittedInstanceID();
				hitFrontFace = q.CommittedTriangleFrontFace();
			}
		}

		// Near-field screen-space Hi-Z contact refinement preserves crisp grass/foliage/prop AO & local color bleed
		float hizT;
		float2 hizUV;
		if (TraceHiZNearField(rayOrigin, rayDir, max(NormalBias, 0.8), min(hitT, 384.0), min(MaxRaySteps, 12u), hizT, hizUV)) {
			if (!hit || hizT < hitT) {
				hit = true;
				hitT = hizT;
				hitInstId = 0u;
				hitFrontFace = true;
			}
		}

		float3 sampleRad = 0.0;
		float sampleOcc = 0.0;
		if (hit) {
			float3 hitPosCamRel = rayOrigin + rayDir * hitT;
			sampleRad = ShadeHitPoint(hitPosCamRel, rayDir, hitInstId, hitFrontFace, NextRand(rng), true);
			// Distance-weighted directional ambient occlusion (strongest for close occluders within ~320 units)
			float aoRadius = clamp(MaxRayDistance * 0.12, 96.0, 512.0);
			sampleOcc = saturate(1.0 - hitT / aoRadius);
			sampleOcc = sampleOcc * sampleOcc;
		} else {
			sampleRad = EvaluateSkyMissRadiance(rayDir);
			sampleOcc = 0.0;
		}

		sampleRad = CompressRadiance(sampleRad * GIStrength);
		diffuseTotal += sampleRad;
		aoOccSum += sampleOcc;

		// Cosine-importance-sampled Monte Carlo L1 SH projection:
		// Sample PDF is (NdotL / PI); projecting f(w) * (PI / N) matches DeferredCompositeCS::SampleSSGI normalization.
		float3 yCoCg = RGBToYCoCg(sampleRad);
		shY += EvaluateSH2(rayDir) * (yCoCg.x * kPi * invRays);
		coCgSum += yCoCg.yz * (GISaturation * invRays);
	}

	// 2. Spatial Reservoir Resampling for ReSTIR DI (blends multi-light shadowed fill/bounce cleanly)
	if (RestirEnabled != 0u && ActiveLightCount > 0u && RestirDirectWeight > 1e-4) {
		const uint centerLinear = dtid.y * traceDimU.x + dtid.x;
		RestirReservoir best = InputReservoirs[centerLinear];
		float combinedWSum = best.targetPdf * best.weightW * float(best.M);
		uint combinedM = best.M;

		const float spatialRad = float(clamp(RestirSpatialRadius, 1u, 32u));
		const uint kSpatialTaps = 3u;
		[loop] for (uint s = 0u; s < kSpatialTaps; ++s)
		{
			float angle = kTwoPi * (float(s) + NextRand(rng)) / float(kSpatialTaps);
			float distPx = sqrt(NextRand(rng)) * spatialRad;
			int2 nTrace = clamp(int2(dtid) + int2(cos(angle) * distPx, sin(angle) * distPx), int2(0, 0), int2(traceDimU) - 1);

			float2 nUV = (float2(nTrace) + 0.5) * RcpTraceDim;
			int2 nFullPx = clamp(int2(nUV * FrameDim), int2(0, 0), maxFull);
			float nStdZ = ToStandardDepth(DepthTexture.Load(int3(nFullPx, 0)).x);
			if (nStdZ >= 1.0 - kSkyDepthEpsilon)
				continue;

			float nLinZ = StandardDepthToLinear(nStdZ);
			if (abs(nLinZ - linZ) / max(linZ, 1.0) > 0.1)
				continue;

			float3 nNormalVS = DecodeGBufferNormalVS(NormalRoughnessTexture.Load(int3(nFullPx, 0)).xy);
			float3 nNormalWS = SafeNormalize(mul(CameraViewInverse, float4(nNormalVS, 0.0)).xyz, normalWS);
			if (dot(nNormalWS, normalWS) < 0.85)
				continue;

			RestirReservoir nRes = InputReservoirs[uint(nTrace.y) * traceDimU.x + uint(nTrace.x)];
			if (nRes.lightIndex >= ActiveLightCount || nRes.M == 0u || nRes.weightW <= 0.0)
				continue;

			RTLight nLight = ActiveLightsBuffer[nRes.lightIndex];
			float3 lDir;
			float lDist;
			float3 lRad = EvaluateLightRadiance(nLight, posCamRel, normalWS, lDir, lDist);
			float nPdf = RGBToLuminance(lRad);
			float wNeighbor = nPdf * nRes.weightW * float(min(nRes.M, 8u));

			combinedWSum += wNeighbor;
			combinedM += min(nRes.M, 8u);
			if (wNeighbor > 0.0 && NextRand(rng) * combinedWSum < wNeighbor) {
				best.lightIndex = nRes.lightIndex;
				best.samplePosWS = nRes.samplePosWS;
				best.targetPdf = nPdf;
			}
		}

		if (best.lightIndex < ActiveLightCount && combinedM > 0u && best.targetPdf > 1e-6) {
			float finalW = clamp(combinedWSum / max(float(combinedM) * best.targetPdf, 1e-6), 0.0, 32.0);
			RTLight chosen = ActiveLightsBuffer[best.lightIndex];
			float3 visDir;
			float visMaxT;
			if ((chosen.flags & kLightFlagDirectional) != 0u) {
				visDir = SafeNormalize(best.samplePosWS, SafeNormalize(chosen.positionWS, float3(0.0, 0.0, 1.0)));
				visMaxT = MaxRayDistance;
			} else {
				float3 toSample = best.samplePosWS - rayOrigin;
				float d = length(toSample);
				visDir = toSample * rcp(max(d, 1e-5));
				visMaxT = max(d - max(chosen.emitterRadius * 0.5, 2.0), 0.0);
			}

			if (TraceVisibilityRay(rayOrigin, visDir, max(NormalBias * 0.5, 0.5), visMaxT)) {
				float3 lDir;
				float lDist;
				float3 lRad = EvaluateLightRadiance(chosen, posCamRel, normalWS, lDir, lDist);
				float3 restirBounce = CompressRadiance(lRad * (finalW * RestirDirectWeight * kInvPi));
				float3 rYCoCg = RGBToYCoCg(restirBounce);
				shY += EvaluateSH2(lDir) * (rYCoCg.x * kPi);
				coCgSum += rYCoCg.yz * GISaturation;
			}
		}
	}

	// 3. Optional Online NRC full-screen multi-bounce fallback blend on smooth surfaces
	if ((Flags & kFlagHasNRC) != 0u && NrcBlendStrength > 1e-4) {
		float2 frameScale = FrameDim * RcpTexDim;
		float3 nrcRad = max(SanitizeFloat3(NRCRadianceTexture.SampleLevel(SamplerLinearClamp, viewportUV * frameScale, 0.0).rgb), 0.0);
		if (any(nrcRad > 1e-4)) {
			float3 nrcYCoCg = RGBToYCoCg(CompressRadiance(nrcRad * (GIStrength * NrcBlendStrength * 0.5)));
			shY += EvaluateSH2(normalWS) * (nrcYCoCg.x * kPi);
			coCgSum += nrcYCoCg.yz * GISaturation;
		}
	}

	EnforceL1SHRealizability(shY, coCgSum, normalWS);

	const float depthFade = 1.0 - GetDepthFade(linZ);
	const float rawOcc = saturate(aoOccSum * invRays);
	const float resolvedAO = ApplyAOPower(rawOcc * depthFade);
	const float4 resolvedY = shY * depthFade;
	const float2 resolvedCoCg = coCgSum * depthFade;

	// 4. Glossy Specular GI Ray (GGX importance sampled reflection)
	float4 resolvedSpec = 0.0;
	if ((Flags & kFlagEnableSpecularGI) != 0u && roughness < 0.75) {
		float glossyFactor = smoothstep(0.75, 0.12, roughness);
		if (glossyFactor > 1e-3) {
			float2 uSpec = float2(NextRand(rng), NextRand(rng));
			float3 hWS = SampleGGXHalfVector(normalWS, roughness, uSpec);
			float3 specDir = reflect(-viewDirWS, hWS);
			if (dot(specDir, normalWS) > 0.02) {
				bool specHit = false;
				float specT = MaxRayDistance;
				uint specInstId = 0xFFFFFFFFu;
				bool specFront = true;

				if ((Flags & kFlagUseDXR) != 0u && InstanceCount > 0u) {
					RayDesc sRay;
					sRay.Origin = rayOrigin;
					sRay.Direction = specDir;
					sRay.TMin = max(NormalBias * 0.5, 0.5);
					sRay.TMax = MaxRayDistance;

					RayQuery<RAY_FLAG_CULL_NON_OPAQUE> sq;
					sq.TraceRayInline(SceneTLAS, RAY_FLAG_NONE, 0xFFu, sRay);
					sq.Proceed();

					if (sq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
						specHit = true;
						specT = sq.CommittedRayT();
						specInstId = sq.CommittedInstanceID();
						specFront = sq.CommittedTriangleFrontFace();
					}
				}

				float shizT;
				float2 shizUV;
				if (TraceHiZNearField(rayOrigin, specDir, max(NormalBias, 0.8), min(specT, 512.0), min(MaxRaySteps, 12u), shizT, shizUV)) {
					if (!specHit || shizT < specT) {
						specHit = true;
						specT = shizT;
						specInstId = 0u;
						specFront = true;
					}
				}

				float3 specRad = 0.0;
				float specOcc = 0.0;
				if (specHit) {
					float3 hitPos = rayOrigin + specDir * specT;
					specRad = ShadeHitPoint(hitPos, specDir, specInstId, specFront, NextRand(rng), true);
					specOcc = saturate(1.0 - specT / clamp(MaxRayDistance * 0.25, 192.0, 1024.0));
				} else {
					specRad = EvaluateSkyMissRadiance(specDir);
				}

				float3 diffApprox = diffuseTotal * invRays;
				float3 specExcess = max(specRad - diffApprox, 0.0) * (SpecularStrength * glossyFactor * depthFade);
				float occExcess = saturate(specOcc - rawOcc) * (0.5 * glossyFactor * depthFade);
				resolvedSpec = float4(CompressRadiance(specExcess), occExcess);
			}
		}
	}

	OutAO[dtid] = saturate(SanitizeFloat(resolvedAO));
	OutIlY[dtid] = SanitizeFloat4(resolvedY);
	OutIlCoCg[dtid] = SanitizeFloat2(resolvedCoCg);
	OutSpecular[dtid] = SanitizeFloat4(max(resolvedSpec, 0.0));
}
