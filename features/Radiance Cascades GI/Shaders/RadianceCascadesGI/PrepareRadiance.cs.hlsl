// Builds a 5-mip half-resolution linear surface radiance pyramid from kMAIN, masking sky pixels
// so the sun disc and sky gradient cannot bleed into near-field screen-space bounce samples.
// With MultiBounce > 0, last frame's resolved GI (reprojected) times albedo is added as extra emitted
// light, so each frame carries one more bounce than the last.

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> MainColorTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);
Texture2D<float4> PrevIlYTexture : register(t2);     // Last frame's final L1 SH luminance (history)
Texture2D<float2> PrevIlCoCgTexture : register(t3);  // Last frame's final chroma (history)
Texture2D<uint> PrevHistoryTexture : register(t4);   // Last frame's depth and world normal
Texture2D<float2> MotionVectorTexture : register(t5);
Texture2D<unorm float3> NormalRoughnessTexture : register(t6);
Texture2D<unorm float3> AlbedoTexture : register(t7);

RWTexture2D<float3> OutRadianceMip0 : register(u0);
RWTexture2D<float3> OutRadianceMip1 : register(u1);
RWTexture2D<float3> OutRadianceMip2 : register(u2);
RWTexture2D<float3> OutRadianceMip3 : register(u3);
RWTexture2D<float3> OutRadianceMip4 : register(u4);
RWTexture2D<float> OutDepthCopy : register(u5);  // Optional R32_FLOAT native depth copy for DX12 SM 6.6 interop

groupshared float3 gsRadiance[16][16];

float3 LoadLinearSurfaceRadiance(int2 fullCoord, int2 maxCoord)
{
	int2 clamped = clamp(fullCoord, int2(0, 0), maxCoord);
	float rawDepth = DepthTexture.Load(int3(clamped, 0)).x;
	if (ActiveBackendMode != 0u && all(fullCoord <= maxCoord)) {
		OutDepthCopy[fullCoord] = rawDepth;
	}
	float stdDepth = FrameBuffer::ToStandardDepth(rawDepth);
	if (stdDepth >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
		return 0.0;

	float3 decoded = PreExposure::Decode(MainColorTexture.Load(int3(clamped, 0)).rgb);
	float3 lin = ColorManagement::SceneToLinear(decoded);
	return RadianceCascades::CompressRadiance(lin);
}

// Last frame's GI irradiance at this surface, decoded exactly as DeferredCompositeCS SampleSSGI does,
// times albedo and MultiBounce. Returns 0 where the reprojected history belongs to another surface.
float3 LoadMultiBounceRadiance(int2 fullCoord, int2 maxCoord)
{
	const int2 px = clamp(fullCoord, int2(0, 0), maxCoord);
	const float stdZ = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(px, 0)).x);
	if (stdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
		return 0.0;
	const float linZ = RadianceCascades::StandardDepthToLinear(stdZ);
	if (linZ < RadianceCascades::kFirstPersonZ)
		return 0.0;

	const float2 uv = (float2(px) + 0.5) * RcpFrameDim;
	const float2 motion = MotionVectorTexture.Load(int3(px, 0)).xy;
	if (!RadianceCascades::IsFiniteFloat(motion.x) || !RadianceCascades::IsFiniteFloat(motion.y))
		return 0.0;
	const float2 prevUV = uv + motion;
	if (any(prevUV < 0.0) || any(prevUV >= 1.0))
		return 0.0;
	const int2 prevPx = clamp(int2(prevUV * FrameDim), int2(0, 0), maxCoord);

	// Same camera-motion-aware depth match as the temporal filter.
	const float3 currWS = RadianceCascades::ReconstructWorldPos(uv, stdZ);
	const float3 prevRelWS = currWS + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
	const float predictedPrevLinZ = max(mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(prevRelWS, 1.0)).w, 1.0);
	const float3 normalVS = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(px, 0)).xy), float3(0.0, 0.0, -1.0));
	const float3 normalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const uint packed = PrevHistoryTexture.Load(int3(prevPx, 0));
	const float confidence = RadianceCascades::HistoryConfidence(packed, predictedPrevLinZ, normalWS);
	if (confidence <= 1e-4)
		return 0.0;
	const float4 ilYSh = PrevIlYTexture.Load(int3(prevPx, 0));
	float ilY = 0.0;
	if (ilYSh.x > 1e-6) {
		ilY = (dot(ilYSh.yzw, ilYSh.yzw) > 1e-12) ?
		          SphericalHarmonics::SHHallucinateZH3Irradiance(ilYSh, normalWS) :
		          max(0.0, SphericalHarmonics::FuncProductIntegral(ilYSh, SphericalHarmonics::EvaluateCosineLobe(normalWS)));
	}
	const float3 il = max(0.0, Color::YCoCgToRGB(float3(ilY, PrevIlCoCgTexture.Load(int3(prevPx, 0)).xy)));
	const float3 linAlbedo = ColorManagement::SceneToLinear(AlbedoTexture.Load(int3(px, 0)) / Color::PBRLightingScale);
	return RadianceCascades::SanitizeFloat3(il * linAlbedo * (MultiBounce * confidence));
}

