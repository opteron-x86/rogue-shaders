// Unified 3D curl-noise + travelling synoptic gust + dynamic impulse wind field solver.
// Target: DX11 SM 5.0 compute shader (cross-vendor AMD RADV/VKD3D-Proton & NVIDIA/Windows).
// Dispatches 64x64x32 voxels in 8x8x8 thread groups (256 groups total, ~0.05 ms).

struct WindImpulse
{
	float4 PosAndRadius;    // xyz: world-space position, w: influence radius (world units)
	float4 DirAndStrength;  // xyz: unit direction (cone/wake/downwash), w: peak velocity (m/s)
	float4 Params;          // x: mode (0=radial blast, 1=directional cone/shout, 2=wake, 3=wingbeat downwash),
							// y: ageNorm [0,1], z: expanding ring radius (world units), w: coneCosHalfAngle / waveWidth
};

// Mirrors WindFieldVolume::UpdateCB in src/Features/TreeWind/WindFieldVolume.h.
cbuffer WindFieldUpdateCB : register(b0)
{
	float4 VolumeOriginAndTime;    // xyz: snapped world-space min corner, w: simulation time (sec)
	float4 VoxelSizeAndStrength;   // xyz: voxel world size, w: overall strength multiplier
	float4 BaseWindAndStorminess;  // xyz: base weather wind velocity (m/s), w: storminess [0, 1]
	float4 NoiseParams;            // x: curlTurbulence, y: travellingGustStrength, z: windActivity [0, 1], w: smoothedWindAngle (rad)
	float4 ImpulseAndFlags;        // x: impulseStrength, y: inInterior (0/1), z: activeImpulseCount (float/uint), w: debugSliceZ (-1=off)
	uint4 VolumeDims;              // xyz: 64, 64, 32, w: activeImpulseCount (uint)
	float4 CurlAdvectAndWarp;      // xyz: CPU-integrated curl advection offset (lattice units), w: CPU-integrated frontWarpPhase (rad)
	float4 GustPhasesAndDir;       // x: gustPhasePrimary (rad), y: gustPhaseSecondary (rad), z: smoothedWindDir.x, w: smoothedWindDir.y
};

StructuredBuffer<WindImpulse> Impulses : register(t0);
RWTexture3D<float4> WindFieldOut : register(u0);
RWTexture2D<float4> DebugSliceOut : register(u1);

// Precision-invariant integer hash (avoids sin() banding at large Skyrim world coordinates).
float Hash31(int3 p)
{
	uint3 q = asuint(p);
	uint h = q.x * 374761393u + q.y * 668265263u + q.z * 2147483647u;
	h = (h ^ (h >> 13u)) * 1274126177u;
	h ^= (h >> 16u);
	return float(h & 0x00FFFFFFu) * (1.0 / 16777216.0) * 2.0 - 1.0;
}

// C2-continuous quintic 3D value noise returning float4(value, dN/dx, dN/dy, dN/dz).
float4 Noise3DWithDeriv(float3 p)
{
	float3 fl = floor(p);
	int3 i = int3(fl);
	float3 f = p - fl;

	float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
	float3 du = 30.0 * f * f * (f * (f - 2.0) + 1.0);

	float v000 = Hash31(i + int3(0, 0, 0));
	float v100 = Hash31(i + int3(1, 0, 0));
	float v010 = Hash31(i + int3(0, 1, 0));
	float v110 = Hash31(i + int3(1, 1, 0));
	float v001 = Hash31(i + int3(0, 0, 1));
	float v101 = Hash31(i + int3(1, 0, 1));
	float v011 = Hash31(i + int3(0, 1, 1));
	float v111 = Hash31(i + int3(1, 1, 1));

	float k0 = v000;
	float k1 = v100 - v000;
	float k2 = v010 - v000;
	float k3 = v001 - v000;
	float k4 = v000 - v100 - v010 + v110;
	float k5 = v000 - v010 - v001 + v011;
	float k6 = v000 - v100 - v001 + v101;
	float k7 = -v000 + v100 + v010 - v110 + v001 - v101 - v011 + v111;

	float val = k0 + k1 * u.x + k2 * u.y + k3 * u.z +
	            k4 * u.x * u.y + k5 * u.y * u.z + k6 * u.z * u.x +
	            k7 * u.x * u.y * u.z;

	float3 grad = du * float3(
						   k1 + k4 * u.y + k6 * u.z + k7 * u.y * u.z,
						   k2 + k5 * u.z + k4 * u.x + k7 * u.z * u.x,
						   k3 + k6 * u.x + k5 * u.y + k7 * u.x * u.y);

	return float4(val, grad);
}

// Analytical divergence-free 3D curl of a 3-component scalar potential (div(curl(Psi)) == 0).
float3 CurlNoise3D(float3 p)
{
	float4 px = Noise3DWithDeriv(p);
	float4 py = Noise3DWithDeriv(p + float3(31.416, -47.853, 12.679));
	float4 pz = Noise3DWithDeriv(p + float3(-19.231, 73.119, -58.427));

	return float3(
		pz.z - py.w,  // dPsiZ/dy - dPsiY/dz
		px.w - pz.y,  // dPsiX/dz - dPsiZ/dx
		py.y - px.z   // dPsiY/dx - dPsiX/dy
	);
}

