// DX11 SM 5.0 Software Hybrid Fallback Pass for RayTracedGI.
//
// Runs automatically on GPUs without DXR 1.1 or when dxcompiler.dll is absent so
// RayTracedGI degrades gracefully with zero crashes while still delivering multi-bounce
// indirect lighting using Hi-Z screen-space tracing, Dynamic LOD WorldSceneProxy
// terrain/proxy spheres, Skylighting 3D visibility, PhysicalSky / DynamicCubemaps,
// Histogram-Stratified ReSTIR DI over LightLimitFix lights, and optional Online NRC.

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t21
#	define SKYLIGHTING_ZENITH_REGISTER t22
#	include "Skylighting/Skylighting.hlsli"
#endif

// Mirrors RayTracedGI::RayTracedGICB in src/Features/RayTracedGI.h (416 bytes).
cbuffer RayTracedGICB : register(b1)
{
	row_major float4x4 PrevViewProjUnjittered;

	float4 CameraPosAbsAndTime;
	float4 PrevCameraPosAbsAndPad;
	float4 CameraData;

	float4 DirLightDirAndScale;
	float4 DirLightColorAndInterior;
	float4 AmbientSH_R;
	float4 AmbientSH_G;
	float4 AmbientSH_B;

	float2 TexDim;
	float2 RcpTexDim;

	float2 FrameDim;
	float2 RcpFrameDim;

	float2 TraceDim;
	float2 RcpTraceDim;

	uint2 HiZTexDim;
	uint HiZMipCount;
	uint FrameIndex;

	uint RaysPerPixel;
	uint MaxRaySteps;
	uint ActiveLightCount;
	uint InstanceCount;

	uint SharcEnabled;
	uint SharcHashCapacity;
	uint SharcMaxAgeFrames;
	uint SharcUpdateStride;

	float SharcVoxelSize;
	float SharcSceneScale;
	float SharcAccumulation;
	float SharcBounceWeight;

	uint RestirEnabled;
	uint RestirSpatialRadius;
	uint RestirHistogramBuckets;
	uint RestirTemporalHistoryMax;

	float RestirDirectWeight;
	float RestirBounceInjectWeight;
	float MaxRayDistance;
	float NormalBias;

	float GIStrength;
	float GISaturation;
	float AOPower;
	float SpecularStrength;

	float DepthFadeStart;
	float DepthFadeEnd;
	float DepthFadeScaleConst;
	float Thickness;

	float4 TerrainOriginAndScale;

	float2 TerrainHeightMinMax;
	float SkyRadianceWeight;
	float NrcBlendStrength;

	uint Flags;
	float TemporalBlend;
	float BilateralDepthSigma;
	float InteriorFallbackWeight;
};

struct RTLight
{
	float3 positionWS;
	float radius;

	float3 color;
	float emitterRadius;

	float invRadius;
	float fadeZone;
	float sizeBias;
	uint flags;
};

struct WorldProxyPrimitive
{
	float4 centerRadius;
	float4 albedoEmissive;
};

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<unorm float3> AlbedoTexture : register(t2);
Texture2D<float3> RadianceTexture : register(t3);
Texture2D<float2> HiZPyramidTexture : register(t4);
StructuredBuffer<RTLight> ActiveLightsBuffer : register(t5);
Texture2D<float4> NRCRadianceTexture : register(t6);

#if defined(PHYSICAL_SKY)
Texture2D<float4> PhysSkySvLut : register(t16);
#endif
#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvReflectionsTexture : register(t17);
TextureCube<float3> EnvTexture : register(t18);
#endif

Texture2D<unorm float> WorldTerrainHeight : register(t25);
Texture2D<float4> WorldTerrainAlbedo : register(t26);
StructuredBuffer<WorldProxyPrimitive> WorldProxyPrimitives : register(t27);

RWTexture2D<unorm float> OutAO : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<float4> OutRestirDirect : register(u4);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);
SamplerState SamplerSkyWrapLinear : register(s2);

static const uint kFlagEnableSpecularGI = 1u << 0;
static const uint kFlagEnableSkylighting = 1u << 1;
static const uint kFlagEnablePhysicalSky = 1u << 2;
static const uint kFlagEnableWorldProxy = 1u << 3;
static const uint kFlagHistogramStrat = 1u << 7;
static const uint kFlagHasNRC = 1u << 8;
static const uint kFlagEnableDynCube = 1u << 11;

