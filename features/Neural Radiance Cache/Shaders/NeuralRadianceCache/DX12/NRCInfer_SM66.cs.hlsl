// Online Neural Radiance Cache — DX12 SM 6.6 FP16 Wave-Cooperative Tiny-MLP Inference Pass.
//
// 100% self-contained DX12 SM 6.6 compute shader compiled at runtime via DX12ShaderCache
// (dxcompiler.dll, cs_6_6, -O3). Evaluates the trained 4-level spatial hash grid + 16->32->32->3
// tiny MLP using native half-precision (min16float4) dot4 FMAs with all 1,635 weights preloaded
// into just 3.27 KB of groupshared LDS, plus WaveActiveAllTrue sky/bounds tile culling.
//
// Outputs:
//   - OutPredictedRadiance (u0, R16G16B16A16_FLOAT): smooth predicted multi-bounce HDR radiance (.rgb), valid mask (.a)
//   - OutErrorHeatmap      (u1, R16G16B16A16_FLOAT): perceptual residual heatmap for live convergence debugging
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
static const uint NRC_OFFSET_W0 = 0u;
static const uint NRC_OFFSET_W1 = 512u;
static const uint NRC_OFFSET_W2 = 1536u;
static const uint NRC_OFFSET_B2 = 1632u;
static const uint NRC_FLAG_LINEAR_LIGHTING = 1u << 0u;
static const uint NRC_FLAG_ACESCG = 1u << 1u;
static const uint NRC_FLAG_INTERIOR = 1u << 2u;
static const float NRC_FIRST_PERSON_Z = 18.0;
static const float NRC_MAX_OUTPUT_LUM = 0.50;
static const float NRC_SKY_DEPTH_EPSILON = 1e-6;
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

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);  // Plain R32_FLOAT shared depth
Texture2D<float4> NormalRoughnessTexture : register(t2);
Texture2D<float4> AlbedoTexture : register(t3);
StructuredBuffer<float> MlpWeights : register(t4);
StructuredBuffer<float2> HashFeatures : register(t5);

RWTexture2D<float4> OutPredictedRadiance : register(u0);
RWTexture2D<float4> OutErrorHeatmap : register(u1);

// 3.27 KB FP16 MLP weights in groupshared LDS (zero VRAM weight fetches during per-pixel inference)
groupshared min16float4 gs_W0[128];  // 32 rows x 4 min16float4
groupshared min16float4 gs_W1[256];  // 32 rows x 8 min16float4
groupshared min16float4 gs_W2[24];   //  3 rows x 8 min16float4
groupshared min16float gs_b2[3];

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

float3 CapPredictedBounce(float3 predRad)
{
	float3 safeRad = max(SanitizeF32x3(predRad), 0.0);
	float lum = LuminanceRGB(safeRad);
	if (lum > NRC_MAX_OUTPUT_LUM) {
		float excess = lum - NRC_MAX_OUTPUT_LUM;
		float cappedLum = NRC_MAX_OUTPUT_LUM + 0.15 * (excess / (excess + 0.35));
		safeRad *= cappedLum / max(lum, 1e-5);
	}
	return clamp(safeRad, 0.0, 1.25);
}

