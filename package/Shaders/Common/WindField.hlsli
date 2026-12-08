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
		float4 OriginAndStrength;        // xyz: snapped world-space min corner, w: overall field strength
		float4 InvExtentAndEnabled;      // xyz: 1.0 / volumeWorldExtent, w: 1.0 when active
		float4 GlobalWind;               // xyz: live global wind velocity (m/s), w: global gust baseline [0, 1+]
		float4 ConsumerScales;           // x: grassWindScale, y: particleWindScale, z: treeFieldWeight, w: time (sec)
		float4 PrevTimeAndParams;        // x: prevTime (sec), y: storminess [0, 1], z: inInterior (0/1), w: impulseStrength
		float4 GrassWaveParams;          // x: primaryWavePhase (rad), y: waveDir.x, z: waveDir.y, w: secondaryWavePhase (rad)
		float4 PrevOriginAndStrength;    // xyz: prev snapped world-space min corner, w: prev overall field strength
		float4 PrevInvExtentAndEnabled;  // xyz: prev 1.0 / volumeWorldExtent, w: 1.0 when active on previous frame
		float4 PrevGlobalWind;           // xyz: prev global wind velocity (m/s), w: prev global gust baseline
		float4 PrevGrassWaveParams;      // x: prev primaryWavePhase (rad), y: prev waveDir.x, z: prev waveDir.y, w: prev secondaryWavePhase (rad)
		float4 PrevConsumerParams;       // x: prev grassWindScale, y: prev inInterior (0/1), z: unused, w: unused
	};

	Texture3D<float4> WindFieldTex : register(t121);
	Texture3D<float4> PrevWindFieldTex : register(t123);
	SamplerState WindFieldSampler : register(s15);

	bool IsActive()
	{
		return InvExtentAndEnabled.w > 0.5;
	}

	bool WasPreviousActive()
	{
		return PrevInvExtentAndEnabled.w > 0.5;
	}
#endif

	// Samples the camera-snapped 3D wind volume at an absolute world-space position and blends smoothly
	// to fallbackWind across a 12% border margin so distant geometry outside the volume has zero seam.
	// Uses precise math throughout so RENDER_DEPTH and color passes sample bit-identically.
	float4 SampleWindVolume(
		Texture3D<float4> windTex,
		SamplerState linearClamp,
		float3 worldPos,
		float3 originWS,
		float3 invExtent,
		float4 fallbackWind)
	{
		precise float3 uvw = (worldPos - originWS) * invExtent;
		precise float3 edge = min(uvw, 1.0 - uvw);
		precise float minEdge = min(edge.x, min(edge.y, edge.z));
		precise float4 result = fallbackWind;
		[branch] if (minEdge > 0.0)
		{
			precise float4 sampled = windTex.SampleLevel(linearClamp, uvw, 0.0);
			sampled = all(isfinite(sampled)) ? sampled : fallbackWind;
			precise float blend = smoothstep(0.0, 0.12, minEdge);
			result = lerp(fallbackWind, sampled, blend);
		}
		return result;
	}

#if defined(VSHADER)
	float4 Sample(float3 worldPos)
	{
		precise float4 result = SampleWindVolume(
			WindFieldTex,
			WindFieldSampler,
			worldPos,
			OriginAndStrength.xyz,
			InvExtentAndEnabled.xyz,
			GlobalWind);
		return result;
	}

	// Samples last frame's unmodified 3D wind volume with last frame's snapped origin and global fallback
	// so grass motion vectors match previous-frame vertex positions exactly for TAA/FSR/DLSS/FrameGen.
	float4 SamplePrevious(float3 worldPos)
	{
		float4 result = SampleWindVolume(
			PrevWindFieldTex,
			WindFieldSampler,
			worldPos,
			PrevOriginAndStrength.xyz,
			PrevInvExtentAndEnabled.xyz,
			PrevGlobalWind);
		return result;
	}
