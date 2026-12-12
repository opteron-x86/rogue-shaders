
#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

#if defined(ADAPTIVE_VRS) || defined(ADAPTIVE_VRS_FP16)
#	include "AdaptiveVRS/AdaptiveVRS.hlsli"
#endif

#if defined(ADAPTIVE_VRS) && !defined(ADAPTIVE_VRS_DISABLE_FP16) && !defined(ADAPTIVE_VRS_FP16)
#	define ADAPTIVE_VRS_FP16
#endif

#if defined(ADAPTIVE_VRS_FP16)
#	define VRS_COL_F1 vrs_half
#	define VRS_COL_F3 vrs_half3
#	define VRS_COL_ZERO3 vrs_half3(0.0, 0.0, 0.0)
#	define VRS_TO_COL1(x) AdaptiveVRS::ToHalf(x)
#	define VRS_TO_COL3(x) AdaptiveVRS::ToHalf3(x)
#else
#	define VRS_COL_F1 float
#	define VRS_COL_F3 float3
#	define VRS_COL_ZERO3 float3(0.0, 0.0, 0.0)
#	define VRS_TO_COL1(x) ((float)(x))
#	define VRS_TO_COL3(x) ((float3)(x))
#endif

Texture2D<float3> SpecularTexture : register(t0);
Texture2D<unorm float3> AlbedoTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float3> MasksTexture : register(t3);
Texture2D<unorm float> Masks2Texture : register(t9);

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float4> NormalTAAMaskSpecularMaskRW : register(u1);
RWTexture2D<float2> MotionVectorsRW : register(u2);

// 24/32-bit depth: TerrainBlending or ReverseZ -> R32_FLOAT (no unorm),
// otherwise R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t4);
#endif

#if defined(DYNAMIC_CUBEMAPS) || defined(LIGHT_LIMIT_FIX)
Texture2D<float3> ReflectanceTexture : register(t5);
#endif
#if defined(DYNAMIC_CUBEMAPS) || defined(LIGHT_LIMIT_FIX) || defined(WATER_EFFECTS)
SamplerState LinearSampler : register(s0);
#endif

#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t6);
TextureCube<float3> EnvReflectionsTexture : register(t7);
#endif

#if defined(LIGHT_LIMIT_FIX)
#	include "Common/LTC.hlsli"

cbuffer LTCAreaLightsCB : register(b0)
{
	uint AreaLightCount;
	uint EnableLTCAreaLights;
	float LTCAreaLightIntensity;
	uint NativeRoomMask;  // One bit per native light. Zero for the standard catalog.
	float4 NativeRoomProjection[32 * 3];
	float4 NativeLightBounds[32];  // Camera-relative center and squared conservative reach.
};

// Keep a light visible through a doorway without spilling into the next room. Test the
// receiver, independent of the camera room, before the more expensive LTC integration.
float NativeAreaVisibility(uint areaIdx, float3 positionWS)
{
	// Standard catalogs use zero bounds and may use all 256 area-light slots.
	float visibility = 1.0;
	[branch] if (areaIdx < 32u && NativeLightBounds[0].w > 0.0) {
		const float4 bounds = NativeLightBounds[areaIdx];
		const float3 relative = positionWS - bounds.xyz;
		if (dot(relative, relative) > bounds.w) {
			visibility = 0.0;
		} else if ((NativeRoomMask & (1u << areaIdx)) != 0u) {
			const uint row = 3u * areaIdx;
			const float4 receiver = float4(positionWS, 1.0);
			const float3 local = abs(float3(
				dot(NativeRoomProjection[row], receiver),
				dot(NativeRoomProjection[row + 1], receiver),
				dot(NativeRoomProjection[row + 2], receiver)));
			visibility = 1.0 - smoothstep(1.0, 1.04, max(local.x, max(local.y, local.z)));
		} else {
			// A finite plane projects an open-edged shadow in light-relative coordinates.
			// q = 1 at the wall. A soft penumbra grows with distance behind it.
			const uint row = 3u * areaIdx;
			const float4 plane = NativeRoomProjection[row];
			const float q = dot(plane.xyz, relative);
			[branch] if (q > 1.0)
			{
				const float4 u = NativeRoomProjection[row + 1];
				const float4 v = NativeRoomProjection[row + 2];
				const float margin = q - max(abs(dot(u.xyz, relative)), abs(dot(v.xyz, relative)));
				const float width = 0.035 + plane.w * (q - 1.0);
				const float covered = smoothstep(-width, width, margin) * saturate((q - 1.0) * u.w);
				visibility = 1.0 - covered * v.w;
			}
		}
	}
	return visibility;
}

