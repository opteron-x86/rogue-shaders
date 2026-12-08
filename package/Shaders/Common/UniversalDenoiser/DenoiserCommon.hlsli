// Shared math, geometry decoding, edge-stopping weights, and IEEE-754 sanitization
// utilities for the Rogue Shaders Universal Denoiser (SVGF++).
//
// Self-contained pure HLSL (zero FXC-only cbuffer-in-namespace includes) with exact
// constant buffer layout parity against UniversalDenoiserCB in src/DX12/UniversalDenoiser.h.
//
// Copyright (c) Community Shaders / Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#ifndef __UNIVERSAL_DENOISER_COMMON_HLSLI__
#define __UNIVERSAL_DENOISER_COMMON_HLSLI__

// Channel bitflags matching UniversalDenoiserCB::ChannelFlags (src/DX12/UniversalDenoiser.h).
static const uint kDenoiserFlagDiffuseYSh = 1u << 0u;
static const uint kDenoiserFlagDiffuseCoCg = 1u << 1u;
static const uint kDenoiserFlagAO = 1u << 2u;
static const uint kDenoiserFlagSpecular = 1u << 3u;
static const uint kDenoiserFlagHasMotionVectors = 1u << 4u;

static const float kDenoiserSkyDepthEpsilon = 1e-6;
static const float kDenoiserMaxRadianceLuma = 64.0;

// Mirrors UniversalDenoiserCB in src/DX12/UniversalDenoiser.h (96 bytes, 16-byte aligned).
cbuffer UniversalDenoiserCB : register(b0)
{
	uint Width;
	uint Height;
	uint FrameIndex;
	uint StepSize;

	float RcpWidth;
	float RcpHeight;
	float TemporalAlpha;
	float PhiDepth;

	float PhiNormal;
	float PhiLuminance;
	float HistoryMaxLength;
	float RoughnessLobeWeight;

	float CameraFar;
	float CameraNear;
	float CameraRange;
	float CameraFarNear;

	uint ReverseZ;
	uint ResetHistory;
	uint IterationIndex;
	uint IterationCount;

	uint ChannelFlags;
	uint WriteFinalOutput;
	uint HistoryWritePass;
	uint Pad0;
};

