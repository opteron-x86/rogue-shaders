// Each set of four child directions shares the same probe locations and depth weights.
// Average both radiance and transmittance once before the next level's bilateral merge.
#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> FarCascadeAtlas : register(t0);
RWTexture2D<float4> OutReduced : register(u0);
#ifdef RCGI_SEPARATE_AO
Texture2D<float> FarCascadeAo : register(t1);
RWTexture2D<unorm float> OutReducedAo : register(u1);
#endif

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	if (any(dtid >= NextProbeGridDim * AngularRes))
		return;

	// Direction-first layout. Adjacent directions are one entire probe grid apart.
	const uint2 parentDir = dtid / NextProbeGridDim;
	const uint2 base = dtid + parentDir * NextProbeGridDim;
	const uint2 dx = uint2(NextProbeGridDim.x, 0u);
	const uint2 dy = uint2(0u, NextProbeGridDim.y);
	float4 sum = FarCascadeAtlas.Load(int3(base, 0));
	sum += FarCascadeAtlas.Load(int3(base + dx, 0));
	sum += FarCascadeAtlas.Load(int3(base + dy, 0));
	sum += FarCascadeAtlas.Load(int3(base + dx + dy, 0));
	OutReduced[dtid] = 0.25 * sum;
#ifdef RCGI_SEPARATE_AO
	float ao = FarCascadeAo.Load(int3(base, 0));
	ao += FarCascadeAo.Load(int3(base + dx, 0));
	ao += FarCascadeAo.Load(int3(base + dy, 0));
	ao += FarCascadeAo.Load(int3(base + dx + dy, 0));
	OutReducedAo[dtid] = 0.25 * ao;
#endif
}
