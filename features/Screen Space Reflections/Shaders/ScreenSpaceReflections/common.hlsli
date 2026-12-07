#ifndef SSR_COMMON
#define SSR_COMMON

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

cbuffer SSRCB : register(b1)
{
	float2 TexDim;
	float2 RcpTexDim;
	float2 FrameDim;
	float2 RcpFrameDim;

	uint2 HiZTexDim;
	uint FrameIndex;
	uint ResetHistory;

	uint SpecMaxSteps;
	uint SpecMaxMips;
	float SpecThickness;
	float NormalBias;

	float BRDFBias;
	float OcclusionStrength;
	uint SpecUseDynamicCubemap;
	float SpecCubemapMult;

	float MaxTraceRoughness;
	float TemporalBlend;
	float SpatialBlurRadius;
	uint HalfRes;
};

SamplerState samplerPointClamp : register(s0);
SamplerState samplerLinearClamp : register(s1);

static const uint2 kSSRBayer2x2[4] = {
	uint2(0, 0),
	uint2(1, 1),
	uint2(1, 0),
	uint2(0, 1)
};

#endif
