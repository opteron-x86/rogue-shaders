// Shared DX12 SM 6.6+ Definitions for RayTracedGI (DXR 1.1 RayQuery + SHaRC + ReSTIR DI).
//
// 100% clean-room GPL-3.0/MIT, strictly self-contained for DXC cs_6_6 (zero FXC-only
// cbuffer-in-namespace includes, explicit static_assert-verified CB layouts, single-plane
// R32_FLOAT shared depth, and IEEE-754 finite checks).

#ifndef __RAY_TRACED_GI_SM66_HLSLI__
#define __RAY_TRACED_GI_SM66_HLSLI__

// Mirrors RayTracedGI::RayTracedGICB in src/Features/RayTracedGI.h (416 bytes).
cbuffer RayTracedGICB : register(b1)
{
	row_major float4x4 PrevViewProjUnjittered;  // 64B (rows 0-3)

	float4 CameraPosAbsAndTime;     // xyz = absolute camera world pos, w = timer
	float4 PrevCameraPosAbsAndPad;  // xyz = previous absolute camera world pos, w = unused
	float4 CameraData;              // x = far, y = near, z = far-near, w = far*near

	float4 DirLightDirAndScale;       // xyz = sun/moon dir WS, w = enabled scale
	float4 DirLightColorAndInterior;  // rgb = linear sun/moon radiance, w = InInterior (0 or 1)
	float4 AmbientSH_R;               // L1 SH ambient red (matches SharedDataCB::AmbientSHR)
	float4 AmbientSH_G;               // L1 SH ambient green
	float4 AmbientSH_B;               // L1 SH ambient blue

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

	float4 TerrainOriginAndScale;  // originX, originY, invExtentX, invExtentY

	float2 TerrainHeightMinMax;
	float SkyRadianceWeight;
	float NrcBlendStrength;

	uint Flags;  // bit0=SpecGI, bit1=Skylighting, bit2=PhysSky, bit3=WorldProxy, bit4=UseDXR, bit5=ResetHist, bit6=ResetSharc, bit7=HistStrat, bit8=HasNRC, bit9=HalfRes, bit10=ReverseZ
	float TemporalBlend;
	float BilateralDepthSigma;
	float InteriorFallbackWeight;
};

// Mirrors globals::FrameBuffer in src/Globals.h (verified by static_assert in RayTracedGI.cpp).
cbuffer PerFrameCB : register(b12)
{
	row_major float4x4 CameraView : packoffset(c0);
	row_major float4x4 CameraProj : packoffset(c4);
	row_major float4x4 CameraViewInverse : packoffset(c28);
	row_major float4x4 CameraViewProjInverse : packoffset(c32);
};

// Mirrors DX12RayTracing::RTInstanceInfo (32 bytes).
struct RTInstanceInfo
{
	float3 albedo;
	float emissive;

	uint kind;   // 0 = NearFieldProxy, 1 = Terrain, 2 = StaticMesh, 3 = CoarseProxy
	uint flags;  // bit0 = DoubleSided, bit1 = Foliage, bit2 = Emissive
	float roughness;
	float boundingRadius;
};

// Mirrors RayTracedGI::RTLight (48 bytes).
struct RTLight
{
	float3 positionWS;  // Camera-relative world position (or unit direction when type == 1 directional)
	float radius;       // Light influence radius (or emitter half-angle for directional)

	float3 color;         // Linear HDR radiance
	float emitterRadius;  // Physical emitter sphere/disk radius for soft shadows

	float invRadius;
	float fadeZone;
	float sizeBias;
	uint flags;  // bit0 = Directional, bit1 = InverseSquare, bit2 = AreaLight
};

// Mirrors RayTracedGI::RestirReservoir (32 bytes).
struct RestirReservoir
{
	uint lightIndex;  // Index into ActiveLightsBuffer (0xFFFFFFFFu = invalid/empty)
	float wSum;       // Unbiased RIS weight sum
	float weightW;    // Final reservoir weight W = wSum / max(M * targetPdf, eps)
	uint M;           // Number of candidate samples combined

	float3 samplePosWS;  // Sampled emitter point (camera-relative WS) or direction (directional)
	float targetPdf;     // Cached target PDF p_hat(y)
};

// Unified descriptor bindings across all RayTracedGI SM 6.6 passes:
RaytracingAccelerationStructure SceneTLAS : register(t0);
Texture2D<float> DepthTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<unorm float3> AlbedoTexture : register(t3);
Texture2D<float3> RadianceTexture : register(t4);
Texture2D<float2> HiZPyramidTexture : register(t5);
Texture2D<float2> MotionVectorTexture : register(t6);
StructuredBuffer<RTInstanceInfo> InstanceInfoBuffer : register(t7);
StructuredBuffer<RTLight> ActiveLightsBuffer : register(t8);
StructuredBuffer<RestirReservoir> InputReservoirs : register(t9);
Texture2D<float4> NRCRadianceTexture : register(t10);
Texture2D<float> PrevDepthTexture : register(t11);

