/// By ProfJack/五脚猫, 2024-2-28 UTC
/// ref:
/// http://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare

#include "PostProcessing/common.hlsli"

Texture2D<float4> TexColor : register(t0);
Texture2D<float4> TexBloomIn : register(t1);

RWTexture2D<float4> RWTexBloomOut : register(u0);

#include "PostProcessing/CODBloom/BloomCommon.hlsli"

float4 UpsampleCOD(Texture2D tex, float2 uv, float2 radius)
{
	float4 retval = 0;
	[unroll] for (int x = -1; x <= 1; ++x)
		[unroll] for (int y = -1; y <= 1; ++y)
			retval += (1 << (!x + !y)) * 0.0625 * tex.SampleLevel(SampColor, uv + float2(x, y) * radius, 0);
	return retval;
}

static const float kAnamorphicWeightsX[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
static const float kAnamorphicWeightsY[3] = { 0.25, 0.5, 0.25 };

float4 UpsampleAnamorphic(Texture2D tex, float2 uv, float2 baseRadius, float scaleX)
{
	float4 retval = 0;
	[branch] if (scaleX <= 1.001)
	{
		retval = UpsampleCOD(tex, uv, baseRadius);
	}
	else
	{
		float2 stepXY = float2(baseRadius.x * scaleX * 0.70710678, baseRadius.y);
		[unroll] for (int x = -2; x <= 2; ++x)
			[unroll] for (int y = -1; y <= 1; ++y)
				retval += (kAnamorphicWeightsX[x + 2] * kAnamorphicWeightsY[y + 1]) * tex.SampleLevel(SampColor, uv + float2(x, y) * stepXY, 0);
	}
	return retval;
}

[numthreads(32, 32, 1)] void CS_Threshold(uint2 tid : SV_DispatchThreadID) {
	float3 col_input = TexColor[tid].rgb;

	float3 col = col_input;
	col = Sanitise(col);
	col = ThresholdColor(col, PreExposure::Encode(Threshold.x), ThresholdKneeFraction);
	RWTexBloomOut[tid] = float4(col, 1);
};

[numthreads(32, 32, 1)] void CS_Downsample(uint2 tid : SV_DispatchThreadID) {
	uint2 dims;
	RWTexBloomOut.GetDimensions(dims.x, dims.y);

	float2 px_size = rcp(dims);
	float2 uv = (tid + .5) * px_size;

#ifdef FIRST_MIP
	float3 col = DownsampleCODFirstMip(TexBloomIn, SampColor, uv, px_size).rgb;
#else
	float3 col = DownsampleCOD(TexBloomIn, SampColor, uv, px_size).rgb;
#endif
	RWTexBloomOut[tid] = float4(col, 1);
};

[numthreads(32, 32, 1)] void CS_Upsample(uint2 tid : SV_DispatchThreadID) {
	uint2 dims;
	RWTexBloomOut.GetDimensions(dims.x, dims.y);

	float2 px_size = rcp(dims);
	float2 uv = (tid + .5) * px_size;

	float3 col = RWTexBloomOut[tid].rgb * CurrentMipMult + UpsampleAnamorphic(TexBloomIn, uv, px_size * UpsampleRadius, UpsampleScaleX).rgb * UpsampleMult;
	RWTexBloomOut[tid] = float4(col, 1);
};

[numthreads(32, 32, 1)] void CS_Composite(uint2 tid : SV_DispatchThreadID) {
	uint2 dims;
	RWTexBloomOut.GetDimensions(dims.x, dims.y);

	float2 px_size = rcp(dims);
	float2 uv = (tid + .5) * px_size;

	float3 col = TexColor[tid].rgb + UpsampleAnamorphic(TexBloomIn, uv, px_size * UpsampleRadius, UpsampleScaleX).rgb * UpsampleMult;

	RWTexBloomOut[tid] = float4(col, 1);
};
