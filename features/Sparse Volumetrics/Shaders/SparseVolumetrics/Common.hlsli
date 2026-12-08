#ifndef __SPARSE_VOLUMETRICS_COMMON_HLSLI__
#define __SPARSE_VOLUMETRICS_COMMON_HLSLI__

// Shared clean-room sparse-brick 3D fluid & volumetric shading helpers (SM 5.0).
// Struct and constant-buffer layouts mirror src/Features/SparseVolumetrics/SparseFluidGrid.h.

static const uint kBrickSize = 16u;
static const uint kEmptyBrickId = 0xFFFFu;
static const uint kBrickFlagClear = 0x00010000u;
static const float kSkyrimUnitsPerMeter = 70.0;
static const float kPi = 3.14159265;

struct ActiveBrickGPU
{
	uint virtualX;
	uint virtualY;
	uint virtualZ;
	uint physicalIdAndFlags;
};

struct FluidEmitterGPU
{
	float4 posGridAndRadius;     // xyz: grid-local pos, w: radius
	float4 velAndHeight;         // xyz: injection vel (units/s), w: height
	float4 fuelTempDensityTint;  // x: fuelRate, y: targetTemp, z: smokeRate, w: mediumTint [-1..+1]
	float4 turbKindPhaseFlags;   // x: turbulence, y: kind, z: flickerPhase, w: intensityScale
};

struct FluidColliderGPU
{
	float4 baseGridAndRadius;  // xyz: grid-local capsule base, w: radius
	float4 velAndHeight;       // xyz: actor vel (units/s), w: capsule height
};

bool IsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeFloat(float v)
{
	return IsFiniteFloat(v) ? v : 0.0;
}

float3 SanitizeFloat3(float3 v)
{
	return float3(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z));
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

bool VirtualToAtlasCoord(int3 virtVoxel, uint3 gridBricks, Texture3D<uint> indirection, out uint3 atlasCoord)
{
	atlasCoord = uint3(0u, 0u, 0u);
	bool valid = false;
	int3 maxVoxel = int3(gridBricks * kBrickSize);
	if (all(virtVoxel >= 0) && all(virtVoxel < maxVoxel)) {
		uint3 brickCoord = uint3(virtVoxel) >> 4u;
		uint physId = indirection.Load(int4(int3(brickCoord), 0));
		if (physId != kEmptyBrickId) {
			uint3 localCoord = uint3(virtVoxel) & 15u;
			atlasCoord = PhysicalBrickOrigin(physId) + localCoord;
			valid = true;
		}
	}
	return valid;
}

float4 LoadVirtualFloat4(int3 virtVoxel, uint3 gridBricks, Texture3D<uint> indirection, Texture3D<float4> poolTex)
{
	float4 val = float4(0.0, 0.0, 0.0, 0.0);
	uint3 atlasCoord;
	if (VirtualToAtlasCoord(virtVoxel, gridBricks, indirection, atlasCoord))
		val = SanitizeFloat4(poolTex.Load(int4(int3(atlasCoord), 0)));
	return val;
}

float LoadVirtualFloat(int3 virtVoxel, uint3 gridBricks, Texture3D<uint> indirection, Texture3D<float> poolTex)
{
	float val = 0.0;
	uint3 atlasCoord;
	if (VirtualToAtlasCoord(virtVoxel, gridBricks, indirection, atlasCoord))
		val = SanitizeFloat(poolTex.Load(int4(int3(atlasCoord), 0)));
	return val;
}

// Seamless cross-brick trilinear lookup. Takes a single hardware SampleLevel tap whenever all 8
// trilinear corners stay inside the same 16^3 brick (~82% of all samples), and falls back to
// exact 8-corner virtual-grid trilinear interpolation across brick boundaries.
float4 SampleVirtualFloat4Trilinear(
	float3 virtVoxelCenterCoord,
	uint3 gridBricks,
	uint3 atlasBricks,
	Texture3D<uint> indirection,
	Texture3D<float4> poolTex,
	SamplerState linearSamp)
{
	float4 result = float4(0.0, 0.0, 0.0, 0.0);
	float3 p = virtVoxelCenterCoord - 0.5;
	int3 v0 = int3(floor(p));
	float3 f = saturate(p - float3(v0));
	int3 maxVoxel = int3(gridBricks * kBrickSize);
	bool useFastPath = false;

	if (all(v0 >= 0) && all(v0 + 1 < maxVoxel)) {
		uint3 local0 = uint3(v0) & 15u;
		if (all(local0 < 15u)) {
			useFastPath = true;
			uint3 brickCoord = uint3(v0) >> 4u;
			uint physId = indirection.Load(int4(int3(brickCoord), 0));
			if (physId != kEmptyBrickId) {
				float3 atlasPos = float3(PhysicalBrickOrigin(physId)) + float3(local0) + f + 0.5;
				float3 invAtlasDim = rcp(float3(atlasBricks * kBrickSize));
				result = SanitizeFloat4(poolTex.SampleLevel(linearSamp, atlasPos * invAtlasDim, 0.0));
			}
		}
	}

	if (!useFastPath) {
		float4 c000 = LoadVirtualFloat4(v0 + int3(0, 0, 0), gridBricks, indirection, poolTex);
		float4 c100 = LoadVirtualFloat4(v0 + int3(1, 0, 0), gridBricks, indirection, poolTex);
		float4 c010 = LoadVirtualFloat4(v0 + int3(0, 1, 0), gridBricks, indirection, poolTex);
		float4 c110 = LoadVirtualFloat4(v0 + int3(1, 1, 0), gridBricks, indirection, poolTex);
		float4 c001 = LoadVirtualFloat4(v0 + int3(0, 0, 1), gridBricks, indirection, poolTex);
		float4 c101 = LoadVirtualFloat4(v0 + int3(1, 0, 1), gridBricks, indirection, poolTex);
		float4 c011 = LoadVirtualFloat4(v0 + int3(0, 1, 1), gridBricks, indirection, poolTex);
		float4 c111 = LoadVirtualFloat4(v0 + int3(1, 1, 1), gridBricks, indirection, poolTex);

		float4 c00 = lerp(c000, c100, f.x);
		float4 c10 = lerp(c010, c110, f.x);
		float4 c01 = lerp(c001, c101, f.x);
		float4 c11 = lerp(c011, c111, f.x);
		float4 c0 = lerp(c00, c10, f.y);
		float4 c1 = lerp(c01, c11, f.y);
		result = SanitizeFloat4(lerp(c0, c1, f.z));
	}

	return result;
}

