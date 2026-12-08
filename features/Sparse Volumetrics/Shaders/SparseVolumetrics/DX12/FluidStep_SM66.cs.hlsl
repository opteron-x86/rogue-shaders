// Sparse Active-Brick 3D Fluid & Combustion Solver — DX12 SM 6.6 Async Compute Variant.
//
// Self-contained cs_6_6 shader compiled at runtime via DX12ShaderCache (dxcompiler.dll) and
// dispatched via ExecuteIndirect on DX12Bridge's Async Compute Queue strictly over active bricks.
// Specialized via FLUID_PASS define:
//   0 = Inject emitters, actor collision wakes, and wind coupling
//   1 = Cross-brick bounded MacCormack advection, combustion, buoyancy, and vorticity confinement
//   2 = Velocity divergence + warm-started pressure initialization
//   3 = Jacobi pressure relaxation iteration
//   4 = Subtract pressure gradient for incompressible swirling plumes

#ifndef FLUID_PASS
#	define FLUID_PASS 1
#endif

static const uint kBrickSize = 16u;
static const uint kEmptyBrickId = 0xFFFFu;
static const uint kBrickFlagClear = 0x00010000u;
static const float kSkyrimUnitsPerMeter = 70.0;

struct ActiveBrickGPU
{
	uint virtualX;
	uint virtualY;
	uint virtualZ;
	uint physicalIdAndFlags;
};

struct FluidEmitterGPU
{
	float4 posGridAndRadius;
	float4 velAndHeight;
	float4 fuelTempDensityTint;
	float4 turbKindPhaseFlags;
};

struct FluidColliderGPU
{
	float4 baseGridAndRadius;
	float4 velAndHeight;
};

// Mirrors SparseFluidGrid::FluidSimCB in src/Features/SparseVolumetrics/SparseFluidGrid.h (192 bytes).
cbuffer FluidSimCB : register(b0)
{
	uint4 GridBricks;
	uint4 AtlasBricks;
	float4 VoxelAndTime;
	float4 EmitterAndColliderCounts;
	float4 CombustionParams;
	float4 DecayParams;
	float4 ScaleParams;
	float4 GridToWindOffset;
	float4 WindInvExtentAndStrength;
	float4 GlobalWindAndGust;
	uint4 PassParams;
	float4 GridExtentAndBrickSize;
};

Texture3D<float4> VelocitySrc : register(t0);
Texture3D<float4> StateSrc : register(t1);
Texture3D<float> PressureSrc : register(t2);
Texture3D<uint> IndirectionTable : register(t3);
StructuredBuffer<ActiveBrickGPU> ActiveBricks : register(t4);
StructuredBuffer<FluidEmitterGPU> Emitters : register(t5);
StructuredBuffer<FluidColliderGPU> Colliders : register(t6);

RWTexture3D<float4> VelocityOut : register(u0);
RWTexture3D<float4> StateOut : register(u1);
RWTexture3D<float> PressureOut : register(u2);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

bool IsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeFloat(float v)
{
	return IsFiniteFloat(v) ? v : 0.0;
}

float4 SanitizeFloat4(float4 v)
{
	return float4(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z), SanitizeFloat(v.w));
}

