// ============================================================================
// StreamLOD Phase 2A — Stochastic Deferred 2D Gaussian Surfel Tree Renderer
// ----------------------------------------------------------------------------
// Renders analytically distilled oriented 2D Gaussian Surfels for distant trees
// in ONE DrawInstancedIndirect call driven by StreamLOD's GPU frustum, 5x5
// active-cell, EnableParent, and Hi-Z occlusion culling pipeline:
//   - Exact 2D elliptical Gaussian falloff exp(-0.5 * dot(p, p)) * opacity
//   - Spatio-temporal blue-noise stochastic alpha test (zero global depth sort)
//   - Grazing-angle tangent stabilization + distance-adaptive LOD thinning
//   - Native ReverseZ hardware depth, DepthPrepass parity, and full Deferred
//     G-Buffer output (SnowCover, Shadows, IBL, Skylighting/GI, TAA/DLSS/FSR)
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

// Standalone spatio-temporal blue-noise stochastic alpha hook.
// Integration can define USE_SHARED_STOCHASTIC_ALPHA (or replace this block)
// to pull directly from `Common/StochasticAlpha.hlsli` with an identical signature.
#if defined(USE_SHARED_STOCHASTIC_ALPHA)
#	include "Common/StochasticAlpha.hlsli"
#else
#	ifndef __STOCHASTIC_ALPHA_HLSLI__
#		define __STOCHASTIC_ALPHA_HLSLI__
namespace StochasticAlpha
{
	float InterleavedGradientNoise(float2 pixelPos, uint frameIndex)
	{
		// Spatio-temporal R2-offset Jorge Jimenez IGN in [0, 1).
		const float2 temporalOffset = float2(0.7548776662466927f, 0.5698402909980532f) * (float)(frameIndex & 255u);
		const float2 p = pixelPos + temporalOffset * 5.588238f;
		return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
	}

	float SampleBlueNoise(float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		// Low-discrepancy per-surfel salt shift prevents correlated holes across overlapping surfels.
		const float2 saltOffset = float2(
									  frac((float)(salt * 1664525u + 1013904223u) * 2.3283064365e-10f),
									  frac((float)((salt ^ 0x9E3779B9u) * 22695477u + 1u) * 2.3283064365e-10f)) *
		                          64.0f;
		return InterleavedGradientNoise(pixelPos + saltOffset, frameIndex);
	}

	bool ShouldKeep(float alpha, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		if (alpha <= 0.001f) {
			return false;
		}
		if (alpha >= 0.999f) {
			return true;
		}
		return alpha > SampleBlueNoise(pixelPos, frameIndex, salt);
	}

	void ClipStochastic(float alpha, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		if (!ShouldKeep(alpha, pixelPos, frameIndex, salt)) {
			discard;
		}
	}
}  // namespace StochasticAlpha
#	endif
#endif

void GaussianStochasticClip(float alpha, float2 pixelPos, uint frameIndex, uint salt)
{
	StochasticAlpha::ClipStochastic(alpha, pixelPos, frameIndex, salt);
}

// Byte-for-byte match with `streamlod::adapter::GpuGaussianSurfel` (32 bytes, 16-byte aligned).
struct GpuGaussianSurfel
{
	float4 posAndRadiusU;      // xyz = local model-space center, w = major semi-axis radiusU
	uint packedNormalOct;      // Octahedral snorm16x2 unit normal N
	uint packedTangentAspect;  // Low 16: tangent angle phi [0, 2pi) in Duff ONB; High 16: aspect radiusV/radiusU
	uint packedAlbedoOpacity;  // RGBA8_UNORM: sRGB albedo RGB + peak Gaussian opacity A
	uint packedMaterial;       // R8=roughness, G8=translucency, B8=canopyAO, A8=SurfelMaterialFlags
};

// Byte-for-byte match with `streamlod::adapter::GpuSurfelModelMeta` (32 bytes, 16-byte aligned).
struct GpuSurfelModelMeta
{
	float4 boundCenterAndRadius;  // xyz = local tight framing sphere center, w = local radius
	uint surfelOffset;            // Start element in SurfelPool
	uint surfelCount;             // Active surfel count for this tree model
	float readyTime;              // SharedData::Timer when model became resident
	uint flags;                   // bit 0 = ready, bit 1 = truePbr, bit 2 = hasWoodTrunk
};

