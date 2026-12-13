// Sparse active-brick half-resolution volumetric raymarcher + coarse directional self-shadowing (SM 5.0).
// Supports COPY_DEPTH_ONLY=1 permutation for fast 2x2 conservative depth downsample to plain R32_FLOAT.

#include "SparseVolumetrics/Common.hlsli"

cbuffer FluidRaymarchCB : register(b0)
{
	row_major float4x4 CameraViewProjInverse;
	float4 CameraOriginGridAndVoxel;
	float4 GridExtentAndInvVoxel;
	uint4 GridBricksAndActive;
	uint4 AtlasBricksAndFrame;
	float4 HalfDimAndFullDim;
	float4 InvHalfDimAndInvFullDim;
	float4 CameraData;
	float4 DirLightDirAndShadow;
	float4 DirLightColorAndFire;
	float4 AmbientColorAndSmoke;
	float4 RenderParams;
	float4 DynResAndFlags;
};

#ifdef COPY_DEPTH_ONLY

Texture2D<float> FullDepthTexture : register(t2);
RWTexture2D<float> OutHalfDepth : register(u0);

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	uint2 halfDim = uint2(HalfDimAndFullDim.xy);
	if (any(dtid >= halfDim))
		return;

	int2 maxFull = max(int2(HalfDimAndFullDim.zw) - 1, int2(0, 0));
	int2 base = int2(dtid << 1u);

	float d0 = FullDepthTexture.Load(int3(clamp(base + int2(0, 0), int2(0, 0), maxFull), 0));
	float d1 = FullDepthTexture.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maxFull), 0));
	float d2 = FullDepthTexture.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maxFull), 0));
	float d3 = FullDepthTexture.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maxFull), 0));

	// Pick closest depth in the 2x2 block so foreground silhouettes never bleed background smoke
#	ifdef REVERSE_Z
	float closest = max(max(d0, d1), max(d2, d3));
#	else
	float closest = min(min(d0, d1), min(d2, d3));
#	endif
	OutHalfDepth[dtid] = SanitizeFloat(closest);
}

#else

Texture3D<float4> StatePool : register(t0);
Texture3D<uint> IndirectionTable : register(t1);
Texture2D<float> HalfDepthTexture : register(t2);
StructuredBuffer<uint> SmokeBounds : register(t3);

RWTexture2D<float4> OutVolumetric : register(u0);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

float3 ReconstructRelWorldPos(float2 uv, float stdDepth)
{
	float nativeDepth = ToNativeDepthSV(stdDepth);
	float4 clipPos = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, nativeDepth, 1.0);
	float4 worldPos = mul(CameraViewProjInverse, clipPos);
	float invW = rcp(max(abs(worldPos.w), 1e-6)) * (worldPos.w >= 0.0 ? 1.0 : -1.0);
	return worldPos.xyz * invW;
}

bool IntersectAABB(float3 rayOrigin, float3 invDir, float3 boxMin, float3 boxMax, out float tEnter, out float tExit)
{
	float3 t0 = (boxMin - rayOrigin) * invDir;
	float3 t1 = (boxMax - rayOrigin) * invDir;
	float3 tSmall = min(t0, t1);
	float3 tLarge = max(t0, t1);
	tEnter = max(max(tSmall.x, tSmall.y), tSmall.z);
	tExit = min(min(tLarge.x, tLarge.y), tLarge.z);
	return tExit > max(tEnter, 0.0);
}

