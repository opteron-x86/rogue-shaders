#ifndef HAIR_TRANSMISSION_HLSLI
#define HAIR_TRANSMISSION_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/LightingCommon.hlsli"

namespace HairTransmission
{
	// Limits scattering to lights behind the hair and widens the glow with ScatterWidth.
	float GetForwardScatter(float VdotL, HairTransmissionData hair)
	{
		const float forwardScatter = saturate(-VdotL);
		const float denominator = forwardScatter * forwardScatter * hair.alpha2MinusOne + 1.0;
		return forwardScatter * hair.alpha4 / (denominator * denominator);
	}

	// Uses the geometric normal so the glow follows the hair outline; abs() handles double-sided cards.
	float GetThinness(float3 geometricNormal, float3 V)
	{
		const float rim = saturate(1.0 - abs(dot(geometricNormal, V)));
		const float edge = rim > 0.0 ? pow(max(rim, 1e-6), SharedData::hairSpecularSettings.EdgeFalloff) : 0.0;
		return lerp(SharedData::hairSpecularSettings.InteriorGlow, 1.0, edge);
	}

	// Approximates head shadowing for point lights, which do not cast shadows.
	float GetHeadOcclusion(float3 geometricNormal, float3 V, float3 L)
	{
		const float3 lightOffset = L - V * dot(V, L);
		const float behind = saturate(-dot(geometricNormal, lightOffset));
		return 1.0 - SharedData::hairSpecularSettings.HeadOcclusion * smoothstep(0.0, 0.4, behind);
	}

	// Uses ambient light only so a fire does not cancel its own boost.
	float GetDarkSurroundingsGain()
	{
		const float3 averageAmbient = max(0.0, float3(DirectionalAmbient._m03, DirectionalAmbient._m13, DirectionalAmbient._m23));
		const float ambientLuminance = Color::RGBToLuminance(Color::Ambient(averageAmbient));
		const float thresholdLuminance = Color::RGBToLuminance(Color::Ambient(SharedData::hairSpecularSettings.DarkThreshold.xxx));
		return clamp(thresholdLuminance / max(ambientLuminance, 1e-5), 1.0, SharedData::hairSpecularSettings.DarkBoost);
	}

	// All lights share the same view, strand geometry, pigment and ambient illumination.
	HairTransmissionData Prepare(float3 geometricNormal, float3 viewDir, float3 baseColor)
	{
		HairTransmissionData hair;
		hair.normal = geometricNormal * rsqrt(max(dot(geometricNormal, geometricNormal), 1e-12));
		hair.viewDir = normalize(viewDir);
		const float3 safeBase = max(baseColor, 0.0);
		hair.tint = safeBase > 0.0 ? pow(max(safeBase, 1e-6), SharedData::hairSpecularSettings.Absorption) : 0.0;
		hair.thinness = GetThinness(hair.normal, hair.viewDir);
		hair.darkGain = GetDarkSurroundingsGain();
		const float alpha2 = SharedData::hairSpecularSettings.ScatterWidth * SharedData::hairSpecularSettings.ScatterWidth;
		hair.alpha4 = alpha2 * alpha2;
		hair.alpha2MinusOne = alpha2 - 1.0;
		return hair;
	}

	void AddDirectLight(inout DirectLightingOutput lightingOutput, DirectContext context, HairTransmissionData hair)
	{
		[branch] if (SharedData::hairSpecularSettings.EnableBacklighting)
		{
			const float3 L = normalize(context.lightDir);
			const float scatter = GetForwardScatter(dot(hair.viewDir, L), hair);
			if (scatter <= 0.0)
				return;

			const float occlusion = GetHeadOcclusion(hair.normal, hair.viewDir, L);
			float3 transmission = hair.tint * (scatter * hair.thinness * occlusion * SharedData::hairSpecularSettings.Strength * hair.darkGain);
			transmission *= context.lightColor * context.detailedShadow;
#if defined(TRUE_PBR)
			transmission *= BRDF::Diffuse_Lambert();
#else
			transmission *= Color::BRDFScale;
#endif
			lightingOutput.transmission += transmission;
		}
	}
}

#endif  // HAIR_TRANSMISSION_HLSLI
