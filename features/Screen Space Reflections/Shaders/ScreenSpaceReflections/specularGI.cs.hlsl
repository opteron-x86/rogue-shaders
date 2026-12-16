// Hi-Z hierarchical specular ray march for lightweight screen-space reflections.
// Uses CS v2.0.3's shared HiZPyramid (closest depth in .y) for coarse mip skipping
// and full-res scene depth for fine mips (0-1). Zero external denoiser dependencies.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.  (Hi-Z ray march)
// SPDX-License-Identifier: MIT

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "ScreenSpaceReflections/common.hlsli"
#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<float4> ScreenColorTexture : register(t2);
Texture2D<float2> HiZPyramidTexture : register(t3);
Texture2D<float3> ColorPyramidTexture : register(t7);
#if defined(DYNAMIC_CUBEMAPS)
#	define ROOM_PROBES_ONLY
#	include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	undef ROOM_PROBES_ONLY
TextureCube<float3> EnvTexture : register(t4);
TextureCube<float3> EnvReflectionsTexture : register(t5);
#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_PROBE_REGISTER t6
#		include "Skylighting/Skylighting.hlsli"
#	endif
#endif

RWTexture2D<float4> OutSpecRadiance : register(u0);

#if defined(SSR_HYBRID)
// The DX11 fallback in u0 remains complete even if a TLAS build fails.
// Keep hit confidence separate from the roughness-based traceWeight.
RWTexture2D<float4> OutRawTrace : register(u1);
RWTexture2D<float> OutRayDepth : register(u2);
RWTexture2D<uint> OutRaySurface : register(u3);
#endif

SamplerState LinearSampler : register(s1);

static const float DenoiserMaxExposedLuminance = 16.0;
static const float ColorPyramidMaxMip = 4.0;
static const float HitFootprintScale = 4.0 / 3.0;

float3 ClampDenoiserRadiance(float3 radiance)
{
	const float maxLuminance = DenoiserMaxExposedLuminance * PreExposure::InverseScale;
	const float luminance = Color::RGBToLuminance(radiance);
	return luminance > maxLuminance ? radiance * (maxLuminance / luminance) : radiance;
}

///////////////////////////////////////////////////////////////////////////////
// Importance sampling helpers
///////////////////////////////////////////////////////////////////////////////

float3 ImportanceSampleGGX(float2 E, float a2)
{
	float Phi = 2 * Math::PI * E.x;
	float CosTheta = sqrt((1 - E.y) / (1 + (a2 - 1) * E.y));
	float SinTheta = sqrt(1 - CosTheta * CosTheta);

	float3 H;
	H.x = SinTheta * cos(Phi);
	H.y = SinTheta * sin(Phi);
	H.z = CosTheta;

	return H;
}

float2 Hammersley16(uint Index, uint NumSamples, uint2 Random)
{
	float E1 = frac((float)Index / NumSamples + float(Random.x) * (1.0 / 65536.0));
	float E2 = float((reversebits(Index) >> 16) ^ Random.y) * (1.0 / 65536.0);
	return float2(E1, E2);
}

