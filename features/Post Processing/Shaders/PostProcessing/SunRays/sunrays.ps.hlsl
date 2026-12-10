// Native Post Processing screen-space sun and moon light shafts.
// PS_Mask extracts the depth- and cloud-occluded celestial sky disc at half resolution,
// PS_Blur smears it radially toward the light source across ping-pong half-res targets,
// and PS_Composite adds pre-exposed linear HDR shaft radiance onto the scene target.

#include "PostProcessing/fullscreen.hlsli"

#include "Common/Color.hlsli"
#include "Common/HorizonFix.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

static const uint SUNRAYS_FLAG_REVERSE_Z = 1u << 0;
static const uint SUNRAYS_FLAG_HAS_CLOUD_OCCLUSION = 1u << 1;
static const uint SUNRAYS_FLAG_HAS_VOLUMETRIC_CLOUDS = 1u << 2;
static const uint SUNRAYS_FLAG_WEIGHTED_STEPS = 1u << 3;
static const uint SUNRAYS_FLAG_USE_NOISE = 1u << 4;

SamplerState LinearSampler : register(s0);

Texture2D<float> RaysTexture : register(t0);
Texture2D<float4> SceneTexture : register(t1);
Texture2D<float> DepthTexture : register(t2);
TextureCube<float> CloudOcclusionTexture : register(t3);
Texture2D<float> VolCloudTrTexture : register(t4);

// Mirrors SunRays::SunRaysCB in src/Features/PostProcessing/SunRays.h.
cbuffer SunRaysCB : register(b1)
{
	row_major float4x4 CameraViewProjInverse : packoffset(c0);

	float2 LightUV : packoffset(c4.x);
	float2 UVScale : packoffset(c4.z);

	float2 UVMax : packoffset(c5.x);
	float BlurFactor : packoffset(c5.z);
	uint StepCount : packoffset(c5.w);

	float3 LightDirection : packoffset(c6.x);
	float LightBillboardTan : packoffset(c6.w);

	float3 RaysColor : packoffset(c7.x);
	float MaskBrightness : packoffset(c7.w);

	float MaskExponent : packoffset(c8.x);
	float RadialFalloff : packoffset(c8.y);
	float InvScreenWidth : packoffset(c8.z);
	float CompositeStepScale : packoffset(c8.w);

	float2 DepthUVScale : packoffset(c9.x);
	float2 VolCloudUVScale : packoffset(c9.z);

	uint Flags : packoffset(c10.x);
	uint3 SunRaysPad : packoffset(c10.y);
};

float SampleRays(float2 uv)
{
	return RaysTexture.SampleLevel(LinearSampler, min(saturate(uv) * UVScale, UVMax), 0);
}

float GetNoise(float2 pixel)
{
	return (Flags & SUNRAYS_FLAG_USE_NOISE) != 0u ? Random::InterleavedGradientNoise(pixel, SharedData::FrameCount) : 0.5;
}

float RadialBlur(float2 uv, float2 target, float noise)
{
	float stepInv = rcp(max(float(StepCount), 1.0));
	float shift = -stepInv * noise;
	float rays = 0.0;
	bool weightedSteps = (Flags & SUNRAYS_FLAG_WEIGHTED_STEPS) != 0u;

	[loop] for (uint i = 0u; i < StepCount; ++i)
	{
		shift += stepInv;
		float weight = 1.0;
		if (weightedSteps) {
			float decay = saturate(1.0 - shift);
			weight = decay > 0.0 ? pow(abs(decay), RadialFalloff) : 0.0;
		}
		rays += SampleRays(lerp(uv, target, shift)) * weight;
	}

	return rays * stepInv;
}

float PS_Mask(FullscreenTriangleVSOutput input) : SV_Target0
{
	float2 uv = input.TexCoord;

	uint depthW = 0u;
	uint depthH = 0u;
	DepthTexture.GetDimensions(depthW, depthH);
	if (depthW == 0u || depthH == 0u)
		return 0.0;

	int2 maxPx = int2(int(depthW) - 1, int(depthH) - 1);
	int2 depthPx = clamp(int2(saturate(uv) * DepthUVScale * float2(depthW, depthH)), int2(0, 0), maxPx);
	float depth = DepthTexture.Load(int3(depthPx, 0));

	bool isReverseZ = (Flags & SUNRAYS_FLAG_REVERSE_Z) != 0u;
	bool isSky = isReverseZ ? (depth < HorizonFix::SkyDepthThresholdReversed) : (depth > HorizonFix::SkyDepthThreshold);
	if (!isSky)
		return 0.0;

	float4 positionCS = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, 0.5, 1.0);
	float4 positionMS = mul(CameraViewProjInverse, positionCS);
	if (abs(positionMS.w) <= 1e-6)
		return 0.0;

	float3 viewPos = positionMS.xyz / positionMS.w;
	float viewLenSq = dot(viewPos, viewPos);
	if (viewLenSq <= 1e-12)
		return 0.0;

	float3 viewDirection = viewPos * rsqrt(viewLenSq);
	float cosAngle = dot(viewDirection, LightDirection);
	if (cosAngle <= 0.0)
		return 0.0;

	float tanAngleSq = max(1.0 - cosAngle * cosAngle, 0.0) / max(cosAngle * cosAngle, 1e-8);
	float radiusSq = tanAngleSq / max(LightBillboardTan * LightBillboardTan, 1e-8);
	float disc = saturate(1.0 - radiusSq);
	if (disc <= 0.0)
		return 0.0;

	float mask = MaskBrightness * pow(abs(disc), MaskExponent);

	[branch] if ((Flags & SUNRAYS_FLAG_HAS_CLOUD_OCCLUSION) != 0u)
	{
		float cloudOcc = CloudOcclusionTexture.SampleLevel(LinearSampler, viewDirection, 0);
		mask *= saturate(1.0 - cloudOcc);
	}

	[branch] if ((Flags & SUNRAYS_FLAG_HAS_VOLUMETRIC_CLOUDS) != 0u)
	{
		float volTr = VolCloudTrTexture.SampleLevel(LinearSampler, saturate(uv) * VolCloudUVScale, 0);
		mask *= saturate(volTr);
	}

	float2 edge = abs(uv * 2.0 - 1.0);
	float vignette = max(edge.x, edge.y);
	return max(mask * (1.0 - vignette * vignette), 0.0);
}

float PS_Blur(FullscreenTriangleVSOutput input) : SV_Target0
{
	float2 uv = input.TexCoord;
	return max(RadialBlur(uv, lerp(uv, LightUV, BlurFactor), GetNoise(input.Position.xy)), 0.0);
}

float4 PS_Composite(FullscreenTriangleVSOutput input) : SV_Target0
{
	float2 uv = input.TexCoord;
	float3 direction = normalize(float3(LightUV - uv, 0.035));
	float2 target = uv + direction.xy * (InvScreenWidth * float(StepCount) * CompositeStepScale);
	float rays = max(RadialBlur(uv, target, GetNoise(input.Position.xy)), 0.0);

	float3 rayRadiance = rays * Color::LinearSRGBToWorking(RaysColor);
	float3 encodedRays = PreExposure::Encode(rayRadiance);

	uint2 tid = uint2(input.Position.xy);
	float4 scene = SceneTexture[tid];
	float3 combined = clamp(scene.rgb + encodedRays, -65504.0, 65504.0);
	return float4(combined, scene.a);
}
