// Pass 2 — ReSTIR Direct Illumination with Histogram Stratification (DX12 SM 6.6 Inline Ray Tracing).
//
// Implements clean-room spatio-temporal Resampled Importance Sampling (ReSTIR DI) over
// LightLimitFix's active clustered lights, LTC area emitters, and directional sun/moon:
//   1. Candidate resampling using Eric Heitz's SIGGRAPH 2025 Histogram Stratification
//      (stratified log-weight target-PDF buckets reducing reservoir selection variance).
//   2. Inline DXR 1.1 RayQuery visibility ray toward the selected light's jittered emitter
//      sphere/disk for soft physically accurate multi-light shadows.
//   3. Motion-reprojected temporal reservoir reuse with depth & normal disocclusion checks.
//   4. Direct-light bounce injection into the persistent SHaRC spatial hash cache so local
//      torches, campfires, spells, and area lights generate true multi-bounce GI.

#include "RayTracedGI_SM66.hlsli"

static const uint kMaxHistogramBuckets = 8u;
static const uint kInitialCandidates = 8u;

RestirReservoir MakeEmptyReservoir()
{
	RestirReservoir r;
	r.lightIndex = kInvalidLight;
	r.wSum = 0.0;
	r.weightW = 0.0;
	r.M = 0u;
	r.samplePosWS = 0.0;
	r.targetPdf = 0.0;
	return r;
}

bool UpdateReservoir(
	inout RestirReservoir res,
	uint lightIdx,
	float3 samplePosWS,
	float targetPdf,
	float weight,
	float rand01)
{
	weight = max(SanitizeFloat(weight), 0.0);
	res.wSum += weight;
	res.M += 1u;
	if (weight > 0.0 && rand01 * res.wSum < weight) {
		res.lightIndex = lightIdx;
		res.samplePosWS = samplePosWS;
		res.targetPdf = targetPdf;
		return true;
	}
	return false;
}