StructuredBuffer<LTC::AreaLightData> AreaLights : register(t29);
Texture2D<float4> LTC_Mat : register(t75);
Texture2D<float2> LTC_Amp : register(t124);
#endif

#if defined(ADAPTIVE_VRS)
// Mirrors AdaptiveVRS::CompositeCB in src/Features/AdaptiveVRS.h (32 bytes).
cbuffer AdaptiveVRSCompositeCB : register(b1)
{
	uint VrsFlags;  // bit0=Enabled, bit1=ShowDebugHeatmap, bit2=EnableFP16FastPath
	uint2 VrsTileDim;
	float VrsDepthThreshold;

	float VrsNormalDotThreshold;
	float VrsLumaGuard;
	float VrsRoughnessGuard;
	uint VrsPad0;
};

Texture2D<uint> ShadingRateTexture : register(t25);

// Coherent 8x8 threadgroup exchange (~2.25 KB): every 2x2 block lies inside one 8x8 group and one 16x16 VRS tile.
groupshared float4 gsVrsDepthNormal[64];  // x = FP32 linearDepth, yzw = FP32 normalWS
groupshared float2 gsVrsLumaSky[64];      // x = base scene luminance, y = isSky (1.0 or 0.0)
groupshared float3 gsVrsDeltaScene[64];   // anchor (finalScene - baseScene) for albedo-preserving neighbor fill
#endif

#if defined(CAPSULE_SHADOWS)
Texture2D<unorm float2> CapsuleOcclusionTexture : register(t24);

float2 UpsampleCapsuleOcclusion(uint2 pixel)
{
	uint2 size;
	CapsuleOcclusionTexture.GetDimensions(size.x, size.y);
	if (size.x == 0 || size.y == 0)
		return 0.0;
	uint2 base = pixel >> 1;
	uint2 span = pixel & 1;
	float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixel]);

	float2 occlusion = 0.0;
	float totalWeight = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		uint2 offset = uint2(i & 1, i >> 1);
		if (any(offset > span))
			continue;
		uint2 texel = min(base + offset, size - 1);
		float tapDepth = SharedData::GetScreenDepth(DepthTexture[texel * 2]);
		float difference = abs(tapDepth - centerDepth) / max(centerDepth * 0.02, 1.0);
		float weight = exp2(-difference * difference) + 1e-4;
		occlusion += CapsuleOcclusionTexture[texel] * weight;
		totalWeight += weight;
	}
	return occlusion / totalWeight;
}
#endif

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t21
#	define SKYLIGHTING_ZENITH_REGISTER t22
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(SSGI) || defined(RADIANCE_CASCADES_GI) || defined(RAY_TRACED_GI)
Texture2D<float4> SsgiAoTexture : register(t10);
Texture2D<float4> SsgiYTexture : register(t11);
Texture2D<float4> SsgiCoCgTexture : register(t12);
Texture2D<float4> SsgiSpecularTexture : register(t13);

