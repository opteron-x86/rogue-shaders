// Standalone LUT fallback when Color Grading is disabled.
#define STANDALONE_LUT
#include "PostProcessing/LUT/LutEval.hlsli"
#include "PostProcessing/fullscreen.hlsli"

Texture2D<float3> TexColor : register(t0);
SamplerState LutSampler : register(s0);

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	float3 color = TexColor[uint2(input.Position.xy)].rgb;
	[branch] if (ExtLutCount != 0)
	{
		float3 lumaWeights = ExtLutEnableHDR != 0 ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722);
		bool preDRT = ExtLutPlacement == ExternalLUT::kPlacementPreDRT;
		float3 source = preDRT ? ExternalLUT::LinearToACEScct(color) : color;
		float3 graded = ExternalLUT::Blend(LutSampler, source, lumaWeights, preDRT);
		color = lerp(source, graded, ExtLutIntensity);
		if (preDRT)
			color = ExternalLUT::ACEScctToLinear(color);
	}
	return float4(color, 1.0);
}
