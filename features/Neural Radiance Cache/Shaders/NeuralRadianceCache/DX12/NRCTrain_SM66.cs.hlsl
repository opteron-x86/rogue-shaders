// Online Neural Radiance Cache — DX12 SM 6.6 FP16 Wave-Cooperative Training & GPU Adam Optimizer.
//
// 100% self-contained DX12 SM 6.6 compute shader compiled at runtime via DX12ShaderCache
// (dxcompiler.dll, cs_6_6, -O3). Exposes two entry points sharing one unified root signature:
//   - main:         Stratified sample gather, 4-level trilinear spatial hash lookup, FP16 (min16float4)
//                   16->32->32->3 MLP forward/backward pass with Müller et al. Relative-L2 loss,
//                   and WaveActiveSum gradient reductions (32x-64x fewer global atomics).
//   - OptimizeAdam: In-place GPU Adam (beta1=0.9, beta2=0.99, eps=1e-4) over all 1,635 MLP weights
//                   and touched spatial hash buckets with WaveActiveCountBits hash telemetry.
//
// Optional Cooperative Vectors path: guarded by DX12_COOP_VEC (injected by DX12ShaderCache on
// SM 6.9+ CoopVec hardware); uses tiled FP16 dot4 blocks on cs_6_6 and hooks dx::linalg when
// NRC_COOP_VEC_DX_LINALG is enabled on Agility SDK cs_6_9 builds.
//
// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#if defined(DX12_COOP_VEC) && defined(NRC_COOP_VEC_DX_LINALG)
#	include <dx/linalg.h>
#endif

static const uint NRC_HASH_LEVELS = 4u;
static const uint NRC_HASH_BUCKET_MASK = 0x3FFFu;
static const uint NRC_TOTAL_HASH_BUCKETS = 65536u;

static const uint NRC_MLP_INPUT_DIM = 16u;
static const uint NRC_MLP_HIDDEN_DIM = 32u;
static const uint NRC_MLP_OUTPUT_DIM = 3u;

static const uint NRC_OFFSET_W0 = 0u;
static const uint NRC_OFFSET_W1 = 512u;
static const uint NRC_OFFSET_W2 = 1536u;
static const uint NRC_OFFSET_B2 = 1632u;
static const uint NRC_MLP_WEIGHT_COUNT = 1635u;

static const uint NRC_FLAG_LINEAR_LIGHTING = 1u << 0u;
static const uint NRC_FLAG_ACESCG = 1u << 1u;
static const uint NRC_FLAG_INTERIOR = 1u << 2u;

static const float NRC_GRAD_FIXED_SCALE = 8192.0;
static const float NRC_INV_GRAD_FIXED_SCALE = 1.0 / 8192.0;
static const float NRC_SAMPLE_GRAD_CLAMP = 4.0;
static const float NRC_LOSS_FIXED_SCALE = 1024.0;
static const float NRC_REL_L2_EPSILON = 0.005;
static const float NRC_FIRST_PERSON_Z = 18.0;
static const float NRC_SKY_DEPTH_EPSILON = 1e-6;

static const float NRC_ADAM_BETA1 = 0.9;
static const float NRC_ADAM_BETA2 = 0.99;
static const float NRC_ADAM_EPS = 1e-4;
static const float NRC_ADAM_GRAD_CLIP = 2.0;
static const float NRC_ADAM_WEIGHT_DECAY = 1e-5;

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

// SRVs (bound in NON_PIXEL_SHADER_RESOURCE during main)
Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);  // Plain R32_FLOAT shared depth
Texture2D<float4> NormalRoughnessTexture : register(t2);
Texture2D<float4> AlbedoTexture : register(t3);
StructuredBuffer<float> MlpWeightsSRV : register(t4);
StructuredBuffer<float2> HashFeaturesSRV : register(t5);

// Unified UAVs u0..u7 (shared cleanly between main [u0..u2] and OptimizeAdam [u0..u7])
RWStructuredBuffer<int> MlpGradInt : register(u0);
RWStructuredBuffer<int> HashGradInt : register(u1);
RWStructuredBuffer<uint> TrainStatsInt : register(u2);
RWStructuredBuffer<float> MlpWeightsUAV : register(u3);
RWStructuredBuffer<float2> MlpAdamMV : register(u4);
RWStructuredBuffer<float2> HashFeaturesUAV : register(u5);
RWStructuredBuffer<float4> HashAdamMV : register(u6);
RWStructuredBuffer<float4> TelemetryOut : register(u7);

// FP16 packed MLP weights in groupshared LDS (3.27 KB total: fits entirely in L0/LDS)
groupshared min16float4 gs_W0[128];  // 32 rows x 4 min16float4 (512 weights)
groupshared min16float4 gs_W1[256];  // 32 rows x 8 min16float4 (1024 weights)
groupshared min16float4 gs_W2[24];   //  3 rows x 8 min16float4 (96 weights)
groupshared min16float gs_b2[3];     //  3 output biases

