// Sparse active-brick cross-brick MacCormack advection, combustion, buoyancy, and vorticity confinement (SM 5.0).
// Dispatched via DispatchIndirect strictly over active bricks (groups = activeBricks*2, 2, 4).

#include "SparseVolumetrics/Common.hlsli"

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
Texture3D<uint> IndirectionTable : register(t3);
StructuredBuffer<ActiveBrickGPU> ActiveBricks : register(t4);

RWTexture3D<float4> VelocityOut : register(u0);
RWTexture3D<float4> StateOut : register(u1);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

float3 ComputeCurlAt(int3 virtVoxel, uint3 gridBricks)
{
	float3 vL = LoadVirtualFloat4(virtVoxel + int3(-1, 0, 0), gridBricks, IndirectionTable, VelocitySrc).xyz;
	float3 vR = LoadVirtualFloat4(virtVoxel + int3(1, 0, 0), gridBricks, IndirectionTable, VelocitySrc).xyz;
	float3 vB = LoadVirtualFloat4(virtVoxel + int3(0, -1, 0), gridBricks, IndirectionTable, VelocitySrc).xyz;
	float3 vF = LoadVirtualFloat4(virtVoxel + int3(0, 1, 0), gridBricks, IndirectionTable, VelocitySrc).xyz;
	float3 vD = LoadVirtualFloat4(virtVoxel + int3(0, 0, -1), gridBricks, IndirectionTable, VelocitySrc).xyz;
	float3 vU = LoadVirtualFloat4(virtVoxel + int3(0, 0, 1), gridBricks, IndirectionTable, VelocitySrc).xyz;

	return 0.5 * float3(
					 (vF.z - vB.z) - (vU.y - vD.y),
					 (vU.x - vD.x) - (vR.z - vL.z),
					 (vR.y - vL.y) - (vF.x - vB.x));
}