float3 SafeNormalize(float3 v, float3 fallback)
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && IsFiniteFloat(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

uint3 PhysicalBrickOrigin(uint physId)
{
	uint bx = physId & 7u;
	uint by = (physId >> 3u) & 7u;
	uint bz = physId >> 6u;
	return uint3(bx, by, bz) * kBrickSize;
}

bool VirtualToAtlasCoord(int3 virtVoxel, out uint3 atlasCoord)
{
	atlasCoord = uint3(0u, 0u, 0u);
	int3 maxVoxel = int3(GridBricks.xyz * kBrickSize);
	if (any(virtVoxel < 0) || any(virtVoxel >= maxVoxel))
		return false;

	uint3 brickCoord = uint3(virtVoxel) >> 4u;
	uint physId = IndirectionTable.Load(int4(int3(brickCoord), 0));
	if (physId == kEmptyBrickId)
		return false;

	uint3 localCoord = uint3(virtVoxel) & 15u;
	atlasCoord = PhysicalBrickOrigin(physId) + localCoord;
	return true;
}

float4 LoadVirtualFloat4(int3 virtVoxel, Texture3D<float4> poolTex)
{
	uint3 atlasCoord;
	if (!VirtualToAtlasCoord(virtVoxel, atlasCoord))
		return float4(0.0, 0.0, 0.0, 0.0);
	return SanitizeFloat4(poolTex.Load(int4(int3(atlasCoord), 0)));
}

float LoadVirtualFloat(int3 virtVoxel, Texture3D<float> poolTex)
{
	uint3 atlasCoord;
	if (!VirtualToAtlasCoord(virtVoxel, atlasCoord))
		return 0.0;
	return SanitizeFloat(poolTex.Load(int4(int3(atlasCoord), 0)));
}

float4 SampleVirtualFloat4Trilinear(float3 virtVoxelCenterCoord, Texture3D<float4> poolTex)
{
	float3 p = virtVoxelCenterCoord - 0.5;
	int3 v0 = int3(floor(p));
	float3 f = saturate(p - float3(v0));
	int3 maxVoxel = int3(GridBricks.xyz * kBrickSize);

	if (all(v0 >= 0) && all(v0 + 1 < maxVoxel)) {
		uint3 local0 = uint3(v0) & 15u;
		if (all(local0 < 15u)) {
			uint3 brickCoord = uint3(v0) >> 4u;
			uint physId = IndirectionTable.Load(int4(int3(brickCoord), 0));
			if (physId == kEmptyBrickId)
				return float4(0.0, 0.0, 0.0, 0.0);

			float3 atlasPos = float3(PhysicalBrickOrigin(physId)) + float3(local0) + f + 0.5;
			float3 invAtlasDim = rcp(float3(AtlasBricks.xyz * kBrickSize));
			return SanitizeFloat4(poolTex.SampleLevel(SamplerLinearClamp, atlasPos * invAtlasDim, 0.0));
		}
	}

	float4 c000 = LoadVirtualFloat4(v0 + int3(0, 0, 0), poolTex);
	float4 c100 = LoadVirtualFloat4(v0 + int3(1, 0, 0), poolTex);
	float4 c010 = LoadVirtualFloat4(v0 + int3(0, 1, 0), poolTex);
	float4 c110 = LoadVirtualFloat4(v0 + int3(1, 1, 0), poolTex);
	float4 c001 = LoadVirtualFloat4(v0 + int3(0, 0, 1), poolTex);
	float4 c101 = LoadVirtualFloat4(v0 + int3(1, 0, 1), poolTex);
	float4 c011 = LoadVirtualFloat4(v0 + int3(0, 1, 1), poolTex);
	float4 c111 = LoadVirtualFloat4(v0 + int3(1, 1, 1), poolTex);

	float4 c00 = lerp(c000, c100, f.x);
	float4 c10 = lerp(c010, c110, f.x);
	float4 c01 = lerp(c001, c101, f.x);
	float4 c11 = lerp(c011, c111, f.x);
	float4 c0 = lerp(c00, c10, f.y);
	float4 c1 = lerp(c01, c11, f.y);
	return SanitizeFloat4(lerp(c0, c1, f.z));
}

float3 ProceduralCurl3D(float3 p)
{
	float3 s1 = sin(p.yzx * 1.13 + float3(0.7, 2.1, 4.3));
	float3 c1 = cos(p.zxy * 1.37 + float3(1.9, 3.7, 0.5));
	float3 s2 = sin(p.xyz * 2.29 - p.yzx * 1.71 + float3(2.4, 0.9, 5.1));
	return (s1 * c1) * 0.72 + s2 * 0.28;
}

float3 ComputeCurlAt(int3 virtVoxel)
{
	float3 vL = LoadVirtualFloat4(virtVoxel + int3(-1, 0, 0), VelocitySrc).xyz;
	float3 vR = LoadVirtualFloat4(virtVoxel + int3(1, 0, 0), VelocitySrc).xyz;
	float3 vB = LoadVirtualFloat4(virtVoxel + int3(0, -1, 0), VelocitySrc).xyz;
	float3 vF = LoadVirtualFloat4(virtVoxel + int3(0, 1, 0), VelocitySrc).xyz;
	float3 vD = LoadVirtualFloat4(virtVoxel + int3(0, 0, -1), VelocitySrc).xyz;
	float3 vU = LoadVirtualFloat4(virtVoxel + int3(0, 0, 1), VelocitySrc).xyz;

	return 0.5 * float3(
					 (vF.z - vB.z) - (vU.y - vD.y),
					 (vU.x - vD.x) - (vR.z - vL.z),
					 (vR.y - vL.y) - (vF.x - vB.x));
}

[numthreads(8, 8, 4)] void main(uint3 groupId : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	uint activeIdx = groupId.x >> 1u;
	if (WaveActiveAllTrue(activeIdx >= GridBricks.w) || activeIdx >= GridBricks.w)
		return;

	uint3 localVoxel = uint3(((groupId.x & 1u) << 3u) + gtid.x, (groupId.y << 3u) + gtid.y, (groupId.z << 2u) + gtid.z);
	ActiveBrickGPU brick = ActiveBricks[activeIdx];
	uint physId = brick.physicalIdAndFlags & 0xFFFFu;
	bool clearBrick = (brick.physicalIdAndFlags & kBrickFlagClear) != 0u;

	uint3 virtBrick = uint3(brick.virtualX, brick.virtualY, brick.virtualZ);
	int3 virtVoxel = int3(virtBrick * kBrickSize + localVoxel);
	uint3 atlasCoord = PhysicalBrickOrigin(physId) + localVoxel;

#if FLUID_PASS == 0
	// Stage 0: Emitter injection + actor collision capsules + 3D wind coupling
	float voxelSize = VoxelAndTime.x;
	float dt = VoxelAndTime.z;
	float simTime = VoxelAndTime.w;
	float3 posGrid = (float3(virtVoxel) + 0.5) * voxelSize;

	float4 vel = clearBrick ? float4(0.0, 0.0, 0.0, 0.0) : SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));
	float4 state = clearBrick ? float4(0.0, 0.0, 0.0, 0.0) : SanitizeFloat4(StateSrc.Load(int4(int3(atlasCoord), 0)));

	uint emitterCount = uint(EmitterAndColliderCounts.x + 0.5);
	[loop] for (uint i = 0u; i < emitterCount; ++i)
	{
		FluidEmitterGPU em = Emitters[i];
		float radius = max(em.posGridAndRadius.w, voxelSize * 1.25);
		float height = max(em.velAndHeight.w, radius);
		float3 delta = posGrid - em.posGridAndRadius.xyz;
		float maxReach = max(radius, height) * 1.35;
		bool inReach = dot(delta, delta) <= maxReach * maxReach;
		if (WaveActiveAllTrue(!inReach))
			continue;
		if (!inReach)
			continue;

		float radialMask = 1.0 - smoothstep(radius * 0.2, radius, length(delta.xy));
		float vertMask = 1.0 - smoothstep(0.0, height, abs(delta.z - height * 0.25));
		float mask = radialMask * vertMask;

		if (mask > 1e-4) {
			float turbAmp = em.turbKindPhaseFlags.x;
			float phase = em.turbKindPhaseFlags.z;
			float3 noiseCoord = posGrid * (0.045 * VoxelAndTime.y * 10.0) + float3(0.0, 0.0, -simTime * 2.4) + phase;
			float3 curl = ProceduralCurl3D(noiseCoord);
			float flicker = 0.78 + 0.34 * saturate(curl.z * 0.5 + 0.5);
			float w = mask * dt * flicker;

			float targetFuel = em.fuelTempDensityTint.x;
			float targetTemp = em.fuelTempDensityTint.y;
			float smokeRate = em.fuelTempDensityTint.z;
			float mediumTint = em.fuelTempDensityTint.w;

			float addedDensity = smokeRate * w * 1.35;
			float prevDensity = max(state.x, 0.0);
			float newDensity = min(prevDensity + addedDensity, 6.0);
			if (addedDensity > 1e-4) {
				state.w = lerp(state.w, mediumTint, saturate(addedDensity / max(newDensity, 1e-4)));
			}
			state.x = newDensity;

			if (targetTemp > 0.01) {
				float tempDrive = saturate(mask * dt * 6.5 * flicker);
				state.y = max(state.y, lerp(state.y, targetTemp * (0.85 + 0.3 * curl.x), tempDrive));
			}
			if (targetFuel > 0.01) {
				state.z = min(state.z + targetFuel * w * 1.15, 5.0);
			}

			float3 injectVel = em.velAndHeight.xyz + curl * (turbAmp * 65.0);
			vel.xyz = lerp(vel.xyz, injectVel, saturate(mask * dt * 5.0));
		}
	}

	uint colliderCount = uint(EmitterAndColliderCounts.y + 0.5);
	[loop] for (uint c = 0u; c < colliderCount; ++c)
	{
		FluidColliderGPU col = Colliders[c];
		float colRadius = max(col.baseGridAndRadius.w, 16.0);
		float colHeight = max(col.velAndHeight.w, 40.0);
		float3 rel = posGrid - col.baseGridAndRadius.xyz;
		bool nearZ = (rel.z >= -colRadius && rel.z <= colHeight + colRadius);
		if (WaveActiveAllTrue(!nearZ))
			continue;
		if (!nearZ)
			continue;

		float clampedZ = clamp(rel.z, 0.0, colHeight);
		float3 pushDir = rel - float3(0.0, 0.0, clampedZ);
		float dist = length(pushDir);
		float influenceRadius = colRadius * 1.85;

		if (dist < influenceRadius) {
			float falloff = 1.0 - smoothstep(colRadius * 0.35, influenceRadius, dist);
			float3 radialDir = (dist > 1e-3) ? (pushDir / dist) : float3(0.0, 1.0, 0.0);
			float3 actorVel = col.velAndHeight.xyz;
			float actorSpeed = length(actorVel);
			float3 swirl = cross(float3(0.0, 0.0, 1.0), radialDir) * (actorSpeed * 0.45);
			float3 impulse = actorVel * 1.35 + radialDir * (45.0 + actorSpeed * 0.85) + swirl;
			vel.xyz += impulse * (falloff * saturate(dt * 8.0));
			if (dist < colRadius * 0.65)
				state.x *= lerp(1.0, 0.72, falloff);
		}
	}

	float windCoupling = ScaleParams.z;
	if (windCoupling > 1e-4 && (state.x > 1e-3 || state.y > 0.05 || state.z > 1e-3)) {
		float3 gustCurl = ProceduralCurl3D(posGrid * 0.008 + float3(simTime * 0.35, simTime * 0.21, 0.0));
		float3 windMPS = GlobalWindAndGust.xyz + gustCurl * (0.45 + GlobalWindAndGust.w * 1.25);
		float3 targetWindVel = windMPS * (kSkyrimUnitsPerMeter * windCoupling);
		float dragScale = lerp(2.2, 0.75, saturate(state.y * 0.45));
		vel.xyz = lerp(vel.xyz, targetWindVel + float3(0.0, 0.0, vel.z), saturate(dt * dragScale * 0.65));
	}

	float maxSpeed = max(ScaleParams.w, 256.0);
	float speed = length(vel.xyz);
	if (speed > maxSpeed)
		vel.xyz *= maxSpeed / speed;

	VelocityOut[atlasCoord] = SanitizeFloat4(vel);
	StateOut[atlasCoord] = SanitizeFloat4(float4(clamp(state.x, 0.0, 8.0), clamp(state.y, 0.0, 6.0), clamp(state.z, 0.0, 6.0), clamp(state.w, -1.0, 1.0)));

