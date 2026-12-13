#ifndef __SKIN_HLSLI__
#define __SKIN_HLSLI__

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/Game.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/LightingCommon.hlsli"
#include "Common/Math.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"

namespace Skin
{
#if defined(PSHADER) && defined(ENVMAP) && !defined(VR)
	// Forward-rendered FaceGen eyes can see the opaque eyelid in scene
	// depth. Sample a small disk over the socket, rejecting distant props.
	float EyelidCoverage(float3 position)
	{
		const float mmPerUnit = 10.0f * GAME_UNIT_TO_CM;
		float depth = SharedData::GetScreenDepth(position.z);
		float2 buffer = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		float2 proj = abs(float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]));
		float2 pixelsPerMM = 0.5f * buffer * proj / (mmPerUnit * max(depth, 1.0f));
		if (pixelsPerMM.y < 0.38f || !(depth > 0.0f))
			return 0.0f;

		// Fixed golden-angle spiral. Linear spacing puts more weight near
		// the iris and keeps a blinking lid independent of the frame index.
		const uint taps = 32;
		float covered = 0.0f;
		float2 axis = float2(0.18f, -0.983667f);
		[loop] for (uint k = 0; k < taps; ++k)
		{
			float radius = 1.1f + (10.0f / taps) * (float(k) + 0.5f);
			int2 p = int2(floor(position.xy + axis * pixelsPerMM * radius));
			axis = -0.73736888f * axis + 0.67549029f * float2(-axis.y, axis.x);
			if (any(p < 0) || any(p >= int2(buffer)))
				continue;
			float z = SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(p, 0)).x);
			float dz = (depth - z) * mmPerUnit;
			covered += smoothstep(0.3f, 1.8f + 0.23f * radius, dz) * (1.0f - smoothstep(18.0f, 38.0f, dz));
		}
		return saturate(covered * (2.0f / taps)) * smoothstep(0.38f, 0.95f, pixelsPerMM.y);
	}
#endif

	float CalculateCurvature(float3 N)
	{
		const float3 dNdx = ddx(N);
		const float3 dNdy = ddy(N);
		return length(float2(dot(dNdx, dNdx), dot(dNdy, dNdy)));
	}

	static const float EYE_FACE_POLISH_FADE_START = 250.0f;
	static const float EYE_FACE_POLISH_MAX_DIST = 700.0f;
	static const float EYE_FACE_POLISH_MAX_DIST_SQ = EYE_FACE_POLISH_MAX_DIST * EYE_FACE_POLISH_MAX_DIST;

	float GetCloseRangePolishFade(float3 worldPosition)
	{
		const float distSq = dot(worldPosition, worldPosition);
		if (distSq >= EYE_FACE_POLISH_MAX_DIST_SQ)
			return 0.0f;
		const float t = saturate((EYE_FACE_POLISH_MAX_DIST - sqrt(distSq)) / (EYE_FACE_POLISH_MAX_DIST - EYE_FACE_POLISH_FADE_START));
		return t * t * (3.0f - 2.0f * t);
	}

	float FilterRoughness(float roughness, float3 normalDx, float3 normalDy)
	{
		const float variance = 0.25 * (dot(normalDx, normalDx) + dot(normalDy, normalDy));
		const float alpha = roughness * roughness;
		return sqrt(sqrt(saturate(alpha * alpha + min(2.0 * variance, 0.18))));
	}

	void AddEyeCornealCatchlight(inout float3 specular, DirectContext context, float corneaRoughness, float catchlightWeight)
	{
		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;
		const float3 L = LightDisk::SpecularDirection(N, V, context.lightDir, context.lightDisk);
		const float NdotL = dot(N, L);
		if (NdotL <= 0.0f || context.detailedShadow <= 0.0f)
			return;
		const float3 H = context.lightDisk.x > 0.0f ? normalize(V + L) : context.halfVector;
		const float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
		const float NdotH = saturate(dot(N, H));
		const float VdotH = saturate(dot(V, H));
		const float D = BRDF::D_GGX(corneaRoughness, NdotH) * LightDisk::GGXNormalization(corneaRoughness, context.lightDisk);
		const float G = BRDF::Vis_SmithJointApprox(corneaRoughness, NdotV, NdotL);
		const float3 F = BRDF::F_Schlick(float3(0.035f, 0.035f, 0.035f), VdotH);
		const float3 glint = min(D * G * F * NdotL, 4.0f);
#if defined(TRUE_PBR)
		const float scale = context.detailedShadow * catchlightWeight;
#else
		const float scale = context.detailedShadow * catchlightWeight * Color::PBRLightingCompensation * Color::PBRLightingScale;
#endif
		specular += glint * context.lightColor * scale;
	}