void SampleSSGI(uint2 pixCoord, float3 normalWS, out float ao, out float3 il)
{
	ao = 1 - SsgiAoTexture[pixCoord].x;
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	// Guard ZH3 hallucination against zero SH (unbound t11, sky, or far-fade pixels) to prevent normalize(0)/div-by-0 NaNs on DXVK/Proton.
	float ssgiIlY = 0.0;
	if (ssgiIlYSh.x > 1e-6) {
		ssgiIlY = (dot(ssgiIlYSh.yzw, ssgiIlYSh.yzw) > 1e-12) ?
		              SphericalHarmonics::SHHallucinateZH3Irradiance(ssgiIlYSh, normalWS) :
		              max(0.0, SphericalHarmonics::FuncProductIntegral(ssgiIlYSh, SphericalHarmonics::EvaluateCosineLobe(normalWS)));
	}
	float2 ssgiIlCoCg = SsgiCoCgTexture[pixCoord].xy;
	il = max(0, Color::YCoCgToRGB(float3(ssgiIlY, ssgiIlCoCg)));
}

void SampleSSGISpecular(uint2 pixCoord, sh2 lobe, inout float ao, out float3 il, in float3 normal, in float3 view, in float roughness)
{
	float NdotV = dot(normal, view);
	float alpha = roughness * roughness;
	ao = SpecularOcclusion(saturate(NdotV), alpha, ao);

	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	float ssgiIlY = SphericalHarmonics::FuncProductIntegral(ssgiIlYSh, lobe);
	float2 ssgiIlCoCg = SsgiCoCgTexture[pixCoord].xy;

	// pi to compensate for the /pi in specularLobe
	// i don't think there really should be a 1/PI but without it the specular is too strong
	// reflectance being ambient reflectance doesn't help either
	il = max(0, Color::YCoCgToRGB(float3(ssgiIlY, ssgiIlCoCg / Math::PI)));

	// HQ spec
	float4 hq_spec = SsgiSpecularTexture[pixCoord];
	ao *= 1 - hq_spec.a;
	il += hq_spec.rgb;
}
#endif

#if defined(SSR)
Texture2D<float4> SsrTexture : register(t23);
#endif

#if defined(IBL)
#	if !defined(DYNAMIC_CUBEMAPS)
#		undef IBL
#	else
#		define IBL_DEFERRED
#		include "IBL/IBL.hlsli"
#	endif
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
// t16 TexApLut, t17 TexApShadow, t18 TexVolTr, t19 TexVolLum, t20 TexShadowVolume, s1 SampSv
#	include "PhysicalSky/Common.hlsli"
#endif

#if defined(WATER_EFFECTS)
// t58 WaterSWENormals, t59 WaterSWEParams, t65 WaterCaustics
#	include "WaterEffects/WaterCaustics.hlsli"
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint3 groupID : SV_GroupID, uint3 groupThreadID : SV_GroupThreadID) {
	const uint2 screenDim = uint2(SharedData::BufferDim.xy);
	const bool inBounds = all(dispatchID.xy < screenDim);

#if !defined(ADAPTIVE_VRS)
	// Early exit if dispatch thread is outside screen bounds
	if (!inBounds)
		return;
	const uint2 pixelCoord = dispatchID.xy;
#else
	// Never return before GroupMemoryBarrierWithGroupSync() so edge threadgroups never stall.
	const uint2 pixelCoord = min(dispatchID.xy, max(screenDim, uint2(1u, 1u)) - 1u);
	const uint localIdx = groupThreadID.y * 8u + groupThreadID.x;
	const bool vrsEnabled = (VrsFlags & 1u) != 0u;
	const bool showVrsHeatmap = (VrsFlags & 2u) != 0u;
	const uint tileRate = vrsEnabled ? AdaptiveVRS::SampleShadingRate(ShadingRateTexture, groupID.xy * 8u) : AdaptiveVRS::kRate1x1;
#endif

	// Strictly FP32 screen UV, depth, world position unprojection, and normals.
	float2 uv = float2(pixelCoord + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	float3 normalGlossiness = NormalRoughnessTexture[pixelCoord];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);
	float glossiness = normalGlossiness.z;

	float3 diffuseColor = inBounds ? PreExposure::Decode(MainRW[pixelCoord].xyz) : 0.0;
	float3 specularColor = inBounds ? PreExposure::Decode(SpecularTexture[pixelCoord]) : 0.0;
	float3 albedo = AlbedoTexture[pixelCoord];

	float depth = DepthTexture[pixelCoord];
	const bool isSky = (depth == FrameBuffer::FarPlaneDepth());
	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	if (inBounds && isSky)
		MotionVectorsRW[pixelCoord] = MotionBlur::GetSSMotionVector(positionWS, positionWS);  // Apply sky motion vectors

	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);
	float3 initialLinDiffuse = ColorManagement::SceneToLinear(diffuseColor);

