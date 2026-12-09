// Blur passes of the menu background blur (src/Menu/BackgroundBlur.cpp)
// The scene is box-filtered to quarter resolution, then a dual filter takes it down to 1/16 and back up to 1/4.
// Dual filter: Marius Bjorge, "Bandwidth-Efficient Rendering", SIGGRAPH 2015.

cbuffer BlurBuffer : register(b0)
{
	float4 TexelSize;  // xy = texel size of InputTexture in UV, zw = unused
};

SamplerState LinearSampler : register(s0);
Texture2D InputTexture : register(t0);

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float2 TexCoord: TEXCOORD0;
};

// Fullscreen triangle; every blur and composite pass draws three vertices with no vertex buffer
VS_OUTPUT VS_Main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT output;
	output.TexCoord = float2((vertexID << 1) & 2, vertexID & 2);
	output.Position = float4(output.TexCoord * 2.0f - 1.0f, 0.0f, 1.0f);
	output.Position.y = -output.Position.y;
	return output;
}

float4 Tap(float2 uv)
{
	return InputTexture.SampleLevel(LinearSampler, uv, 0.0f);
}

// Average of the 4x4 input texels under one quarter-resolution output texel. Each bilinear tap lands on the shared
// corner of a 2x2 quad, so every texel weighs the same and nothing between the taps is skipped.
float4 PS_Downsample(VS_OUTPUT input) :
	SV_TARGET
{
	const float2 uv = input.TexCoord;
	const float2 o = TexelSize.xy;
	float4 sum = Tap(uv + float2(-o.x, -o.y));
	sum += Tap(uv + float2(o.x, -o.y));
	sum += Tap(uv + float2(-o.x, o.y));
	sum += Tap(uv + float2(o.x, o.y));
	return sum * 0.25f;
}

// Halves the resolution: the centre weighs 4, the four diagonal taps one input texel out weigh 1 each
float4 PS_Down(VS_OUTPUT input) :
	SV_TARGET
{
	const float2 uv = input.TexCoord;
	const float2 o = TexelSize.xy;
	float4 sum = Tap(uv) * 4.0f;
	sum += Tap(uv + float2(-o.x, -o.y));
	sum += Tap(uv + float2(o.x, -o.y));
	sum += Tap(uv + float2(-o.x, o.y));
	sum += Tap(uv + float2(o.x, o.y));
	return sum * 0.125f;
}

// Doubles the resolution with an 8-tap tent: axis taps one input texel out weigh 1, diagonal taps half a texel out weigh 2
float4 PS_Up(VS_OUTPUT input) :
	SV_TARGET
{
	const float2 uv = input.TexCoord;
	const float2 o = TexelSize.xy;
	const float2 h = o * 0.5f;
	float4 sum = Tap(uv + float2(-o.x, 0.0f));
	sum += Tap(uv + float2(o.x, 0.0f));
	sum += Tap(uv + float2(0.0f, -o.y));
	sum += Tap(uv + float2(0.0f, o.y));
	sum += Tap(uv + float2(-h.x, -h.y)) * 2.0f;
	sum += Tap(uv + float2(h.x, -h.y)) * 2.0f;
	sum += Tap(uv + float2(-h.x, h.y)) * 2.0f;
	sum += Tap(uv + float2(h.x, h.y)) * 2.0f;
	return sum * (1.0f / 12.0f);
}
