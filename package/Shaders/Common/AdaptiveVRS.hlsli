#ifndef __ADAPTIVE_VRS_DEPENDENCY_HLSL__
#define __ADAPTIVE_VRS_DEPENDENCY_HLSL__

// Shared conservative 16x16 compute Variable Rate Shading (VRS) & safe FP16 ALU helpers.
// Self-contained (no cbuffer-in-namespace declarations) so it compiles cleanly under both
// FXC (cs_5_0) and DXC (cs_6_6).

#if defined(DXC_NATIVE_FP16)
typedef float16_t vrs_half;
typedef float16_t2 vrs_half2;
typedef float16_t3 vrs_half3;
typedef float16_t4 vrs_half4;
#else
typedef min16float vrs_half;
typedef min16float2 vrs_half2;
typedef min16float3 vrs_half3;
typedef min16float4 vrs_half4;
#endif

namespace AdaptiveVRS
{
	static const uint kTileSize = 16u;
	static const uint kTileShift = 4u;

	// R8_UINT shading-rate mask encoding written by ComputeShadingRateMask.cs.hlsl.
	static const uint kRate1x1 = 0u;
	static const uint kRate2x1 = 1u;  // 2 horizontal pixels share 1 anchor (x & ~1)
	static const uint kRate1x2 = 2u;  // 2 vertical pixels share 1 anchor (y & ~1)
	static const uint kRate2x2 = 3u;  // 2x2 block shares 1 anchor (xy & ~1)

	static const float kMaxFiniteFP16 = 65000.0;

	// Safe FP32 -> FP16 narrowing that guards bright HDR pixels against INF/NaN overflow.
	vrs_half ToHalf(float v)
	{
		return vrs_half(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
	}

	vrs_half2 ToHalf2(float2 v)
	{
		return vrs_half2(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
	}

	vrs_half3 ToHalf3(float3 v)
	{
		return vrs_half3(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
	}

	vrs_half4 ToHalf4(float4 v)
	{
		return vrs_half4(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
	}

	uint2 GetTileCoord(uint2 pixelCoord)
	{
		return pixelCoord >> kTileShift;
	}

	uint SampleShadingRate(Texture2D<uint> rateTex, uint2 pixelCoord)
	{
		uint2 tileDims;
		rateTex.GetDimensions(tileDims.x, tileDims.y);
		if (tileDims.x == 0u || tileDims.y == 0u) {
			return kRate1x1;
		}
		uint2 tileCoord = min(GetTileCoord(pixelCoord), tileDims - 1u);
		return min(rateTex.Load(int3(tileCoord, 0)), kRate2x2);
	}

	uint2 GetAnchorPixel(uint2 pixelCoord, uint rate)
	{
		if (rate == kRate2x1) {
			return uint2(pixelCoord.x & ~1u, pixelCoord.y);
		}
		if (rate == kRate1x2) {
			return uint2(pixelCoord.x, pixelCoord.y & ~1u);
		}
		if (rate == kRate2x2) {
			return pixelCoord & ~1u;
		}
		return pixelCoord;
	}

	bool IsAnchorPixel(uint2 pixelCoord, uint rate)
	{
		return all(GetAnchorPixel(pixelCoord, rate) == pixelCoord);
	}

	// Returns the coherent anchor thread index inside an 8x8 compute threadgroup.
	// Because 8 is a multiple of 2 and divides the 16x16 VRS tile evenly, every 2x2
	// block and its anchor are guaranteed to lie in the same threadgroup and tile.
	uint2 GetGroupAnchorThread(uint2 groupThreadID, uint rate)
	{
		return GetAnchorPixel(groupThreadID, rate);
	}

	// Strict per-pixel compatibility check used before reusing an anchor's lighting result.
	// Keeps depth and normal comparisons strictly in FP32 to prevent edge bleed or halos.
	bool AreDepthAndNormalCompatible(
		float linearDepthA,
		float linearDepthB,
		float3 normalA,
		float3 normalB,
		float relDepthThreshold,
		float minNormalDot)
	{
		float maxDepth = max(linearDepthA, linearDepthB);
		float depthLimit = max(maxDepth * relDepthThreshold, 2.0);
		if (abs(linearDepthA - linearDepthB) > depthLimit) {
			return false;
		}
		return dot(normalA, normalB) >= minNormalDot;
	}

	// Color-coded shading rate visualization:
	//   1x1     -> Green
	//   2x1/1x2 -> Yellow
	//   2x2     -> Orange
	float3 ShadingRateToDebugColor(uint rate)
	{
		if (rate == kRate2x1) {
			return float3(0.95, 0.88, 0.15);
		}
		if (rate == kRate1x2) {
			return float3(0.95, 0.72, 0.12);
		}
		if (rate == kRate2x2) {
			return float3(0.98, 0.42, 0.08);
		}
		return float3(0.15, 0.85, 0.25);
	}
}

#endif  // __ADAPTIVE_VRS_DEPENDENCY_HLSL__
