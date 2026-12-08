// Pass 1A — SHaRC Spatial Hash Radiance Cache Update (DX12 SM 6.6 Inline Ray Tracing).
//
// Traces sparse world-space rays (subsampled by SharcUpdateStride with R2 blue-noise
// jitter per frame) via DXR 1.1 RayQuery<RAY_FLAG_CULL_NON_OPAQUE> against the live
// camera-relative SceneTLAS (near-field depth proxy + Dynamic LOD terrain + static
// meshes + coarse world proxies). Shades hits using screen-space HDR radiance, direct
// lighting, and previous-frame SharcResolved multi-bounce lookups, then atomically
// accumulates incoming indirect radiance into the 1,048,576-entry SHaRC hash table.

#include "RayTracedGI_SM66.hlsli"

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	if (SharcEnabled == 0u)
		return;

	const uint stride = max(SharcUpdateStride, 2u);
	const uint2 gridDim = (uint2(TraceDim) + stride - 1u) / stride;
	const bool inBounds = all(dtid < gridDim);
	if (WaveActiveAllTrue(!inBounds))
		return;

	// Per-frame R2-jittered pixel inside each stride x stride tile so every screen region updates uniformly
	const float2 tileJitter = R2Sequence((FrameIndex & 0xFFFFu) + PcgHash(dtid.x + dtid.y * 4099u) % 64u);
	const uint2 tracePx = min(dtid * stride + uint2(tileJitter * float(stride)), max(uint2(TraceDim) - 1u, uint2(0u, 0u)));

	const float2 viewportUV = (float2(tracePx) + 0.5) * RcpTraceDim;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 fullPx = clamp(int2(viewportUV * FrameDim), int2(0, 0), maxFull);
	const float2 fullUV = (float2(fullPx) + 0.5) * RcpFrameDim;

	const float stdDepth = inBounds ? ToStandardDepth(DepthTexture.Load(int3(fullPx, 0)).x) : 1.0;
	const float linZ = (stdDepth < 1.0 - kSkyDepthEpsilon) ? StandardDepthToLinear(stdDepth) : 0.0;
	const bool active = inBounds && (stdDepth < 1.0 - kSkyDepthEpsilon) && (linZ >= kFirstPersonZ) && (linZ <= DepthFadeEnd);
	if (WaveActiveAllTrue(!active))
		return;
	if (!active)
		return;

	const float3 normalVS = DecodeGBufferNormalVS(NormalRoughnessTexture.Load(int3(fullPx, 0)).xy);
	const float3 normalWS = SafeNormalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float3 posCamRel = ReconstructWorldPosCamRel(fullUV, stdDepth);
	const float3 posAbs = posCamRel + CameraPosAbsAndTime.xyz;
	const float distCamRel = length(posCamRel);
	const float3 viewDirWS = SafeNormalize(-posCamRel, float3(0.0, 0.0, 1.0));
	const float3 geoNormalWS = ReconstructGeometricNormalWS(fullPx, linZ, posCamRel, viewDirWS, normalWS);
	const float3 rayOrigin = ComputeSafeRayOrigin(posCamRel, geoNormalWS, viewDirWS, linZ);
	const bool useDxr = ((Flags & kFlagUseDXR) != 0u && InstanceCount > 0u);

	uint rng = InitRng(tracePx, FrameIndex, 101u);

	// 1. Seed the primary surface voxel directly with its own visible lit HDR radiance
	const float2 frameScale = FrameDim * RcpTexDim;
	const float3 primaryLitRad = RadianceTexture.SampleLevel(SamplerLinearClamp, fullUV * frameScale, 0.0);
	SharcAccumulateSample(posAbs, normalWS, distCamRel, primaryLitRad, NextRand(rng));

	// 2. Trace 2 cosine-weighted secondary bounce rays to populate distant / off-screen SHaRC voxels
	float3 incomingBounce = 0.0;
	const uint kUpdateRays = 2u;

	[loop] for (uint r = 0u; r < kUpdateRays; ++r)
	{
		float2 u = float2(NextRand(rng), NextRand(rng));
		float3 rayDir = ClampRayToGeoHemisphere(SampleCosineHemisphere(normalWS, u), geoNormalWS, 0.08);
		float dxrTMin = ComputeDXRRayTMin(linZ, rayDir, geoNormalWS);

		bool hit = false;
		float hitT = MaxRayDistance;
		uint hitInstId = 0xFFFFFFFFu;
		bool hitFrontFace = true;

		if (useDxr && MaxRayDistance > dxrTMin) {
			RayDesc ray;
			ray.Origin = rayOrigin;
			ray.Direction = rayDir;
			ray.TMin = dxrTMin;
			ray.TMax = MaxRayDistance;

			RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
			q.TraceRayInline(SceneTLAS, RAY_FLAG_NONE, 0xFFu, ray);
			q.Proceed();

			if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
				hit = true;
				hitT = q.CommittedRayT();
				hitInstId = q.CommittedInstanceID();
				hitFrontFace = q.CommittedTriangleFrontFace();
			}
		}

		// Near-field Hi-Z refinement / non-DXR fallback (strictly >= dxrTMin so self-hits never poison SHaRC)
		float hizT;
		float2 hizUV;
		float hizMaxT = min(hitT, 768.0);
		if (hizMaxT > dxrTMin + 2.0) {
			if (TraceHiZNearField(rayOrigin, rayDir, fullPx, dxrTMin, hizMaxT, min(MaxRaySteps, 10u), NextRand(rng), hizT, hizUV)) {
				if (!hit || hizT < hitT) {
					hit = true;
					hitT = hizT;
					hitInstId = 0u;
					hitFrontFace = true;
				}
			}
		}

		float3 sampleRad = 0.0;
		if (hit && hitT >= dxrTMin) {
			float3 hitPosCamRel = rayOrigin + rayDir * hitT;
			sampleRad = ShadeHitPoint(hitPosCamRel, rayDir, hitInstId, hitFrontFace, NextRand(rng), true);

			// Also deposit the shaded hit point's outgoing radiance into its own off-screen SHaRC voxel
			float3 hitPosAbs = hitPosCamRel + CameraPosAbsAndTime.xyz;
			float3 hitNorm = SafeNormalize(-rayDir, float3(0.0, 0.0, 1.0));
			SharcAccumulateSample(hitPosAbs, hitNorm, length(hitPosCamRel), sampleRad, NextRand(rng));
		} else {
			sampleRad = EvaluateSkyMissRadiance(rayDir);
		}

		incomingBounce += sampleRad;
	}

	// Deposit accumulated diffuse indirect irradiance at the origin voxel
	const float3 surfaceAlbedo = AlbedoTexture.Load(int3(fullPx, 0)).rgb;
	const float3 outgoingIndirect = surfaceAlbedo * (incomingBounce * (1.0 / float(kUpdateRays)));
	SharcAccumulateSample(posAbs, normalWS, distCamRel, outgoingIndirect, NextRand(rng));
}