#if defined(ADAPTIVE_VRS)
	float linearDepth = isSky ? 1e6 : SharedData::GetScreenDepth(depth);
	float3 baseSceneColor = ColorManagement::LinearToScene(initialLinDiffuse + specularColor);
	float baseLuma = Color::RGBToLuminance(max(baseSceneColor, 0.0));
	float skinMask = MasksTexture[pixelCoord].x;

	gsVrsDepthNormal[localIdx] = float4(linearDepth, normalWS);
	gsVrsLumaSky[localIdx] = float2(baseLuma, isSky ? 1.0 : 0.0);

	GroupMemoryBarrierWithGroupSync();

	uint2 anchorGtid = AdaptiveVRS::GetGroupAnchorThread(groupThreadID.xy, tileRate);
	uint anchorIdx = anchorGtid.y * 8u + anchorGtid.x;
	bool isAnchor = (tileRate == AdaptiveVRS::kRate1x1) || all(anchorGtid == groupThreadID.xy);
	bool reuseAnchor = false;

	if (inBounds && !isAnchor) {
		float4 anchorDN = gsVrsDepthNormal[anchorIdx];
		float2 anchorLS = gsVrsLumaSky[anchorIdx];
		bool anchorIsSky = (anchorLS.y > 0.5);
		float roughness = saturate(1.0 - glossiness);

		// Per-pixel defense-in-depth compatibility guardrails: zero edge bleed, zero halo, zero specular/skin blur.
		bool classMatch = (anchorIsSky == isSky);
		bool geomMatch = isSky || AdaptiveVRS::AreDepthAndNormalCompatible(
									  linearDepth,
									  anchorDN.x,
									  normalWS,
									  anchorDN.yzw,
									  VrsDepthThreshold,
									  VrsNormalDotThreshold);
		bool lumaMatch = abs(baseLuma - anchorLS.x) <= VrsLumaGuard;
		bool matSafe = isSky || ((roughness >= VrsRoughnessGuard) && (skinMask <= 0.004));

		reuseAnchor = classMatch && geomMatch && lumaMatch && matSafe;
	}

	const bool evaluateShading = inBounds && !reuseAnchor;
#endif

	float3 color = 0.0;

#if defined(ADAPTIVE_VRS)
	[branch] if (evaluateShading)
#endif
	{
		VRS_COL_F3 linDiffuseColorH = VRS_TO_COL3(initialLinDiffuse);
		VRS_COL_F3 specularColorH = VRS_TO_COL3(specularColor);

#if defined(CAPSULE_SHADOWS)
		VRS_COL_F1 capsuleVisDiffuse = VRS_TO_COL1(1.0);
		VRS_COL_F1 capsuleVisSpec = VRS_TO_COL1(1.0);
		{
			float2 capsuleVisibility = 1.0 - UpsampleCapsuleOcclusion(pixelCoord);
			capsuleVisDiffuse = VRS_TO_COL1(capsuleVisibility.x);
			capsuleVisSpec = VRS_TO_COL1(capsuleVisibility.y);
		}
		specularColorH *= capsuleVisSpec;
#endif

#if defined(DEBUG_VIEW)
		float3 debugV = -normalize(positionWS.xyz);
		float3 debugCubemapIrradiance = 0;
#endif

#if defined(SKYLIGHTING)
		float3 positionMS = positionWS.xyz;
		// Normal-biased, like forward Lighting.hlsl: a reflection-vector bias slides along grazing surfaces and shows the probe grid.
		sh2 skylightingSH = Skylighting::Sample(positionMS, normalWS);
#endif

#if defined(SSGI) || defined(RADIANCE_CASCADES_GI) || defined(RAY_TRACED_GI)

		float ssgiAo;
		float3 ssgiIl;
		SampleSSGI(pixelCoord, normalWS, ssgiAo, ssgiIl);

		// Masks2.x stores 1 - vertexAO (Lighting.hlsl only); cleared to 0 for
		// pixels with no vertex AO contribution, so vertexAO defaults to 1.
		float vertexAO = 1.0 - Masks2Texture[pixelCoord].x;
		ssgiAo = saturate(ssgiAo / max(vertexAO, EPSILON_DIVISION));
#	if defined(CAPSULE_SHADOWS)
		ssgiAo *= float(capsuleVisDiffuse);
#	endif

		VRS_COL_F3 linAlbedoH = VRS_TO_COL3(ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale));
		float3 multiBounceSSGIAo = MultiBounceAO(float3(linAlbedoH), ssgiAo);

		float3 directionalAmbientColor = 0;

