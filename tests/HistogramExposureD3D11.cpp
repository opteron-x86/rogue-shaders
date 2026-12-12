// Run from the staged Shaders directory. Standalone Windows test, no game or SKSE needed.
// cl /std:c++20 /EHsc HistogramExposureD3D11.cpp d3d11.lib d3dcompiler.lib dxguid.lib
#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#include "../src/Features/PostProcessing/ExposureTiming.h"

using Microsoft::WRL::ComPtr;

namespace
{
	void Check(bool pass, const char* name)
	{
		if (!pass) {
			std::fprintf(stderr, "Failed %s\n", name);
			std::exit(1);
		}
	}

	void Require(HRESULT hr)
	{
		if (FAILED(hr)) {
			std::fprintf(stderr, "D3D failure 0x%08lx\n", static_cast<unsigned long>(hr));
			std::exit(1);
		}
	}

	// Resolve includes from Data/Shaders, just like the game.
	struct Includes : ID3DInclude
	{
		HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* bytes, UINT* count) noexcept override
		{
			std::ifstream file(name, std::ios::binary | std::ios::ate);
			if (!file)
				return E_FAIL;
			*count = static_cast<UINT>(file.tellg());
			auto data = new char[*count];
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

	constexpr unsigned width = 256;
	constexpr unsigned pixels = width * width;
	constexpr unsigned hasDepth = 1, reversed = 2, useEV = 4, reset = 8;

	struct MeterParameters
	{
		float area[2] = { 1, 1 };
		float range[2] = { 0.001f, 128.f };
		float response = 1.f;
		float unused[9]{};
		float skyWeight = 1.f;
		float sunExclusion = 0.f;
		float sunProjection[6]{};
		unsigned w = width, h = width, flags = hasDepth | useEV | reset;
		float darkResponse = 1.f, suppression = 0.f, startEV = 0.5f;
	};
	static_assert(sizeof(MeterParameters) == 112);

	struct Meter
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> context;
		ComPtr<ID3D11ComputeShader> histogram, average;
		ComPtr<ID3D11Buffer> bins, result, staging, parameters, shared;
		ComPtr<ID3D11UnorderedAccessView> histogramView, resultView;
		ComPtr<ID3D11Texture2D> colors, depth;
		ComPtr<ID3D11ShaderResourceView> colorView, depthView;
		MeterParameters cb;

		ComPtr<ID3DBlob> Bytecode(const wchar_t* path, const char* entry, const char* profile)
		{
			Includes includes;
			ComPtr<ID3DBlob> code, errors;
			const D3D_SHADER_MACRO defines[] = { { "ENABLE_LL", "1" }, { "ENABLE_ACESCG", "1" }, { "TONEMAP_FUNC", "OpenDRTTransform" }, {} };
			const auto hr = D3DCompileFromFile(path, defines, &includes, entry, profile,
				D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
			if (errors)
				std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
			Require(hr);
			return code;
		}

		ComPtr<ID3D11ComputeShader> Compile(const char* entry)
		{
			const auto code = Bytecode(L"PostProcessing/HistogramAutoExposure/histogram.cs.hlsl", entry, "cs_5_0");
			ComPtr<ID3D11ComputeShader> shader;
			Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
			return shader;
		}

		Meter()
		{
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			for (auto driver : { D3D_DRIVER_TYPE_WARP, D3D_DRIVER_TYPE_HARDWARE }) {
				if (SUCCEEDED(D3D11CreateDevice(nullptr, driver, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
					break;
			}
			Check(device.Get() != nullptr, "D3D11 device");
			histogram = Compile("CS_Histogram");
			average = Compile("CS_Average");
			D3D11_BUFFER_DESC desc{ sizeof(cb), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			Require(device->CreateBuffer(&desc, nullptr, &parameters));
			desc.ByteWidth = 43 * 16;  // Common/SharedData.hlsli through the pre-exposure register.
			Require(device->CreateBuffer(&desc, nullptr, &shared));
			desc = { 256 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
			Require(device->CreateBuffer(&desc, nullptr, &bins));
			desc.ByteWidth = 8;
			Require(device->CreateBuffer(&desc, nullptr, &result));
			Require(device->CreateUnorderedAccessView(bins.Get(), nullptr, &histogramView));
			Require(device->CreateUnorderedAccessView(result.Get(), nullptr, &resultView));
			const UINT zeros[4]{};
			context->ClearUnorderedAccessViewUint(histogramView.Get(), zeros);
			desc = { 8, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };
			Require(device->CreateBuffer(&desc, nullptr, &staging));
			D3D11_TEXTURE2D_DESC tex{ width, width, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
			Require(device->CreateTexture2D(&tex, nullptr, &colors));
			tex.Format = DXGI_FORMAT_R32_FLOAT;
			Require(device->CreateTexture2D(&tex, nullptr, &depth));
			Require(device->CreateShaderResourceView(colors.Get(), nullptr, &colorView));
			Require(device->CreateShaderResourceView(depth.Get(), nullptr, &depthView));
		}

		struct Reading
		{
			float adapted, metered;
		};

		Reading Run(float room, float window, float windowDepth = 0.5f, float preExposure = 1.f)
		{
			std::vector<std::array<float, 4>> rgb(pixels);
			std::vector<float> z(pixels);
			for (unsigned i = 0; i < pixels; ++i) {
				const bool bright = i % width >= 3 * width / 4;
				const float value = (bright ? window : room) * preExposure;
				rgb[i] = { value, value, value, 1.f };
				z[i] = bright ? windowDepth : 0.5f;
			}
			std::array<float, 43 * 4> common{};
			common[42 * 4] = preExposure;
			common[42 * 4 + 1] = 1.f / preExposure;
			context->UpdateSubresource(colors.Get(), 0, nullptr, rgb.data(), width * 16, 0);
			context->UpdateSubresource(depth.Get(), 0, nullptr, z.data(), width * 4, 0);
			context->UpdateSubresource(parameters.Get(), 0, nullptr, &cb, 0, 0);
			context->UpdateSubresource(shared.Get(), 0, nullptr, common.data(), 0, 0);
			context->CSSetConstantBuffers(1, 1, parameters.GetAddressOf());
			context->CSSetConstantBuffers(5, 1, shared.GetAddressOf());
			ID3D11ShaderResourceView* srvs[] = { colorView.Get(), cb.flags & hasDepth ? depthView.Get() : nullptr };
			ID3D11UnorderedAccessView* uavs[] = { histogramView.Get(), resultView.Get() };
			context->CSSetShaderResources(0, 2, srvs);
			context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			for (auto shader : { histogram.Get(), average.Get() }) {
				context->CSSetShader(shader, nullptr, 0);
				context->Dispatch(1, 1, 1);
			}
			context->ClearState();
			context->CopyResource(staging.Get(), result.Get());
			D3D11_MAPPED_SUBRESOURCE data{};
			Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &data));
			const Reading r = *static_cast<const Reading*>(data.pData);
			context->Unmap(staging.Get(), 0);
			Check(std::isfinite(r.adapted) && std::isfinite(r.metered), "finite luminance");
			return r;
		}

		void WeatherBloom()
		{
			constexpr auto grading = L"PostProcessing/ColorGrading/colorgrading.hlsl";
			Bytecode(grading, "VSColorGrading", "vs_5_0");
			Bytecode(grading, "PSColorGrading", "ps_5_0");
			Bytecode(grading, "CSLUTGen", "cs_5_0");
			const auto vertex = Bytecode(L"PostProcessing/fullscreen.hlsli", "FullscreenTriangleVS", "vs_5_0");
			const auto threshold = Bytecode(L"PostProcessing/CODBloom/bloom.ps.hlsl", "PS_Threshold", "ps_5_0");
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			Require(device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &vs));
			Require(device->CreatePixelShader(threshold->GetBufferPointer(), threshold->GetBufferSize(), nullptr, &ps));
			ComPtr<ID3D11Buffer> bloom;
			D3D11_BUFFER_DESC desc{ 64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			Require(device->CreateBuffer(&desc, nullptr, &bloom));
			ComPtr<ID3D11Texture2D> target, readback;
			ComPtr<ID3D11RenderTargetView> view;
			D3D11_TEXTURE2D_DESC tex{};
			colors->GetDesc(&tex);
			tex.BindFlags = D3D11_BIND_RENDER_TARGET;
			Require(device->CreateTexture2D(&tex, nullptr, &target));
			Require(device->CreateRenderTargetView(target.Get(), nullptr, &view));
			tex.Usage = D3D11_USAGE_STAGING;
			tex.BindFlags = 0;
			tex.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			Require(device->CreateTexture2D(&tex, nullptr, &readback));
			const D3D11_VIEWPORT viewport{ 0.f, 0.f, float(width), float(width), 0.f, 1.f };
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->RSSetViewports(1, &viewport);
			context->VSSetShader(vs.Get(), nullptr, 0);
			context->PSSetShader(ps.Get(), nullptr, 0);
			context->PSSetConstantBuffers(1, 1, bloom.GetAddressOf());
			context->PSSetConstantBuffers(5, 1, shared.GetAddressOf());
			// Linearly spaced luminance ramp, followed by a bright window.
			std::vector<float> rgb(pixels * 4, 1.f);
			for (float preExposure : { 0.125f, 1.f, 8.f }) {
				std::array<float, 43 * 4> common{};
				common[42 * 4] = preExposure;
				common[42 * 4 + 1] = 1.f / preExposure;
				context->UpdateSubresource(shared.Get(), 0, nullptr, common.data(), 0, 0);
				for (unsigned i = 0; i < width; ++i)
					rgb[i * 4] = rgb[i * 4 + 1] = rgb[i * 4 + 2] = preExposure * (i == width - 1 ? 16.f : i / 128.f);
				context->UpdateSubresource(colors.Get(), 0, nullptr, rgb.data(), width * 16, 0);
				context->PSSetShaderResources(0, 1, colorView.GetAddressOf());
				for (float ev : { 1.f, 1.25f, 1.3f, 1.4f, 1.5f, 2.f }) {
					const float cutoff = std::exp2(ev - 3.f);
					const float knee = 1.f - std::exp2(-0.8f);
					const float params[16]{ cutoff, 0.f, 0.f, 0.f, knee };
					context->UpdateSubresource(bloom.Get(), 0, nullptr, params, 0, 0);
					context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
					context->Draw(3, 0);
					context->OMSetRenderTargets(0, nullptr, nullptr);
					context->CopyResource(readback.Get(), target.Get());
					D3D11_MAPPED_SUBRESOURCE data{};
					Require(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &data));
					const auto* line = static_cast<const float*>(data.pData);
					float previous = 0;
					for (unsigned i = 0; i < width; ++i) {
						const float value = line[i * 4] / preExposure;
						const float input = rgb[i * 4] / preExposure;
						Check(value >= previous && value <= input, "bloom ramp");
						if (input <= 0.125f)
							Check(value == 0.f, "dark room bloomed");
						if (input >= cutoff * (1.f + knee))
							Check(std::abs(value - (input - cutoff)) < 1e-5f, "window bloom exposure");
						previous = value;
					}
					context->Unmap(readback.Get(), 0);
				}
			}
			context->ClearState();
			std::puts("OpenDRT shaders compiled and 18 bloom ramps passed at six thresholds and three pre-exposures");
		}
	};
}

int main()
{
	Meter meter;
	meter.WeatherBloom();
	auto& cb = meter.cb;
	const auto withinTolerance = [](float a, float b) { return std::abs(std::log2(a / b)) < 0.025f; };
	Check(withinTolerance(meter.Run(0.125f, 0.125f).adapted, 0.125f), "reset");
	const float plain = meter.Run(0.125f, 16.f).metered;
	cb.suppression = 0.8f;
	const float weighted = meter.Run(0.125f, 16.f).metered;
	std::printf("25%% window, room 0 EV100, window 7 EV100. Meter %.3f EV100, suppressed %.3f EV100\n",
		std::log2(plain) + 3.f, std::log2(weighted) + 3.f);
	Check(plain > 0.25f && withinTolerance(weighted, 0.125f), "window suppression");
	Check(withinTolerance(weighted, meter.Run(0.125f, 16.f, 0.5f, 8.f).metered), "pre-exposure invariance");
	Check(withinTolerance(plain, meter.Run(0.125f, 16.f, 1.f).metered), "sky exclusion");
	cb.flags |= reversed;
	Check(withinTolerance(plain, meter.Run(0.125f, 16.f, 0.f).metered), "reverse depth sky exclusion");
	cb.skyWeight = 0.f;
	Check(withinTolerance(weighted, meter.Run(0.125f, 16.f, 0.f).metered), "sky weight");
	cb.flags = reset;
	Check(withinTolerance(plain, meter.Run(0.125f, 16.f).metered), "missing depth fallback");
	cb.w = width / 2;
	Check(withinTolerance(meter.Run(0.125f, 16.f).metered, 0.125f), "dynamic resolution");
	cb = {};
	cb.flags = useEV;
	cb.response = 0.5f;
	cb.darkResponse = 0.25f;
	Check(withinTolerance(meter.Run(2.f, 2.f).adapted, 0.5f), "bright transition in stops");
	Check(withinTolerance(meter.Run(0.03125f, 0.03125f).adapted, 0.25f), "dark transition in stops");
	float remaining = 0.f;
	const auto delta = [&](float dt, bool flash) { return ExposureTiming::MeteringDelta(dt, 0.14f, flash, remaining); };
	cb.response = ExposureTiming::Response(delta(0.016f, true), 2.4f);
	const auto flash = meter.Run(64.f, 64.f);
	Check(withinTolerance(flash.metered, 64.f) && withinTolerance(flash.adapted, 0.25f), "flash hold");
	Check(delta(0.1f, false) == 0.f && std::abs(delta(0.06f, false) - 0.02f) < 1e-5f, "partial hold frame");
	cb.flags = 0;
	cb.response = 0.5f;
	Check(withinTolerance(meter.Run(1.75f, 1.75f).adapted, 1.f), "legacy linear response");
	Check(withinTolerance(meter.Run(0.f, 0.f).adapted, 1.f), "empty histogram");
	for (unsigned fps : { 30u, 60u, 120u }) {
		cb.flags = useEV | reset;
		meter.Run(0.125f, 0.125f);
		cb.flags = useEV;
		cb.response = ExposureTiming::Response(1.f / fps, 2.4f);
		float adapted = 0.f;
		for (unsigned i = 0; i < fps; ++i)
			adapted = meter.Run(2.f, 2.f).adapted;
		const float ev = std::log2(adapted) + 3.f;
		std::printf("%u fps, 1 s from 0 to 4 EV100, adapted %.3f EV100\n", fps, ev);
		Check(std::abs(ev - 4.f * (1.f - std::exp(-2.4f))) < 0.025f, "frame-rate independence");
	}
	std::puts("D3D11 exposure checks passed");
}
