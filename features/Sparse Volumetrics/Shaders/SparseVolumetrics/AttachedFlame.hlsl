// Called during the source's own transparent pass. These quads only
// bound the work. The fire is evaluated along a ray in the active camera.
struct Source
{
	float4 originRadius;
	float4 shape;  // height, coverage in pixels, phase, unused
	float4 rect;
	float4 fieldUV;
	float4 wickAxis;
};

cbuffer AttachedCB : register(b0)
{
	row_major float4x4 CameraInverse;
	row_major float4x4 CameraViewProj;
	float4 Viewport;  // inverse size, min depth, depth range
	float4 Wind;
	float4 Frame;  // seconds, exposed intensity, candle, world depth
	float4 FireProfile;
	Source Sources[512];
};

struct Interpolants
{
	float4 position : SV_Position;
	nointerpolation uint index : TEXCOORD0;
};

Interpolants FlameVS(uint vertex : SV_VertexID, uint index : SV_InstanceID)
{
	Interpolants output;
	float2 corner = float2(vertex & 1u, vertex >> 1u);
	float4 rect = Sources[index].rect;
	float2 uv = lerp(rect.xy, rect.zw, corner) * Viewport.xy;
	output.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0);
	output.index = index;
	return output;
}

#define TORCH_FLAME
#include "SparseVolumetrics/HearthFlame.hlsli"

Texture2D<float> SceneDepth : register(t0);

// A wick has one stable, narrow luminous envelope. Project onto its
// axis, taper it with height, and keep the blue skirt pinned to the wax.
// No ray march for the hundreds of subpixel candles in a great hall.
float3 Candle(float3 ray, float2 bend, Source source, out float t)
{
	float3 base = source.originRadius.xyz;
	float height = source.shape.x;
	float phase = source.shape.z * 61.0;
	float seconds = Frame.x * (4.9 + source.shape.z * 1.2);
	float2 sway = sin(seconds * float2(1.13, 1.72) + phase) + 0.38 * sin(seconds * float2(2.8, 2.27) + 2.0 * phase);
	height *= 1.0 + 0.065 * sway.y;
	float3 axis = float3((bend + sway * 0.044) * height, height);
	float dotAxis = dot(axis, ray);
	float3 projected = axis - ray * dotAxis;
	float h = -dot(base, projected) / max(dot(projected, projected), 1e-6);
	float radius = source.originRadius.w;
	float cone = smoothstep(0.0, 0.22, length(projected) / height);
	h = lerp(0.32, h, cone);
	float z = saturate(h);
	float3 center = base + axis * z;
	// Two rising ripples lean the tip independently of the low blue
	// sheath. The luminous region curves around a darker fuel core.
	float2 ripple = sin(z * float2(7.1, 5.6) - seconds * float2(2.2, 2.97) + phase);
	center.xy += (ripple * 0.21 + sway * 0.24) * (radius * z * z);
	t = max(0.01, dot(center, ray));
	float r = length(center - ray * t) / radius;
	float k = (z - 0.34) / (z < 0.34 ? 0.48 : 0.66);
	float width = sqrt(saturate(1.0 - k * k)) * (1.08 - 0.89 * z + ripple.x * 0.044);
	float edge = max(0.11 + 0.11 * z, 2.1 / max(source.shape.y, 0.1));
	float vertical = smoothstep(-0.04, 0.11, h) * (1.0 - smoothstep(0.78, 1.02, h));
	float mask = 1.0 - smoothstep(width - edge, width + edge, r);
	float heat = 1.0 - smoothstep(0.0, max(width, 0.04), r);
	float sheath = smoothstep(0.02, 0.27, z - heat * 0.14);
	float3 skirt = float3(0.035, 0.11, 0.47) * (1.0 - 0.8 * heat);
	float3 hot = lerp(float3(1.1, 0.22, 0.008), float3(3.1, 1.5, 0.29), sqrt(heat));
	float3 emission = lerp(skirt, hot, sheath);
	return emission * (mask * vertical * saturate(source.shape.y * 0.53) * Frame.y);
}

struct Pixel
{
	float4 color : SV_Target0;
	float depth : SV_Depth;
};

Pixel FlamePS(Interpolants input)
{
	Source source = Sources[input.index];
	float2 uv = input.position.xy * Viewport.xy;
	// First person has a separate depth range and camera. Its equipment
	// must be tested against the active DSV, never the world depth copy.
	float depth = 0.5;
	if (Frame.w > 0.5)
		depth = SceneDepth.Load(int3(uint2(input.position.xy), 0));
	float4 world = mul(CameraInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth, 1.0));
	float3 ray = normalize(world.xyz) * (world.w < 0.0 ? -1.0 : 1.0);
	float2 bend = PlumeDirection(Wind, source.fieldUV);
	float t;
	float3 radiance;
	[branch] if (Frame.z > 0.5) {
		radiance = Candle(ray, bend, source, t);
	} else {
		float scene = Frame.w > 0.5 ? length(world.xyz) / max(abs(world.w), 1e-7) : 1e7;
		float4 shape = float4(source.shape.x, 0.0, Frame.x, source.shape.z);
		// Test the leading luminous sheet, so a wick can obscure part
		// of the flame without erasing the tongues around its sides.
		radiance = IntegrateFlame(ray, scene, bend, source.originRadius, shape, float2(Frame.y, source.shape.y), source.wickAxis.xyz, t);
	}
	float4 clip = mul(CameraViewProj, float4(ray * t, 1.0));
	Pixel output;
	output.depth = Viewport.z + Viewport.w * saturate(clip.z / max(clip.w, 1e-6));
	output.color = float4(clamp(ApplyFireProfile(radiance), 0.0, 128.0), 0.0);
	return output;
}