float GetSpecularOcclusionFromAmbientOcclusion(float NdotV, float ao, float roughness)
{
	return saturate(pow(abs(NdotV + ao), exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
}

void GetNormalRoughness(uint2 dtid, out float3 normal, out float roughness)
{
	float3 normalGlossiness = NormalRoughnessTexture[dtid];
	normal = GBuffer::DecodeNormal(normalGlossiness.xy);
	roughness = 1.0f - normalGlossiness.z;
}

float3x3 CreateSpecTBN(float3 N)
{
	float3 U;
	if (abs(N.z) > 0.0) {
		float k = sqrt(N.y * N.y + N.z * N.z);
		U.x = 0.0;
		U.y = -N.z / k;
		U.z = N.y / k;
	} else {
		float k = sqrt(N.x * N.x + N.y * N.y);
		U.x = N.y / k;
		U.y = -N.x / k;
		U.z = 0.0;
	}

	float3x3 TBN;
	TBN[0] = U;
	TBN[1] = cross(N, U);
	TBN[2] = N;
	return transpose(TBN);
}

///////////////////////////////////////////////////////////////////////////////
// Noise generation & reflection sampling
///////////////////////////////////////////////////////////////////////////////

float2 SampleRandomVector2DBaked(uint2 pixel)
{
	int3 seed = int3(pixel.xy, 0);
	seed.z = Random::pcg3d(int3(seed.xy, SharedData::FrameCount)).x;
	uint2 xi = Random::pcg3d(seed).xy / 0x10000;
	float2 E = Hammersley16(0, 1, xi);
	E.y = lerp(E.y, 0, BRDFBias);
	return E;
}

float3 SampleReflectionVector(float3 view_direction, float3 normal, float roughness, int2 dispatch_thread_id)
{
	if (roughness < 0.001f) {
		return reflect(view_direction, normal);
	}
	float3x3 tbn_transform = CreateSpecTBN(normal);
	float3 view_direction_tbn = mul(-view_direction, tbn_transform);
	float2 u = SampleRandomVector2DBaked(dispatch_thread_id);
	float3 sampled_normal_tbn = ImportanceSampleGGX(u, roughness * roughness * roughness * roughness);
	float3 reflected_direction_tbn = reflect(-view_direction_tbn, sampled_normal_tbn);
	float3x3 inv_tbn_transform = transpose(tbn_transform);
	return mul(reflected_direction_tbn, inv_tbn_transform);
}

///////////////////////////////////////////////////////////////////////////////
// Hi-Z ray march (backed by native CS HiZPyramid for mip >= 2)
///////////////////////////////////////////////////////////////////////////////

#define SSRT_FLOAT_MAX 3.402823466e+38
#define HIZ_MAX_ITERATIONS SpecMaxSteps
#define HIZ_MIN_MIP 0
#define SSRT_DEPTH_HIERARCHY_MAX_MIP (SpecMaxMips - 1)

float3 ProjectPosition(float3 origin, float4x4 mat)
{
	float4 projected = mul(mat, float4(origin, 1));
	projected.xyz /= projected.w;
	projected.xy = 0.5 * projected.xy + 0.5;
	projected.y = (1 - projected.y);
	projected.z = FrameBuffer::ToStandardDepth(projected.z);
	return projected.xyz;
}

float3 ProjectDirection(float3 origin, float3 direction, float3 screen_space_origin, float4x4 mat)
{
	float3 offsetted = ProjectPosition(origin + direction, mat);
	return offsetted - screen_space_origin;
}

float3 InvProjectPosition(float3 coord, float4x4 mat)
{
	coord.y = (1 - coord.y);
	coord.xy = 2 * coord.xy - 1;
	coord.z = FrameBuffer::ToNativeDepth(coord.z);
	float4 projected = mul(mat, float4(coord, 1));
	projected.xyz /= projected.w;
	return projected.xyz;
}

float2 SSRT_GetMipResolution(float2 screen_dimensions, int mip_level)
{
	return screen_dimensions * exp2(-float(mip_level));
}

// Returns closest depth in Standard-Z [0..1] (0 near, 1 far) for the requested mip cell.
// Mip 0 reads full-res scene depth; mip 1 reduces a 2x2 quad in-place; mip >= 2 samples
// CS v2.0.3's shared HiZPyramid (4x4 base in mip 0, closest depth stored in .y).
float SSRT_LoadDepth(int2 pixel_coordinate, int mip)
{
	const int2 maxCoord = max(int2(FrameDim) - 1, int2(0, 0));
	float rawDepth;
	if (mip == 0) {
		rawDepth = DepthTexture.Load(int3(clamp(pixel_coordinate, int2(0, 0), maxCoord), 0)).x;
	} else if (mip == 1) {
		const int2 base = pixel_coordinate << 1;
		float d0 = DepthTexture.Load(int3(clamp(base + int2(0, 0), int2(0, 0), maxCoord), 0)).x;
		float d1 = DepthTexture.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maxCoord), 0)).x;
		float d2 = DepthTexture.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maxCoord), 0)).x;
		float d3 = DepthTexture.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maxCoord), 0)).x;
#ifdef REVERSE_Z
		rawDepth = max(max(d0, d1), max(d2, d3));
#else
		rawDepth = min(min(d0, d1), min(d2, d3));
