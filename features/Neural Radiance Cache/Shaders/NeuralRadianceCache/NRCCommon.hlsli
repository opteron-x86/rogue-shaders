// Online Neural Radiance Cache (NRC) — Shared HLSL Constants, Spatial Hash Grid & Math Helpers.
//
// Clean-room GPL-3.0 implementation of a real-time online-trained 4-level multi-resolution
// spatial hash grid + tiny 3-layer MLP (16 -> 32 -> 32 -> 3, 1,635 weights) using
// Müller et al. (SIGGRAPH 2021) Relative-L2 loss and GPU Adam optimization.
//
// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#ifndef __NRC_COMMON_HLSLI__
#define __NRC_COMMON_HLSLI__

// Network & Spatial Hash Grid topology (mirrored in src/NRC/OnlineNRC.h)
static const uint NRC_HASH_LEVELS = 4u;
static const uint NRC_HASH_BUCKETS_PER_LEVEL = 16384u;
static const uint NRC_HASH_BUCKET_MASK = 0x3FFFu;
static const uint NRC_HASH_FEATURES_PER_LEVEL = 2u;
static const uint NRC_TOTAL_HASH_BUCKETS = 65536u;  // 4 * 16,384 float2 entries
static const uint NRC_TOTAL_HASH_FLOATS = 131072u;  // 4 * 16,384 * 2 scalar floats

static const uint NRC_MLP_INPUT_DIM = 16u;  // 8 hash + 3 normalWS + 1 skyHemisphere + 2 normalWS^2 + 1 roughness + 1 albedoLum
static const uint NRC_MLP_HIDDEN_DIM = 32u;
static const uint NRC_MLP_OUTPUT_DIM = 3u;

static const uint NRC_OFFSET_W0 = 0u;     // 32 x 16 = 512
static const uint NRC_OFFSET_W1 = 512u;   // 32 x 32 = 1024
static const uint NRC_OFFSET_W2 = 1536u;  //  3 x 32 =   96
static const uint NRC_OFFSET_B2 = 1632u;  //  3 biases
static const uint NRC_MLP_WEIGHT_COUNT = 1635u;

// NRCParamsCB::Flags bitmask (mirrored in src/NRC/OnlineNRC.h)
static const uint NRC_FLAG_LINEAR_LIGHTING = 1u << 0u;
static const uint NRC_FLAG_ACESCG = 1u << 1u;
static const uint NRC_FLAG_INTERIOR = 1u << 2u;

// Fixed-point quantization scale for atomic gradient accumulation (int32 overflow-free up to 8192 samples)
static const float NRC_GRAD_FIXED_SCALE = 8192.0;
static const float NRC_INV_GRAD_FIXED_SCALE = 1.0 / 8192.0;
static const float NRC_SAMPLE_GRAD_CLAMP = 4.0;
static const float NRC_LOSS_FIXED_SCALE = 1024.0;
static const float NRC_REL_L2_EPSILON = 0.005;
static const float NRC_FIRST_PERSON_Z = 18.0;
static const float NRC_MAX_OUTPUT_LUM = 0.50;
static const float NRC_SKY_DEPTH_EPSILON = 1e-6;

// Adam optimizer hyperparameters
static const float NRC_ADAM_BETA1 = 0.9;
static const float NRC_ADAM_BETA2 = 0.99;
static const float NRC_ADAM_EPS = 1e-4;
static const float NRC_ADAM_GRAD_CLIP = 2.0;
static const float NRC_ADAM_WEIGHT_DECAY = 1e-5;

// Base spatial hash voxel sizes in Skyrim world units (~70 units = 1 meter)
static const float NRC_BASE_VOXEL_SIZES[4] = { 32.0, 96.0, 288.0, 864.0 };

// Mirrors nrc::NRCParamsCB in src/NRC/OnlineNRC.h (256 bytes, 16-byte aligned).
cbuffer NRCParamsCB : register(b0)
{
	row_major float4x4 CameraViewProjInverse;  // 0..63
	row_major float4x4 CameraViewInverse;      // 64..127
	float4 CameraPosAdjust;                    // 128..143
	float4 CameraData;                         // 144..159  (far, near, far-near, far*near)
	float2 FrameDim;                           // 160..167
	float2 RcpFrameDim;                        // 168..175
	float2 OutputDim;                          // 176..183
	float2 RcpOutputDim;                       // 184..191
	uint2 SampleGridDim;                       // 192..199
	uint SampleCount;                          // 200..203
	uint FrameIndex;                           // 204..207
	uint TrainingStep;                         // 208..211
	float LearningRate;                        // 212..215
	float HashScale;                           // 216..219
	float RcpPreExposure;                      // 220..223
	uint ReverseZ;                             // 224..227
	uint EnableErrorHeatmap;                   // 228..231
	float MultiBounceStrength;                 // 232..235
	uint Flags;                                // 236..239
	float DistanceFadeStart;                   // 240..243
	float DistanceFadeEnd;                     // 244..247
	float BounceReflectanceScale;              // 248..251
	float MaxInputLuminance;                   // 252..255
};