#elif FLUID_PASS == 1
	// Stage 1: Bounded MacCormack cross-brick advection, combustion, buoyancy, and vorticity confinement
	float invVoxelSize = VoxelAndTime.y;
	float dt = VoxelAndTime.z;
	float3 voxelCenter = float3(virtVoxel) + 0.5;

	float4 currVel = SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));
	float4 currState = SanitizeFloat4(StateSrc.Load(int4(int3(atlasCoord), 0)));

	float3 backStep = currVel.xyz * (dt * invVoxelSize);
	float stepLen = length(backStep);
	if (stepLen > 3.5)
		backStep *= 3.5 / stepLen;

	float3 backPos = voxelCenter - backStep;
	float4 phiHatState = SampleVirtualFloat4Trilinear(backPos, StateSrc);
	float4 phiHatVel = SampleVirtualFloat4Trilinear(backPos, VelocitySrc);

	float3 fwdPos = backPos + phiHatVel.xyz * (dt * invVoxelSize);
	float4 phiRevState = SampleVirtualFloat4Trilinear(fwdPos, StateSrc);

	int3 donorBase = int3(floor(backPos - 0.5));
	float4 sMin = phiHatState;
	float4 sMax = phiHatState;
	[unroll] for (int dz = 0; dz <= 1; ++dz)
	{
		[unroll] for (int dy = 0; dy <= 1; ++dy)
		{
			[unroll] for (int dx = 0; dx <= 1; ++dx)
			{
				float4 nb = LoadVirtualFloat4(donorBase + int3(dx, dy, dz), StateSrc);
				sMin = min(sMin, nb);
				sMax = max(sMax, nb);
			}
		}
	}

	float4 advState = clamp(phiHatState + 0.5 * (currState - phiRevState), sMin, sMax);
	float3 advVel = phiHatVel.xyz * exp(-0.35 * dt);

	float ignitionTemp = CombustionParams.z;
	float burnRate = CombustionParams.w;
	float heatRelease = DecayParams.x;
	float sootGen = DecayParams.y;
	float coolingRate = DecayParams.z;
	float dissipationRate = DecayParams.w;

	float density = max(advState.x, 0.0);
	float temp = max(advState.y, 0.0);
	float fuel = max(advState.z, 0.0);
	float tint = clamp(advState.w, -1.0, 1.0);

	if (fuel > 1e-4 && temp > ignitionTemp) {
		float reactRate = saturate((temp - ignitionTemp) * 2.2) * burnRate * dt;
		float burned = min(fuel, fuel * saturate(reactRate) + 0.25 * reactRate);
		fuel -= burned;
		temp += burned * heatRelease;
		float newSoot = burned * sootGen;
		density += newSoot;
		tint = lerp(tint, 0.0, saturate(newSoot * 2.2));
	}

	temp *= exp(-coolingRate * (1.0 + 0.85 * temp) * dt);
	fuel *= exp(-0.45 * dt);
	float densityDecay = lerp(dissipationRate, dissipationRate * 0.72, saturate(abs(tint)));
	density *= exp(-densityDecay * dt);

	float buoyancy = CombustionParams.x;
	float frostSink = saturate(-tint) * 38.0;
	float smokeDrag = density * 6.5 * (1.0 - saturate(temp * 1.5));
	advVel.z += (buoyancy * temp - smokeDrag - frostSink) * dt;

	float vortStrength = CombustionParams.y;
	if (vortStrength > 1e-3 && (density > 1e-3 || temp > 0.08)) {
		float3 omegaC = ComputeCurlAt(virtVoxel);
		float wL = length(ComputeCurlAt(virtVoxel + int3(-1, 0, 0)));
		float wR = length(ComputeCurlAt(virtVoxel + int3(1, 0, 0)));
		float wB = length(ComputeCurlAt(virtVoxel + int3(0, -1, 0)));
		float wF = length(ComputeCurlAt(virtVoxel + int3(0, 1, 0)));
		float wD = length(ComputeCurlAt(virtVoxel + int3(0, 0, -1)));
		float wU = length(ComputeCurlAt(virtVoxel + int3(0, 0, 1)));

		float3 gradMag = 0.5 * float3(wR - wL, wF - wB, wU - wD);
		float3 N = SafeNormalize(gradMag, float3(0.0, 0.0, 0.0));
		float3 vortForce = cross(N, omegaC) * (vortStrength * dt);
		float vortLen = length(vortForce);
		if (vortLen > 120.0)
			vortForce *= 120.0 / vortLen;
		advVel += vortForce;
	}

	float maxSpeed = max(ScaleParams.w, 256.0);
	float speed = length(advVel);
	if (speed > maxSpeed)
		advVel *= maxSpeed / speed;

	VelocityOut[atlasCoord] = SanitizeFloat4(float4(advVel, 0.0));
	StateOut[atlasCoord] = SanitizeFloat4(float4(clamp(density, 0.0, 8.0), clamp(temp, 0.0, 6.0), clamp(fuel, 0.0, 6.0), clamp(tint, -1.0, 1.0)));