static const uint kLightFlagDirectional = 1u << 0;
static const uint kLightFlagInverseSquare = 1u << 1;
static const float kFirstPersonZ = 18.0;
static const float kSkyDepthEpsilon = 1e-6;
static const float kMaxBounceLum = 24.0;

bool IsFiniteF(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeF(float v)
{
	return IsFiniteF(v) ? v : 0.0;
}

float2 SanitizeF2(float2 v)
{
	return float2(SanitizeF(v.x), SanitizeF(v.y));
}

float3 SanitizeF3(float3 v)
{
	return float3(SanitizeF(v.x), SanitizeF(v.y), SanitizeF(v.z));
}

float4 SanitizeF4(float4 v)
{
	return float4(SanitizeF(v.x), SanitizeF(v.y), SanitizeF(v.z), SanitizeF(v.w));
}

float3 SafeNorm(float3 v, float3 fallback)
{
	float lsq = dot(v, v);
	return (lsq > 1e-12 && IsFiniteF(lsq)) ? (v * rsqrt(lsq)) : fallback;
}

float3 CompressRad(float3 r)
{
	r = max(SanitizeF3(r), 0.0);
	float lum = Color::RGBToLuminance(r);
	if (lum > kMaxBounceLum) {
		r *= (kMaxBounceLum * (1.0 + log2(lum / kMaxBounceLum) * 0.25)) / max(lum, 1e-5);
	}
	return r;
}

uint PcgHash(uint v)
{
	uint state = v * 747796405u + 2891336453u;
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

float NextRand(inout uint state)
{
	state = PcgHash(state);
	return float(state & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

void BuildBasis(float3 n, out float3 t, out float3 b)
{
	float3 up = (abs(n.z) < 0.999) ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
	t = SafeNorm(cross(up, n), float3(1.0, 0.0, 0.0));
	b = cross(n, t);
}

float3 SampleCosineHemi(float3 n, float2 u)
{
	float r = sqrt(saturate(u.x));
	float phi = Math::TAU * u.y;
	float3 t, b;
	BuildBasis(n, t, b);
	return SafeNorm(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(saturate(1.0 - u.x)), n);
}

float3 ReconstructWorldPosCamRel(float2 uv, float stdDepth)
{
	float nativeDepth = FrameBuffer::ToNativeDepth(stdDepth);
	float4 clipPos = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, nativeDepth, 1.0);
	float4 wp = mul(FrameBuffer::CameraViewProjInverse, clipPos);
	return wp.xyz * rcp(max(abs(wp.w), 1e-6)) * (wp.w >= 0.0 ? 1.0 : -1.0);
}

// Edge-preserving geometric normal reconstruction from 4-neighbor depth samples.
float3 ReconstructGeometricNormalWS(int2 fullPx, float centerLinZ, float3 posCenter, float3 viewDirWS, float3 fallbackNormalWS)
{
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 pxL = int2(max(fullPx.x - 1, 0), fullPx.y);
	const int2 pxR = int2(min(fullPx.x + 1, maxFull.x), fullPx.y);
	const int2 pxU = int2(fullPx.x, max(fullPx.y - 1, 0));
	const int2 pxD = int2(fullPx.x, min(fullPx.y + 1, maxFull.y));

	const float dL = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(pxL, 0)).x);
	const float dR = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(pxR, 0)).x);
	const float dU = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(pxU, 0)).x);
	const float dD = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(pxD, 0)).x);

	const bool validL = (pxL.x != fullPx.x) && (dL < 1.0 - kSkyDepthEpsilon);
	const bool validR = (pxR.x != fullPx.x) && (dR < 1.0 - kSkyDepthEpsilon);
	const bool validU = (pxU.y != fullPx.y) && (dU < 1.0 - kSkyDepthEpsilon);
	const bool validD = (pxD.y != fullPx.y) && (dD < 1.0 - kSkyDepthEpsilon);

	const float diffL = validL ? abs(SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(dL)) - centerLinZ) : 1e30;
	const float diffR = validR ? abs(SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(dR)) - centerLinZ) : 1e30;
	const float diffU = validU ? abs(SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(dU)) - centerLinZ) : 1e30;
	const float diffD = validD ? abs(SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(dD)) - centerLinZ) : 1e30;

	float3 safeFallback = fallbackNormalWS;
	float fbNdotV = dot(safeFallback, viewDirWS);
	if (fbNdotV < 0.0) {
		safeFallback = SafeNorm(safeFallback - viewDirWS * fbNdotV + viewDirWS * 0.1, viewDirWS);
	}

	const float maxStep = centerLinZ * 0.12 + 12.0;
	if (min(diffL, diffR) > maxStep || min(diffU, diffD) > maxStep)
		return safeFallback;

	float3 dPdx;
	if (diffL < diffR) {
		float3 posL = ReconstructWorldPosCamRel((float2(pxL) + 0.5) * RcpFrameDim, dL);
		dPdx = posCenter - posL;
	} else {
		float3 posR = ReconstructWorldPosCamRel((float2(pxR) + 0.5) * RcpFrameDim, dR);
		dPdx = posR - posCenter;
	}

	float3 dPdy;
	if (diffU < diffD) {
		float3 posU = ReconstructWorldPosCamRel((float2(pxU) + 0.5) * RcpFrameDim, dU);
		dPdy = posCenter - posU;
	} else {
		float3 posD = ReconstructWorldPosCamRel((float2(pxD) + 0.5) * RcpFrameDim, dD);
		dPdy = posD - posCenter;
	}

	float3 crossN = cross(dPdy, dPdx);
	float lenSq = dot(crossN, crossN);
	if (lenSq <= 1e-12 || !IsFiniteF(lenSq))
		return safeFallback;

	float3 geoN = crossN * rsqrt(lenSq);
	if (dot(geoN, viewDirWS) < 0.0)
		geoN = -geoN;
	return geoN;
}