#endif
	} else {
		const int hizMip = mip - 2;
		const int2 hizMax = max(int2(HiZTexDim) >> hizMip, int2(1, 1)) - 1;
		rawDepth = HiZPyramidTexture.Load(int3(clamp(pixel_coordinate, int2(0, 0), hizMax), hizMip)).y;
	}
	return FrameBuffer::ToStandardDepth(rawDepth);
}

float3 SSRT_ScreenSpaceToViewSpace(float3 screen_space_position)
{
	return InvProjectPosition(screen_space_position, FrameBuffer::CameraProjInverse);
}

void SSRT_InitialAdvanceRay(float3 origin,
	float3 direction,
	float3 inv_direction,
	float2 current_mip_resolution,
	float2 current_mip_resolution_inv,
	float2 floor_offset,
	float2 uv_offset,
	out float3 position,
	out float current_t)
{
	float2 current_mip_position = current_mip_resolution * origin.xy;
	float2 xy_plane = floor(current_mip_position) + floor_offset;
	xy_plane = xy_plane * current_mip_resolution_inv + uv_offset;
	float2 t = xy_plane * inv_direction.xy - origin.xy * inv_direction.xy;
	current_t = min(t.x, t.y);
	position = origin + current_t * direction;
}

bool SSRT_AdvanceRay(float3 origin,
	float3 direction,
	float3 inv_direction,
	float2 current_mip_position,
	float2 current_mip_resolution_inv,
	float2 floor_offset,
	float2 uv_offset,
	float surface_z,
	inout float3 position,
	inout float current_t)
{
	float2 xy_plane = floor(current_mip_position) + floor_offset;
	xy_plane = xy_plane * current_mip_resolution_inv + uv_offset;
	float3 boundary_planes = float3(xy_plane, surface_z);

	float3 t = boundary_planes * inv_direction - origin * inv_direction;
	t.z = direction.z > 0 ? t.z : SSRT_FLOAT_MAX;

	float t_min = min(min(t.x, t.y), t.z);
	bool above_surface = surface_z > position.z;
	bool skipped_tile = asuint(t_min) != asuint(t.z) && above_surface;
	current_t = above_surface ? t_min : current_t;
	position = origin + current_t * direction;

	return skipped_tile;
}

float3 SSRT_HierarchicalRaymarch(float3 origin,
	float3 direction,
	float2 screen_size,
	int most_detailed_mip,
	uint max_traversal_intersections,
	out bool valid_hit)
{
	const float3 inv_direction = abs(direction) > float(1.0e-12) ? float(1.0) / direction : SSRT_FLOAT_MAX;

	int current_mip = most_detailed_mip;
	float2 current_mip_resolution = SSRT_GetMipResolution(screen_size, current_mip) * FrameBuffer::DynamicResolutionParams1.xy;
	float2 current_mip_resolution_inv = rcp(current_mip_resolution);

	float2 uv_offset = 0.005 * exp2(most_detailed_mip) / (screen_size * FrameBuffer::DynamicResolutionParams1.xy);
	uv_offset = direction.xy < 0 ? -uv_offset : uv_offset;

	float2 floor_offset = direction.xy < 0 ? 0 : 1;

	float current_t;
	float3 position;
	SSRT_InitialAdvanceRay(origin, direction, inv_direction, current_mip_resolution, current_mip_resolution_inv, floor_offset, uv_offset, position, current_t);

	uint num_iters = 0;
	while (num_iters < max_traversal_intersections && current_mip >= most_detailed_mip) {
		if (any(position.xy > float2(1.0, 1.0)) || any(position.xy < float2(0.0, 0.0)))
			break;
		if (position.z > float(1.0) - float(1.0e-6))
			break;

		float2 current_mip_position = current_mip_resolution * position.xy;
		float surface_z = SSRT_LoadDepth(int2(current_mip_position), current_mip);
		bool skipped_tile = SSRT_AdvanceRay(origin, direction, inv_direction, current_mip_position, current_mip_resolution_inv, floor_offset, uv_offset, surface_z, position, current_t);
		bool nextMipIsOutOfRange = skipped_tile && (current_mip >= int(SSRT_DEPTH_HIERARCHY_MAX_MIP));
		if (!nextMipIsOutOfRange) {
			current_mip += skipped_tile ? 1 : -1;
			current_mip_resolution *= skipped_tile ? 0.5 : 2;
			current_mip_resolution_inv *= skipped_tile ? 2 : 0.5;
		}
		++num_iters;
	}

	bool left_screen = any(position.xy >= 1.0) || any(position.xy < 0.0) || position.z >= 1.0 - 1e-6 || position.z < 0.0;
	valid_hit = current_mip < most_detailed_mip && !left_screen;
	return position;
}

