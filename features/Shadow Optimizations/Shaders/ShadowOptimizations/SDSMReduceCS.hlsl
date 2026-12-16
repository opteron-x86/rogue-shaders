#include "Common/SharedData.hlsli"

Texture2D<float2> Pyramid : register(t0);
RWBuffer<float2> DepthRange : register(u0);
groupshared float2 Extrema[256];

// One group owns the entire reduction. Mip zero is already quarter resolution.
[numthreads(256, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
	uint width, height, levels;
	Pyramid.GetDimensions(2, width, height, levels);
	uint mip = 2;
	if (width > 160 || height > 96) {
		mip = min(3u, levels - 1u);
		Pyramid.GetDimensions(mip, width, height, levels);
	}
	float2 limits = float2(SharedData::CameraData.x, 0);
	for (uint i = lane; i < width * height; i += 256) {
		float2 depths = Pyramid.Load(int3(i % width, i / width, mip));
		// Ignore sky and padded tiles. A mixed silhouette still has a valid nearest depth.
		if (depths.y != FrameBuffer::FarPlaneDepth()) {
			float nearest = SharedData::GetScreenDepth(depths.y);
			float farthest = depths.x == FrameBuffer::FarPlaneDepth() ? nearest : SharedData::GetScreenDepth(depths.x);
			limits = float2(min(limits.x, nearest), max(limits.y, farthest));
		}
	}
	Extrema[lane] = limits;
	[unroll] for (uint stride = 128; stride > 0; stride >>= 1) {
		GroupMemoryBarrierWithGroupSync();
		if (lane < stride) {
			float2 other = Extrema[lane + stride];
			limits = float2(min(limits.x, other.x), max(limits.y, other.y));
			Extrema[lane] = limits;
		}
	}
	if (lane == 0)
		DepthRange[0] = limits;
}