// Byte-for-byte match with `StreamLOD::RenderParamsCB` (112 bytes).
cbuffer RenderParams : register(b0)
{
	float4 FogNearColorAndValid;  // rgb = near fog color, w = fogValid (0/1)
	float4 FogFarColorAndDebug;   // rgb = far fog color, w = debugColorByCell (0/1)
	float4 FogParam;              // x = near/(far-near), y = 1/(far-near), z = fogPower, w = fogMax
	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint RenderFlags;        // bit 0 = reverseZ, bit 1 = inReflection, bit 2 = eyeRight
	float4 ImpostorTuning;   // x = alphaCutoff, y = parallaxStrength, z = fadeInDuration, w = sheetResolution
	float4 CrossFadeParams;  // x = fadeStart, y = invFadeWidth (0 if disabled), z = fadeEnd, w = unused
	float CurrentTimer;
	uint DitherFrameCount;
	float2 TimingReserved;
};

// Byte-for-byte match with `streamlod::adapter::SurfelDrawParamsCB` (48 bytes).
cbuffer SurfelDrawParams : register(b1)
{
	float SurfelScale;
	float AlphaBoost;
	float LodThinStartDist;
	float LodThinEndDist;

	uint MaxSurfelsPerTree;
	uint MinFarSurfels;
	uint DrawFlags;  // bit 0 = hybridSkipNearWood, bit 1 = temporalStochasticJitter
	float GrazingTiltStrength;

	float MinScreenRadiusPx;
	float ProjScale;
	float2 SurfelPad;
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

static const uint kSurfelFlagFoliage = 1u << 0;
static const uint kSurfelFlagDoubleSided = 1u << 1;
static const uint kSurfelFlagTruePbr = 1u << 2;
static const uint kSurfelFlagWood = 1u << 3;

static const uint kDrawFlagHybridSkipNearWood = 1u << 0;
static const uint kDrawFlagTemporalJitter = 1u << 1;

static const float kSurfelGaussianSigmaExtent = 2.25f;
static const float kSurfelGaussianMaxRadiusSq = kSurfelGaussianSigmaExtent * kSurfelGaussianSigmaExtent;

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float4 WorldPosition: POSITION1;          // Camera-relative world pos (current frame)
	float4 PreviousWorldPosition: POSITION2;  // Camera-relative world pos (previous frame)
	float3 NormalWS: NORMAL0;
	float2 LocalEllipticalPos: TEXCOORD0;  // 2D Gaussian space (r^2 = dot(p, p), clipped at 2.25 sigma)
	float4 ColorOpacity: COLOR0;           // rgb = sRGB albedo * tint, a = peak Gaussian opacity
	float4 MaterialPacked: TEXCOORD1;      // x = roughness, y = translucency, z = canopyAO, w = asfloat(matFlags)
	float4 FogData: TEXCOORD2;             // rgb = raw weather fog color, a = raw fog factor
	float2 FadeParams: TEXCOORD3;          // x = streamFadeIn * cellFade, y = crossFadeT (1 = full surfel)
	nointerpolation uint SurfelSalt: TEXCOORD4;
};

#ifdef VSHADER

StructuredBuffer<GpuInstanceData> Instances : register(t0);
StructuredBuffer<uint> VisibleIndices : register(t1);
StructuredBuffer<GpuSurfelModelMeta> SurfelModelMeta : register(t2);
StructuredBuffer<GpuGaussianSurfel> SurfelPool : register(t3);
StructuredBuffer<GpuTree3DModelBucket> Tree3DBuckets : register(t4);

static const float2 kQuadTriCorners[6] = {
	float2(-1.0f, -1.0f),
	float2(1.0f, -1.0f),
	float2(-1.0f, 1.0f),
	float2(-1.0f, 1.0f),
	float2(1.0f, -1.0f),
	float2(1.0f, 1.0f)
};

