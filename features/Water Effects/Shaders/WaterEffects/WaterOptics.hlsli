#ifndef __WATER_OPTICS_HLSLI__
#define __WATER_OPTICS_HLSLI__

// Included by Water.hlsl after the surface textures and WaterCaustics.hlsli.
namespace WaterEffects
{
	bool OutdoorSurface(uint feature)
	{
		const uint flags = WaterSWEParams[0].flags;
		return (flags & (feature | SWE_FLAG_IN_INTERIOR)) == feature &&
		       !(Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior) &&
		       !SharedData::enbSettings.EnableWater;
	}

#if defined(FLOWMAP)
	// The time term in GetFlowmapNormal advances along texture X. Invert its
	// rotation in the grid's UV space, before mixing adjacent cells. The
	// position-dependent flowVector is a texture coordinate, not a velocity.
	float3 Current(float4 flow)
	{
		float2 axis = (flow.xy * 2.0 - 1.0) * float2(1.0, -1.0);
		return float3(axis * flow.w, flow.w);
	}

	float3 ApplyCurrent(float3 normal, float3 current, float2 grid, float2 dx, float2 dy, float distanceToEye)
	{
		float speed = saturate(length(current.xy));
		float weight = smoothstep(0.04, 0.35, speed) * (1.0 - smoothstep(1200.0, 3600.0, distanceToEye));
		[branch] if (weight > 0.0)
		{
			// Overlap two short advected phases. Each phase resets at zero
			// weight. Gradients of the undistorted grid keep mip levels stable.
			float2 phase = frac(SharedData::Timer * 1.25 + float2(0.0, 0.5));
			float fade = smoothstep(0.0, 0.5, abs(phase.x - 0.5));
			float2 drift = (0.55 + 0.80 * current.z) * current.xy;
			float2 uv = grid * 2.0;
			float2 n0 = FlowMapNormalsTex.SampleGrad(FlowMapNormalsSampler, uv - (phase.x - 0.5) * drift, dx * 2.0, dy * 2.0).xy;
			float2 n1 = FlowMapNormalsTex.SampleGrad(FlowMapNormalsSampler, uv + float2(0.23, 0.69) - (phase.y - 0.5) * drift, dx * 2.0, dy * 2.0).xy;
			float2 detail = (lerp(n0, n1, fade) - 0.5) * rsqrt(1.0 - 2.0 * fade * (1.0 - fade));
			// Broader swells carry smaller ripples, before wakes and rain.
			float2 slope = normal.xy * 0.59 + detail * (0.12 + 0.13 * speed);
			normal = normalize(float3(lerp(normal.xy, slope, weight), max(normal.z, 0.15)));
		}
		return normal;
	}
#endif

	static const float AirToWater = 1.0 / 1.33468;

	float3 TransmittedRay(float3 incident, float3 normal)
	{
		// Limit slopes at grazing angles so a perturbed normal cannot
		// send a transmitted ray back above the surface.
		float3 n = normalize(float3(normal.xy, max(normal.z, 0.50)));
		return refract(incident, n, AirToWater);
	}

	float2 BedUV(float2 source, float3 transmitted, float surfaceZ, float thickness)
	{
		// Limit the travel of the ray before projection. Clamping each
		// projected axis separately flattens ripples into horizontal bands
		// when the bed drops away at a grazing angle.
		float rayLength = min(thickness / max(-transmitted.z, 0.45), 256.0);
		float reach = max(0.01, 0.083 * surfaceZ);
		rayLength *= reach * rsqrt(reach * reach + rayLength * rayLength);
		float4 delta = mul(FrameBuffer::CameraViewProj, float4(transmitted * rayLength, 0.0));
		float2 shift = (delta.xy * float2(0.5, -0.5) + (0.5 - source) * delta.w) / max(surfaceZ + delta.w, 0.01);
		// Fade at viewport borders where off-screen geometry is missing.
		// Stay within a third of the distance to the nearest edge.
		float2 edge = max(min(source, 1.0 - source), 1e-6);
		return source + shift * edge * rsqrt(edge * edge + 9.0 * shift * shift);
	}

	float3 ThroughWater(float3 bed, float3 body, float thickness, float rayCosine)
	{
		// WaterClarity is the green attenuation length in metres. These
		// relative coefficients describe a clear, cool river. Absorption
		// is applied to transmitted light only, in linear working space.
		float pathM = thickness * GAME_UNIT_TO_M / max(rayCosine, 0.45);
		float3 transmission = exp2(-1.442695 * float3(1.60, 1.0, 0.97) * (pathM / max(WaterSWEParams[0].waterClarity, 0.5)));
		float3 scatter = ColorManagement::SceneToLinear(body);
		float3 transmitted = ColorManagement::SceneToLinear(bed);
		return ColorManagement::LinearToScene(lerp(scatter, transmitted, transmission));
	}
}

#endif