RWStructuredBuffer<uint2> SharcKeys : register(u0);      // (keyLo, keyHi); keyLo == 0 means empty slot
RWStructuredBuffer<uint4> SharcAccum : register(u1);     // Fixed-point atomic (R, G, B, sampleCount)
RWStructuredBuffer<uint2> SharcResolved : register(u2);  // x = f16(R,G), y = f16(B) | (packedAgeSamples << 16)
RWStructuredBuffer<uint> SharcStats : register(u3);      // [0]=occupied, [1]=updated, [2]=evicted, [3]=collisions
RWStructuredBuffer<RestirReservoir> OutReservoirs : register(u4);
RWTexture2D<float4> OutRestirDirect : register(u5);
RWTexture2D<unorm float> OutAO : register(u6);
RWTexture2D<float4> OutIlY : register(u7);
RWTexture2D<float2> OutIlCoCg : register(u8);
RWTexture2D<float4> OutSpecular : register(u9);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

// Flag bit helpers
static const uint kFlagEnableSpecularGI = 1u << 0;
static const uint kFlagEnableSkylighting = 1u << 1;
static const uint kFlagEnablePhysicalSky = 1u << 2;
static const uint kFlagEnableWorldProxy = 1u << 3;
static const uint kFlagUseDXR = 1u << 4;
static const uint kFlagResetHistory = 1u << 5;
static const uint kFlagResetSharc = 1u << 6;
static const uint kFlagHistogramStrat = 1u << 7;
static const uint kFlagHasNRC = 1u << 8;
static const uint kFlagHalfRes = 1u << 9;
static const uint kFlagReverseZ = 1u << 10;

static const uint kLightFlagDirectional = 1u << 0;
static const uint kLightFlagInverseSquare = 1u << 1;
static const uint kLightFlagArea = 1u << 2;

static const float kPi = 3.14159265359;
static const float kTwoPi = 6.28318530718;
static const float kInvPi = 0.31830988618;
static const float kFirstPersonZ = 18.0;
static const float kSkyDepthEpsilon = 1e-6;
static const float kMaxBounceLuminance = 24.0;
static const float kSharcFixedScale = 512.0;
static const float kSharcInvFixedScale = 1.0 / 512.0;
static const uint kSharcMaxProbe = 8u;
static const uint kInvalidLight = 0xFFFFFFFFu;

// IEEE-754 finite checks (never stripped by compiler optimizations)
bool IsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeFloat(float v)
{
	return IsFiniteFloat(v) ? v : 0.0;
}

float2 SanitizeFloat2(float2 v)
{
	return float2(SanitizeFloat(v.x), SanitizeFloat(v.y));
}

float3 SanitizeFloat3(float3 v)
{
	return float3(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z));
}

float4 SanitizeFloat4(float4 v)
{
	return float4(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z), SanitizeFloat(v.w));
}

