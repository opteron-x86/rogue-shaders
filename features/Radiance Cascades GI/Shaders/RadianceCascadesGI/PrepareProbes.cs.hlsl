#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
RWTexture2D<float4> OutOrigins : register(u0);
RWTexture2D<float> OutProbeDepth : register(u1);

[numthreads(8, 8, 1)] void main(uint2 probeCoord : SV_DispatchThreadID)
{
	if (any(probeCoord >= ProbeGridDim))
		return;

	const uint probeSpacing = max(BaseProbeSpacing, 1u) << CascadeIndex;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 probePixel = RadianceCascades::ComputeProbePixel(probeCoord, probeSpacing, maxFull);

	const float probeStdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(probePixel, 0)).x);
	OutProbeDepth[probeCoord] = probeStdDepth;
	OutOrigins[probeCoord] = RadianceCascades::TraceOrigin(NormalRoughnessTexture, probePixel, probeStdDepth);
}