#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			float3 vanillaDALC = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));

#		if defined(SKYLIGHTING)
			float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, normalWS, Skylighting::GetFadeOutFactor(positionMS));
			directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(vanillaDALC, -normalWS, skylightingDiffuse, positionWS.xyz) * albedo;
#		else
			directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(vanillaDALC, -normalWS, positionWS.xyz) * albedo;
#		endif

			directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
			directionalAmbientColor.x = MasksTexture[pixelCoord].z;
			directionalAmbientColor = Color::YCoCgToRGB(directionalAmbientColor);
			directionalAmbientColor = max(0, directionalAmbientColor);
		} else
#	endif
		{
			directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));
			directionalAmbientColor *= albedo;

			directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
			directionalAmbientColor.x = MasksTexture[pixelCoord].z;
			directionalAmbientColor = Color::YCoCgToRGB(directionalAmbientColor);
			directionalAmbientColor = max(0, directionalAmbientColor);
		}

		{
			float maxScale = 1.0;
			if (directionalAmbientColor.x > 0.0)
				maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
			if (directionalAmbientColor.y > 0.0)
				maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
			if (directionalAmbientColor.z > 0.0)
				maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
			directionalAmbientColor *= maxScale;

			diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);
			diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, sqrt(multiBounceSSGIAo));
#	if defined(CAPSULE_SHADOWS)
			diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, float(capsuleVisSpec));
#	endif

			directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, multiBounceSSGIAo);
			diffuseColor += directionalAmbientColor;
			linDiffuseColorH = VRS_TO_COL3(ColorManagement::SceneToLinear(diffuseColor));
		}

		linDiffuseColorH += VRS_TO_COL3(ssgiIl) * linAlbedoH;
#elif defined(CAPSULE_SHADOWS)
		linDiffuseColorH *= (capsuleVisDiffuse * capsuleVisSpec);
#endif