float3 Reduce2x2(uint2 gtid, uint stride)
{
	return 0.25 * (gsRadiance[gtid.x][gtid.y] +
					  gsRadiance[gtid.x + stride][gtid.y] +
					  gsRadiance[gtid.x][gtid.y + stride] +
					  gsRadiance[gtid.x + stride][gtid.y + stride]);
}

[numthreads(16, 16, 1)] void main(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID) {
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 base = int2(dtid) * 2;

	float3 color = 0.25 * (LoadLinearSurfaceRadiance(base + int2(0, 0), maxFull) +
							  LoadLinearSurfaceRadiance(base + int2(1, 0), maxFull) +
							  LoadLinearSurfaceRadiance(base + int2(0, 1), maxFull) +
							  LoadLinearSurfaceRadiance(base + int2(1, 1), maxFull));

	// One history sample per half-res texel: indirect light is smooth, so the 2x2 average adds little.
	[branch] if (MultiBounce > 0.0)
	{
		color = RadianceCascades::CompressRadiance(color + LoadMultiBounceRadiance(base, maxFull));
	}

	uint2 mip0Dim;
	OutRadianceMip0.GetDimensions(mip0Dim.x, mip0Dim.y);
	if (all(dtid < mip0Dim))
		OutRadianceMip0[dtid] = color;

	gsRadiance[gtid.x][gtid.y] = color;
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 1u) == 0u))
	{
		color = Reduce2x2(gtid, 1u);
		uint2 mip1Dim;
		OutRadianceMip1.GetDimensions(mip1Dim.x, mip1Dim.y);
		uint2 dst = dtid >> 1u;
		if (all(dst < mip1Dim))
			OutRadianceMip1[dst] = color;
		gsRadiance[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 3u) == 0u))
	{
		color = Reduce2x2(gtid, 2u);
		uint2 mip2Dim;
		OutRadianceMip2.GetDimensions(mip2Dim.x, mip2Dim.y);
		uint2 dst = dtid >> 2u;
		if (all(dst < mip2Dim))
			OutRadianceMip2[dst] = color;
		gsRadiance[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 7u) == 0u))
	{
		color = Reduce2x2(gtid, 4u);
		uint2 mip3Dim;
		OutRadianceMip3.GetDimensions(mip3Dim.x, mip3Dim.y);
		uint2 dst = dtid >> 3u;
		if (all(dst < mip3Dim))
			OutRadianceMip3[dst] = color;
		gsRadiance[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();

	[branch] if (all((gtid & 15u) == 0u))
	{
		color = Reduce2x2(gtid, 8u);
		uint2 mip4Dim;
		OutRadianceMip4.GetDimensions(mip4Dim.x, mip4Dim.y);
		uint2 dst = dtid >> 4u;
		if (all(dst < mip4Dim))
			OutRadianceMip4[dst] = color;
	}
}
