// Run from the assembled Data/Shaders folder.
// cl /std:c++20 /EHsc SkinDiffusionD3D11.cpp d3d11.lib d3dcompiler.lib
#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace
{
	using Microsoft::WRL::ComPtr;
	using Pixel = std::array<float, 4>;
	constexpr UINT size = 49;
	constexpr UINT center = size / 2;
	using Plane = std::array<Pixel, size * size>;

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

	ComPtr<ID3D11ComputeShader> Compile(ID3D11Device* device, const wchar_t* filename)
	{
		const D3D_SHADER_MACRO macros[] = {
			{ "CSHADER", "1" }, { "BURLEY", "1" }, { "ENABLE_LL", "1" }, { nullptr, nullptr }
		};
		Includes includes;
		ComPtr<ID3DBlob> code, errors;
		auto hr = D3DCompileFromFile(filename, macros, &includes, "main", "cs_5_0",
			D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (FAILED(hr) && errors)
			std::fprintf(stderr, "%s", static_cast<const char*>(errors->GetBufferPointer()));
		Require(hr);
		ComPtr<ID3D11ComputeShader> result;
		Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &result));
		return result;
	}

	struct Params
	{
		Pixel kernelsAndProfiles[44]{};
		float fov = 1.0f;
		UINT samples = 16, mode = 1, millimeters = 1;
		Pixel base{ .56f, .56f, .56f, 2.67f };
		Pixel human{ 1.f, .37f, .3f, 4.3f };
		UINT origin[2]{ 1, 1 }, end[2]{ size - 1, size - 1 };
	};
	static_assert(sizeof(Params) == 48 * sizeof(Pixel));
}

int main()
{
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> ctx;
	Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx));
	auto extract = Compile(device.Get(), L"SubsurfaceScattering/DiffuseExtractionCS.hlsl");
	auto diffuse = Compile(device.Get(), L"SubsurfaceScattering/SeparableSSSCS.hlsl");

	auto bind = [&](UINT slot, const auto& data) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(data);
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		D3D11_SUBRESOURCE_DATA init{ &data };
		ComPtr<ID3D11Buffer> buf;
		Require(device->CreateBuffer(&desc, &init, &buf));
		ctx->CSSetConstantBuffers(slot, 1, buf.GetAddressOf());
	};
	// Common/SharedData.hlsli and Common/FrameBuffer.hlsli.
	std::array<Pixel, 64> shared{};
	shared[33] = { 1, 0, 1, 1 };
	shared[34] = { size, size, 1.f / size, 1.f / size };
	bind(5, shared);
	std::array<Pixel, 48> frame{};
	frame[4][0] = frame[5][1] = 4.f;
	frame[43] = { 1, 1, 1, 1 };
	bind(12, frame);

	// t0..4, plus the irradiance intermediate. Use float surfaces to
	// distinguish bad weights from UNORM or half-float quantization.
	D3D11_TEXTURE2D_DESC desc{ size, size, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	ComPtr<ID3D11Texture2D> tex[6], readback;
	ComPtr<ID3D11ShaderResourceView> srvs[6];
	ComPtr<ID3D11UnorderedAccessView> color, irradiance;
	for (UINT i = 0; i < 6; ++i) {
		Require(device->CreateTexture2D(&desc, nullptr, &tex[i]));
		Require(device->CreateShaderResourceView(tex[i].Get(), nullptr, &srvs[i]));
	}
	Require(device->CreateUnorderedAccessView(tex[0].Get(), nullptr, &color));
	Require(device->CreateUnorderedAccessView(tex[5].Get(), nullptr, &irradiance));
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	Require(device->CreateTexture2D(&desc, nullptr, &readback));

	auto dispatch = [&](ID3D11ComputeShader* shader, ID3D11UnorderedAccessView* target, UINT src) {
		ctx->CSSetShader(shader, nullptr, 0);
		ctx->CSSetShaderResources(0, 1, srvs[src].GetAddressOf());
		ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
		ctx->Dispatch(6, 6, 1);
		target = nullptr;
		ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
	};

	enum class Case
	{
		Uniform,
		Depth,
		Profile,
		Mask,
		Crop,
		Subpixel,
		Impulse,
		Albedo
	};
	for (auto test : { Case::Uniform, Case::Depth, Case::Profile, Case::Mask, Case::Crop, Case::Subpixel, Case::Impulse, Case::Albedo }) {
		Params params;
		if (test == Case::Crop) {
			params.origin[0] = params.origin[1] = center;
			params.end[0] = params.end[1] = center + 1;
		}
		if (test == Case::Subpixel)
			params.human[3] = 0.001f;
		Plane inputs[5]{};
		for (UINT i = 0; i < size * size; ++i) {
			const bool neighbor = i != center * size + center;
			const float a = test == Case::Albedo && (i & 1) ? 0.9f : 0.33f;
			const float value = !neighbor || test == Case::Uniform || test == Case::Albedo ? a : 0.f;
			inputs[0][i] = { value, value, value, .75f };
			inputs[1][i] = { test == Case::Depth && neighbor ? 0.99f : 0.5f };
			inputs[2][i] = { test == Case::Mask && neighbor ? 0.f : 1.f, test == Case::Profile && neighbor ? 0.f : 1.f };
			inputs[3][i] = { a, a, a, 1 };
			inputs[4][i] = { .5f, .5f };
		}

		for (UINT samples : { 1u, 7u, 16u, 64u }) {
			params.samples = samples;
			bind(1, params);
			for (UINT i = 0; i < 5; ++i) {
				ctx->UpdateSubresource(tex[i].Get(), 0, nullptr, inputs[i].data(), size * sizeof(Pixel), 0);
				if (i)
					ctx->CSSetShaderResources(i, 1, srvs[i].GetAddressOf());
			}
			dispatch(extract.Get(), irradiance.Get(), 0);
			dispatch(diffuse.Get(), color.Get(), 5);
			ctx->CopyResource(readback.Get(), tex[0].Get());
			D3D11_MAPPED_SUBRESOURCE map{};
			Require(ctx->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &map));
			for (UINT y = 0; y < size; ++y) {
				const auto* row = reinterpret_cast<const Pixel*>(static_cast<const char*>(map.pData) + map.RowPitch * y);
				for (UINT x = 0; x < size; ++x) {
					const auto& pixel = row[x];
					const auto& original = inputs[0][y * size + x];
					Check(pixel[3] == original[3], "alpha preservation");
					const bool inside = x >= params.origin[0] && y >= params.origin[1] && x < params.end[0] && y < params.end[1];
					for (int c = 0; c < 3; ++c) {
						Check(std::isfinite(pixel[c]) && pixel[c] >= 0.f && pixel[c] <= 0.90001f, "finite result");
						if (!inside || test != Case::Impulse)
							Check(std::abs(pixel[c] - original[c]) < 1e-5f, "isolation or irradiance normalization");
					}
					if (test == Case::Impulse && samples >= 16 && x == center && y == center)
						Check(pixel[0] < pixel[1] && pixel[1] < pixel[2] && pixel[2] <= original[2], "red spreads furthest");
				}
			}
			ctx->Unmap(readback.Get(), 0);
		}
	}
	ctx->ClearState();
	std::puts("Passed 32 D3D11 diffusion cases");
}