#if defined(WATER_EFFECTS) && !defined(INTERIOR)
		[branch] if (!isSky)
		{
			WaterEffects::SWEParams sweParams = WaterSWEParams[0];
			if ((sweParams.flags & WaterEffects::SWE_FLAG_CAUSTICS_ENABLED) != 0u &&
				(sweParams.flags & WaterEffects::SWE_FLAG_CAMERA_UNDERWATER) != 0u &&
				sweParams.causticsIntensity > 1e-4) {
				float cellWaterZ = SharedData::GetWaterData(positionWS.xyz).w;
				float waterSurfaceZ = max(cellWaterZ, sweParams.waterHeightCameraRel);
				float waterDepth = waterSurfaceZ - positionWS.z;
				if (waterDepth > 0.25 && waterDepth < sweParams.causticsMaxDepth) {
					float2 surfAbsXY = positionWS.xy + FrameBuffer::CameraPosAdjust.xy;
					float3 waterNormalWS = WaterEffects::EvaluateProceduralWaterNormal(surfAbsXY, sweParams.simTime, sweParams.windDirXY, sweParams.windSpeed);
					float sweFoamUnused = 0.0;
					float sweHeightUnused = 0.0;
					float3 sweNormal = WaterEffects::GetSWEPerturbationNormal(float3(positionWS.xy, waterSurfaceZ), LinearSampler, sweFoamUnused, sweHeightUnused);
					waterNormalWS = normalize(ReorientNormal(sweNormal, waterNormalWS));

					float3 causticRGB = WaterEffects::EvaluateSnellCaustics(
						positionWS.xyz,
						normalWS,
						waterNormalWS,
						waterDepth,
						SharedData::DirLightDirection.xyz,
						LinearSampler);

					if (any(causticRGB > 0.0)) {
						VRS_COL_F3 uwLinAlbedoH = VRS_TO_COL3(ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale));
						VRS_COL_F3 uwDirLightLinH = VRS_TO_COL3(ColorManagement::SceneToLinear(Color::DirectionalLight(SharedData::DirLightColor.xyz)));
						float uwSkyVis = 1.0;
#	if defined(SKYLIGHTING)
						uwSkyVis = saturate(Skylighting::EvaluateDiffuse(skylightingSH, float3(0, 0, 1), Skylighting::GetFadeOutFactor(positionMS)) * 1.15 + 0.15);
#	endif
#	if defined(CAPSULE_SHADOWS)
						uwSkyVis *= float(capsuleVisSpec);
#	endif
						float3 uwAmbientLin = ColorManagement::SceneToLinear(Color::Ambient(max(0, SharedData::GetAmbient(normalWS))) * albedo);
						float directProxy = saturate((Color::RGBToLuminance(float3(linDiffuseColorH)) - Color::RGBToLuminance(uwAmbientLin) * 0.65) / max(Color::RGBToLuminance(float3(uwDirLightLinH * uwLinAlbedoH)) * 0.35, 1e-3));
						VRS_COL_F1 causticScaleH = VRS_TO_COL1(uwSkyVis * lerp(0.18, 1.0, directProxy) * 0.75);
						linDiffuseColorH += uwLinAlbedoH * uwDirLightLinH * VRS_TO_COL3(causticRGB) * causticScaleH;
					}
				}
			}
		}
#endif

		VRS_COL_F3 colorH = linDiffuseColorH + specularColorH;

#if defined(LIGHT_LIMIT_FIX)
		[branch] if (EnableLTCAreaLights != 0 && AreaLightCount > 0 && !isSky)
		{
			float3 ltcV = LTC::SafeNormalize(-positionWS.xyz);
			float ltcNdotV = saturate(abs(dot(normalWS, ltcV)) + EPSILON_DOT_CLAMP);
			float ltcRoughness = clamp(1.0 - glossiness, 0.04, 1.0);

			float3x3 worldToTangent = LTC::BuildTangentBasis(normalWS, ltcV);
			float2 ltcLutUV = 0.0;
			float3x3 M_invSpec = LTC::SampleInverseMatrix(LTC_Mat, LinearSampler, ltcRoughness, ltcNdotV, worldToTangent, ltcLutUV);
			float2 ltcAmp = LTC::SampleAmplitude(LTC_Amp, LinearSampler, ltcLutUV);

			VRS_COL_F3 ltcLinAlbedoH = VRS_TO_COL3(ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale));
			float3 ltcReflectance = ReflectanceTexture[pixelCoord];
			float2 envBRDF = BRDF::EnvBRDF(ltcRoughness, ltcNdotV);
			float envAlbedo = max(envBRDF.x + envBRDF.y, 1e-4);
			float3 ltcSpecTint = ltcReflectance * clamp(ltcAmp.x / envAlbedo, 0.5, 1.5);
#	if !defined(DYNAMIC_CUBEMAPS)
			if (all(ltcReflectance <= 0.0) && glossiness > 0.01) {
				ltcSpecTint = LTC::ComputeSpecularTint(0.04.xxx, ltcAmp) * glossiness;
			}
