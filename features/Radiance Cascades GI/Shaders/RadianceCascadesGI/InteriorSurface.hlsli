#ifndef __RCGI_INTERIOR_SURFACE__
#define __RCGI_INTERIOR_SURFACE__

// 64 x 64 x 32 absolute world cells, wrapped into 4 MiB. Shifting the volume
// changes ownership only on newly exposed slabs. Verify full signed coordinates
// before using any slot, including when a ray leaves the volume.
struct InteriorSurface
{
	int3 cell;
	uint observedMS;
	float3 radiance;
	uint plane;  // Octahedral 8:8 normal and FP16 signed plane offset from center
};

namespace Interior
{
	static const float kSpacing = 32.0;
	static const uint kLifetimeMS = 1800u;
	static const uint3 kSize = uint3(64, 64, 32);

	uint Slot(int3 cell)
	{
		const uint3 wrapped = uint3(cell) & (kSize - 1u);
		return wrapped.x + kSize.x * (wrapped.y + kSize.y * wrapped.z);
	}

	float3 Center(int3 cell)
	{
		return (float3(cell) + 0.5) * kSpacing - FrameBuffer::CameraPosAdjust.xyz;
	}

	uint Age(uint observed)
	{
		// 0 is the invalid stamp. Unsigned subtraction handles clock wrap.
		return (InteriorTimeMS | 1u) - observed;
	}

	bool Valid(InteriorSurface surface, int3 cell)
	{
		return surface.observedMS != 0u && Age(surface.observedMS) < kLifetimeMS && all(surface.cell == cell);
	}

	uint PackPlane(float3 normalWS, float offset)
	{
		const uint2 packed = uint2(round(saturate(RadianceCascades::OctEncode(normalWS)) * 255.0));
		return packed.x | (packed.y << 8u) | (f32tof16(offset) << 16u);
	}

	float3 PlaneNormal(uint packed)
	{
		return RadianceCascades::OctDecode(float2(packed & 255u, (packed >> 8u) & 255u) / 255.0);
	}

	float PlaneOffset(uint packed)
	{
		return f16tof32(packed >> 16u);
	}
}

#endif