float3 DebugCellColor(int2 cellCoord)
{
	uint h = (uint)(cellCoord.x * 73856093) ^ (uint)(cellCoord.y * 19349663);
	float r = 0.25f + 0.65f * ((h & 0xFFu) / 255.0f);
	float g = 0.25f + 0.65f * (((h >> 8u) & 0xFFu) / 255.0f);
	float b = 0.25f + 0.65f * (((h >> 16u) & 0xFFu) / 255.0f);
	return float3(r, g, b);
}

// Exact mirror of `GpuSurfelBaker.cpp::PackOctNormalSnorm16`.
float3 DecodeOctNormal(uint packed)
{
	const int ix = (int)(packed << 16u) >> 16;
	const int iy = (int)packed >> 16;
	const float2 e = clamp(float2((float)ix, (float)iy) * (1.0f / 32767.0f), -1.0f, 1.0f);
	float3 v = float3(e.x, e.y, 1.0f - abs(e.x) - abs(e.y));
	if (v.z < 0.0f) {
		v.xy = (1.0f - abs(v.yx)) * float2(v.x >= 0.0f ? 1.0f : -1.0f, v.y >= 0.0f ? 1.0f : -1.0f);
	}
	return StreamLODSafeNormalize(v, float3(0.0f, 0.0f, 1.0f));
}

// Exact Duff et al. (2017) branchless ONB matching `GpuSurfelBaker.cpp::BuildDuffONB`.
void BuildDuffONB(float3 n, out float3 outB0, out float3 outB1)
{
	const float s = (n.z >= 0.0f) ? 1.0f : -1.0f;
	const float a = -1.0f / (s + n.z);
	const float b = n.x * n.y * a;
	outB0 = float3(1.0f + s * n.x * n.x * a, s * b, -s * n.x);
	outB1 = float3(b, s + n.y * n.y * a, -n.y);
}