///////////////////////////////////////////////////////////////////////////////
// Hit validation
///////////////////////////////////////////////////////////////////////////////

float SSRT_ValidateHit(float3 hit,
	float2 uv,
	float3 view_space_ray_origin,
	float2 screen_size,
	float depth_buffer_thickness,
	out float occlusion,
	out bool isBackfaceHit)
{
	occlusion = 1.0f;
	isBackfaceHit = false;

	if ((hit.x < 0.0f) || (hit.y < 0.0f) || (hit.x >= 1.0f) || (hit.y >= 1.0f)) {
		return 0.0f;
	}

	int2 texel_coords = int2(screen_size * hit.xy * FrameBuffer::DynamicResolutionParams1.xy);
	float surface_z = SSRT_LoadDepth(texel_coords, 0);
	if (surface_z >= 1.0 - 1e-6) {
		return 0.0f;
	}

	float3 view_space_surface = SSRT_ScreenSpaceToViewSpace(float3(hit.xy, surface_z));
	float3 view_space_hit = SSRT_ScreenSpaceToViewSpace(hit);
	float distance = length(view_space_surface - view_space_hit);
	float3 view_space_ray_direction = view_space_hit - view_space_ray_origin;

	float confidence = 1.0f - smoothstep(0.0f, depth_buffer_thickness, distance);
	confidence *= confidence;

	float3 hit_normalVS = GBuffer::DecodeNormal(NormalRoughnessTexture[texel_coords].xy);
	if (dot(hit_normalVS, view_space_ray_direction) > 0.0) {
		occlusion = 1.0 - confidence;
		isBackfaceHit = true;
		return 0.0f;
	}

	float2 render_size = screen_size * FrameBuffer::DynamicResolutionParams1.xy;
	float2 manhattan_dist = abs(hit.xy - uv);
	if ((manhattan_dist.x < (2.0f / render_size.x)) && (manhattan_dist.y < (2.0f / render_size.y))) {
		occlusion = 1.0 - confidence;
		return 0.0f;
	}

	// Smoothly fade screen-edge hits into cubemap fallback to avoid hard border seams.
	float2 edgeDist = min(hit.xy, 1.0 - hit.xy);
	float edgeFade = saturate(min(edgeDist.x, edgeDist.y) * 16.0);
	confidence *= edgeFade;

	return confidence;
}

///////////////////////////////////////////////////////////////////////////////
// Main
///////////////////////////////////////////////////////////////////////////////

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	uint2 screen_size = uint2(SharedData::BufferDim.xy);
	const float2 depth_screen_size = float2(screen_size);
	const uint2 activeScreenSize = max(uint2(FrameDim), uint2(1, 1));

	uint2 fullResCoords;
	uint2 outPixelPos;

#if defined(SSR_HALF)
	const uint2 outDim = (activeScreenSize + 1u) >> 1;
	if (any(DTid.xy >= outDim))
		return;
	const uint2 subOffset = kSSRBayer2x2[FrameIndex & 3u];
	fullResCoords = min(DTid.xy * 2u + subOffset, activeScreenSize - 1u);
	outPixelPos = DTid.xy;
#else
	if (any(DTid.xy >= activeScreenSize))
		return;
	fullResCoords = DTid.xy;
	outPixelPos = DTid.xy;
#endif

	float rawDepth = DepthTexture[fullResCoords].x;
#if defined(SSR_HYBRID)
	OutRayDepth[outPixelPos] = rawDepth;