#	endif
			VRS_COL_F3 ltcSpecTintH = VRS_TO_COL3(ltcSpecTint);

			VRS_COL_F3 areaDiffuseAccumH = VRS_COL_ZERO3;
			VRS_COL_F3 areaSpecAccumH = VRS_COL_ZERO3;
			const uint areaCount = min(AreaLightCount, 256u);

			[loop] for (uint areaIdx = 0; areaIdx < areaCount; ++areaIdx)
			{
				const float roomVisibility = NativeAreaVisibility(areaIdx, positionWS.xyz);
				[branch] if (roomVisibility <= 0.0)
					continue;
				LTC::AreaLightData areaLight = AreaLights[areaIdx];
				float diffIntegral = 0.0;
				float specIntegral = 0.0;
				LTC::EvaluateAreaLight(areaLight, positionWS.xyz, worldToTangent, M_invSpec, diffIntegral, specIntegral);

				if (diffIntegral > 0.0 || specIntegral > 0.0) {
					VRS_COL_F3 lightRadianceH = VRS_TO_COL3(areaLight.color * (roomVisibility * SharedData::linearLightingSettings.pointLightMult));
					areaDiffuseAccumH += lightRadianceH * VRS_TO_COL1(diffIntegral);
					areaSpecAccumH += lightRadianceH * VRS_TO_COL1(specIntegral);
				}
			}

			VRS_COL_F3 areaContribH = (ltcLinAlbedoH * areaDiffuseAccumH + ltcSpecTintH * areaSpecAccumH) * VRS_TO_COL1(LTCAreaLightIntensity);
#	if defined(CAPSULE_SHADOWS)
			areaContribH *= capsuleVisSpec;
#	endif
			colorH += areaContribH;
		}
#endif

#if defined(DYNAMIC_CUBEMAPS)

		float3 reflectance = ReflectanceTexture[pixelCoord];

		if (any(reflectance > 0.0)) {
			float3 V = -normalize(positionWS.xyz);
			float3 R = reflect(-V, normalWS);

			float roughness = 1.0 - glossiness;
			float level = roughness * 8.0;

			sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, V, roughness);

			VRS_COL_F3 finalIrradianceH = VRS_COL_ZERO3;

			float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(R)))) * Color::ReflectionNormalisationScale;

#	if defined(SKYLIGHTING)
			sh2 skylightingSpecularSH = Skylighting::SampleSpecular(skylightingSH, positionMS);
			float skylightingFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMS);
			float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSpecularSH, specularLobe, skylightingFadeOut);
			float skylightingVisibility = Skylighting::EvaluateVisibility(skylightingSpecularSH, skylightingFadeOut);
#	endif

#	if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				float3 envSample = EnvTexture.SampleLevel(LinearSampler, R, level);
				float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float3 envSpecular, skySpecular;

				if (SharedData::iblSettings.DALCMode >= 2) {
					// Mode 2/3: DALC-normalized env scaled by DALCAmount + sky overlay
					float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
					envSpecular = ColorManagement::SceneToLinear((envSample / max(envLum, 0.001)) * directionalAmbientColorSpecular) * SharedData::iblSettings.DALCAmount;
					skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
					envSpecular *= (SharedData::iblSettings.DALCMode == 3) ? skylightingVisibility : 1.0;
					skySpecular *= skylightingSpecular;
#		endif
				} else {
					// Mode 0/1: IBL ratio-based
					float3 ratio = ImageBasedLighting::GetIBLRatio();
					envSpecular = ColorManagement::SceneToLinear(envSample * ratio) * SharedData::iblSettings.EnvIBLScale;
					skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
					skySpecular *= skylightingSpecular;
#		endif
				}
				if (SharedData::InInterior) {
					skySpecular = 0;
				}

				float3 reflectionsSpecular = ColorManagement::SceneToLinear(fullSample) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
				reflectionsSpecular *= skylightingSpecular;
#		endif
				finalIrradianceH = VRS_TO_COL3(ImageBasedLighting::ApplyAmbientReflectionFallback(envSpecular, skySpecular, reflectionsSpecular, positionWS.xyz));
			} else
