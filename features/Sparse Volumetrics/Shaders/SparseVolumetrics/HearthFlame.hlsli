Texture3D<float4> Lattice : register(t1);
Texture3D<float4> Velocity : register(t2);
SamplerState LinearWrap : register(s0);

// RS accumulates linear radiance. An Effects 11 preset expects the
// encoded color of a fire sprite before applying its FIRE curve.
float3 ApplyFireProfile(float3 radiance)
{
	[branch] if (FireProfile.y > 0.0) {
		float3 light = max(radiance, 0.0);
		float3 encoded = lerp(12.92 * light, 1.055 * pow(light, 1.0 / 2.4) - 0.055, step(0.0031308, light));
		radiance = pow(max(encoded, 0.0), FireProfile.y) * FireProfile.x;
	}
	return radiance;
}

float4 Noise(float3 cell)
{
	return Lattice.SampleLevel(LinearWrap, (cell + 0.5) * (1.0 / 64.0), 0) * 2.0 - 1.0;
}

float2 PlumeDirection(float4 windData, float4 fieldUV)
{
	float2 wind = windData.xy;
	if (fieldUV.w > 0.5 && all(fieldUV.xyz > 0.0) && all(fieldUV.xyz < 1.0))
		wind = Velocity.SampleLevel(LinearWrap, clamp(fieldUV.xyz, 0.016, 0.984), 0).xy * windData.w;
	wind *= windData.z;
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

#ifdef TORCH_FLAME
// The origin is six units below TorchFire for an eight-unit sampling radius.
static const float WickCenter = 0.75;

// First person has no readable scene depth. Fade the end of the march
// toward the front of the cloth so the far side cannot light up the wick
// whenever a wisp crosses in front of it. Hardware depth still tests the
// first luminous sample. The ellipsoid is only an occluder.
float ClipToWick(float3 ray, float4 originRadius, float3 axis, float end)
{
	float3 center = originRadius.xyz + float3(0.0, 0.0, WickCenter * originRadius.w);
	float3 d = ray - 0.5 * axis * dot(ray, axis);
	float3 c = center - 0.5 * axis * dot(center, axis);
	float invD = rcp(dot(d, d));
	float t = dot(d, c) * invD;
	float3 offset = c - t * d;
	float r = originRadius.w * 0.47;
	float chord = r * r - dot(offset, offset);
	float limit = t - sqrt(max(0.0, chord * invD));
	return lerp(end, min(end, limit), smoothstep(0.0, 0.40, chord / (r * r)));
}
#endif

SampleGas Radiance(float3 p, float2 bend, float time, float seed, float radius, float height, float kind, float3 wickAxis)
{
	float h = p.z / height;
	// Keep small tongues and cooler gaps between them even on a large bed.
	float broad = smoothstep(30.0, 55.0, radius);
	float frequency = 1.0 + broad * 0.72;
	float2 q = (p.xy - h * h * height * bend) / radius;
	float2 fuel = q;
	float3 flow = float3(q * 1.45 * frequency, h * (4.1 + 2.0 * broad) - time * 4.9) + float3(seed, seed * 0.43, seed);
	float4 roll = Noise(flow);
	q += roll.xy * (0.075 + 0.47 * h);
	float2 spun = float2(0.8 * q.x - 0.6 * q.y, 0.6 * q.x + 0.8 * q.y);
	float4 fold = Noise(float3(spun * (3.4 + 1.8 * broad), h * (8.7 + 3.1 * broad) - time * 11.2) + roll.zxy * 0.53 + seed);
	q += fold.xy * (0.11 + h * 0.26);
	float4 small = Noise(float3(q * 8.5, h * 20.0 - time * 25.0) + fold.wyz * 0.72 + seed);
	q += small.xy * (0.075 + 0.073 * h);
	float4 wrinkle = Noise(float3(q * 21.0, h * 37.0 - time * 40.0) + small.zwy * 0.55 + seed);

	q += wrinkle.xy * (0.015 + 0.045 * h);
	float mix, base;
#ifdef TORCH_FLAME
	// Feed a rising sheet from the exposed cloth. As the torch tips over,
	// the source widens along the shaft and lifts off its upper side.
	float tilt = dot(wickAxis.xy, wickAxis.xy);
	float2 slope = wickAxis.xy * wickAxis.z;
	float lift = smoothstep(0.23, 0.74, h);
	float2 plume = lerp(fuel, q, 0.68 + 0.32 * lift);
	plume -= slope * clamp(p.z / radius - WickCenter, -0.45, 0.70);
	plume -= wickAxis.xy * dot(plume, wickAxis.xy) * (0.43 * (1.0 - lift));
	float torn = 0.43 * roll.z + 0.46 * fold.w + 0.24 * small.z + 0.14 * wrinkle.x;
	mix = 1.24 - 2.65 * length(plume) - 2.05 * max(h - 0.31, 0.0) + (0.72 + 0.35 * lift) * torn;
	float feed = h - 0.10 * tilt - 0.19 * dot(fuel, slope);
	base = smoothstep(0.06, 0.34, feed + 0.12 * fold.z + 0.05 * small.y) * smoothstep(0.0, 0.11, h);
#else
	[branch] if (kind > 1.5) {
		// Broken sheets lick the sides of a stacked giant fire. Only
		// isolated tips reach above the wood, at about 0.79 heights.
		float2 pile = lerp(fuel, q, 0.38 + 0.48 * h);
		float shell = length(pile) - max(0.08, 0.93 - 0.91 * h);
		float gaps = 0.54 * roll.z + 0.56 * fold.w + 0.32 * small.z + 0.17 * wrinkle.x;
		mix = 0.47 - 0.78 * h - 31.0 * shell * shell + gaps;
		base = smoothstep(0.0, 0.16, h + 0.055 * fold.w + 0.035 * small.y);
	} else {
		// Distinct gas streams rise through the gaps between pieces of fuel.
		// They entrain one another as they climb, leaving air at the rim.
		float spread = 1.02 - 0.46 * h;
		float2 a = q - float2(0.52, 0.16) * spread;
		float2 b = q - float2(-0.18, 0.54) * spread;
		float2 c = q - float2(-0.57, -0.13) * spread;
		float2 d = q - float2(0.08, -0.66) * spread;
		float4 dist = float4(dot(a, a), dot(b, b), dot(c, c), dot(d, d));
		float4 arm = float4(0.75, 0.52, 0.67, 0.48) + roll.zwxy * 0.45 + 0.095 * fold - dist * (12.5 + broad * 4.2);
		float body = max(max(arm.x, arm.y), max(arm.z, arm.w));
		float center = 0.91 - 16.0 * dot(q, q) + 0.30 * roll.x + 0.18 * fold.x;
		mix = max(center, body) - 1.30 * h + 0.24 * fold.z + 0.175 * small.z + 0.14 * wrinkle.x;
		mix += broad * (0.34 * fold.w - 0.12);
		base = smoothstep(0.01, 0.18, h + 0.085 * fold.w + 0.045 * small.y);
		[branch] if (kind > 0.5) {
			// The lighthouse beacon keeps its tall, continuous crown.
			float r = length(q);
			float shell = r - max(0.09, 0.81 - 1.11 * h);
			float torn = 0.46 * roll.z + 0.45 * fold.w + 0.28 * small.z + 0.16 * wrinkle.x;
			mix = max(mix, 0.79 - 1.05 * h - 21.0 * shell * shell + torn);
			base = smoothstep(0.0, 0.1, h + 0.041 * fold.w + 0.027 * small.y);
		}
	}
#endif
	float heat = saturate(0.75 - 0.76 * h + 0.36 * roll.z + 0.19 * small.x);
	float3 flame = float3(1.0, 0.091 + 0.54 * heat, 0.006 + 0.194 * heat * heat);

#ifdef TORCH_FLAME
	const float blue = 0.0;
#else
	float blue = 1.0 - smoothstep(0.02, 0.22, h);
#endif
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

// Both fixed fires and moving torches use the same world-space field,
// sheet integral, time and radiometric scale. The caller supplies the
// scene intersection and the current camera ray.
float3 IntegrateFlame(float3 ray, float distance, float2 bend, float4 originRadius, float4 dimensions, float2 exposure, float3 wickAxis, out float front)
{
	front = distance;
	// The logs shelter the lower part of the giant fire. Use the same
	// deflection for the intersection bounds and the field inside them.
	if (dimensions.y > 1.5)
		bend *= 0.52;
	// Shear into a capped ellipsoid and solve the closest approach in
	// unit-sphere space. Over the flame, h² differs from h - 1/8 by
	// less than 0.16, so include the extra deflection in each radius.
	float3 localRay = float3(ray.xy - bend * ray.z, ray.z);
	float3 o = originRadius.xyz;
	o.xy -= bend * (o.z + 0.125 * dimensions.x);
	float2 halfWidth = originRadius.w * 1.125 + abs(bend) * dimensions.x * 0.16;
	float3 inv = float3(rcp(halfWidth), 0.96 / dimensions.x);
	float3 d = localRay * inv;
	float3 c = (o + float3(0.0, 0.0, 0.35 * dimensions.x)) * inv;
	float invD = rcp(dot(d, d));
	float tCenter = dot(c, d) * invD;
	float3 nearOffset = c - d * tCenter;
	float rem = 1.0 - dot(nearOffset, nearOffset);
	float halfDist = sqrt(max(0.0, rem * invD));
	float invZ = (ray.z >= 0.0 ? 1.0 : -1.0) / max(abs(ray.z), 1e-7);
	float2 caps = (o.z + float2(0.0, 1.02 * dimensions.x)) * invZ;
	float begin = max(max(tCenter - halfDist, min(caps.x, caps.y)), 0.0);
	float end = min(min(tCenter + halfDist, max(caps.x, caps.y)), distance);
#ifdef TORCH_FLAME
	[branch] if (Frame.w < 0.5)
		end = ClipToWick(ray, originRadius, wickAxis, end);
#endif
	if (!(end > begin))
		return 0.0;

	float seed = dimensions.w * 62.0;
	float time = dimensions.z * (0.92 + 0.16 * dimensions.w) + seed;

	// Anchor the sample planes to the fire. A log or railing clips the
	// last segment without re-spacing all samples in front of it.
	// At most 40 full segments and two partial segments are needed.
	float samplesPerRadius = clamp(exposure.y * 0.038, 4.0, 10.0);
	float ds = max(originRadius.w / samplesPerRadius, (end - begin) / 40.0);
	float axis = dot(originRadius.xyz + float3(0.0, 0.0, 0.45 * dimensions.x), ray);
	float first = begin + (1.0 - frac((begin - axis) / ds)) * ds;
	float last = begin;
	float3 result = 0.0;
	SampleGas prev = Radiance(ray * begin - originRadius.xyz, bend, time, seed, originRadius.w, dimensions.x, dimensions.y, wickAxis);
	[loop] for (uint i = 0; i < 42 && last < end; ++i)
	{
		float t = min(first + float(i) * ds, end);
		float3 p = ray * t - originRadius.xyz;
		SampleGas gas = Radiance(p, bend, time, seed, originRadius.w, dimensions.x, dimensions.y, wickAxis);
		float diff = max(abs(gas.mixture - prev.mixture), 1e-6);
		float sheet = abs(gas.edgeIntegral - prev.edgeIntegral) / diff;
		float core = abs(gas.coreIntegral - prev.coreIntegral) / diff;
		float3 contribution = (gas.color + prev.color) * (t - last) * (1.51 * sheet + 0.042 * core);
		result += contribution;
		front = contribution.r > originRadius.w * 0.001 ? min(front, 0.5 * (last + t)) : front;
		last = t;
		prev = gas;
	}
	result *= 2.04 * exposure.x / originRadius.w;
	return result;
}
