// Online Neural Radiance Cache — Pass 1: Stratified Sample Gather, Forward & Exact Backprop (DX11 SM 5.0).
//
// Samples stratified screen-space pixels from the live lit HDR frame (kMAIN + Depth + NormalRoughness + Albedo),
// converts them into physically scaled secondary diffuse bounce radiance (rejecting sky, first-person, and far fog),
// evaluates the 4-level spatial hash grid + 16->32->32->3 tiny MLP using float4-vectorized LDS weights,
// computes Müller et al. Relative-L2 loss ((pred - target) / (pred.detach() + 0.005))^2, and backpropagates
// exact analytical gradients into fixed-point atomic buffers for both MLP weights (pre-reduced in LDS)
// and all 4 spatial hash levels.
//
// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#include "NeuralRadianceCache/NRCCommon.hlsli"

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);
Texture2D<float4> NormalRoughnessTexture : register(t2);
Texture2D<float4> AlbedoTexture : register(t3);
StructuredBuffer<float> MlpWeights : register(t4);
StructuredBuffer<float2> HashFeatures : register(t5);

RWStructuredBuffer<int> MlpGradInt : register(u0);
RWStructuredBuffer<int> HashGradInt : register(u1);
RWStructuredBuffer<uint> TrainStatsInt : register(u2);

groupshared float4 gs_W0[128];  // 32 rows x 4 float4 (512 weights)
groupshared float4 gs_W1[256];  // 32 rows x 8 float4 (1024 weights)
groupshared float4 gs_W2[24];   //  3 rows x 8 float4 (96 weights)
groupshared float gs_b2[3];
groupshared int gs_dW[NRC_MLP_WEIGHT_COUNT];
groupshared uint gs_lossSum;
groupshared uint gs_validCount;

