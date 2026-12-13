// The fluid grid reserves room ahead of each rising plume. Most of a
// reserved brick is clear. Restrict the fine sampling loop to the part
// that can actually contribute to smoke extinction or in-scattering.
#include "SparseVolumetrics/Common.hlsli"

cbuffer SmokeBoundsCB : register(b0)
{
	row_major float4x4 CameraViewProjInverse;
	float4 CameraOriginGridAndVoxel;
	float4 GridExtentAndInvVoxel;
	uint4 GridBricksAndActive;
	uint4 AtlasBricksAndFrame;
	float4 HalfDimAndFullDim;
	float4 InvHalfDimAndInvFullDim;
	float4 CameraData;
	float4 DirLightDirAndShadow;
	float4 DirLightColorAndFire;
	float4 AmbientColorAndSmoke;
};

Texture3D<float4> StatePool : register(t0);
Texture3D<uint> IndirectionTable : register(t1);
StructuredBuffer<ActiveBrickGPU> ActiveBricks : register(t2);
RWStructuredBuffer<uint> Bounds : register(u0);

groupshared uint axisX;
groupshared uint axisY;
groupshared uint axisZ;

[numthreads(8, 8, 4)] void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
	if (thread == 0) {
		axisX = 0;
		axisY = 0;
		axisZ = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	ActiveBrickGPU brick = ActiveBricks[group.x];
	int3 origin = int3(brick.virtualX, brick.virtualY, brick.virtualZ) * int(kBrickSize);
	uint physical = brick.physicalIdAndFlags & 0xffff;
	uint3 bits = 0;
	// Include a one-voxel halo on all six faces, edges and corners. A
	// trilinear sample may cross an atlas seam into a different brick.
	[loop] for (uint i = thread; i < 18 * 18 * 18; i += 256)
	{
		uint3 xyz = uint3(i % 18, (i / 18) % 18, i / 324);
		int3 coord = origin + int3(xyz) - 1;
		float rho = LoadVirtualFloat4(coord, GridBricksAndActive.xyz, IndirectionTable, StatePool).x;
		if (rho * AmbientColorAndSmoke.w * 1.4 > 0.0009)
			bits |= uint3(1, 1, 1) << xyz;
	}
	if (bits.x != 0) {
		InterlockedOr(axisX, bits.x);
		InterlockedOr(axisY, bits.y);
		InterlockedOr(axisZ, bits.z);
	}
	GroupMemoryBarrierWithGroupSync();

	if (thread == 0) {
		uint packed = 0;
		if (axisX) {
			// Voxel i has center i + .5 and support [i - .5, i + 1.5].
			// Round out, then clip to the brick. Zero is reserved for empty.
			uint3 mask = uint3(axisX, axisY, axisZ);
			uint3 lo = max(int3(firstbitlow(mask)) - 2, 0);
			uint3 hi = min(uint3(firstbithigh(mask)) + 1u, 16u);
			packed = lo.x | (lo.y << 5) | (lo.z << 10) | (hi.x << 15) | (hi.y << 20) | (hi.z << 25);
		}
		Bounds[physical] = packed;
	}
}
