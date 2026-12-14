// Run from the assembled Data/Shaders folder.
// cl /std:c++20 /EHsc LTCAreaLightsD3D11.cpp d3d11.lib d3dcompiler.lib
// Optional argument: a reference LTC.hlsli file from an earlier build.
#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace
{
	using Microsoft::WRL::ComPtr;
	using Pixel = std::array<float, 4>;
	constexpr UINT count = 8 * 65536;

	void Check(bool ok, const char* label)
	{
		if (!ok) {
			std::fprintf(stderr, "Failed %s\n", label);
			std::exit(1);
		}
	}

	void Require(HRESULT hr)
	{
		if (FAILED(hr)) {
			std::fprintf(stderr, "D3D error 0x%08lx\n", static_cast<unsigned long>(hr));
			std::exit(1);
		}
	}

	struct Includes : ID3DInclude
	{
		HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* bytes, UINT* count) noexcept override
		{
			std::ifstream file(name, std::ios::binary | std::ios::ate);
			if (!file)
				return E_FAIL;
			*count = static_cast<UINT>(file.tellg());
			auto* data = new char[*count];
			file.seekg(0).read(data, *count);
			*bytes = data;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE Close(LPCVOID bytes) noexcept override
		{
			delete[] static_cast<const char*>(bytes);
			return S_OK;
		}
	};

	// Include tiny sources and near-axis tubes as well as shapes crossing
	// the cosine horizon. Keep light type uniform within a wave.
	constexpr char source[] = R"(
struct SampleData {
	LTC::AreaLightData light;
	float3 receiver;
	float scale;
	float3 offset;
	float pad;
};
RWStructuredBuffer<float4> result : register(u0);
RWStructuredBuffer<SampleData> inputs : register(u1);
float randomValue(inout uint state)
{
	state = state * 1664525u + 1013904223u;
	uint x = (state ^ (state >> 16u)) * 2246822519u;
	return float(x >> 8u) / 16777216.0;
}
[numthreads(64, 1, 1)]
void generate(uint3 id : SV_DispatchThreadID)
{
	uint mode = id.x >> 16;
	uint seed = id.x + 1u;
	float azimuth = 6.28318531 * randomValue(seed);
	float3 u = float3(cos(azimuth), sin(azimuth), 0);
	float tilt = 3.14 * randomValue(seed);
	float3 v = float3(-u.y * cos(tilt), u.x * cos(tilt), sin(tilt));
	float radius = 0.25 + 6.0 * randomValue(seed);
	float3 P = float3(randomValue(seed), randomValue(seed), randomValue(seed)) * 1600.0 - 800.0;
	float3 offset = float3(randomValue(seed), randomValue(seed), randomValue(seed)) * 240.0 - 120.0;
	float len = 0.05 + 90.0 * randomValue(seed);
	float width = 0.05 + 60.0 * randomValue(seed);
	float3 relativeCenter = offset;
	if (mode == 3) len = 0.0;
	if (mode == 4) relativeCenter = (len + radius + 5.0) * u;
	if (mode == 5) relativeCenter = u * len * 0.8 + v * radius * 0.3;
	if (mode == 6) relativeCenter.z *= 0.00001;
	if (mode == 7) relativeCenter.z = v.z * width * (0.999 + 0.002 * randomValue(seed));
	LTC::AreaLightData light;
	light.centerWS = P + relativeCenter;
	light.maxDistance = 30.0 + 320.0 * randomValue(seed);
	light.color = 1.0;
	light.tubeRadius = radius;
	light.halfExtentU = u * len;
	light.halfExtentV = v * width;
	light.type = mode == 0 ? 0u : ((mode == 2 || mode >= 6) ? 2u : 1u);
	light.flags = id.x & 1u;
	float scale = 0.1 + 12.0 * randomValue(seed);
	SampleData value;
	value.light = light;
	value.receiver = P;
	value.scale = scale;
	value.offset = offset;
	value.pad = 0;
	inputs[id.x] = value;
}
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	SampleData value = inputs[id.x];
	LTC::AreaLightData light = value.light;
	float3 P = value.receiver;
	float3 relativeCenter = light.centerWS - P;
	float scale = value.scale;
	float3 offset = value.offset;
	float radius = light.tubeRadius;
	float3x3 diffuse = float3x3(1,0,0, 0,1,0, 0,0,1);
	float3x3 spec = float3x3(scale,0,-0.4, 0,1,0, 0.3,0,1.0);
	float d, s;
	LTC::EvaluateAreaLight(light, P, diffuse, spec, d, s);
	float sphere = LTC::EvaluateSphereSpecular(spec, float3(1,1,1), offset, radius).x;
	float disk = LTC::EvaluateDiskCosineSpace(relativeCenter, light.halfExtentU, light.halfExtentV, true);
	result[id.x] = float4(d,s,sphere,disk);
}
)";

	ComPtr<ID3D11ComputeShader> Compile(ID3D11Device* device, const char* file, const char* entry = "main")
	{
		const std::string shader = std::string("#include \"") + file + "\"\n" + source;
		Includes includes;
		ComPtr<ID3DBlob> code, errors;
		const auto hr = D3DCompile(shader.data(), shader.size(), file, nullptr, &includes,
			entry, "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (FAILED(hr) && errors)
			std::fprintf(stderr, "%s", static_cast<const char*>(errors->GetBufferPointer()));
		Require(hr);
		ComPtr<ID3D11ComputeShader> result;
		Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &result));
		std::printf("%s size %zu\n", file, code->GetBufferSize());
		return result;
	}
}

