// Complete only the last screen-space interval. Its transmittance still
// represents actual traced geometry, so remembered light never adds AO.
#include "RadianceCascadesGI/Common.hlsli"
#include "RadianceCascadesGI/InteriorSurface.hlsli"

Texture2D<float4> NearAtlas : register(t0);
Texture2D<float> ProbeDepth : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float> DepthTexture : register(t3);
StructuredBuffer<InteriorSurface> Surfaces : register(t4);
StructuredBuffer<float4> Environment : register(t5);
RWTexture2D<float4> OutMerged : register(u0);

// Homogeneous frustum clip. Intersect the first crossed screen edge or
// near plane even when the endpoint projects behind the camera.
float ExitDistance(float4 start, float4 end, float lengthWS)
{
	const float zNear = max(SharedData::CameraData.y * 1.05, 1.0);
	const float4 from = start.w + float4(start.xy, -start.xy);
	const float4 to = end.w + float4(end.xy, -end.xy);
	const float4 edge = to < 0.0 ? from / max(from - to, 1e-5) : 1.0;
	const float nearEdge = end.w < zNear ? (start.w - zNear) / max(start.w - end.w, 1e-5) : 1.0;
	return lengthWS * saturate(min(nearEdge, min(min(edge.x, edge.y), min(edge.z, edge.w))));
}

bool Blocked(float4 clip)
{
	const float2 uv = clip.xy / max(clip.w, 1e-4) * float2(0.5, -0.5) + 0.5;
	const int2 px = clamp(int2(uv * FrameDim), int2(0, 0), int2(FrameDim) - 1);
	const float stdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(px, 0)));
	return clip.w > RadianceCascades::StandardDepthToLinear(stdZ) + max(NormalBias, 1.0);
}

// Exact grid traversal from the screen boundary to the finite search radius.
// A back-facing plane blocks farther light, but does not radiate through a wall.
float3 ContinueRay(float3 originWS, float3 dirWS, float startT, float stopT, float confidence, float3 fallback)
{
	const float3 startWS = originWS + dirWS * startT;
	const float3 startCell = (startWS + FrameBuffer::CameraPosAdjust.xyz) / Interior::kSpacing;
	int3 cell = int3(floor(startCell));
	const int3 stepCell = dirWS >= 0.0 ? 1 : -1;
	const float3 stride = Interior::kSpacing / max(abs(dirWS), 1e-6);
	const float3 offset = frac(startCell);
	float3 crossing = startT + (dirWS >= 0.0 ? 1.0 - offset : offset) * stride;
	float enter = startT;
	[loop] for (uint i = 0u; i < 14u && enter < stopT; ++i)
	{
		const float leave = min(stopT, min(crossing.x, min(crossing.y, crossing.z)));
		const InteriorSurface source = Surfaces[Interior::Slot(cell)];
		[branch] if (Interior::Valid(source, cell))
		{
			const float3 normal = Interior::PlaneNormal(source.plane);
			const float facing = -dot(normal, dirWS);
			const float delta = dot(originWS - Interior::Center(cell), normal) - Interior::PlaneOffset(source.plane);
			const float hitT = delta / (facing >= 0.0 ? max(facing, 1e-5) : min(facing, -1e-5));
			if (hitT >= enter - 0.25 && hitT <= leave + 0.25) {
				if (facing <= 0.1 || hitT < Interior::kSpacing * 0.5)
					return fallback;
				const float age = float(Interior::Age(source.observedMS));
				const float freshness = 1.0 - smoothstep(700.0, float(Interior::kLifetimeMS), age);
				const float edge = smoothstep(0.0, 12.0, hitT - startT);
				const float range = 1.0 - smoothstep(stopT * 0.6, stopT, hitT);
				const float weight = InteriorCacheWeight * confidence * freshness * edge * range * smoothstep(0.1, 0.7, facing);
				const float3 bounce = RadianceCascades::CompressRadiance(source.radiance * GIStrength);
				return lerp(fallback, bounce, saturate(weight));
			}
		}
		const bool3 crossed = crossing <= leave;
		crossing += crossed ? stride : 0.0;
		cell += crossed ? stepCell : 0;
		enter = leave;
	}
	return fallback;
}

float3 InteriorMiss(int2 px, float depth, float viewZ, uint2 dirCoord, float3 fallback)
{
	const float3 dirWS = RadianceCascades::OctDecode((float2(dirCoord) + 0.5) / float(AngularRes));
	const float3 normalVS = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(px, 0)).xy);
	const float3 normalWS = RadianceCascades::SafeNormalize(mul((float3x3)FrameBuffer::CameraViewInverse, normalVS));
	const float cosine = dot(normalWS, dirWS);
	if (cosine <= 0.04)
		return fallback;

	const float2 uv = (float2(px) + 0.5) * RcpFrameDim;
	const float3 surfaceWS = RadianceCascades::ReconstructWorldPos(uv, depth);
	const float3 originWS = surfaceWS + normalWS * (NormalBias * (1.0 + viewZ * 0.002));
	// Limit reads to the inner part of the moving volume, even at steep angles.
	if (any(abs(originWS) > (float3(Interior::kSize) * 0.5 - 1.0) * Interior::kSpacing))
		return fallback;
	const float radius = 224.0;
	const float4 start = mul(FrameBuffer::CameraViewProj, float4(originWS, 1.0));
	const float4 end = start + mul(FrameBuffer::CameraViewProj, float4(dirWS * radius, 0.0));
	const float exitT = ExitDistance(start, end, radius);
	if (exitT >= radius)
		return fallback;
	// Reject a visible blocker missed by the jittered trace (also covers
	// the first interval when this is a coarser near-field probe).
	if (exitT > 2.0 && (Blocked(lerp(start, end, 0.5 * exitT / radius)) || Blocked(lerp(start, end, 0.95 * exitT / radius))))
		return fallback;

	return ContinueRay(originWS, dirWS, exitT, radius, smoothstep(0.04, 0.55, cosine), fallback);
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	if (any(dtid >= ProbeGridDim * AngularRes))
		return;
	const uint2 dirCoord = dtid / ProbeGridDim;
	const uint2 probeCoord = dtid - dirCoord * ProbeGridDim;
	const float4 interval = NearAtlas.Load(int3(dtid, 0));
	const float depth = ProbeDepth.Load(int3(probeCoord, 0));
	const float viewZ = RadianceCascades::StandardDepthToLinear(depth);
	if (depth >= 1.0 - RadianceCascades::kSkyDepthEpsilon || viewZ < RadianceCascades::kFirstPersonZ || viewZ > DepthFadeEnd || interval.a <= 0.0) {
		OutMerged[dtid] = interval;
		return;
	}

	float3 farLight = Environment[dirCoord.y * AngularRes + dirCoord.x].rgb;
	[branch] if (interval.a >= 0.999 && InteriorCacheWeight > 0.0)
	{
		const int2 px = RadianceCascades::ComputeProbePixel(probeCoord, BaseProbeSpacing << CascadeIndex, int2(FrameDim) - 1);
		farLight = InteriorMiss(px, depth, viewZ, dirCoord, farLight);
	}
	OutMerged[dtid] = float4(interval.rgb + interval.a * farLight, interval.a);
}