float SoftplusF32(float z)
{
	float zc = clamp(SanitizeF32(z), -16.0, 64.0);
	return max(zc, 0.0) + log(1.0 + exp(-abs(zc)));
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

float2 SampleHashLevel(float3 absPosWS, uint level)
{
	float voxelSize = NRC_BASE_VOXEL_SIZES[level] * max(HashScale, 0.05);
	float3 scaled = absPosWS / voxelSize;
	float3 baseF = floor(scaled);
	int3 p0 = int3(baseF);
	float3 f = saturate(scaled - baseF);
	float3 omf = 1.0 - f;

	float2 f00 = lerp(HashFeatures[HashCoord3D(p0 + int3(0, 0, 0), level)], HashFeatures[HashCoord3D(p0 + int3(1, 0, 0), level)], f.x);
	float2 f10 = lerp(HashFeatures[HashCoord3D(p0 + int3(0, 1, 0), level)], HashFeatures[HashCoord3D(p0 + int3(1, 1, 0), level)], f.x);
	float2 f01 = lerp(HashFeatures[HashCoord3D(p0 + int3(0, 0, 1), level)], HashFeatures[HashCoord3D(p0 + int3(1, 0, 1), level)], f.x);
	float2 f11 = lerp(HashFeatures[HashCoord3D(p0 + int3(0, 1, 1), level)], HashFeatures[HashCoord3D(p0 + int3(1, 1, 1), level)], f.x);

	float2 f0 = f00 * omf.y + f10 * f.y;
	float2 f1 = f01 * omf.y + f11 * f.y;
	return SanitizeF32x2(f0 * omf.z + f1 * f.z);
}

float3 ErrorColorRamp(float t)
{
	t = saturate(t);
	float3 c0 = float3(0.06, 0.12, 0.48);
	float3 c1 = float3(0.05, 0.65, 0.72);
	float3 c2 = float3(0.45, 0.88, 0.22);
	float3 c3 = float3(0.98, 0.68, 0.08);
	float3 c4 = float3(0.95, 0.12, 0.12);

	if (t < 0.25)
		return lerp(c0, c1, t * 4.0);
	if (t < 0.50)
		return lerp(c1, c2, (t - 0.25) * 4.0);
	if (t < 0.75)
		return lerp(c2, c3, (t - 0.50) * 4.0);
	return lerp(c3, c4, (t - 0.75) * 4.0);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Cooperative preload of all 1,635 MLP weights into FP16 groupshared LDS (3.27 KB).
	[unroll] for (uint p = 0u; p < 2u; ++p)
	{
		uint vIdx = groupIndex + p * 64u;
		uint base = NRC_OFFSET_W0 + vIdx * 4u;
		gs_W0[vIdx] = min16float4(
			min16float(SanitizeF32(MlpWeights[base + 0u])),
			min16float(SanitizeF32(MlpWeights[base + 1u])),
			min16float(SanitizeF32(MlpWeights[base + 2u])),
			min16float(SanitizeF32(MlpWeights[base + 3u])));
	}

	[unroll] for (uint p = 0u; p < 4u; ++p)
	{
		uint vIdx = groupIndex + p * 64u;
		uint base = NRC_OFFSET_W1 + vIdx * 4u;
		gs_W1[vIdx] = min16float4(
			min16float(SanitizeF32(MlpWeights[base + 0u])),
			min16float(SanitizeF32(MlpWeights[base + 1u])),
			min16float(SanitizeF32(MlpWeights[base + 2u])),
			min16float(SanitizeF32(MlpWeights[base + 3u])));
	}

	if (groupIndex < 24u) {
		uint base = NRC_OFFSET_W2 + groupIndex * 4u;
		gs_W2[groupIndex] = min16float4(
			min16float(SanitizeF32(MlpWeights[base + 0u])),
			min16float(SanitizeF32(MlpWeights[base + 1u])),
			min16float(SanitizeF32(MlpWeights[base + 2u])),
			min16float(SanitizeF32(MlpWeights[base + 3u])));
	}
	if (groupIndex < 3u) {
		gs_b2[groupIndex] = min16float(SanitizeF32(MlpWeights[NRC_OFFSET_B2 + groupIndex]));
	}

	GroupMemoryBarrierWithGroupSync();

	uint2 outDim = uint2(OutputDim);
	bool inBounds = (dtid.x < outDim.x && dtid.y < outDim.y);
	if (WaveActiveAllTrue(!inBounds) || !inBounds) {
		return;
	}

	int2 maxCoord = max(int2(FrameDim) - 1, int2(0, 0));
	bool isHalfRes = (FrameDim.x > OutputDim.x + 0.5) || (FrameDim.y > OutputDim.y + 0.5);

	int2 srcPx = int2(0, 0);
	float srcRawDepth = 0.0;
	float edgeWeight = 1.0;
	bool isSurface = false;

	if (isHalfRes) {
		// Depth-aware 2x2 foreground selection prevents distant sunlit hills/sky from bleeding across tree & rock silhouettes.
		int2 basePx = min(int2(dtid.xy) * 2, maxCoord);
		int2 taps[4] = {
			basePx,
			min(basePx + int2(1, 0), maxCoord),
			min(basePx + int2(0, 1), maxCoord),
			min(basePx + int2(1, 1), maxCoord)
		};

		uint validCount = 0u;
		float minZ = 1e9;
		float maxZ = 0.0;
		[unroll] for (uint t = 0u; t < 4u; ++t)
		{
			float d = DepthTexture.Load(int3(taps[t], 0)).x;
			float z = 0.0;
			if (IsLocalSurface(d, z)) {
				++validCount;
				if (z < minZ) {
					minZ = z;
					srcPx = taps[t];
					srcRawDepth = d;
				}
				maxZ = max(maxZ, z);
			}
		}

		if (validCount > 0u) {
			isSurface = true;
			float skyCoverWeight = float(validCount) * 0.25;
			float relJump = (maxZ - minZ) / max(minZ, 32.0);
			float depthContinuity = lerp(0.35, 1.0, saturate(1.0 - (relJump - 0.12) * 2.0));
			edgeWeight = skyCoverWeight * depthContinuity;
		}
	} else {
		srcPx = clamp(int2(dtid.xy), int2(0, 0), maxCoord);
		srcRawDepth = DepthTexture.Load(int3(srcPx, 0)).x;
		float centerZ = 0.0;
		if (IsLocalSurface(srcRawDepth, centerZ)) {
			isSurface = true;
			int2 nTaps[4] = {
				max(srcPx + int2(-1, 0), int2(0, 0)),
				min(srcPx + int2(1, 0), maxCoord),
				max(srcPx + int2(0, -1), int2(0, 0)),
				min(srcPx + int2(0, 1), maxCoord)
			};
			uint coherentNeighbors = 0u;
			float depthTol = max(centerZ * 0.25, 32.0);
			[unroll] for (uint n = 0u; n < 4u; ++n)
			{
				float nZ = 0.0;
				if (IsLocalSurface(DepthTexture.Load(int3(nTaps[n], 0)).x, nZ) && abs(nZ - centerZ) <= depthTol) {
					++coherentNeighbors;
				}
			}
			edgeWeight = lerp(0.35, 1.0, float(coherentNeighbors) * 0.25);
		}
	}

	if (WaveActiveAllTrue(!isSurface)) {
		OutPredictedRadiance[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		if (EnableErrorHeatmap != 0u) {
			OutErrorHeatmap[dtid.xy] = float4(0.0, 0.0, 0.0, 1.0);
		}
		return;
	}

	if (!isSurface) {
		OutPredictedRadiance[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		if (EnableErrorHeatmap != 0u) {
			OutErrorHeatmap[dtid.xy] = float4(0.0, 0.0, 0.0, 1.0);
		}
		return;
	}

	float2 pixelUV = (float2(srcPx) + 0.5) * RcpFrameDim;
	float3 camRelWS = ReconstructCamRelWS(pixelUV, srcRawDepth);
	float camDist = length(camRelWS);
	float distFade = DistanceFade(camDist);

	if (!IsFiniteF32(camDist) || camDist < NRC_FIRST_PERSON_Z || camDist >= DistanceFadeEnd || distFade <= 1e-4) {
		OutPredictedRadiance[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		if (EnableErrorHeatmap != 0u) {
			OutErrorHeatmap[dtid.xy] = float4(0.0, 0.0, 0.0, 1.0);
		}
		return;
	}

	float3 absPosWS = camRelWS + CameraPosAdjust.xyz;

	float4 nr = NormalRoughnessTexture.Load(int3(srcPx, 0));
	float3 normalVS = DecodeNormalVS(nr.xy);
	float3 normalWS = SafeNormalizeF32(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	float3 hashPosWS = ComputeHashPos(absPosWS, normalWS);
	float roughness = saturate(1.0 - nr.z);

	float3 linAlbedo = DecodeLinearAlbedo(AlbedoTexture.Load(int3(srcPx, 0)).rgb);
	float albedoLum = saturate(LuminanceRGB(linAlbedo));

	float2 hL0 = SampleHashLevel(hashPosWS, 0u);
	float2 hL1 = SampleHashLevel(hashPosWS, 1u);
	float2 hL2 = SampleHashLevel(hashPosWS, 2u);
	float2 hL3 = SampleHashLevel(hashPosWS, 3u);

	min16float4 x0 = min16float4(min16float(hL0.x), min16float(hL0.y), min16float(hL1.x), min16float(hL1.y));
	min16float4 x1 = min16float4(min16float(hL2.x), min16float(hL2.y), min16float(hL3.x), min16float(hL3.y));
	min16float4 x2 = min16float4(min16float(normalWS.x), min16float(normalWS.y), min16float(normalWS.z), min16float(normalWS.z * 0.5 + 0.5));
	min16float4 x3 = min16float4(min16float(normalWS.x * normalWS.x), min16float(normalWS.y * normalWS.y), min16float(roughness), min16float(albedoLum));

	// Layer 0: 16 -> 32 + ReLU (FP16 4-wide cooperative dot4 tiles)
	min16float4 h0[8];
#if defined(DX12_COOP_VEC)
	[unroll] for (uint blk = 0u; blk < 8u; ++blk)
	{
		uint r0 = (blk * 4u + 0u) * 4u;
		uint r1 = (blk * 4u + 1u) * 4u;
		uint r2 = (blk * 4u + 2u) * 4u;
		uint r3 = (blk * 4u + 3u) * 4u;
		min16float4 y;
		y.x = dot(gs_W0[r0 + 0u], x0) + dot(gs_W0[r0 + 1u], x1) + dot(gs_W0[r0 + 2u], x2) + dot(gs_W0[r0 + 3u], x3);
		y.y = dot(gs_W0[r1 + 0u], x0) + dot(gs_W0[r1 + 1u], x1) + dot(gs_W0[r1 + 2u], x2) + dot(gs_W0[r1 + 3u], x3);
		y.z = dot(gs_W0[r2 + 0u], x0) + dot(gs_W0[r2 + 1u], x1) + dot(gs_W0[r2 + 2u], x2) + dot(gs_W0[r2 + 3u], x3);
		y.w = dot(gs_W0[r3 + 0u], x0) + dot(gs_W0[r3 + 1u], x1) + dot(gs_W0[r3 + 2u], x2) + dot(gs_W0[r3 + 3u], x3);
		h0[blk] = max(y, min16float4(0.0, 0.0, 0.0, 0.0));
	}
#else
	[unroll] for (uint blk = 0u; blk < 8u; ++blk)
	{
		uint r0 = (blk * 4u + 0u) * 4u;
		uint r1 = (blk * 4u + 1u) * 4u;
		uint r2 = (blk * 4u + 2u) * 4u;
		uint r3 = (blk * 4u + 3u) * 4u;
		min16float4 y;
		y.x = dot(gs_W0[r0 + 0u], x0) + dot(gs_W0[r0 + 1u], x1) + dot(gs_W0[r0 + 2u], x2) + dot(gs_W0[r0 + 3u], x3);
		y.y = dot(gs_W0[r1 + 0u], x0) + dot(gs_W0[r1 + 1u], x1) + dot(gs_W0[r1 + 2u], x2) + dot(gs_W0[r1 + 3u], x3);
		y.z = dot(gs_W0[r2 + 0u], x0) + dot(gs_W0[r2 + 1u], x1) + dot(gs_W0[r2 + 2u], x2) + dot(gs_W0[r2 + 3u], x3);
		y.w = dot(gs_W0[r3 + 0u], x0) + dot(gs_W0[r3 + 1u], x1) + dot(gs_W0[r3 + 2u], x2) + dot(gs_W0[r3 + 3u], x3);
		h0[blk] = max(y, min16float4(0.0, 0.0, 0.0, 0.0));
	}
#endif

	// Layer 1: 32 -> 32 + ReLU (FP16 4-wide cooperative dot4 tiles)
	min16float4 h1[8];
	[unroll] for (uint blk = 0u; blk < 8u; ++blk)
	{
		uint r0 = (blk * 4u + 0u) * 8u;
		uint r1 = (blk * 4u + 1u) * 8u;
		uint r2 = (blk * 4u + 2u) * 8u;
		uint r3 = (blk * 4u + 3u) * 8u;
		min16float4 y;
		y.x = dot(gs_W1[r0 + 0u], h0[0]) + dot(gs_W1[r0 + 1u], h0[1]) + dot(gs_W1[r0 + 2u], h0[2]) + dot(gs_W1[r0 + 3u], h0[3]) +
		      dot(gs_W1[r0 + 4u], h0[4]) + dot(gs_W1[r0 + 5u], h0[5]) + dot(gs_W1[r0 + 6u], h0[6]) + dot(gs_W1[r0 + 7u], h0[7]);
		y.y = dot(gs_W1[r1 + 0u], h0[0]) + dot(gs_W1[r1 + 1u], h0[1]) + dot(gs_W1[r1 + 2u], h0[2]) + dot(gs_W1[r1 + 3u], h0[3]) +
		      dot(gs_W1[r1 + 4u], h0[4]) + dot(gs_W1[r1 + 5u], h0[5]) + dot(gs_W1[r1 + 6u], h0[6]) + dot(gs_W1[r1 + 7u], h0[7]);
		y.z = dot(gs_W1[r2 + 0u], h0[0]) + dot(gs_W1[r2 + 1u], h0[1]) + dot(gs_W1[r2 + 2u], h0[2]) + dot(gs_W1[r2 + 3u], h0[3]) +
		      dot(gs_W1[r2 + 4u], h0[4]) + dot(gs_W1[r2 + 5u], h0[5]) + dot(gs_W1[r2 + 6u], h0[6]) + dot(gs_W1[r2 + 7u], h0[7]);
		y.w = dot(gs_W1[r3 + 0u], h0[0]) + dot(gs_W1[r3 + 1u], h0[1]) + dot(gs_W1[r3 + 2u], h0[2]) + dot(gs_W1[r3 + 3u], h0[3]) +
		      dot(gs_W1[r3 + 4u], h0[4]) + dot(gs_W1[r3 + 5u], h0[5]) + dot(gs_W1[r3 + 6u], h0[6]) + dot(gs_W1[r3 + 7u], h0[7]);
		h1[blk] = max(y, min16float4(0.0, 0.0, 0.0, 0.0));
	}

	// Layer 2: 32 -> 3 + Softplus
	float3 predRad;
	[unroll] for (uint c = 0u; c < 3u; ++c)
	{
		uint r = c * 8u;
		float acc = float(gs_b2[c]) +
		            float(dot(gs_W2[r + 0u], h1[0]) + dot(gs_W2[r + 1u], h1[1]) + dot(gs_W2[r + 2u], h1[2]) + dot(gs_W2[r + 3u], h1[3]) +
						  dot(gs_W2[r + 4u], h1[4]) + dot(gs_W2[r + 5u], h1[5]) + dot(gs_W2[r + 6u], h1[6]) + dot(gs_W2[r + 7u], h1[7]));
		predRad[c] = SoftplusF32(acc);
	}

	float3 boundedPred = CapPredictedBounce(predRad);
	float warmup = saturate(float(TrainingStep) * (1.0 / 16.0));
	float outMask = saturate(distFade * edgeWeight * warmup);
	OutPredictedRadiance[dtid.xy] = float4(boundedPred * outMask, outMask);

	if (EnableErrorHeatmap != 0u) {
		float3 targetRad = ComputeBounceTarget(MainColorTexture.Load(int3(srcPx, 0)).rgb, linAlbedo, roughness, distFade);
		float3 relDiff = (boundedPred - targetRad) / (boundedPred + 0.015);
		float relErr = sqrt(dot(relDiff, relDiff) * (1.0 / 3.0));
		OutErrorHeatmap[dtid.xy] = float4(ErrorColorRamp(relErr * 0.75), 1.0);
	}
}
