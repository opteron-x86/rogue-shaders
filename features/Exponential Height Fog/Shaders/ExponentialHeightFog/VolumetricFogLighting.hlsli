#ifndef VOLUMETRIC_FOG_LIGHTING_HLSLI
#define VOLUMETRIC_FOG_LIGHTING_HLSLI

float SampleDirectionalShadowPCF(float3 positionLS, uint cascadeIndex)
{
	uint shadowWidth;
	uint shadowHeight;
	uint shadowSlices;
	DirectionalShadowMap.GetDimensions(shadowWidth, shadowHeight, shadowSlices);
	if (cascadeIndex >= shadowSlices)
		return 1.0f;

	float2 texelSize = rcp(float2(max(shadowWidth, 1), max(shadowHeight, 1)));
	float compareDepth = positionLS.z - SharedData::viewAtmosphereSettings.shadowBias;

	float2 uvMin = texelSize * 1.5f;
	float2 uvMax = 1.0f.xx - uvMin;
	if (any(positionLS.xy < uvMin) || any(positionLS.xy > uvMax))
		return DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(saturate(positionLS.xy), cascadeIndex), compareDepth).x;

	float center = DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy, cascadeIndex), compareDepth).x;
	float cross =
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy + float2(texelSize.x, 0.0f), cascadeIndex), compareDepth).x +
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy - float2(texelSize.x, 0.0f), cascadeIndex), compareDepth).x +
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy + float2(0.0f, texelSize.y), cascadeIndex), compareDepth).x +
		DirectionalShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy - float2(0.0f, texelSize.y), cascadeIndex), compareDepth).x;

	return (center * 4.0f + cross) * rcp(8.0f);
}

float SampleDirectionalShadow(float3 positionWS)
{
	if (!SharedData::HasDirectionalShadows || SharedData::HideSky || SharedData::InMapMenu)
		return 1.0f;
	if (!VolumetricFogHasDirectionalShadowMap)
		return 1.0f;

	DirectionalShadowLightData directionalShadowLightData = DirectionalShadowLights[0];
	float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionWS));
	if (shadowMapDepth >= directionalShadowLightData.EndSplitDistances.y)
		return 1.0f;

	float splitDenom = max(directionalShadowLightData.EndSplitDistances.x - directionalShadowLightData.StartSplitDistances.y, 1e-4f);
	float cascadeSelect = smoothstep(0.0f, 1.0f, saturate((shadowMapDepth - directionalShadowLightData.StartSplitDistances.y) / splitDenom));
	uint primaryCascade = (uint)cascadeSelect;

	float3 absolutePositionWS = positionWS + FrameBuffer::CameraPosAdjust.xyz;
	float3 positionLS = mul(directionalShadowLightData.ShadowProj[primaryCascade], float4(absolutePositionWS, 1.0f)).xyz;
	if (any(positionLS.xy < 0.0f) || any(positionLS.xy > 1.0f))
		return 1.0f;

	float shadow = SampleDirectionalShadowPCF(positionLS, primaryCascade);

	[branch] if (cascadeSelect > 0.0f && cascadeSelect < 1.0f)
	{
		uint secondaryCascade = 1u - primaryCascade;
		float3 secondaryLS = mul(directionalShadowLightData.ShadowProj[secondaryCascade], float4(absolutePositionWS, 1.0f)).xyz;
		if (!any(secondaryLS.xy < 0.0f) && !any(secondaryLS.xy > 1.0f)) {
			float secondaryShadow = SampleDirectionalShadowPCF(secondaryLS, secondaryCascade);
			shadow = lerp(shadow, secondaryShadow, cascadeSelect);
		}
	}

	float fade = saturate(shadowMapDepth / max(directionalShadowLightData.EndSplitDistances.y, 1.0f));
	float fadeFactor = 1.0f - pow(fade * fade, 8.0f);
	return lerp(1.0f, shadow, fadeFactor);
}