// IEEE-754 exponent-mask finite check (not optimized away by FXC /O3 or DXC -O3).
bool DenoiserIsFinite(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float DenoiserSanitize(float v)
{
	return DenoiserIsFinite(v) ? v : 0.0;
}

float2 DenoiserSanitize2(float2 v)
{
	return float2(DenoiserSanitize(v.x), DenoiserSanitize(v.y));
}

float3 DenoiserSanitize3(float3 v)
{
	return float3(DenoiserSanitize(v.x), DenoiserSanitize(v.y), DenoiserSanitize(v.z));
}

float4 DenoiserSanitize4(float4 v)
{
	return float4(DenoiserSanitize(v.x), DenoiserSanitize(v.y), DenoiserSanitize(v.z), DenoiserSanitize(v.w));
}

float3 DenoiserSafeNormalize(float3 v, float3 fallback)
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && DenoiserIsFinite(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

float DenoiserRGBToLuma(float3 rgb)
{
	return dot(max(rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
}

// Soft firefly suppression so extreme 1-spp specular/GI spikes do not poison temporal moments.
float3 DenoiserSoftClampRGB(float3 rgb)
{
	rgb = max(DenoiserSanitize3(rgb), 0.0);
	float lum = DenoiserRGBToLuma(rgb);
	if (lum > kDenoiserMaxRadianceLuma) {
		float compressed = kDenoiserMaxRadianceLuma * (1.0 + log2(lum / kDenoiserMaxRadianceLuma) * 0.25);
		rgb *= compressed / max(lum, 1e-5);
	}
	return rgb;
}

// Matches GBuffer::DecodeNormal in package/Shaders/Common/GBuffer.hlsli.
float3 DenoiserDecodeGBufferNormal(float2 f)
{
	f = f * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return -DenoiserSafeNormalize(n, float3(0.0, 0.0, 1.0));
}

// Unit-vector octahedral encode/decode for compact FP32 geometry history storage.
float2 DenoiserOctEncode(float3 n)
{
	float invL1 = rcp(max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6));
	n *= invL1;
	if (n.z < 0.0) {
		float2 signNotZero = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * signNotZero;
	}
	return n.xy * 0.5 + 0.5;
}

float3 DenoiserOctDecode(float2 uv)
{
	float2 f = uv * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return DenoiserSafeNormalize(n, float3(0.0, 0.0, 1.0));
}

// Decodes either device depth in [0, 1] (Standard-Z or Reverse-Z) or already-linear depth (> 1.0)
// into positive linear view-space depth. Returns 0.0 for sky / invalid pixels.
float DenoiserDecodeLinearDepth(float rawDepth, out bool isSky)
{
	if (!DenoiserIsFinite(rawDepth)) {
		isSky = true;
		return 0.0;
	}

	// Already-linear positive depth path (values strictly > 1.0).
	if (rawDepth > 1.0) {
		float farCutoff = max(CameraFar * 0.995, 1000.0);
		isSky = (rawDepth >= farCutoff);
		return isSky ? 0.0 : rawDepth;
	}

	if (ReverseZ != 0u) {
		isSky = (rawDepth <= kDenoiserSkyDepthEpsilon);
		if (isSky) {
			return 0.0;
		}
		float denom = max(rawDepth * CameraRange + CameraNear, 1e-6);
		return CameraFarNear / denom;
	} else {
		isSky = (rawDepth >= 1.0 - kDenoiserSkyDepthEpsilon) || (rawDepth < 0.0);
		if (isSky) {
			return 0.0;
		}
		float denom = max(-rawDepth * CameraRange + CameraFar, 1e-6);
		return CameraFarNear / denom;
	}
}

// Extracts perceptual roughness in [0.04, 1.0] from Skyrim's NormalRoughnessTexture.z (glossiness).
float DenoiserDecodeRoughness(float glossiness)
{
	return clamp(1.0 - DenoiserSanitize(glossiness), 0.04, 1.0);
}

// Enforces physical L1 SH realizability (|L1| <= sqrt(3) * L0) so DeferredCompositeCS
// ZH3 hallucination never encounters negative irradiance or normalize(0) NaNs.
void DenoiserEnforceL1SHRealizability(inout float4 shY, inout float2 coCg)
{
	shY.x = max(DenoiserSanitize(shY.x), 0.0);
	if (shY.x <= 1e-6) {
		shY = 0.0;
		coCg = 0.0;
		return;
	}
	shY.yzw = DenoiserSanitize3(shY.yzw);
	coCg = DenoiserSanitize2(coCg);

	float l1Norm = length(shY.yzw);
	float maxL1 = shY.x * 1.7320508;
	if (l1Norm > maxL1 && l1Norm > 1e-6) {
		shY.yzw *= (maxL1 / l1Norm);
	}
}

// Computes SVGF++ slope-adaptive depth edge-stopping weight.
float DenoiserDepthWeight(float centerLinZ, float tapLinZ, float depthGrad, float stepSize, float phiDepth)
{
	if (tapLinZ <= 0.0) {
		return 0.0;
	}
	float zDiff = abs(centerLinZ - tapLinZ);
	float hardLimit = max(centerLinZ * 0.20, depthGrad * stepSize * 4.0 + 2.0);
	if (zDiff > hardLimit) {
		return 0.0;
	}
	float sigmaZ = max(phiDepth * (depthGrad * stepSize + centerLinZ * 0.008 + 0.05), 1e-4);
	return exp(-zDiff / sigmaZ);
}

// Computes diffuse normal edge-stopping weight.
float DenoiserNormalWeight(float3 centerNormal, float3 tapNormal, float phiNormal)
{
	float ndot = saturate(dot(centerNormal, tapNormal));
	return (ndot > 1e-4) ? pow(max(ndot, 1e-4), max(phiNormal, 1.0)) : 0.0;
}

// Computes roughness-aware glossy specular edge-stopping weight (normal lobe + roughness similarity + step tightening).
float DenoiserSpecularLobeWeight(
	float3 centerNormal,
	float3 tapNormal,
	float centerRoughness,
	float tapRoughness,
	float stepSize,
	float phiNormal,
	float roughnessLobeWeight)
{
	float ndot = saturate(dot(centerNormal, tapNormal));
	if (ndot <= 1e-4) {
		return 0.0;
	}
	float r2 = centerRoughness * centerRoughness;
	float specNormalPower = min(max(phiNormal, 1.0) * lerp(8.0, 1.0, r2), 1024.0);
	float wNormal = pow(max(ndot, 1e-4), specNormalPower);

	float roughSigma = max(0.05 + 0.15 * centerRoughness, 1e-3);
	float wRough = exp(-abs(centerRoughness - tapRoughness) / roughSigma * max(roughnessLobeWeight, 0.25));

	// Smooth/mirror surfaces tighten their spatial filter footprint on wide À-trous steps
	// to preserve razor-sharp glossy specular lobes without blurring reflections.
	float lobeStepTighten = (stepSize > 1.5) ? saturate(r2 * 5.0 + 0.10) : 1.0;
	return wNormal * wRough * lobeStepTighten;
}

#endif  // __UNIVERSAL_DENOISER_COMMON_HLSLI__