// Computes a jittered emitter point on the light's physical sphere/disk for soft penumbra shadows.
float3 SampleLightEmitterPoint(RTLight light, float3 surfacePosCamRel, float2 u)
{
	if ((light.flags & kLightFlagDirectional) != 0u) {
		// Sun/moon angular disk jitter (~0.5 deg - 2 deg cone)
		float3 dir = SafeNormalize(light.positionWS, float3(0.0, 0.0, 1.0));
		float3 t, b;
		BuildOrthonormalBasis(dir, t, b);
		float r = sqrt(saturate(u.x)) * clamp(light.emitterRadius, 0.002, 0.05);
		float phi = kTwoPi * u.y;
		return SafeNormalize(dir + (t * cos(phi) + b * sin(phi)) * r, dir);
	}

	float3 toSurf = SafeNormalize(surfacePosCamRel - light.positionWS, float3(0.0, 0.0, 1.0));
	float3 t, b;
	BuildOrthonormalBasis(toSurf, t, b);
	float diskR = sqrt(saturate(u.x)) * clamp(light.emitterRadius, 0.0, max(light.radius * 0.2, 32.0));
	float phi = kTwoPi * u.y;
	return light.positionWS + (t * cos(phi) + b * sin(phi)) * diskR;
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 traceDimU = uint2(TraceDim);
	const bool inBounds = all(dtid < traceDimU);
	if (WaveActiveAllTrue(!inBounds))
		return;
	if (!inBounds)
		return;

	const uint pixelLinear = dtid.y * traceDimU.x + dtid.x;

	if (RestirEnabled == 0u || ActiveLightCount == 0u) {
		OutReservoirs[pixelLinear] = MakeEmptyReservoir();
		OutRestirDirect[dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const float2 viewportUV = (float2(dtid) + 0.5) * RcpTraceDim;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 fullPx = clamp(int2(viewportUV * FrameDim), int2(0, 0), maxFull);
	const float2 fullUV = (float2(fullPx) + 0.5) * RcpFrameDim;

	const float stdDepth = ToStandardDepth(DepthTexture.Load(int3(fullPx, 0)).x);
	if (stdDepth >= 1.0 - kSkyDepthEpsilon) {
		OutReservoirs[pixelLinear] = MakeEmptyReservoir();
		OutRestirDirect[dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const float linZ = StandardDepthToLinear(stdDepth);
	if (linZ < kFirstPersonZ || linZ > DepthFadeEnd) {
		OutReservoirs[pixelLinear] = MakeEmptyReservoir();
		OutRestirDirect[dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const float3 normalGloss = NormalRoughnessTexture.Load(int3(fullPx, 0)).xyz;
	const float3 normalVS = DecodeGBufferNormalVS(normalGloss.xy);
	const float3 normalWS = SafeNormalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float3 albedo = AlbedoTexture.Load(int3(fullPx, 0)).rgb;
	const float3 posCamRel = ReconstructWorldPosCamRel(fullUV, stdDepth);
	const float3 viewDirWS = SafeNormalize(-posCamRel, float3(0.0, 0.0, 1.0));
	const float3 geoNormalWS = ReconstructGeometricNormalWS(fullPx, linZ, posCamRel, viewDirWS, normalWS);
	const float3 rayOrigin = ComputeSafeRayOrigin(posCamRel, geoNormalWS, viewDirWS, linZ);
	const float hizMinT = ComputeHiZContactTMin(linZ);

	uint rng = InitRng(dtid, FrameIndex, 313u);
	const uint lightCount = ActiveLightCount;
	const uint candCount = min(kInitialCandidates, lightCount);
	const float invSourcePdf = float(lightCount);

	RestirReservoir curr = MakeEmptyReservoir();

	// 1. Initial RIS Candidate Selection — Eric Heitz SIGGRAPH 2025 Histogram Stratification
	if ((Flags & kFlagHistogramStrat) != 0u && lightCount > 1u) {
		const uint numBuckets = clamp(RestirHistogramBuckets, 2u, kMaxHistogramBuckets);

		float bucketWeightSum[kMaxHistogramBuckets];
		uint bucketLightIdx[kMaxHistogramBuckets];
		float bucketTargetPdf[kMaxHistogramBuckets];
		float3 bucketSamplePos[kMaxHistogramBuckets];

		[unroll] for (uint b = 0u; b < kMaxHistogramBuckets; ++b)
		{
			bucketWeightSum[b] = 0.0;
			bucketLightIdx[b] = kInvalidLight;
			bucketTargetPdf[b] = 0.0;
			bucketSamplePos[b] = 0.0;
		}

		// Stratified candidate draw across the light list (always tests slot 0 sun/moon when outdoors)
		float totalWeight = 0.0;
		[loop] for (uint c = 0u; c < candCount; ++c)
		{
			uint lightIdx;
			if (c == 0u && DirLightDirAndScale.w > 1e-4) {
				lightIdx = 0u;
			} else {
				float uLight = (float(c) + NextRand(rng)) / float(candCount);
				lightIdx = min(uint(uLight * float(lightCount)), lightCount - 1u);
			}

			RTLight light = ActiveLightsBuffer[lightIdx];
			float3 sampleDir;
			float lightDist;
			float3 lightRad = EvaluateLightRadiance(light, posCamRel, normalWS, sampleDir, lightDist);
			float pHat = RGBToLuminance(lightRad * max(albedo, 0.05));
			float w = pHat * invSourcePdf;

			if (w > 1e-6) {
				// Stratify candidate into log-importance histogram bucket b in [0, numBuckets-1]
				float logImportance = log2(1.0 + pHat * 8.0);
				uint b = min(uint(logImportance * float(numBuckets) * 0.2), numBuckets - 1u);

				bucketWeightSum[b] += w;
				totalWeight += w;

				if (NextRand(rng) * bucketWeightSum[b] < w) {
					float2 uEmit = float2(NextRand(rng), NextRand(rng));
					bucketLightIdx[b] = lightIdx;
					bucketTargetPdf[b] = pHat;
					bucketSamplePos[b] = SampleLightEmitterPoint(light, posCamRel, uEmit);
				}
			}
		}

		// Stratified CDF inversion over histogram buckets using low-discrepancy R2 variate
		if (totalWeight > 1e-6) {
			float2 r2 = R2Sequence((FrameIndex & 0xFFFFu) + pixelLinear);
			float uStrat = frac(r2.x + NextRand(rng) * rcp(float(numBuckets)));
			float threshold = uStrat * totalWeight;
			float cdf = 0.0;
			uint chosenBucket = 0u;

			[unroll] for (uint b = 0u; b < kMaxHistogramBuckets; ++b)
			{
				if (b >= numBuckets)
					break;
				cdf += bucketWeightSum[b];
				if (bucketLightIdx[b] != kInvalidLight) {
					chosenBucket = b;
					if (cdf >= threshold)
						break;
				}
			}

			curr.lightIndex = bucketLightIdx[chosenBucket];
			curr.samplePosWS = bucketSamplePos[chosenBucket];
			curr.targetPdf = bucketTargetPdf[chosenBucket];
			curr.wSum = totalWeight;
			curr.M = candCount;
		}
	} else {
		// Unstratified baseline RIS (for live A/B comparison against Histogram Stratification)
		[loop] for (uint c = 0u; c < candCount; ++c)
		{
			uint lightIdx = min(uint(NextRand(rng) * float(lightCount)), lightCount - 1u);
			RTLight light = ActiveLightsBuffer[lightIdx];
			float3 sampleDir;
			float lightDist;
			float3 lightRad = EvaluateLightRadiance(light, posCamRel, normalWS, sampleDir, lightDist);
			float pHat = RGBToLuminance(lightRad * max(albedo, 0.05));
			float w = pHat * invSourcePdf;
			float3 samplePos = SampleLightEmitterPoint(light, posCamRel, float2(NextRand(rng), NextRand(rng)));
			UpdateReservoir(curr, lightIdx, samplePos, pHat, w, NextRand(rng));
		}
	}

	// Finalize initial reservoir weight
	if (curr.lightIndex != kInvalidLight && curr.targetPdf > 1e-6 && curr.M > 0u) {
		curr.weightW = clamp(curr.wSum / max(float(curr.M) * curr.targetPdf, 1e-6), 0.0, 64.0);
	} else {
		curr.weightW = 0.0;
	}

	// 2. Inline DXR 1.1 Visibility Ray for the selected candidate light
	if (curr.lightIndex != kInvalidLight && curr.weightW > 0.0) {
		RTLight chosen = ActiveLightsBuffer[curr.lightIndex];
		float3 visDir;
		float visMaxT;
		if ((chosen.flags & kLightFlagDirectional) != 0u) {
			visDir = SafeNormalize(curr.samplePosWS, SafeNormalize(chosen.positionWS, float3(0.0, 0.0, 1.0)));
			visMaxT = MaxRayDistance;
		} else {
			float3 toSample = curr.samplePosWS - rayOrigin;
			float d = length(toSample);
			visDir = toSample * rcp(max(d, 1e-5));
			visMaxT = max(d - max(chosen.emitterRadius * 0.5, 2.0), 0.0);
		}

		const float visDxrTMin = ComputeDXRRayTMin(linZ, visDir, geoNormalWS);
		const bool visible = (dot(visDir, geoNormalWS) > -0.05) && TraceVisibilityRay(rayOrigin, visDir, fullPx, visDxrTMin, hizMinT, visMaxT, NextRand(rng));
		if (!visible) {
			curr.wSum = 0.0;
			curr.weightW = 0.0;
		}
	}

	// 3. Motion-reprojected Temporal Reservoir Reuse
	if ((Flags & kFlagResetHistory) == 0u) {
		float2 mv = MotionVectorTexture.Load(int3(fullPx, 0)).xy;
		float2 prevUV = viewportUV + mv;
		if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
			int2 prevFullPx = clamp(int2(prevUV * FrameDim), int2(0, 0), maxFull);
			float prevLinZ = PrevDepthTexture.Load(int3(prevFullPx, 0)).x;
			float relDepthDiff = abs(linZ - prevLinZ) / max(linZ, 1.0);
			if (prevLinZ > 0.0 && relDepthDiff < 0.08) {
				uint2 prevTracePx = clamp(uint2(prevUV * TraceDim), uint2(0u, 0u), traceDimU - 1u);
				RestirReservoir prevRes = InputReservoirs[prevTracePx.y * traceDimU.x + prevTracePx.x];

				if (prevRes.lightIndex < lightCount && prevRes.M > 0u && prevRes.weightW > 0.0) {
					uint clampedPrevM = min(prevRes.M, clamp(RestirTemporalHistoryMax, 1u, 32u));
					RTLight prevLight = ActiveLightsBuffer[prevRes.lightIndex];
					float3 tmpDir;
					float tmpDist;
					float3 reEvalRad = EvaluateLightRadiance(prevLight, posCamRel, normalWS, tmpDir, tmpDist);
					float reEvalPdf = RGBToLuminance(reEvalRad * max(albedo, 0.05));

					// Shift camera-relative sample position by camera delta so world-locked light point stays valid
					float3 camDelta = CameraPosAbsAndTime.xyz - PrevCameraPosAbsAndPad.xyz;
					float3 shiftedSamplePos = ((prevLight.flags & kLightFlagDirectional) != 0u) ?
					                              prevRes.samplePosWS :
					                              (prevRes.samplePosWS - camDelta);

					RestirReservoir combined = MakeEmptyReservoir();
					float wCurr = curr.targetPdf * curr.weightW * float(curr.M);
					float wPrev = reEvalPdf * prevRes.weightW * float(clampedPrevM);

					combined.wSum = max(SanitizeFloat(wCurr), 0.0) + max(SanitizeFloat(wPrev), 0.0);
					combined.M = curr.M + clampedPrevM;

					if (combined.wSum > 1e-6) {
						if (NextRand(rng) * combined.wSum < wPrev) {
							combined.lightIndex = prevRes.lightIndex;
							combined.samplePosWS = shiftedSamplePos;
							combined.targetPdf = reEvalPdf;
						} else {
							combined.lightIndex = curr.lightIndex;
							combined.samplePosWS = curr.samplePosWS;
							combined.targetPdf = curr.targetPdf;
						}
						combined.weightW = clamp(combined.wSum / max(float(combined.M) * combined.targetPdf, 1e-6), 0.0, 64.0);
						curr = combined;
					}
				}
			}
		}
	}

	// 4. Evaluate confirmed ReSTIR direct radiance & inject bounce into SHaRC spatial hash cache
	float3 directRadiance = 0.0;
	if (curr.lightIndex < lightCount && curr.weightW > 0.0) {
		RTLight chosen = ActiveLightsBuffer[curr.lightIndex];
		float3 sampleDir;
		float lightDist;
		float3 lightRad = EvaluateLightRadiance(chosen, posCamRel, normalWS, sampleDir, lightDist);
		directRadiance = CompressRadiance(lightRad * albedo * (curr.weightW * kInvPi));

		// Inject confirmed visible local/sun light bounce into SHaRC (subsampled 1/4 pixels to prevent atomic contention)
		if (SharcEnabled != 0u && RestirBounceInjectWeight > 1e-4 && ((dtid.x ^ dtid.y ^ FrameIndex) & 3u) == 0u) {
			float3 posAbs = posCamRel + CameraPosAbsAndTime.xyz;
			SharcAccumulateSample(posAbs, normalWS, length(posCamRel), directRadiance * RestirBounceInjectWeight, NextRand(rng));
		}
	}

	OutReservoirs[pixelLinear] = curr;
	OutRestirDirect[dtid] = float4(SanitizeFloat3(directRadiance), curr.weightW > 0.0 ? 1.0 : 0.0);
}
