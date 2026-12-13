// Each invocation integrates one camera ray through an individual wood fire.
// Distances are in Skyrim units. Flame height and radius follow the scene root.
cbuffer HearthCB : register(b0)
{
	row_major float4x4 CameraViewProjInverse;
	float4 OriginRadius;  // fire base relative to eye, fuel radius
	float4 Dimensions;    // height, horizontal bounds, seconds, per-source seed
	float4 Rect;          // left, top, right, bottom
	float4 Viewport;      // inverse size, exposed intensity, projected height
	float4 Wind;          // global velocity (m/s), drag, field scale
	float4 WindUV;        // shared by all rays through this source
};

Texture2D<float> Depth : register(t0);
Texture3D<float4> Lattice : register(t1);
Texture3D<float4> Velocity : register(t2);
SamplerState LinearWrap : register(s0);
RWTexture2D<float4> Main : register(u0);

float4 Noise(float3 cell)
{
	return Lattice.SampleLevel(LinearWrap, (cell + 0.5) * (1.0 / 64.0), 0) * 2.0 - 1.0;
}

float2 PlumeDirection()
{
	float2 wind = Wind.xy;
	if (WindUV.w > 0.5 && all(WindUV.xyz > 0.0) && all(WindUV.xyz < 1.0))
		wind = Velocity.SampleLevel(LinearWrap, clamp(WindUV.xyz, 0.016, 0.984), 0).xy * Wind.w;
	wind *= Wind.z;
	// Buoyant rise wins near the wood. Bound the slope in strong gusts.
	return wind * (0.53 * rsqrt(14.0 + dot(wind, wind)));
}

struct SampleGas
{
	float3 color;
	float mixture;
	float edgeIntegral;
	float coreIntegral;
};