#elif FLUID_PASS == 2
	// Stage 2: Velocity divergence + warm-started pressure initialization
	float4 velC = SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));
	float4 stateC = SanitizeFloat4(StateSrc.Load(int4(int3(atlasCoord), 0)));

	float uL = LoadVirtualFloat4(virtVoxel + int3(-1, 0, 0), VelocitySrc).x;
	float uR = LoadVirtualFloat4(virtVoxel + int3(1, 0, 0), VelocitySrc).x;
	float vB = LoadVirtualFloat4(virtVoxel + int3(0, -1, 0), VelocitySrc).y;
	float vF = LoadVirtualFloat4(virtVoxel + int3(0, 1, 0), VelocitySrc).y;
	float wD = LoadVirtualFloat4(virtVoxel + int3(0, 0, -1), VelocitySrc).z;
	float wU = LoadVirtualFloat4(virtVoxel + int3(0, 0, 1), VelocitySrc).z;

	float thermalExpand = saturate(stateC.z) * saturate(stateC.y - CombustionParams.z) * 18.0;
	float div = clamp(SanitizeFloat(0.5 * ((uR - uL) + (vF - vB) + (wU - wD)) - thermalExpand), -4000.0, 4000.0);

	float prevP = clearBrick ? 0.0 : SanitizeFloat(PressureSrc.Load(int4(int3(atlasCoord), 0)));
	VelocityOut[atlasCoord] = float4(velC.xyz, div);
	PressureOut[atlasCoord] = clamp(prevP * 0.72, -4000.0, 4000.0);

