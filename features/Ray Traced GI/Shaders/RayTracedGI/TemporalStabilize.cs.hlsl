// DX11 SM 5.0 Bilateral Upsample & Spatio-Temporal Stabilization Pass for RayTracedGI.
//
// Serves two roles seamlessly at full resolution:
//   1. When an external denoiser callback (UniversalDenoiser, Milestone 3.2) is attached and
//      Half-Res tracing is enabled, runs depth/normal-guided bilateral upsampling (UpsampleOnly)
//      from TraceDim -> FullDim prior to external denoising.
//   2. When no external denoiser is attached, performs 3x3 depth/normal joint bilateral filtering
//      + motion-reprojected variance-clamped temporal accumulation directly from TraceDim -> FullDim
//      so RayTracedGI delivers crisp, stable GI out of the box.

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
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

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<float> SrcAoTexture : register(t2);
Texture2D<float4> SrcIlYTexture : register(t3);
Texture2D<float2> SrcIlCoCgTexture : register(t4);
Texture2D<float4> SrcSpecularTexture : register(t5);
Texture2D<float2> MotionVectorTexture : register(t6);
Texture2D<float> PrevAoTexture : register(t7);
Texture2D<float4> PrevIlYTexture : register(t8);
Texture2D<float2> PrevIlCoCgTexture : register(t9);
Texture2D<float4> PrevSpecularTexture : register(t10);
Texture2D<float> PrevDepthTexture : register(t11);

RWTexture2D<unorm float> OutAo : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

static const uint kFlagResetHistory = 1u << 5;
static const uint kFlagUpsampleOnly = 1u << 12;

