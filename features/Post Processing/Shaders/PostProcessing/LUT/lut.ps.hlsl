// Standalone LUT fallback pass (used when ColorGrading is disabled or skipLUT is enabled).
// Uses tetrahedral interpolation for 3D / 3D-in-2D LUTs and hardware linear filtering for 1D LUTs.

#include "PostProcessing/LUT/LutEval.hlsli"
#include "PostProcessing/fullscreen.hlsli"

Texture2D<float3> TexColor : register(t0);
Texture2D<float4> TexExtLut2DA : register(t1);
Texture3D<float4> TexExtLut3DA : register(t2);
Texture2D<float4> TexExtLut2DB : register(t3);
Texture3D<float4> TexExtLut3DB : register(t4);

SamplerState LutSampler : register(s0);

// Mirrors LUT::ExternalLUTCB in src/Features/PostProcessing/LUT.h.
cbuffer ExternalLUTCB : register(b1)
{
	float3 DomainMinA : packoffset(c0.x);
	int LutTypeA : packoffset(c0.w);
	float3 DomainMaxA : packoffset(c1.x);
	int LutTypeB : packoffset(c1.w);
	float3 DomainMinB : packoffset(c2.x);
	float BlendWeight : packoffset(c2.w);
	float3 DomainMaxB : packoffset(c3.x);
	float Intensity : packoffset(c3.w);
	int Placement : packoffset(c4.x);
	uint EnableHDR : packoffset(c4.y);
	uint Active : packoffset(c4.z);
	uint Pad : packoffset(c4.w);
};

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	uint2 tid = uint2(input.Position.xy);
	float3 color = TexColor[tid].rgb;

	ExternalLUT::Params params;
	params.DomainMinA = DomainMinA;
	params.LutTypeA = LutTypeA;
	params.DomainMaxA = DomainMaxA;
	params.LutTypeB = LutTypeB;
	params.DomainMinB = DomainMinB;
	params.BlendWeight = BlendWeight;
	params.DomainMaxB = DomainMaxB;
	params.Intensity = Intensity;
	params.Placement = Placement;
	params.EnableHDR = EnableHDR;
	params.Active = Active;
	params.Pad = Pad;

	float3 lumaWeights = EnableHDR != 0 ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722);
	[branch] if (Placement == ExternalLUT::kPlacementPreDRT)
	{
		color = ExternalLUT::ApplyPreDRT(
			TexExtLut2DA, TexExtLut3DA, TexExtLut2DB, TexExtLut3DB,
			LutSampler, params, true, color, lumaWeights);
	}
	else
	{
		color = ExternalLUT::ApplyPostDRT(
			TexExtLut2DA, TexExtLut3DA, TexExtLut2DB, TexExtLut3DB,
			LutSampler, params, EnableHDR != 0, color, lumaWeights);
	}

	return float4(color, 1.0);
}