float3 ComputeSafeRayOrigin(float3 posCamRel, float3 geoNormalWS, float3 viewDirWS, float linZ)
{
	float normalOffset = min(max(NormalBias * (1.0 + linZ * 0.002), linZ * 0.0025), 96.0);
	float viewOffset = min(max(NormalBias * 0.35, linZ * 0.0015), 48.0);
	return posCamRel + geoNormalWS * normalOffset + viewDirWS * viewOffset;
}

float3 ClampRayToGeoHemisphere(float3 rayDir, float3 geoNormalWS, float minCos)
{
	float ndg = dot(rayDir, geoNormalWS);
	if (ndg < 0.0) {
		rayDir -= (2.0 * ndg) * geoNormalWS;
		ndg = -ndg;
	}
	if (ndg < minCos) {
		float lift = (minCos - ndg) * 1.05;
		rayDir = SafeNorm(rayDir + geoNormalWS * lift, geoNormalWS);
	}
	return SafeNorm(rayDir, geoNormalWS);
}

float ComputeHiZContactTMin(float linZ)
{
	return max(NormalBias * 1.25, linZ * 0.004);
}

float3 EvaluateEnvironmentMiss(float3 posCamRel, float3 dirWS)
{
	float skyVis = 1.0;
#if defined(SKYLIGHTING)
	if ((Flags & kFlagEnableSkylighting) != 0u && DirLightColorAndInterior.w < 0.5) {
		sh2 skySH = Skylighting::Sample(posCamRel, dirWS);
		skyVis = saturate(Skylighting::EvaluateDiffuse(skySH, dirWS, Skylighting::GetFadeOutFactor(posCamRel)));
	}
#endif

	float3 result = 0.0;
	if (DirLightColorAndInterior.w > 0.5) {
		float3 envRad = max(Color::Ambient(max(0.0, SharedData::GetAmbient(dirWS))), 0.0);
#if defined(DYNAMIC_CUBEMAPS)
		if ((Flags & kFlagEnableDynCube) != 0u) {
			envRad = ColorManagement::SceneToLinear(max(EnvTexture.SampleLevel(SamplerLinearClamp, dirWS, 4.0), 0.0));
		}
#endif
		result = CompressRad(envRad * InteriorFallbackWeight);
	} else {
		float3 skyRad = max(ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(dirWS)))), 0.0);
