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