#endif

	// Computes smooth, flowing 3D grass blade displacement from a sampled wind vector (m/s) + gust scalar,
	// evaluated at the static clump root position so every vertex of a clump bends cohesively without
	// intra-clump tearing or high-frequency buzzing. Uses CPU-integrated continuous wave phases so
	// frequency never drifts or explodes with uptime. All arithmetic is marked precise so RENDER_DEPTH
	// and color passes produce bit-identical SV_POSITION for DepthFunc = EQUAL Early-Z.
	float3 ComputeGrassDisplacement(
		float4 windSample,
		float3 clumpWorldPos,
		float bladeWeight,
		float4 grassWaveParams,
		float grassScale)
	{
		precise float flex = saturate(bladeWeight);
		flex *= flex;
		if (flex <= 1e-4 || grassScale <= 1e-4 || !all(isfinite(windSample)))
			return 0.0.xxx;

		precise float2 velXY = windSample.xy;
		precise float speed = length(velXY);
		if (speed <= 1e-4 && abs(windSample.z) <= 1e-4)
			return 0.0.xxx;

		precise float safeSpeed = max(speed, 1e-4);
		precise float2 localDir = velXY / safeSpeed;
		precise float2 localPerp = float2(-localDir.y, localDir.x);

		// Coherent rolling wind waves travelling smoothly downstream along the smoothed wind direction.
		// Angled cross-wave (~32 deg off main wind) must match CPU lever-arm constants in WindFieldVolume.cpp.
		precise float2 waveDir = grassWaveParams.yz;
		precise float2 wavePerp = float2(-waveDir.y, waveDir.x);
		precise float2 crossDir = waveDir * 0.8480481 + wavePerp * 0.52991926;

		precise float alongMain = dot(clumpWorldPos.xy, waveDir);
		precise float alongCross = dot(clumpWorldPos.xy, crossDir);
		precise float phaseMain = alongMain * 0.0146 - grassWaveParams.x;
		precise float phaseCross = alongCross * 0.0085 - grassWaveParams.w;
		precise float waveMain = sin(phaseMain);
		precise float waveCross = sin(phaseCross);

		precise float gust = max(windSample.w, 0.0);
		precise float clampedGust = min(gust, 2.0);
		// Attenuate rolling wave modulation during strong shout/blast impulses (>10 m/s) so blades bend cleanly with the blast
		precise float impulseCalm = 1.0 - smoothstep(10.0, 24.0, speed);
		precise float waveBlend = 0.65 * waveMain + 0.35 * waveCross;

		// Smooth calm-weather response: calm air stays serene and gentle without buzzing or cross-shake
		precise float windResponse = smoothstep(0.0, 1.8, speed);
		precise float alongMod = 0.68 + 0.14 * clampedGust + (0.32 * impulseCalm) * waveBlend;
		precise float alongGain = 1.15 * lerp(0.55, 1.0, windResponse);

		// Gentle lateral billow strictly proportional to local wind speed (zero in calm air)
		precise float lateralAmp = speed * (0.14 + 0.08 * clampedGust) * windResponse * impulseCalm;
		precise float lateralOffset = waveCross * lateralAmp;

		precise float horizScale = grassScale * flex;
		precise float2 rawHorizontal = (velXY * (alongGain * alongMod) + localPerp * lateralOffset) * horizScale;

		// Soft saturation prevents extreme shout/dragon impulses from over-stretching triangles
		precise float maxBend = 32.0 * max(grassScale, 0.25) * flex;
		precise float rawMag = length(rawHorizontal);
		precise float safeMaxBend = max(maxBend, 1e-3);
		precise float clampedMag = rawMag > 1e-4 ? maxBend * (1.0 - exp(-rawMag / safeMaxBend)) : 0.0;
		precise float2 dispXY = rawMag > 1e-4 ? rawHorizontal * (clampedMag / rawMag) : 0.0.xx;

		// Preserve approximate blade arc length by dipping downward as the blade bends,
		// plus respond directly to vertical downwash (e.g., dragon wingbeats).
		precise float droopZ = -min(clampedMag * 0.30, 12.0 * flex);
		precise float verticalWindZ = clamp(windSample.z * 0.45 * grassScale, -10.0, 4.0) * flex;

		precise float3 disp = float3(dispXY, droopZ + verticalWindZ);
		return all(isfinite(disp)) ? disp : 0.0.xxx;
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