// Evaluates a single dynamic impulse contribution (velocity in m/s and gust boost).
void EvaluateImpulse(WindImpulse imp, float3 worldPos, float impulseScale, inout float3 velAccum, inout float gustAccum)
{
	float radius = max(imp.PosAndRadius.w, 1.0);
	float3 delta = worldPos - imp.PosAndRadius.xyz;
	float distSq = dot(delta, delta);
	if (distSq >= radius * radius)
		return;

	float dist = sqrt(distSq);
	float3 radialDir = dist > 1e-3 ? (delta / dist) : float3(0.0, 0.0, 1.0);
	float normDist = dist / radius;
	float radialFalloff = (1.0 - normDist);
	radialFalloff *= radialFalloff;

	float ageNorm = saturate(imp.Params.y);
	float lifeFade = (1.0 - ageNorm) * smoothstep(0.0, 0.08, ageNorm + 0.08);
	float strength = imp.DirAndStrength.w * impulseScale * lifeFade;
	int mode = (int)round(imp.Params.x);

	if (mode == 0) {
		// Radial shockwave / explosion blast: expanding shell ring + inner outward push
		float ringR = imp.Params.z;
		float ringWidth = max(imp.Params.w, 140.0);
		float ringDist = abs(dist - ringR);
		float shell = exp(-ringDist * ringDist / (ringWidth * ringWidth));
		float weight = max(shell, 0.35 * radialFalloff) * radialFalloff;
		velAccum += (radialDir + float3(0.0, 0.0, 0.25)) * (strength * weight);
		gustAccum += weight * min(abs(strength) * 0.06, 2.5);
	} else if (mode == 1) {
		// Directional cone / dragon shout wave front (e.g., Unrelenting Force)
		float3 dir = imp.DirAndStrength.xyz;
		float along = dot(delta, dir);
		if (along < -60.0)
			return;
		float3 perpVec = delta - dir * along;
		float perpDist = length(perpVec);
		float cosHalf = imp.Params.w;
		float tanHalf = sqrt(max(1.0 - cosHalf * cosHalf, 0.01)) / max(cosHalf, 0.15);
		float coneR = max(72.0, max(along, 0.0) * tanHalf + 72.0);
		float radialMask = saturate(1.0 - perpDist / coneR);
		radialMask *= radialMask;

		float waveFront = imp.Params.z;
		float waveDist = abs(along - waveFront);
		float frontWidth = max(radius * 0.28, 180.0);
		float frontPulse = exp(-waveDist * waveDist / (frontWidth * frontWidth));
		float wakeTail = (along >= 0.0 && along <= waveFront) ? saturate(1.0 - (waveFront - along) / max(radius * 0.7, 200.0)) * 0.55 : 0.0;
		float weight = max(frontPulse, wakeTail) * radialMask * radialFalloff;

		float3 outward = perpDist > 1e-3 ? (perpVec / perpDist) : float3(0.0, 0.0, 1.0);
		velAccum += (dir + outward * 0.35) * (strength * weight);
		gustAccum += weight * min(abs(strength) * 0.07, 3.0);
	} else if (mode == 2) {
		// Actor / mount movement wake: trailing draft + gentle lateral parting
		float3 moveDir = imp.DirAndStrength.xyz;
		float3 perpVec = delta - moveDir * dot(delta, moveDir);
		float perpDist = length(perpVec);
		float3 parting = perpDist > 1e-3 ? (perpVec / perpDist) : float3(0.0, 0.0, 0.0);
		float weight = radialFalloff;
		velAccum += (moveDir * 0.75 + parting * 0.45) * (strength * weight);
		gustAccum += weight * min(abs(strength) * 0.04, 1.0);
	} else {
		// Dragon wingbeat / large flying creature downwash + outward ground-effect ring
		float2 horizDelta = delta.xy;
		float horizDist = length(horizDelta);
		float2 horizDir = horizDist > 1e-3 ? (horizDelta / horizDist) : float2(1.0, 0.0);
		// Strong downward blast right beneath wings, transitioning to outward radial ground sweep
		float underFactor = saturate(1.0 - horizDist / max(radius * 0.45, 1.0));
		float ringFactor = smoothstep(0.08, 0.45, normDist) * radialFalloff;
		float3 downwashDir = float3(horizDir * (0.45 + 0.95 * ringFactor), -0.85 * underFactor);
		float weight = radialFalloff;
		velAccum += downwashDir * (strength * weight);
		gustAccum += weight * min(abs(strength) * 0.06, 2.5);
	}
}