VS_OUTPUT EmitCulledSurfel()
{
	VS_OUTPUT o = (VS_OUTPUT)0;
	// Place outside normalized clip frustum so hardware clipper rejects the triangle with 0 PS invocations.
	o.Position = float4(2.0f, 2.0f, 2.0f, 1.0f);
	return o;
}

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	const uint surfelLocalIdx = vertexID / 6u;
	const uint cornerIdx = vertexID - surfelLocalIdx * 6u;

	const uint realIdx = VisibleIndices[instanceID];
	const GpuInstanceData inst = Instances[realIdx];
	const uint modelIdx = asuint(inst.rotRadiusIdxFlg.z);
	const GpuSurfelModelMeta meta = SurfelModelMeta[modelIdx];

	if ((meta.flags & STREAMLOD_META_READY) == 0u || meta.surfelCount == 0u || surfelLocalIdx >= meta.surfelCount) {
		return EmitCulledSurfel();
	}

	const uint eyeIndex = StreamLODGetEyeIndex(RenderFlags);
	const float3 camPos = StreamLODCameraPosAdjust(eyeIndex).xyz;
	const float3 prevCamPos = StreamLODCameraPreviousPosAdjust(eyeIndex).xyz;

	const float scale = max(inst.posAndScale.w, 0.01f);
	const float rotZ = inst.rotRadiusIdxFlg.x;

	const float3 treeCenterAbs =
		inst.posAndScale.xyz + StreamLODRotateZ(meta.boundCenterAndRadius.xyz * scale, rotZ);
	const float centerDist = length(treeCenterAbs - camPos);

	// Distance-adaptive importance thinning (surfels are sorted by descending visual importance during baking).
	const uint budgetCap = min(meta.surfelCount, max(MaxSurfelsPerTree, 16u));
	const uint farFloor = min(budgetCap, max(MinFarSurfels, 8u));
	const float thinRange = max(LodThinEndDist - LodThinStartDist, 1.0f);
	const float thinT = saturate((centerDist - LodThinStartDist) / thinRange);
	const uint activeCount = max(farFloor, (uint)round(lerp((float)budgetCap, (float)farFloor, thinT)));
	if (surfelLocalIdx >= activeCount) {
		return EmitCulledSurfel();
	}

	const GpuGaussianSurfel s = SurfelPool[meta.surfelOffset + surfelLocalIdx];
	const uint matFlags = (s.packedMaterial >> 24u) & 0xFFu;
	const bool isWood = (matFlags & kSurfelFlagWood) != 0u;
	const bool isFoliage = (matFlags & kSurfelFlagFoliage) != 0u;
	const bool hybridSkipNearWood = (DrawFlags & kDrawFlagHybridSkipNearWood) != 0u;

	// Complementary cross-fade with Tier-0 3D meshes (`GpuTree3DManager`):
	//   - In pure GaussianSurfels mode: all surfels cross-fade in smoothly at Tree3DMaxDistance.
	//   - In HybridMeshPlusSurfels mode: foliage surfels stay 100% active across all distances while
	//     wood-trunk surfels skip near-ring trees that have a resident 3D trunk mesh and cross-fade in
	//     complementarily as the 3D woody trunk cross-fades out.
	float crossFadeT = 1.0f;
	if (CrossFadeParams.y > 0.0f) {
		const GpuTree3DModelBucket bucket = Tree3DBuckets[modelIdx];
		if (bucket.bucketIndex != STREAMLOD_INVALID_BUCKET) {
			if (!hybridSkipNearWood || isWood) {
				const float rawCrossFade = saturate((centerDist - CrossFadeParams.x) * CrossFadeParams.y);
				crossFadeT = rawCrossFade * rawCrossFade * (3.0f - 2.0f * rawCrossFade);
				if (crossFadeT <= 0.001f) {
					return EmitCulledSurfel();
				}
			}
		}
	}

	// Decode oriented 2D Gaussian tangent frame in model space and transform to world space.
	const float3 normalOS = DecodeOctNormal(s.packedNormalOct);
	float3 b0OS;
	float3 b1OS;
	BuildDuffONB(normalOS, b0OS, b1OS);

	const float phi = (float)(s.packedTangentAspect & 0xFFFFu) * (6.28318530718f / 65535.0f);
	const float aspect = max((float)(s.packedTangentAspect >> 16u) * (1.0f / 65535.0f), 0.05f);
	float sinPhi;
	float cosPhi;
	sincos(phi, sinPhi, cosPhi);

	const float3 tangentU_OS = b0OS * cosPhi + b1OS * sinPhi;
	const float3 tangentV_OS = -b0OS * sinPhi + b1OS * cosPhi;

	const float3 normalWS = StreamLODSafeNormalize(StreamLODRotateZ(normalOS, rotZ), float3(0.0f, 0.0f, 1.0f));
	float3 axisU_WS = StreamLODSafeNormalize(StreamLODRotateZ(tangentU_OS, rotZ), float3(1.0f, 0.0f, 0.0f));
	float3 axisV_WS = StreamLODSafeNormalize(StreamLODRotateZ(tangentV_OS, rotZ), float3(0.0f, 1.0f, 0.0f));

	const float3 surfelAbsPos = inst.posAndScale.xyz + StreamLODRotateZ(s.posAndRadiusU.xyz * scale, rotZ);
	const float3 surfelCamRel = surfelAbsPos - camPos;
	const float3 prevSurfelCamRel = surfelAbsPos - prevCamPos;

	const float surfelDist = max(length(surfelCamRel), 1.0f);
	const float3 viewDirWS = -surfelCamRel / surfelDist;

	// Grazing-angle silhouette stabilization: prevents foliage surfels viewed nearly edge-on from
	// collapsing to 0-pixel slivers while keeping oblique 3D parallax and true lighting normals.
	if (isFoliage && GrazingTiltStrength > 0.001f) {
		const float absNdotV = abs(dot(normalWS, viewDirWS));
		const float tilt = smoothstep(0.45f, 0.05f, absNdotV) * saturate(GrazingTiltStrength);
		if (tilt > 0.001f) {
			float3 billRight;
			float3 billUp;
			StreamLODBuildImpostorBasis(viewDirWS, billRight, billUp);
			if (dot(axisU_WS, billRight) < 0.0f) {
				billRight = -billRight;
			}
			if (dot(axisV_WS, billUp) < 0.0f) {
				billUp = -billUp;
			}
			axisU_WS = StreamLODSafeNormalize(lerp(axisU_WS, billRight, tilt), billRight);
			axisV_WS = StreamLODSafeNormalize(lerp(axisV_WS, billUp, tilt), billUp);
			axisV_WS = StreamLODSafeNormalize(axisV_WS - axisU_WS * dot(axisV_WS, axisU_WS), billUp);
		}
	}

	// Area-preserving radius scaling under distance thinning + sub-pixel anti-sparkle floor.
	const float lodAreaBoost = min(sqrt((float)max(meta.surfelCount, 1u) / (float)max(activeCount, 1u)), 2.25f);
	const float minWorldRadius = (MinScreenRadiusPx * surfelDist) / max(ProjScale, 1.0f);
	const float radiusScale = max(SurfelScale, 0.25f) * scale * lodAreaBoost;
	const float radiusU = max(s.posAndRadiusU.w * radiusScale, minWorldRadius);
	const float radiusV = max((s.posAndRadiusU.w * aspect) * radiusScale, minWorldRadius * 0.75f);

	const float2 corner = kQuadTriCorners[cornerIdx];
	const float2 ellipticalPos = corner * kSurfelGaussianSigmaExtent;
	const float3 quadOffsetWS = axisU_WS * (ellipticalPos.x * radiusU) + axisV_WS * (ellipticalPos.y * radiusV);

	const float4 worldPos = float4(surfelCamRel + quadOffsetWS, 1.0f);
	const float4 prevWorldPos = float4(prevSurfelCamRel + quadOffsetWS, 1.0f);

	// Smooth stream fade-in + active 5x5 cell handoff fade-out.
	const float fadeDuration = max(ImpostorTuning.z, 0.01f);
	const float age = max(0.0f, CurrentTimer - meta.readyTime);
	const float fadeIn = saturate(age / fadeDuration);
	const float cellFade = StreamLODLookupCellFade(
		StreamLODWorldToCell(inst.posAndScale.xy),
		ActiveGridOrigin,
		ActiveGridLength,
		CellFade);

	float3 surfelAlbedo = float3(
							  (float)(s.packedAlbedoOpacity & 0xFFu),
							  (float)((s.packedAlbedoOpacity >> 8u) & 0xFFu),
							  (float)((s.packedAlbedoOpacity >> 16u) & 0xFFu)) *
	                      (1.0f / 255.0f);
	const float surfelOpacity = (float)((s.packedAlbedoOpacity >> 24u) & 0xFFu) * (1.0f / 255.0f);

	float3 tint = inst.colorAndFade.rgb;
	if (FogFarColorAndDebug.w > 0.5f) {
		tint = DebugCellColor(StreamLODWorldToCell(inst.posAndScale.xy));
	}

	const float roughness = (float)(s.packedMaterial & 0xFFu) * (1.0f / 255.0f);
	const float translucency = (float)((s.packedMaterial >> 8u) & 0xFFu) * (1.0f / 255.0f);
	const float canopyAo = (float)((s.packedMaterial >> 16u) & 0xFFu) * (1.0f / 255.0f);

	// Vanilla weather distance fog evaluated at surfel center.
	float fogFactor = 0.0f;
	float3 fogColor = FogFarColorAndDebug.rgb;
	if (FogNearColorAndValid.w > 0.5f) {
		const float linRamp = saturate(surfelDist * FogParam.y - FogParam.x);
		fogFactor = min(FogParam.w, pow(max(linRamp, 1e-6f), FogParam.z));
		if (linRamp <= 0.0f) {
			fogFactor = 0.0f;
		}
		fogColor = lerp(FogNearColorAndValid.rgb, FogFarColorAndDebug.rgb, fogFactor);
	}

	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.Position = mul(StreamLODCameraViewProj(eyeIndex), worldPos);
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = prevWorldPos;
	vsout.NormalWS = normalWS;
	vsout.LocalEllipticalPos = ellipticalPos;
	vsout.ColorOpacity = float4(saturate(surfelAlbedo * tint), surfelOpacity);
	vsout.MaterialPacked = float4(roughness, translucency, canopyAo, asfloat(matFlags));
	vsout.FogData = float4(fogColor, fogFactor);
	vsout.FadeParams = float2(fadeIn * inst.colorAndFade.w * cellFade, crossFadeT);
	vsout.SurfelSalt = (realIdx * 747796405u + surfelLocalIdx * 2891336453u) ^ 0xA511E9B3u;
	return vsout;
}

