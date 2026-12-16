#include "SparseVolumetrics/FluidCardCommon.hlsli"

struct Patch
{
	float4 rect;
	Sheet card;
	float4 copyOffset;
};

cbuffer Heat : register(b0)
{
	row_major float4x4 Inverse;
	float4 Viewport;  // inverse active size, inverse atlas size, strength
	Patch Patches[32];
};

Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> Gas : register(t1);
Texture2D<float4> Flow : register(t2);
Texture2D<float4> Background : register(t3);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> Main : register(u0);

float3 ScenePoint(uint2 p)
{
	float2 ndc = (float2(p) + 0.5) * Viewport.xy * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 h = mul(Inverse, float4(ndc, SceneDepth.Load(int3(p, 0)), 1.0));
	return h.xyz * ((h.w < 0.0 ? -1.0 : 1.0) / max(1e-7, abs(h.w)));
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
	uint2 id = thread.xy;
	float4 Rect = Patches[thread.z].rect;
	Sheet Card = Patches[thread.z].card;
	uint2 pixel = uint2(Rect.xy) + id;
	if (any(pixel >= uint2(Rect.zw)))
		return;
	// Intersect the actual pitched sheet. The receiver AND the displaced
	// sample must lie behind it, including along silhouettes.
	float3 normal = cross(Card.rightWidth.xyz, Card.upHeight.xyz);
	float plane = dot(normal, Card.originRadius.xyz);
	float3 scene = ScenePoint(pixel);
	float denom = dot(normal, scene);
	if (plane * denom <= 0.0 || abs(denom) <= abs(plane))
		return;
	float3 local = scene * (plane / denom) - Card.originRadius.xyz;
	float2 uv = float2(0.5 + dot(local, Card.rightWidth.xyz) / Card.rightWidth.w, dot(local, Card.upHeight.xyz) / Card.upHeight.w);
	if (any(uv < float2(0.0, 0.18)) || any(uv >= 1.0))
		return;
	float2 tex = AtlasUV(Card.tileFadePhase.xy, uv, Viewport.z);
	float4 gas = Gas.SampleLevel(LinearClamp, tex, 0);
	float4 flow = Flow.SampleLevel(LinearClamp, tex, 0);
	float heat = gas.w * smoothstep(0.18, 0.5, uv.y) * (1.0 - smoothstep(0.78, 1.0, uv.y));
	heat *= saturate(8.0 * min(uv.x, 1.0 - uv.x)) * Card.tileFadePhase.z;
	float2 bend = float2(flow.w * 0.27 + flow.x * 0.035, (gas.y - gas.w) * 0.85);
	float2 delta = clamp(bend * (heat * Viewport.w * 3.0), -4.0, 4.0);
	float amplitude = max(abs(delta.x), abs(delta.y));
	if (amplitude < 0.025)
		return;
	// Blend toward a checked integer texel for subpixel movement. A hardware
	// bilinear scene read here would also pick up unchecked foreground taps.
	int2 tap = int2(pixel) + int2(round(delta / min(amplitude, 1.0)));
	if (any(tap < int2(Rect.xy)) || any(tap >= int2(Rect.zw)))
		return;
	float other = dot(normal, ScenePoint(uint2(tap)));
	if (plane * other <= 0.0 || abs(other) <= abs(plane))
		return;
	int2 origin = int2(Patches[thread.z].copyOffset.xy);
	float4 src = Background[origin + int2(id)];
	src.rgb = lerp(src.rgb, Background[origin + tap - int2(Rect.xy)].rgb, saturate(amplitude));
	Main[pixel] = src;
}