bool IsFiniteF(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeF(float v)
{
	return IsFiniteF(v) ? v : 0.0;
}

float2 SanitizeF2(float2 v)
{
	return float2(SanitizeF(v.x), SanitizeF(v.y));
}

float4 SanitizeF4(float4 v)
{
	return float4(SanitizeF(v.x), SanitizeF(v.y), SanitizeF(v.z), SanitizeF(v.w));
}

float3 SafeNorm(float3 v, float3 fallback)
{
	float lsq = dot(v, v);
	return (lsq > 1e-12 && IsFiniteF(lsq)) ? (v * rsqrt(lsq)) : fallback;
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 activeDim = uint2(FrameDim);
	if (any(dtid >= activeDim))
		return;

	const float stdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(dtid, 0)).x);
	if (stdDepth >= 1.0 - 1e-6) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}

	const float centerLinZ = SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(stdDepth));
	const float3 centerN = SafeNorm(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(dtid, 0)).xy), float3(0.0, 0.0, -1.0));
	const float2 viewportUV = (float2(dtid) + 0.5) * RcpFrameDim;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 maxTrace = max(int2(TraceDim) - 1, int2(0, 0));
	const int2 centerTrace = clamp(int2(viewportUV * TraceDim), int2(0, 0), maxTrace);

	float aoSum = 0.0;
	float4 ilYSum = 0.0;
	float2 coCgSum = 0.0;
	float4 specSum = 0.0;
	float wTotal = 0.0;

	// Track neighborhood min/max for variance-clamped temporal stability
	float aoMin = 1.0, aoMax = 0.0;
	float4 yMin = 1e6, yMax = -1e6;
	float2 cMin = 1e6, cMax = -1e6;

	const float depthSigma = max(BilateralDepthSigma, 1.0);
	const bool upsampleOnly = (Flags & kFlagUpsampleOnly) != 0u;

	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			int2 tc = clamp(centerTrace + int2(ox, oy), int2(0, 0), maxTrace);
			float2 tapUV = (float2(tc) + 0.5) * RcpTraceDim;
			int2 tapFull = clamp(int2(tapUV * FrameDim), int2(0, 0), maxFull);

			float tapStdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(tapFull, 0)).x);
			if (tapStdZ >= 1.0 - 1e-6)
				continue;

			float tapLinZ = SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(tapStdZ));
			float relDiff = abs(centerLinZ - tapLinZ) / max(centerLinZ, 1.0);
			float wDepth = exp(-relDiff * depthSigma);

			float3 tapN = SafeNorm(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(tapFull, 0)).xy), centerN);
			float wNorm = pow(saturate(dot(centerN, tapN)), 12.0);
			float wSpatial = (ox == 0 && oy == 0) ? 1.0 : ((ox == 0 || oy == 0) ? 0.55 : 0.3);
			float w = wDepth * wNorm * wSpatial;

			float sAo = SrcAoTexture.Load(int3(tc, 0)).x;
			float4 sY = SrcIlYTexture.Load(int3(tc, 0));
			float2 sC = SrcIlCoCgTexture.Load(int3(tc, 0)).xy;
			float4 sS = SrcSpecularTexture.Load(int3(tc, 0));

			aoSum += sAo * w;
			ilYSum += sY * w;
			coCgSum += sC * w;
			specSum += sS * w;
			wTotal += w;

			aoMin = min(aoMin, sAo);
			aoMax = max(aoMax, sAo);
			yMin = min(yMin, sY);
			yMax = max(yMax, sY);
			cMin = min(cMin, sC);
			cMax = max(cMax, sC);
		}
	}

	float currAo;
	float4 currY;
	float2 currC;
	float4 currS;
	if (wTotal > 1e-5) {
		float invW = rcp(wTotal);
		currAo = aoSum * invW;
		currY = ilYSum * invW;
		currC = coCgSum * invW;
		currS = specSum * invW;
	} else {
		currAo = SrcAoTexture.Load(int3(centerTrace, 0)).x;
		currY = SrcIlYTexture.Load(int3(centerTrace, 0));
		currC = SrcIlCoCgTexture.Load(int3(centerTrace, 0)).xy;
		currS = SrcSpecularTexture.Load(int3(centerTrace, 0));
		aoMin = aoMax = currAo;
		yMin = yMax = currY;
		cMin = cMax = currC;
	}

	// Skip temporal blend when running in upsample-only mode (before external UniversalDenoiser)
	if (!upsampleOnly && (Flags & kFlagResetHistory) == 0u && TemporalBlend > 1e-3) {
		float2 mv = MotionVectorTexture.Load(int3(dtid, 0)).xy;
		float2 prevUV = viewportUV + mv;
		if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
			int2 prevPx = clamp(int2(prevUV * FrameDim), int2(0, 0), maxFull);
			float prevLinZ = PrevDepthTexture.Load(int3(prevPx, 0)).x;
			float relDiff = abs(centerLinZ - prevLinZ) / max(centerLinZ, 1.0);
			if (prevLinZ > 0.0 && relDiff < 0.08) {
				float2 texScale = FrameDim * RcpTexDim;
				float2 histUV = prevUV * texScale;
				float prevAo = clamp(PrevAoTexture.SampleLevel(SamplerLinearClamp, histUV, 0.0).x, aoMin, aoMax);
				float4 prevY = clamp(PrevIlYTexture.SampleLevel(SamplerLinearClamp, histUV, 0.0), yMin, yMax);
				float2 prevC = clamp(PrevIlCoCgTexture.SampleLevel(SamplerLinearClamp, histUV, 0.0).xy, cMin, cMax);
				float4 prevS = PrevSpecularTexture.SampleLevel(SamplerLinearClamp, histUV, 0.0);

				float alpha = saturate(TemporalBlend * (1.0 - smoothstep(0.02, 0.08, relDiff)));
				currAo = lerp(currAo, prevAo, alpha);
				currY = lerp(currY, prevY, alpha);
				currC = lerp(currC, prevC, alpha);
				currS = lerp(currS, prevS, alpha * 0.75);
			}
		}
	}

	OutAo[dtid] = saturate(SanitizeF(currAo));
	OutIlY[dtid] = SanitizeF4(currY);
	OutIlCoCg[dtid] = SanitizeF2(currC);
	OutSpecular[dtid] = SanitizeF4(max(currS, 0.0));
}
