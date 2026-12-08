// Sparse active-brick divergence, Jacobi pressure relaxation, and gradient projection pass (SM 5.0).
// Compiled in 3 specialized variants:
//   PROJECT_PASS = 0 : Compute velocity divergence (VelocityOut.w) and warm-start PressureOut
//   PROJECT_PASS = 1 : Single Jacobi pressure iteration across virtual brick boundaries
//   PROJECT_PASS = 2 : Subtract pressure gradient from velocity for incompressible swirling flow

#include "SparseVolumetrics/Common.hlsli"

#ifndef PROJECT_PASS
#	define PROJECT_PASS 0
#endif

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

#if PROJECT_PASS == 0
RWTexture3D<float4> VelocityOut : register(u0);
RWTexture3D<float> PressureOut : register(u2);
#elif PROJECT_PASS == 1
RWTexture3D<float> PressureOut : register(u2);
#else
RWTexture3D<float4> VelocityOut : register(u0);
#endif

[numthreads(8, 8, 4)] void main(uint3 groupId : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	uint activeIdx = groupId.x >> 1u;
	if (activeIdx >= GridBricks.w)
		return;

	uint3 localVoxel = uint3(((groupId.x & 1u) << 3u) + gtid.x, (groupId.y << 3u) + gtid.y, (groupId.z << 2u) + gtid.z);
	ActiveBrickGPU brick = ActiveBricks[activeIdx];
	uint physId = brick.physicalIdAndFlags & 0xFFFFu;
	bool clearBrick = (brick.physicalIdAndFlags & kBrickFlagClear) != 0u;

	uint3 virtBrick = uint3(brick.virtualX, brick.virtualY, brick.virtualZ);
	int3 virtVoxel = int3(virtBrick * kBrickSize + localVoxel);
	uint3 atlasCoord = PhysicalBrickOrigin(physId) + localVoxel;

#if PROJECT_PASS == 0
	float4 velC = SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));
	float4 stateC = SanitizeFloat4(StateSrc.Load(int4(int3(atlasCoord), 0)));

	float uL = LoadVirtualFloat4(virtVoxel + int3(-1, 0, 0), GridBricks.xyz, IndirectionTable, VelocitySrc).x;
	float uR = LoadVirtualFloat4(virtVoxel + int3(1, 0, 0), GridBricks.xyz, IndirectionTable, VelocitySrc).x;
	float vB = LoadVirtualFloat4(virtVoxel + int3(0, -1, 0), GridBricks.xyz, IndirectionTable, VelocitySrc).y;
	float vF = LoadVirtualFloat4(virtVoxel + int3(0, 1, 0), GridBricks.xyz, IndirectionTable, VelocitySrc).y;
	float wD = LoadVirtualFloat4(virtVoxel + int3(0, 0, -1), GridBricks.xyz, IndirectionTable, VelocitySrc).z;
	float wU = LoadVirtualFloat4(virtVoxel + int3(0, 0, 1), GridBricks.xyz, IndirectionTable, VelocitySrc).z;

	// Subtle thermal combustion expansion makes active flames billow outward organically
	float thermalExpand = saturate(stateC.z) * saturate(stateC.y - CombustionParams.z) * 18.0;
	float div = 0.5 * ((uR - uL) + (vF - vB) + (wU - wD)) - thermalExpand;
	div = clamp(SanitizeFloat(div), -4000.0, 4000.0);

	float prevP = clearBrick ? 0.0 : SanitizeFloat(PressureSrc.Load(int4(int3(atlasCoord), 0)));
	VelocityOut[atlasCoord] = float4(velC.xyz, div);
	PressureOut[atlasCoord] = clamp(prevP * 0.72, -4000.0, 4000.0);

#elif PROJECT_PASS == 1
	float div = SanitizeFloat(VelocitySrc.Load(int4(int3(atlasCoord), 0)).w);

	float pL = LoadVirtualFloat(virtVoxel + int3(-1, 0, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pR = LoadVirtualFloat(virtVoxel + int3(1, 0, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pB = LoadVirtualFloat(virtVoxel + int3(0, -1, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pF = LoadVirtualFloat(virtVoxel + int3(0, 1, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pD = LoadVirtualFloat(virtVoxel + int3(0, 0, -1), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pU = LoadVirtualFloat(virtVoxel + int3(0, 0, 1), GridBricks.xyz, IndirectionTable, PressureSrc);

	float pNew = (pL + pR + pB + pF + pD + pU - div) * (1.0 / 6.0);
	PressureOut[atlasCoord] = clamp(SanitizeFloat(pNew), -4000.0, 4000.0);

#else
	float4 velC = SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));

	float pL = LoadVirtualFloat(virtVoxel + int3(-1, 0, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pR = LoadVirtualFloat(virtVoxel + int3(1, 0, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pB = LoadVirtualFloat(virtVoxel + int3(0, -1, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pF = LoadVirtualFloat(virtVoxel + int3(0, 1, 0), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pD = LoadVirtualFloat(virtVoxel + int3(0, 0, -1), GridBricks.xyz, IndirectionTable, PressureSrc);
	float pU = LoadVirtualFloat(virtVoxel + int3(0, 0, 1), GridBricks.xyz, IndirectionTable, PressureSrc);

	float3 gradP = 0.5 * float3(pR - pL, pF - pB, pU - pD);
	float3 velProj = velC.xyz - gradP;

	float maxSpeed = max(ScaleParams.w, 256.0);
	float speed = length(velProj);
	if (speed > maxSpeed)
		velProj *= maxSpeed / speed;

	VelocityOut[atlasCoord] = SanitizeFloat4(float4(velProj, 0.0));
#endif
}