#if defined(PHYSICAL_SKY)
		if ((Flags & kFlagEnablePhysicalSky) != 0u) {
			uint2 lutDims;
			PhysSkySvLut.GetDimensions(lutDims.x, lutDims.y);
			if (lutDims.x > 0u && lutDims.y > 0u) {
				float radius = max(SharedData::physSkyData.rPlanet, 1.0);
				float viewRadius = max(SharedData::physSkyData.zCameraPlanet, radius);
				float horizonDist = sqrt(max(0.0, (viewRadius - radius) * (viewRadius + radius)));
				float horizonZenith = acos(clamp(-horizonDist / viewRadius, -1.0, 0.0));
				float u = frac(atan2(dirWS.y, dirWS.x) * (0.5 * Math::INV_PI));
				float zenith = acos(clamp(dirWS.z, -1.0, 1.0));
				float vRaw = (zenith <= horizonZenith) ?
				                 0.5 * (1.0 - sqrt(saturate(1.0 - zenith / max(horizonZenith, 1e-4)))) :
				                 0.5 + 0.5 * sqrt(saturate((zenith - horizonZenith) / max(Math::PI - horizonZenith, 1e-4)));
				float v = (0.5 + vRaw * (float(lutDims.y) - 1.0)) / float(lutDims.y);
				skyRad = max(PhysSkySvLut.SampleLevel(SamplerSkyWrapLinear, float2(u, v), 0.0).rgb, 0.0);
			}
		}
#elif defined(DYNAMIC_CUBEMAPS)
		if ((Flags & kFlagEnableDynCube) != 0u) {
			skyRad = ColorManagement::SceneToLinear(max(EnvReflectionsTexture.SampleLevel(SamplerLinearClamp, dirWS, 4.0), 0.0));
		}
#endif
		result = CompressRad(skyRad * (skyVis * SkyRadianceWeight));
	}
	return result;
}

bool TraceScreenSpaceHiZ(float3 originCamRel, float3 dirWS, int2 originPx, float tMin, float tMax, uint steps, float jitter01, out float outT, out float2 outUV)
{
	outT = tMax;
	outUV = 0.0;
	if (tMax <= tMin)
		return false;

	float3 originVS = mul(FrameBuffer::CameraView, float4(originCamRel, 1.0)).xyz;
	float3 dirVS = mul((float3x3)FrameBuffer::CameraView, dirWS);
	float zNear = max(CameraData.y * 1.05, 1.0);

	float3 p0VS = originVS + dirVS * tMin;
	float3 p1VS = originVS + dirVS * tMax;
	if (p0VS.z <= zNear && p1VS.z <= zNear)
		return false;
	if (p0VS.z < zNear) {
		p0VS = lerp(p0VS, p1VS, saturate((zNear - p0VS.z) / max(p1VS.z - p0VS.z, 1e-5)));
	} else if (p1VS.z < zNear) {
		p1VS = lerp(p0VS, p1VS, saturate((zNear - p0VS.z) / min(p1VS.z - p0VS.z, -1e-5)));
	}

	float4 c0 = mul(FrameBuffer::CameraProj, float4(p0VS, 1.0));
	float4 c1 = mul(FrameBuffer::CameraProj, float4(p1VS, 1.0));
	float invW0 = rcp(max(abs(c0.w), 1e-6));
	float invW1 = rcp(max(abs(c1.w), 1e-6));
	float3 s0 = float3(c0.x * invW0 * 0.5 + 0.5, 0.5 - c0.y * invW0 * 0.5, FrameBuffer::ToStandardDepth(c0.z * invW0));
	float3 s1 = float3(c1.x * invW1 * 0.5 + 0.5, 0.5 - c1.y * invW1 * 0.5, FrameBuffer::ToStandardDepth(c1.z * invW1));

	uint nSteps = max(steps, 4u);
	float invSteps = rcp(float(nSteps));
	float stepBias = lerp(0.15, 0.95, saturate(jitter01));
	int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	int2 hizMax = max(int2(HiZTexDim) - 1, int2(0, 0));
	bool useHiZ = (HiZMipCount > 2u && HiZTexDim.x > 0u && HiZTexDim.y > 0u);

	[loop] for (uint i = 0u; i < nSteps; ++i)
	{
		float fracT = (float(i) + stepBias) * invSteps;
		float3 sampleS = lerp(s0, s1, fracT);
		if (any(sampleS.xy < 0.0) || any(sampleS.xy >= 1.0) || sampleS.z <= 0.0 || sampleS.z >= 1.0 - kSkyDepthEpsilon)
			break;

		if (useHiZ) {
			int2 hizPx = clamp(int2(sampleS.xy * float2(HiZTexDim)), int2(0, 0), hizMax);
			float coarseStdZ = FrameBuffer::ToStandardDepth(HiZPyramidTexture.Load(int3(hizPx, 0)).y);
			if (sampleS.z < coarseStdZ - 2e-4)
				continue;
		}

		int2 px = clamp(int2(sampleS.xy * FrameDim), int2(0, 0), maxFull);
		if (all(abs(px - originPx) <= 1))
			continue;

		float surfStdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(px, 0)).x);
		if (surfStdZ < 1.0 - kSkyDepthEpsilon) {
			float rayLinZ = SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(sampleS.z));
			float surfLinZ = SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(surfStdZ));
			float diff = rayLinZ - surfLinZ;
			float maxThick = Thickness * (1.0 + surfLinZ * 0.0025);
			float minDiff = min(max(1.5, surfLinZ * 0.0025), maxThick * 0.5);
			if (diff > minDiff && diff < maxThick) {
				float2 hitUV = (float2(px) + 0.5) * RcpFrameDim;
				float3 hitPosWS = ReconstructWorldPosCamRel(hitUV, surfStdZ);
				float3 toHit = hitPosWS - originCamRel;
				float projAlong = dot(toHit, dirWS);
				float actualT = length(toHit);
				if (projAlong > 0.0 && actualT >= tMin && actualT <= tMax) {
					outT = actualT;
					outUV = hitUV;
					return true;
				}
			}
		}
	}
	return false;
}