#elif FLUID_PASS == 3
	// Stage 3: Jacobi pressure relaxation across virtual brick boundaries
	float div = SanitizeFloat(VelocitySrc.Load(int4(int3(atlasCoord), 0)).w);

	float pL = LoadVirtualFloat(virtVoxel + int3(-1, 0, 0), PressureSrc);
	float pR = LoadVirtualFloat(virtVoxel + int3(1, 0, 0), PressureSrc);
	float pB = LoadVirtualFloat(virtVoxel + int3(0, -1, 0), PressureSrc);
	float pF = LoadVirtualFloat(virtVoxel + int3(0, 1, 0), PressureSrc);
	float pD = LoadVirtualFloat(virtVoxel + int3(0, 0, -1), PressureSrc);
	float pU = LoadVirtualFloat(virtVoxel + int3(0, 0, 1), PressureSrc);

	float pNew = (pL + pR + pB + pF + pD + pU - div) * (1.0 / 6.0);
	PressureOut[atlasCoord] = clamp(SanitizeFloat(pNew), -4000.0, 4000.0);

#else
	// Stage 4: Subtract pressure gradient from velocity
	float4 velC = SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));

	float pL = LoadVirtualFloat(virtVoxel + int3(-1, 0, 0), PressureSrc);
	float pR = LoadVirtualFloat(virtVoxel + int3(1, 0, 0), PressureSrc);
	float pB = LoadVirtualFloat(virtVoxel + int3(0, -1, 0), PressureSrc);
	float pF = LoadVirtualFloat(virtVoxel + int3(0, 1, 0), PressureSrc);
	float pD = LoadVirtualFloat(virtVoxel + int3(0, 0, -1), PressureSrc);
	float pU = LoadVirtualFloat(virtVoxel + int3(0, 0, 1), PressureSrc);

	float3 gradP = 0.5 * float3(pR - pL, pF - pB, pU - pD);
	float3 velProj = velC.xyz - gradP;

	float maxSpeed = max(ScaleParams.w, 256.0);
	float speed = length(velProj);
	if (speed > maxSpeed)
		velProj *= maxSpeed / speed;

	VelocityOut[atlasCoord] = SanitizeFloat4(float4(velProj, 0.0));
#endif
}