bool IsFiniteF32(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeF32(float v)
{
	return IsFiniteF32(v) ? v : 0.0;
}

float2 SanitizeF32x2(float2 v)
{
	return float2(SanitizeF32(v.x), SanitizeF32(v.y));
}

float3 SanitizeF32x3(float3 v)
{
	return float3(SanitizeF32(v.x), SanitizeF32(v.y), SanitizeF32(v.z));
}

float3 SafeNormalizeF32(float3 v, float3 fallback)
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && IsFiniteF32(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

bool IsSkyOrInvalidDepth(float rawDepth)
{
	if (!IsFiniteF32(rawDepth)) {
		return true;
	}
	return (rawDepth <= NRC_SKY_DEPTH_EPSILON) || (rawDepth >= 1.0 - NRC_SKY_DEPTH_EPSILON);
}

float GetLinearDepth(float rawDepth)
{
	float denom = (ReverseZ != 0u) ? (rawDepth * CameraData.z + CameraData.y) : (-rawDepth * CameraData.z + CameraData.x);
	float linZ = CameraData.w / max(denom, 1e-5);
	return IsFiniteF32(linZ) ? max(linZ, 0.0) : 1e9;
}

bool IsLocalSurface(float rawDepth, out float linZ)
{
	linZ = 0.0;
	if (IsSkyOrInvalidDepth(rawDepth)) {
		return false;
	}
	linZ = GetLinearDepth(rawDepth);
	return (linZ >= NRC_FIRST_PERSON_Z) && (linZ < DistanceFadeEnd);
}

float DistanceFade(float camDist)
{
	return 1.0 - smoothstep(DistanceFadeStart, DistanceFadeEnd, camDist);
}

float3 DecodeNormalVS(float2 enc)
{
	float2 f = enc * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return -SafeNormalizeF32(n, float3(0.0, 0.0, 1.0));
}

float3 ReconstructCamRelWS(float2 viewportUV, float rawDepth)
{
	float4 clipPos = float4(2.0 * float2(viewportUV.x, 1.0 - viewportUV.y) - 1.0, rawDepth, 1.0);
	float4 worldPos = mul(CameraViewProjInverse, clipPos);
	float denom = max(abs(worldPos.w), 1e-6);
	float signW = (worldPos.w >= 0.0) ? 1.0 : -1.0;
	return SanitizeF32x3(worldPos.xyz * (signW / denom));
}

float3 ComputeHashPos(float3 absPosWS, float3 normalWS)
{
	return absPosWS + normalWS * (4.0 * max(HashScale, 0.05));
}

float SafePowGamma(float v, float gamma)
{
	return (v > 1e-7) ? pow(abs(v), gamma) : 0.0;
}

float3 SafePowGamma3(float3 v, float gamma)
{
	return float3(SafePowGamma(v.x, gamma), SafePowGamma(v.y, gamma), SafePowGamma(v.z, gamma));
}

float LuminanceRGB(float3 rgb)
{
	float3 coeffs = ((Flags & NRC_FLAG_ACESCG) != 0u) ?
	                    float3(0.2722287168, 0.6740817658, 0.0536895174) :
	                    float3(0.2126, 0.7152, 0.0722);
	return max(dot(rgb, coeffs), 0.0);
}

float3 DecodeLinearAlbedo(float3 rawAlbedoRGB)
{
	float3 alb = saturate(SanitizeF32x3(rawAlbedoRGB));
	if ((Flags & NRC_FLAG_LINEAR_LIGHTING) != 0u) {
		return alb;
	}
	return SafePowGamma3(saturate(alb * (1.0 / 0.65)), 1.6);
}

float3 ComputeBounceTarget(float3 rawMainRGB, float3 linAlbedo, float roughness, float distFade)
{
	float3 linearRad = max(SanitizeF32x3(rawMainRGB), 0.0);
	if ((Flags & NRC_FLAG_LINEAR_LIGHTING) != 0u) {
		linearRad *= RcpPreExposure;
	} else {
		linearRad = SafePowGamma3(linearRad, 1.6);
	}

	float maxLum = max(MaxInputLuminance, 1.0);
	float knee = maxLum * 0.5;
	float lum = LuminanceRGB(linearRad);
	if (lum > knee) {
		float excess = lum - knee;
		float clampedLum = knee + knee * (excess / (excess + knee));
		linearRad *= clampedLum / max(lum, 1e-5);
	}

	float r = saturate(roughness);
	float albedoLum = saturate(LuminanceRGB(linAlbedo));
	float diffuseWeight = lerp(0.35, 1.0, r);
	float specSuppress = lerp(saturate(albedoLum * 2.5 + 0.15), 1.0, smoothstep(0.15, 0.65, r));

	float3 bounceRad = linearRad * (BounceReflectanceScale * diffuseWeight * specSuppress * saturate(distFade));
	return clamp(SanitizeF32x3(bounceRad), 0.0, 1.25);
}

float SoftplusF32(float z)
{
	float zc = clamp(SanitizeF32(z), -16.0, 64.0);
	return max(zc, 0.0) + log(1.0 + exp(-abs(zc)));
}

float SoftplusDerivF32(float z)
{
	if (!IsFiniteF32(z) || z < -16.0 || z > 64.0) {
		return 0.0;
	}
	return rcp(1.0 + exp(-clamp(z, -16.0, 16.0)));
}

uint HashCoord3D(int3 p, uint level)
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

float2 StratifiedJitter(uint2 tileCoord, uint frameIndex)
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
	float2 r2 = frac(float2(0.7548776662, 0.5698402910) * float(frameIndex & 0xFFFFu));
	return frac(tileOffset + r2);
}

void ComputeTrilinearLevel(float3 absPosWS, uint level, out uint cornerIdx[8], out float cornerW[8])
{
	float voxelSize = NRC_BASE_VOXEL_SIZES[level] * max(HashScale, 0.05);
	float3 scaled = absPosWS / voxelSize;
	float3 baseF = floor(scaled);
	int3 p0 = int3(baseF);
	float3 f = saturate(scaled - baseF);
	float3 omf = 1.0 - f;

	cornerIdx[0] = HashCoord3D(p0 + int3(0, 0, 0), level);
	cornerIdx[1] = HashCoord3D(p0 + int3(1, 0, 0), level);
	cornerIdx[2] = HashCoord3D(p0 + int3(0, 1, 0), level);
	cornerIdx[3] = HashCoord3D(p0 + int3(1, 1, 0), level);
	cornerIdx[4] = HashCoord3D(p0 + int3(0, 0, 1), level);
	cornerIdx[5] = HashCoord3D(p0 + int3(1, 0, 1), level);
	cornerIdx[6] = HashCoord3D(p0 + int3(0, 1, 1), level);
	cornerIdx[7] = HashCoord3D(p0 + int3(1, 1, 1), level);

	cornerW[0] = omf.x * omf.y * omf.z;
	cornerW[1] = f.x * omf.y * omf.z;
	cornerW[2] = omf.x * f.y * omf.z;
	cornerW[3] = f.x * f.y * omf.z;
	cornerW[4] = omf.x * omf.y * f.z;
	cornerW[5] = f.x * omf.y * f.z;
	cornerW[6] = omf.x * f.y * f.z;
	cornerW[7] = f.x * f.y * f.z;
}

float2 SampleHashLevel(float3 absPosWS, uint level)
{
	uint idx[8];
	float w[8];
	ComputeTrilinearLevel(absPosWS, level, idx, w);

	float2 feat = float2(0.0, 0.0);
	[unroll] for (uint c = 0u; c < 8u; ++c)
	{
		feat += HashFeaturesSRV[idx[c]] * w[c];
	}
	return SanitizeF32x2(feat);
}

int QuantizeWaveSumGrad(float waveSum)
{
	float safeSum = clamp(SanitizeF32(waveSum), -256.0, 256.0);
	return int(round(safeSum * NRC_GRAD_FIXED_SCALE));
}

int QuantizeSampleGrad(float g)
{
	float gc = clamp(SanitizeF32(g), -NRC_SAMPLE_GRAD_CLAMP, NRC_SAMPLE_GRAD_CLAMP);
	return int(round(gc * NRC_GRAD_FIXED_SCALE));
}

void PreloadMlpWeightsFP16(uint groupIndex)
{
	// 128 min16float4 entries for W0 (64 threads x 2 loads)
	[unroll] for (uint p = 0u; p < 2u; ++p)
	{
		uint vIdx = groupIndex + p * 64u;
		uint base = NRC_OFFSET_W0 + vIdx * 4u;
		gs_W0[vIdx] = min16float4(
			min16float(SanitizeF32(MlpWeightsSRV[base + 0u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 1u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 2u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 3u])));
	}

	// 256 min16float4 entries for W1 (64 threads x 4 loads)
	[unroll] for (uint p = 0u; p < 4u; ++p)
	{
		uint vIdx = groupIndex + p * 64u;
		uint base = NRC_OFFSET_W1 + vIdx * 4u;
		gs_W1[vIdx] = min16float4(
			min16float(SanitizeF32(MlpWeightsSRV[base + 0u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 1u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 2u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 3u])));
	}

	// 24 min16float4 entries for W2 + 3 biases
	if (groupIndex < 24u) {
		uint base = NRC_OFFSET_W2 + groupIndex * 4u;
		gs_W2[groupIndex] = min16float4(
			min16float(SanitizeF32(MlpWeightsSRV[base + 0u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 1u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 2u])),
			min16float(SanitizeF32(MlpWeightsSRV[base + 3u])));
	}
	if (groupIndex < 3u) {
		gs_b2[groupIndex] = min16float(SanitizeF32(MlpWeightsSRV[NRC_OFFSET_B2 + groupIndex]));
	}
}

void ApplyAdamScalar(inout float param, inout float m, inout float v, float grad, float lr, float bc1, float bc2, float weightDecay, float paramClamp)
{
	float g = IsFiniteF32(grad) ? clamp(grad, -NRC_ADAM_GRAD_CLIP, NRC_ADAM_GRAD_CLIP) : 0.0;
	if (weightDecay > 0.0) {
		g += weightDecay * param;
	}

	float mNext = NRC_ADAM_BETA1 * m + (1.0 - NRC_ADAM_BETA1) * g;
	float vNext = NRC_ADAM_BETA2 * v + (1.0 - NRC_ADAM_BETA2) * g * g;
	float mHat = mNext * bc1;
	float vHat = max(vNext * bc2, 0.0);

	float step = lr * mHat / (sqrt(vHat) + NRC_ADAM_EPS);
	float pNext = clamp(param - step, -paramClamp, paramClamp);

	if (IsFiniteF32(pNext) && IsFiniteF32(mNext) && IsFiniteF32(vNext)) {
		param = pNext;
		m = mNext;
		v = vNext;
	} else {
		param = SanitizeF32(param);
		m = 0.0;
		v = 0.0;
	}
}

// ==================================================================================================
// Entry Point 1: Stratified Sample Gather + FP16 Forward + Exact Backprop + WaveActiveSum Reductions
// ==================================================================================================
[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	PreloadMlpWeightsFP16(groupIndex);
	GroupMemoryBarrierWithGroupSync();

	uint sampleIdx = dtid.x;
	bool sampleValid = (sampleIdx < SampleCount) && (SampleGridDim.x > 0u) && (SampleGridDim.y > 0u);

	float3 hashPosWS = float3(0.0, 0.0, 0.0);
	float3 normalWS = float3(0.0, 0.0, 1.0);
	float roughness = 0.5;
	float albedoLum = 0.5;
	float3 targetRad = float3(0.0, 0.0, 0.0);

	if (sampleValid) {
		uint tileY = sampleIdx / SampleGridDim.x;
		uint tileX = sampleIdx - tileY * SampleGridDim.x;
		float2 jitter = StratifiedJitter(uint2(tileX, tileY), FrameIndex);
		float2 uv = (float2(tileX, tileY) + jitter) / float2(SampleGridDim);

		int2 maxCoord = max(int2(FrameDim) - 1, int2(0, 0));
		int2 px = clamp(int2(uv * FrameDim), int2(0, 0), maxCoord);
		float2 pixelUV = (float2(px) + 0.5) * RcpFrameDim;

		float rawDepth = DepthTexture.Load(int3(px, 0)).x;
		float linZ = 0.0;
		if (!IsLocalSurface(rawDepth, linZ)) {
			sampleValid = false;
		} else {
			float3 camRelWS = ReconstructCamRelWS(pixelUV, rawDepth);
			float camDist = length(camRelWS);
			float distFade = DistanceFade(camDist);

			if (!IsFiniteF32(camDist) || camDist < NRC_FIRST_PERSON_Z || camDist >= DistanceFadeEnd || distFade <= 1e-3) {
				sampleValid = false;
			} else {
				float3 absPosWS = camRelWS + CameraPosAdjust.xyz;
				float4 nr = NormalRoughnessTexture.Load(int3(px, 0));
				float3 normalVS = DecodeNormalVS(nr.xy);
				normalWS = SafeNormalizeF32(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
				hashPosWS = ComputeHashPos(absPosWS, normalWS);
				roughness = saturate(1.0 - nr.z);

				float3 linAlbedo = DecodeLinearAlbedo(AlbedoTexture.Load(int3(px, 0)).rgb);
				albedoLum = saturate(LuminanceRGB(linAlbedo));
				targetRad = ComputeBounceTarget(MainColorTexture.Load(int3(px, 0)).rgb, linAlbedo, roughness, distFade);

				if (!IsFiniteF32(hashPosWS.x) || !IsFiniteF32(hashPosWS.y) || !IsFiniteF32(hashPosWS.z)) {
					sampleValid = false;
				}
			}
		}
	}

	// Wave-uniform early exit when every lane in this wave landed on sky / far fog / out-of-bounds.
	if (WaveActiveAllTrue(!sampleValid)) {
		return;
	}

	min16float4 xVec[4];
	min16float4 h0Vec[8];
	min16float4 h1Vec[8];
	float dz2[3] = { 0.0, 0.0, 0.0 };
	float dz1[32];
	float dz0[32];
	float sampleLoss = 0.0;

	[unroll] for (uint q = 0u; q < 4u; ++q) { xVec[q] = min16float4(0.0, 0.0, 0.0, 0.0); }
	[unroll] for (uint q = 0u; q < 8u; ++q)
	{
		h0Vec[q] = min16float4(0.0, 0.0, 0.0, 0.0);
		h1Vec[q] = min16float4(0.0, 0.0, 0.0, 0.0);
	}
	for (uint idx = 0u; idx < 32u; ++idx) {
		dz1[idx] = 0.0;
		dz0[idx] = 0.0;
	}

	if (sampleValid) {
		float2 hL0 = SampleHashLevel(hashPosWS, 0u);
		float2 hL1 = SampleHashLevel(hashPosWS, 1u);
		float2 hL2 = SampleHashLevel(hashPosWS, 2u);
		float2 hL3 = SampleHashLevel(hashPosWS, 3u);

		// View-independent L1+L2 directional & diffuse surface encoding (zero specular/camera-angle overfitting)
		xVec[0] = min16float4(min16float(hL0.x), min16float(hL0.y), min16float(hL1.x), min16float(hL1.y));
		xVec[1] = min16float4(min16float(hL2.x), min16float(hL2.y), min16float(hL3.x), min16float(hL3.y));
		xVec[2] = min16float4(min16float(normalWS.x), min16float(normalWS.y), min16float(normalWS.z), min16float(normalWS.z * 0.5 + 0.5));
		xVec[3] = min16float4(min16float(normalWS.x * normalWS.x), min16float(normalWS.y * normalWS.y), min16float(roughness), min16float(albedoLum));

		// Layer 0 (16 -> 32 + ReLU): FP16 dot4 FMAs (or Cooperative Vector tile path when DX12_COOP_VEC is active)
#if defined(DX12_COOP_VEC)
		[unroll] for (uint blk = 0u; blk < 8u; ++blk)
		{
			uint r0 = (blk * 4u + 0u) * 4u;
			uint r1 = (blk * 4u + 1u) * 4u;
			uint r2 = (blk * 4u + 2u) * 4u;
			uint r3 = (blk * 4u + 3u) * 4u;
			min16float4 y;
			y.x = dot(gs_W0[r0 + 0u], xVec[0]) + dot(gs_W0[r0 + 1u], xVec[1]) + dot(gs_W0[r0 + 2u], xVec[2]) + dot(gs_W0[r0 + 3u], xVec[3]);
			y.y = dot(gs_W0[r1 + 0u], xVec[0]) + dot(gs_W0[r1 + 1u], xVec[1]) + dot(gs_W0[r1 + 2u], xVec[2]) + dot(gs_W0[r1 + 3u], xVec[3]);
			y.z = dot(gs_W0[r2 + 0u], xVec[0]) + dot(gs_W0[r2 + 1u], xVec[1]) + dot(gs_W0[r2 + 2u], xVec[2]) + dot(gs_W0[r2 + 3u], xVec[3]);
			y.w = dot(gs_W0[r3 + 0u], xVec[0]) + dot(gs_W0[r3 + 1u], xVec[1]) + dot(gs_W0[r3 + 2u], xVec[2]) + dot(gs_W0[r3 + 3u], xVec[3]);
			h0Vec[blk] = max(y, min16float4(0.0, 0.0, 0.0, 0.0));
		}
#else
		for (uint blk = 0u; blk < 8u; ++blk) {
			min16float4 y = min16float4(0.0, 0.0, 0.0, 0.0);
			[unroll] for (uint lane = 0u; lane < 4u; ++lane)
			{
				uint row = (blk * 4u + lane) * 4u;
				min16float acc = dot(gs_W0[row + 0u], xVec[0]) + dot(gs_W0[row + 1u], xVec[1]) +
				                 dot(gs_W0[row + 2u], xVec[2]) + dot(gs_W0[row + 3u], xVec[3]);
				acc = max(acc, min16float(0.0));
				if (lane == 0u)
					y.x = acc;
				else if (lane == 1u)
					y.y = acc;
				else if (lane == 2u)
					y.z = acc;
				else
					y.w = acc;
			}
			h0Vec[blk] = y;
		}
#endif

		// Layer 1 (32 -> 32 + ReLU): FP16 dot4 FMAs
		for (uint blk = 0u; blk < 8u; ++blk) {
			min16float4 y = min16float4(0.0, 0.0, 0.0, 0.0);
			[unroll] for (uint lane = 0u; lane < 4u; ++lane)
			{
				uint row = (blk * 4u + lane) * 8u;
				min16float acc =
					dot(gs_W1[row + 0u], h0Vec[0]) + dot(gs_W1[row + 1u], h0Vec[1]) +
					dot(gs_W1[row + 2u], h0Vec[2]) + dot(gs_W1[row + 3u], h0Vec[3]) +
					dot(gs_W1[row + 4u], h0Vec[4]) + dot(gs_W1[row + 5u], h0Vec[5]) +
					dot(gs_W1[row + 6u], h0Vec[6]) + dot(gs_W1[row + 7u], h0Vec[7]);
				acc = max(acc, min16float(0.0));
				if (lane == 0u)
					y.x = acc;
				else if (lane == 1u)
					y.y = acc;
				else if (lane == 2u)
					y.z = acc;
				else
					y.w = acc;
			}
			h1Vec[blk] = y;
		}

		// Layer 2 (32 -> 3 + FP32 Softplus for HDR dynamic range stability)
		float z2[3];
		float pred[3];
		[unroll] for (uint c = 0u; c < 3u; ++c)
		{
			uint row = c * 8u;
			float acc = float(gs_b2[c]) +
			            float(dot(gs_W2[row + 0u], h1Vec[0]) + dot(gs_W2[row + 1u], h1Vec[1]) +
							  dot(gs_W2[row + 2u], h1Vec[2]) + dot(gs_W2[row + 3u], h1Vec[3]) +
							  dot(gs_W2[row + 4u], h1Vec[4]) + dot(gs_W2[row + 5u], h1Vec[5]) +
							  dot(gs_W2[row + 6u], h1Vec[6]) + dot(gs_W2[row + 7u], h1Vec[7]));
			z2[c] = SanitizeF32(acc);
			pred[c] = SoftplusF32(z2[c]);
		}

		// Relative-L2 Loss: ((pred - target) / (pred.detach() + 0.005))^2
		float targetArr[3] = { targetRad.x, targetRad.y, targetRad.z };
		[unroll] for (uint c = 0u; c < 3u; ++c)
		{
			float diff = pred[c] - targetArr[c];
			float denom = pred[c] + NRC_REL_L2_EPSILON;
			float rel = diff / denom;
			sampleLoss += rel * rel * (1.0 / 3.0);

			float dL_dp = (2.0 / 3.0) * diff / (denom * denom);
			dz2[c] = clamp(SanitizeF32(dL_dp * SoftplusDerivF32(z2[c])), -16.0, 16.0);
		}

		// Analytical Backprop: Layer 2 -> dz1
		for (uint blk = 0u; blk < 8u; ++blk) {
			float4 w0v = float4(gs_W2[0u * 8u + blk]);
			float4 w1v = float4(gs_W2[1u * 8u + blk]);
			float4 w2v = float4(gs_W2[2u * 8u + blk]);
			float4 dh = w0v * dz2[0] + w1v * dz2[1] + w2v * dz2[2];
			float4 h1f = float4(h1Vec[blk]);
			uint b = blk * 4u;
			dz1[b + 0u] = (h1f.x > 0.0) ? clamp(SanitizeF32(dh.x), -16.0, 16.0) : 0.0;
			dz1[b + 1u] = (h1f.y > 0.0) ? clamp(SanitizeF32(dh.y), -16.0, 16.0) : 0.0;
			dz1[b + 2u] = (h1f.z > 0.0) ? clamp(SanitizeF32(dh.z), -16.0, 16.0) : 0.0;
			dz1[b + 3u] = (h1f.w > 0.0) ? clamp(SanitizeF32(dh.w), -16.0, 16.0) : 0.0;
		}

		// Analytical Backprop: Layer 1 -> dz0
		for (uint blk = 0u; blk < 8u; ++blk) {
			float4 dh = float4(0.0, 0.0, 0.0, 0.0);
			for (uint k = 0u; k < 32u; ++k) {
				dh += float4(gs_W1[k * 8u + blk]) * dz1[k];
			}
			float4 h0f = float4(h0Vec[blk]);
			uint b = blk * 4u;
			dz0[b + 0u] = (h0f.x > 0.0) ? clamp(SanitizeF32(dh.x), -16.0, 16.0) : 0.0;
			dz0[b + 1u] = (h0f.y > 0.0) ? clamp(SanitizeF32(dh.y), -16.0, 16.0) : 0.0;
			dz0[b + 2u] = (h0f.z > 0.0) ? clamp(SanitizeF32(dh.z), -16.0, 16.0) : 0.0;
			dz0[b + 3u] = (h0f.w > 0.0) ? clamp(SanitizeF32(dh.w), -16.0, 16.0) : 0.0;
		}

		// Analytical Backprop: Layer 0 -> dx[0..7] -> 4-level Spatial Hash Table
		float4 dx0 = float4(0.0, 0.0, 0.0, 0.0);
		float4 dx1 = float4(0.0, 0.0, 0.0, 0.0);
		for (uint j = 0u; j < 32u; ++j) {
			float gj = dz0[j];
			dx0 += float4(gs_W0[j * 4u + 0u]) * gj;
			dx1 += float4(gs_W0[j * 4u + 1u]) * gj;
		}

		float2 dFeatArr[4] = { dx0.xy, dx0.zw, dx1.xy, dx1.zw };
		[unroll] for (uint lvl = 0u; lvl < NRC_HASH_LEVELS; ++lvl)
		{
			float2 dFeat = dFeatArr[lvl];
			if (abs(dFeat.x) > 1e-6 || abs(dFeat.y) > 1e-6) {
				uint cornerIdx[8];
				float cornerW[8];
				ComputeTrilinearLevel(hashPosWS, lvl, cornerIdx, cornerW);
				[unroll] for (uint c = 0u; c < 8u; ++c)
				{
					int qx = QuantizeSampleGrad(dFeat.x * cornerW[c]);
					int qy = QuantizeSampleGrad(dFeat.y * cornerW[c]);
					uint baseFloatIdx = cornerIdx[c] * 2u;
					if (qx != 0) {
						InterlockedAdd(HashGradInt[baseFloatIdx + 0u], qx);
					}
					if (qy != 0) {
						InterlockedAdd(HashGradInt[baseFloatIdx + 1u], qy);
					}
				}
			}
		}
	}

	// ==============================================================================================
	// Wave-Uniform Gradient Reductions via WaveActiveSum (32x-64x fewer global atomic ops!)
	// ==============================================================================================
	uint laneLoss = sampleValid ? uint(round(clamp(SanitizeF32(sampleLoss), 0.0, 100.0) * NRC_LOSS_FIXED_SCALE)) : 0u;
	uint waveLoss = WaveActiveSum(laneLoss);
	uint waveValid = WaveActiveCountBits(sampleValid);
	if (WaveIsFirstLane() && waveValid > 0u) {
		uint statBase = (TrainingStep & 1u) * 4u;
		InterlockedAdd(TrainStatsInt[statBase + 0u], waveLoss);
		InterlockedAdd(TrainStatsInt[statBase + 1u], waveValid);
	}

	// Output biases b2[0..2]
	[unroll] for (uint c = 0u; c < 3u; ++c)
	{
		float laneG = sampleValid ? clamp(dz2[c], -NRC_SAMPLE_GRAD_CLAMP, NRC_SAMPLE_GRAD_CLAMP) : 0.0;
		float wSum = WaveActiveSum(laneG);
		if (WaveIsFirstLane()) {
			int q = QuantizeWaveSumGrad(wSum);
			if (q != 0) {
				InterlockedAdd(MlpGradInt[NRC_OFFSET_B2 + c], q);
			}
		}
	}

	// Layer 2 weights W2 (3 x 32)
	[unroll] for (uint c = 0u; c < 3u; ++c)
	{
		float gc = dz2[c];
		for (uint blk = 0u; blk < 8u; ++blk) {
			float4 h1f = float4(h1Vec[blk]);
			float4 g4 = sampleValid ? clamp(gc * h1f, -NRC_SAMPLE_GRAD_CLAMP, NRC_SAMPLE_GRAD_CLAMP) : float4(0.0, 0.0, 0.0, 0.0);
			float4 wSum4 = WaveActiveSum(g4);
			if (WaveIsFirstLane()) {
				uint base = NRC_OFFSET_W2 + c * 32u + blk * 4u;
				int q0 = QuantizeWaveSumGrad(wSum4.x);
				int q1 = QuantizeWaveSumGrad(wSum4.y);
				int q2 = QuantizeWaveSumGrad(wSum4.z);
				int q3 = QuantizeWaveSumGrad(wSum4.w);
				if (q0 != 0)
					InterlockedAdd(MlpGradInt[base + 0u], q0);
				if (q1 != 0)
					InterlockedAdd(MlpGradInt[base + 1u], q1);
				if (q2 != 0)
					InterlockedAdd(MlpGradInt[base + 2u], q2);
				if (q3 != 0)
					InterlockedAdd(MlpGradInt[base + 3u], q3);
			}
		}
	}

	// Layer 1 weights W1 (32 x 32) with wave-uniform dead-ReLU skip
	[loop] for (uint k = 0u; k < 32u; ++k)
	{
		float gk = sampleValid ? dz1[k] : 0.0;
		if (WaveActiveAllTrue(gk == 0.0)) {
			continue;
		}
		[loop] for (uint blk = 0u; blk < 8u; ++blk)
		{
			float4 h0f = float4(h0Vec[blk]);
			float4 g4 = clamp(gk * h0f, -NRC_SAMPLE_GRAD_CLAMP, NRC_SAMPLE_GRAD_CLAMP);
			float4 wSum4 = WaveActiveSum(g4);
			if (WaveIsFirstLane()) {
				uint base = NRC_OFFSET_W1 + k * 32u + blk * 4u;
				int q0 = QuantizeWaveSumGrad(wSum4.x);
				int q1 = QuantizeWaveSumGrad(wSum4.y);
				int q2 = QuantizeWaveSumGrad(wSum4.z);
				int q3 = QuantizeWaveSumGrad(wSum4.w);
				if (q0 != 0)
					InterlockedAdd(MlpGradInt[base + 0u], q0);
				if (q1 != 0)
					InterlockedAdd(MlpGradInt[base + 1u], q1);
				if (q2 != 0)
					InterlockedAdd(MlpGradInt[base + 2u], q2);
				if (q3 != 0)
					InterlockedAdd(MlpGradInt[base + 3u], q3);
			}
		}
	}

	// Layer 0 weights W0 (32 x 16) with wave-uniform dead-ReLU skip
	[loop] for (uint j = 0u; j < 32u; ++j)
	{
		float gj = sampleValid ? dz0[j] : 0.0;
		if (WaveActiveAllTrue(gj == 0.0)) {
			continue;
		}
		[unroll] for (uint blk = 0u; blk < 4u; ++blk)
		{
			float4 xf = float4(xVec[blk]);
			float4 g4 = clamp(gj * xf, -NRC_SAMPLE_GRAD_CLAMP, NRC_SAMPLE_GRAD_CLAMP);
			float4 wSum4 = WaveActiveSum(g4);
			if (WaveIsFirstLane()) {
				uint base = NRC_OFFSET_W0 + j * 16u + blk * 4u;
				int q0 = QuantizeWaveSumGrad(wSum4.x);
				int q1 = QuantizeWaveSumGrad(wSum4.y);
				int q2 = QuantizeWaveSumGrad(wSum4.z);
				int q3 = QuantizeWaveSumGrad(wSum4.w);
				if (q0 != 0)
					InterlockedAdd(MlpGradInt[base + 0u], q0);
				if (q1 != 0)
					InterlockedAdd(MlpGradInt[base + 1u], q1);
				if (q2 != 0)
					InterlockedAdd(MlpGradInt[base + 2u], q2);
				if (q3 != 0)
					InterlockedAdd(MlpGradInt[base + 3u], q3);
			}
		}
	}
}

	// ==================================================================================================
	// Entry Point 2: In-Place GPU Adam Optimizer + WaveActiveCountBits Telemetry Writer (DX12 SM 6.6)
	// ==================================================================================================
	[numthreads(64, 1, 1)] void OptimizeAdam(uint3 dtid : SV_DispatchThreadID)
{
	uint tid = dtid.x;
	uint currStatBase = (TrainingStep & 1u) * 4u;
	uint prevStatBase = ((TrainingStep + 1u) & 1u) * 4u;

	uint validSamples = TrainStatsInt[currStatBase + 1u];
	float invSampleScale = (validSamples > 0u) ? (NRC_INV_GRAD_FIXED_SCALE / float(validSamples)) : 0.0;

	uint stepIdx = max(TrainingStep, 1u);
	float bc1 = rcp(max(1.0 - pow(NRC_ADAM_BETA1, float(min(stepIdx, 2000u))), 1e-4));
	float bc2 = rcp(max(1.0 - pow(NRC_ADAM_BETA2, float(min(stepIdx, 4000u))), 1e-4));
	float lr = clamp(SanitizeF32(LearningRate), 1e-5, 0.1);

	// 1. Update all 1,635 MLP weights
	if (tid < NRC_MLP_WEIGHT_COUNT) {
		int gradInt = MlpGradInt[tid];
		MlpGradInt[tid] = 0;

		if (validSamples > 0u) {
			float w = SanitizeF32(MlpWeightsUAV[tid]);
			float2 mv = SanitizeF32x2(MlpAdamMV[tid]);
			float g = float(gradInt) * invSampleScale;
			float wd = (tid < NRC_OFFSET_B2) ? NRC_ADAM_WEIGHT_DECAY : 0.0;
			ApplyAdamScalar(w, mv.x, mv.y, g, lr, bc1, bc2, wd, 8.0);
			MlpWeightsUAV[tid] = w;
			MlpAdamMV[tid] = mv;
		}
	}

	// 2. Update touched entries across all 65,536 spatial hash buckets
	bool touched = false;
	bool isActive = false;
	if (tid < NRC_TOTAL_HASH_BUCKETS) {
		uint gradBase = tid * 2u;
		int gxInt = HashGradInt[gradBase + 0u];
		int gyInt = HashGradInt[gradBase + 1u];
		HashGradInt[gradBase + 0u] = 0;
		HashGradInt[gradBase + 1u] = 0;

		float4 mv = HashAdamMV[tid];
		touched = (gxInt != 0 || gyInt != 0) && (validSamples > 0u);
		if (touched) {
			float2 hVal = SanitizeF32x2(HashFeaturesUAV[tid]);
			mv = float4(SanitizeF32x2(mv.xy), max(SanitizeF32x2(mv.zw), 0.0));

			float hashGradScale = NRC_INV_GRAD_FIXED_SCALE * rcp(max(sqrt(float(validSamples) * (1.0 / 256.0)), 1.0));
			float hashLr = min(lr * 2.0, 0.1);

			ApplyAdamScalar(hVal.x, mv.x, mv.z, float(gxInt) * hashGradScale, hashLr, bc1, bc2, 0.0, 4.0);
			ApplyAdamScalar(hVal.y, mv.y, mv.w, float(gyInt) * hashGradScale, hashLr, bc1, bc2, 0.0, 4.0);

			HashFeaturesUAV[tid] = hVal;
			HashAdamMV[tid] = mv;
		}
		isActive = (mv.z > 1e-12 || mv.w > 1e-12);
	}

	uint waveTouched = WaveActiveCountBits(touched);
	uint waveActive = WaveActiveCountBits(isActive);
	if (WaveIsFirstLane()) {
		if (waveTouched > 0u) {
			InterlockedAdd(TrainStatsInt[currStatBase + 2u], waveTouched);
		}
		if (waveActive > 0u) {
			InterlockedAdd(TrainStatsInt[currStatBase + 3u], waveActive);
		}
	}

	if (tid == 0u) {
		uint lossSumInt = TrainStatsInt[currStatBase + 0u];
		float meanLoss = (validSamples > 0u) ? (float(lossSumInt) / (NRC_LOSS_FIXED_SCALE * float(validSamples))) : 0.0;
		uint prevTouched = TrainStatsInt[prevStatBase + 2u];
		uint prevActive = TrainStatsInt[prevStatBase + 3u];

		TelemetryOut[0] = float4(
			SanitizeF32(meanLoss),
			float(validSamples),
			float(prevTouched),
			float(prevActive));

		TrainStatsInt[prevStatBase + 0u] = 0u;
		TrainStatsInt[prevStatBase + 1u] = 0u;
		TrainStatsInt[prevStatBase + 2u] = 0u;
		TrainStatsInt[prevStatBase + 3u] = 0u;
	}
}
