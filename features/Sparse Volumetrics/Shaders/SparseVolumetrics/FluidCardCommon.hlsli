// Physical coordinates are texels, with Y increasing towards the flame tip.
// Clamp to texel centers before bilinear filtering, including backtraces.
float2 AtlasUV(float2 tile, float2 uv, float invDimension)
{
	return (tile + clamp(uv * 64.0, 0.5, 63.5)) * invDimension;
}

// Approximate the linear RGB ramp from ember red to an incandescent core.
// Use the same power and chromaticity for drawing and lighting feedback.
float3 Blackbody(float heat)
{
	float t = saturate((heat - 0.22) * 1.15);
	float t2 = t * t;
	return float3(4.5, 0.18 + 2.32 * t2, 0.012 + 0.8 * t2 * t2) * t2;
}

struct Sheet
{
	float4 originRadius;
	float4 rightWidth;
	float4 upHeight;
	float4 tileFadePhase;
	float4 wick;
};