int main(int argc, char** argv)
{
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)))
		Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
	const auto candidate = Compile(device.Get(), "Common/LTC.hlsli");
	auto reference = argc > 1 ? Compile(device.Get(), argv[1]) : candidate;
	ComPtr<ID3D11Buffer> output, staging;
	D3D11_BUFFER_DESC desc{ count * sizeof(Pixel), D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(Pixel) };
	Require(device->CreateBuffer(&desc, nullptr, &output));
	desc = { count * sizeof(Pixel), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };
	Require(device->CreateBuffer(&desc, nullptr, &staging));
	D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
	view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	view.Buffer.NumElements = count;
	ComPtr<ID3D11UnorderedAccessView> uav;
	Require(device->CreateUnorderedAccessView(output.Get(), &view, &uav));
	context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
	// Generate once. Separate compilation prevents the optimizer from folding
	// vertex construction into the lighting math differently for either side.
	constexpr UINT stride = 24 * sizeof(float);
	desc = { count * stride, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride };
	ComPtr<ID3D11Buffer> inputs;
	ComPtr<ID3D11UnorderedAccessView> inputView;
	Require(device->CreateBuffer(&desc, nullptr, &inputs));
	Require(device->CreateUnorderedAccessView(inputs.Get(), &view, &inputView));
	context->CSSetUnorderedAccessViews(1, 1, inputView.GetAddressOf(), nullptr);
	const auto generate = Compile(device.Get(), "Common/LTC.hlsli", "generate");
	context->CSSetShader(generate.Get(), nullptr, 0);
	context->Dispatch(count / 64, 1, 1);
	auto run = [&](ID3D11ComputeShader* shader) {
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch(count / 64, 1, 1);
		context->CopyResource(staging.Get(), output.Get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
		const auto* pixels = static_cast<const Pixel*>(mapped.pData);
		std::vector<Pixel> values(pixels, pixels + count);
		context->Unmap(staging.Get(), 0);
		return values;
	};
	const auto before = run(reference.Get());
	const auto after = run(candidate.Get());
	UINT lit[4]{};
	UINT drift = 0, deltas[8][4]{};
	double sum = 0;
	float maximum = 0;
	for (UINT i = 0; i < count; ++i) {
		for (UINT c = 0; c < 4; ++c) {
			const float x = after[i][c], y = before[i][c];
			Check(std::isfinite(x) && x >= 0 && std::isfinite(y), "invalid light integral");
			lit[c] += x > 1e-6f;
			const float difference = std::abs(x - y) / std::max(1.0f, std::abs(y));
			if (difference > 1e-4f)
				++deltas[i >> 16][c];
			if (difference > 1e-4f && drift++ < 5)
				std::printf("sample %u lane %u reference %.9g candidate %.9g\n", i, c, y, x);
			maximum = std::max(maximum, difference);
			sum += difference;
		}
	}
	std::printf("%u receivers. Peak delta %.9g mean %.9g. Outside tolerance %u\n", count, maximum, sum / (count * 4), drift);
	for (const auto n : lit)
		Check(n > 500, "test did not exercise all channels");
	if (drift)
		for (const auto& row : deltas)
			std::printf("%u %u %u %u\n", row[0], row[1], row[2], row[3]);
	Check(!drift, "area light output changed");
}
