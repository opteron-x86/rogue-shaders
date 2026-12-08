// DX11 SM 5.0 Input Preparation Pass for RayTracedGI.
//
// Runs once per frame before DX12 DXR / DX11 fallback passes:
//   u0: Linear pre-exposure-decoded HDR scene radiance (R11G11B10_FLOAT, sky masked to 0)
//   u1: Single-plane R32_FLOAT native depth copy (safe for DX11<->DX12 shared handle interop)
//   u2: Linear view-space depth (R16_FLOAT) saved into temporal history ring for disocclusion

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

// Mirrors RayTracedGI::RayTracedGICB in src/Features/RayTracedGI.h (416 bytes).
cbuffer RayTracedGICB : register(b1)
{
	row_major float4x4 PrevViewProjUnjittered;

	float4 CameraPosAbsAndTime;
	float4 PrevCameraPosAbsAndPad;
	float4 CameraData;

	float4 DirLightDirAndScale;
	float4 DirLightColorAndInterior;
	float4 AmbientSH_R;
	float4 AmbientSH_G;
	float4 AmbientSH_B;

	float2 TexDim;
	float2 RcpTexDim;

	float2 FrameDim;
	float2 RcpFrameDim;

	float2 TraceDim;
	float2 RcpTraceDim;

	uint2 HiZTexDim;
	uint HiZMipCount;
	uint FrameIndex;

	uint RaysPerPixel;
	uint MaxRaySteps;
	uint ActiveLightCount;
	uint InstanceCount;

	uint SharcEnabled;
	uint SharcHashCapacity;
	uint SharcMaxAgeFrames;
	uint SharcUpdateStride;

	float SharcVoxelSize;
	float SharcSceneScale;
	float SharcAccumulation;
	float SharcBounceWeight;

	uint RestirEnabled;
	uint RestirSpatialRadius;
	uint RestirHistogramBuckets;
	uint RestirTemporalHistoryMax;

	float RestirDirectWeight;
	float RestirBounceInjectWeight;
	float MaxRayDistance;
	float NormalBias;

	float GIStrength;
	float GISaturation;
	float AOPower;
	float SpecularStrength;

	float DepthFadeStart;
	float DepthFadeEnd;
	float DepthFadeScaleConst;
	float Thickness;

	float4 TerrainOriginAndScale;

	float2 TerrainHeightMinMax;
	float SkyRadianceWeight;
	float NrcBlendStrength;

	uint Flags;
	float TemporalBlend;
	float BilateralDepthSigma;
	float InteriorFallbackWeight;
};

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);

RWTexture2D<float3> OutRadiance : register(u0);
RWTexture2D<float> OutDepthR32 : register(u1);
RWTexture2D<float> OutLinearDepth : register(u2);

bool IsFiniteF(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 fullDim = uint2(TexDim);
	if (any(dtid >= fullDim))
		return;

	const float rawDepth = DepthTexture.Load(int3(dtid, 0)).x;
	const float safeDepth = IsFiniteF(rawDepth) ? rawDepth : FrameBuffer::FarPlaneDepth();
	OutDepthR32[dtid] = safeDepth;

	const float stdDepth = FrameBuffer::ToStandardDepth(safeDepth);
	if (stdDepth >= 1.0 - 1e-6) {
		OutRadiance[dtid] = 0.0;
		OutLinearDepth[dtid] = 0.0;
		return;
	}

	const float linZ = SharedData::GetScreenDepth(safeDepth);
	OutLinearDepth[dtid] = IsFiniteF(linZ) ? min(max(linZ, 0.0), 65000.0) : 0.0;

	const float3 sceneRgb = PreExposure::Decode(MainColorTexture.Load(int3(dtid, 0)).rgb);
	float3 linearRgb = max(ColorManagement::SceneToLinear(sceneRgb), 0.0);
	linearRgb = float3(
		IsFiniteF(linearRgb.r) ? linearRgb.r : 0.0,
		IsFiniteF(linearRgb.g) ? linearRgb.g : 0.0,
		IsFiniteF(linearRgb.b) ? linearRgb.b : 0.0);

	// Soft firefly clamp to keep indirect bounces energy-conserving
	const float lum = Color::RGBToLuminance(linearRgb);
	if (lum > 24.0) {
		linearRgb *= (24.0 * (1.0 + log2(lum / 24.0) * 0.25)) / max(lum, 1e-5);
	}
	OutRadiance[dtid] = linearRgb;
}
