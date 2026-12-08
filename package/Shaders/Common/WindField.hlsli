#ifndef __WIND_FIELD_HLSLI__
#define __WIND_FIELD_HLSLI__

// Unified 3D curl-noise wind field volume shared by TreeWind, RunGrass, Particle, and future world physics passes.
// Volume layout: Texture3D<float4> (R16G16B16A16_FLOAT) where:
//   .xyz = 3D local wind velocity vector (m/s, Skyrim world-space axes: +X east, +Y north, +Z up)
//   .w   = local gust / turbulence intensity scalar in [0, 1+]
namespace WindField
{
#if defined(VSHADER)
	// Mirrors TreeWind::WindFieldCBData in src/Features/TreeWind/WindFieldVolume.h.
	cbuffer WindFieldCB : register(b11)
	{
		float4 OriginAndStrength;    // xyz: snapped world-space min corner, w: overall field strength
		float4 InvExtentAndEnabled;  // xyz: 1.0 / volumeWorldExtent, w: 1.0 when active
		float4 GlobalWind;           // xyz: live global wind velocity (m/s), w: global gust baseline [0, 1+]
		float4 ConsumerScales;       // x: grassWindScale, y: particleWindScale, z: treeFieldWeight, w: time (sec)
		float4 PrevTimeAndParams;    // x: prevTime (sec), y: storminess [0, 1], z: inInterior (0/1), w: impulseStrength
	};

	Texture3D<float4> WindFieldTex : register(t121);
	SamplerState WindFieldSampler : register(s15);

	bool IsActive()
	{
		return InvExtentAndEnabled.w > 0.5;
	}
#endif

	// Samples the camera-snapped 3D wind volume at an absolute world-space position and blends smoothly
	// to fallbackWind across a 12% border margin so distant geometry outside the volume has zero seam.
	float4 SampleWindVolume(
		Texture3D<float4> windTex,
		SamplerState linearClamp,
		float3 worldPos,
		float3 originWS,
		float3 invExtent,
		float4 fallbackWind)
	{
		float3 uvw = (worldPos - originWS) * invExtent;
		float3 edge = min(uvw, 1.0 - uvw);
		float minEdge = min(edge.x, min(edge.y, edge.z));
		[branch] if (minEdge <= 0.0)
		{
			return fallbackWind;
		}
		float4 sampled = windTex.SampleLevel(linearClamp, uvw, 0.0);
		float blend = smoothstep(0.0, 0.12, minEdge);
		return lerp(fallbackWind, sampled, blend);
	}

#if defined(VSHADER)
	float4 Sample(float3 worldPos)
	{
		return SampleWindVolume(
			WindFieldTex,
			WindFieldSampler,
			worldPos,
			OriginAndStrength.xyz,
			InvExtentAndEnabled.xyz,
			GlobalWind);
	}
#endif

	// Computes 3D grass blade displacement from a sampled wind vector (m/s) + gust scalar.
	// Uses quadratic blade stiffness (roots anchored) and soft exponential saturation so
	// travelling synoptic gusts and shout/dragon blasts bend blades naturally without tearing.
	float3 ComputeGrassDisplacement(
		float4 windSample,
		float3 worldPos,
		float bladeWeight,
		float time,
		float grassScale)
	{
		float flex = saturate(bladeWeight);
		flex *= flex;
		if (flex <= 1e-4 || grassScale <= 1e-4)
			return 0.0.xxx;

		float2 velXY = windSample.xy;
		float speed = length(velXY);
		float2 windDir = speed > 1e-4 ? (velXY / speed) : float2(1.0, 0.0);
		float2 windPerp = float2(-windDir.y, windDir.x);

		// Per-clump flutter excited by local speed and gust turbulence
		float spatialSeed = dot(worldPos.xy, float2(0.053, 0.041));
		float flutterFreq = 3.2 + min(speed, 24.0) * 0.28;
		float flutterMain = sin(time * flutterFreq + spatialSeed);
		float flutterCross = sin(time * (flutterFreq * 1.37) + spatialSeed * 1.73 + 1.1);

		float gust = max(windSample.w, 0.0);
		float2 rawHorizontal =
			velXY * (0.95 + 0.35 * gust + 0.18 * flutterMain) +
			windPerp * (flutterCross * (0.35 + 0.45 * gust) * min(speed * 0.35 + 0.5, 6.0));
		rawHorizontal *= grassScale * flex;

		// Soft saturation prevents extreme shout/dragon impulses from over-stretching triangles
		float maxBend = 34.0 * max(grassScale, 0.25) * flex;
		float rawMag = length(rawHorizontal);
		float clampedMag = rawMag > 1e-4 ? maxBend * (1.0 - exp(-rawMag / max(maxBend, 1e-3))) : 0.0;
		float2 dispXY = rawMag > 1e-4 ? rawHorizontal * (clampedMag / rawMag) : 0.0.xx;

		// Preserve approximate blade arc length by dipping downward as the blade bends,
		// plus respond directly to vertical downwash (e.g., dragon wingbeats).
		float droopZ = -min(clampedMag * 0.28, 12.0 * flex);
		float verticalWindZ = clamp(windSample.z * 0.45 * grassScale, -10.0, 4.0) * flex;

		return float3(dispXY, droopZ + verticalWindZ);
	}

	// Computes bounded 3D particle advection offset from local wind velocity + curl turbulence.
	// Distance-faded near the camera so first-person spells and close particles never clip or jitter.
	float3 ComputeParticleAdvection(
		float4 windSample,
		float3 worldPos,
		float3 eyeRelPos,
		float ageFactor,
		float time,
		float particleScale,
		float maxOffset)
	{
		if (ageFactor <= 1e-4 || particleScale <= 1e-4 || maxOffset <= 1e-4)
			return 0.0.xxx;

		float camDist = length(eyeRelPos);
		float distWeight = smoothstep(32.0, 140.0, camDist) * smoothstep(4600.0, 1400.0, camDist);
		if (distWeight <= 1e-4)
			return 0.0.xxx;

		float gust = saturate(windSample.w);
		float3 flutter = float3(
			sin(time * 2.3 + worldPos.z * 0.037 + worldPos.x * 0.019),
			cos(time * 1.9 + worldPos.z * 0.031 - worldPos.y * 0.017),
			0.35 * sin(time * 2.7 + dot(worldPos.xy, float2(0.023, 0.019))));
		flutter *= (0.45 + 1.15 * gust);

		float3 raw = (windSample.xyz * 2.5 + flutter) * (ageFactor * particleScale * distWeight);
		float mag = length(raw);
		float clampedMag = mag > 1e-4 ? maxOffset * (1.0 - exp(-mag / maxOffset)) : 0.0;
		return mag > 1e-4 ? raw * (clampedMag / mag) : 0.0.xxx;
	}
}

#endif  // __WIND_FIELD_HLSLI__