#endif
	float depth = FrameBuffer::ToStandardDepth(rawDepth);
	if (depth >= 1.0 - 1e-6) {
#if defined(SSR_HYBRID)
		OutRaySurface[outPixelPos] = 1023u << 20;
#endif
		OutSpecRadiance[outPixelPos] = 0;
		return;
	}

	float3 normalVS;
	float roughness;
	GetNormalRoughness(fullResCoords, normalVS, roughness);
	roughness = clamp(roughness, 0.02f, 1.0f);

	const float traceWeight = saturate((MaxTraceRoughness - roughness) * 10.0);
	if (traceWeight <= 0.0) {
#if defined(SSR_HYBRID)
		OutRaySurface[outPixelPos] = 1023u << 20;
#endif
		OutSpecRadiance[outPixelPos] = 0;
		return;
	}

	float2 uv = float2(fullResCoords + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;

	float3 screen_uv_space_ray_origin = float3(uv, depth);
	float3 view_space_ray = InvProjectPosition(screen_uv_space_ray_origin, FrameBuffer::CameraProjInverse);
	float3 view_space_surface_normal = normalVS;
	float3 view_space_ray_direction = normalize(view_space_ray);

#if defined(DYNAMIC_CUBEMAPS)
	float3 unbiased_view_space_ray = view_space_ray;
#endif

	view_space_ray += view_space_surface_normal * NormalBias * view_space_ray.z * GAME_UNIT_TO_M;

	float3 view_space_reflected_direction = SampleReflectionVector(view_space_ray_direction, view_space_surface_normal, roughness, int2(fullResCoords));
	screen_uv_space_ray_origin = ProjectPosition(view_space_ray, FrameBuffer::CameraProj);
	float3 screen_space_ray_direction = ProjectDirection(view_space_ray, view_space_reflected_direction, screen_uv_space_ray_origin, FrameBuffer::CameraProj);

	bool valid_hit = false;
	float thickness = SpecThickness + roughness * 10.0;
	float3 hit = SSRT_HierarchicalRaymarch(screen_uv_space_ray_origin,
		screen_space_ray_direction,
		depth_screen_size,
		HIZ_MIN_MIP,
		HIZ_MAX_ITERATIONS,
		valid_hit);

	float occlusion = 1.0f;
	bool isBackfaceHit = false;
	float confidence = 0.0f;
	if (valid_hit && all(isfinite(hit))) {
		confidence = SSRT_ValidateHit(hit, uv, view_space_ray, depth_screen_size, thickness, occlusion, isBackfaceHit);
	}
#if defined(SSR_HYBRID)
	const float hitConfidence = confidence;
#endif
	confidence *= traceWeight;

	float3 sampleColor = 0;
	if (confidence > 0.0f) {
		const float2 hitUV = hit.xy * FrameBuffer::DynamicResolutionParams1.xy;
		sampleColor = ColorManagement::SceneToLinear(PreExposure::Decode(ScreenColorTexture.SampleLevel(LinearSampler, hitUV, 0).xyz));
		const float2 renderSize = depth_screen_size * FrameBuffer::DynamicResolutionParams1.xy;
		const float footprint = 1.0 + HitFootprintScale * length((hit.xy - uv) * renderSize) * roughness * roughness;
		const float lod = log2(footprint);
		[branch] if (lod > 0.0)
		{
			const float3 prefiltered = ColorPyramidTexture.SampleLevel(LinearSampler, hitUV, clamp(lod - 1.0, 0.0, ColorPyramidMaxMip));
			sampleColor = lerp(sampleColor, prefiltered, saturate(lod));
		}
		sampleColor *= SharedData::ssrSettings.SpecularMult;
	}

#if defined(SSR_HYBRID)
	// Pack the actual Bayer receiver. A 10-bit octahedral normal leaves
	// enough room for the G-buffer gloss without another full-size copy.
	float3 normalWS = mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz;
	uint2 oct = uint2(saturate(GBuffer::EncodeNormal(normalWS)) * 1023.0 + 0.5);
	OutRaySurface[outPixelPos] = oct.x | (oct.y << 10) | (uint(roughness * 1023.0 + 0.5) << 20);
#endif

#if defined(DYNAMIC_CUBEMAPS)
	if (SpecUseDynamicCubemap != 0 && (confidence < 0.999f)) {
		float3 world_space_reflected_direction = mul(FrameBuffer::CameraViewInverse, float4(reflect(view_space_ray_direction, view_space_surface_normal), 0)).xyz;
		[branch] if (SharedData::cubemapCreatorSettings.RoomProbeCount != 0)
		{
			float3 receiverWS = mul(FrameBuffer::CameraViewInverse, float4(unbiased_view_space_ray, 1)).xyz;
			float roomConfidence;
			world_space_reflected_direction = DynamicCubemaps::ParallaxCorrectReflectionRay(receiverWS,
				world_space_reflected_direction, SharedData::cubemapCreatorSettings.ProbeOriginWS, roomConfidence);
		}
		const float envLevel = roughness * 8.0;
		float3 biased_view_space_ray_direction = normalize(view_space_ray);
		const float NdotV = saturate(dot(biased_view_space_ray_direction, view_space_surface_normal));
		float3 envSampleRaw = EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
		float3 envColor;

		[branch] if (SharedData::InInterior)
		{
			envColor = ColorManagement::SceneToLinear(envSampleRaw);
		}
		else
		{
#	if defined(SKYLIGHTING)
			float3 world_space_normal = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);
			float3 positionMS = mul(FrameBuffer::CameraViewInverse, float4(unbiased_view_space_ray, 1)).xyz;
			float3 world_space_view = -normalize(positionMS);

			sh2 skylightingSH = Skylighting::Sample(Skylighting::ClampToArrayHeight(positionMS), world_space_reflected_direction);
			float fadeOutFactor = Skylighting::GetHorizontalFadeOutFactor(positionMS);
			float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSH, SphericalHarmonics::FauxSpecularLobe(world_space_normal, world_space_view, roughness), fadeOutFactor);
#	endif

#	if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				uint dalcMode = SharedData::iblSettings.DALCMode;

				if (dalcMode >= 2) {
					float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
					float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(world_space_reflected_direction)))) * Color::ReflectionNormalisationScale;
					envColor = (envSampleRaw / max(envLum, 0.001)) * directionalAmbientColorSpecular * SharedData::iblSettings.DALCAmount;
				} else {
					float3 ratio = ImageBasedLighting::GetIBLRatio();
					envColor = envSampleRaw * ratio * SharedData::iblSettings.EnvIBLScale;
				}

				float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
				float3 skyColor = max(fullSample - envSampleRaw, 0) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
				skyColor *= skylightingSpecular;
