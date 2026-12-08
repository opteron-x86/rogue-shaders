// Rogue Neural Texture Compression (.rntc) GPU Decoder — D3D11 SM 5.0 Pure VALU Compute Pass.
//
// Decodes a 2-level bilinear latent feature grid (Fine W/4xH/4 + Coarse W/8xH/8, 8 channels each)
// through a compact FP16 2-layer MLP (16 -> 16 -> up to 16 outputs, LeakyReLU/ReLU) directly into
// up to 4 resident PBR textures (Albedo, Normal, RMAOS, Height).
//
// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

cbuffer DecodeParams : register(b0)
{
	uint OutputWidth;
	uint OutputHeight;
	uint OutChannels;
	uint MapCount;

	float LeakyReluSlope;
	float FineScale;
	float FineBias;
	float CoarseScale;

	float CoarseBias;
	uint AddressClamp;
	uint Map0Packed;  // [0..7]=semantic, [8..15]=chanOffset, [16..23]=chanCount, [24..31]=flags
	uint Map1Packed;

	uint Map2Packed;
	uint Map3Packed;
	float2 InvOutputDim;

	float4 MapDefaultXY;  // defaultValue[0] per map (fill for unused G/B)
	float4 MapDefaultZW;  // defaultValue[1] per map (fill for unused A)
};

Texture2D<float4> FineGrid0 : register(t0);
Texture2D<float4> FineGrid1 : register(t1);
Texture2D<float4> CoarseGrid0 : register(t2);
Texture2D<float4> CoarseGrid1 : register(t3);
StructuredBuffer<uint> WeightBuffer : register(t4);

RWTexture2D<float4> OutMap0 : register(u0);
RWTexture2D<float4> OutMap1 : register(u1);
RWTexture2D<float4> OutMap2 : register(u2);
RWTexture2D<float4> OutMap3 : register(u3);

SamplerState LinearSampler : register(s0);

// 2.1 KB group-shared cache of unpacked FP16 MLP weights:
// W0: 16 rows x 4 float4s = 64 float4s, b0: 4 float4s
// W1: 16 rows x 4 float4s = 64 float4s, b1: 4 float4s
groupshared float4 gs_W0[64];
groupshared float4 gs_b0[4];
groupshared float4 gs_W1[64];
groupshared float4 gs_b1[4];

float4 UnpackHalf4(uint packedLo, uint packedHi)
{
	return float4(
		f16tof32(packedLo & 0xFFFFu),
		f16tof32(packedLo >> 16u),
		f16tof32(packedHi & 0xFFFFu),
		f16tof32(packedHi >> 16u));
}

float LeakyRelu(float v, float slope)
{
	return (v >= 0.0) ? v : (v * slope);
}

float GetChannel(float4 y0, float4 y1, float4 y2, float4 y3, uint idx)
{
	uint vecIdx = idx >> 2u;
	uint compIdx = idx & 3u;
	float4 v = (vecIdx == 0u) ? y0 : ((vecIdx == 1u) ? y1 : ((vecIdx == 2u) ? y2 : y3));
	return (compIdx == 0u) ? v.x : ((compIdx == 1u) ? v.y : ((compIdx == 2u) ? v.z : v.w));
}

