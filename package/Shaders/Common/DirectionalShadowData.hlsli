#ifndef DIRECTIONAL_SHADOW_DATA_HLSLI
#define DIRECTIONAL_SHADOW_DATA_HLSLI

// Populated once per frame by Deferred::CopyShadowLightData from BSShadowDirectionalLight.
// Column-major float4x4 projections so HLSL `mul(proj, float4(pos, 1))` matches the
// XMMATRIX layout written by XMStoreFloat4x4 on the C++ side.
struct DirectionalShadowLightData
{
	column_major float4x4 ShadowProj[2];
	column_major float4x4 InvShadowProj[2];
	float2 EndSplitDistances;
	float2 StartSplitDistances;
	float DistantEndSplit;
	float DistantStartSplit;
	uint ShadowFlags;  // PCSS, cascade blending, then three 8-bit slice indices.
	float WeatherScale;
	column_major float4x4 DistantShadowProj;
};

StructuredBuffer<DirectionalShadowLightData> DirectionalShadowLights : register(t98);

#endif