float3 ComputeSkyLightScattering(float3 positionWS, float3 viewDirection)
{
	float phaseG = SharedData::exponentialHeightFogSettings.volumetricFogScatteringDistribution;
	float skyVisibility = 1.0f;
	if (VolumetricFogHasSkylighting && !SharedData::InInterior) {
		// Visibility SH uses directions toward the source, unlike the IBL cubemap projection.
		const sh2 phase = SphericalHarmonics::EvaluatePhaseHG(viewDirection, phaseG);
		const sh2 skylightingSH = Skylighting::SampleNoBias(positionWS);
		const float visibility = SphericalHarmonics::FuncProductIntegral(skylightingSH, phase);
		skyVisibility = Skylighting::MixDiffuse(lerp(1.0f, saturate(visibility), Skylighting::GetFadeOutFactor(positionWS)));
	}

	float3 skyLighting =
		SharedData::exponentialHeightFogSettings.fogInscatteringColor.rgb *
		SharedData::exponentialHeightFogSettings.fogInscatteringColor.a *
		skyVisibility;
	[branch] if (VolumetricFogHasIBL)
		skyLighting = ImageBasedLighting::GetPhaseIBLColorOccluded(viewDirection, phaseG, skyVisibility, positionWS);

	return skyLighting *
	       SharedData::exponentialHeightFogSettings.volumetricSkyLightingIntensity;
}

float3 GetFogLightDirection()
{
#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && !SharedData::InInterior && !SharedData::HideSky)
		return PhysSky::GetCloudShadowLightDirection();
#endif
	return normalize(SharedData::DirLightDirection.xyz);
}

float3 ComputeDirectionalLightColor(float3 positionWS)
{
	const float3 lightDirection = GetFogLightDirection();
	float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz);
#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		if (SharedData::physSkyData.volCloudUseSun != 0u && !SharedData::InInterior && !SharedData::HideSky)
			dirLightColor = Color::DirectionalLight(SharedData::physSkyData.sunlightColor);
		// Only light Physical Sky owns crosses the atmosphere; surfaces receive a retained interior light unattenuated
		if (SharedData::physSkyData.directionalLightEnabled) {
			const float3 planetPosition = PhysSky::GetMediumPlanetPosition(positionWS);
			float3 physSkyTransmittance = lerp(1.0f, PhysSky::SampleAtmosphereLightTr(PhysSky::TexTrLut, LinearSampler, planetPosition, lightDirection), SharedData::physSkyData.trMix);
			dirLightColor *= saturate(physSkyTransmittance);
		}
	}
#endif
	return dirLightColor * ExponentialHeightFog::EvaluateHeightFogLightTransmittance(positionWS, FrameBuffer::CameraPosAdjust.xyz, lightDirection);
}

#if defined(LIGHT_LIMIT_FIX)
float SampleLocalLightShadow(LightLimitFix::Light light, float3 positionWS, float3 towardLight, float noise)
{
	float visibility = 0.0;
	if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow) {
		if (VolumetricFogHasLocalShadowCache)
			visibility = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, positionWS, FrameBuffer::CameraPosAdjust.xyz, towardLight, false, noise);
	} else if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
		if (VolumetricFogHasEngineLocalShadows && light.shadowLightIndex < 4u) {
			const LightLimitFix::LocalShadowData data = EngineLocalShadows[light.shadowLightIndex];
			if (data.Params.y > 0.0f)
				visibility = LightLimitFix::GetLocalShadow(EngineLocalShadowMaps, LinearSampler, data, (uint)data.Params2.z, positionWS, FrameBuffer::CameraPosAdjust.xyz, towardLight, false, noise, data.Params2.w, 1u, 0.0f);
		}
	} else if (!(light.lightFlags & LightLimitFix::LightFlags::ShadowCaster)) {
		visibility = 1.0;
	}
	return visibility;
}

float ComputeLocalLightAttenuation(float distanceSqr, float cellRadius, LightLimitFix::Light light)
{
	float distance = sqrt(max(distanceSqr, 1e-6f));

	// UE biases local light integration by froxel size to avoid singular bright voxels close to the light.
	if (light.lightFlags & LightLimitFix::LightFlags::InverseSquare) {
		distance = sqrt(max(distanceSqr, cellRadius * cellRadius));
	}

	return LightLimitFix::GetAttenuation(distance, light);
}