bool NRCIsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float NRCSanitizeFloat(float v)
{
	return NRCIsFiniteFloat(v) ? v : 0.0;
}

float2 NRCSanitizeFloat2(float2 v)
{
	return float2(NRCSanitizeFloat(v.x), NRCSanitizeFloat(v.y));
}

float3 NRCSanitizeFloat3(float3 v)
{
	return float3(NRCSanitizeFloat(v.x), NRCSanitizeFloat(v.y), NRCSanitizeFloat(v.z));
}

float3 NRCSafeNormalize(float3 v, float3 fallback)
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && NRCIsFiniteFloat(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

bool NRCIsSkyOrInvalidDepth(float rawDepth)
{
	if (!NRCIsFiniteFloat(rawDepth)) {
		return true;
	}
	return (rawDepth <= NRC_SKY_DEPTH_EPSILON) || (rawDepth >= 1.0 - NRC_SKY_DEPTH_EPSILON);
}

// Mirrors SharedData::GetScreenDepth(rawDepth) for both Standard-Z and Reverse-Z.
float NRCGetLinearDepth(float rawDepth)
{
	float denom = (ReverseZ != 0u) ? (rawDepth * CameraData.z + CameraData.y) : (-rawDepth * CameraData.z + CameraData.x);
	float linZ = CameraData.w / max(denom, 1e-5);
	return NRCIsFiniteFloat(linZ) ? max(linZ, 0.0) : 1e9;
}

bool NRCIsLocalSurface(float rawDepth, out float linZ)
{
	linZ = 0.0;
	if (NRCIsSkyOrInvalidDepth(rawDepth)) {
		return false;
	}
	linZ = NRCGetLinearDepth(rawDepth);
	return (linZ >= NRC_FIRST_PERSON_Z) && (linZ < DistanceFadeEnd);
}

float NRCDistanceFade(float camDist)
{
	return 1.0 - smoothstep(DistanceFadeStart, DistanceFadeEnd, camDist);
}

// Mirrors GBuffer::DecodeNormal in package/Shaders/Common/GBuffer.hlsli.
float3 NRCDecodeNormalVS(float2 enc)
{
	float2 f = enc * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return -NRCSafeNormalize(n, float3(0.0, 0.0, 1.0));
}

// Reconstructs camera-relative world position directly from viewport UV and native depth (preserves full Reverse-Z precision).
float3 NRCReconstructCamRelWS(float2 viewportUV, float rawDepth)
{
	float4 clipPos = float4(2.0 * float2(viewportUV.x, 1.0 - viewportUV.y) - 1.0, rawDepth, 1.0);
	float4 worldPos = mul(CameraViewProjInverse, clipPos);
	float denom = max(abs(worldPos.w), 1e-6);
	float signW = (worldPos.w >= 0.0) ? 1.0 : -1.0;
	return NRCSanitizeFloat3(worldPos.xyz * (signW / denom));
}

// Small normal offset (1/8 of finest voxel) prevents front/back-side spatial hash bleed on thin walls, rocks, and trunks.
float3 NRCComputeHashPos(float3 absPosWS, float3 normalWS)
{
	return absPosWS + normalWS * (4.0 * max(HashScale, 0.05));
}

float NRCSafePowGamma(float v, float gamma)
{
	return (v > 1e-7) ? pow(abs(v), gamma) : 0.0;
}

float3 NRCSafePowGamma3(float3 v, float gamma)
{
	return float3(
		NRCSafePowGamma(v.x, gamma),
		NRCSafePowGamma(v.y, gamma),
		NRCSafePowGamma(v.z, gamma));
}

float NRCLuminance(float3 rgb)
{
	float3 coeffs = ((Flags & NRC_FLAG_ACESCG) != 0u) ?
	                    float3(0.2722287168, 0.6740817658, 0.0536895174) :
	                    float3(0.2126, 0.7152, 0.0722);
	return max(dot(rgb, coeffs), 0.0);
}

// Mirrors DeferredCompositeCS: ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale).
float3 NRCDecodeLinearAlbedo(float3 rawAlbedoRGB)
{
	float3 alb = saturate(NRCSanitizeFloat3(rawAlbedoRGB));
	if ((Flags & NRC_FLAG_LINEAR_LIGHTING) != 0u) {
		return alb;
	}
	return NRCSafePowGamma3(saturate(alb * (1.0 / 0.65)), 1.6);
}

// Converts kMAIN into physically bounded secondary diffuse bounce radiance (never raw sunlit/fogged primary color).
float3 NRCComputeBounceTarget(float3 rawMainRGB, float3 linAlbedo, float roughness, float distFade)
{
	float3 linearRad = max(NRCSanitizeFloat3(rawMainRGB), 0.0);
	if ((Flags & NRC_FLAG_LINEAR_LIGHTING) != 0u) {
		linearRad *= RcpPreExposure;
	} else {
		// Mirrors ColorManagement::SceneToLinear (TransferFunctions::GameGammaToLinear, gamma 1.6) when Linear Lighting is off.
		linearRad = NRCSafePowGamma3(linearRad, 1.6);
	}

	// Smooth knee firefly suppression: linear below half-ceiling, strictly bounded <= MaxInputLuminance (4.0).
	float maxLum = max(MaxInputLuminance, 1.0);
	float knee = maxLum * 0.5;
	float lum = NRCLuminance(linearRad);
	if (lum > knee) {
		float excess = lum - knee;
		float clampedLum = knee + knee * (excess / (excess + knee));
		linearRad *= clampedLum / max(lum, 1e-5);
	}

	// Attenuate specular-dominated reflections on glossy/dark surfaces so mirror sky glints never pollute diffuse bounce.
	float r = saturate(roughness);
	float albedoLum = saturate(NRCLuminance(linAlbedo));
	float diffuseWeight = lerp(0.35, 1.0, r);
	float specSuppress = lerp(saturate(albedoLum * 2.5 + 0.15), 1.0, smoothstep(0.15, 0.65, r));

	float3 bounceRad = linearRad * (BounceReflectanceScale * diffuseWeight * specSuppress * saturate(distFade));
	return clamp(NRCSanitizeFloat3(bounceRad), 0.0, 1.25);
}

// Soft luminance ceiling on inferred bounce radiance so transients never create a screen-wide veil.
float3 NRCCapPredictedBounce(float3 predRad)
{
	float3 safeRad = max(NRCSanitizeFloat3(predRad), 0.0);
	float lum = NRCLuminance(safeRad);
	if (lum > NRC_MAX_OUTPUT_LUM) {
		float excess = lum - NRC_MAX_OUTPUT_LUM;
		float cappedLum = NRC_MAX_OUTPUT_LUM + 0.15 * (excess / (excess + 0.35));
		safeRad *= cappedLum / max(lum, 1e-5);
	}
	return clamp(safeRad, 0.0, 1.25);
}

// Numerically stable positive Softplus output activation: softplus(z) = max(z,0) + log(1 + exp(-|z|)).
float NRCSoftplus(float z)
{
	float zc = clamp(NRCSanitizeFloat(z), -16.0, 64.0);
	return max(zc, 0.0) + log(1.0 + exp(-abs(zc)));
}

// Exact derivative of clamped Softplus: sigmoid(z) inside [-16, 64], 0 outside.
float NRCSoftplusDeriv(float z)
{
	if (!NRCIsFiniteFloat(z) || z < -16.0 || z > 64.0) {
		return 0.0;
	}
	float zc = clamp(z, -16.0, 16.0);
	return rcp(1.0 + exp(-zc));
}

// 3D spatial hash with Murmur-style avalanche mixing into [level * 16384 .. (level+1) * 16384 - 1].
uint NRCHashCoord3D(int3 p, uint level)
{
	uint ux = asuint(p.x);
	uint uy = asuint(p.y);
	uint uz = asuint(p.z);
	uint h = (ux * 73856093u) ^ (uy * 19349663u) ^ (uz * 83492791u) ^ (level * 2654435761u);
	h ^= h >> 16u;
	h *= 0x7FEB352Du;
	h ^= h >> 15u;
	return (level << 14u) | (h & NRC_HASH_BUCKET_MASK);
}

// Low-discrepancy R2 + PCG stratified per-tile jitter in [0, 1)^2.
float2 NRCStratifiedJitter(uint2 tileCoord, uint frameIndex)
{
	uint seed = tileCoord.x * 1973u + tileCoord.y * 9277u + 26699u;
	seed = (seed ^ 61u) ^ (seed >> 16u);
	seed *= 9u;
	seed = seed ^ (seed >> 4u);
	seed *= 0x27D4EB2Du;
	seed = seed ^ (seed >> 15u);

	float2 tileOffset = float2(
		float(seed & 0xFFFFu) * (1.0 / 65536.0),
		float(seed >> 16u) * (1.0 / 65536.0));

	// Golden plastic constant R2 sequence advances smoothly every frame
	float2 r2 = frac(float2(0.7548776662, 0.5698402910) * float(frameIndex & 0xFFFFu));
	return frac(tileOffset + r2);
}

// Computes the 8 trilinear corner indices and weights for a given spatial hash level.
void NRCComputeTrilinearLevel(
	float3 absPosWS,
	uint level,
	out uint cornerIdx[8],
	out float cornerW[8])
{
	float voxelSize = NRC_BASE_VOXEL_SIZES[level] * max(HashScale, 0.05);
	float3 scaled = absPosWS / voxelSize;
	float3 baseF = floor(scaled);
	int3 p0 = int3(baseF);
	float3 f = saturate(scaled - baseF);
	float3 omf = 1.0 - f;

	cornerIdx[0] = NRCHashCoord3D(p0 + int3(0, 0, 0), level);
	cornerIdx[1] = NRCHashCoord3D(p0 + int3(1, 0, 0), level);
	cornerIdx[2] = NRCHashCoord3D(p0 + int3(0, 1, 0), level);
	cornerIdx[3] = NRCHashCoord3D(p0 + int3(1, 1, 0), level);
	cornerIdx[4] = NRCHashCoord3D(p0 + int3(0, 0, 1), level);
	cornerIdx[5] = NRCHashCoord3D(p0 + int3(1, 0, 1), level);
	cornerIdx[6] = NRCHashCoord3D(p0 + int3(0, 1, 1), level);
	cornerIdx[7] = NRCHashCoord3D(p0 + int3(1, 1, 1), level);

	cornerW[0] = omf.x * omf.y * omf.z;
	cornerW[1] = f.x * omf.y * omf.z;
	cornerW[2] = omf.x * f.y * omf.z;
	cornerW[3] = f.x * f.y * omf.z;
	cornerW[4] = omf.x * omf.y * f.z;
	cornerW[5] = f.x * omf.y * f.z;
	cornerW[6] = omf.x * f.y * f.z;
	cornerW[7] = f.x * f.y * f.z;
}

// Trilinearly queries one level of the spatial hash grid.
float2 NRCSampleHashLevel(StructuredBuffer<float2> hashTable, float3 absPosWS, uint level)
{
	uint idx[8];
	float w[8];
	NRCComputeTrilinearLevel(absPosWS, level, idx, w);

	float2 feat = float2(0.0, 0.0);
	[unroll] for (uint c = 0u; c < 8u; ++c)
	{
		feat += hashTable[idx[c]] * w[c];
	}
	return NRCSanitizeFloat2(feat);
}

// Quantizes a clamped per-sample gradient into int32 fixed-point for atomic accumulation.
int NRCQuantizeGrad(float g)
{
	float gc = clamp(NRCSanitizeFloat(g), -NRC_SAMPLE_GRAD_CLAMP, NRC_SAMPLE_GRAD_CLAMP);
	return int(round(gc * NRC_GRAD_FIXED_SCALE));
}

// Turbo-inspired perceptual heatmap ramp for visualizing relative radiance prediction error.
// Deep blue = converged low error (<0.05), cyan/green = moderate, yellow/orange = converging, red = high error.
float3 NRCErrorColorRamp(float t)
{
	t = saturate(t);
	float3 c0 = float3(0.06, 0.12, 0.48);  // Deep blue (converged)
	float3 c1 = float3(0.05, 0.65, 0.72);  // Cyan
	float3 c2 = float3(0.45, 0.88, 0.22);  // Green-yellow
	float3 c3 = float3(0.98, 0.68, 0.08);  // Amber
	float3 c4 = float3(0.95, 0.12, 0.12);  // Crimson (high error)

	if (t < 0.25)
		return lerp(c0, c1, t * 4.0);
	if (t < 0.50)
		return lerp(c1, c2, (t - 0.25) * 4.0);
	if (t < 0.75)
		return lerp(c2, c3, (t - 0.50) * 4.0);
	return lerp(c3, c4, (t - 0.75) * 4.0);
}

#endif  // __NRC_COMMON_HLSLI__
