// Sparse Active-Brick Half-Res Volumetric Raymarcher — DX12 SM 6.6 Async Compute Variant.
//
// Self-contained cs_6_6 shader compiled at runtime via DX12ShaderCache (dxcompiler.dll).
// Features SM 6.6 WaveActiveAllTrue empty-space early-out, Amanatides-Woo 3D brick-skipping DDA,
// physical blackbody fire ramp, Beer-Lambert smoke/steam/frost scattering with Henyey-Greenstein
// phase, coarse directional volumetric self-shadowing, and Reverse-Z soft depth intersection.

static const uint kBrickSize = 16u;
static const uint kEmptyBrickId = 0xFFFFu;
static const float kPi = 3.14159265;

// Mirrors SparseFluidGrid::FluidRaymarchCB in src/Features/SparseVolumetrics/SparseFluidGrid.h (256 bytes).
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

Texture3D<float4> StatePool : register(t0);
Texture3D<uint> IndirectionTable : register(t1);
Texture2D<float> HalfDepthTexture : register(t2);

RWTexture2D<float4> OutVolumetric : register(u0);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

bool IsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeFloat(float v)
{
	return IsFiniteFloat(v) ? v : 0.0;
}

float3 SanitizeFloat3(float3 v)
{
	return float3(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z));
}

float4 SanitizeFloat4(float4 v)
{
	return float4(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z), SanitizeFloat(v.w));
}

float3 SafeNormalize(float3 v, float3 fallback)
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && IsFiniteFloat(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

uint3 PhysicalBrickOrigin(uint physId)
{
	uint bx = physId & 7u;
	uint by = (physId >> 3u) & 7u;
	uint bz = physId >> 6u;
	return uint3(bx, by, bz) * kBrickSize;
}

float4 LoadVirtualFloat4(int3 virtVoxel)
{
	int3 maxVoxel = int3(GridBricksAndActive.xyz * kBrickSize);
	if (any(virtVoxel < 0) || any(virtVoxel >= maxVoxel))
		return float4(0.0, 0.0, 0.0, 0.0);

	uint3 brickCoord = uint3(virtVoxel) >> 4u;
	uint physId = IndirectionTable.Load(int4(int3(brickCoord), 0));
	if (physId == kEmptyBrickId)
		return float4(0.0, 0.0, 0.0, 0.0);

	uint3 localCoord = uint3(virtVoxel) & 15u;
	uint3 atlasCoord = PhysicalBrickOrigin(physId) + localCoord;
	return SanitizeFloat4(StatePool.Load(int4(int3(atlasCoord), 0)));
}

float4 SampleVirtualFloat4Trilinear(float3 virtVoxelCenterCoord)
{
	float3 p = virtVoxelCenterCoord - 0.5;
	int3 v0 = int3(floor(p));
	float3 f = saturate(p - float3(v0));
	int3 maxVoxel = int3(GridBricksAndActive.xyz * kBrickSize);

	if (all(v0 >= 0) && all(v0 + 1 < maxVoxel)) {
		uint3 local0 = uint3(v0) & 15u;
		if (all(local0 < 15u)) {
			uint3 brickCoord = uint3(v0) >> 4u;
			uint physId = IndirectionTable.Load(int4(int3(brickCoord), 0));
			if (physId == kEmptyBrickId)
				return float4(0.0, 0.0, 0.0, 0.0);

			float3 atlasPos = float3(PhysicalBrickOrigin(physId)) + float3(local0) + f + 0.5;
			float3 invAtlasDim = rcp(float3(AtlasBricksAndFrame.xyz * kBrickSize));
			return SanitizeFloat4(StatePool.SampleLevel(SamplerLinearClamp, atlasPos * invAtlasDim, 0.0));
		}
	}

	float4 c000 = LoadVirtualFloat4(v0 + int3(0, 0, 0));
	float4 c100 = LoadVirtualFloat4(v0 + int3(1, 0, 0));
	float4 c010 = LoadVirtualFloat4(v0 + int3(0, 1, 0));
	float4 c110 = LoadVirtualFloat4(v0 + int3(1, 1, 0));
	float4 c001 = LoadVirtualFloat4(v0 + int3(0, 0, 1));
	float4 c101 = LoadVirtualFloat4(v0 + int3(1, 0, 1));
	float4 c011 = LoadVirtualFloat4(v0 + int3(0, 1, 1));
	float4 c111 = LoadVirtualFloat4(v0 + int3(1, 1, 1));

	float4 c00 = lerp(c000, c100, f.x);
	float4 c10 = lerp(c010, c110, f.x);
	float4 c01 = lerp(c001, c101, f.x);
	float4 c11 = lerp(c011, c111, f.x);
	float4 c0 = lerp(c00, c10, f.y);
	float4 c1 = lerp(c01, c11, f.y);
	return SanitizeFloat4(lerp(c0, c1, f.z));
}

float3 BlackbodyFireColor(float temp)
{
	float t = max(temp - 0.42, 0.0);
	if (t <= 1e-4)
		return float3(0.0, 0.0, 0.0);

	float intensity = t * t * (1.25 + 0.55 * t);
	float3 cRed = float3(1.0, 0.08, 0.008);
	float3 cOrange = float3(1.0, 0.38, 0.045);
	float3 cGold = float3(1.0, 0.76, 0.24);
	float3 cWhite = float3(1.0, 0.95, 0.84);

	float3 ramp = lerp(cRed, cOrange, smoothstep(0.0, 0.55, t));
	ramp = lerp(ramp, cGold, smoothstep(0.45, 1.35, t));
	ramp = lerp(ramp, cWhite, smoothstep(1.25, 2.65, t));
	return ramp * min(intensity, 18.0);
}

float3 ComputeMediumAlbedo(float mediumTint)
{
	float3 sootSmoke = float3(0.30, 0.29, 0.28);
	float3 whiteSteam = float3(0.92, 0.94, 0.96);
	float3 frostMist = float3(0.58, 0.84, 1.00);
	if (mediumTint >= 0.0)
		return lerp(sootSmoke, whiteSteam, saturate(mediumTint));
	return lerp(sootSmoke, frostMist, saturate(-mediumTint));
}

float PhaseHenyeyGreenstein(float cosTheta, float g)
{
	float g2 = g * g;
	float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 1e-3);
	return (1.0 - g2) / (4.0 * kPi * denom * sqrt(denom));
}