#	endif
			{
				// Fallback without IBL: normalize-by-luminance with DALC
#	if defined(INTERIOR)
				float3 specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
				float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
				finalIrradianceH = VRS_TO_COL3(ColorManagement::SceneToLinear(specularIrradiance));
#	elif defined(SKYLIGHTING)
				float3 specularIrradianceReflections = 0.0;
				if (skylightingSpecular > 0.0) {
					specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
					float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
					specularIrradianceReflections = (specularIrradianceReflections / max(lum, 0.001)) * directionalAmbientColorSpecular;
					specularIrradianceReflections = ColorManagement::SceneToLinear(specularIrradianceReflections);
				}
				float3 specularIrradiance = 0.0;
				if (skylightingSpecular < 1.0) {
					specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
					float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
					float dalcScaled = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColorSpecular, skylightingSpecular);
					specularIrradiance = (specularIrradiance / max(lum, 0.001)) * dalcScaled;
					specularIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
				}
				finalIrradianceH = VRS_TO_COL3(lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular));
#	else
				float3 specularIrradiance = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float specularIrradianceLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
				finalIrradianceH = VRS_TO_COL3(ColorManagement::SceneToLinear(specularIrradiance));
#	endif
			}

#	if defined(SSR)
			if (SharedData::ssrSettings.Enabled != 0) {
				float4 ssrSample = SsrTexture[pixelCoord];
				VRS_COL_F3 fallbackIrradianceH = finalIrradianceH * VRS_TO_COL1(SharedData::ssrSettings.SpecCubemapMult);
				finalIrradianceH = lerp(fallbackIrradianceH, VRS_TO_COL3(ssrSample.rgb), VRS_TO_COL1(saturate(ssrSample.a)));
			}
#	endif

#	if defined(SSGI) || defined(RADIANCE_CASCADES_GI) || defined(RAY_TRACED_GI)
			float3 ssgiIlSpecular;
			SampleSSGISpecular(pixelCoord, specularLobe, ssgiAo, ssgiIlSpecular, normalWS, V, roughness);

			finalIrradianceH *= VRS_TO_COL1(ssgiAo);

			ssgiIlSpecular = Color::RGBToYCoCg(ssgiIlSpecular);
			if (ssgiIlSpecular.x > 0.0) {
				ssgiIlSpecular = max(0, Color::YCoCgToRGB(float3(ssgiIlSpecular.x, lerp(ssgiIlSpecular.yz, Color::RGBToYCoCg(float3(finalIrradianceH)).yz, 0.5))));
			} else {
				ssgiIlSpecular = 0;
			}

			finalIrradianceH += VRS_TO_COL3(ssgiIlSpecular);
#	elif defined(CAPSULE_SHADOWS)
			finalIrradianceH *= capsuleVisDiffuse;
#	endif

			colorH += VRS_TO_COL3(reflectance) * finalIrradianceH;
		}

#endif

		color = ColorManagement::LinearToScene(float3(colorH));

#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled && FrameBuffer::ToStandardDepth(depth) < 1 - 1e-6) {
			color.xyz = PhysSky::CompositeAerialPerspective(color.xyz, normalize(positionWS.xyz), pixelCoord, length(positionWS.xyz), PhysSky::SampSv);
		}
#endif
	}

#if defined(ADAPTIVE_VRS)
	gsVrsDeltaScene[localIdx] = evaluateShading ? (color - baseSceneColor) : 0.0;

	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;

	if (reuseAnchor) {
		color = max(0.0, baseSceneColor + gsVrsDeltaScene[anchorIdx]);
	}

	if (showVrsHeatmap) {
		float3 heatColor = AdaptiveVRS::ShadingRateToDebugColor(tileRate);
		bool tileBorder = any((pixelCoord & 15u) == 0u);
		float blend = tileBorder ? 0.55 : 0.28;
		color = lerp(color, heatColor, blend);
	}
#endif

#if defined(DEBUG)

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

	MainRW[pixelCoord] = float4(PreExposure::Encode(color), 1.0);
	NormalTAAMaskSpecularMaskRW[pixelCoord] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, 0.0);
}