float3 SafeNormalize(float3 v, float3 fallback = float3(0.0, 0.0, 1.0))
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && IsFiniteFloat(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

float RGBToLuminance(float3 color)
{
#if defined(ENABLE_ACESCG)
	return dot(color, float3(0.2722287168, 0.6740817658, 0.0536895174));
#else
	return dot(color, float3(0.2125, 0.7154, 0.0721));
#endif
}

float3 RGBToYCoCg(float3 color)
{
	float tmp = 0.25 * (color.r + color.b);
	return float3(tmp + 0.5 * color.g, 0.5 * (color.r - color.b), -tmp + 0.5 * color.g);
}

float3 YCoCgToRGB(float3 ycocg)
{
	float tmp = ycocg.x - ycocg.z;
	return float3(tmp + ycocg.y, ycocg.x + ycocg.z, tmp - ycocg.y);
}

float3 CompressRadiance(float3 rad)
{
	rad = max(SanitizeFloat3(rad), 0.0);
	float lum = RGBToLuminance(rad);
	if (lum > kMaxBounceLuminance) {
		float compressed = kMaxBounceLuminance * (1.0 + log2(lum / kMaxBounceLuminance) * 0.25);
		rad *= compressed / max(lum, 1e-5);
	}
	return rad;
}

float ToStandardDepth(float rawDepth)
{
	return ((Flags & kFlagReverseZ) != 0u) ? (1.0 - rawDepth) : rawDepth;
}

float ToNativeDepth(float stdDepth)
{
	return ((Flags & kFlagReverseZ) != 0u) ? (1.0 - stdDepth) : stdDepth;
}

float StandardDepthToLinear(float stdDepth)
{
	float nativeDepth = ToNativeDepth(stdDepth);
	if ((Flags & kFlagReverseZ) != 0u) {
		return CameraData.w / max(nativeDepth * CameraData.z + CameraData.y, 1e-6);
	}
	return CameraData.w / max(-nativeDepth * CameraData.z + CameraData.x, 1e-6);
}

float GetDepthFade(float linearDepth)
{
	float t = saturate((linearDepth - DepthFadeStart) * DepthFadeScaleConst);
	return t * t * (3.0 - 2.0 * t);
}

float ApplyAOPower(float rawOcclusion)
{
	return 1.0 - pow(max(1.0 - saturate(rawOcclusion), 1e-6), AOPower);
}

// Matches GBuffer::DecodeNormal in package/Shaders/Common/GBuffer.hlsli.
float3 DecodeGBufferNormalVS(float2 f)
{
	f = f * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return -SafeNormalize(n, float3(0.0, 0.0, 1.0));
}

float3 ReconstructWorldPosCamRel(float2 viewportUV, float stdDepth)
{
	float nativeDepth = ToNativeDepth(stdDepth);
	float4 clipPos = float4(2.0 * float2(viewportUV.x, 1.0 - viewportUV.y) - 1.0, nativeDepth, 1.0);
	float4 worldPos = mul(CameraViewProjInverse, clipPos);
	float invW = rcp(max(abs(worldPos.w), 1e-6)) * (worldPos.w >= 0.0 ? 1.0 : -1.0);
	return worldPos.xyz * invW;
}

// Reconstructs an edge-preserving geometric surface normal from 4-neighbor depth samples,
// choosing the smaller linear-depth difference side along X and Y to avoid silhouette spikes
// and orienting the result strictly toward viewDirWS. Prevents steep normal maps (e.g. Blended
// Roads cobblestones) from biasing ray origins or firing hemisphere rays below the true face plane.
float3 ReconstructGeometricNormalWS(int2 fullPx, float centerLinZ, float3 posCenter, float3 viewDirWS, float3 fallbackNormalWS)
{
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 pxL = int2(max(fullPx.x - 1, 0), fullPx.y);
	const int2 pxR = int2(min(fullPx.x + 1, maxFull.x), fullPx.y);
	const int2 pxU = int2(fullPx.x, max(fullPx.y - 1, 0));
	const int2 pxD = int2(fullPx.x, min(fullPx.y + 1, maxFull.y));

	const float dL = ToStandardDepth(DepthTexture.Load(int3(pxL, 0)).x);
	const float dR = ToStandardDepth(DepthTexture.Load(int3(pxR, 0)).x);
	const float dU = ToStandardDepth(DepthTexture.Load(int3(pxU, 0)).x);
	const float dD = ToStandardDepth(DepthTexture.Load(int3(pxD, 0)).x);

	const bool validL = (pxL.x != fullPx.x) && (dL < 1.0 - kSkyDepthEpsilon);
	const bool validR = (pxR.x != fullPx.x) && (dR < 1.0 - kSkyDepthEpsilon);
	const bool validU = (pxU.y != fullPx.y) && (dU < 1.0 - kSkyDepthEpsilon);
	const bool validD = (pxD.y != fullPx.y) && (dD < 1.0 - kSkyDepthEpsilon);

	const float diffL = validL ? abs(StandardDepthToLinear(dL) - centerLinZ) : 1e30;
	const float diffR = validR ? abs(StandardDepthToLinear(dR) - centerLinZ) : 1e30;
	const float diffU = validU ? abs(StandardDepthToLinear(dU) - centerLinZ) : 1e30;
	const float diffD = validD ? abs(StandardDepthToLinear(dD) - centerLinZ) : 1e30;

	float3 safeFallback = fallbackNormalWS;
	float fbNdotV = dot(safeFallback, viewDirWS);
	if (fbNdotV < 0.0) {
		safeFallback = SafeNormalize(safeFallback - viewDirWS * fbNdotV + viewDirWS * 0.1, viewDirWS);
	}

	// Reject thin silhouette-straddling pixels (e.g. 1px grass/foliage) where both sides jump depth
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
	if (lenSq <= 1e-12 || !IsFiniteFloat(lenSq))
		return safeFallback;

	float3 geoN = crossN * rsqrt(lenSq);
	if (dot(geoN, viewDirWS) < 0.0)
		geoN = -geoN;
	return geoN;
}

// Applies NormalBias strictly along the geometric face normal plus a small camera-facing push,
// scaled proportionally with linear depth so distant sloped roads/terrain never self-hit coarse BLASes.
float3 ComputeSafeRayOrigin(float3 posCamRel, float3 geoNormalWS, float3 viewDirWS, float linZ)
{
	float normalOffset = min(max(NormalBias * (1.0 + linZ * 0.002), linZ * 0.0025), 96.0);
	float viewOffset = min(max(NormalBias * 0.35, linZ * 0.0015), 48.0);
	return posCamRel + geoNormalWS * normalOffset + viewDirWS * viewOffset;
}

// Reflects/lifts any ray dipping below the geometric surface plane cleanly back into the upper
// geometric hemisphere (avoiding grazing horizon pile-up while staying aligned with shading normals).
float3 ClampRayToGeoHemisphere(float3 rayDir, float3 geoNormalWS, float minCos)
{
	float ndg = dot(rayDir, geoNormalWS);
	if (ndg < 0.0) {
		rayDir -= (2.0 * ndg) * geoNormalWS;
		ndg = -ndg;
	}
	if (ndg < minCos) {
		float lift = (minCos - ndg) * 1.05;
		rayDir = SafeNormalize(rayDir + geoNormalWS * lift, geoNormalWS);
	}
	return SafeNormalize(rayDir, geoNormalWS);
}

// Self-intersection TMin guard for DXR RayQuery against coarse 63x63 depth proxy & 512u terrain BLASes.
// Short-range screen-space Hi-Z contact marching covers micro-contact below this threshold.
float ComputeDXRRayTMin(float linZ, float3 rayDir, float3 geoNormalWS)
{
	float baseTMin = max(12.0, linZ * 0.015);
	float ndg = max(dot(rayDir, geoNormalWS), 0.05);
	float grazingScale = lerp(2.0, 1.0, saturate((ndg - 0.05) / 0.45));
	return min(baseTMin * grazingScale, max(MaxRayDistance * 0.25, 64.0));
}

float ComputeHiZContactTMin(float linZ)
{
	return max(NormalBias * 1.25, linZ * 0.004);
}

float3 ProjectWorldCamRelToScreen(float3 posCamRel)
{
	float3 posVS = mul(CameraView, float4(posCamRel, 1.0)).xyz;
	if (posVS.z <= max(CameraData.y * 0.5, 0.5))
		return float3(-1.0, -1.0, 1.0);
	float4 clipPos = mul(CameraProj, float4(posVS, 1.0));
	float invW = rcp(max(abs(clipPos.w), 1e-6));
	float2 ndc = clipPos.xy * invW;
	float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	float stdZ = ToStandardDepth(clipPos.z * invW);
	return float3(uv, stdZ);
}

// L1 Spherical Harmonics matching package/Shaders/Common/Spherical Harmonics/SphericalHarmonics.hlsli
float4 EvaluateSH2(float3 dir)
{
	return float4(
		0.28209479177387814,
		-0.48860251190291992 * dir.y,
		0.48860251190291992 * dir.z,
		-0.48860251190291992 * dir.x);
}

float4 EvaluateSH2CosineLobe(float3 dir)
{
	return float4(
		0.88622692545275801,
		-1.02332670794648849 * dir.y,
		1.02332670794648849 * dir.z,
		-1.02332670794648849 * dir.x);
}

float3 EvaluateAmbientSH(float3 dirWS)
{
	float4 sh = EvaluateSH2(dirWS);
	return max(float3(dot(AmbientSH_R, sh), dot(AmbientSH_G, sh), dot(AmbientSH_B, sh)), 0.0);
}

void EnforceL1SHRealizability(inout float4 shY, inout float2 coCg, float3 normalWS)
{
	shY.x = max(SanitizeFloat(shY.x), 0.0);
	if (shY.x <= 1e-6) {
		shY = 0.0;
		coCg = 0.0;
		return;
	}
	shY.yzw = SanitizeFloat3(shY.yzw);
	float l1Norm = length(shY.yzw);
	float maxL1 = shY.x * 1.7320508;
	if (l1Norm > maxL1 && l1Norm > 1e-6) {
		shY.yzw *= (maxL1 / l1Norm);
	} else if (l1Norm <= 1e-5) {
		shY.yzw = EvaluateSH2(normalWS).yzw * (1e-4 * shY.x);
	}
}

// PCG hash RNG + R2 quasi-random blue-noise sequence
uint PcgHash(uint v)
{
	uint state = v * 747796405u + 2891336453u;
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

uint InitRng(uint2 pixel, uint frameIdx, uint salt)
{
	uint seed = pixel.x * 1973u + pixel.y * 9277u + (frameIdx & 0xFFFFu) * 26699u + salt * 7919u;
	return PcgHash(seed);
}

float NextRand(inout uint state)
{
	state = PcgHash(state);
	return float(state & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

float2 R2Sequence(uint index)
{
	const float g = 1.32471795724474602596;
	const float a1 = 1.0 / g;
	const float a2 = 1.0 / (g * g);
	return frac(float2(0.5, 0.5) + float(index) * float2(a1, a2));
}

void BuildOrthonormalBasis(float3 n, out float3 t, out float3 b)
{
	float3 up = (abs(n.z) < 0.999) ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
	t = SafeNormalize(cross(up, n), float3(1.0, 0.0, 0.0));
	b = cross(n, t);
}

float3 SampleCosineHemisphere(float3 normalWS, float2 u)
{
	float r = sqrt(saturate(u.x));
	float phi = kTwoPi * u.y;
	float x = r * cos(phi);
	float y = r * sin(phi);
	float z = sqrt(saturate(1.0 - u.x));
	float3 t, b;
	BuildOrthonormalBasis(normalWS, t, b);
	return SafeNormalize(t * x + b * y + normalWS * z, normalWS);
}

float3 SampleGGXHalfVector(float3 normalWS, float roughness, float2 u)
{
	float a = max(roughness * roughness, 0.02);
	float a2 = a * a;
	float phi = kTwoPi * u.x;
	float cosTheta = sqrt(saturate((1.0 - u.y) / max(1.0 + (a2 - 1.0) * u.y, 1e-5)));
	float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
	float3 t, b;
	BuildOrthonormalBasis(normalWS, t, b);
	return SafeNormalize(t * (sinTheta * cos(phi)) + b * (sinTheta * sin(phi)) + normalWS * cosTheta, normalWS);
}

// ---------------------------------------------------------------------------
// Clean-Room SHaRC World-Space Spatial Hash Cache Helpers
// ---------------------------------------------------------------------------

uint QuantizeNormal6Bit(float3 n)
{
	float invL1 = rcp(max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6));
	n *= invL1;
	if (n.z < 0.0) {
		float2 signNZ = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * signNZ;
	}
	float2 oct = saturate(n.xy * 0.5 + 0.5);
	uint ox = min(uint(oct.x * 8.0), 7u);
	uint oy = min(uint(oct.y * 8.0), 7u);
	return (oy << 3u) | ox;  // 6 bits (0..63)
}

uint ComputeSharcLod(float distCamRel, float jitter01)
{
	float sceneScale = max(SharcSceneScale, 64.0);
	float lodF = max(0.0, log2(max(distCamRel / sceneScale, 1.0)));
	uint lod = uint(floor(lodF));
	if (frac(lodF) > jitter01)
		lod += 1u;
	return min(lod, 7u);
}

float GetSharcVoxelSize(uint lod)
{
	return max(SharcVoxelSize, 4.0) * exp2(float(min(lod, 7u)));
}

uint2 ComputeSharcHashKey(float3 absPosWS, float3 normalWS, uint lod, out uint outBucket)
{
	float voxelSize = GetSharcVoxelSize(lod);
	int3 grid = int3(floor(absPosWS / voxelSize));
	uint normBin = QuantizeNormal6Bit(normalWS);

	// 64-bit collision-resistant hash over (grid.x, grid.y, grid.z, normBin, lod)
	uint ux = asuint(grid.x);
	uint uy = asuint(grid.y);
	uint uz = asuint(grid.z);
	uint meta = (normBin & 0x3Fu) | ((lod & 0x7u) << 6u);

	uint h0 = PcgHash(ux ^ PcgHash(uy * 0x9E3779B1u) ^ PcgHash(uz * 0x85EBCA77u) ^ (meta * 0xC2B2AE3Du));
	uint h1 = PcgHash((uz + 0x517CC1B7u) ^ PcgHash((ux * 0x27D4EB2Fu) ^ (uy + meta * 0x165667B1u)));
	if (h0 == 0u)
		h0 = 1u;  // Reserve 0 exclusively as empty slot marker

	uint mask = max(SharcHashCapacity, 1u) - 1u;
	outBucket = (h0 ^ (h1 >> 11u)) & mask;
	return uint2(h0, h1);
}

void SharcAccumulateSample(float3 absPosWS, float3 normalWS, float distCamRel, float3 radiance, float jitter01)
{
	if (SharcEnabled == 0u || SharcHashCapacity == 0u)
		return;

	float3 safeRad = CompressRadiance(radiance);
	uint lod = ComputeSharcLod(distCamRel, jitter01);
	uint startBucket;
	uint2 key = ComputeSharcHashKey(absPosWS, normalWS, lod, startBucket);
	uint mask = SharcHashCapacity - 1u;

	uint foundSlot = 0xFFFFFFFFu;
	[unroll] for (uint probe = 0u; probe < kSharcMaxProbe; ++probe)
	{
		uint slot = (startBucket + probe) & mask;
		uint2 existing = SharcKeys[slot];
		if (existing.x == key.x && existing.y == key.y) {
			foundSlot = slot;
			break;
		}
		if (existing.x == 0u) {
			uint prev = 0u;
			InterlockedCompareExchange(SharcKeys[slot].x, 0u, key.x, prev);
			if (prev == 0u) {
				SharcKeys[slot].y = key.y;
				foundSlot = slot;
				break;
			}
			if (prev == key.x && SharcKeys[slot].y == key.y) {
				foundSlot = slot;
				break;
			}
		}
	}

	if (foundSlot != 0xFFFFFFFFu) {
		// Clamp per-sample fixed-point contribution so concurrent InterlockedAdd cannot wrap uint32
		uint3 fpRad = uint3(clamp(safeRad * kSharcFixedScale, 0.0, 65535.0));
		InterlockedAdd(SharcAccum[foundSlot].x, fpRad.x);
		InterlockedAdd(SharcAccum[foundSlot].y, fpRad.y);
		InterlockedAdd(SharcAccum[foundSlot].z, fpRad.z);
		InterlockedAdd(SharcAccum[foundSlot].w, 1u);
	} else {
		InterlockedAdd(SharcStats[3], 1u);  // Hash probe overflow/collision counter
	}
}

bool SharcQueryRadiance(float3 absPosWS, float3 normalWS, float distCamRel, float jitter01, out float3 outRad, out uint outSamples)
{
	outRad = 0.0;
	outSamples = 0u;
	if (SharcEnabled == 0u || SharcHashCapacity == 0u)
		return false;

	uint lod = ComputeSharcLod(distCamRel, jitter01);
	uint mask = SharcHashCapacity - 1u;

	// Try target LOD first, then one coarser LOD for smooth spatial coverage on unseen voxels
	[unroll] for (uint lodOffset = 0u; lodOffset < 2u; ++lodOffset)
	{
		uint tryLod = min(lod + lodOffset, 7u);
		uint startBucket;
		uint2 key = ComputeSharcHashKey(absPosWS, normalWS, tryLod, startBucket);
		[unroll] for (uint probe = 0u; probe < kSharcMaxProbe; ++probe)
		{
			uint slot = (startBucket + probe) & mask;
			uint2 existing = SharcKeys[slot];
			if (existing.x == 0u)
				break;
			if (existing.x == key.x && existing.y == key.y) {
				uint2 packed = SharcResolved[slot];
				uint sampleCount = (packed.y >> 16u) & 0xFFu;
				if (sampleCount > 0u) {
					float r = f16tof32(packed.x & 0xFFFFu);
					float g = f16tof32((packed.x >> 16u) & 0xFFFFu);
					float b = f16tof32(packed.y & 0xFFFFu);
					outRad = max(SanitizeFloat3(float3(r, g, b)), 0.0);
					outSamples = sampleCount;
					return true;
				}
			}
		}
	}
	return false;
}

// ---------------------------------------------------------------------------
// Light Evaluation & Sky Fallback
// ---------------------------------------------------------------------------

float EvaluateLightAttenuation(RTLight light, float dist)
{
	if ((light.flags & kLightFlagDirectional) != 0u)
		return 1.0;
	if (dist >= light.radius)
		return 0.0;

	if ((light.flags & kLightFlagInverseSquare) != 0u) {
		float invSq = 3920.0 * rcp(dist * dist + max(light.sizeBias, 16.0));
		float t = saturate((light.radius - dist) * max(light.fadeZone, 1e-4));
		return invSq * (t * t * (3.0 - 2.0 * t));
	}

	float f = saturate(dist * light.invRadius);
	float atten = 1.0 - f * f;
	return atten * atten;
}

float3 EvaluateLightRadiance(RTLight light, float3 posCamRel, float3 normalWS, out float3 outSampleDir, out float outDist)
{
	if ((light.flags & kLightFlagDirectional) != 0u) {
		outSampleDir = SafeNormalize(light.positionWS, float3(0.0, 0.0, 1.0));
		outDist = MaxRayDistance;
		float ndotl = saturate(dot(normalWS, outSampleDir));
		return light.color * ndotl;
	}

	float3 toLight = light.positionWS - posCamRel;
	float distSq = dot(toLight, toLight);
	outDist = sqrt(max(distSq, 1e-6));
	outSampleDir = toLight * rcp(outDist);

	float ndotl = saturate(dot(normalWS, outSampleDir));
	if (ndotl <= 1e-4 || outDist >= light.radius)
		return 0.0;

	float atten = EvaluateLightAttenuation(light, outDist);
	return light.color * (atten * ndotl);
}

float3 EvaluateSkyMissRadiance(float3 rayDirWS)
{
	bool isInterior = (DirLightColorAndInterior.w > 0.5);
	float3 amb = EvaluateAmbientSH(rayDirWS);
	if (isInterior) {
		return CompressRadiance(amb * InteriorFallbackWeight);
	}

	float up = saturate(rayDirWS.z * 0.5 + 0.5);
	float sunDot = saturate(dot(rayDirWS, SafeNormalize(DirLightDirAndScale.xyz, float3(0.0, 0.0, 1.0))));
	float3 zenithTint = max(amb, float3(0.06, 0.11, 0.22));
	float3 horizonTint = max(amb * 1.15, float3(0.18, 0.22, 0.28));
	float3 skyGrad = lerp(horizonTint, zenithTint, pow(up, 0.65));
	float3 sunGlow = DirLightColorAndInterior.rgb * (DirLightDirAndScale.w * pow(sunDot, 16.0) * 0.15);
	return CompressRadiance((skyGrad + sunGlow) * SkyRadianceWeight);
}

// Fast near-field Hi-Z contact ray march (used both for crisp micro-contact and non-DXR fallback).
bool TraceHiZNearField(
	float3 originCamRel,
	float3 dirWS,
	int2 originPx,
	float tMin,
	float tMax,
	uint stepCount,
	float jitter01,
	out float outHitT,
	out float2 outHitUV)
{
	outHitT = tMax;
	outHitUV = 0.0;
	if (tMax <= tMin)
		return false;

	float3 originVS = mul(CameraView, float4(originCamRel, 1.0)).xyz;
	float3 dirVS = mul((float3x3)CameraView, dirWS);
	float zNear = max(CameraData.y * 1.05, 1.0);

	float3 p0VS = originVS + dirVS * tMin;
	float3 p1VS = originVS + dirVS * tMax;
	if (p0VS.z <= zNear && p1VS.z <= zNear)
		return false;
	if (p0VS.z < zNear) {
		float a = saturate((zNear - p0VS.z) / max(p1VS.z - p0VS.z, 1e-5));
		p0VS = lerp(p0VS, p1VS, a);
	} else if (p1VS.z < zNear) {
		float a = saturate((zNear - p0VS.z) / min(p1VS.z - p0VS.z, -1e-5));
		p1VS = lerp(p0VS, p1VS, a);
	}

	float4 c0 = mul(CameraProj, float4(p0VS, 1.0));
	float4 c1 = mul(CameraProj, float4(p1VS, 1.0));
	float invW0 = rcp(max(abs(c0.w), 1e-6));
	float invW1 = rcp(max(abs(c1.w), 1e-6));
	float3 s0 = float3(c0.x * invW0 * 0.5 + 0.5, 0.5 - c0.y * invW0 * 0.5, ToStandardDepth(c0.z * invW0));
	float3 s1 = float3(c1.x * invW1 * 0.5 + 0.5, 0.5 - c1.y * invW1 * 0.5, ToStandardDepth(c1.z * invW1));

	uint steps = max(stepCount, 4u);
	float invSteps = rcp(float(steps));
	float stepBias = lerp(0.15, 0.95, saturate(jitter01));
	int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));

	[loop] for (uint i = 0u; i < steps; ++i)
	{
		float fracT = (float(i) + stepBias) * invSteps;
		float3 sampleS = lerp(s0, s1, fracT);
		if (any(sampleS.xy < 0.0) || any(sampleS.xy >= 1.0) || sampleS.z <= 0.0 || sampleS.z >= 1.0 - kSkyDepthEpsilon)
			break;

		int2 px = clamp(int2(sampleS.xy * FrameDim), int2(0, 0), maxFull);
		if (all(abs(px - originPx) <= 1))
			continue;

		float surfStdZ = ToStandardDepth(DepthTexture.Load(int3(px, 0)).x);
		if (surfStdZ < 1.0 - kSkyDepthEpsilon) {
			float rayLinZ = StandardDepthToLinear(sampleS.z);
			float surfLinZ = StandardDepthToLinear(surfStdZ);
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
					outHitT = actualT;
					outHitUV = hitUV;
					return true;
				}
			}
		}
	}
	return false;
}