// Fast analytic 3D divergence-free curl for organic flame flicker and turbulent eddies.
float3 ProceduralCurl3D(float3 p)
{
	float3 s1 = sin(p.yzx * 1.13 + float3(0.7, 2.1, 4.3));
	float3 c1 = cos(p.zxy * 1.37 + float3(1.9, 3.7, 0.5));
	float3 s2 = sin(p.xyz * 2.29 - p.yzx * 1.71 + float3(2.4, 0.9, 5.1));
	return (s1 * c1) * 0.72 + s2 * 0.28;
}

// Physical blackbody radiation ramp: dark crimson ember -> vivid orange -> incandescent yellow-white.
float3 BlackbodyFireColor(float temp)
{
	float t = max(temp - 0.42, 0.0);
	if (t <= 1e-4)
		return float3(0.0, 0.0, 0.0);

	float intensity = t * t * (1.25 + 0.55 * t);
	float3 cRed = float3(1.0, 0.08, 0.008);
	float3 cOrange = float3(1.0, 0.38, 0.045);
	float3 cGold = float3(1.0, 0.76, 0.24);
	float3 cWhite = float3(1.0, 0.95, 0.84);

	float3 ramp = lerp(cRed, cOrange, smoothstep(0.0, 0.55, t));
	ramp = lerp(ramp, cGold, smoothstep(0.45, 1.35, t));
	ramp = lerp(ramp, cWhite, smoothstep(1.25, 2.65, t));
	return ramp * min(intensity, 18.0);
}

// Maps advected mediumTint [-1..+1] to scattering albedo:
//   -1.0 = icy pale-blue frost mist, 0.0 = carbonaceous wood smoke, +1.0 = bright white steam/waterfall mist.
float3 ComputeMediumAlbedo(float mediumTint)
{
	float3 sootSmoke = float3(0.30, 0.29, 0.28);
	float3 whiteSteam = float3(0.92, 0.94, 0.96);
	float3 frostMist = float3(0.58, 0.84, 1.00);
	if (mediumTint >= 0.0)
		return lerp(sootSmoke, whiteSteam, saturate(mediumTint));
	return lerp(sootSmoke, frostMist, saturate(-mediumTint));
}

float PhaseHenyeyGreenstein(float cosTheta, float g)
{
	float g2 = g * g;
	float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 1e-3);
	return (1.0 - g2) / (4.0 * kPi * denom * sqrt(denom));
}

float InterleavedGradientNoise(float2 pixel, uint frameIndex)
{
	float2 p = pixel + float2(float(frameIndex & 63u) * 5.588238, float(frameIndex & 63u) * 2.173913);
	return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float ToNativeDepthSV(float standardDepth)
{
#ifdef REVERSE_Z
	return 1.0 - standardDepth;
#else
	return standardDepth;
#endif
}

float ToStandardDepthSV(float rawDepth)
{
#ifdef REVERSE_Z
	return 1.0 - rawDepth;
#else
	return rawDepth;
#endif
}

float StandardDepthToLinearSV(float stdDepth, float4 cameraData)
{
	float nativeDepth = ToNativeDepthSV(stdDepth);
#ifdef REVERSE_Z
	return cameraData.w / max(nativeDepth * cameraData.z + cameraData.y, 1e-6);
#else
	return cameraData.w / max(-nativeDepth * cameraData.z + cameraData.x, 1e-6);
#endif
}

#endif  // __SPARSE_VOLUMETRICS_COMMON_HLSLI__