[numthreads(8, 8, 8)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid >= VolumeDims.xyz))
		return;

	float3 originWS = VolumeOriginAndTime.xyz;
	float3 voxelSize = VoxelSizeAndStrength.xyz;
	float overallStrength = VoxelSizeAndStrength.w;

	float3 worldPos = originWS + (float3(dtid) + 0.5) * voxelSize;

	bool inInterior = ImpulseAndFlags.y > 0.5;
	float curlScale = NoiseParams.x;
	float gustStrength = NoiseParams.y;
	float windActivity = saturate(NoiseParams.z);
	float storminess = saturate(BaseWindAndStorminess.w);

	float3 windVel = 0.0.xxx;
	float localGust = 0.0;

	if (!inInterior) {
		float3 baseWind = BaseWindAndStorminess.xyz;
		float2 windDir = GustPhasesAndDir.zw;
		float2 windPerp = float2(-windDir.y, windDir.x);

		// 1. Two-octave analytical divergence-free 3D curl noise advected smoothly via CPU-integrated offset.
		// Wavelengths are clamped above the Nyquist limit of the 64x64x32 grid to eliminate voxel stepping.
		float3 advectOffset = CurlAdvectAndWarp.xyz;
		float macroScale = 1.0 / max(1152.0, voxelSize.x * 8.0);
		float mesoScale = 1.0 / max(640.0, voxelSize.x * 4.5);
		float3 pMacro = worldPos * macroScale - advectOffset;
		float3 pMeso = worldPos * mesoScale - advectOffset * 1.65;

		float3 curlMacro = CurlNoise3D(pMacro);
		float3 curlMeso = CurlNoise3D(pMeso);
		float3 curlTotal = curlMacro + 0.35 * curlMeso;
		curlTotal.z *= 0.45;

		// Calm-attenuated turbulence: whisper-soft in dead calm, swirling eddies in wind/storms.
		float curlAmp = curlScale * (0.10 + 1.85 * windActivity + 1.55 * storminess);

		// 2. Travelling synoptic gust wave fronts moving along the smoothed weather wind direction.
		// Uses CPU-integrated, lever-arm-compensated phases wrapped strictly modulo 2*pi (zero drift/pop).
		float along = dot(worldPos.xy, windDir);
		float across = dot(worldPos.xy, windPerp);
		float frontWarp = sin(across * 0.0011 - CurlAdvectAndWarp.w) * 260.0 + curlMacro.x * 140.0;

		float phasePrimary = (along + frontWarp) * 0.0032 - GustPhasesAndDir.x;
		float sPrimary = saturate(0.5 + 0.5 * sin(phasePrimary));
		float wavePrimary = sPrimary * sPrimary;

		// Angled secondary front (~19.3 deg off main wind, matching CPU lever-arm constants in WindFieldVolume.cpp)
		float2 angledDir = windDir * 0.94385836 + windPerp * 0.33035042;
		float alongAngled = dot(worldPos.xy, angledDir);
		float phaseSecondary = alongAngled * 0.0046 - GustPhasesAndDir.y;
		float sSecondary = saturate(0.5 + 0.5 * sin(phaseSecondary));
		float waveSecondary = sSecondary * sSecondary;

		float gustEnv = (0.65 * wavePrimary + 0.35 * waveSecondary) * gustStrength * (0.04 + 0.55 * windActivity + 0.65 * storminess);

		// Coherent forward surge + mild crosswind billow (strictly 2*pi-periodic in phasePrimary)
		float3 gustVec = float3(
			windDir * (gustEnv * (2.6 + 5.2 * storminess + 3.2 * windActivity)) +
				windPerp * (sin(phasePrimary + 0.8) * gustEnv * 0.95),
			sin(phasePrimary) * gustEnv * 0.22);

		windVel = (baseWind + curlTotal * curlAmp + gustVec) * overallStrength;
		localGust = saturate(gustEnv + length(curlTotal) * 0.12 * curlScale * (0.10 + 0.90 * windActivity)) * overallStrength;
	}

	// 3. Dynamic impulse ring buffer (player wake, dragon wingbeats, shouts, explosions)
	float impulseScale = ImpulseAndFlags.x;
	uint impulseCount = min(VolumeDims.w, 16u);
	if (impulseScale > 1e-4 && impulseCount > 0u) {
		[loop] for (uint i = 0u; i < impulseCount; ++i)
		{
			EvaluateImpulse(Impulses[i], worldPos, impulseScale, windVel, localGust);
		}
	}

	// Keep FP16 values strictly bounded and NaN-free
	windVel = all(isfinite(windVel)) ? clamp(windVel, -80.0.xxx, 80.0.xxx) : 0.0.xxx;
	localGust = isfinite(localGust) ? clamp(localGust, 0.0, 4.0) : 0.0;

	WindFieldOut[dtid] = float4(windVel, localGust);

	int debugSliceZ = (int)round(ImpulseAndFlags.w);
	if (debugSliceZ >= 0 && (int)dtid.z == debugSliceZ) {
		// Encode velocity XY in RG (0.5 = zero wind), gust + vertical turbulence in B, opaque alpha for ImGui
		float3 vis = float3(
			saturate(0.5 + windVel.x * 0.045),
			saturate(0.5 + windVel.y * 0.045),
			saturate(localGust * 0.55 + abs(windVel.z) * 0.08));
		DebugSliceOut[dtid.xy] = float4(vis, 1.0);
	}
}
