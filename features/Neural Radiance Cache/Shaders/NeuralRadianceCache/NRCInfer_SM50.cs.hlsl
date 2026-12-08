// Online Neural Radiance Cache — Pass 3: Tiny-MLP Radiance Inference & Residual Heatmap (DX11 SM 5.0).
//
// Evaluates the online-trained 4-level spatial hash grid + 16->32->32->3 tiny MLP using float4-packed
// LDS weights across the live G-buffer (half-res by default, full-res configurable), outputting smooth
// Predicted Multi-Bounce Radiance (R16G16B16A16_FLOAT) and an optional Relative Error / Residual Heatmap
// for Debug viewing. Also exposes CopyDepthR32F for plain R32_FLOAT DX12 SM 6.6 depth interop.
//
// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#include "NeuralRadianceCache/NRCCommon.hlsli"

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);
Texture2D<float4> NormalRoughnessTexture : register(t2);
Texture2D<float4> AlbedoTexture : register(t3);
StructuredBuffer<float> MlpWeights : register(t4);
StructuredBuffer<float2> HashFeatures : register(t5);

RWTexture2D<float4> OutPredictedRadiance : register(u0);
RWTexture2D<float4> OutErrorHeatmap : register(u1);
RWTexture2D<float> OutDepthR32F : register(u2);

groupshared float4 gs_W0[128];  // 32 rows x 4 float4
groupshared float4 gs_W1[256];  // 32 rows x 8 float4
groupshared float4 gs_W2[24];   //  3 rows x 8 float4
groupshared float gs_b2[3];

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Preload all 1,635 MLP weights into float4 groupshared LDS (6.54 KB).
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
	GroupMemoryBarrierWithGroupSync();

	uint2 outDim = uint2(OutputDim);
	if (dtid.x >= outDim.x || dtid.y >= outDim.y) {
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
			if (NRCIsLocalSurface(d, z)) {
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
		if (NRCIsLocalSurface(srcRawDepth, centerZ)) {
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
				if (NRCIsLocalSurface(DepthTexture.Load(int3(nTaps[n], 0)).x, nZ) && abs(nZ - centerZ) <= depthTol) {
					++coherentNeighbors;
				}
			}
			edgeWeight = lerp(0.35, 1.0, float(coherentNeighbors) * 0.25);
		}
	}

	if (!isSurface) {
		OutPredictedRadiance[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		if (EnableErrorHeatmap != 0u) {
			OutErrorHeatmap[dtid.xy] = float4(0.0, 0.0, 0.0, 1.0);
		}
		return;
	}

	float2 pixelUV = (float2(srcPx) + 0.5) * RcpFrameDim;
	float3 camRelWS = NRCReconstructCamRelWS(pixelUV, srcRawDepth);
	float camDist = length(camRelWS);
	float distFade = NRCDistanceFade(camDist);

	if (!NRCIsFiniteFloat(camDist) || camDist < NRC_FIRST_PERSON_Z || camDist >= DistanceFadeEnd || distFade <= 1e-4) {
		OutPredictedRadiance[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		if (EnableErrorHeatmap != 0u) {
			OutErrorHeatmap[dtid.xy] = float4(0.0, 0.0, 0.0, 1.0);
		}
		return;
	}

	float3 absPosWS = camRelWS + CameraPosAdjust.xyz;

	float4 nr = NormalRoughnessTexture.Load(int3(srcPx, 0));
	float3 normalVS = NRCDecodeNormalVS(nr.xy);
	float3 normalWS = NRCSafeNormalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	float3 hashPosWS = NRCComputeHashPos(absPosWS, normalWS);
	float roughness = saturate(1.0 - nr.z);

	float3 linAlbedo = NRCDecodeLinearAlbedo(AlbedoTexture.Load(int3(srcPx, 0)).rgb);
	float albedoLum = saturate(NRCLuminance(linAlbedo));

	float2 hL0 = NRCSampleHashLevel(HashFeatures, hashPosWS, 0u);
	float2 hL1 = NRCSampleHashLevel(HashFeatures, hashPosWS, 1u);
	float2 hL2 = NRCSampleHashLevel(HashFeatures, hashPosWS, 2u);
	float2 hL3 = NRCSampleHashLevel(HashFeatures, hashPosWS, 3u);

	float4 x0 = float4(hL0.x, hL0.y, hL1.x, hL1.y);
	float4 x1 = float4(hL2.x, hL2.y, hL3.x, hL3.y);
	float4 x2 = float4(normalWS.x, normalWS.y, normalWS.z, normalWS.z * 0.5 + 0.5);
	float4 x3 = float4(normalWS.x * normalWS.x, normalWS.y * normalWS.y, roughness, albedoLum);

	// Layer 0: 16 -> 32 + ReLU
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
		h0[b0] = max(y, 0.0);
	}

	// Layer 1: 32 -> 32 + ReLU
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
		h1[b1] = max(y, 0.0);
	}

	// Layer 2: 32 -> 3 + Softplus
	float3 predRad;
	[unroll] for (uint c = 0u; c < 3u; ++c)
	{
		uint r = c * 8u;
		float acc = gs_b2[c] +
		            dot(gs_W2[r + 0u], h1[0]) + dot(gs_W2[r + 1u], h1[1]) + dot(gs_W2[r + 2u], h1[2]) + dot(gs_W2[r + 3u], h1[3]) +
		            dot(gs_W2[r + 4u], h1[4]) + dot(gs_W2[r + 5u], h1[5]) + dot(gs_W2[r + 6u], h1[6]) + dot(gs_W2[r + 7u], h1[7]);
		predRad[c] = NRCSoftplus(acc);
	}

	float3 boundedPred = NRCCapPredictedBounce(predRad);
	float warmup = saturate(float(TrainingStep) * (1.0 / 16.0));
	float outMask = saturate(distFade * edgeWeight * warmup);
	OutPredictedRadiance[dtid.xy] = float4(boundedPred * outMask, outMask);

	if (EnableErrorHeatmap != 0u) {
		float3 targetRad = NRCComputeBounceTarget(MainColorTexture.Load(int3(srcPx, 0)).rgb, linAlbedo, roughness, distFade);
		float3 relDiff = (boundedPred - targetRad) / (boundedPred + 0.015);
		float relErr = sqrt(dot(relDiff, relDiff) * (1.0 / 3.0));
		float3 heatColor = NRCErrorColorRamp(relErr * 0.75);
		OutErrorHeatmap[dtid.xy] = float4(heatColor, 1.0);
	}
}

	// Lightweight D3D11 helper copying Skyrim's depth-stencil SRV into a plain single-plane R32_FLOAT
	// DX12SharedTexture so DX12 SM 6.6 interop avoids typeless multi-plane depth-stencil handle hazards.
	[numthreads(8, 8, 1)] void CopyDepthR32F(uint3 dtid : SV_DispatchThreadID)
{
	uint2 fullDim = uint2(FrameDim);
	if (dtid.x >= fullDim.x || dtid.y >= fullDim.y) {
		return;
	}
	OutDepthR32F[dtid.xy] = DepthTexture.Load(int3(dtid.xy, 0)).x;
}