float InterleavedGradientNoise(float2 pixel, uint frameIndex)
{
	float2 p = pixel + float2(float(frameIndex & 63u) * 5.588238, float(frameIndex & 63u) * 2.173913);
	return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float ToNativeDepth(float standardDepth)
{
#ifdef REVERSE_Z
	return 1.0 - standardDepth;
#else
	return standardDepth;
#endif
}

float ToStandardDepth(float rawDepth)
{
#ifdef REVERSE_Z
	return 1.0 - rawDepth;
#else
	return rawDepth;
#endif
}

float3 ReconstructRelWorldPos(float2 uv, float stdDepth)
{
	float nativeDepth = ToNativeDepth(stdDepth);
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

		float4 st = SampleVirtualFloat4Trilinear(samplePos * invVoxelSize);
		float d = max(st.x, 0.0) * smokeScale;
		opticalDepth += d * kShadowWeights[s] * 0.065;
	}

	return exp(-opticalDepth * shadowStrength);
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	uint2 halfDim = uint2(HalfDimAndFullDim.xy);
	bool inBounds = all(dtid < halfDim);
	if (WaveActiveAllTrue(!inBounds))
		return;

	if (GridBricksAndActive.w == 0u) {
		if (inBounds)
			OutVolumetric[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	float2 uv = (float2(dtid) + 0.5) * InvHalfDimAndInvFullDim.xy;
	float rawDepth = inBounds ? HalfDepthTexture.Load(int3(int2(dtid), 0)) : 1.0;
	float sceneStdDepth = ToStandardDepth(rawDepth);

	float3 pNear = ReconstructRelWorldPos(uv, 0.25);
	float3 rayDir = SafeNormalize(pNear, float3(0.0, 1.0, 0.0));

	float maxRayDist = RenderParams.y;
	float tScene = maxRayDist;
	if (inBounds && sceneStdDepth < 1.0 - 1e-6) {
		float3 surfRel = ReconstructRelWorldPos(uv, sceneStdDepth);
		tScene = min(length(surfRel), maxRayDist);
	}

	float3 rayOrigin = CameraOriginGridAndVoxel.xyz;
	float3 safeDir = float3(
		abs(rayDir.x) > 1e-5 ? rayDir.x : (rayDir.x >= 0.0 ? 1e-5 : -1e-5),
		abs(rayDir.y) > 1e-5 ? rayDir.y : (rayDir.y >= 0.0 ? 1e-5 : -1e-5),
		abs(rayDir.z) > 1e-5 ? rayDir.z : (rayDir.z >= 0.0 ? 1e-5 : -1e-5));
	float3 invDir = rcp(safeDir);

	float tEnter = 0.0;
	float tExit = 0.0;
	bool rayValid = inBounds && IntersectAABB(rayOrigin, invDir, float3(0.0, 0.0, 0.0), GridExtentAndInvVoxel.xyz, tEnter, tExit);
	tEnter = max(tEnter, 1.0);
	tExit = min(tExit, tScene);
	rayValid = rayValid && (tExit > tEnter + 0.5);

	// Wave-coherent early exit when an entire 8x8 tile misses the active virtual brick domain
	if (WaveActiveAllTrue(!rayValid)) {
		if (inBounds)
			OutVolumetric[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	if (!rayValid) {
		if (inBounds)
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

	[loop] for (uint bStep = 0u; bStep < 64u; ++bStep)
	{
		float tBrickEnd = min(min(tMax.x, min(tMax.y, tMax.z)), tExit);
		uint physId = IndirectionTable.Load(int4(brickCoord, 0));

		if (physId != kEmptyBrickId && tBrickEnd > tCurr + 0.05) {
			float t = tCurr + jitter * stepWorld;
			[loop] for (uint m = 0u; m < 40u && t < tBrickEnd; ++m)
			{
				float ds = min(stepWorld, tBrickEnd - t);
				float3 samplePos = rayOrigin + rayDir * (t + 0.5 * ds);
				float4 st = SampleVirtualFloat4Trilinear(samplePos * invVoxelSize);

				float density = max(st.x, 0.0) * smokeScale;
				float temp = max(st.y, 0.0);
				float tint = clamp(st.w, -1.0, 1.0);

				if (density > 1e-3 || temp > 0.42) {
					float softFade = saturate((tScene - (t + 0.5 * ds)) / softDepthRange);
					float sigmaT = (density * 0.0185 + saturate(temp - 0.42) * 0.0085) * softFade;

					float3 emission = BlackbodyFireColor(temp) * (fireIntensity * 0.032 * softFade);
					if (tint < -0.35) {
						emission += float3(0.18, 0.46, 0.78) * (density * saturate(-tint - 0.35) * 0.012 * softFade);
					}

					float3 scatterLight = float3(0.0, 0.0, 0.0);
					if (density > 1e-3) {
						float3 albedo = ComputeMediumAlbedo(tint);
						float shadow = EvaluateSelfShadow(samplePos, lightDir, voxelSize, invVoxelSize, smokeScale, selfShadowStrength);

						float3 belowPos = samplePos - float3(0.0, 0.0, voxelSize * 2.2);
						float belowTemp = SampleVirtualFloat4Trilinear(belowPos * invVoxelSize).y;
						float3 fireBounce = BlackbodyFireColor(max(temp, belowTemp * 0.85)) * (fireIntensity * 0.28);

						float3 incoming = dirLightCol * (shadow * hgPhase) + ambientCol + fireBounce;
						scatterLight = albedo * incoming * (density * 0.0185 * softFade);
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

	OutVolumetric[dtid] = float4(max(SanitizeFloat3(accumRadiance), 0.0), saturate(SanitizeFloat(transmittance)));
}