SampleGas Radiance(float3 p, float2 bend, float time, float seed)
{
	float h = p.z / Dimensions.x;
	// Keep small tongues and cooler gaps between them even on a large bed.
	float broad = smoothstep(30.0, 55.0, OriginRadius.w);
	float frequency = 1.0 + broad * 0.72;
	float2 q = (p.xy - h * h * Dimensions.x * bend) / OriginRadius.w;
	float3 flow = float3(q * 1.45 * frequency, h * (4.1 + 2.0 * broad) - time * 4.9) + float3(seed, seed * 0.43, seed);
	float4 roll = Noise(flow);
	q += roll.xy * (0.075 + 0.47 * h);
	float2 spun = float2(0.8 * q.x - 0.6 * q.y, 0.6 * q.x + 0.8 * q.y);
	float4 fold = Noise(float3(spun * (3.4 + 1.8 * broad), h * (8.7 + 3.1 * broad) - time * 11.2) + roll.zxy * 0.53 + seed);
	q += fold.xy * (0.11 + h * 0.26);
	float4 small = Noise(float3(q * 8.5, h * 20.0 - time * 25.0) + fold.wyz * 0.72 + seed);
	q += small.xy * (0.075 + 0.073 * h);
	float4 wrinkle = Noise(float3(q * 21.0, h * 37.0 - time * 40.0) + small.zwy * 0.55 + seed);

	// Distinct gas streams rise through the gaps between pieces of fuel.
	// They entrain one another as they climb, leaving air at the rim.
	float spread = 1.02 - 0.46 * h;
	q += wrinkle.xy * (0.015 + 0.045 * h);
	float2 a = q - float2(0.52, 0.16) * spread;
	float2 b = q - float2(-0.18, 0.54) * spread;
	float2 c = q - float2(-0.57, -0.13) * spread;
	float2 d = q - float2(0.08, -0.66) * spread;
	float4 dist = float4(dot(a, a), dot(b, b), dot(c, c), dot(d, d));
	float4 arm = float4(0.75, 0.52, 0.67, 0.48) + roll.zwxy * 0.45 + 0.095 * fold - dist * (12.5 + broad * 4.2);
	float body = max(max(arm.x, arm.y), max(arm.z, arm.w));
	float center = 0.91 - 16.0 * dot(q, q) + 0.30 * roll.x + 0.18 * fold.x;
	float mix = max(center, body) - 1.30 * h + 0.24 * fold.z + 0.175 * small.z + 0.14 * wrinkle.x;
	mix += broad * (0.34 * fold.w - 0.12);
	float base = smoothstep(0.01, 0.18, h + 0.085 * fold.w + 0.045 * small.y);
	float heat = saturate(0.75 - 0.76 * h + 0.36 * roll.z + 0.19 * small.x);
	float3 flame = float3(1.0, 0.091 + 0.54 * heat, 0.006 + 0.194 * heat * heat);

	float blue = 1.0 - smoothstep(0.02, 0.22, h);
	SampleGas gas;
	float variation = max(0.0, 1.0 + 0.50 * small.z + 0.43 * fold.y + 0.31 * wrinkle.y);
	float intensity = (0.3 + 1.17 * heat * heat) * variation * base * (1.0 - broad * 0.18);
	gas.color = (flame + float3(0.025, 0.091, 0.195) * blue) * intensity * saturate((1.02 - h) * 4.0);
	gas.mixture = mix;
	// The integral of a thin squared triangle along the segment preserves
	// the hot sheet even when both end samples fall outside it.
	const float inverseWidth = 8.8;
	float band = saturate(1.0 - inverseWidth * abs(mix));
	gas.edgeIntegral = sign(mix) * (1.0 - band * band * band) / (3.0 * inverseWidth);
	gas.coreIntegral = max(mix, 0.0);
	return gas;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	uint2 pixel = uint2(Rect.xy) + id;
	if (any(pixel >= uint2(Rect.zw)))
		return;
	float2 uv = (float2(pixel) + 0.5) * Viewport.xy;
	float4 position4 = mul(CameraViewProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), Depth.Load(int3(pixel, 0)), 1.0));
	float distance = length(position4.xyz) / max(abs(position4.w), 1e-7);
	float3 ray = normalize(position4.xyz) * (position4.w < 0.0 ? -1.0 : 1.0);

	float2 bend = PlumeDirection();
	// Shear into a capped ellipsoid and solve the closest approach in
	// unit-sphere space. Over the flame, h² differs from h - 1/8 by
	// less than 0.16, so include the extra deflection in each radius.
	float3 localRay = float3(ray.xy - bend * ray.z, ray.z);
	float3 o = OriginRadius.xyz;
	o.xy -= bend * (o.z + 0.125 * Dimensions.x);
	float2 halfWidth = OriginRadius.w * 1.125 + abs(bend) * Dimensions.x * 0.16;
	float3 inv = float3(rcp(halfWidth), 0.96 / Dimensions.x);
	float3 d = localRay * inv;
	float3 c = (o + float3(0.0, 0.0, 0.35 * Dimensions.x)) * inv;
	float invD = rcp(dot(d, d));
	float tCenter = dot(c, d) * invD;
	float3 nearOffset = c - d * tCenter;
	float rem = 1.0 - dot(nearOffset, nearOffset);
	float halfDist = sqrt(max(0.0, rem * invD));
	float invZ = (ray.z >= 0.0 ? 1.0 : -1.0) / max(abs(ray.z), 1e-7);
	float2 caps = (o.z + float2(0.0, 1.02 * Dimensions.x)) * invZ;
	float begin = max(max(tCenter - halfDist, min(caps.x, caps.y)), 0.0);
	float end = min(min(tCenter + halfDist, max(caps.x, caps.y)), distance);
	if (!(end > begin))
		return;

	float seed = Dimensions.w * 62.0;
	float time = Dimensions.z * (0.92 + 0.16 * Dimensions.w) + seed;

	// Anchor the sample planes to the fire. A log or railing clips the
	// last segment without re-spacing all samples in front of it.
	// At most 40 full segments and two partial segments are needed.
	float samplesPerRadius = clamp(Viewport.w * 0.038, 4.0, 10.0);
	float ds = max(OriginRadius.w / samplesPerRadius, (end - begin) / 40.0);
	float axis = dot(OriginRadius.xyz + float3(0.0, 0.0, 0.45 * Dimensions.x), ray);
	float first = begin + (1.0 - frac((begin - axis) / ds)) * ds;
	float last = begin;
	float3 result = 0.0;
	SampleGas prev = Radiance(ray * begin - OriginRadius.xyz, bend, time, seed);
	[loop] for (uint i = 0; i < 42 && last < end; ++i)
	{
		float t = min(first + float(i) * ds, end);
		float3 p = ray * t - OriginRadius.xyz;
		SampleGas gas = Radiance(p, bend, time, seed);
		float diff = max(abs(gas.mixture - prev.mixture), 1e-6);
		float sheet = abs(gas.edgeIntegral - prev.edgeIntegral) / diff;
		float core = abs(gas.coreIntegral - prev.coreIntegral) / diff;
		result += (gas.color + prev.color) * (t - last) * (1.51 * sheet + 0.042 * core);
		last = t;
		prev = gas;
	}
	result *= 2.04 * Viewport.z / OriginRadius.w;
	if (any(result > 0.00001)) {
		float4 scene = Main[pixel];
		Main[pixel] = float4(scene.rgb + min(result, 128.0), scene.a);
	}
}