void AccumGrad4(uint baseIdx, float4 g4)
{
	int q0 = NRCQuantizeGrad(g4.x);
	int q1 = NRCQuantizeGrad(g4.y);
	int q2 = NRCQuantizeGrad(g4.z);
	int q3 = NRCQuantizeGrad(g4.w);
	if (q0 != 0)
		InterlockedAdd(gs_dW[baseIdx + 0u], q0);
	if (q1 != 0)
		InterlockedAdd(gs_dW[baseIdx + 1u], q1);
	if (q2 != 0)
		InterlockedAdd(gs_dW[baseIdx + 2u], q2);
	if (q3 != 0)
		InterlockedAdd(gs_dW[baseIdx + 3u], q3);
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Cooperatively preload all 1,635 MLP weights into float4 groupshared LDS and zero LDS gradient accumulators.
	[unroll] for (uint p0 = 0u; p0 < 2u; ++p0)
	{
		uint vIdx = groupIndex + p0 * 64u;
		uint base = NRC_OFFSET_W0 + vIdx * 4u;
		gs_W0[vIdx] = float4(
			NRCSanitizeFloat(MlpWeights[base + 0u]),
			NRCSanitizeFloat(MlpWeights[base + 1u]),
			NRCSanitizeFloat(MlpWeights[base + 2u]),
			NRCSanitizeFloat(MlpWeights[base + 3u]));
	}
	[unroll] for (uint p1 = 0u; p1 < 4u; ++p1)
	{
		uint vIdx = groupIndex + p1 * 64u;
		uint base = NRC_OFFSET_W1 + vIdx * 4u;
		gs_W1[vIdx] = float4(
			NRCSanitizeFloat(MlpWeights[base + 0u]),
			NRCSanitizeFloat(MlpWeights[base + 1u]),
			NRCSanitizeFloat(MlpWeights[base + 2u]),
			NRCSanitizeFloat(MlpWeights[base + 3u]));
	}
	if (groupIndex < 24u) {
		uint base = NRC_OFFSET_W2 + groupIndex * 4u;
		gs_W2[groupIndex] = float4(
			NRCSanitizeFloat(MlpWeights[base + 0u]),
			NRCSanitizeFloat(MlpWeights[base + 1u]),
			NRCSanitizeFloat(MlpWeights[base + 2u]),
			NRCSanitizeFloat(MlpWeights[base + 3u]));
	}
	if (groupIndex < 3u) {
		gs_b2[groupIndex] = NRCSanitizeFloat(MlpWeights[NRC_OFFSET_B2 + groupIndex]);
	}

	[loop] for (uint clearIdx = groupIndex; clearIdx < NRC_MLP_WEIGHT_COUNT; clearIdx += 64u)
	{
		gs_dW[clearIdx] = 0;
	}
	if (groupIndex == 0u) {
		gs_lossSum = 0u;
		gs_validCount = 0u;
	}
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
		float2 jitter = NRCStratifiedJitter(uint2(tileX, tileY), FrameIndex);
		float2 uv = (float2(tileX, tileY) + jitter) / float2(SampleGridDim);

		int2 maxCoord = max(int2(FrameDim) - 1, int2(0, 0));
		int2 px = clamp(int2(uv * FrameDim), int2(0, 0), maxCoord);
		float2 pixelUV = (float2(px) + 0.5) * RcpFrameDim;

		float rawDepth = DepthTexture.Load(int3(px, 0)).x;
		float linZ = 0.0;
		if (!NRCIsLocalSurface(rawDepth, linZ)) {
			sampleValid = false;
		} else {
			float3 camRelWS = NRCReconstructCamRelWS(pixelUV, rawDepth);
			float camDist = length(camRelWS);
			float distFade = NRCDistanceFade(camDist);

			if (!NRCIsFiniteFloat(camDist) || camDist < NRC_FIRST_PERSON_Z || camDist >= DistanceFadeEnd || distFade <= 1e-3) {
				sampleValid = false;
			} else {
				float3 absPosWS = camRelWS + CameraPosAdjust.xyz;
				float4 nr = NormalRoughnessTexture.Load(int3(px, 0));
				float3 normalVS = NRCDecodeNormalVS(nr.xy);
				normalWS = NRCSafeNormalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
				hashPosWS = NRCComputeHashPos(absPosWS, normalWS);
				roughness = saturate(1.0 - nr.z);

				float3 linAlbedo = NRCDecodeLinearAlbedo(AlbedoTexture.Load(int3(px, 0)).rgb);
				albedoLum = saturate(NRCLuminance(linAlbedo));
				targetRad = NRCComputeBounceTarget(MainColorTexture.Load(int3(px, 0)).rgb, linAlbedo, roughness, distFade);

				if (!NRCIsFiniteFloat(hashPosWS.x) || !NRCIsFiniteFloat(hashPosWS.y) || !NRCIsFiniteFloat(hashPosWS.z)) {
					sampleValid = false;
				}
			}
		}
	}

	[branch] if (sampleValid)
	{
		// 1. Multi-resolution spatial hash lookup (4 levels x 2 features = 8 features)
		float2 hL0 = NRCSampleHashLevel(HashFeatures, hashPosWS, 0u);
		float2 hL1 = NRCSampleHashLevel(HashFeatures, hashPosWS, 1u);
		float2 hL2 = NRCSampleHashLevel(HashFeatures, hashPosWS, 2u);
		float2 hL3 = NRCSampleHashLevel(HashFeatures, hashPosWS, 3u);

		// View-independent L1+L2 directional & diffuse surface encoding (zero specular/camera-angle overfitting)
		float4 x0 = float4(hL0.x, hL0.y, hL1.x, hL1.y);
		float4 x1 = float4(hL2.x, hL2.y, hL3.x, hL3.y);
		float4 x2 = float4(normalWS.x, normalWS.y, normalWS.z, normalWS.z * 0.5 + 0.5);
		float4 x3 = float4(normalWS.x * normalWS.x, normalWS.y * normalWS.y, roughness, albedoLum);

		// 2. Forward Pass — Layer 0: 16 -> 32 + ReLU (8 blocks x 4 neurons)
		float4 h0[8];
		[loop] for (uint b0 = 0u; b0 < 8u; ++b0)
		{
			uint r0 = (b0 * 4u + 0u) * 4u;
			uint r1 = (b0 * 4u + 1u) * 4u;
			uint r2 = (b0 * 4u + 2u) * 4u;
			uint r3 = (b0 * 4u + 3u) * 4u;
			float4 y;
			y.x = dot(gs_W0[r0 + 0u], x0) + dot(gs_W0[r0 + 1u], x1) + dot(gs_W0[r0 + 2u], x2) + dot(gs_W0[r0 + 3u], x3);
			y.y = dot(gs_W0[r1 + 0u], x0) + dot(gs_W0[r1 + 1u], x1) + dot(gs_W0[r1 + 2u], x2) + dot(gs_W0[r1 + 3u], x3);
			y.z = dot(gs_W0[r2 + 0u], x0) + dot(gs_W0[r2 + 1u], x1) + dot(gs_W0[r2 + 2u], x2) + dot(gs_W0[r2 + 3u], x3);
			y.w = dot(gs_W0[r3 + 0u], x0) + dot(gs_W0[r3 + 1u], x1) + dot(gs_W0[r3 + 2u], x2) + dot(gs_W0[r3 + 3u], x3);
			h0[b0] = max(float4(NRCSanitizeFloat(y.x), NRCSanitizeFloat(y.y), NRCSanitizeFloat(y.z), NRCSanitizeFloat(y.w)), 0.0);
		}

		// Layer 1: 32 -> 32 + ReLU (8 blocks x 4 neurons)
		float4 h1[8];
		[loop] for (uint b1 = 0u; b1 < 8u; ++b1)
		{
			uint r0 = (b1 * 4u + 0u) * 8u;
			uint r1 = (b1 * 4u + 1u) * 8u;
			uint r2 = (b1 * 4u + 2u) * 8u;
			uint r3 = (b1 * 4u + 3u) * 8u;
			float4 y;
			y.x = dot(gs_W1[r0 + 0u], h0[0]) + dot(gs_W1[r0 + 1u], h0[1]) + dot(gs_W1[r0 + 2u], h0[2]) + dot(gs_W1[r0 + 3u], h0[3]) +
			      dot(gs_W1[r0 + 4u], h0[4]) + dot(gs_W1[r0 + 5u], h0[5]) + dot(gs_W1[r0 + 6u], h0[6]) + dot(gs_W1[r0 + 7u], h0[7]);
			y.y = dot(gs_W1[r1 + 0u], h0[0]) + dot(gs_W1[r1 + 1u], h0[1]) + dot(gs_W1[r1 + 2u], h0[2]) + dot(gs_W1[r1 + 3u], h0[3]) +
			      dot(gs_W1[r1 + 4u], h0[4]) + dot(gs_W1[r1 + 5u], h0[5]) + dot(gs_W1[r1 + 6u], h0[6]) + dot(gs_W1[r1 + 7u], h0[7]);
			y.z = dot(gs_W1[r2 + 0u], h0[0]) + dot(gs_W1[r2 + 1u], h0[1]) + dot(gs_W1[r2 + 2u], h0[2]) + dot(gs_W1[r2 + 3u], h0[3]) +
			      dot(gs_W1[r2 + 4u], h0[4]) + dot(gs_W1[r2 + 5u], h0[5]) + dot(gs_W1[r2 + 6u], h0[6]) + dot(gs_W1[r2 + 7u], h0[7]);
			y.w = dot(gs_W1[r3 + 0u], h0[0]) + dot(gs_W1[r3 + 1u], h0[1]) + dot(gs_W1[r3 + 2u], h0[2]) + dot(gs_W1[r3 + 3u], h0[3]) +
			      dot(gs_W1[r3 + 4u], h0[4]) + dot(gs_W1[r3 + 5u], h0[5]) + dot(gs_W1[r3 + 6u], h0[6]) + dot(gs_W1[r3 + 7u], h0[7]);
			h1[b1] = max(float4(NRCSanitizeFloat(y.x), NRCSanitizeFloat(y.y), NRCSanitizeFloat(y.z), NRCSanitizeFloat(y.w)), 0.0);
		}

		// Layer 2: 32 -> 3 + Softplus
		float z2[3];
		float pred[3];
		[unroll] for (uint cFwd = 0u; cFwd < 3u; ++cFwd)
		{
			uint r = cFwd * 8u;
			float acc = gs_b2[cFwd] +
			            dot(gs_W2[r + 0u], h1[0]) + dot(gs_W2[r + 1u], h1[1]) + dot(gs_W2[r + 2u], h1[2]) + dot(gs_W2[r + 3u], h1[3]) +
			            dot(gs_W2[r + 4u], h1[4]) + dot(gs_W2[r + 5u], h1[5]) + dot(gs_W2[r + 6u], h1[6]) + dot(gs_W2[r + 7u], h1[7]);
			z2[cFwd] = NRCSanitizeFloat(acc);
			pred[cFwd] = NRCSoftplus(z2[cFwd]);
		}

		// 3. Relative-L2 Loss: ((pred - target) / (pred.detach() + 0.005))^2
		float targetArr[3] = { targetRad.x, targetRad.y, targetRad.z };
		float dz2[3];
		float sampleLoss = 0.0;

		[unroll] for (uint cLoss = 0u; cLoss < 3u; ++cLoss)
		{
			float diff = pred[cLoss] - targetArr[cLoss];
			float denom = pred[cLoss] + NRC_REL_L2_EPSILON;
			float rel = diff / denom;
			sampleLoss += rel * rel * (1.0 / 3.0);

			float dL_dp = (2.0 / 3.0) * diff / (denom * denom);
			dz2[cLoss] = clamp(NRCSanitizeFloat(dL_dp * NRCSoftplusDeriv(z2[cLoss])), -16.0, 16.0);
		}

		uint qLoss = uint(round(clamp(NRCSanitizeFloat(sampleLoss), 0.0, 100.0) * NRC_LOSS_FIXED_SCALE));
		InterlockedAdd(gs_lossSum, qLoss);
		InterlockedAdd(gs_validCount, 1u);

		// 4. Backward Pass — Output Layer (b2, W2) & dz1
		[unroll] for (uint cBias = 0u; cBias < 3u; ++cBias)
		{
			int qb = NRCQuantizeGrad(dz2[cBias]);
			if (qb != 0) {
				InterlockedAdd(gs_dW[NRC_OFFSET_B2 + cBias], qb);
			}
		}

		float dz1[32];
		[loop] for (uint bW2 = 0u; bW2 < 8u; ++bW2)
		{
			float4 h1b = h1[bW2];
			AccumGrad4(NRC_OFFSET_W2 + 0u * 32u + bW2 * 4u, dz2[0] * h1b);
			AccumGrad4(NRC_OFFSET_W2 + 1u * 32u + bW2 * 4u, dz2[1] * h1b);
			AccumGrad4(NRC_OFFSET_W2 + 2u * 32u + bW2 * 4u, dz2[2] * h1b);

			float4 dh = gs_W2[0u * 8u + bW2] * dz2[0] + gs_W2[1u * 8u + bW2] * dz2[1] + gs_W2[2u * 8u + bW2] * dz2[2];
			uint b = bW2 * 4u;
			dz1[b + 0u] = (h1b.x > 0.0) ? clamp(NRCSanitizeFloat(dh.x), -16.0, 16.0) : 0.0;
			dz1[b + 1u] = (h1b.y > 0.0) ? clamp(NRCSanitizeFloat(dh.y), -16.0, 16.0) : 0.0;
			dz1[b + 2u] = (h1b.z > 0.0) ? clamp(NRCSanitizeFloat(dh.z), -16.0, 16.0) : 0.0;
			dz1[b + 3u] = (h1b.w > 0.0) ? clamp(NRCSanitizeFloat(dh.w), -16.0, 16.0) : 0.0;
		}

		// Layer 1 Backward (W1) & dz0
		float4 dh0[8];
		[unroll] for (uint bInit = 0u; bInit < 8u; ++bInit)
		{
			dh0[bInit] = float4(0.0, 0.0, 0.0, 0.0);
		}
		[loop] for (uint k = 0u; k < 32u; ++k)
		{
			float gk = dz1[k];
			if (gk != 0.0) {
				uint w1RowVec = k * 8u;
				uint w1RowScalar = NRC_OFFSET_W1 + k * 32u;
				[unroll] for (uint bW1 = 0u; bW1 < 8u; ++bW1)
				{
					dh0[bW1] += gs_W1[w1RowVec + bW1] * gk;
					AccumGrad4(w1RowScalar + bW1 * 4u, gk * h0[bW1]);
				}
			}
		}

		float dz0[32];
		[loop] for (uint bZ0 = 0u; bZ0 < 8u; ++bZ0)
		{
			float4 h0b = h0[bZ0];
			float4 d = dh0[bZ0];
			uint b = bZ0 * 4u;
			dz0[b + 0u] = (h0b.x > 0.0) ? clamp(NRCSanitizeFloat(d.x), -16.0, 16.0) : 0.0;
			dz0[b + 1u] = (h0b.y > 0.0) ? clamp(NRCSanitizeFloat(d.y), -16.0, 16.0) : 0.0;
			dz0[b + 2u] = (h0b.z > 0.0) ? clamp(NRCSanitizeFloat(d.z), -16.0, 16.0) : 0.0;
			dz0[b + 3u] = (h0b.w > 0.0) ? clamp(NRCSanitizeFloat(d.w), -16.0, 16.0) : 0.0;
		}

		// Layer 0 Backward (W0) & dx[0..7] for spatial hash table
		float4 dx0 = float4(0.0, 0.0, 0.0, 0.0);
		float4 dx1 = float4(0.0, 0.0, 0.0, 0.0);
		[loop] for (uint j = 0u; j < 32u; ++j)
		{
			float gj = dz0[j];
			if (gj != 0.0) {
				uint w0RowVec = j * 4u;
				uint w0RowScalar = NRC_OFFSET_W0 + j * 16u;
				dx0 += gs_W0[w0RowVec + 0u] * gj;
				dx1 += gs_W0[w0RowVec + 1u] * gj;
				AccumGrad4(w0RowScalar + 0u, gj * x0);
				AccumGrad4(w0RowScalar + 4u, gj * x1);
				AccumGrad4(w0RowScalar + 8u, gj * x2);
				AccumGrad4(w0RowScalar + 12u, gj * x3);
			}
		}

		// 5. Backpropagate trilinearly into all 4 spatial hash resolution levels
		float2 dFeatArr[4] = { dx0.xy, dx0.zw, dx1.xy, dx1.zw };
		[loop] for (uint lvl = 0u; lvl < NRC_HASH_LEVELS; ++lvl)
		{
			float2 dFeat = dFeatArr[lvl];
			if (abs(dFeat.x) > 1e-6 || abs(dFeat.y) > 1e-6) {
				uint cornerIdx[8];
				float cornerW[8];
				NRCComputeTrilinearLevel(hashPosWS, lvl, cornerIdx, cornerW);
				[unroll] for (uint hc = 0u; hc < 8u; ++hc)
				{
					int qx = NRCQuantizeGrad(dFeat.x * cornerW[hc]);
					int qy = NRCQuantizeGrad(dFeat.y * cornerW[hc]);
					uint baseFloatIdx = cornerIdx[hc] * 2u;
					if (qx != 0)
						InterlockedAdd(HashGradInt[baseFloatIdx + 0u], qx);
					if (qy != 0)
						InterlockedAdd(HashGradInt[baseFloatIdx + 1u], qy);
				}
			}
		}
	}

	GroupMemoryBarrierWithGroupSync();

	// Flush threadgroup-reduced MLP gradients and loss telemetry once per 64-thread group.
	[loop] for (uint flushIdx = groupIndex; flushIdx < NRC_MLP_WEIGHT_COUNT; flushIdx += 64u)
	{
		int gSum = gs_dW[flushIdx];
		if (gSum != 0) {
			InterlockedAdd(MlpGradInt[flushIdx], gSum);
		}
	}
	if (groupIndex == 0u && gs_validCount > 0u) {
		uint statBase = (FrameIndex & 1u) * 4u;
		InterlockedAdd(TrainStatsInt[statBase + 0u], gs_lossSum);
		InterlockedAdd(TrainStatsInt[statBase + 1u], gs_validCount);
	}
}