[numthreads(8, 8, 4)] void main(uint3 groupId : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	uint activeIdx = groupId.x >> 1u;
	if (activeIdx >= GridBricks.w)
		return;

	uint3 localVoxel = uint3(((groupId.x & 1u) << 3u) + gtid.x, (groupId.y << 3u) + gtid.y, (groupId.z << 2u) + gtid.z);
	ActiveBrickGPU brick = ActiveBricks[activeIdx];
	uint physId = brick.physicalIdAndFlags & 0xFFFFu;

	uint3 virtBrick = uint3(brick.virtualX, brick.virtualY, brick.virtualZ);
	int3 virtVoxel = int3(virtBrick * kBrickSize + localVoxel);
	uint3 atlasCoord = PhysicalBrickOrigin(physId) + localVoxel;

	float invVoxelSize = VoxelAndTime.y;
	float dt = VoxelAndTime.z;
	float3 voxelCenter = float3(virtVoxel) + 0.5;

	float4 currVel = SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));
	float4 currState = SanitizeFloat4(StateSrc.Load(int4(int3(atlasCoord), 0)));

	// 1. Bounded MacCormack cross-brick advection (sharp swirling plumes with guaranteed stability)
	float3 backStep = currVel.xyz * (dt * invVoxelSize);
	float maxStepVoxels = 3.5;
	float stepLen = length(backStep);
	if (stepLen > maxStepVoxels)
		backStep *= maxStepVoxels / stepLen;

	float3 backPos = voxelCenter - backStep;
	float4 phiHatState = SampleVirtualFloat4Trilinear(backPos, GridBricks.xyz, AtlasBricks.xyz, IndirectionTable, StateSrc, SamplerLinearClamp);
	float4 phiHatVel = SampleVirtualFloat4Trilinear(backPos, GridBricks.xyz, AtlasBricks.xyz, IndirectionTable, VelocitySrc, SamplerLinearClamp);

	// Reverse-step error estimate clamped tightly to donor cell neighborhood min/max
	float3 fwdPos = backPos + phiHatVel.xyz * (dt * invVoxelSize);
	float4 phiRevState = SampleVirtualFloat4Trilinear(fwdPos, GridBricks.xyz, AtlasBricks.xyz, IndirectionTable, StateSrc, SamplerLinearClamp);

	int3 donorBase = int3(floor(backPos - 0.5));
	float4 sMin = phiHatState;
	float4 sMax = phiHatState;
	[unroll] for (int dz = 0; dz <= 1; ++dz)
	{
		[unroll] for (int dy = 0; dy <= 1; ++dy)
		{
			[unroll] for (int dx = 0; dx <= 1; ++dx)
			{
				float4 nb = LoadVirtualFloat4(donorBase + int3(dx, dy, dz), GridBricks.xyz, IndirectionTable, StateSrc);
				sMin = min(sMin, nb);
				sMax = max(sMax, nb);
			}
		}
	}

	float4 advState = clamp(phiHatState + 0.5 * (currState - phiRevState), sMin, sMax);
	float3 advVel = phiHatVel.xyz * exp(-0.35 * dt);

	// 2. Physical combustion: fuel + heat -> blackbody temperature spike + rising carbonaceous soot smoke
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
		burned = min(burned, fuel);
		fuel -= burned;
		temp += burned * heatRelease;
		float newSoot = burned * sootGen;
		density += newSoot;
		// Combustion soot drives medium tint toward carbonaceous dark smoke (0.0)
		tint = lerp(tint, 0.0, saturate(newSoot * 2.2));
	}

	// Radiative blackbody cooling (incandescent fire cools quickly into natural tongue shapes)
	temp *= exp(-coolingRate * (1.0 + 0.85 * temp) * dt);
	fuel *= exp(-0.45 * dt);
	// Smoke, steam, and mist dissipate gradually as they rise and spread
	float densityDecay = lerp(dissipationRate, dissipationRate * 0.72, saturate(abs(tint)));
	density *= exp(-densityDecay * dt);

	// 3. Thermal buoyancy (hot fire/steam rises; dense cool frost mist gently sinks)
	float buoyancy = CombustionParams.x;
	float frostSink = saturate(-tint) * 38.0;
	float smokeDrag = density * 6.5 * (1.0 - saturate(temp * 1.5));
	advVel.z += (buoyancy * temp - smokeDrag - frostSink) * dt;

	// 4. Vorticity confinement across brick boundaries for crisp rolling eddies
	float vortStrength = CombustionParams.y;
	if (vortStrength > 1e-3 && (density > 1e-3 || temp > 0.08)) {
		float3 omegaC = ComputeCurlAt(virtVoxel, GridBricks.xyz);
		float wL = length(ComputeCurlAt(virtVoxel + int3(-1, 0, 0), GridBricks.xyz));
		float wR = length(ComputeCurlAt(virtVoxel + int3(1, 0, 0), GridBricks.xyz));
		float wB = length(ComputeCurlAt(virtVoxel + int3(0, -1, 0), GridBricks.xyz));
		float wF = length(ComputeCurlAt(virtVoxel + int3(0, 1, 0), GridBricks.xyz));
		float wD = length(ComputeCurlAt(virtVoxel + int3(0, 0, -1), GridBricks.xyz));
		float wU = length(ComputeCurlAt(virtVoxel + int3(0, 0, 1), GridBricks.xyz));

		float3 gradMag = 0.5 * float3(wR - wL, wF - wB, wU - wD);
		float3 N = SafeNormalize(gradMag, float3(0.0, 0.0, 0.0));
		float3 vortForce = cross(N, omegaC) * (vortStrength * dt);
		// Clamp vorticity kick so high-gradient shears stay unconditionally stable
		float vortLen = length(vortForce);
		if (vortLen > 120.0)
			vortForce *= 120.0 / vortLen;
		advVel += vortForce;
	}

	// Safe velocity envelope and strict IEEE-754 finite clamping
	float maxSpeed = max(ScaleParams.w, 256.0);
	float speed = length(advVel);
	if (speed > maxSpeed)
		advVel *= maxSpeed / speed;

	VelocityOut[atlasCoord] = SanitizeFloat4(float4(advVel, 0.0));
	StateOut[atlasCoord] = SanitizeFloat4(float4(clamp(density, 0.0, 8.0), clamp(temp, 0.0, 6.0), clamp(fuel, 0.0, 6.0), clamp(tint, -1.0, 1.0)));
}
