/// By ProfJack/五脚猫, 2024-2-28 UTC
/// ref:
/// http://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare
///
/// Fullscreen-triangle bloom chain. Each mip pass renders into its target mip
/// with a viewport sized to that mip. The upsample accumulation is done by
/// fixed-function blending: the PS emits the upsample contribution scaled by
/// UpsampleMult and the blend stage adds it to the destination mip
/// pre-multiplied by CurrentMipMult (SrcBlend = ONE, DestBlend = BLEND_FACTOR,
/// blend factor = CurrentMipMult).

#include "PostProcessing/fullscreen.hlsli"

#include "PostProcessing/common.hlsli"

Texture2D<float4> TexColor : register(t0);
Texture2D<float4> TexBloomIn : register(t1);
Texture2D<float4> TexBloomMip2 : register(t2);
Texture2D<float4> TexBloomMip3 : register(t3);

cbuffer BloomCB : register(b1)
{
	// threshold
	float Threshold : packoffset(c0.x);
	// upsample
	float UpsampleRadius : packoffset(c0.y);
	float UpsampleMult : packoffset(c0.z);  // in composite: bloom mult
	float CurrentMipMult : packoffset(c0.w);
	// artistic & halation (mirrors CODBloom::BloomCB)
	float ThresholdKneeFraction : packoffset(c1.x);
	float UpsampleScaleX : packoffset(c1.y);
	float HalationStrength : packoffset(c1.z);
	float HalationCenterMip : packoffset(c1.w);
	float3 HalationTint : packoffset(c2.x);
	float HalationRadius : packoffset(c2.w);
	float HalationExcess : packoffset(c3.x);
	float3 BloomCBPadding : packoffset(c3.y);
};

SamplerState SampColor : register(s0);

bool3 IsNaN(float3 x)
{
	return !(x < 0.f || x > 0.f || x == 0.f);
}

float3 Sanitise(float3 v)
{
	bool3 err = IsNaN(v) || (v < 0);
	v.x = err.x ? 0 : v.x;
	v.y = err.y ? 0 : v.y;
	v.z = err.z ? 0 : v.z;
	return v;
}

float3 ThresholdColor(float3 col, float threshold, float kneeFraction)
{
	float luma = Color::RGBToLuminance(col);
	if (luma < PreExposure::Encode(1e-3))
		return 0;

	float contribution = max(0.0, luma - threshold);
	if (kneeFraction > 0.0) {
		float knee = threshold * kneeFraction;
		if (knee > 1e-20) {
			float soft = clamp(luma - threshold + knee, 0.0, 2.0 * knee);
			soft = soft * (soft / (4.0 * knee));
			contribution = max(contribution, soft);
		}
	}
	return col * (contribution / luma);
}

float4 UpsampleCOD(Texture2D tex, float2 uv, float2 radius)
{
	float4 retval = 0;
	[unroll] for (int x = -1; x <= 1; ++x)
		[unroll] for (int y = -1; y <= 1; ++y)
			retval += (1 << (!x + !y)) * 0.0625 * tex.SampleLevel(SampColor, uv + float2(x, y) * radius, 0);
	return retval;
}

// Variance-matched 5x3 binomial tent weights (s = r / sqrt(2)) used when bloom is stretched horizontally.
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

float4 PS_Threshold(FullscreenTriangleVSOutput input) : SV_Target
{
	uint2 tid = uint2(input.Position.xy);

	float3 col_input = TexColor[tid].rgb;

	float3 col = col_input;
	col = Sanitise(col);
	col = ThresholdColor(col, PreExposure::Encode(Threshold.x), ThresholdKneeFraction);
	return float4(col, 1);
};

float4 PS_Downsample(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 px_size = fwidth(input.TexCoord);
	float2 uv = input.TexCoord;

#ifdef FIRST_MIP
	float3 col = DownsampleCODFirstMip(TexBloomIn, SampColor, uv, px_size).rgb;
#else
	float3 col = DownsampleCOD(TexBloomIn, SampColor, uv, px_size).rgb;
#endif
	return float4(col, 1);
};

/// Film halation derived from the downsampled bloom mips 1-3 before upsampling.
/// Runs at half resolution (mip 1 size) and outputs pre-exposed linear HDR backscatter.
float4 PS_Halation(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 px_size = fwidth(input.TexCoord);
	float2 uv = input.TexCoord;

	float d1 = 1.0 - HalationCenterMip;
	float d2 = 2.0 - HalationCenterMip;
	float d3 = 3.0 - HalationCenterMip;
	float w1 = exp(-1.2 * d1 * d1);
	float w2 = exp(-1.2 * d2 * d2);
	float w3 = exp(-1.2 * d3 * d3);
	float wSum = max(w1 + w2 + w3, 1e-6);
	w1 /= wSum;
	w2 /= wSum;
	w3 /= wSum;

	float3 scatter = 0.0;
	[branch] if (w1 > 1e-3)
		scatter += w1 * UpsampleAnamorphic(TexBloomIn, uv, px_size * HalationRadius, UpsampleScaleX).rgb;
	[branch] if (w2 > 1e-3)
		scatter += w2 * UpsampleAnamorphic(TexBloomMip2, uv, px_size * 2.0 * HalationRadius, UpsampleScaleX).rgb;
	[branch] if (w3 > 1e-3)
		scatter += w3 * UpsampleAnamorphic(TexBloomMip3, uv, px_size * 4.0 * HalationRadius, UpsampleScaleX).rgb;

	// Red-biased emulsion penetration weight (weights sum to 1 so neutral white yields exact HalationTint).
	float energy = max(dot(scatter, float3(0.50, 0.38, 0.12)), 0.0);

	// Smooth rational excess-radiance rolloff avoids hard contour rings in the blurred halo tail.
	if (HalationExcess > 0.0) {
		float excess = PreExposure::Encode(Threshold) * HalationExcess;
		energy *= energy / max(energy + excess, 1e-12);
	}

	float3 halation = HalationTint * (energy * HalationStrength);
	return float4(halation, 1.0);
};

/// Upsample-accumulate pass:
///     out = dst * CurrentMipMult + UpsampleAnamorphic(TexBloomIn) * UpsampleMult
/// The PS returns the scaled upsample contribution; the destination multiply
/// happens in the blend stage (see file header).
float4 PS_Upsample(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 px_size = fwidth(input.TexCoord);
	float2 uv = input.TexCoord;

	float3 col = UpsampleAnamorphic(TexBloomIn, uv, px_size * UpsampleRadius, UpsampleScaleX).rgb * UpsampleMult;
	return float4(col, 1);
};

float4 PS_Composite(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 px_size = fwidth(input.TexCoord);
	float2 uv = input.TexCoord;

	float3 col = TexColor[input.Position.xy].rgb + UpsampleAnamorphic(TexBloomIn, uv, px_size * UpsampleRadius, UpsampleScaleX).rgb * UpsampleMult;

	return float4(col, 1);
};