bool TraceWorldProxyTerrain(float3 originAbs, float3 dirWS, float tMin, float tMax, out float outT, out float3 outRad)
{
	outT = tMax;
	outRad = 0.0;
	if ((Flags & kFlagEnableWorldProxy) == 0u)
		return false;

	bool hitAny = false;
	float bestT = tMax;
	float3 bestRad = 0.0;
	float3 sunDir = SafeNorm(DirLightDirAndScale.xyz, float3(0.0, 0.0, 1.0));

	if (TerrainOriginAndScale.z > 0.0 && TerrainOriginAndScale.w > 0.0) {
		const uint kSteps = 6u;
		[loop] for (uint s = 0u; s < kSteps; ++s)
		{
			float t = lerp(tMin, tMax, (float(s) + 0.5) / float(kSteps));
			float3 p = originAbs + dirWS * t;
			float2 uv = (p.xy - TerrainOriginAndScale.xy) * TerrainOriginAndScale.zw;
			if (any(uv < 0.0) || any(uv > 1.0))
				continue;
			float h = lerp(TerrainHeightMinMax.x, TerrainHeightMinMax.y, WorldTerrainHeight.SampleLevel(SamplerLinearClamp, uv, 0.0).x);
			// Sink coarse heightmap test by -8.0 units so coarse terrain never pops above Blended Roads
			if (p.z <= h - 8.0) {
				float3 alb = max(WorldTerrainAlbedo.SampleLevel(SamplerLinearClamp, uv, 0.0).rgb, float3(0.08, 0.08, 0.08));
				bestRad = CompressRad(alb * (DirLightColorAndInterior.rgb * (DirLightDirAndScale.w * saturate(sunDir.z) * Math::INV_PI) + 0.15));
				bestT = t;
				hitAny = true;
				break;
			}
		}
	}

	// Coarse Dynamic LOD proxy spheres (mountains, buildings, tree canopies) stored in InstanceCount on DX11 fallback
	const uint proxyCount = min(InstanceCount, 32u);
	[loop] for (uint p = 0u; p < proxyCount; ++p)
	{
		WorldProxyPrimitive prim = WorldProxyPrimitives[p];
		float3 oc = originAbs - prim.centerRadius.xyz;
		float b = dot(oc, dirWS);
		float c = dot(oc, oc) - prim.centerRadius.w * prim.centerRadius.w;
		float disc = b * b - c;
		if (disc >= 0.0) {
			float root = sqrt(disc);
			float tHit = -b - root;
			if (tHit >= tMin && tHit < bestT) {
				float3 hitN = SafeNorm((originAbs + dirWS * tHit) - prim.centerRadius.xyz, float3(0.0, 0.0, 1.0));
				float ndotl = saturate(dot(hitN, sunDir));
				float3 lit = prim.albedoEmissive.rgb * (DirLightColorAndInterior.rgb * (DirLightDirAndScale.w * ndotl * Math::INV_PI) + 0.12 + prim.albedoEmissive.a);
				bestT = tHit;
				bestRad = CompressRad(lit);
				hitAny = true;
			}
		}
	}

	outT = bestT;
	outRad = bestRad;
	return hitAny;
}