float3 AccumulateLocalLightScattering(
	uint3 coord,
	float3 cellOffset,
	float3 positionWS,
	float viewDepth,
	float3 viewDirection,
	float3 materialScattering)
{
	if (!VolumetricFogHasLocalLights)
		return 0.0f.xxx;

	float2 volumeUV = (float2(coord.xy) + cellOffset.xy) * VolumetricFogInvGridSize.xy;
	float2 screenUV = volumeUV;

	uint clusterIndex = 0;
	if (!LightLimitFix::GetClusterIndex(screenUV, viewDepth, clusterIndex))
		return 0.0f.xxx;

	LightLimitFix::LightGrid grid = LightLimitFix::lightGrid[clusterIndex];
	uint lightCount = min(grid.lightCount, (uint)MAX_CLUSTER_LIGHTS);

	float3 cellCornerWS = ViewAtmosphere::Position(ViewAtmosphere::Data[0].grids[MediumLevel], coord + uint3(1, 1, 1), cellOffset);
	float cellRadius = max(length(cellCornerWS - positionWS), 1.0f);

	float phaseG = SharedData::exponentialHeightFogSettings.volumetricFogScatteringDistribution;
	float3 localScattering = 0.0f.xxx;
	float shadowNoise = float(Rand4DPCG32(int4(coord, VolumetricFogStateFrameIndexMod8)).w) / float(uint(0xffffffff));
	[loop] for (uint lightIndex = 0; lightIndex < lightCount; lightIndex++)
	{
		uint clusteredLightIndex = LightLimitFix::lightList[grid.offset + lightIndex];
		LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

		// Lightning is integrated after the shared medium's history filter.
		if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning))
			continue;

		float3 toLight = light.positionWS.xyz - positionWS;
		float distanceSqr = dot(toLight, toLight);
		if (distanceSqr < 1e-6f)
			continue;

		float attenuation = ComputeLocalLightAttenuation(distanceSqr, cellRadius, light);
		if (attenuation < 1e-5f)
			continue;

		float3 L = toLight * rsqrt(distanceSqr);
		attenuation *= SampleLocalLightShadow(light, positionWS, L, shadowNoise);
		if (attenuation < 1e-5f)
			continue;
		// Both L and viewDirection point toward a light ahead of the camera for forward scattering.
		float phase = ExponentialHeightFog::HenyeyGreenstein(dot(L, viewDirection), phaseG);

		float3 lightColor = Color::PointLight(light.color.xyz) * attenuation * light.fade;
		localScattering += lightColor * phase;
	}

	return localScattering *
	       SharedData::exponentialHeightFogSettings.volumetricLocalLightScatteringIntensity *
	       materialScattering;
}
#else
float3 AccumulateLocalLightScattering(
	uint3 coord,
	float3 cellOffset,
	float3 positionWS,
	float viewDepth,
	float3 viewDirection,
	float3 materialScattering)
{
	return 0.0f.xxx;
}
#endif

float4 ComputeLightScattering(uint3 coord, float3 cellOffset, float3 positionWS, float directionalShadow, float extinction)
{
	const SharedData::ExponentialHeightFogSettings fog = SharedData::exponentialHeightFogSettings;
	const float3 scattering = extinction * saturate(fog.volumetricFogAlbedo.rgb) * fog.volumetricFogAlbedo.a;
	const float3 viewDirection = normalize(positionWS);
	const float phase = ExponentialHeightFog::HenyeyGreenstein(dot(GetFogLightDirection(), viewDirection), fog.volumetricFogScatteringDistribution);
	float3 light = ComputeDirectionalLightColor(positionWS) * fog.volumetricDirectionalScatteringIntensity * directionalShadow * phase * scattering;
	light += ComputeSkyLightScattering(positionWS, viewDirection) * scattering;
	if (MediumLevel == 0u && VolumetricFogHasLocalLights) {
		const float viewDepth = abs(mul(FrameBuffer::CameraView, float4(positionWS, 1)).z);
		light += AccumulateLocalLightScattering(coord, cellOffset, positionWS, viewDepth, viewDirection, scattering);
	}
	light += fog.volumetricFogEmissive.rgb * fog.volumetricFogEmissive.a * extinction;
	return float4(max(light, 0.0), extinction);
}

#endif
