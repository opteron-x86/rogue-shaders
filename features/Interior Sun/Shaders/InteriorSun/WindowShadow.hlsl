#include "Common/WindowShadow.hlsli"

cbuffer Pane : register(b0)
{
	float AlphaReference;
	uint TransmitOnly;
	float Saturation;
	uint MappedPane;
	row_major float4x4 WorldViewProj;
	float4 UVTransform;
	float4 MaterialColor;
};

Texture2D<float4> EntryTexture : register(t0);
Texture2D<float4> Diffuse : register(t1);
SamplerState PaneSampler : register(s0);

struct PaneVertex
{
	float4 position: SV_Position;
	float4 texCoord: TEXCOORD2;
	float clipDistance: SV_ClipDistance0;
	nointerpolation uint transmitOnly: TEXCOORD7;
};

PaneVertex PaneVS(float3 position : POSITION, float2 uv : TEXCOORD0)
{
	PaneVertex output;
	output.position = mul(float4(position, 1), WorldViewProj);
	output.texCoord = float4(output.position.zw, uv * UVTransform.xy + UVTransform.zw);
	// A pane sunward of the cascade still illuminates receivers inside it.
	output.clipDistance = output.position.w - output.position.z;
	output.position.z = 0;
	output.transmitOnly = TransmitOnly;
	return output;
}

float4 TransmittancePS(PaneVertex input) : SV_Target
{
	float2 uv = input.texCoord.zw;
	float4 diffuse = Diffuse.Sample(PaneSampler, uv) * MaterialColor;
	float mask = EntryTexture.Sample(PaneSampler, uv).a;
	float alpha = MappedPane ? mask : diffuse.a;
	float luma = dot(diffuse.rgb, float3(0.2126, 0.7152, 0.0722));
	float3 rgb = float3(WindowShadow::Transmission(diffuse.r, luma, alpha, Saturation, MappedPane != 0),
		WindowShadow::Transmission(diffuse.g, luma, alpha, Saturation, MappedPane != 0),
		WindowShadow::Transmission(diffuse.b, luma, alpha, Saturation, MappedPane != 0));
	return float4(rgb, saturate(input.texCoord.x / input.texCoord.y));
}

float4 FullscreenVS(uint id : SV_VertexID) : SV_Position
{
	float2 uv = float2((id << 1u) & 2u, id & 2u);
	return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float InitializeDepthPS(float4 position : SV_Position) : SV_Depth
{
	return WindowShadow::Open(EntryTexture.Load(int3(int2(position.xy), 0)).r) ? 1.0 : 0.0;
}

#if defined(RENDER_SHADOWMAP)
void OpaqueCasterPS(float4 position : SV_Position)
{
	WindowShadow::ClipSunwardCaster(position.xy, position.z);
}
#endif