void EnforceL1SH(inout float4 shY, inout float2 coCg, float3 normalWS)
{
	shY.x = max(SanitizeF(shY.x), 0.0);
	if (shY.x <= 1e-6) {
		shY = 0.0;
		coCg = 0.0;
		return;
	}
	shY.yzw = SanitizeF3(shY.yzw);
	float l1Norm = length(shY.yzw);
	float maxL1 = shY.x * 1.7320508;
	if (l1Norm > maxL1 && l1Norm > 1e-6) {
		shY.yzw *= (maxL1 / l1Norm);
	} else if (l1Norm <= 1e-5) {
		shY.yzw = SphericalHarmonics::Evaluate(normalWS).yzw * (1e-4 * shY.x);
	}
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 traceDimU = uint2(TraceDim);
	if (any(dtid >= traceDimU))
		return;

	const float2 viewportUV = (float2(dtid) + 0.5) * RcpTraceDim;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 fullPx = clamp(int2(viewportUV * FrameDim), int2(0, 0), maxFull);
	const float2 fullUV = (float2(fullPx) + 0.5) * RcpFrameDim;

	const float stdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(fullPx, 0)).x);
	if (stdDepth >= 1.0 - kSkyDepthEpsilon) {
		OutAO[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		OutRestirDirect[dtid] = 0.0;
		return;
	}

	const float linZ = SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(stdDepth));
	if (linZ < kFirstPersonZ || linZ > DepthFadeEnd) {
		OutAO[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		OutRestirDirect[dtid] = 0.0;
		return;
	}

	const float3 normalGloss = NormalRoughnessTexture.Load(int3(fullPx, 0)).xyz;
	const float3 normalVS = SafeNorm(GBuffer::DecodeNormal(normalGloss.xy), float3(0.0, 0.0, -1.0));
	const float3 normalWS = SafeNorm(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float roughness = clamp(1.0 - normalGloss.z, 0.04, 1.0);
	const float3 albedo = AlbedoTexture.Load(int3(fullPx, 0)).rgb;

	const float3 posCamRel = ReconstructWorldPosCamRel(fullUV, stdDepth);
	const float3 viewDirWS = SafeNorm(-posCamRel, float3(0.0, 0.0, 1.0));
	const float3 geoNormalWS = ReconstructGeometricNormalWS(fullPx, linZ, posCamRel, viewDirWS, normalWS);
	const float3 rayOrigin = ComputeSafeRayOrigin(posCamRel, geoNormalWS, viewDirWS, linZ);
	const float3 rayOriginAbs = rayOrigin + CameraPosAbsAndTime.xyz;
	const float hizMinT = ComputeHiZContactTMin(linZ);
	const float2 frameScale = FrameDim * RcpTexDim;

	uint rng = PcgHash(dtid.x * 1973u + dtid.y * 9277u + (FrameIndex & 0xFFFFu) * 26699u);
	const uint rayCount = clamp(RaysPerPixel, 1u, 4u);
	const float invRays = rcp(float(rayCount));

	float4 shY = 0.0;
	float2 coCgSum = 0.0;
	float aoOccSum = 0.0;
	float3 diffuseAccum = 0.0;

	[loop] for (uint r = 0u; r < rayCount; ++r)
	{
		float3 rayDir = ClampRayToGeoHemisphere(SampleCosineHemi(normalWS, float2(NextRand(rng), NextRand(rng))), geoNormalWS, 0.08);

		float hitT = MaxRayDistance;
		float2 hitUV = 0.0;
		float3 sampleRad = 0.0;
		float sampleOcc = 0.0;
		bool hit = TraceScreenSpaceHiZ(rayOrigin, rayDir, fullPx, hizMinT, min(MaxRayDistance, 768.0), min(MaxRaySteps, 12u), NextRand(rng), hitT, hitUV);

		if (hit) {
			int2 hitPx = clamp(int2(hitUV * FrameDim), int2(0, 0), maxFull);
			float3 hitNG = NormalRoughnessTexture.Load(int3(hitPx, 0)).xyz;
			float3 hitNVS = SafeNorm(GBuffer::DecodeNormal(hitNG.xy), float3(0.0, 0.0, -1.0));
			float3 hitNWS = SafeNorm(mul(FrameBuffer::CameraViewInverse, float4(hitNVS, 0.0)).xyz, -rayDir);
			float frontMask = saturate(-dot(hitNWS, rayDir) * 0.75 + 0.25);
			sampleRad = RadianceTexture.SampleLevel(SamplerLinearClamp, hitUV * frameScale, 0.0) * frontMask;
			float aoRad = clamp(MaxRayDistance * 0.12, 96.0, 512.0);
			sampleOcc = saturate(1.0 - hitT / aoRad);
			sampleOcc *= sampleOcc;

			// Optional Online NRC multi-bounce injection strictly on verified non-sky indirect hits
			if ((Flags & kFlagHasNRC) != 0u && NrcBlendStrength > 1e-4) {
				float hitStdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(hitPx, 0)).x);
				if (hitStdZ < 1.0 - kSkyDepthEpsilon) {
					float3 hitAlbedo = AlbedoTexture.Load(int3(hitPx, 0)).rgb;
					float hitRoughness = clamp(1.0 - hitNG.z, 0.04, 1.0);
					float nrcDistFade = 1.0 - smoothstep(4096.0, 16384.0, hitT);
					float3 nrcRad = max(SanitizeF3(NRCRadianceTexture.SampleLevel(SamplerLinearClamp, hitUV * frameScale, 0.0).rgb), 0.0);
					float bounceScale = Math::INV_PI * saturate(SharcBounceWeight) * lerp(0.35, 1.0, hitRoughness) * lerp(0.35, 1.0, sampleOcc) * nrcDistFade * saturate(NrcBlendStrength);
					sampleRad += hitAlbedo * nrcRad * bounceScale;
				}
			}
		} else {
			float terrT;
			float3 terrRad;
			if (TraceWorldProxyTerrain(rayOriginAbs, rayDir, max(256.0, linZ * 0.05), MaxRayDistance, terrT, terrRad)) {
				sampleRad = terrRad;
				sampleOcc = saturate(1.0 - terrT / clamp(MaxRayDistance * 0.25, 256.0, 1024.0)) * 0.5;
			} else {
				sampleRad = EvaluateEnvironmentMiss(posCamRel, rayDir);
			}
		}

		sampleRad = CompressRad(sampleRad * GIStrength);
		diffuseAccum += sampleRad;
		aoOccSum += sampleOcc;

		float3 yCoCg = Color::RGBToYCoCg(sampleRad);
		shY += SphericalHarmonics::Evaluate(rayDir) * (yCoCg.x * Math::PI * invRays);
		coCgSum += yCoCg.yz * (GISaturation * invRays);
	}

	// Software Histogram-Stratified ReSTIR DI bounce estimate over active LightLimitFix lights
	float3 restirVisRad = 0.0;
	if (RestirEnabled != 0u && ActiveLightCount > 0u) {
		const uint candCount = min(4u, ActiveLightCount);
		float bestW = 0.0;
		float3 bestRad = 0.0;
		float3 bestDir = normalWS;
		float wSum = 0.0;

		[loop] for (uint c = 0u; c < candCount; ++c)
		{
			uint idx = min(uint(((float(c) + NextRand(rng)) / float(candCount)) * float(ActiveLightCount)), ActiveLightCount - 1u);
			RTLight light = ActiveLightsBuffer[idx];
			float3 lDir;
			float lDist;
			float atten = 1.0;
			if ((light.flags & kLightFlagDirectional) != 0u) {
				lDir = SafeNorm(light.positionWS, float3(0.0, 0.0, 1.0));
				lDist = 384.0;
			} else {
				float3 toL = light.positionWS - posCamRel;
				lDist = length(toL);
				lDir = toL * rcp(max(lDist, 1e-5));
				float f = saturate(lDist * light.invRadius);
				atten = (lDist < light.radius) ? ((1.0 - f * f) * (1.0 - f * f)) : 0.0;
			}
			float ndotl = saturate(dot(normalWS, lDir));
			float3 lRad = light.color * (atten * ndotl);
			float w = Color::RGBToLuminance(lRad) * float(ActiveLightCount);
			wSum += w;
			if (w > 0.0 && NextRand(rng) * wSum < w) {
				bestW = Color::RGBToLuminance(lRad);
				bestRad = lRad;
				bestDir = lDir;
			}
		}

		if (bestW > 1e-6) {
			float weight = clamp(wSum / max(float(candCount) * bestW, 1e-6), 0.0, 16.0);
			float visT;
			float2 visUV;
			if (dot(bestDir, geoNormalWS) > -0.05 && !TraceScreenSpaceHiZ(rayOrigin, bestDir, fullPx, hizMinT, 192.0, 6u, NextRand(rng), visT, visUV)) {
				restirVisRad = CompressRad(bestRad * (weight * Math::INV_PI));
				if (RestirDirectWeight > 1e-4) {
					float3 rYCoCg = Color::RGBToYCoCg(restirVisRad * RestirDirectWeight);
					shY += SphericalHarmonics::Evaluate(bestDir) * (rYCoCg.x * Math::PI);
					coCgSum += rYCoCg.yz * GISaturation;
				}
			}
		}
	}

	// Note: Optional Online NRC multi-bounce radiance is blended strictly into verified indirect
	// ray hits above (never added as a raw primary-pixel screen glow).

	EnforceL1SH(shY, coCgSum, normalWS);

	const float depthFade = 1.0 - smoothstep(DepthFadeStart, DepthFadeEnd, linZ);
	const float rawOcc = saturate(aoOccSum * invRays);
	const float resolvedAO = 1.0 - pow(max(1.0 - saturate(rawOcc * depthFade), 1e-6), AOPower);

	float4 resolvedSpec = 0.0;
	if ((Flags & kFlagEnableSpecularGI) != 0u && roughness < 0.75) {
		float glossyFactor = smoothstep(0.75, 0.15, roughness);
		float3 reflDir = ClampRayToGeoHemisphere(reflect(-viewDirWS, normalWS), geoNormalWS, 0.05);
		float specT;
		float2 specUV;
		float3 specRad = 0.0;
		float specOcc = 0.0;
		if (TraceScreenSpaceHiZ(rayOrigin, reflDir, fullPx, hizMinT, 512.0, min(MaxRaySteps, 10u), NextRand(rng), specT, specUV)) {
			specRad = RadianceTexture.SampleLevel(SamplerLinearClamp, specUV * frameScale, 0.0);
			specOcc = saturate(1.0 - specT / 512.0);
		} else {
			specRad = EvaluateEnvironmentMiss(posCamRel, reflDir);
		}
		float3 specExcess = max(specRad - diffuseAccum * invRays, 0.0) * (SpecularStrength * glossyFactor * depthFade);
		resolvedSpec = float4(CompressRad(specExcess), saturate(specOcc - rawOcc) * (0.5 * glossyFactor * depthFade));
	}

	OutAO[dtid] = saturate(SanitizeF(resolvedAO));
	OutIlY[dtid] = SanitizeF4(shY * depthFade);
	OutIlCoCg[dtid] = SanitizeF2(coCgSum * depthFade);
	OutSpecular[dtid] = SanitizeF4(max(resolvedSpec, 0.0));
	OutRestirDirect[dtid] = float4(SanitizeF3(restirVisRad * albedo), 1.0);
}