float4 AssembleMapPixel(float4 y0, float4 y1, float4 y2, float4 y3, uint packedDesc, float defFill, float defAlpha)
{
	uint chanOffset = (packedDesc >> 8u) & 0xFFu;
	uint chanCount = (packedDesc >> 16u) & 0xFFu;
	uint flags = (packedDesc >> 24u) & 0xFFu;

	float c0 = GetChannel(y0, y1, y2, y3, chanOffset);
	float c1 = (chanCount > 1u) ? GetChannel(y0, y1, y2, y3, chanOffset + 1u) : ((chanCount == 1u) ? c0 : defFill);
	float c2 = (chanCount > 2u) ? GetChannel(y0, y1, y2, y3, chanOffset + 2u) : ((chanCount == 1u) ? c0 : defFill);
	float c3 = (chanCount > 3u) ? GetChannel(y0, y1, y2, y3, chanOffset + 3u) : defAlpha;

	// MapFlag_ReconstructNormalZ (bit 1): reconstruct tangent-space Z from XY in [0, 1]
	if ((flags & 2u) != 0u && chanCount == 2u) {
		float2 nxy = float2(c0, c1) * 2.0 - 1.0;
		float nz = sqrt(saturate(1.0 - dot(nxy, nxy)));
		return float4(c0, c1, nz * 0.5 + 0.5, 1.0);
	}

	return float4(c0, c1, c2, c3);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Cooperative preload of all 272 packed uint32 weight words (544 FP16 values) into TGSM.
	// Every thread in the 8x8 group participates before the barrier (uniform control flow).
	gs_W0[groupIndex] = UnpackHalf4(WeightBuffer[groupIndex * 2u], WeightBuffer[groupIndex * 2u + 1u]);
	gs_W1[groupIndex] = UnpackHalf4(WeightBuffer[136u + groupIndex * 2u], WeightBuffer[136u + groupIndex * 2u + 1u]);
	if (groupIndex < 4u) {
		gs_b0[groupIndex] = UnpackHalf4(WeightBuffer[128u + groupIndex * 2u], WeightBuffer[128u + groupIndex * 2u + 1u]);
		gs_b1[groupIndex] = UnpackHalf4(WeightBuffer[264u + groupIndex * 2u], WeightBuffer[264u + groupIndex * 2u + 1u]);
	}

	GroupMemoryBarrierWithGroupSync();

	if (dtid.x >= OutputWidth || dtid.y >= OutputHeight) {
		return;
	}

	float2 uv = (float2(dtid.xy) + 0.5) * InvOutputDim;

	// 4 hardware bilinear samples fetch all 16 latent input features (8 fine + 8 coarse).
	float4 x0 = FineGrid0.SampleLevel(LinearSampler, uv, 0.0) * FineScale + FineBias;
	float4 x1 = FineGrid1.SampleLevel(LinearSampler, uv, 0.0) * FineScale + FineBias;
	float4 x2 = CoarseGrid0.SampleLevel(LinearSampler, uv, 0.0) * CoarseScale + CoarseBias;
	float4 x3 = CoarseGrid1.SampleLevel(LinearSampler, uv, 0.0) * CoarseScale + CoarseBias;

	// Layer 0: 16 -> 16 with LeakyReLU/ReLU activation.
	float hArr[16];
	[unroll] for (uint j = 0u; j < 16u; ++j)
	{
		uint base = j * 4u;
		float b = (j < 4u)  ? ((j == 0u) ? gs_b0[0].x : (j == 1u) ? gs_b0[0].y :
													(j == 2u)     ? gs_b0[0].z :
																	gs_b0[0].w) :
		          (j < 8u)  ? ((j == 4u) ? gs_b0[1].x : (j == 5u) ? gs_b0[1].y :
													(j == 6u)     ? gs_b0[1].z :
																	gs_b0[1].w) :
		          (j < 12u) ? ((j == 8u) ? gs_b0[2].x : (j == 9u) ? gs_b0[2].y :
													(j == 10u)    ? gs_b0[2].z :
																	gs_b0[2].w) :
		                      ((j == 12u) ? gs_b0[3].x : (j == 13u) ? gs_b0[3].y :
													 (j == 14u)     ? gs_b0[3].z :
																	  gs_b0[3].w);
		float acc = dot(gs_W0[base + 0u], x0) + dot(gs_W0[base + 1u], x1) +
		            dot(gs_W0[base + 2u], x2) + dot(gs_W0[base + 3u], x3) + b;
		hArr[j] = LeakyRelu(acc, LeakyReluSlope);
	}

	float4 h0 = float4(hArr[0], hArr[1], hArr[2], hArr[3]);
	float4 h1 = float4(hArr[4], hArr[5], hArr[6], hArr[7]);
	float4 h2 = float4(hArr[8], hArr[9], hArr[10], hArr[11]);
	float4 h3 = float4(hArr[12], hArr[13], hArr[14], hArr[15]);

	// Layer 1: 16 -> 16 saturated output channels.
	float yArr[16];
	[unroll] for (uint k = 0u; k < 16u; ++k)
	{
		uint base = k * 4u;
		float b = (k < 4u)  ? ((k == 0u) ? gs_b1[0].x : (k == 1u) ? gs_b1[0].y :
													(k == 2u)     ? gs_b1[0].z :
																	gs_b1[0].w) :
		          (k < 8u)  ? ((k == 4u) ? gs_b1[1].x : (k == 5u) ? gs_b1[1].y :
													(k == 6u)     ? gs_b1[1].z :
																	gs_b1[1].w) :
		          (k < 12u) ? ((k == 8u) ? gs_b1[2].x : (k == 9u) ? gs_b1[2].y :
													(k == 10u)    ? gs_b1[2].z :
																	gs_b1[2].w) :
		                      ((k == 12u) ? gs_b1[3].x : (k == 13u) ? gs_b1[3].y :
													 (k == 14u)     ? gs_b1[3].z :
																	  gs_b1[3].w);
		float acc = dot(gs_W1[base + 0u], h0) + dot(gs_W1[base + 1u], h1) +
		            dot(gs_W1[base + 2u], h2) + dot(gs_W1[base + 3u], h3) + b;
		yArr[k] = saturate(acc);
	}

	float4 y0 = float4(yArr[0], yArr[1], yArr[2], yArr[3]);
	float4 y1 = float4(yArr[4], yArr[5], yArr[6], yArr[7]);
	float4 y2 = float4(yArr[8], yArr[9], yArr[10], yArr[11]);
	float4 y3 = float4(yArr[12], yArr[13], yArr[14], yArr[15]);

	if (MapCount > 0u) {
		OutMap0[dtid.xy] = AssembleMapPixel(y0, y1, y2, y3, Map0Packed, MapDefaultXY.x, MapDefaultZW.x);
	}
	if (MapCount > 1u) {
		OutMap1[dtid.xy] = AssembleMapPixel(y0, y1, y2, y3, Map1Packed, MapDefaultXY.y, MapDefaultZW.y);
	}
	if (MapCount > 2u) {
		OutMap2[dtid.xy] = AssembleMapPixel(y0, y1, y2, y3, Map2Packed, MapDefaultXY.z, MapDefaultZW.z);
	}
	if (MapCount > 3u) {
		OutMap3[dtid.xy] = AssembleMapPixel(y0, y1, y2, y3, Map3Packed, MapDefaultXY.w, MapDefaultZW.w);
	}
}
