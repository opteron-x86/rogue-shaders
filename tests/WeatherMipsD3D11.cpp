// Run from an assembled Shaders directory on the target adapter.
// cl /std:c++20 /EHsc WeatherMipsD3D11.cpp d3d11.lib d3dcompiler.lib
#define NOMINMAX
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace DirectX::PackedVector;
using Microsoft::WRL::ComPtr;

static void Require(HRESULT result)
{
	if (FAILED(result)) {
		std::fprintf(stderr, "D3D11 error 0x%08lx\n", result);
		std::exit(2);
	}
}

static void Compare(ID3D11Device* device, ID3D11DeviceContext* context, unsigned channels)
{
	constexpr unsigned side = 512;
	constexpr unsigned levels = 10;
	const D3D_SHADER_MACRO macros[]{ { "CIRRUS_MIPS", "" }, { nullptr, nullptr } };
	ComPtr<ID3DBlob> code, errors;
	const auto hr = D3DCompileFromFile(L"PhysicalSky\\WeatherMip.cs.hlsl", channels == 2 ? macros : nullptr,
		nullptr, "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (errors)
		std::fprintf(stderr, "%s\n", (const char*)errors->GetBufferPointer());
	Require(hr);
	ComPtr<ID3D11ComputeShader> mip;
	Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &mip));

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = desc.Height = side;
	desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.MipLevels = levels;
	desc.Format = channels == 1 ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
	desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
	ComPtr<ID3D11Texture2D> source, generated, result[2];
	Require(device->CreateTexture2D(&desc, nullptr, &source));
	Require(device->CreateTexture2D(&desc, nullptr, &generated));
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (auto& r : result)
		Require(device->CreateTexture2D(&desc, nullptr, &r));
	ComPtr<ID3D11ShaderResourceView> full;
	Require(device->CreateShaderResourceView(source.Get(), nullptr, &full));

	std::mt19937 random(19);
	std::vector<HALF> input(side * side * channels);
	unsigned count = 0;
	unsigned identical = 0;
	double bias = 0;
	float peak = 0;
	for (unsigned pattern = 0; pattern < 4; ++pattern) {
		for (unsigned i = 0; i < input.size(); ++i) {
			const unsigned pixel = i / channels;
			const float x = (pixel % side) / float(side);
			const float y = (pixel / side) / float(side);
			const float wave = .5f + .25f * std::sin(x * 70) + .25f * std::cos(y * 100);
			float value = 0.3125f;
			if (pattern == 1)
				value = (random() & 0xffff) / 65535.0f;
			if (pattern == 2)
				value = i % channels == 0 ? wave : 1.0f - wave;
			if (pattern == 3)
				value = float((pixel + pixel / side + (i % channels)) & 1);
			input[i] = XMConvertFloatToHalf(value);
		}

		for (auto* target : { source.Get(), generated.Get() })
			context->UpdateSubresource(target, 0, nullptr, input.data(), side * channels * sizeof(HALF), 0);
		context->GenerateMips(full.Get());
		context->CSSetShader(mip.Get(), nullptr, 0);
		for (unsigned i = 1; i < levels; i += 3) {
			ComPtr<ID3D11ShaderResourceView> srv;
			ComPtr<ID3D11UnorderedAccessView> uav[3];
			ID3D11UnorderedAccessView* outputs[3]{};
			D3D11_SHADER_RESOURCE_VIEW_DESC s{};
			s.Format = desc.Format;
			s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			s.Texture2D = { i - 1, 1 };
			Require(device->CreateShaderResourceView(generated.Get(), &s, &srv));
			D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
			u.Format = desc.Format;
			u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			for (unsigned j = 0; j < 3; ++j) {
				u.Texture2D.MipSlice = i + j;
				Require(device->CreateUnorderedAccessView(generated.Get(), &u, &uav[j]));
				outputs[j] = uav[j].Get();
			}
			context->CSSetShaderResources(0, 1, srv.GetAddressOf());
			context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
			const unsigned groups = ((side >> i) + 7) / 8;
			context->Dispatch(groups, groups, 1);
			ID3D11UnorderedAccessView* empty[3]{};
			context->CSSetUnorderedAccessViews(0, 3, empty, nullptr);
		}
		context->ClearState();
		context->CopyResource(result[0].Get(), source.Get());
		context->CopyResource(result[1].Get(), generated.Get());
		for (unsigned i = 1; i < levels; ++i) {
			D3D11_MAPPED_SUBRESOURCE data[2]{};
			for (unsigned j = 0; j < 2; ++j)
				Require(context->Map(result[j].Get(), i, D3D11_MAP_READ, 0, &data[j]));
			for (unsigned y = 0; y < (side >> i); ++y) {
				for (unsigned x = 0; x < (side >> i) * channels; ++x) {
					auto get = [&](unsigned j) {
						auto* row = static_cast<const uint8_t*>(data[j].pData) + y * data[j].RowPitch;
						return XMConvertHalfToFloat(reinterpret_cast<const HALF*>(row)[x]);
					};
					const float a = get(0), b = get(1);
					float diff = b - a;
					if (!std::isfinite(diff) || (pattern == 0 && b != .3125f) || (pattern == 3 && b != .5f))
						std::exit(3);
					++count;
					identical += diff == 0;
					peak = std::max(peak, std::abs(diff));
					bias += diff;
				}
			}
			for (auto& r : result)
				context->Unmap(r.Get(), i);
		}
	}
	std::printf("%u channel: %u / %u exact, peak %.9g, mean signed %.9g\n", channels, identical, count, peak, bias / count);
	if (peak > .001f || std::abs(bias / count) > .0001)
		std::exit(4);
}

int main()
{
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
		&device, nullptr, &context));
	for (auto channels : { 1u, 2u })
		Compare(device.Get(), context.Get(), channels);
}