#endif  // VSHADER

#ifdef PSHADER

SamplerState LinearSampler : register(s0);

#	if defined(DEPTH_ONLY)

void main(VS_OUTPUT input)
{
	const float r2 = dot(input.LocalEllipticalPos, input.LocalEllipticalPos);
	if (r2 > kSurfelGaussianMaxRadiusSq) {
		discard;
	}

	if (input.FadeParams.y < 0.999f) {
		const float crossNoise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (crossNoise >= input.FadeParams.y) {
			discard;
		}
	}

	const float gaussian = exp(-0.5f * r2);
	const float alpha = saturate(gaussian * input.ColorOpacity.a * input.FadeParams.x * AlphaBoost);
	const uint noiseFrame = ((DrawFlags & kDrawFlagTemporalJitter) != 0u) ? DitherFrameCount : 0u;
	GaussianStochasticClip(alpha, input.Position.xy, noiseFrame, input.SurfelSalt);
}

#	else

#		if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#			undef IBL
#		endif

#		if defined(IBL)
#			include "IBL/IBL.hlsli"
#		endif

#		if !defined(SampColorSampler)
#			define SampColorSampler LinearSampler
#		endif

#		if defined(SNOW_COVER)
#			define BASIC_SNOW_COVER
#			include "SnowCover/SnowCover.hlsli"
#			define STREAMLOD_USE_SNOW_COVER 1
#		endif

