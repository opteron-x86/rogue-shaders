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
	float HighlightRolloff : packoffset(c3.y);
	float2 BloomCBPadding : packoffset(c3.z);
};

SamplerState SampColor : register(s0);

float3 Sanitise(float3 v)
{
	// Reject negative and non-finite half-float scene data before any mip can spread it.
	return asuint(v) < 0x7f800000u ? v : 0.0;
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
	// This shoulder acts on excess light only. Both its value and slope join
	// the linear response at eight times the threshold, in pre-exposed units.
	// Scaling all channels equally keeps the glow hue and leaves the scene intact.
	[branch] if (HighlightRolloff > 0.0)
	{
		float start = max(threshold, PreExposure::Encode(1e-3)) * 8.0;
		float excess = max(0.0, contribution - start);
		float shoulder = min(contribution, start) + start * (excess / (start + excess));
		contribution = lerp(contribution, shoulder, HighlightRolloff);
	}
	return col * (contribution / luma);
}
