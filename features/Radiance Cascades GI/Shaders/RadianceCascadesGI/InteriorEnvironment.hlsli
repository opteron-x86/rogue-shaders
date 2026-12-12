#ifndef __RCGI_INTERIOR_ENVIRONMENT__
#define __RCGI_INTERIOR_ENVIRONMENT__

#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t18);
#endif

// Shared between the reference outermost trace and the compact interior path.
float3 InteriorEnvironmentRadiance(float3 rayDirWS)
{
	float3 envColor;
#if defined(DYNAMIC_CUBEMAPS)
	if (EnableDynamicCubemaps != 0u) {
		envColor = ColorManagement::SceneToLinear(max(EnvTexture.SampleLevel(SamplerLinearClamp, rayDirWS, 4.0), 0.0));
	} else
#endif
	{
		envColor = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(rayDirWS))));
	}
	return RadianceCascades::CompressRadiance(envColor * (InteriorFallbackWeight * GIStrength));
}

#endif
