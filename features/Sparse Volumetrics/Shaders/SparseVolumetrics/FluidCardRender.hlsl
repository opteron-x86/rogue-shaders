#include "SparseVolumetrics/FluidCardCommon.hlsli"

cbuffer CardDraw : register(b0)
{
	row_major float4x4 ViewProj;
	row_major float4x4 Inverse;
	float4 Viewport;  // inverse active size, inverse atlas size, world depth available
	float4 FireProfile;
	float4 Shading;  // exposed fire, soot density, soft range, pre-exposure
	Sheet Sheets[96];
};

#define TORCH_FLAME
#include "SparseVolumetrics/FlameCommon.hlsli"

Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> Gas : register(t1);
SamplerState LinearClamp : register(s0);

struct Interpolants
{
	float4 position : SV_Position;
	float3 relative : TEXCOORD0;
	float2 uv : TEXCOORD1;
	nointerpolation uint index : TEXCOORD2;
};

Interpolants CardVS(uint vertex : SV_VertexID, uint index : SV_InstanceID)
{
	Sheet sheet = Sheets[index];
	Interpolants output;
	output.uv = float2(vertex & 1u, vertex >> 1u);
	output.relative = sheet.originRadius.xyz +
		sheet.rightWidth.xyz * ((output.uv.x - 0.5) * sheet.rightWidth.w) +
		sheet.upHeight.xyz * (output.uv.y * sheet.upHeight.w);
	output.position = mul(ViewProj, float4(output.relative, 1.0));
	output.index = index;
	return output;
}

float4 CardPS(Interpolants input) : SV_Target0
{
	Sheet sheet = Sheets[input.index];
	float distance = max(length(input.relative), 1e-5);
	float3 ray = input.relative / distance;
	float facing = abs(dot(cross(sheet.rightWidth.xyz, sheet.upHeight.xyz), ray));
	float fade = smoothstep(0.025, 0.32, facing) * sheet.tileFadePhase.z;
	[branch] if (Viewport.w > 0.5) {
		float depth = SceneDepth.Load(int3(uint2(input.position.xy), 0));
		float2 ndc = input.position.xy * Viewport.xy * float2(2.0, -2.0) + float2(-1.0, 1.0);
		// Inverse projection handles both forward and reversed hardware Z.
		float4 scene = mul(Inverse, float4(ndc, depth, 1.0));
		float gap = length(scene.xyz) / max(abs(scene.w), 1e-7) - distance;
		fade *= smoothstep(0.0, min(Shading.z, sheet.originRadius.w), gap);
	} else if (sheet.wick.w > 0.5) {
		float limit = ClipToWick(ray, sheet.originRadius, sheet.wick.xyz, distance);
		fade *= 1.0 - smoothstep(0.0, sheet.originRadius.w * 0.15, distance - limit);
	}
	float2 uv = input.uv;
	uv.x += input.uv.y * (sheet.tileFadePhase.w + 0.055 * dot(ray, sheet.rightWidth.xyz));
	float2 edge = saturate(min(uv, 1.0 - uv) * float2(12.0, 10.0));
	fade *= edge.x * edge.y;
	float4 gas = Gas.SampleLevel(LinearClamp, AtlasUV(sheet.tileFadePhase.xy, uv, Viewport.z), 0);
	float alpha = (1.0 - exp2(-gas.z * Shading.y)) * fade;
	float3 flame = ApplyFireProfile(Blackbody(gas.y) * Shading.x);
	float3 smoke = float3(0.048, 0.042, 0.039) * (Shading.w * alpha);
	return float4(smoke + min(flame, 128.0) * fade, alpha);
}