#		include "StreamLOD/HostBridge.hlsli"

#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif

#		include "Common/ShadowSampling.hlsli"

struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
#		if defined(DEFERRED)
	float2 MotionVector: SV_Target1;
	float4 NormalRoughness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#		endif
};

PS_OUTPUT main(VS_OUTPUT input, bool isFrontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	// Exact 2D elliptical Gaussian kernel + spatio-temporal blue-noise stochastic alpha test.
	// Bit-identical to DEPTH_ONLY so Early-Z / DepthPrepass and Deferred G-Buffer match 1:1.
	const float r2 = dot(input.LocalEllipticalPos, input.LocalEllipticalPos);
	if (r2 > kSurfelGaussianMaxRadiusSq) {
		discard;
	}

	if (input.FadeParams.y < 0.999f) {
		const float crossNoise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (crossNoise >= input.FadeParams.y) {
			discard;
		}
	}

	const float gaussian = exp(-0.5f * r2);
	const float alpha = saturate(gaussian * input.ColorOpacity.a * input.FadeParams.x * AlphaBoost);
	const uint noiseFrame = ((DrawFlags & kDrawFlagTemporalJitter) != 0u) ? DitherFrameCount : 0u;
	GaussianStochasticClip(alpha, input.Position.xy, noiseFrame, input.SurfelSalt);

	const uint eyeIndex = StreamLODGetEyeIndex(RenderFlags);
	const uint matFlags = asuint(input.MaterialPacked.w);
	const bool isFoliage = (matFlags & kSurfelFlagFoliage) != 0u;
	const bool isDoubleSided = (matFlags & kSurfelFlagDoubleSided) != 0u;

	float roughness = saturate(input.MaterialPacked.x);
	const float translucency = saturate(input.MaterialPacked.y);
	const float canopyAo = saturate(input.MaterialPacked.z);

	float3 normalWS = StreamLODSafeNormalize(input.NormalWS, float3(0.0f, 0.0f, 1.0f));
	if (isDoubleSided && !isFrontFace) {
		normalWS = -normalWS;
	}

	// Subtle dome normal shading across the 2D Gaussian footprint gives leaf clusters soft volume.
	const float3 viewDirWS = StreamLODSafeNormalize(-input.WorldPosition.xyz, float3(0.0f, 1.0f, 0.0f));
	const float3 rawAlbedo = saturate(input.ColorOpacity.rgb);
	float3 baseAlbedo = StreamLODHost::AlbedoToWorking(rawAlbedo) * canopyAo;

	// Native SnowCover canopy accumulation matching Tree3D & TreeImpostor.
	if (FogFarColorAndDebug.w <= 0.5f) {
		const float viewDist = length(input.WorldPosition.xyz);
		StreamLODHost::ApplyDistantTreeSnowCover(
			input.WorldPosition.xyz,
			normalWS,
			viewDist,
			baseAlbedo,
			roughness,
			eyeIndex);
	}

	// Wrapped foliage Lambert + backlit translucent leaf scatter + TerrainShadows / CloudShadows.
	const float3 sunDir = StreamLODSafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0f, 0.0f, 1.0f));
	const float ndotl = isFoliage ? saturate((dot(normalWS, sunDir) + 0.28f) / 1.28f) : saturate(dot(normalWS, sunDir));
	const float backlit = isFoliage ? (pow(saturate(dot(-sunDir, viewDirWS)), 3.0f) * translucency * 0.42f) : 0.0f;

	const float worldShadow = ShadowSampling::GetWorldShadow(
		input.WorldPosition.xyz,
		StreamLODCameraPosAdjust(eyeIndex).xyz);

	float3 directLight = StreamLODHost::EvaluateDirectionalLightColor() * (ndotl + backlit) * worldShadow;