// Coarse 4-step directional volumetric self-shadowing through the sparse brick pool
float EvaluateSelfShadow(float3 posGrid, float3 lightDir, float voxelSize, float invVoxelSize, float smokeScale, float shadowStrength)
{
	if (shadowStrength <= 1e-3)
		return 1.0;

	static const float kShadowOffsets[4] = { 1.6, 4.0, 7.5, 12.5 };
	static const float kShadowWeights[4] = { 1.8, 2.8, 4.0, 5.5 };
	float opticalDepth = 0.0;

	[unroll] for (uint s = 0u; s < 4u; ++s)
	{
		float3 samplePos = posGrid + lightDir * (kShadowOffsets[s] * voxelSize);
		if (any(samplePos < 0.0) || any(samplePos >= GridExtentAndInvVoxel.xyz))
			break;

		float4 st = SampleVirtualFloat4Trilinear(samplePos * invVoxelSize, GridBricksAndActive.xyz, AtlasBricksAndFrame.xyz, IndirectionTable, StatePool, SamplerLinearClamp);
		float d = max(st.x, 0.0) * smokeScale;
		opticalDepth += d * kShadowWeights[s] * 0.065;
	}

	return exp(-opticalDepth * shadowStrength);
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	uint2 halfDim = uint2(HalfDimAndFullDim.xy);
	if (any(dtid >= halfDim))
		return;

	if (GridBricksAndActive.w == 0u) {
		OutVolumetric[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	float2 uv = (float2(dtid) + 0.5) * InvHalfDimAndInvFullDim.xy;
	float rawDepth = HalfDepthTexture.Load(int3(int2(dtid), 0));
	float sceneStdDepth = ToStandardDepthSV(rawDepth);

	float3 pNear = ReconstructRelWorldPos(uv, 0.25);
	float3 rayDir = SafeNormalize(pNear, float3(0.0, 1.0, 0.0));

	float maxRayDist = RenderParams.y;
	float tScene = maxRayDist;
	if (sceneStdDepth < 1.0 - 1e-6) {
		float3 surfRel = ReconstructRelWorldPos(uv, sceneStdDepth);
		tScene = min(length(surfRel), maxRayDist);
	}

	float3 rayOrigin = CameraOriginGridAndVoxel.xyz;
	float3 safeDir = float3(
		abs(rayDir.x) > 1e-5 ? rayDir.x : (rayDir.x >= 0.0 ? 1e-5 : -1e-5),
		abs(rayDir.y) > 1e-5 ? rayDir.y : (rayDir.y >= 0.0 ? 1e-5 : -1e-5),
		abs(rayDir.z) > 1e-5 ? rayDir.z : (rayDir.z >= 0.0 ? 1e-5 : -1e-5));
	float3 invDir = rcp(safeDir);

	float tEnter, tExit;
	if (!IntersectAABB(rayOrigin, invDir, float3(0.0, 0.0, 0.0), GridExtentAndInvVoxel.xyz, tEnter, tExit)) {
		OutVolumetric[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	tEnter = max(tEnter, 1.0);
	tExit = min(tExit, tScene);
	if (tExit <= tEnter + 0.5) {
		OutVolumetric[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	float voxelSize = CameraOriginGridAndVoxel.w;
	float invVoxelSize = GridExtentAndInvVoxel.w;
	float brickWorldSize = voxelSize * float(kBrickSize);
	float invBrickWorldSize = rcp(brickWorldSize);

	float3 startPos = rayOrigin + rayDir * (tEnter + 0.05);
	int3 brickCoord = clamp(int3(floor(startPos * invBrickWorldSize)), int3(0, 0, 0), int3(GridBricksAndActive.xyz) - 1);
	int3 stepSign = int3(rayDir.x >= 0.0 ? 1 : -1, rayDir.y >= 0.0 ? 1 : -1, rayDir.z >= 0.0 ? 1 : -1);
	float3 tDelta = abs(brickWorldSize * invDir);
	float3 nextBound = (float3(brickCoord) + float3(stepSign > 0)) * brickWorldSize;
	float3 tMax = (nextBound - rayOrigin) * invDir;

	float3 lightDir = SafeNormalize(DirLightDirAndShadow.xyz, float3(0.0, 0.0, 1.0));
	float selfShadowStrength = DirLightDirAndShadow.w;
	float3 dirLightCol = max(DirLightColorAndFire.rgb, 0.0);
	float fireIntensity = DirLightColorAndFire.w;
	float3 ambientCol = max(AmbientColorAndSmoke.rgb, 0.0);
	float smokeScale = AmbientColorAndSmoke.w;
	float preExposure = max(RenderParams.x, 1e-3);
	float stepWorld = max(voxelSize * RenderParams.z, 3.0);
	float softDepthRange = max(RenderParams.w, 8.0);

	float cosTheta = dot(rayDir, lightDir);
	float hgPhase = 0.35 + 0.65 * (4.0 * kPi * PhaseHenyeyGreenstein(cosTheta, 0.45));
	float jitter = InterleavedGradientNoise(float2(dtid), AtlasBricksAndFrame.w);

	float3 accumRadiance = float3(0.0, 0.0, 0.0);
	float transmittance = 1.0;
	float tCurr = tEnter;

	// 3D Amanatides-Woo DDA across the 32x32x16 brick indirection table (instantly skips empty air)
	[loop] for (uint bStep = 0u; bStep < 64u; ++bStep)
	{
		float tBrickEnd = min(min(tMax.x, min(tMax.y, tMax.z)), tExit);
		uint physId = IndirectionTable.Load(int4(brickCoord, 0));

		if (physId != kEmptyBrickId && tBrickEnd > tCurr + 0.05) {
			float t = tCurr + jitter * stepWorld;
			float tStop = tBrickEnd;
			if (DynResAndFlags.w > 1.5) {
				uint packed = SmokeBounds[physId];
				tStop = tCurr;
				if (packed != 0u) {
					float3 base = float3(brickCoord * kBrickSize);
					float3 lower = float3((packed >> uint3(0, 5, 10)) & 31u);
					float3 upper = float3((packed >> uint3(15, 20, 25)) & 31u);
					float nearT, farT;
					if (IntersectAABB(rayOrigin, invDir, (base + lower) * voxelSize, (base + upper) * voxelSize, nearT, farT)) {
						// Keep the full march's sample lattice, including the
						// interval that straddles the lower bound.
						t += floor(max(nearT - t, 0.0) / stepWorld) * stepWorld;
						tStop = min(tBrickEnd, farT);
					}
				}
			}
			[loop] for (uint m = 0u; m < 40u && t < tStop; ++m)
			{
				float ds = min(stepWorld, tBrickEnd - t);
				float3 samplePos = rayOrigin + rayDir * (t + 0.5 * ds);
				float4 st = SampleVirtualFloat4Trilinear(samplePos * invVoxelSize, GridBricksAndActive.xyz, AtlasBricksAndFrame.xyz, IndirectionTable, StatePool, SamplerLinearClamp);

				float density = max(st.x, 0.0) * smokeScale;
				// Sub-voxel breakup follows world space and simulation time.
				// It only modulates density transported by the fluid solver.
				if (DynResAndFlags.w > 0.5) {
					density *= 1.4;
					if (density > 0.001) {
						float3 q = (samplePos + DynResAndFlags.xyz) * 0.24;
						float3 a = ProceduralCurl3D(q * 0.76);
						float3 b = ProceduralCurl3D(q * 2.11 + a * 1.75);
						density *= saturate(0.23 + a.x * 1.6 + b.y * 1.1) * 2.8;
					}
				}
				float temp = max(st.y, 0.0);
				float tint = clamp(st.w, -1.0, 1.0);

				if (density > 1e-3 || temp > 0.42) {
					float softFade = saturate((tScene - (t + 0.5 * ds)) / softDepthRange);
					float sigmaT = (density * 0.0185 + saturate(temp - 0.42) * 0.0085) * softFade;

					// Physical blackbody fire emission + subtle frost-mist cold glow
					float3 emission = BlackbodyFireColor(temp) * (fireIntensity * 0.032 * softFade);
					if (tint < -0.35) {
						emission += float3(0.18, 0.46, 0.78) * (density * saturate(-tint - 0.35) * 0.012 * softFade);
					}

					float3 scatterLight = float3(0.0, 0.0, 0.0);
					if (density > 1e-3) {
						float3 albedo = ComputeMediumAlbedo(tint);
						float shadow = EvaluateSelfShadow(samplePos, lightDir, voxelSize, invVoxelSize, smokeScale, selfShadowStrength);

						// Warm under-lighting of smoke plumes directly above burning fire voxels
						float3 source = albedo * (dirLightCol * (shadow * hgPhase) + ambientCol);
						if (DynResAndFlags.w > 0.5) {
							// Reflected sky and warm scattering at the tip of
							// a wood fire. Cool soot loses its orange tint.
							source += float3(0.027, 0.029, 0.032) + float3(0.066, 0.023, 0.006) * saturate(temp * 14.0);
						} else {
							float3 belowPos = samplePos - float3(0.0, 0.0, voxelSize * 2.2);
							float belowTemp = SampleVirtualFloat4Trilinear(belowPos * invVoxelSize, GridBricksAndActive.xyz, AtlasBricksAndFrame.xyz, IndirectionTable, StatePool, SamplerLinearClamp).y;
							source += albedo * BlackbodyFireColor(max(temp, belowTemp * 0.85)) * (fireIntensity * 0.28);
						}
						scatterLight = source * (density * 0.0185 * softFade);
					}

					float3 totalSource = (scatterLight + emission) * preExposure;
					if (sigmaT > 1e-5) {
						float segTrans = exp(-sigmaT * ds);
						float3 integ = (totalSource - totalSource * segTrans) / sigmaT;
						accumRadiance += transmittance * integ;
						transmittance *= segTrans;
					} else {
						accumRadiance += transmittance * totalSource * ds;
					}

					if (transmittance < 0.015)
						break;
				}

				t += stepWorld;
			}
		}

		if (transmittance < 0.015 || tBrickEnd >= tExit - 1e-3)
			break;

		tCurr = tBrickEnd;
		if (tMax.x <= tMax.y && tMax.x <= tMax.z) {
			brickCoord.x += stepSign.x;
			tMax.x += tDelta.x;
		} else if (tMax.y <= tMax.z) {
			brickCoord.y += stepSign.y;
			tMax.y += tDelta.y;
		} else {
			brickCoord.z += stepSign.z;
			tMax.z += tDelta.z;
		}

		if (any(brickCoord < 0) || any(brickCoord >= int3(GridBricksAndActive.xyz)))
			break;
	}

	accumRadiance = max(SanitizeFloat3(accumRadiance), 0.0);
	transmittance = saturate(SanitizeFloat(transmittance));
	OutVolumetric[dtid] = float4(accumRadiance, transmittance);
}

#endif