#		endif
				envColor = ColorManagement::SceneToLinear(envColor + skyColor);
			} else
#	endif
			{
				float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(world_space_reflected_direction)))) * Color::ReflectionNormalisationScale;
#	if defined(SKYLIGHTING)
				float3 fullIrradiance = 0;
				if (skylightingSpecular > 0.0) {
					float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
					float fullLum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
					fullIrradiance = ColorManagement::SceneToLinear((fullSample / max(fullLum, 0.001)) * directionalAmbientColorSpecular);
				}

				float3 envIrradiance = 0;
				if (skylightingSpecular < 1.0) {
					float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
					float dalcScaled = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColorSpecular, skylightingSpecular);
					envIrradiance = ColorManagement::SceneToLinear((envSampleRaw / max(envLum, 0.001)) * dalcScaled);
				}

				envColor = lerp(envIrradiance, fullIrradiance, skylightingSpecular);
#	else
				float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
				float fullLum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
				envColor = ColorManagement::SceneToLinear((fullSample / max(fullLum, 0.001)) * directionalAmbientColorSpecular);
#	endif
			}
		}

		envColor *= SpecCubemapMult;
		float ao = lerp(1.0, occlusion, OcclusionStrength);
		ao = GetSpecularOcclusionFromAmbientOcclusion(NdotV, ao, roughness);
		envColor *= ao;
		sampleColor.xyz = lerp(envColor, sampleColor.xyz, confidence);
	}
#endif

	const float3 safeColor = all(isfinite(sampleColor)) ? ClampDenoiserRadiance(max(sampleColor, 0.0)) : 0.0;
#if defined(SSR_HYBRID)
	OutRawTrace[outPixelPos] = float4(safeColor, hitConfidence);
#endif
	OutSpecRadiance[outPixelPos] = float4(safeColor, traceWeight);
}
