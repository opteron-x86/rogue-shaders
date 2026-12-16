// One inline query per eligible Hi-Z miss. DX11 has already written the
// box-projected fallback to u0, so misses and rejected lanes need no store.
struct RTInstanceInfo
{
	float3 albedo;
	float emissive;
	uint kind;
	uint flags;
	float roughness;
	float boundingRadius;
};

RaytracingAccelerationStructure Scene : register(t0);
StructuredBuffer<RTInstanceInfo> InstanceInfo : register(t1);
Texture2D<float4> RawTrace : register(t2);
Texture2D<float> RayDepth : register(t3);
Texture2D<uint> RaySurface : register(t4);
RWTexture2D<float4> ResolvedTrace : register(u0);

// Root constants. Camera and SH conventions match DX12RayTracing and RayTracedGI.
cbuffer HybridConstants : register(b0)
{
	row_major float4x4 CameraViewProjInverse;
	uint2 FrameDim;
	uint FrameIndex;
	uint HalfRes;
	float HybridRTMaxRoughness;
	float HybridRTMaxDistance;
	float MaxTraceRoughness;
	uint ReverseZ;
	float4 SunDirection;  // w = outdoor lighting weight
	float4 SunColor;
	float4 AmbientR;
	float4 AmbientG;
	float4 AmbientB;
	float SpecularMult;
	float NormalBias;
	float BRDFBias;
	float LuminanceLimit;
};

float3 DecodeWorldNormal(uint packed)
{
	// GBuffer::EncodeNormal stores the negated normal.
	float2 oct = float2(packed & 1023u, (packed >> 10) & 1023u) * (2.0 / 1023.0) - 1.0;
	float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
	float t = saturate(-n.z);
	n.x += n.x >= 0.0 ? -t : t;
	n.y += n.y >= 0.0 ? -t : t;
	return -normalize(n);
}

uint Hash(uint v)
{
	v = (v ^ (v >> 16)) * 0x7feb352du;
	v = (v ^ (v >> 15)) * 0x846ca68bu;
	return v ^ (v >> 16);
}

float3 SampleGGX(float3 N, float roughness, uint2 pixel)
{
	uint bits = Hash(pixel.x + pixel.y * FrameDim.x + FrameIndex * 0x9e3779b9u);
	float2 u = (float2(bits & 65535u, bits >> 16) + 0.5) / 65536.0;
	u.y *= 1.0 - BRDFBias;
	float alpha = roughness * roughness;
	float cosTheta = sqrt((1.0 - u.y) / (1.0 + (alpha * alpha - 1.0) * u.y));
	float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
	float s, c;
	sincos(6.28318530718 * u.x, s, c);
	float3 axis = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
	float3 T = normalize(cross(axis, N));
	return N * cosTheta + (T * c + cross(N, T) * s) * sinTheta;
}

float3 ShadeHit(RTInstanceInfo info, float3 rayDir)
{
	// Proxy BLASes carry material averages, not per-triangle attributes.
	float3 n = info.kind == 1u ? float3(0, 0, 1) : -rayDir;
	float4 basis = float4(0.88622693, 1.02332671 * float3(-n.y, n.z, -n.x));
	float3 ambient = max(float3(dot(AmbientR, basis), dot(AmbientG, basis), dot(AmbientB, basis)), 0.0);
	float3 sky = max(float3(AmbientR.x, AmbientG.x, AmbientB.x), 0.0) * saturate(n.z) * SunDirection.w;
	float3 sun = SunColor.rgb * (SunDirection.w * saturate(dot(n, SunDirection.xyz)) / 3.14159265);
	float3 radiance = max(0.0, info.albedo * (sun + 0.35 * ambient + 0.15 * sky + info.emissive) * SpecularMult);
	return radiance * min(1.0, LuminanceLimit / max(dot(radiance, float3(0.2126, 0.7152, 0.0722)), 1e-5));
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	uint2 traceDim = HalfRes ? (FrameDim + 1u) >> 1u : FrameDim;
	if (any(pixel >= traceDim))
		return;

	uint surface = RaySurface[pixel];
	float roughness = (surface >> 20) / 1023.0;
	float depth = RayDepth[pixel];
	float standardDepth = ReverseZ ? 1.0 - depth : depth;
	bool skip = standardDepth >= 1.0 - 1e-6 || roughness > HybridRTMaxRoughness || roughness >= MaxTraceRoughness;
	if (WaveActiveAllTrue(skip) || skip)
		return;

	float4 rawTrace = RawTrace[pixel];
	skip = rawTrace.a >= 0.85;
	if (WaveActiveAllTrue(skip) || skip)
		return;

	static const uint2 bayer[4] = { uint2(0, 0), uint2(1, 1), uint2(1, 0), uint2(0, 1) };
	uint2 fullPixel = HalfRes ? min(pixel * 2u + bayer[FrameIndex & 3u], FrameDim - 1u) : pixel;
	float2 uv = (float2(fullPixel) + 0.5) / float2(FrameDim);
	float4 h = mul(CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	if (abs(h.w) < 1e-7 || !all(isfinite(h)))
		return;
	float3 pos = h.xyz / h.w;
	float3 N = DecodeWorldNormal(surface);
	float3 H = SampleGGX(N, roughness, fullPixel);
	float3 R = reflect(normalize(pos), H);
	if (dot(R, N) <= 0.0)
		return;

	RayDesc ray;
	ray.Origin = pos + N * max(0.1, NormalBias);
	ray.Direction = R;
	ray.TMin = 0.1;
	ray.TMax = HybridRTMaxDistance;
	RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> query;
	query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, ray);
	while (query.Proceed()) {}
	if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return;

	float3 radiance = ShadeHit(InstanceInfo[query.CommittedInstanceID()], R);
	float traceWeight = saturate((MaxTraceRoughness - roughness) * 10.0);
	// Return smoothly to the complete DX11 result at either dispatch cutoff.
	float rtWeight = (1.0 - smoothstep(0.0, 0.85, rawTrace.a)) * saturate((HybridRTMaxRoughness - roughness) * 20.0);
	if (all(isfinite(radiance)))
		ResolvedTrace[pixel] = float4(lerp(rawTrace.rgb, radiance, rtWeight), traceWeight);
}