#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		directLight *= ExponentialHeightFog::GetSunlightFogAttenuation(
			input.WorldPosition.xyz,
			StreamLODCameraPosAdjust(eyeIndex).xyz);
	}
#		endif

	const float3 ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, input.WorldPosition.xyz);
	float3 litColor = (directLight + ambientLight) * baseAlbedo;

#		if !defined(DEFERRED)
	// Forward / water-reflection pass applies weather fog + Exponential Height Fog directly.
	const float3 fogColor = StreamLODHost::FogColorToWorking(input.FogData.rgb);
	const float fogFactor = StreamLODHost::FogFactorToWorking(input.FogData.a);

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		const bool inReflection = (RenderFlags & 2u) != 0u;
		const float4 screenPos = float4(
			input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy,
			input.Position.z,
			1.0f);
		const float4 expFog = inReflection ? ExponentialHeightFog::GetExponentialHeightFogNoVolumetric(
												 input.WorldPosition.xyz, StreamLODCameraPosAdjust(eyeIndex).xyz, fogColor, screenPos) :
		                                     ExponentialHeightFog::GetExponentialHeightFog(
												 input.WorldPosition.xyz, StreamLODCameraPosAdjust(eyeIndex).xyz, fogColor, screenPos);

		if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
			litColor = lerp(litColor, fogColor, fogFactor);
		}
		litColor = lerp(litColor, expFog.rgb, expFog.w);
	} else {
		litColor = lerp(litColor, fogColor, fogFactor);
	}
#			else
	litColor = lerp(litColor, fogColor, fogFactor);
#			endif
#		endif

	psout.Diffuse = float4(StreamLODSanitizeColor(StreamLODHost::EncodeScene(StreamLODSanitizeColor(litColor))), 1.0f);

#		if defined(DEFERRED)
	psout.MotionVector = StreamLODSanitizeFloat2(MotionBlur::GetSSMotionVector(
		input.WorldPosition,
		input.PreviousWorldPosition));

	const float3 normalVS = StreamLODSafeNormalize(
		StreamLODWorldToView(normalWS, false, eyeIndex),
		float3(0.0f, 0.0f, -1.0f));
	psout.NormalRoughness = float4(
		StreamLODSanitizeFloat2(GBuffer::EncodeNormal(normalVS)),
		saturate(1.0f - roughness),
		1.0f);
	psout.Albedo = float4(StreamLODSanitizeColor(baseAlbedo), 1.0f);
	psout.Specular = float4(0.0f, 0.0f, 0.0f, 1.0f);
	psout.Reflectance = float4(0.0f, 0.0f, 0.0f, 1.0f);

	const float3 ambientContribution = StreamLODSanitizeColor(ambientLight * baseAlbedo);
	const float masksZ = StreamLODSanitizeScalar(Color::RGBToYCoCg(ambientContribution).x, 0.0f);
	psout.Masks = float4(0.0f, 0.0f, masksZ, 1.0f);
	psout.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#		endif

	return psout;
}

#	endif  // DEPTH_ONLY

#endif  // PSHADER