// Inline DXR 1.1 RayQuery visibility check (accept first opaque hit & end search).
bool TraceVisibilityRay(float3 originCamRel, float3 dirWS, int2 originPx, float dxrTMin, float hizTMin, float tMax, float jitter01)
{
	if (tMax <= hizTMin)
		return true;

	bool useDxr = ((Flags & kFlagUseDXR) != 0u && InstanceCount > 0u);
	if (useDxr && tMax > dxrTMin) {
		RayDesc ray;
		ray.Origin = originCamRel;
		ray.Direction = dirWS;
		ray.TMin = dxrTMin;
		ray.TMax = tMax;

		RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
		q.TraceRayInline(SceneTLAS, RAY_FLAG_NONE, 0xFFu, ray);
		q.Proceed();
		if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
			return false;
	}

	// Short-range screen-space contact shadow check for fine geometry not present in proxy BLASes
	float hitT;
	float2 hitUV;
	float contactMax = min(tMax, useDxr ? max(dxrTMin * 3.0, 96.0) : 192.0);
	if (contactMax > hizTMin + 2.0) {
		if (TraceHiZNearField(originCamRel, dirWS, originPx, hizTMin, contactMax, min(MaxRaySteps, 8u), jitter01, hitT, hitUV))
			return false;
	}
	return true;
}

