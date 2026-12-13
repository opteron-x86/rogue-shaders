#ifndef MILLIMETER_DIFFUSION_HLSLI
#define MILLIMETER_DIFFUSION_HLSLI

// The diffuse extraction pass already removed albedo. Integrate irradiance
// here, before the deferred composite adds specular reflections.
namespace MillimeterDiffusion
{
	static const float MMPerUnit = 10.0 * GAME_UNIT_TO_CM;

	// Christensen and Burley's normalized radial distribution. The mass
	// outside radius r is (3t + t^3) / 4, with t = exp(-r / (3d)).
	float3 Tail(float3 t)
	{
		return 0.25 * t * (3.0 + t * t);
	}

	// Invert the *remaining* probability directly. Rationalizing the
	// difference of cube roots avoids cancellation for distant samples.
	// See https://zero-radiance.github.io/post/sampling-diffusion/
	float InverseTail(float mass)
	{
		float u = 2.0 * mass;
		float a2 = pow(u + sqrt(1.0 + u * u), 2.0 / 3.0);
		return min(1.0, 4.0 * mass / (1.0 + a2 + rcp(a2)));
	}

	float2 PixelsPerMM(float depth)
	{
		float2 projection = abs(float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]));
		float2 pixels = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		return (0.5 / MMPerUnit) * projection * pixels / depth;
	}

	float4 Filter(uint2 pixel, float amount, bool human, float4 original)
	{
		float depth = SharedData::GetScreenDepth(DepthTexture[pixel].x);
		if (!(depth > 0.0))
			return original;

		float3 albedo = SSSDecodeAlbedo(AlbedoTexture[pixel].rgb);
		float4 profile = human ? MeanFreePathHuman : MeanFreePathBase;
		float3 path = saturate(Color::LinearSRGBToWorking(saturate(profile.xyz))) * (profile.w * amount);
		float3 d = max(path / GetScalingFactor(saturate(albedo)), 1e-5);
		float spread = max(max(d.r, d.g), d.b);

		// Integrate the center pixel analytically as an equal-area disk.
		// Skip distant or thinly masked surfaces with negligible tails.
		float2 scale = PixelsPerMM(depth);
		float centerRadius = rsqrt(max(Math::PI * scale.x * scale.y, 1e-12));
		float3 invD = rcp(d);
		float3 tail = Tail(exp((-centerRadius / 3.0) * invD));
		float remaining = max(max(tail.r, tail.g), tail.b);
		if (remaining < 0.002)
			return original;

		float3 center = ColorTexture[pixel].rgb;
		float3 normal = GBuffer::DecodeNormal(NormalTexture[pixel].xy);
		float3 weights = (1.0 - tail) * amount;
		float3 total = center * weights;

		// Opposite taps cancel the first-order lighting gradient. Rotate
		// pairs by a golden angle on a half-circle, with a fixed phase per
		// pixel so still shots do not shimmer when temporal AA is off.
		float angle = Math::PI * Random::InterleavedGradientNoise(float2(pixel));
		float2 axis;
		sincos(angle, axis.y, axis.x);
		uint count = max(1u, BurleySamples);
		uint pairs = (count + 1u) / 2u;
		float massStep = remaining / float(count);

		[loop] for (uint i = 0; i < pairs; ++i)
		{
			uint taps = min(2u, count - i * 2u);
			float t = InverseTail((float(i * 2u) + 0.5 * taps) * massStep);
			float radius = -3.0 * spread * log(max(t, 1e-8));
			float invPDF = 4.0 * spread / max(t * (1.0 + t * t), 1e-8);
			int2 offset = int2(round(axis * radius * scale));
			axis = -0.36237489 * axis + 0.93203242 * float2(-axis.y, axis.x);

			[loop] for (uint j = 0; j < taps; ++j)
			{
				int2 coord = int2(pixel) + (j == 0 ? offset : -offset);
				// Only the dispatch rectangle was updated by extraction.
				if (any(coord < int2(DispatchOrigin)) || any(coord >= int2(DispatchEnd)))
					continue;

				float2 mask = MaskTexture[coord].xy;
				if (mask.x <= 0.0 || (mask.y > 0.0) != human)
					continue;

				float z = SharedData::GetScreenDepth(DepthTexture[coord].x);
				float dz = (z - depth) * MMPerUnit;
				if (!(z > 0.0) || abs(dz) > 18.0 * spread)
					continue;

				// The proposal is radial in the image plane. At a depth
				// step, evaluate the area profile at the longer 3D radius.
				float distanceMM = sqrt(radius * radius + dz * dz);
				float3 e = exp((-distanceMM / 3.0) * invD);
				float3 radialPDF = 0.25 * invD * e * (1.0 + e * e);
				float3 tapNormal = GBuffer::DecodeNormal(NormalTexture[coord].xy);
				float facing = saturate(dot(tapNormal, normal) * 0.75 + 0.25);
				float3 weight = radialPDF * (massStep * invPDF * radius / max(distanceMM, 1e-6) * facing * mask.x);
				total += ColorTexture[coord].rgb * weight;
				weights += weight;
			}
		}

		// With no accepted neighbors this resolves to the center, including
		// at silhouettes. Mask coverage appears once in each tap's weight.
		float3 filtered = total / max(weights, 1e-8);
		float3 lit = SSSApplyAlbedo(filtered, ColorManagement::SceneToLinear(original.rgb), albedo, SSS_SCATTER_MODE_POST);
		return float4(ColorManagement::LinearToScene(lit), original.a);
	}
}

#endif
