// Each thread owns one world cell. Gather a visible sample from the actual
// depth buffer instead of racing per-pixel scatters or reading GI feedback.
#include "RadianceCascadesGI/Common.hlsli"
#include "RadianceCascadesGI/InteriorSurface.hlsli"

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float2> MotionVectorTexture : register(t3);
RWStructuredBuffer<InteriorSurface> Surfaces : register(u0);

bool Stationary(float3 surfaceWS, int2 pixel)
{
	const float3 previousWS = surfaceWS + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
	const float4 previous = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previousWS, 1.0));
	const float4 current = mul(FrameBuffer::CameraViewProjUnjittered, float4(surfaceWS, 1.0));
	if (previous.w <= 0.0 || current.w <= 0.0)
		return false;
	// Match the game's unjittered camera motion. Ignore moving actors and
	// invalid motion rather than leaving a lit copy behind as they move.
	const float2 expected = float2(0.5, -0.5) * (previous.xy / previous.w - current.xy / current.w);
	const float2 motion = MotionVectorTexture.Load(int3(pixel, 0));
	return all(abs(motion - expected) * FrameDim <= 1.25);
}

float3 SurfaceRadiance(int2 px)
{
	const float3 decoded = PreExposure::Decode(MainColorTexture.Load(int3(px, 0)).rgb);
	return RadianceCascades::CompressRadiance(ColorManagement::SceneToLinear(decoded));
}

// One hot texel should not become a 32-unit light patch for the next turn.
// Trim the brightest and darkest whole samples to keep their hues together.
// Depth and normal checks prevent the filter from crossing a silhouette.
float3 FilterSurface(int2 px, float viewZ, float3 normalVS)
{
	const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
	const float3 center = SurfaceRadiance(px);
	const float4 first = float4(center, Color::RGBToLuminance(center));
	float4 brightest = first;
	float4 darkest = first;
	float3 sum = center;
	uint count = 1u;
	const float tolerance = max(1.5, 2.0 * viewZ * max(RcpFrameDim.x, RcpFrameDim.y));
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const int2 q = px + offsets[i];
		if (any(q < 0) || any(q >= int2(FrameDim)))
			continue;
		const float depth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(q, 0)));
		const float3 normal = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(q, 0)).xy);
		if (abs(RadianceCascades::StandardDepthToLinear(depth) - viewZ) > tolerance || dot(normal, normalVS) < 0.9)
			continue;
		const float3 rgb = SurfaceRadiance(q);
		const float4 sample = float4(rgb, Color::RGBToLuminance(rgb));
		brightest = sample.w > brightest.w ? sample : brightest;
		darkest = sample.w <= darkest.w ? sample : darkest;
		sum += rgb;
		++count;
	}
	if (count < 4u)
		return center;
	return max(sum - brightest.rgb - darkest.rgb, 0.0) / float(count - 2u);
}

[numthreads(4, 4, 4)] void main(uint3 tid : SV_DispatchThreadID) {
	const int3 origin = int3(floor(FrameBuffer::CameraPosAdjust.xyz / Interior::kSpacing));
	const int3 cell = origin + int3(tid) - int3(Interior::kSize / 2u);
	const uint slot = Interior::Slot(cell);
	const float3 center = Interior::Center(cell);
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(center, 1.0));

	InteriorSurface old = (InteriorSurface)0;
	if (ResetHistory == 0u)
		old = Surfaces[slot];
	const bool retained = Interior::Valid(old, cell);
	if (clip.w <= 0.0 || any(abs(clip.xy) >= clip.w)) {
		if (!retained && (ResetHistory != 0u || old.observedMS != 0u))
			Surfaces[slot] = (InteriorSurface)0;
		return;
	}

	// On screen the new observation is authoritative, including an empty
	// cell or an occluder. Do not resurrect a previously hidden emitter.
	const float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
	const int2 px = clamp(int2(uv * FrameDim), int2(0, 0), int2(FrameDim) - 1);
	const float stdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(px, 0)));
	const float viewZ = RadianceCascades::StandardDepthToLinear(stdZ);
	const float3 surfaceWS = RadianceCascades::ReconstructWorldPos((float2(px) + 0.5) * RcpFrameDim, stdZ);
	const float3 delta = surfaceWS - center;
	if (!(stdZ < 1.0 - RadianceCascades::kSkyDepthEpsilon && viewZ >= RadianceCascades::kFirstPersonZ && viewZ < DepthFadeEnd &&
			all(delta >= -0.5 * Interior::kSpacing) && all(delta < 0.5 * Interior::kSpacing))) {
		if (ResetHistory != 0u || old.observedMS != 0u)
			Surfaces[slot] = (InteriorSurface)0;
		return;
	}
	const float3 normalVS = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(px, 0)).xy);
	const float3 normalWS = RadianceCascades::SafeNormalize(mul((float3x3)FrameBuffer::CameraViewInverse, normalVS));
	if (dot(normalWS, -surfaceWS) <= 0.0 || !Stationary(surfaceWS, px)) {
		Surfaces[slot] = (InteriorSurface)0;
		return;
	}

	const float3 radiance = FilterSurface(px, viewZ, normalVS);
	const float offset = dot(normalWS, delta);
	InteriorSurface fresh;
	fresh.cell = cell;
	fresh.observedMS = InteriorTimeMS | 1u;
	fresh.radiance = radiance;
	fresh.plane = Interior::PackPlane(normalWS, offset);
	if (retained && Interior::Age(old.observedMS) < 100u && dot(Interior::PlaneNormal(old.plane), normalWS) > 0.94 &&
		abs(Interior::PlaneOffset(old.plane) - offset) < 3.0) {
		// Damp sub-pixel shimmer only on a continuously observed, matching surface.
		fresh.radiance = lerp(old.radiance, radiance, 0.4);
	}
	Surfaces[slot] = fresh;
}
