// Reduce 4x4 blocks to dual-channel depth: .x = farthest depth (occlusion culling), .y = closest depth (SSR).
#ifdef REVERSE_Z
Texture2D<float> SrcDepth : register(t0);
#else
Texture2D<unorm float> SrcDepth : register(t0);
#endif

RWTexture2D<float2> HiZ : register(u0);

// Must match HiZPyramid::kDownsampleFactor.
#define HIZ_DOWNSAMPLE_FACTOR 4

cbuffer HiZParams : register(b0)
{
	uint2 SrcSize;
	uint2 DstSize;
};

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	if (any(tid.xy >= DstSize))
		return;

	const int2 sourceOrigin = int2(tid.xy) * HIZ_DOWNSAMPLE_FACTOR;

	// Far-depth padding keeps partial tiles conservative for both occlusion culling and ray marching.
#ifdef REVERSE_Z
	float farthestDepth = 1.0;
	float closestDepth = 0.0;
#else
	float farthestDepth = 0.0;
	float closestDepth = 1.0;
#endif
	[unroll] for (int y = 0; y < HIZ_DOWNSAMPLE_FACTOR; ++y)
	{
		[unroll] for (int x = 0; x < HIZ_DOWNSAMPLE_FACTOR; ++x)
		{
			const int2 sourcePixel = sourceOrigin + int2(x, y);
#ifdef REVERSE_Z
			const float sampleDepth = all(sourcePixel < int2(SrcSize)) ? SrcDepth.Load(int3(sourcePixel, 0)) : 0.0;
			farthestDepth = min(farthestDepth, sampleDepth);
			closestDepth = max(closestDepth, sampleDepth);
#else
			const float sampleDepth = all(sourcePixel < int2(SrcSize)) ? SrcDepth.Load(int3(sourcePixel, 0)) : 1.0;
			farthestDepth = max(farthestDepth, sampleDepth);
			closestDepth = min(closestDepth, sampleDepth);
#endif
		}
	}

	HiZ[tid.xy] = float2(farthestDepth, closestDepth);
}