#if defined(PSHADER)
	cbuffer SkinPerGeometry : register(b7)
	{
		float4 skinPerGeometry;
		float4 skinMaterialFlags;
		SharedData::SkinData skinPerGeometryProfile;
	};

	SharedData::SkinData GetSkinData()
	{
		return skinPerGeometryProfile;
	}
#else
	SharedData::SkinData GetSkinData()
	{
		return SharedData::skinData;
	}
#endif
#if defined(CS_SKIN_SHADING)
	Texture2D<float4> TexSkinDetailNormal : register(t72);
	SamplerState DetailSampler : register(s15);

	float3x3 SurfaceBasis(float3 position, float3 normal, float2 uv)
	{
		float3 dx = ddx(position), dy = ddy(position);
		float2 du = ddx(uv), dv = ddy(uv);
		float determinant = du.x * dv.y - du.y * dv.x;
		float signUV = determinant < 0 ? -1.0f : 1.0f;
		float3 tangent = (dx * dv.y - dy * du.y) * signUV;
		tangent -= normal * dot(normal, tangent);
		float3 fallbackAxis = abs(normal.z) < 0.999f ? float3(0, 0, 1) : float3(0, 1, 0);
		if (abs(determinant) < 1e-12f || dot(tangent, tangent) < 1e-12f)
			tangent = cross(fallbackAxis, normal);
		tangent = normalize(tangent);
		float3 bitangent = (dy * du.x - dx * dv.x) * signUV;
		float handedness = dot(cross(normal, tangent), bitangent) < 0 ? -1.0f : 1.0f;
		return float3x3(tangent, cross(normal, tangent) * handedness, normal);
	}

	// [Jorge Jimenez, Diego Gutierrez 2015, "Separable Subsurface Scattering"]
	// https://www.iryoku.com/separable-sss/
	float3 SSSSTransmittance(float translucency, float sssWidth, float NdotL, float d, float2 disk)
	{
		/**
		* Calculate the scale of the effect.
		*/
		float scale = 8.25 * (1.0 - translucency) / sssWidth;

		/**
		* First we shrink the position inwards the surface to avoid artifacts:
		* (Note that this can be done once for all the lights)
		*/
		// float4 shrinkedPos = float4(worldPosition - 0.005 * worldNormal, 1.0);

		/**
		* Now we calculate the thickness from the light point of view:
		*/
		// float4 shadowPosition = mul(shrinkedPos, lightViewProjection);
		// float d1 = SSSSSampleShadowmap(shadowPosition.xy / shadowPosition.w).r; // 'd1' has a range of 0..1
		// float d2 = shadowPosition.z; // 'd2' has a range of 0..'lightFarPlane'
		// d1 *= lightFarPlane; // So we scale 'd1' accordingly:
		// float d = scale * abs(d1 - d2);
		d = scale * abs(d);  // Use the passed 'd' value instead of calculating it here.

		/**
		* Armed with the thickness, we can now calculate the color by means of the
		* precalculated transmittance profile.
		* (It can be precomputed into a texture, for maximum performance):
		*/
		float dd = -d * d;
		float3 profile = float3(0.233, 0.455, 0.649) * exp(dd / 0.0064) +
		                 float3(0.1, 0.336, 0.344) * exp(dd / 0.0484) +
		                 float3(0.118, 0.198, 0.0) * exp(dd / 0.187) +
		                 float3(0.113, 0.007, 0.007) * exp(dd / 0.567) +
		                 float3(0.358, 0.004, 0.0) * exp(dd / 1.99) +
		                 float3(0.078, 0.0, 0.0) * exp(dd / 7.41);

		/**
		* Using the profile, we finally approximate the transmitted lighting from
		* the back of the object:
		*/
		return profile * LightDisk::WrappedCosine(-NdotL, 0.3, 1.0, disk);
	}

	float3 DualSpecularGGX(float AverageRoughness, float Lobe0Roughness, float Lobe1Roughness, float LobeMix, float3 SpecularColor, float NdotL, float NdotV, float NdotH, float VdotH, float2 disk, out float3 F)
	{
		const float lobe0 = BRDF::D_GGX(Lobe0Roughness, NdotH) * LightDisk::GGXNormalization(Lobe0Roughness, disk);
		const float lobe1 = BRDF::D_GGX(Lobe1Roughness, NdotH) * LightDisk::GGXNormalization(Lobe1Roughness, disk);
		float D = lerp(lobe0, lobe1, LobeMix);
		float G = BRDF::Vis_SmithJointApprox(AverageRoughness, NdotV, NdotL);
		F = BRDF::F_Schlick(SpecularColor, VdotH);

		return D * G * F;
	}

	void ApplyFacePolish(inout MaterialProperties material, float3 baseColor, float glossSignal, float microSpecStrength, float lipMoistureStrength, float closeFade)
	{
		const float microSpec = saturate(microSpecStrength) * closeFade;
		if (microSpec > 0.0f) {
			material.RoughnessSecondary *= lerp(1.0f, 0.72f, microSpec);
			material.SecondarySpecIntensity = saturate(material.SecondarySpecIntensity + 0.08f * microSpec * saturate(0.45f + glossSignal));
			material.F0 += (0.004f * microSpec).xxx;
		}

		const float lipMoisture = saturate(lipMoistureStrength) * closeFade;
		if (lipMoisture > 0.0f) {
			const float glossMask = smoothstep(0.32f, 0.72f, glossSignal);
			const float luma = max(Color::RGBToLuminance(baseColor), 0.08f);
			const float lipWarmth = saturate((baseColor.r - max(baseColor.g, baseColor.b)) / luma);
			const float moistureMask = glossMask * lerp(0.55f, 1.0f, smoothstep(0.10f, 0.45f, lipWarmth));
			const float lipEffect = moistureMask * lipMoisture;
			if (lipEffect > 0.0f) {
				material.Roughness = lerp(material.Roughness, min(material.Roughness, 0.24f), lipEffect * 0.55f);
				material.RoughnessSecondary = lerp(material.RoughnessSecondary, min(material.RoughnessSecondary, 0.14f), lipEffect * 0.65f);
				material.SecondarySpecIntensity = saturate(material.SecondarySpecIntensity + 0.14f * lipEffect);
				material.F0 = lerp(material.F0, max(material.F0, float3(0.036f, 0.036f, 0.036f)), lipEffect * 0.50f);
			}
		}
	}

	float3 CharlieSpecular(float3 N, float3 V, float3 L, float NdotV, MaterialProperties material)
	{
		const float3 H = normalize(V + L);
		const float NdotL = clamp(dot(N, L), 1e-5, 1.0);
		return BRDF::D_Charlie(material.FuzzRoughness, saturate(dot(N, H))) * BRDF::Vis_Neubelt(NdotV, NdotL) *
		       BRDF::F_Schlick(material.FuzzColor, saturate(dot(V, H))) * NdotL;
	}

	void SkinDirectLightInput(
		out DirectLightingOutput lightingOutput,
		DirectContext context,
		MaterialProperties material)
	{
		lightingOutput = (DirectLightingOutput)0;
		context.lightColor *= Color::PBRLightingCompensation * context.detailedShadow;

		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;
		const float3 L = context.lightDir;
		const float3 specularLight = LightDisk::SpecularDirection(N, V, L, context.lightDisk);
		const float3 H = context.lightDisk.x > 0.0 ? normalize(V + specularLight) : context.halfVector;

		const float oNdotL = dot(N, L);
		const float diffuseCosine = max(LightDisk::DiffuseCosine(oNdotL, context.lightDisk), 1e-5);
		const float NdotL = clamp(dot(N, specularLight), 1e-5, 1.0);
		float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
		float NdotH = saturate(dot(N, H));
		float VdotH = saturate(dot(V, H));

		float averageRoughness = lerp(material.Roughness, material.RoughnessSecondary, material.SecondarySpecIntensity);

		lightingOutput.diffuse += context.lightColor * diffuseCosine * BRDF::Diffuse_Burley(averageRoughness, NdotV, diffuseCosine, saturate(dot(V, context.halfVector)));
		float3 F;
		float3 F0 = material.F0;

		lightingOutput.specular += DualSpecularGGX(averageRoughness, material.Roughness, material.RoughnessSecondary, material.SecondarySpecIntensity, F0, NdotL, NdotV, NdotH, VdotH, context.lightDisk, F) * context.lightColor * NdotL;

		lightingOutput.specular *= material.DirectSpecularEnergyCompensation;
		lightingOutput.diffuse *= 1 - F;

		if (material.FuzzWeight > 0.0) {
			float3 fuzzF = BRDF::F_Schlick(material.FuzzColor, saturate(dot(V, context.halfVector)));
			float3 fuzzSpecular = CharlieSpecular(N, V, L, NdotV, material);
			if (context.lightDisk.x > 0.0) {
				float3 center, x, y;
				LightDisk::QuadratureAxes(L, context.lightDisk, center, x, y);
				fuzzSpecular = 0.25 * (CharlieSpecular(N, V, center + x, NdotV, material) + CharlieSpecular(N, V, center - x, NdotV, material) +
										  CharlieSpecular(N, V, center + y, NdotV, material) + CharlieSpecular(N, V, center - y, NdotV, material));
			}
			fuzzSpecular *= context.lightColor;
			float2 fuzzSpecularBRDF = BRDF::EnvBRDFApproxLazarov(material.FuzzRoughness, NdotV);
			fuzzSpecular *= 1 + material.FuzzColor * (1 / (fuzzSpecularBRDF.x + fuzzSpecularBRDF.y) - 1);

			float3 retainedEnergy = 1.0f - saturate(fuzzF * material.FuzzWeight);
			lightingOutput.diffuse *= retainedEnergy;
			lightingOutput.specular *= retainedEnergy;
			lightingOutput.specular += fuzzSpecular * material.FuzzWeight;
		}

		SharedData::SkinData skinData = GetSkinData();
		float3 sssTransmittance = SSSSTransmittance(
									  0.0f,
									  max(skinData.sssParams.y, 1e-4f),
									  oNdotL,
									  material.Thickness,
									  context.lightDisk) *
		                          skinData.sssParams.x * skinData.sssParams.w;
		lightingOutput.transmission = min(sssTransmittance * context.lightColor * context.softShadow * material.BaseColor, context.lightColor);
	}

	void SkinIndirectLobeWeights(
		out IndirectLobeWeights lobeWeights,
		MaterialProperties material,
		IndirectContext context)
	{
		lobeWeights = (IndirectLobeWeights)0;

		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;
		const float3 VN = context.vertexNormal;

		float NdotV = saturate(dot(N, V));

		float averageRoughness = lerp(material.Roughness, material.RoughnessSecondary, material.SecondarySpecIntensity);

		float2 specularBRDF = BRDF::EnvBRDF(averageRoughness, NdotV);

		lobeWeights.specular = material.F0 * specularBRDF.x + specularBRDF.y;

		lobeWeights.diffuse = material.BaseColor * (1.0 - saturate(lobeWeights.specular));
		lobeWeights.specular *= 1 + material.F0 * (1 / (specularBRDF.x + specularBRDF.y) - 1);

		float3 R = reflect(-V, N);
		float horizon = min(1.0 + dot(R, VN), 1.0);
		horizon *= horizon;
		lobeWeights.specular *= horizon;

		float3 diffuseAO = material.AO;
		float3 specularAO = SpecularAOLagarde(NdotV, material.AO, averageRoughness);

		diffuseAO = MultiBounceAO(material.BaseColor, diffuseAO.x).y;
		specularAO = MultiBounceAO(material.F0, specularAO.x).y;

		lobeWeights.diffuse *= diffuseAO;
		lobeWeights.specular *= specularAO;
	}

	float FBM(float2 uv, float base_scale, int octaves, float lacunarity, float persistence, float z_offset_multiplier)
	{
		float total = 0.0;
		float frequency = base_scale;
		float amplitude = 1.0;
		float max_amplitude = 0.0;
		for (int i = 0; i < octaves; i++) {
			total += amplitude * (Random::perlinNoise(float3(uv * frequency, (float)i * z_offset_multiplier)) + 1.0) * 0.5;

			max_amplitude += amplitude;
			amplitude *= persistence;
			frequency *= lacunarity;
		}
		if (max_amplitude > 0.0) {
			return total / max_amplitude;
		}
		return 0.0;
	}

	float PerlinNoise(float2 uv, float scale, float lacunarity, float persistence, float strength)
	{
		if (strength <= 0.001f) {
			return 0.0f;
		}
		if (strength >= 0.999f) {
			return 1.0f;
		}
		int octaves = 5;
		float z_offset_multiplier = 7.375f;

		float noise_value = FBM(uv, scale, octaves, lacunarity, persistence, z_offset_multiplier);

		float dynamic_threshold = 1.0f - strength;

		float sweat_intensity = saturate((noise_value - dynamic_threshold) / strength);

		sweat_intensity = pow(sweat_intensity, 1.5f);

		if (strength > 0.8f) {
			sweat_intensity = sweat_intensity * saturate(0.99f - (strength - 0.8f) * 5.0f) + (strength - 0.8f) * 5.0f;
		}
		return pow(sweat_intensity, 0.1f);
	}
#endif

	float2 GetWetness(float z, float3 modelNormal)
	{
		if (skinPerGeometry.x == 0.f && skinPerGeometry.y == 0.f)
			return 0.f;

		float waterWet = 0.0f;
		float waterLevel = skinPerGeometry.z + skinPerGeometry.w;

		waterWet = skinPerGeometry.y * (1 - smoothstep(waterLevel - 2.5f, waterLevel + 2.5f, z));

		float sweatWet = skinPerGeometry.x;
#if !defined(SKIN)
		sweatWet *= 1.0f - saturate(dot(modelNormal, float3(0, 0, 1)));
#endif
		return float2(sweatWet, waterWet);
	}
}

#endif  // __SKIN_HLSLI__
