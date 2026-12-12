// Standalone D3D11 test. Run from the assembled Shaders directory.
// cl /std:c++20 /EHsc /Isrc /I<vcpkg-include> tests/PostProcessingNativeD3D11.cpp d3d11.lib d3dcompiler.lib dxguid.lib
#define NOMINMAX
#include "Features/PostProcessing/LutResources.h"

#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	using Pixel = std::array<float, 4>;
	using View = ComPtr<ID3D11ShaderResourceView>;
	constexpr auto rgba = DXGI_FORMAT_R32G32B32A32_FLOAT;
	constexpr auto grading = L"PostProcessing/ColorGrading/colorgrading.hlsl";

	void Check(bool pass, const char* test)
	{
		if (!pass) {
			std::fprintf(stderr, "Failed %s\n", test);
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

	ComPtr<ID3DBlob> Compile(const wchar_t* path, const char* entry, const char* target)
	{
		Includes includes;
		ComPtr<ID3DBlob> code, errors;
		const D3D_SHADER_MACRO defines[] = { { "ENABLE_LL", "1" }, { "ENABLE_ACESCG", "1" },
			{ "TONEMAP_FUNC", "Reinhard" }, { "HAS_LOCAL_EXPOSURE", "1" }, {} };
		const auto hr = D3DCompileFromFile(path, defines, &includes, entry, target,
			D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (errors)
			std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
		Require(hr);
		return code;
	}

	struct Probe
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> context;
		ComPtr<ID3D11VertexShader> fullscreen;
		ComPtr<ID3D11SamplerState> linear;

		Probe()
		{
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			for (auto driver : { D3D_DRIVER_TYPE_WARP, D3D_DRIVER_TYPE_HARDWARE })
				if (SUCCEEDED(D3D11CreateDevice(nullptr, driver, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
					break;
			Check(device.Get() != nullptr, "D3D11 device");
			const auto vs = Compile(L"PostProcessing/fullscreen.hlsli", "FullscreenTriangleVS", "vs_5_0");
			Require(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &fullscreen));
			D3D11_SAMPLER_DESC desc{};
			desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.MaxLOD = D3D11_FLOAT32_MAX;
			Require(device->CreateSamplerState(&desc, &linear));
		}

		ComPtr<ID3D11PixelShader> PixelShader(const wchar_t* path, const char* entry)
		{
			auto code = Compile(path, entry, "ps_5_0");
			ComPtr<ID3D11PixelShader> shader;
			Require(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
			return shader;
		}

		template <class T>
		void Constants(UINT slot, const T& value)
		{
			static_assert(sizeof(T) % 16 == 0);
			D3D11_BUFFER_DESC desc{ sizeof(T), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			D3D11_SUBRESOURCE_DATA data{ &value };
			ComPtr<ID3D11Buffer> buffer;
			Require(device->CreateBuffer(&desc, &data, &buffer));
			context->VSSetConstantBuffers(slot, 1, buffer.GetAddressOf());
			context->PSSetConstantBuffers(slot, 1, buffer.GetAddressOf());
			context->CSSetConstantBuffers(slot, 1, buffer.GetAddressOf());
		}

		void PreExposure(float value)
		{
			std::array<Pixel, 43> common{};
			common[42] = { value, 1.f / value, 1.f, 0.f };
			Constants(5, common);
		}

		View Image(unsigned w, unsigned h, const void* data, DXGI_FORMAT format = rgba)
		{
			ComPtr<ID3D11Texture2D> texture;
			D3D11_TEXTURE2D_DESC desc{ w, h, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
			D3D11_SUBRESOURCE_DATA pixels{ data, w * (format == rgba ? 16u : 4u) };
			Require(device->CreateTexture2D(&desc, &pixels, &texture));
			View srv;
			Require(device->CreateShaderResourceView(texture.Get(), nullptr, &srv));
			return srv;
		}

		std::vector<Pixel> Draw(ID3D11PixelShader* shader, const View& input, unsigned width, ID3D11VertexShader* vs = nullptr)
		{
			ComPtr<ID3D11Texture2D> output, staging;
			ComPtr<ID3D11RenderTargetView> target;
			D3D11_TEXTURE2D_DESC desc{ width, 1, 1, 1, rgba, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
			Require(device->CreateTexture2D(&desc, nullptr, &output));
			Require(device->CreateRenderTargetView(output.Get(), nullptr, &target));
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			Require(device->CreateTexture2D(&desc, nullptr, &staging));

			const D3D11_VIEWPORT viewport{ 0.f, 0.f, float(width), 1.f, 0.f, 1.f };
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->RSSetViewports(1, &viewport);
			context->VSSetShader(vs ? vs : fullscreen.Get(), nullptr, 0);
			context->PSSetShader(shader, nullptr, 0);
			context->PSSetSamplers(0, 1, linear.GetAddressOf());
			context->PSSetShaderResources(0, 1, input.GetAddressOf());
			context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
			context->Draw(3, 0);
			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->CopyResource(staging.Get(), output.Get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
			auto* row = static_cast<const Pixel*>(mapped.pData);
			std::vector<Pixel> pixels(row, row + width);
			context->Unmap(staging.Get(), 0);
			return pixels;
		}

		void Bloom()
		{
			const auto ps = PixelShader(L"PostProcessing/CODBloom/bloom.ps.hlsl", "PS_Threshold");
			const float threshold = std::exp2(1.5f - 3.f);
			for (float pre : { 0.125f, 1.f, 8.f }) {
				PreExposure(pre);
				std::array<Pixel, 259> input{};
				for (unsigned i = 0; i < 256; ++i)
					input[i].fill(pre * (i == 255 ? 16.f : i / 32.f));
				input[256] = { 32.f * pre, 16.f * pre, 8.f * pre, 1.f };
				input[257] = { NAN, INFINITY, -1.f, 1.f };
				input[258].fill(65504.f);
				const auto source = Image(input.size(), 1, input.data());
				for (float rolloff : { 0.f, 0.9f, 1.f }) {
					std::array<float, 16> settings{ threshold, 0.f, 0.f, 0.f, 1.f - std::exp2(-0.8f) };
					settings[13] = rolloff;
					Constants(1, settings);
					const auto output = Draw(ps.Get(), source, input.size());
					float previous = 0.f;
					for (unsigned i = 0; i < 256; ++i) {
						const float value = output[i][0] / pre;
						const float excess = input[i][0] / pre - threshold;
						Check(value >= previous && value <= input[i][0] / pre, "monotonic bloom");
						if (excess >= threshold * settings[4]) {
							const float start = threshold * 8.f;
							const float shoulder = excess > start ? start * (2.f - start / excess) : excess;
							Check(std::abs(value - std::lerp(excess, shoulder, rolloff)) < 2e-5f, "highlight response");
						}
						previous = value;
					}
					Check(std::abs(output[256][0] / output[256][2] - 4.f) < 1e-5f, "highlight chromaticity");
					Check(output[257][0] == 0 && output[257][1] == 0 && output[257][2] == 0, "invalid bloom input");
					Check(std::isfinite(output[258][0]), "FP16 highlight ceiling");
					if (pre == 1.f)
						std::printf("Bloom %.1f, window input 16, output %.5f\n", rolloff, previous);
				}
			}
			context->ClearState();
		}

		void LocalExposure()
		{
			const auto ps = PixelShader(L"PostProcessing/Composite/composite.ps.hlsl", "PSComposite");
			const auto cs = Compile(L"PostProcessing/LocalExposure/localexposure.cs.hlsl", "CSBuildLuminanceGrid", "cs_5_0");
			ComPtr<ID3D11ComputeShader> build;
			Require(device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &build));
			ComPtr<ID3D11Texture3D> grid;
			D3D11_TEXTURE3D_DESC desc{ 1, 1, 32, 1, DXGI_FORMAT_R32G32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
			Require(device->CreateTexture3D(&desc, nullptr, &grid));
			ComPtr<ID3D11UnorderedAccessView> uav;
			Require(device->CreateUnorderedAccessView(grid.Get(), nullptr, &uav));
			View gridView;
			Require(device->CreateShaderResourceView(grid.Get(), nullptr, &gridView));

			// Render analysis at half resolution. Sweep the visible edge across the
			// original position to emulate subpixel motion and reconstruction.
			const float mid = std::log2(0.18f);
			constexpr float dark = 0.18f / 16.f, bright = 0.18f * 128.f;
			std::array<float, 64 * 64> logs{};
			for (unsigned i = 0; i < logs.size(); ++i)
				logs[i] = mid + (i % 64 < 32 ? -4.f : 7.f);
			const auto analysis = Image(64, 64, logs.data(), DXGI_FORMAT_R32_FLOAT);
			const float dim = std::bit_cast<float>(64u);
			std::array<float, 20> settings{ 1, 0.6f, 0.75f, 1, 1, 0.6f, 0, 0, 1, 1, 1, 1, dim, dim, 0, 0, -13, 18, 0, 0 };
			Constants(1, settings);
			context->CSSetShaderResources(1, 1, analysis.GetAddressOf());
			context->CSSetUnorderedAccessViews(1, 1, uav.GetAddressOf(), nullptr);
			context->CSSetShader(build.Get(), nullptr, 0);
			context->Dispatch(1, 1, 1);
			context->ClearState();
			context->PSSetShaderResources(5, 1, analysis.GetAddressOf());
			context->PSSetShaderResources(6, 1, gridView.GetAddressOf());
			float errors[2]{};
			for (float pre : { 0.125f, 1.f, 8.f }) {
				PreExposure(pre);
				for (int edge : { 63, 64, 65, 66, 64, 62 }) {
					std::array<Pixel, 127> input{};
					for (int i = 0; i < static_cast<int>(input.size()); ++i)
						input[i].fill((i < edge ? dark : bright) * pre);
					const auto source = Image(input.size(), 1, input.data());
					for (float broad : { mid - 4.f, mid, mid + 7.f }) {
						const auto blurred = Image(1, 1, &broad, DXGI_FORMAT_R32_FLOAT);
						context->PSSetShaderResources(7, 1, blurred.GetAddressOf());
						for (int mode = 0; mode < 2; ++mode) {
							settings.back() = mode ? 0.95f : 0.f;
							Constants(2, settings);
							const auto output = Draw(ps.Get(), source, input.size());
							const float roomChange = std::log2(output[edge - 1][0] / dark);
							const float windowChange = std::log2(output[edge][0] / bright);
							Check(std::isfinite(roomChange) && std::isfinite(windowChange), "finite local exposure");
							Check(mode == 0 || std::abs(roomChange) < 0.01f, "stable room near a moving window");
							errors[mode] = std::max(errors[mode], std::abs(windowChange + 0.9f));
						}
					}
				}
			}
			std::printf("Moving edge, maximum window error %.4f EV, protected %.4f EV\n", errors[0], errors[1]);
			Check(errors[0] > 0.8f && errors[1] < 0.2f, "window detail under reconstruction");
			context->ClearState();
		}

		// Each format represents the same affine function, with a distinct
		// slope for each slot. A missing binding or wrong tile will change it.
		View Look(int type, float slope)
		{
			std::array<Pixel, 8> pixels{};
			if (type <= 1) {
				// A two-texel luma ramp amplifies hardware filter quantization.
				std::array<Pixel, 257> ramp{};
				for (unsigned i = 0; i < ramp.size(); ++i)
					ramp[i].fill(slope * i / 256.f);
				return Image(ramp.size(), 1, ramp.data());
			}
			for (unsigned i = 0; i < 8; ++i) {
				const unsigned x = i & 1, y = (i >> 1) & 1, z = i >> 2;
				pixels[type == 2 ? y * 4 + z * 2 + x : i] = { x * slope, y * slope, z * slope, 1.f };
			}
			if (type == 2)
				return Image(4, 2, pixels.data());
			D3D11_TEXTURE3D_DESC desc{ 2, 2, 2, 1, rgba, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
			D3D11_SUBRESOURCE_DATA data{ pixels.data(), 32, 64 };
			ComPtr<ID3D11Texture3D> texture;
			Require(device->CreateTexture3D(&desc, &data, &texture));
			View srv;
			Require(device->CreateShaderResourceView(texture.Get(), nullptr, &srv));
			return srv;
		}

		void CheckBindings(const View& sentinel)
		{
			for (unsigned slot : { 17u, 24u, 35u }) {
				View ps, cs;
				context->PSGetShaderResources(slot, 1, &ps);
				context->CSGetShaderResources(slot, 1, &cs);
				Check(ps.Get() == sentinel.Get() && cs.Get() == sentinel.Get(), "neighboring pass bindings restored");
			}
		}

		void Looks()
		{
			const auto standalone = PixelShader(L"PostProcessing/LUT/lut.ps.hlsl", "main");
			constexpr std::array types{ 3, 1, 0, 3, 2, 1, 2, 3 };
			std::array<View, 8> views;
			const auto slope = [](unsigned i) { return 0.3f + 0.1f * i; };
			for (unsigned i = 0; i < 8; ++i)
				views[i] = Look(types[i], slope(i));

			const std::array<Pixel, 4> colors{ Pixel{ 0.5f, 0.25f, 0.125f, 1.f }, Pixel{ 1, 1, 1, 1 },
				Pixel{ 1.0001f, 1.0001f, 1.0001f, 1 }, Pixel{ 4, 4, 4, 1 } };
			const auto source = Image(colors.size(), 1, colors.data());
			for (unsigned slot : { 17u, 24u, 35u }) {
				context->PSSetShaderResources(slot, 1, source.GetAddressOf());
				context->CSSetShaderResources(slot, 1, source.GetAddressOf());
			}
			LutBlend::BakeState all;
			for (unsigned count = 0; count <= 8; ++count) {
				LutBlend::BakeState looks;
				float expected = 1.f;
				for (unsigned i = 0; i < count; ++i) {
					const float weight = (i + 1) / 36.f;
					const LutBlend::Slot slot{ {}, types[i], { 1.f, 1.f, 1.f }, weight };
					looks.Add(slot, views[i].Get(), 100 + i);
					expected += (slope(i) - 1.f) * weight;
				}
				looks.Add({ {}, 3, { 1.f, 1.f, 1.f }, 0.25f }, nullptr, 999);
				looks.Finalize(1.f, 0, true);
				Check(looks.key.cb.Count == count, "missing resource fades to identity");
				Constants(1, looks.key.cb);
				context->PSSetShaderResources(1, 4, looks.srvs.data());
				{
					LutBlend::ScopedOverlap overlap(context.Get(), looks, false);
					const auto output = Draw(standalone.Get(), source, colors.size());
					for (unsigned channel = 0; channel < 3; ++channel) {
						Check(std::abs(output[0][channel] - expected * colors[0][channel]) < 2e-5f, "mixed LUT formats");
						Check(std::abs(output[1][channel] - expected) < 2e-5f, "paper white");
						Check(std::abs(output[2][channel] - expected - 0.0001f) < 2e-5f, "HDR continuity");
						Check(std::abs(output[3][channel] - expected - 3.f) < 2e-5f, "HDR highlight extension");
					}
				}
				CheckBindings(source);
				all = looks;
			}
			for (unsigned i = 0; i < 8; ++i) {
				auto changed = all.key;
				changed.generations[i]++;
				Check(changed != all.key, "reloaded texture invalidates the cache");
				changed = all.key;
				changed.cb.Slots[i].DomainMax[2] = 2.f;
				Check(changed != all.key, "changed domain invalidates the cache");
				changed = all.key;
				changed.cb.Slots[i].Weight += 0.01f;
				Check(changed != all.key, "changed weight invalidates the cache");
			}
			std::puts("0–8 mixed LUT sources, partial coverage, HDR continuity and cache keys passed");
			CompareGrades(all, source);
			context->ClearState();
		}

		// Feed neutral grading and a known tone curve to the production cached
		// and direct passes. Reflection avoids duplicating the full OpenDRT CB.
		void GradeConstants(ID3DBlob* code)
		{
			ComPtr<ID3D11ShaderReflection> reflection;
			Require(D3DReflect(code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&reflection)));
			auto* cb = reflection->GetConstantBufferByName("ColorCB");
			// These adjustments remain live in the pixel shader and are excluded
			// from the 64³ bake cache key. Catch newly introduced dependencies.
			for (auto name : { "inOutGamma", "cinematic", "tint", "fade" }) {
				D3D11_SHADER_VARIABLE_DESC variable{};
				Require(cb->GetVariableByName(name)->GetDesc(&variable));
				Check((variable.uFlags & D3D_SVF_USED) == 0, "independent color cache fields");
			}
			std::array<Pixel, 128> constants{};
			const auto offset = [&](const char* field) {
				D3D11_SHADER_VARIABLE_DESC desc{};
				Require(cb->GetVariableByName(field)->GetDesc(&desc));
				Check(desc.StartOffset + desc.Size <= sizeof(constants), "ColorCB bounds");
				return desc.StartOffset / sizeof(Pixel);
			};
			for (auto field : { "asccdl", "shadows", "midtones", "highlights", "contrast", "inOutGamma" })
				constants[offset(field)].fill(1.f);
			constants[offset("asccdl") + 1].fill(1.f);
			constants[offset("pivot")].fill(0.18f);
			constants[offset("oklchSaturation")] = { 1, 1, 0, 0 };
			for (unsigned i = 0; i < 7; ++i)
				constants[offset("oklchColorMixer") + i][1] = 1.f;
			for (auto field : { "workingToXYZ", "xyzToWorking" })
				for (unsigned i = 0; i < 3; ++i)
					constants[offset(field) + i][i] = 1.f;
			constants[offset("workingWhitePoint")] = { 0.3127f, 0.329f };
			constants[offset("shadowsHighlightsRange")] = { 0, 0.3f, 0.55f, 1 };
			constants[offset("exposureTemperatureTint")] = { 1, 65, 0, 0 };
			constants[offset("cinematic")].fill(1.f);
			constants[offset("tonemapParams")][0] = 1.f;
			const float enabled = std::bit_cast<float>(1u);
			constants[offset("logType")] = { 0, enabled, enabled, enabled };
			Constants(1, constants);
		}

		void CompareGrades(LutBlend::BakeState looks, const View& sentinel)
		{
			const auto vsCode = Compile(grading, "VSColorGrading", "vs_5_0");
			const auto csCode = Compile(grading, "CSLUTGen", "cs_5_0");
			const auto ps = PixelShader(grading, "PSColorGrading");
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11ComputeShader> cs;
			Require(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
			Require(device->CreateComputeShader(csCode->GetBufferPointer(), csCode->GetBufferSize(), nullptr, &cs));
			GradeConstants(csCode.Get());
			ComPtr<ID3D11Texture3D> output, staging;
			ComPtr<ID3D11UnorderedAccessView> target;
			D3D11_TEXTURE3D_DESC desc{ 32, 32, 32, 1, rgba, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS };
			Require(device->CreateTexture3D(&desc, nullptr, &output));
			Require(device->CreateUnorderedAccessView(output.Get(), nullptr, &target));
			desc = { 1, 1, 1, 1, rgba, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };
			Require(device->CreateTexture3D(&desc, nullptr, &staging));
			const auto value = [](float index) { return std::exp2((index / 63.f - 444.f / 1023.f) * 14.f) * 0.18f; };
			Pixel color{};
			color.fill(value(31) - value(0));
			const auto source = Image(1, 1, color.data());
			context->CSSetShader(cs.Get(), nullptr, 0);
			context->CSSetSamplers(0, 1, linear.GetAddressOf());
			context->CSSetShaderResources(2, 4, looks.srvs.data());
			context->PSSetShaderResources(2, 4, looks.srvs.data());
			float direct[2]{};
			for (int placement : { 0, 1 }) {
				looks.key.cb.Placement = placement;
				looks.key.cb.EnableHDR = 0;
				Constants(2, looks.key.cb);
				{
					LutBlend::ScopedOverlap compute(context.Get(), looks, true);
					LutBlend::ScopedOverlap pixel(context.Get(), looks, false);
					context->CSSetUnorderedAccessViews(0, 1, target.GetAddressOf(), nullptr);
					context->Dispatch(4, 4, 4);
					ID3D11UnorderedAccessView* none = nullptr;
					context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
					direct[placement] = Draw(ps.Get(), source, 1, vs.Get())[0][0];
				}
				CheckBindings(sentinel);
				const D3D11_BOX box{ 31, 31, 31, 32, 32, 32 };
				context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, output.Get(), 0, &box);
				D3D11_MAPPED_SUBRESOURCE mapped{};
				Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
				const float baked = *static_cast<const float*>(mapped.pData);
				context->Unmap(staging.Get(), 0);
				std::printf("%s-DRT direct %.6f, baked %.6f\n", placement ? "Pre" : "Post", direct[placement], baked);
				Check(std::abs(baked - direct[placement]) < 3e-5f && baked > 0.f, "direct/baked equivalence");
			}
			Check(std::abs(direct[0] - direct[1]) > 0.01f, "looks run on the chosen side of the tone curve");
		}
	};
}

int main()
{
	Probe probe;
	probe.Bloom();
	probe.LocalExposure();
	probe.Looks();
	std::puts("Native D3D11 post-processing checks passed");
}
