// Each invocation integrates one camera ray through an individual wood fire.
// Distances are in Skyrim units. Flame height and radius follow the scene root.
cbuffer HearthCB : register(b0)
{
	row_major float4x4 CameraViewProjInverse;
	float4 OriginRadius;  // fire base relative to eye, fuel radius
	float4 Dimensions;    // height, shape (0 logs, 1 beacon, 2 giant), seconds, per-source seed
	float4 Rect;          // left, top, right, bottom
	float4 Viewport;      // inverse size, exposed intensity, projected height
	float4 Wind;          // global velocity (m/s), drag, field scale
	float4 WindUV;        // shared by all rays through this source
	float4 FireProfile;   // Effects 11 intensity and curve, zero curve for native
};

Texture2D<float> Depth : register(t0);
RWTexture2D<float4> Main : register(u0);

#include "SparseVolumetrics/HearthFlame.hlsli"

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	uint2 pixel = uint2(Rect.xy) + id;
	if (any(pixel >= uint2(Rect.zw)))
		return;
	float2 uv = (float2(pixel) + 0.5) * Viewport.xy;
	float4 position4 = mul(CameraViewProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), Depth.Load(int3(pixel, 0)), 1.0));
	float distance = length(position4.xyz) / max(abs(position4.w), 1e-7);
	float3 ray = normalize(position4.xyz) * (position4.w < 0.0 ? -1.0 : 1.0);

	float front;
	float3 result = IntegrateFlame(ray, distance, PlumeDirection(Wind, WindUV), OriginRadius, Dimensions, Viewport.zw, 0.0, front);
	if (any(result > 0.00001)) {
		float4 scene = Main[pixel];
		Main[pixel] = float4(scene.rgb + min(ApplyFireProfile(result), 128.0), scene.a);
	}
}