// Evaluates radiance at a RayQuery hit point using screen-space HDR radiance, instance material, SHaRC, and optional NRC.
float3 ShadeHitPoint(
	float3 hitPosCamRel,
	float3 rayDirWS,
	uint instanceId,
	bool frontFace,
	float rngJitter,
	bool querySharcForBounce)
{
	float3 hitNormalEst = -rayDirWS;
	float3 hitAlbedo = float3(0.25, 0.25, 0.25);
	float hitEmissive = 0.0;
	float hitRoughness = 0.85;
	uint hitKind = 0u;

	if (instanceId < InstanceCount) {
		RTInstanceInfo info = InstanceInfoBuffer[instanceId];
		hitAlbedo = info.albedo;
		hitEmissive = info.emissive;
		hitRoughness = clamp(info.roughness, 0.04, 1.0);
		hitKind = info.kind;
	}

	// Prefer exact lit HDR screen-space radiance when the hit projects cleanly onto a matching depth texel
	float3 proj = ProjectWorldCamRelToScreen(hitPosCamRel);
	float2 frameScale = FrameDim * RcpTexDim;
	bool usedScreenRadiance = false;
	float3 directRad = 0.0;

	if (all(proj.xy > 0.01) && all(proj.xy < 0.99) && proj.z > 0.0 && proj.z < 1.0 - kSkyDepthEpsilon) {
		int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
		int2 px = clamp(int2(proj.xy * FrameDim), int2(0, 0), maxFull);
		float surfStdZ = ToStandardDepth(DepthTexture.Load(int3(px, 0)).x);
		if (surfStdZ < 1.0 - kSkyDepthEpsilon) {
			float hitLinZ = StandardDepthToLinear(proj.z);
			float surfLinZ = StandardDepthToLinear(surfStdZ);
			float relDiff = abs(hitLinZ - surfLinZ) / max(hitLinZ, 16.0);
			if (relDiff < 0.14) {
				float3 hitNG = NormalRoughnessTexture.Load(int3(px, 0)).xyz;
				float3 hitNormalVS = DecodeGBufferNormalVS(hitNG.xy);
				hitNormalEst = SafeNormalize(mul(CameraViewInverse, float4(hitNormalVS, 0.0)).xyz, -rayDirWS);
				hitRoughness = clamp(1.0 - hitNG.z, 0.04, 1.0);
				float frontMask = saturate(-dot(hitNormalEst, rayDirWS) * 0.75 + 0.25);
				float3 screenRad = RadianceTexture.SampleLevel(SamplerLinearClamp, proj.xy * frameScale, 0.0);
				directRad = screenRad * frontMask;
				hitAlbedo = AlbedoTexture.Load(int3(px, 0)).rgb;
				usedScreenRadiance = true;
			}
		}
	}

	if (!usedScreenRadiance) {
		if (hitKind == 1u) {
			hitNormalEst = float3(0.0, 0.0, 1.0);
		} else {
			// Double-sided near-field/static hits face the incoming ray regardless of winding
			hitNormalEst = SafeNormalize((hitKind == 3u && !frontFace) ? rayDirWS : -rayDirWS, float3(0.0, 0.0, 1.0));
		}

		// Direct sun/moon illumination + emissive on off-screen Dynamic LOD / world proxy hits
		float3 sunDir = SafeNormalize(DirLightDirAndScale.xyz, float3(0.0, 0.0, 1.0));
		float ndotl = saturate(dot(hitNormalEst, sunDir));
		float3 sunTerm = DirLightColorAndInterior.rgb * (DirLightDirAndScale.w * ndotl * kInvPi);
		float3 ambTerm = EvaluateAmbientSH(hitNormalEst) * 0.35;
		directRad = hitAlbedo * (sunTerm + ambTerm) + hitAlbedo * hitEmissive;
	}

	// Persistent world-space SHaRC lookup for multi-bounce indirect lighting
	float3 multiBounce = 0.0;
	const float hitDist = length(hitPosCamRel);
	if (querySharcForBounce && SharcEnabled != 0u && SharcBounceWeight > 1e-4) {
		float3 hitPosAbs = hitPosCamRel + CameraPosAbsAndTime.xyz;
		float3 cachedRad;
		uint cachedSamples;
		if (SharcQueryRadiance(hitPosAbs, hitNormalEst, hitDist, rngJitter, cachedRad, cachedSamples)) {
			float confidence = saturate(float(cachedSamples) * 0.25);
			multiBounce = hitAlbedo * cachedRad * (SharcBounceWeight * confidence);
		}
	}

	// Optional Online Neural Radiance Cache (Milestone 3.3) secondary bounce injection.
	// Strictly gated to depth-verified non-sky indirect ray hits (never primary pixels or sky),
	// attenuated by hit albedo, roughness, bounce weight, and distance fade.
	if (querySharcForBounce && usedScreenRadiance && (Flags & kFlagHasNRC) != 0u && NrcBlendStrength > 1e-4) {
		float nrcDistFade = 1.0 - smoothstep(4096.0, 16384.0, hitDist);
		if (nrcDistFade > 1e-3) {
			float3 nrcRad = max(SanitizeFloat3(NRCRadianceTexture.SampleLevel(SamplerLinearClamp, proj.xy * frameScale, 0.0).rgb), 0.0);
			float bounceScale = kInvPi * saturate(SharcBounceWeight) * lerp(0.35, 1.0, hitRoughness) * nrcDistFade;
			float3 nrcBounce = hitAlbedo * nrcRad * bounceScale;
			multiBounce = lerp(multiBounce, nrcBounce, saturate(NrcBlendStrength));
		}
	}

	return CompressRadiance(directRad + multiBounce);
}

#endif  // __RAY_TRACED_GI_SM66_HLSLI__
