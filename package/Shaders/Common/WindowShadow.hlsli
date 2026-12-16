#ifndef WINDOW_SHADOW_HLSLI
#define WINDOW_SHADOW_HLSLI

namespace WindowShadow
{
	static const uint CoverageLevels = 15u;
	static const uint OpenCoverageMask = (CoverageLevels << 1u) | 1u;
	static const uint TransmitOnlyBit = OpenCoverageMask + 1u;
	static const uint EntryDepthMask = ~(OpenCoverageMask | TransmitOnlyBit);

	float EntryDepth(float entry)
	{
		return asfloat(asuint(entry) & EntryDepthMask);
	}

	// MAX blending selects the furthest entry, with its coverage and alpha-test result in the low bits.
	float Encode(float depth, bool open)
	{
		float ordered = depth < 0 ? rcp(1.0f - depth) : 1.0f + depth;
		return asfloat((asuint(ordered) & EntryDepthMask) | (open ? OpenCoverageMask : 0u));
	}

	float EncodePane(float depth, float alpha, float threshold, bool transmitOnly = false)
	{
		bool open = alpha < threshold;
		float coverage = float(open);
		if (threshold > 0 && threshold < 1)
			coverage = open ? 1.0f - 0.5f * alpha / threshold : 0.5f * (1.0f - alpha) / (1.0f - threshold);
		uint levels = (uint)round(saturate(coverage) * CoverageLevels);
		return asfloat(asuint(Encode(depth, false)) | (transmitOnly ? TransmitOnlyBit : 0u) | (levels << 1u) | uint(open));
	}

	float Coverage(float entry)
	{
		return float((asuint(entry) >> 1u) & CoverageLevels) / CoverageLevels;
	}

	bool Open(float entry)
	{
		return (asuint(entry) & 1u) != 0;
	}

	bool ReachesPane(float depth, float entry)
	{
		return Encode(depth, false) >= EntryDepth(entry);
	}

	bool KeepCaster(float depth, float entry)
	{
		return (asuint(entry) & TransmitOnlyBit) != 0u || ReachesPane(depth, entry);
	}

	// Mapped opening masks store opacity. Ordinary translucent materials
	// instead use diffuse alpha as the coverage of the colored filter.
	float Transmission(float channel, float luminance, float alpha, float saturation, bool mapped)
	{
		float tint = saturate(luminance + (channel - luminance) * saturation);
		return mapped ? tint * (1.0f - saturate(alpha)) : 1.0f + (tint - 1.0f) * saturate(alpha);
	}

	float ApplyTransmission(float value, bool active)
	{
		return active ? value : 1.0f;
	}

#ifndef __cplusplus
#	ifdef DIRECTIONAL_SHADOW_DATA_HLSLI
	Texture2DArray<float4> ColoredShadows : register(t46);

	float3 SampleTransmittance(uint cascade, float3 positionLS)
	{
		float3 result = 1.0;
		[branch] if (SharedData::HasColoredShadows && cascade < 2u && all(positionLS.xy >= 0.0) && all(positionLS.xy < 1.0)) {
			float4 pane = ColoredShadows.SampleLevel(LinearSampler, float3(positionLS.xy, cascade), 0);
			// Alpha stores the furthest pane depth. Never tint a sunward receiver.
			bool behind = positionLS.z >= pane.w;
			result = float3(ApplyTransmission(pane.r, behind), ApplyTransmission(pane.g, behind), ApplyTransmission(pane.b, behind));
		}
		return result;
	}

	float3 SceneTransmittance(float3 position)
	{
		const DirectionalShadowLightData sun = DirectionalShadowLights[0];
		const float depth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(position));
		float3 color = 1.0;
		[branch] if (depth < sun.EndSplitDistances.y) {
			const float4 world = float4(position + FrameBuffer::CameraPosAdjust.xyz, 1);
			const uint cascade = uint(depth >= sun.EndSplitDistances.x);
			color = SampleTransmittance(cascade, mul(sun.ShadowProj[cascade], world).xyz);
			[branch] if (cascade == 0 && depth > sun.StartSplitDistances.y) {
				float3 farColor = SampleTransmittance(1, mul(sun.ShadowProj[1], world).xyz);
				color = lerp(color, farColor, smoothstep(sun.StartSplitDistances.y, sun.EndSplitDistances.x, depth));
			}
			if (cascade == 1 && sun.DistantStartSplit > 0.0 && sun.DistantEndSplit > sun.EndSplitDistances.y)
				color = lerp(color, 1.0, smoothstep(sun.DistantStartSplit, sun.EndSplitDistances.y, depth));
		}
		return color;
	}
#	endif

	Texture2D<float> NearEntry : register(t47);
	Texture2D<float> FarEntry : register(t48);
	Texture2D<float> DistantEntry : register(t49);
#if defined(RENDER_SHADOWMAP)
	// Physical Sky uses t69 in lighting passes.
	Texture2D<float> CasterEntry : register(t69);

	void ClipSunwardCaster(float2 rasterPosition, float casterDepth)
	{
		float entry = CasterEntry.Load(int3(int2(rasterPosition.xy), 0));
		if (!KeepCaster(casterDepth, entry))
			discard;
	}
#endif

	float TexelVisibility(Texture2D<float> entries, int2 texel, float receiver)
	{
		float entry = entries.Load(int3(texel, 0));
		return receiver >= EntryDepth(entry) ? Coverage(entry) : 0;
	}

	float ReceiverVisibility(Texture2D<float> entries, float3 positionLS, bool filtered)
	{
		float result = 1.0;
		uint width, height;
		entries.GetDimensions(width, height);
		[branch] if (width != 0) {
			float2 texel = positionLS.xy * float2(width, height);
			float receiver = Encode(positionLS.z, false);
			if (!filtered) {
				float entry = entries.Load(int3(int2(floor(texel)), 0));
				result = float(Open(entry) && receiver >= EntryDepth(entry));
			} else {
				texel -= 0.5;
				int2 base = int2(floor(texel));
				float2 fraction = frac(texel);
				float4 weightX = float4(1.0 - fraction.x, 1, 1, fraction.x);
				float4 weightY = float4(1.0 - fraction.y, 1, 1, fraction.y);
				// A 3x3 PCF footprint has four bilinear contributions per axis.
				float visibility = 0;
				[unroll] for (int y = 0; y < 4; ++y)
					[unroll] for (int x = 0; x < 4; ++x)
						visibility += weightX[asuint(x)] * weightY[asuint(y)] * TexelVisibility(entries, base + int2(x - 1, y - 1), receiver);
				result = visibility / 9.0;
			}
		}
		return result;
	}

	float Visibility(uint cascade, float3 positionLS, bool filtered = true)
	{
		float visibility = 1.0;
		[branch] if (cascade == 0)
			visibility = ReceiverVisibility(NearEntry, positionLS, filtered);
		else [branch] if (cascade == 1)
			visibility = ReceiverVisibility(FarEntry, positionLS, filtered);
		else
			visibility = ReceiverVisibility(DistantEntry, positionLS, filtered);
		return visibility;
	}
#endif
}
#endif
