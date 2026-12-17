// Standalone D3D11 regression test. Run from the assembled Shaders directory.
// cl /std:c++20 /EHsc RadianceCascadesD3D11.cpp d3d11.lib d3dcompiler.lib dxguid.lib
#define NOMINMAX
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "../src/Features/RadianceCascadesProxyGrid.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <random>
#include <string>
#include <vector>

using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;
using Microsoft::WRL::ComPtr;

namespace
{
	void Check(bool ok, const char* what)
	{
		if (!ok) {
			std::fprintf(stderr, "Failed %s\n", what);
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
		HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* bytes, UINT* size) noexcept override
		{
			std::ifstream f(name, std::ios::binary | std::ios::ate);
			if (!f)
				return E_FAIL;
			*size = static_cast<UINT>(f.tellg());
			auto data = new char[*size];
			f.seekg(0).read(data, *size);
			*bytes = data;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE Close(LPCVOID bytes) noexcept override
		{
			delete[] static_cast<const char*>(bytes);
			return S_OK;
		}
	};

	struct Parameters
	{
		float matrix[16]{};
		float texture[4]{};
		float frame[4]{};
		unsigned hiz[4]{};
		unsigned level = 0, count = 4, spacing = 8, baseAngular = 4;
		unsigned w = 1, h = 1, farW = 1, farH = 1;
		unsigned angular = 4, nextAngular = 8, nearCount = 2, steps = 6;
		float atlas[4]{};
		float length = 48, thickness = 36, bias = 2.5f, fadeStart = 35000;
		float fadeEnd = 50000, strength = 1, saturation = 1, ao = 1;
		float specular = 0.65f, sky = 0.15f, skylight = 0.85f, proxy = 1;
		float blend = 0.9f, sigma = 20, normalPower = 8, interior = 0.35f;
		unsigned glossy = 0, skylighting = 0, physical = 0, cubemaps = 0;
		unsigned useProxy = 0, primitives = 0, reset = 0, backend = 0;
		float terrain[4]{};
		float heights[2]{}, fadeScale = 1.f / 15000;
		unsigned bilateral = 1;
		float bounce = 0, maxFrames = 10;
		unsigned writeHistory = 0, grid = 0;
		float cacheWeight = 0.65f;
		unsigned timeMS = 1, traceProbeTiles = 0;
		float nrcStrength = 0;

		void Size(unsigned width, unsigned height)
		{
			texture[0] = frame[0] = static_cast<float>(width);
			texture[1] = frame[1] = static_cast<float>(height);
			texture[2] = frame[2] = 1.f / width;
			texture[3] = frame[3] = 1.f / height;
			const auto stride = spacing << level;
			w = (width + stride - 1) / stride;
			h = (height + stride - 1) / stride;
			farW = (w + 1) / 2;
			farH = (h + 1) / 2;
			angular = baseAngular << level;
			nextAngular = angular * 2;
		}
	};
	static_assert(sizeof(Parameters) == 336);

	using Half4 = std::array<unsigned short, 4>;
	using Vec4 = std::array<float, 4>;
	using Vec2 = std::array<float, 2>;
	using Shader = ComPtr<ID3D11ComputeShader>;
	constexpr auto rgba = DXGI_FORMAT_R16G16B16A16_FLOAT;

	Half4 Half(float r, float g, float b, float a)
	{
		return { XMConvertFloatToHalf(r), XMConvertFloatToHalf(g), XMConvertFloatToHalf(b), XMConvertFloatToHalf(a) };
	}

	struct Image
	{
		ComPtr<ID3D11Texture2D> texture;
		ComPtr<ID3D11ShaderResourceView> srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	struct Proxy
	{
		struct Data
		{
			float x, y, z, w;
		};
		Data centerRadius, albedoEmissive;
	};

	struct Test
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> context;
		ComPtr<ID3D11Buffer> parameters;
		Parameters cb;

		template <class T>
		ComPtr<ID3D11Buffer> Constants(unsigned slot, const T& value)
		{
			ComPtr<ID3D11Buffer> buffer;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(T);
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			D3D11_SUBRESOURCE_DATA data{ &value };
			Require(device->CreateBuffer(&desc, &data, &buffer));
			context->CSSetConstantBuffers(slot, 1, buffer.GetAddressOf());
			return buffer;
		}

		Test()
		{
			auto hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
			if (FAILED(hr))
				Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
			parameters = Constants(1, cb);
			D3D11_SAMPLER_DESC desc{};
			desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.MaxLOD = D3D11_FLOAT32_MAX;
			ComPtr<ID3D11SamplerState> sampler;
			Require(device->CreateSamplerState(&desc, &sampler));
			context->CSSetSamplers(1, 1, sampler.GetAddressOf());
		}

		void SetReferenceFrame()
		{
			ID3D11Buffer* noFeatures = nullptr;
			context->CSSetConstantBuffers(6, 1, &noFeatures);
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			Constants(5, shared);
			std::array<Vec4, 45> frame{};
			for (unsigned i = 0; i < 4; ++i) {
				frame[28 + i][i] = 1;
				frame[32 + i][i] = 1;
			}
			frame[19][3] = 100;
			Constants(12, frame);
		}

		Shader Compile(const wchar_t* name, const std::vector<const char*>& options = {}, UINT extraFlags = 0)
		{
			std::vector<D3D_SHADER_MACRO> macros{
				{ "COMPUTESHADER", "1" }, { "WINPC", "1" }, { "DX11", "1" }, { "ENABLE_LL", "1" }, { "ENABLE_ACESCG", "1" }
			};
			bool diffuse = false;
			bool reference = false;
			for (auto def : options) {
				reference |= !std::strcmp(def, "RCGI_REFERENCE_RESOLVE");
				macros.push_back({ def, "1" });
				diffuse |= !std::strcmp(def, "RCGI_DIFFUSE_ONLY");
			}
			// Keep the generic, dynamic loop on the reference side.
			const auto baseAngularRes = std::to_string(Parameters{}.baseAngular);
			if (!reference && !std::wcscmp(name, L"ResolveGI"))
				macros.push_back({ "RCGI_BASE_ANGULAR_RES", baseAngularRes.c_str() });
			macros.push_back({});
			const std::wstring path = std::wstring(L"RadianceCascadesGI/") + name + L".cs.hlsl";
			Includes includes;
			ComPtr<ID3DBlob> code, errors;
			auto hr = D3DCompileFromFile(path.c_str(), macros.data(), &includes, "main", "cs_5_0",
				D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3 | extraFlags, 0, &code, &errors);
			if (errors)
				std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
			Require(hr);
			if (!std::wcscmp(name, L"TraceCascade")) {
				// Check the production optimizer context too. Disassembly can print
				// integer literals in decimal or hex, so check their raw DWORDs.
				const auto* words = static_cast<const unsigned*>(code->GetBufferPointer());
				const auto* end = words + code->GetBufferSize() / sizeof(unsigned);
				for (auto value : { 0x7FEB352Du, 0x846CA68Bu })
					Check(std::find(words, end, value) != end, "TraceCascade lost the spatial jitter hash");
				ComPtr<ID3DBlob> assembly;
				Require(D3DDisassemble(code->GetBufferPointer(), code->GetBufferSize(), 0, nullptr, &assembly));
				Check(std::strstr(static_cast<const char*>(assembly->GetBufferPointer()), "xor ") != nullptr, "frame-only trace jitter");
			}
			ComPtr<ID3D11ShaderReflection> reflection;
			Require(D3DReflect(code->GetBufferPointer(), code->GetBufferSize(), IID_ID3D11ShaderReflection, &reflection));
			D3D11_SHADER_BUFFER_DESC constants{};
			Require(reflection->GetConstantBufferByName("RadianceCascadesCB")->GetDesc(&constants));
			Check(constants.Size == sizeof(Parameters), "b1 packing");
			if (diffuse) {
				D3D11_SHADER_DESC desc{};
				Require(reflection->GetDesc(&desc));
				for (UINT i = 0; i < desc.BoundResources; ++i) {
					D3D11_SHADER_INPUT_BIND_DESC binding{};
					Require(reflection->GetResourceBindingDesc(i, &binding));
					Check(!std::strstr(binding.Name, "Specular"), "diffuse permutation has a specular binding");
				}
			}
			Shader shader;
			Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
			return shader;
		}

		Image Texture(unsigned width, unsigned height, DXGI_FORMAT format, const void* data = nullptr, unsigned stride = 0)
		{
			Image image;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
			desc.Format = format;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (data ? 0 : D3D11_BIND_UNORDERED_ACCESS);
			D3D11_SUBRESOURCE_DATA init{ data, stride * width };
			Require(device->CreateTexture2D(&desc, data ? &init : nullptr, &image.texture));
			Require(device->CreateShaderResourceView(image.texture.Get(), nullptr, &image.srv));
			if (!data)
				Require(device->CreateUnorderedAccessView(image.texture.Get(), nullptr, &image.uav));
			return image;
		}

		template <class T>
		Image Input(unsigned w, unsigned h, DXGI_FORMAT format, const std::vector<T>& data)
		{
			Check(data.size() == w * h, "input size");
			return Texture(w, h, format, data.data(), sizeof(T));
		}

		template <class T>
		std::vector<T> Read(const Image& image)
		{
			ComPtr<ID3D11Texture2D> staging;
			D3D11_TEXTURE2D_DESC desc;
			image.texture->GetDesc(&desc);
			desc.BindFlags = 0;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			Require(device->CreateTexture2D(&desc, nullptr, &staging));
			context->CopyResource(staging.Get(), image.texture.Get());
			D3D11_MAPPED_SUBRESOURCE mapping;
			Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapping));
			std::vector<T> output(desc.Width * desc.Height);
			Check(mapping.RowPitch >= desc.Width * sizeof(T), "readback pitch");
			for (unsigned y = 0; y < desc.Height; ++y)
				std::memcpy(output.data() + desc.Width * y, static_cast<const char*>(mapping.pData) + mapping.RowPitch * y, desc.Width * sizeof(T));
			context->Unmap(staging.Get(), 0);
			return output;
		}

		void Run(const Shader& shader, unsigned w, unsigned h, std::initializer_list<const Image*> inputs, std::initializer_list<const Image*> outputs, unsigned group = 8, unsigned depthGroups = 1)
		{
			std::array<ID3D11ShaderResourceView*, 12> srvs{};
			std::array<ID3D11UnorderedAccessView*, 6> uavs{};
			unsigned index = 0;
			for (const auto* image : inputs)
				srvs.at(index++) = image ? image->srv.Get() : nullptr;
			index = 0;
			for (const auto* image : outputs)
				uavs.at(index++) = image ? image->uav.Get() : nullptr;
			context->UpdateSubresource(parameters.Get(), 0, nullptr, &cb, 0, 0);
			context->CSSetShaderResources(0, 12, srvs.data());
			context->CSSetUnorderedAccessViews(0, 6, uavs.data(), nullptr);
			context->CSSetShader(shader.Get(), nullptr, 0);
			context->Dispatch((w + group - 1) / group, (h + group - 1) / group, depthGroups);
			srvs.fill(nullptr);
			uavs.fill(nullptr);
			context->CSSetShaderResources(0, 12, srvs.data());
			context->CSSetUnorderedAccessViews(0, 6, uavs.data(), nullptr);
		}

		void Merge()
		{
			auto direct = Compile(L"MergeCascade");
			auto reduced = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT" });
			auto empty = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT", "RCGI_EMPTY_INTERVAL" });
			auto emptyReverse = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT", "RCGI_EMPTY_INTERVAL", "REVERSE_Z" });
			auto reduce = Compile(L"ReduceCascade");
			std::mt19937 rng(41);
			auto random = [&]() { return (rng() & 65535u) / 65535.f; };
			unsigned pixels = 0, identical = 0;
			float maxRGB = 0, maxT = 0;
			double sumSq = 0;
			for (unsigned level = 0; level < 5; ++level) {
				for (unsigned mode = 0; mode < 5; ++mode) {
					cb = {};
					cb.count = 6;
					cb.level = level;
					cb.spacing = mode == 0 ? 4 : (mode == 1 ? 7 : 8);
					const unsigned width = mode == 3 ? 1 : 213;
					const unsigned height = mode == 3 ? 1 : 119;
					cb.Size(width, height);
					const unsigned w = cb.w * cb.angular, h = cb.h * cb.angular;
					const unsigned rw = cb.farW * cb.angular, rh = cb.farH * cb.angular;
					std::vector<Half4> nearData(w * h), farData(4 * rw * rh);
					std::vector<float> z(cb.w * cb.h), farZ(cb.farW * cb.farH);
					for (auto& v : nearData)
						v = mode >= 3 ? Half(0, 0, 0, 1) : Half(random(), random(), random(), random() < 0.2f ? 0 : random());
					for (auto& v : farData)
						v = Half(8 * random(), random(), 3 * random(), random());
					for (auto& v : z)
						v = random() < 0.10f ? 1.f : (random() < 0.5f ? 0.95f : 0.9f);
					for (auto& v : farZ)
						v = mode == 2 || random() < 0.1f ? 1.f : (random() < 0.5f ? 0.95f : 0.9f);
					auto nearAtlas = Input(w, h, rgba, nearData);
					auto farAtlas = Input(2 * rw, 2 * rh, rgba, farData);
					auto nearDepth = Input(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT, z);
					auto farDepth = Input(cb.farW, cb.farH, DXGI_FORMAT_R32_FLOAT, farZ);
					auto output = Texture(w, h, rgba);
					auto aux = Texture(rw, rh, rgba);
					Run(direct, w, h, { &nearAtlas, &farAtlas, &nearDepth, &farDepth }, { &output });
					auto expected = Read<Half4>(output);
					Run(reduce, rw, rh, { &farAtlas }, { &aux });
					Run(reduced, w, h, { &nearAtlas, &aux, &nearDepth, &farDepth }, { &output });
					auto actual = Read<Half4>(output);
					for (unsigned p = 0; p < w * h; ++p) {
						++pixels;
						identical += expected[p] == actual[p];
						for (unsigned j = 0; j < 4; ++j) {
							float oldValue = XMConvertHalfToFloat(expected[p][j]);
							float value = XMConvertHalfToFloat(actual[p][j]);
							float error = std::abs(value - oldValue);
							Check(std::isfinite(value) && value >= 0 && (j != 3 || value <= 1), "merged range");
							Check(error <= 0.002f * std::max(0.001f, oldValue) + 1e-6f, "merge diverged");
							if (j == 3)
								maxT = std::max(maxT, error);
							else
								maxRGB = std::max(maxRGB, error);
							sumSq += error * error;
						}
						if (mode == 2 || nearData[p][3] == 0)
							Check(expected[p] == actual[p], "occlusion/sky fallback changed");
					}
					if (mode >= 3) {
						for (unsigned reverse = 0; reverse < 2; ++reverse) {
							std::vector<float> screen(width * height, 0.25f);
							unsigned stride = cb.spacing << level;
							for (unsigned y = 0; y < cb.h; ++y)
								for (unsigned x = 0; x < cb.w; ++x) {
									const auto px = std::min(x * stride + stride / 2, width - 1);
									const auto py = std::min(y * stride + stride / 2, height - 1);
									auto d = z[y * cb.w + x];
									screen[py * width + px] = reverse ? 1.f - d : d;
								}
							auto depth = Input(width, height, DXGI_FORMAT_R32_FLOAT, screen);
							auto probe = Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT);
							auto fused = Texture(w, h, rgba);
							Run(reverse ? emptyReverse : empty, w, h, { nullptr, &aux, &depth, &farDepth }, { &fused, &probe });
							Check(Read<Half4>(fused) == actual, "transparent interval merge");
							Check(Read<float>(probe) == z, "transparent interval probe depth");
						}
					}
				}
			}
			std::printf("Merge %u pixels (%u identical), RMS %.7g, max radiance %.7g, max transmittance %.7g\n", pixels, identical, std::sqrt(sumSq / (4 * pixels)), maxRGB, maxT);
		}

		template <class T>
		Image Solid(unsigned w, unsigned h, DXGI_FORMAT format, T value)
		{
			return Input(w, h, format, std::vector<T>(w * h, value));
		}

		void Temporal()
		{
			constexpr unsigned w = 17, h = 9, pixels = w * h;
			constexpr unsigned center = (h / 2) * w + w / 2;
			constexpr auto normalFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			constexpr unsigned flat = 0xff008080u, wall = 0xff008000u;
			cb = {};
			cb.Size(w, h);
			auto shader = Compile(L"BilateralFilter", { "RCGI_DIFFUSE_ONLY" });
			auto depth = Solid(w, h, DXGI_FORMAT_R32_FLOAT, 0.9f);
			auto normals = Solid(w, h, normalFormat, flat);
			auto motion = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{});
			auto ao = Solid<unsigned char>(w, h, DXGI_FORMAT_R8_UNORM, 64);
			auto source = Solid(w, h, rgba, Half(1, 0, 0, 0));
			auto chroma = Solid(w, h, DXGI_FORMAT_R16G16_FLOAT, 0u);
			auto previous = Solid(w, h, rgba, Half(1.10f, 0, 0, 0));
			auto outAo = Texture(w, h, DXGI_FORMAT_R8_UNORM);
			auto outY = Texture(w, h, rgba);
			auto outCoCg = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
			auto state = Texture(w, h, DXGI_FORMAT_R32_UINT);
			auto next = Texture(w, h, DXGI_FORMAT_R32_UINT);
			auto filter = [&](const Image& z, const Image& n, const Image& mv, const Image& prev, const Image& oldState, const Image& newState) {
				Run(shader, w, h, { &z, &n, &ao, &source, &chroma, nullptr, &mv, &ao, &prev, &chroma, nullptr, &oldState },
					{ &outAo, &outY, &outCoCg, nullptr, &newState });
			};
			auto frames = [](unsigned state) { return (state >> 26) / 2.f; };
			cb.reset = 1;
			filter(depth, normals, motion, previous, next, state);
			Check(Read<Half4>(outY)[center][0] == XMConvertFloatToHalf(1), "reset ignored");
			Check(frames(Read<unsigned>(state)[center]) == 1, "initial history length");
			cb.reset = 0;
			for (unsigned i = 0; i < 14; ++i) {
				filter(depth, normals, motion, previous, state, next);
				std::swap(state, next);
				Check(frames(Read<unsigned>(state)[center]) == std::min(10u, i + 2), "history convergence");
			}
			float stable = XMConvertHalfToFloat(Read<Half4>(outY)[center][0]);
			Check(std::abs(stable - 1.09f) < 0.002f, "stable history weight");
			auto old = Read<unsigned>(state);
			auto oldLight = std::vector<Half4>(pixels, Half(1.10f, 0, 0, 0));
			auto n = std::vector<unsigned>(pixels, flat);
			auto z = std::vector<float>(pixels, 0.9f);
			auto mv = std::vector<Vec2>(pixels);
			// Each probe has a different reason to reject the old surface or its lighting.
			n[center - 6] = wall;
			old[center - 5] = 0;
			old[center - 4] = (old[center - 4] & 0xffff0000u) | XMConvertFloatToHalf(260);
			oldLight[center - 3] = Half(6, 0, 0, 0);
			oldLight[center - 2] = Half(0.05f, 0, 0, 0);
			mv[center - 1] = { 2, 0 };
			mv[center] = { std::numeric_limits<float>::quiet_NaN(), 0 };
			z[center + 3] = 1;
			z[center + 4] = 0;
			auto newNormals = Input(w, h, normalFormat, n);
			filter(Input(w, h, DXGI_FORMAT_R32_FLOAT, z), newNormals, Input(w, h, DXGI_FORMAT_R32G32_FLOAT, mv),
				Input(w, h, rgba, oldLight), Input(w, h, DXGI_FORMAT_R32_UINT, old), next);
			auto result = Read<Half4>(outY);
			auto lengths = Read<unsigned>(next);
			for (unsigned i = center - 6; i <= center; ++i) {
				// The normalized bilateral result can round to the adjacent
				// FP16 value on hardware. The packed frame count must be exact.
				const float light = XMConvertHalfToFloat(result[i][0]);
				const bool rejected = frames(lengths[i]) == 1 && std::abs(light - 1.f) <= 1.f / 1024.f;
				if (!rejected)
					std::fprintf(stderr, "Rejected sample %u accumulated %.2f frames with %.7f light\n", i, frames(lengths[i]), light);
				Check(rejected, "stale history reused");
			}
			for (unsigned i : { center + 3, center + 4 })
				Check(!lengths[i] && !result[i][0], "sky or first-person history retained");
			Check(frames(lengths[center + 6]) == 10, "unrelated surface lost history");
			std::printf("Temporal %.4f stable. Passed motion, depth, normal, light change, sky and first-person tests\n", stable);
		}

		Shader CompileSource(const char* source, UINT extraFlags = 0)
		{
			Includes includes;
			ComPtr<ID3DBlob> code, errors;
			const D3D_SHADER_MACRO defs[] = { { "COMPUTESHADER", "1" }, { "WINPC", "1" }, { "DX11", "1" }, { "ENABLE_LL", "1" }, { "ENABLE_ACESCG", "1" }, {} };
			auto hr = D3DCompile(source, std::strlen(source), "TestHarness", defs, &includes, "main", "cs_5_0",
				D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3 | extraFlags, 0, &code, &errors);
			if (errors)
				std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
			Require(hr);
			Shader shader;
			Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
			return shader;
		}

		void StepJitterGPU()
		{
			const char* source = R"(
#include "RadianceCascadesGI/Common.hlsli"
RWTexture2D<float> OutJitter : register(u0);
[numthreads(8,8,1)] void main(uint2 p : SV_DispatchThreadID) {
	uint2 dir = p / ProbeGridDim;
	uint2 probe = p - dir * ProbeGridDim;
	OutJitter[p] = RadianceCascades::StepJitter(probe, dir, FrameIndex);
})";
			cb = {};
			cb.w = cb.h = 64;
			const unsigned size = cb.w * cb.angular;
			auto output = Texture(size, size, DXGI_FORMAT_R32_FLOAT);
			for (UINT flags : { 0u, UINT(D3DCOMPILE_SKIP_VALIDATION) }) {
				const auto shader = CompileSource(source, flags);
				for (unsigned frame : { 0u, 23u, 1023u, 1024u, UINT32_MAX }) {
					cb.hiz[3] = frame;
					Run(shader, size, size, {}, { &output });
					const auto bits = Read<unsigned>(output);
					for (unsigned y = 0; y < size; ++y)
						for (unsigned x = 0; x < size; ++x) {
							unsigned h = (x % cb.w * 73856093u) ^ (y % cb.h * 19349663u) ^ (x / cb.w * 83492791u) ^ (y / cb.h * 2654435761u);
							h = (h ^ (h >> 16)) * 0x7FEB352Du;
							h = (h ^ (h >> 15)) * 0x846CA68Bu;
							h ^= h >> 16;
							const unsigned phase = (h + (frame & 1023u) * 0x009E377Au) & 0x00FFFFFFu;
							Check(bits[y * size + x] == std::bit_cast<unsigned>(float(phase) / 16777216.f), "GPU step jitter bits");
						}
				}
				constexpr const char* options[] = { "RCGI_CACHED_ORIGIN", "PHYSICAL_SKY", "REVERSE_Z", "RCGI_SCALAR_GRID", "RCGI_SEPARATE_AO" };
				for (unsigned mask = 0; mask < (1u << std::size(options)); ++mask) {
					std::vector<const char*> defs;
					for (unsigned bit = 0; bit < std::size(options); ++bit)
						if (mask & (1u << bit))
							defs.push_back(options[bit]);
					Compile(L"TraceCascade", defs, flags);
				}
			}
			// Every probe sees the same ray and depth. Only the first jittered
			// step can land in the thin hit window, so a frame-only march would
			// give the same answer everywhere even if unused hash code survived.
			cb = {};
			cb.Size(256, 256);
			cb.angular = 1;
			cb.steps = 4;
			cb.thickness = 4;
			cb.hiz[3] = 23;
			std::array<Vec4, 45> frame{};
			for (unsigned i = 0; i < 4; ++i)
				frame[i][i] = 1;
			frame[6] = { 0, 0, .001f, .8f };
			frame[7][3] = 1;
			Constants(12, frame);
			const auto depth = Solid(256, 256, DXGI_FORMAT_R32_FLOAT, .9f);
			const auto normals = Solid(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			const auto radiance = Solid(1, 1, rgba, Half(1, 1, 1, 1));
			const auto origins = Solid(cb.w, cb.h, DXGI_FORMAT_R32G32B32A32_FLOAT, Vec4{ 0, 0, 100, 1 });
			const auto atlas = Texture(cb.w, cb.h, rgba);
			const auto trace = Compile(L"TraceCascade", { "RCGI_CACHED_ORIGIN" }, D3DCOMPILE_SKIP_VALIDATION);
			Run(trace, cb.w, cb.h, { &depth, &normals, nullptr, &radiance, nullptr, nullptr, &origins }, { &atlas });
			const auto hits = Read<Half4>(atlas);
			const auto blocked = std::count_if(hits.begin(), hits.end(), [](Half4 v) { return !v[3]; });
			Check(blocked > 100 && blocked < 900, "production march lost spatial jitter");
			SetReferenceFrame();
			std::puts("Step jitter CPU/GPU bits and optimized production trace hashes passed");
		}

		// Use the production SH decoder so the check includes the final material-facing response.
		Shader Decode()
		{
			const char* source = R"(
#include "RadianceCascadesGI/Common.hlsli"
Texture2D<float4> luma : register(t0);
Texture2D<float2> chroma : register(t1);
Texture2D<unorm float3> normals : register(t2);
RWTexture2D<float4> output : register(u0);
[numthreads(8,8,1)] void main(uint2 p:SV_DispatchThreadID) {
	if (any(p>=uint2(FrameDim))) return;
	float3 n=mul((float3x3)FrameBuffer::CameraViewInverse,GBuffer::DecodeNormal(normals[p].xy));
	float y=luma[p].x>1e-6 ? SphericalHarmonics::SHHallucinateZH3Irradiance(luma[p],n) : 0;
	output[p]=float4(Color::YCoCgToRGB(float3(y,chroma[p])),y);
})";
			return CompileSource(source);
		}

		void Resolve()
		{
			auto diffuse = Compile(L"ResolveGI", { "RCGI_DIFFUSE_ONLY" });
			auto glossy = Compile(L"ResolveGI");
			auto decoder = Decode();
			constexpr unsigned w = 65, h = 65;
			cb = {};
			cb.Size(w, h);
			cb.writeHistory = 1;
			cb.atlas[2] = 1.f / (cb.w * cb.angular);
			cb.atlas[3] = 1.f / (cb.h * cb.angular);
			std::vector<unsigned> normals;
			for (unsigned y = 0; y < h; ++y)
				for (unsigned x = 0; x < w; ++x)
					normals.push_back(0xffe00000u | ((255 * y / (h - 1)) << 8) | 255 * x / (w - 1));
			auto n = Input(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, normals);
			auto depth = Solid(w, h, DXGI_FORMAT_R32_FLOAT, 0.9f);
			auto probe = Solid(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT, 0.9f);
			auto output = Texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT);
			auto ao = Texture(w, h, DXGI_FORMAT_R8_UNORM);
			auto sh = Texture(w, h, rgba);
			auto co = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
			auto spec = Texture(w, h, rgba);
			auto state = Texture(w, h, DXGI_FORMAT_R32_UINT);
			float worst = 0;
			for (const auto color : { Vec4{ 1, 1, 1, 1 }, Vec4{ 1, 0.5f, 0.125f, 0.5f }, Vec4{ 0, 0, 0, 0 } }) {
				auto atlas = Solid(cb.w * 4, cb.h * 4, rgba, Half(color[0], color[1], color[2], color[3]));
				cb.glossy = 0;
				Run(diffuse, w, h, { &atlas, &probe, &depth, &n }, { &ao, &sh, &co, nullptr, &state });
				auto y = Read<Half4>(sh);
				auto c = Read<unsigned>(co);
				auto a = Read<unsigned char>(ao);
				auto packed = Read<unsigned>(state);
				Run(decoder, w, h, { &sh, &co, &n }, { &output });
				auto rgb = Read<Vec4>(output);
				float low = 100, high = 0;
				for (unsigned p = 0; p < w * h; ++p) {
					for (unsigned j = 0; j < 3; ++j) {
						Check(std::isfinite(rgb[p][j]), "nonfinite diffuse output");
						worst = std::max(worst, std::abs(rgb[p][j] - color[j]));
					}
					low = std::min(low, rgb[p][3]);
					high = std::max(high, rgb[p][3]);
					Check(std::abs(a[p] / 255.f - (1 - color[3])) < 0.005f, "ambient occlusion response");
					Check((packed[p] >> 26) == 2, "direct resolve history");
				}
				cb.glossy = 1;
				Run(glossy, w, h, { &atlas, &probe, &depth, &n }, { &ao, &sh, &co, &spec, &state });
				auto yg = Read<Half4>(sh);
				auto cg = Read<unsigned>(co);
				auto ag = Read<unsigned char>(ao);
				float glossyDiff = 0;
				auto compare = [&](unsigned short x, unsigned short y) {
					glossyDiff = std::max(glossyDiff, std::abs(XMConvertHalfToFloat(x) - XMConvertHalfToFloat(y)));
				};
				for (unsigned p = 0; p < w * h; ++p) {
					for (unsigned k = 0; k < 4; ++k)
						compare(y[p][k], yg[p][k]);
					compare(c[p] & 65535u, cg[p] & 65535u);
					compare(c[p] >> 16u, cg[p] >> 16u);
					Check(std::abs(int(a[p]) - int(ag[p])) <= 1, "glossy changed AO");
				}
				std::printf("Max diffuse change with glossy %.8g\n", glossyDiff);
				Check(glossyDiff <= 0.0006f, "glossy changed diffuse result");
				std::printf("Uniform RGB %.3g %.3g %.3g across %u normals. Reconstructed Y %.6f to %.6f\n",
					color[0], color[1], color[2], w * h, low, high);
			}
			std::printf("Worst uniform RGB error %.7g\n", worst);
			Check(worst < 0.002f, "orientation-dependent diffuse response");

			// A saturated lamp seen in one angular bin must not make unrelated channels glow.
			cb.glossy = 0;
			float leak = 0, peak = 0;
			for (unsigned dir = 0; dir < 16; ++dir) {
				std::vector<Half4> samples(cb.w * cb.h * 16, Half(0, 0, 0, 1));
				for (unsigned y = 0; y < cb.h; ++y)
					for (unsigned x = 0; x < cb.w; ++x)
						samples[(dir / 4 * cb.h + y) * cb.w * 4 + dir % 4 * cb.w + x] = Half(4, 0, 0, 1);
				auto atlas = Input(cb.w * 4, cb.h * 4, rgba, samples);
				Run(diffuse, w, h, { &atlas, &probe, &depth, &n }, { &ao, &sh, &co, nullptr, &state });
				Run(decoder, w, h, { &sh, &co, &n }, { &output });
				float thisPeak = 0;
				for (const auto& p : Read<Vec4>(output)) {
					for (float component : p)
						Check(std::isfinite(component), "nonfinite single-direction lighting");
					thisPeak = std::max(thisPeak, p[0]);
					leak = std::max({ leak, std::abs(p[1]), std::abs(p[2]) });
				}
				Check(thisPeak > 0.5f && thisPeak < 2.f, "single direction missing or unstable");
				peak = std::max(peak, thisPeak);
			}
			std::printf("Single red direction peak %.7g, worst green or blue error %.7g\n", peak, leak);
			Check(leak < 0.002f, "single-direction hue shift");

			// The last resolve wrote packed history for the same surface. Sample
			// a half-resolution NRC prediction across the odd-sized viewport.
			cb.writeHistory = 0;
			auto still = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{});
			auto moved = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{ 1.f, 0.f });
			auto prediction = Solid((w + 1) / 2, (h + 1) / 2, rgba, Half(.25f, .25f, .25f, 1));
			auto firefly = Solid(w, h, rgba, Half(60000, 60000, 60000, 1));
			auto invalid = Solid(w, h, rgba, Half(std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), -1, 1));
			auto checkFill = [&](float base, float trans, const Image& cache, const Image& motion, float expected) {
				auto atlas = Solid(cb.w * 4, cb.h * 4, rgba, Half(base, base, base, trans));
				Run(cb.glossy ? glossy : diffuse, w, h, { &atlas, &probe, &depth, &n, &cache, &motion, &state }, { &ao, &sh, &co, cb.glossy ? &spec : nullptr });
				Run(decoder, w, h, { &sh, &co, &n }, { &output });
				for (const auto& pixel : Read<Vec4>(output))
					for (const auto channel : pixel)
						Check(std::abs(channel - expected) < .002f, "NRC diffuse fill");
				for (auto occlusion : Read<unsigned char>(ao))
					Check(std::abs(occlusion / 255.f - (1 - trans)) < .005f, "NRC changed AO");
			};
			checkFill(0, 1, prediction, still, 0);
			cb.nrcStrength = 1;
			checkFill(0, 1, prediction, still, .25f * .35f);
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[35][3] = 1;
			Constants(5, shared);
			for (unsigned glossyEnabled : { 0u, 1u }) {
				cb.glossy = glossyEnabled;
				checkFill(0, 1, prediction, still, .25f);
				checkFill(0, 0, prediction, still, 0);
				checkFill(.125f, .5f, prediction, still, .1875f);
				checkFill(.5f, 1, prediction, still, .5f);
				checkFill(0, 1, prediction, moved, 0);
				checkFill(0, 1, firefly, still, .35f);
				checkFill(0, 1, invalid, still, 0);
			}
			SetReferenceFrame();
			std::printf("NRC resolve passed visibility, luminance, motion and finite bounds checks\n");
		}

		template <class T>
		Image Structured(const std::vector<T>& input, bool writable = false)
		{
			Image result;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = static_cast<unsigned>(input.size() * sizeof(T));
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (writable ? D3D11_BIND_UNORDERED_ACCESS : 0);
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(T);
			D3D11_SUBRESOURCE_DATA initial{ input.data() };
			ComPtr<ID3D11Buffer> buffer;
			Require(device->CreateBuffer(&desc, &initial, &buffer));
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = static_cast<unsigned>(input.size());
			Require(device->CreateShaderResourceView(buffer.Get(), &view, &result.srv));
			if (writable) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC output{};
				output.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				output.Buffer.NumElements = static_cast<unsigned>(input.size());
				Require(device->CreateUnorderedAccessView(buffer.Get(), &output, &result.uav));
			}
			return result;
		}

		void Proxies()
		{
			auto shader = CompileSource(R"(
#define main TraceEntry
#include "RadianceCascadesGI/TraceCascade.cs.hlsl"
#undef main
[numthreads(8,8,1)] void main(uint2 p:SV_DispatchThreadID) {
	if (p.x>=4 || p.y>=4) return;
	const float x[4]={-512,800,4300,-9500};
	const float last[4]={1024,6300,21000,70000};
	rc_half3 light;
	rc_half trans;
	TraceWorldFieldInterval(float3(x[p.x],-512,500),float3(0,0,-1),0,last[p.y],8,0.5,light,trans);
	OutCascadeAtlas[p]=float4(light,trans);
})");
			std::vector<Proxy> proxies(80, { { 45000, 47000, 100, 100 }, { 0, 1, 0, 0 } });
			proxies.push_back({ { -512, -512, 50, 64 }, { 1, 0, 0, 1 } });
			proxies.push_back({ { 800, -512, 420, 32 }, { 1, 0, 0, 1 } });
			proxies.push_back({ { 4300, -512, 400, 32 }, { 0, 0, 1, 1 } });
			RCGI::ProxyGrid grid;
			grid.Build(std::span<const Proxy>(proxies), -128, 192);
			auto indices = Structured(grid.words);
			auto bounds = Structured(proxies);
			cb = {};
			cb.grid = cb.useProxy = 1;
			cb.primitives = static_cast<unsigned>(proxies.size());
			cb.terrain[0] = cb.terrain[1] = -2048;
			cb.terrain[2] = cb.terrain[3] = 1.f / 4096;
			cb.heights[1] = 1000;
			std::array<Vec4, 256> shared{};
			shared[25] = { 0, 0, 1, 0 };
			shared[26] = { 1, 1, 1, 0 };
			Constants(5, shared);
			auto terrain = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, 0.3f);
			auto albedo = Solid(1, 1, rgba, Half(0, 1, 0, 1));
			ID3D11ShaderResourceView* resources[] = { terrain.srv.Get(), albedo.srv.Get(), bounds.srv.Get() };
			context->CSSetShaderResources(25, 3, resources);
			auto output = Texture(4, 4, DXGI_FORMAT_R32G32B32A32_FLOAT);
			Run(shader, 4, 4, { nullptr, nullptr, nullptr, nullptr, &indices }, { &output });
			auto values = Read<Vec4>(output);
			for (unsigned i = 0; i < 16; i += 4) {
				Check(values[i][1] > 0 && values[i][0] == 0 && values[i][3] == 0, "terrain in front of proxy");
				Check(values[i + 1][0] > 0 && values[i + 1][1] == 0 && values[i + 1][3] == 0, "proxy in front of terrain");
				Check(values[i + 2][2] > 0 && values[i + 2][3] == 0, "proxy outside terrain atlas");
				Check(values[i + 3][3] == 1, "proxy false positive");
			}
			shared[35][3] = 1;
			Constants(5, shared);
			Run(shader, 4, 4, { nullptr, nullptr, nullptr, nullptr, &indices }, { &output });
			for (auto v : Read<Vec4>(output))
				Check(v == Vec4{ 0, 0, 0, 1 }, "indoor proxy leakage");
			std::puts("Proxy grid and terrain ordering passed at three scales, fallback distance and indoors");
		}

		void WorldProxyTransportAndAO()
		{
			SetReferenceFrame();
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			std::array<Vec4, 256> shared{};
			shared[25][2] = 1;
			shared[26][1] = 3.14159265f;
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[40][0] = 3.5449077f;  // Blue sky, red sphere, green terrain.
			Constants(5, shared);
			cb = {};
			cb.Size(8, 8);
			cb.useProxy = 1;
			cb.sky = 4;
			cb.angular = 1;  // One ray along +Z.
			const auto trace = Compile(L"TraceCascade", { "RCGI_SEPARATE_AO", "RCGI_CACHED_ORIGIN", "PHYSICAL_SKY" });
			auto depth = Solid(8, 8, DXGI_FORMAT_R32_FLOAT, .9f);
			auto n = Solid(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			auto color = Solid(8, 8, rgba, Half(0, 1, 0, 1));
			auto origin = Solid(1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, Vec4{ 0, 0, 0, 1 });
			auto terrain = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, 1.f);
			auto albedo = Solid(1, 1, rgba, Half(0, 1, 0, 1));
			auto bounds = Structured(std::vector<Proxy>{
				{ { 0, 0, 2000, 16 }, { 1, 0, 0, .5f } },
				{ { 0, 0, 24, 4 }, { 1, 0, 0, .5f } } });
			ID3D11ShaderResourceView* resources[] = { terrain.srv.Get(), albedo.srv.Get(), bounds.srv.Get() };
			context->CSSetShaderResources(25, 3, resources);
			auto transport = Texture(1, 1, rgba);
			auto visibility = Texture(1, 1, DXGI_FORMAT_R8_UNORM);
			struct Ray
			{
				Half4 rt;
				unsigned char ao;
			};
			auto checkRay = [&](Vec4 expected, float ao) {
				Run(trace, 1, 1, { &depth, &n, nullptr, &color, nullptr, nullptr, &origin }, { &transport, nullptr, &visibility });
				Ray ray{ Read<Half4>(transport)[0], Read<unsigned char>(visibility)[0] };
				for (unsigned i = 0; i < 4; ++i)
					Check(std::abs(XMConvertHalfToFloat(ray.rt[i]) - expected[i]) < .003f, "ray transport or sky leakage");
				Check(std::abs(ray.ao / 255.f - ao) < .005f, "screen visibility after continuation");
				return ray;
			};
			cb.level = 3;
			cb.physical = 2;  // Directional ownership alone must not sample the unbound LUT.
			const auto sky = checkRay({ 0, 0, 4, 1 }, 1);
			cb.physical = 0;
			cb.primitives = 2;
			const auto sphere = checkRay({ .5f, 0, 0, 0 }, 1);
			cb.proxy = 0;
			const auto black = checkRay({ 0, 0, 0, 0 }, 1);
			cb.proxy = 1;
			cb.heights[1] = 5000;
			cb.terrain[2] = cb.terrain[3] = 1;
			const auto hill = checkRay({ 0, 1, 0, 0 }, 1);
			cb.terrain[2] = cb.terrain[3] = 0;
			cb.level = 0;
			// SetReferenceFrame puts the interval behind the near plane.
			const auto exit = checkRay({ .5f, 0, 0, 0 }, 1);
			cb.primitives = 0;
			const auto clear = checkRay({ 0, 0, 0, 1 }, 1);
			// Project onto a constant opaque surface, then into the 50% edge fade.
			std::array<Vec4, 45> frame{};
			for (unsigned i = 0; i < 4; ++i)
				frame[i][i] = frame[28 + i][i] = frame[32 + i][i] = 1;
			frame[2][3] = 100;
			frame[6][3] = .91f;
			frame[7][3] = 1;
			Constants(12, frame);
			const auto screen = checkRay({ 0, 1, 0, 0 }, 0);
			frame[4][3] = -.95f;
			Constants(12, frame);
			const auto partial = checkRay({ 0, .5f, 0, .5f }, .5f);

			const auto direct = Compile(L"MergeCascade"), reduce = Compile(L"ReduceCascade");
			const auto reduced = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT" });
			const auto directAo = Compile(L"MergeCascade", { "RCGI_SEPARATE_AO" });
			const auto reduceAo = Compile(L"ReduceCascade", { "RCGI_SEPARATE_AO" });
			const auto reducedAo = Compile(L"MergeCascade", { "RCGI_SEPARATE_AO", "RCGI_REDUCED_INPUT" });
			const auto resolve = Compile(L"ResolveGI", { "RCGI_SEPARATE_AO", "RCGI_DIFFUSE_ONLY" });
			const auto decode = Decode();
			auto probe = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, .9f);
			auto farProbe = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, .95f);
			auto skyProbe = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, 1.f);
			auto ao = Texture(8, 8, DXGI_FORMAT_R8_UNORM);
			auto sh = Texture(8, 8, rgba), co = Texture(8, 8, DXGI_FORMAT_R16G16_FLOAT);
			auto decoded = Texture(8, 8, DXGI_FORMAT_R32G32B32A32_FLOAT);
			// Replicate the measured ray across directions so the resolved
			// cosine integral and the material-facing RGB have known values.
			for (bool useReduction : { false, true }) {
				for (unsigned count : { 4u, 5u, 6u }) {
					cb.count = count;
					const unsigned dim = cb.baseAngular << (count - 1);
					cb.atlas[2] = cb.atlas[3] = 1.f / dim;
					const unsigned aux = useReduction ? dim / 2 : dim;
					Image rt[] = { Texture(dim, dim, rgba), Texture(aux, aux, rgba) };
					Image vis[] = { Texture(dim, dim, DXGI_FORMAT_R8_UNORM), Texture(aux, aux, DXGI_FORMAT_R8_UNORM) };
					auto chain = [&](Ray terminal, Ray first, Ray second, Vec4 expected, float occlusion, const Image& coarseDepth) {
						const unsigned outer = useReduction ? 0 : (count - 1) % 2;
						std::vector<Half4> data(dim * dim, terminal.rt);
						context->UpdateSubresource(rt[outer].texture.Get(), 0, nullptr, data.data(), dim * sizeof(Half4), 0);
						for (int c = int(count) - 2; c >= 0; --c) {
							cb.level = c;
							cb.Size(8, 8);
							const bool local = cb.level < cb.nearCount;
							const bool farLocal = cb.level + 1 < cb.nearCount;
							const unsigned dst = useReduction ? 0 : c % 2, src = dst ^ 1;
							const auto ray = c == 0 ? first : (c == 1 ? second : clear);
							const auto size = cb.angular;
							auto interval = Solid(size, size, rgba, ray.rt);
							auto localAo = Solid(size, size, DXGI_FORMAT_R8_UNORM, ray.ao);
							if (useReduction)
								Run(farLocal ? reduceAo : reduce, size, size, { &rt[0], farLocal ? &vis[0] : nullptr }, { &rt[1], farLocal ? &vis[1] : nullptr });
							const auto& shader = useReduction ? (local ? reducedAo : reduced) : (local ? directAo : direct);
							Run(shader, size, size, { &interval, &rt[src], &probe, c == 0 ? &coarseDepth : &probe, local ? &localAo : nullptr, farLocal ? &vis[src] : nullptr },
								{ &rt[dst], nullptr, local ? &vis[dst] : nullptr });
						}
						const auto merged = Read<Half4>(rt[0]);
						for (unsigned y = 0; y < 4; ++y)
							for (unsigned x = 0; x < 4; ++x)
								for (unsigned j = 0; j < 4; ++j)
									Check(std::abs(XMConvertHalfToFloat(merged[y * dim + x][j]) - expected[j]) < .003f, "merged transport");
						Run(resolve, 8, 8, { &rt[0], &probe, &depth, &n, nullptr, nullptr, nullptr, &vis[0] }, { &ao, &sh, &co });
						Run(decode, 8, 8, { &sh, &co, &n }, { &decoded });
						for (auto a : Read<unsigned char>(ao))
							Check(std::abs(a / 255.f - occlusion) < .005f, "merged screen-only AO");
						for (auto pixel : Read<Vec4>(decoded))
							for (unsigned j = 0; j < 3; ++j)
								Check(std::abs(pixel[j] - expected[j]) < .005f, "resolved proxy or sky color");
					};
					for (unsigned nearCount : { 1u, 2u, 3u }) {
						cb.nearCount = nearCount;
						chain(sky, clear, clear, { 0, 0, 4, 1 }, 0, probe);
						chain(sphere, clear, clear, { .5f, 0, 0, 0 }, 0, probe);
						chain(hill, clear, clear, { 0, 1, 0, 0 }, 0, probe);
						chain(black, clear, clear, {}, 0, probe);
						chain(sky, screen, clear, { 0, 1, 0, 0 }, 1, probe);
						chain(sphere, partial, clear, { .25f, .5f, 0, 0 }, .5f, probe);
						chain(sky, exit, clear, { .5f, 0, 0, 0 }, 0, probe);
						chain(sky, exit, clear, { .5f, 0, 0, 0 }, 0, skyProbe);
						if (cb.nearCount > 1) {
							chain(sky, exit, screen, { .5f, 0, 0, 0 }, 1, probe);
							const float relative = (10000 - .9f * 9990) / (10000 - .95f * 9990) - 1;
							chain(sky, exit, screen, { .5f, 0, 0, 0 }, std::exp(-relative * 1.5f), farProbe);
						}
					}
				}
			}
			SetReferenceFrame();
			std::puts("World, screen and continuation rays passed both merge layouts and final resolve");
		}

		void PhysicalProxyEnergy()
		{
			// One terrain sample, two upward sphere normals and a sideways emitter.
			const char* source = R"(
#define main TraceEntry
#include "RadianceCascadesGI/TraceCascade.cs.hlsl"
#undef main
[numthreads(8,8,1)] void main(uint2 p : SV_DispatchThreadID) {
	if (p.y || p.x >= 5) return;
	if (p.x == 4) {
		// Trace clamps SH before the ambient multiplier. Exercise negative fill directly.
		float3 fill = SharedData::GetAmbient(float3(0, 0, 1));
		OutCascadeAtlas[p] = float4(PhysicalProxyRadiance(float3(.5, .5, .5), .75, 1, float3(10, 10, 10), fill), 0);
		return;
	}
	float3 origin = float3(p.x * 1000, 0, 500);
	float3 dir = float3(0, 0, -1);
	if (p.x == 3) {
		origin = float3(2900, 0, 400);
		dir = float3(1, 0, 0);
	}
	rc_half3 light;
	rc_half trans;
	TraceWorldFieldInterval(origin, dir, 0, 300, 8, 0.5, light, trans);
	OutCascadeAtlas[p] = float4(light, trans);
})";
			SetReferenceFrame();
			cb = {};
			cb.useProxy = 1;
			cb.primitives = 3;
			cb.terrain[0] = cb.terrain[1] = -64;
			cb.terrain[2] = cb.terrain[3] = 1.f / 128;
			cb.heights[1] = 600;
			const float reflectance[] = { .5f, .25f, 1.25f, .5f };
			std::vector<Proxy> spheres;
			for (unsigned i = 1; i < 4; ++i) {
				float a = reflectance[i];
				spheres.push_back({ { i * 1000.f, 0, 400, 20 }, { a, a, a, i == 3 ? .75f : 0.f } });
			}
			auto bounds = Structured(spheres);
			auto terrain = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, .5f);
			auto albedo = Solid(1, 1, rgba, Half(.5f, .5f, .5f, 1));
			ID3D11ShaderResourceView* resources[] = { terrain.srv.Get(), albedo.srv.Get(), bounds.srv.Get() };
			context->CSSetShaderResources(25, 3, resources);
			auto output = Texture(5, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			std::array<Vec4, 256> shared{};
			shared[38][0] = shared[39][0] = shared[40][0] = 3.5449077f;
			for (bool linear : { false, true }) {
				const auto shader = CompileSource(((linear ? std::string{} : std::string("#undef ENABLE_LL\n#undef ENABLE_ACESCG\n")) + source).c_str());
				for (float sun : { 0.f, 1.f, 10.f, 102.5f, 1000.f }) {
					shared[26] = { sun, sun, sun, 0 };
					const float sunLinear = linear ? sun : std::pow(sun, 1.6f);
					for (bool horizon : { false, true }) {
						shared[25] = horizon ? Vec4{ -1, 0, 0, 0 } : Vec4{ 0, 0, 1, 0 };
						for (unsigned flags : { 0u, 1u, 2u, 3u }) {
							cb.physical = flags;
							const bool physical = (flags & 2) != 0;
							for (float weight : { 0.f, .15f, 1.f, 2.f }) {
								cb.proxy = weight;
								cb.strength = weight == .15f ? 1.5f : .75f;
								auto run = [&](float exposure) {
									shared[42] = { exposure, 1 / exposure, exposure, 1 };
									Constants(5, shared);
									Run(shader, 5, 1, {}, { &output });
									return Read<Vec4>(output);
								};
								if (physical) {
									const float savedAmbient = shared[38][0];
									for (float ambient : { 0.f, -savedAmbient }) {
										shared[38][0] = shared[39][0] = shared[40][0] = ambient;
										const auto values = run(1);
										for (unsigned i = 0; i < 5; ++i) {
											const float emitted = reflectance[3] * .75f;
											for (unsigned c = 0; c < 3; ++c) {
												const float v = values[i][c];
												Check(std::isfinite(v) && v >= 0, "invalid radiance without ambient");
												Check(i >= 3 ? std::abs(v - emitted * weight * cb.strength) < .002f : v == 0, "nonpositive ambient changed proxy energy");
											}
										}
									}
									shared[38][0] = shared[39][0] = shared[40][0] = savedAmbient;
								}
								const auto values = run(1);
								Check(run(.03125f) == values, "proxy energy depends on exposure");
								for (unsigned i = 0; i < 4; ++i) {
									Check(values[i][3] == 0, "proxy light changed opacity");
									float cosine = (i == 3) == horizon ? 1.f : 0.f;
									if (!i && !physical && horizon)
										cosine = .3f;
									float direct = cosine * sunLinear / 3.14159265f;
									if (physical)
										direct *= .5f / (.5f + direct);
									const float a = reflectance[i];
									const float emission = i == 3 ? a * .75f : 0.f;
									float expected = ((physical ? std::min(a, 1.f) : a) * (.5f + direct) + emission) * weight * cb.strength;
									if (expected > 8)
										expected = 8 + 2 * std::log2(expected / 8);
									for (unsigned c = 0; c < 3; ++c) {
										float v = values[i][c];
										Check(std::isfinite(v) && v >= 0 && (weight > 0 || v == 0), "invalid proxy radiance");
										Check(std::abs(v - expected) < .004f * std::max(1.f, expected), "directional bounce or emission changed");
										if (physical)
											Check(v <= (1 + emission) * weight * cb.strength + .002f, "physical proxy exceeded ambient budget");
									}
								}
							}
						}
					}
				}
			}
			SetReferenceFrame();
			std::puts("Physical and legacy proxy energy, emission and exposure passed");
		}

		void NRCBlockedTransport()
		{
			SetReferenceFrame();
			cb = {};
			cb.useProxy = 1;
			cb.Size(8, 8);
			cb.atlas[2] = cb.atlas[3] = .25f;
			auto depth = Solid(8, 8, DXGI_FORMAT_R32_FLOAT, .9f);
			auto n = Solid(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 0xffe08080u);
			auto probe = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, .9f);
			auto motion = Solid(8, 8, DXGI_FORMAT_R32G32_FLOAT, Vec2{});
			auto cache = Solid(8, 8, rgba, Half(60000, 60000, 60000, 1));
			auto visible = Solid(4, 4, DXGI_FORMAT_R8_UNORM, static_cast<unsigned char>(255));
			auto ao = Texture(8, 8, DXGI_FORMAT_R8_UNORM);
			auto sh = Texture(8, 8, rgba), spec = Texture(8, 8, rgba);
			auto co = Texture(8, 8, DXGI_FORMAT_R16G16_FLOAT);
			auto state = Texture(8, 8, DXGI_FORMAT_R32_UINT);
			auto output = Texture(8, 8, DXGI_FORMAT_R32G32B32A32_FLOAT);
			const auto decoder = Decode();
			const auto shader = Compile(L"ResolveGI", { "RCGI_SEPARATE_AO" });
			cb.glossy = cb.writeHistory = 1;
			auto blocked = Solid(4, 4, rgba, Half(0, 0, 0, 0));
			auto open = Solid(4, 4, rgba, Half(0, 0, 0, 1));
			Run(shader, 8, 8, { &blocked, &probe, &depth, &n, nullptr, nullptr, nullptr, &visible }, { &ao, &sh, &co, &spec, &state });
			cb.writeHistory = 0;
			cb.nrcStrength = 1;
			for (const auto* atlas : { &blocked, &open }) {
				Run(shader, 8, 8, { atlas, &probe, &depth, &n, &cache, &motion, &state, &visible }, { &ao, &sh, &co, &spec });
				Run(decoder, 8, 8, { &sh, &co, &n }, { &output });
				for (auto a : Read<unsigned char>(ao))
					Check(!a, "proxy-only NRC ray changed local AO");
				for (auto v : Read<Half4>(spec))
					Check(!v[3], "world blocker darkened glossy visibility");
				for (auto v : Read<Vec4>(output))
					Check(std::abs(v[3] - (atlas == &blocked ? 0.f : .35f * .35f)) < .002f, "NRC transport gate");
			}
		}

		void Prepare()
		{
			auto shader = Compile(L"PrepareRadiance");
			constexpr unsigned w = 65, h = 35, mw = (w + 1) / 2, mh = (h + 1) / 2;
			cb = {};
			cb.Size(w, h);
			cb.backend = 1;
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[42] = { 1, 1, 1, 1 };
			Constants(5, shared);

			auto scene = Solid(w, h, rgba, Half(0.25f, 0.5f, 0.125f, 1));
			auto depth = Solid(w, h, DXGI_FORMAT_R32_FLOAT, 0.9f);
			auto il = Solid(w, h, rgba, Half(0.5f, 0, 0, 0));
			auto chroma = Solid(w, h, DXGI_FORMAT_R16G16_FLOAT, 0u);
			auto motion = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{});
			auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			auto albedo = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff808080u);
			auto copy = Texture(w, h, DXGI_FORMAT_R32_FLOAT);
			std::array<Image, 5> mips;
			for (unsigned i = 0; i < 5; ++i)
				mips[i] = Texture(mw >> i, mh >> i, DXGI_FORMAT_R11G11B10_FLOAT);

			auto pass = [&](const Image& color, const Image& z, const Image* old) {
				Run(shader, mw, mh, { &color, &z, &il, &chroma, old, &motion, &normals, &albedo },
					{ &mips[0], &mips[1], &mips[2], &mips[3], &mips[4], cb.backend ? &copy : nullptr }, 16);
				return Read<unsigned>(mips[0]);
			};
			auto single = pass(scene, depth, nullptr);
			Check(single[0] != 0 && std::ranges::all_of(single, [&](unsigned v) { return v == single.front(); }), "half-resolution edge coverage");
			Check(Read<float>(copy) == std::vector<float>(w * h, 0.9f), "native depth export");
			for (auto& mip : mips)
				for (auto value : Read<unsigned>(mip))
					Check(value == single[0], "radiance pyramid energy");
			cb.backend = 0;
			shared[42] = { 4, 0.25f, 1, 1 };
			Constants(5, shared);
			auto exposed = Solid(w, h, rgba, Half(1, 2, 0.5f, 1));
			Check(pass(exposed, depth, nullptr) == single, "pre-exposure changed radiance");
			auto sky = Solid(w, h, DXGI_FORMAT_R32_FLOAT, 1.f);
			Check(pass(exposed, sky, nullptr) == std::vector<unsigned>(mw * mh, 0), "sky emitted screen-space bounce");
			cb.bounce = 0.5f;
			const unsigned valid = (20u << 26) | XMConvertFloatToHalf(50.f);
			auto state = Solid(w, h, DXGI_FORMAT_R32_UINT, valid);
			auto bounce = pass(exposed, depth, &state);
			Check(bounce[0] > single[0], "second bounce missing");
			auto wrong = Solid(w, h, DXGI_FORMAT_R32_UINT, valid | (31u << 16) | (16u << 21));
			Check(pass(exposed, depth, &wrong) == single, "second bounce crossed a corner");
			auto disoccluded = Solid(w, h, DXGI_FORMAT_R32_UINT, (20u << 26) | XMConvertFloatToHalf(200.f));
			Check(pass(exposed, depth, &disoccluded) == single, "second bounce crossed a depth edge");
			std::puts("Odd-size radiance mips, depth export, pre-exposure, sky rejection and optional feedback passed");
		}

		void Terminal()
		{
			// The Lumina preset loads Skylighting and Dynamic Cubemaps with Physical Sky off.
			auto shader = Compile(L"TraceCascade", { "SKYLIGHTING", "DYNAMIC_CUBEMAPS" });
			constexpr unsigned w = 70, h = 65;
			cb = {};
			cb.level = 3;
			cb.Size(w, h);
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[38][0] = shared[39][0] = shared[40][0] = 3.5449077f;
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			std::vector<float> pixels(w * h, 0.9f);
			pixels[32 * w + w - 1] = 1;
			pixels[(h - 1) * w + 32] = 0;
			auto depth = Input(w, h, DXGI_FORMAT_R32_FLOAT, pixels);
			auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			auto atlas = Texture(cb.w * cb.angular, cb.h * cb.angular, rgba);
			auto probes = Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT);
			for (int mode = 0; mode < 3; ++mode) {
				shared[35][3] = float(mode == 1);
				shared[36][2] = float(mode == 2);
				Constants(5, shared);
				for (float strength : { 0.f, 0.5f, 1.f }) {
					cb.strength = strength;
					Run(shader, cb.w * cb.angular, cb.h * cb.angular, { &depth, &normals }, { &atlas, &probes });
					auto lighting = Read<Half4>(atlas);
					Check(Read<float>(probes) == std::vector<float>({ 0.9f, 1, 0, 0.9f }), "terminal probe depth");
					float brightest = 0;
					for (unsigned y = 0; y < cb.h * cb.angular; ++y)
						for (unsigned x = 0; x < cb.w * cb.angular; ++x) {
							const auto& p = lighting[y * cb.w * cb.angular + x];
							Check(p[3] == XMConvertFloatToHalf(1), "environment changed transmittance");
							if ((x % 2) != (y % 2))
								Check(p[0] == 0 && p[1] == 0 && p[2] == 0, "sky or hands emitted light");
							brightest = std::max(brightest, XMConvertHalfToFloat(p[0]));
						}
					const auto target = strength * (mode ? cb.interior : cb.sky);
					if (std::abs(brightest - target) >= 0.001f)
						std::fprintf(stderr, "mode %d strength %g terminal %g, expected %g\n", mode, strength, brightest, target);
					Check(std::abs(brightest - target) < 0.001f, "terminal GI strength");
				}
			}
			std::puts("Terminal strength, transmittance and sky masking passed outdoors, indoors and with hidden sky");
			// Sweep the Clear -> Thunderstorm sky weights. Changing the sky must leave
			// every interior texel alone, even if the engine still has a previous weather.
			cb.interior = 0.26f;
			for (int mode = 0; mode < 3; ++mode) {
				shared[35][3] = float(mode == 1);
				shared[36][2] = float(mode == 2);
				Constants(5, shared);
				std::vector<Half4> room;
				float previous = 1;
				for (unsigned i = 0; i <= 10; ++i) {
					cb.strength = mode ? 1.05f : 1.f - i * 0.01f;
					cb.sky = 0.15f - i * 0.005f;
					Run(shader, cb.w * cb.angular, cb.h * cb.angular, { &depth, &normals }, { &atlas, &probes });
					const auto light = Read<Half4>(atlas);
					float peak = 0;
					for (const auto& p : light)
						peak = std::max(peak, XMConvertHalfToFloat(p[0]));
					if (mode) {
						if (!i)
							room = light;
						Check(light == room, "exterior sky leaked into an interior");
					} else {
						Check(peak < previous, "clear-to-storm lighting reversal");
						previous = peak;
					}
					Check(std::abs(peak - cb.strength * (mode ? cb.interior : cb.sky)) < 0.001f, "weather radiance");
				}
			}
			std::puts("Clear-to-storm radiance passed, with identical sealed and hidden-sky texels at every weight");
		}

		// Warm both paths. Alternate their order and measure the median GPU
		// duration of each batch without including CPU readbacks.
		template <class F>
		std::array<double, 2> ComparePasses(F execute)
		{
			auto query = [&](D3D11_QUERY kind) {
				ComPtr<ID3D11Query> result;
				D3D11_QUERY_DESC desc{ kind, 0 };
				Require(device->CreateQuery(&desc, &result));
				return result;
			};
			auto clock = query(D3D11_QUERY_TIMESTAMP_DISJOINT);
			auto begin = query(D3D11_QUERY_TIMESTAMP);
			auto end = query(D3D11_QUERY_TIMESTAMP);
			auto waitFor = [&](ID3D11Query* q, auto& result) {
				HRESULT hr;
				do {
					hr = context->GetData(q, &result, sizeof(result), 0);
				} while (hr == S_FALSE);
				Require(hr);
			};
			for (unsigned k = 0; k < 96; ++k)
				execute(k % 2 == 1);
			std::array<double, 11> timings[2]{};
			for (unsigned i = 0; i < timings[0].size(); ++i)
				for (unsigned j = 0; j < 2; ++j) {
					const unsigned mode = (i + j) & 1u;
					constexpr unsigned batch = 24;
					context->Begin(clock.Get());
					context->End(begin.Get());
					for (unsigned n = 0; n < batch; ++n)
						execute(mode != 0);
					context->End(end.Get());
					context->End(clock.Get());
					D3D11_QUERY_DATA_TIMESTAMP_DISJOINT info{};
					UINT64 start{}, stop{};
					waitFor(clock.Get(), info);
					waitFor(begin.Get(), start);
					waitFor(end.Get(), stop);
					Check(!info.Disjoint && info.Frequency && stop > start, "invalid GPU timestamps");
					timings[mode][i] = double(stop - start) * 1000 / double(info.Frequency) / batch;
				}
			for (auto& samples : timings)
				std::sort(samples.begin(), samples.end());

			return { timings[0][5], timings[1][5] };
		}

		template <class T>
		Image Volume(unsigned w, unsigned h, unsigned d, DXGI_FORMAT format, const std::vector<T>& input)
		{
			Check(input.size() == w * h * d, "volume size");
			Image out;
			ComPtr<ID3D11Texture3D> tex;
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = w;
			desc.Height = h;
			desc.Depth = d;
			desc.MipLevels = 1;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.Format = format;
			D3D11_SUBRESOURCE_DATA initial{ input.data(), w * unsigned(sizeof(T)), w * h * unsigned(sizeof(T)) };
			Require(device->CreateTexture3D(&desc, &initial, &tex));
			Require(device->CreateShaderResourceView(tex.Get(), nullptr, &out.srv));
			return out;
		}
		void ProxyGridCoverage()
		{
			SetReferenceFrame();
			const char* source = R"(
#define main OtherTraceEntry
#include "RadianceCascadesGI/TraceCascade.cs.hlsl"
#undef main
[numthreads(1,1,1)] void main() {
	rc_half3 light;
	rc_half trans;
	TraceWorldFieldInterval(float3(2048,2048,500), float3(0,0,-1), 0, 900, 8, 0.5, light, trans);
	OutCascadeAtlas[uint2(0,0)] = float4(light, trans);
})";
			const auto scalar = CompileSource((std::string("#define RCGI_SCALAR_GRID 1\n") + source).c_str());
			const auto batched = CompileSource(source);
			auto output = Texture(1, 1, rgba);
			cb = {};
			cb.level = cb.nearCount;
			cb.useProxy = 1;
			using Grid = RCGI::ProxyGrid;
			std::vector<Proxy> scene(Grid::kCapacity, { { 3000, 2048, 300, 64 }, { 0, 1, 0, 1 } });
			scene[0] = { { 2048, 2048, 300, 48 }, { 0, 1, 0, 1 } };
			scene[1] = { { 2048, 2048, 400, 16 }, { 1, 0, 0, 1 } };
			scene[2] = { { 2048, 2048, 400, 16 }, { 0, 0, 1, 1 } };
			for (bool overflow : { false, true }) {
				// The small closest sphere loses the projected-area ranking in a full tile.
				if (overflow)
					scene.push_back({ { 2048, 2048, 490, 1 }, { 1, 1, 1, 1 } });
				cb.primitives = unsigned(scene.size());
				Grid grid;
				grid.Build(std::span<const Proxy>(scene), 0, 0);
				auto nearest = [&](const auto& index, unsigned count) {
					float best = 901;
					unsigned hit = UINT32_MAX;
					for (unsigned i = 0; i < count; ++i) {
						const auto& s = scene[index(i)].centerRadius;
						const float x = s.x - 2048, y = s.y - 2048;
						const float disc = s.w * s.w - x * x - y * y;
						if (disc < 0)
							continue;
						const float t = 500 - s.z - std::sqrt(disc);
						if (t > 0 && t < best) {
							best = t;
							hit = index(i);
						}
					}
					return hit;
				};
				const unsigned start = Grid::kHeader + (16 * 32 + 16) * Grid::kStride;
				const auto ranked = nearest([&](unsigned i) { return grid.words[start + 1 + i]; }, grid.words[start]);
				const auto exhaustive = nearest([](unsigned i) { return i; }, cb.primitives);
				Check(ranked == 1 && exhaustive == (overflow ? Grid::kCapacity : ranked), "unexpected proxy ranking loss");
				auto indices = Structured(grid.words), masks = Structured(grid.BuildMasks(std::span<const Proxy>(scene)));
				auto bounds = Structured(scene);
				context->CSSetShaderResources(27, 1, bounds.srv.GetAddressOf());
				for (unsigned mode : { 0u, 1u, 2u }) {
					cb.grid = mode == 2 ? 2 : 1;
					Run(mode ? batched : scalar, 1, 1, { nullptr, nullptr, nullptr, nullptr, &indices, &masks }, { &output }, 1);
					Check(Read<Half4>(output)[0] == Half(1, 0, 0, 0), "ranked traversal lost nearest hit or tie order");
				}
			}
		}

		void GridListLengths()
		{
			// Every possible list length. Only the last populated entry can hit.
			// A closer sphere behind each list would turn an overread into a red hit.
			auto shader = CompileSource(R"(
#define main OtherTraceEntry
#include "RadianceCascadesGI/TraceCascade.cs.hlsl"
#undef main
[numthreads(8,8,1)] void main(uint2 p:SV_DispatchThreadID) {
    if (p.x > 48u || p.y != 0u) return;
    float2 xy = (float2(p.x % 7u,p.x / 7u) + 0.5) * 4096.0;
    rc_half3 light;
    rc_half trans;
    TraceWorldFieldInterval(float3(xy,500),float3(0,0,-1),10,900,8,0.5,light,trans);
    OutCascadeAtlas[p]=float4(light,trans);
})");
			using Grid = RCGI::ProxyGrid;
			std::vector<unsigned> entries(Grid::kWords, 0);
			std::vector<Proxy> spheres{ { { -5000, -5000, -5000, 1 }, { 1, 0, 0, 1 } } };
			static_assert(Grid::kCapacity == 48);
			for (unsigned count = 0; count <= Grid::kCapacity; ++count) {
				const unsigned start = Grid::kHeader + (count / 7 * 32 + count % 7) * Grid::kStride;
				entries[start] = count;
				float x = (count % 7 + .5f) * 4096.f, y = (count / 7 + .5f) * 4096.f;
				if (count) {
					entries[start + count] = unsigned(spheres.size());
					spheres.push_back({ { x, y, 200, 20 }, { 0, 1, 0, 1 } });
				}
				for (unsigned i = count; i < Grid::kCapacity; ++i)
					entries[start + 1 + i] = unsigned(spheres.size());
				spheres.push_back({ { x, y, 400, 20 }, { 1, 0, 0, 1 } });
			}
			Grid built;
			built.words = entries;
			const auto masks = Structured(built.BuildMasks(std::span<const Proxy>(spheres)));
			const auto grid = Structured(entries), bounds = Structured(spheres);
			cb = {};
			cb.grid = cb.useProxy = 1;
			cb.level = 2;
			cb.primitives = unsigned(spheres.size());
			context->CSSetShaderResources(27, 1, bounds.srv.GetAddressOf());
			auto output = Texture(49, 1, rgba);
			for (unsigned mode : { 1u, 2u }) {
				cb.grid = mode;
				Run(shader, 49, 1, { nullptr, nullptr, nullptr, nullptr, &grid, mode == 2u ? &masks : nullptr }, { &output });
				const auto samples = Read<Half4>(output);
				Check(samples[0] == Half(0, 0, 0, 1), "empty proxy tile");
				for (unsigned i = 1; i < samples.size(); ++i)
					Check(samples[i][0] == 0 && samples[i][1] != 0 && samples[i][3] == 0, "missing last proxy or hit beyond end of grid list");
			}
		}

		void ExteriorTrace(bool benchmark, bool reverse, unsigned proxyCount, bool partialSky)
		{
			const unsigned w = benchmark ? 2560 : 393, h = benchmark ? 1440 : 215;

			cb = {};
			cb.spacing = 4;
			cb.steps = 10;
			cb.useProxy = 1;
			cb.grid = 1;
			cb.primitives = proxyCount;
			cb.skylighting = 1;

			cb.atlas[0] = w;
			cb.atlas[1] = h;
			cb.atlas[2] = 1.f / w;
			cb.atlas[3] = 1.f / h;
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[25] = { .5f, .4f, .75f, 0 };
			shared[26] = { 2, 1, .5f, 0 };
			shared[38][0] = shared[39][0] = shared[40][0] = 1.5449077f;
			shared[42] = { 1, 1, 1, 1 };
			Constants(5, shared);
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			const float a = reverse ? -10.f / 9990.f : 10000.f / 9990.f, b = reverse ? 100000.f / 9990.f : -100000.f / 9990.f;
			// A translated camera looking along +Y, with Z up. Exercise signed tile coordinates.
			const float ox = 43274.f, oy = -17401.f, oz = -1517.f;
			std::array<Vec4, 45> frame{};
			frame[0][0] = frame[1][2] = frame[2][1] = frame[3][3] = 1;
			frame[4][0] = frame[7][2] = 1;
			frame[5][1] = float(w) / h;
			frame[6][2] = a;
			frame[6][3] = b;
			frame[28][0] = frame[29][2] = frame[30][1] = frame[31][3] = 1;
			frame[32][0] = frame[33][3] = 1;
			frame[34][1] = float(h) / w;
			frame[35] = { 0, 0, 1 / b, -a / b };
			frame[40] = { ox, oy, oz, 0 };
			Constants(12, frame);
			std::vector<float> depthTex(w * h);
			std::mt19937 gen(411);
			auto rnd = [&]() { return float(gen() & 65535) / 65535.f; };
			auto ground = [](float x, float y) { return 135.f * std::sin(x / 1279.f) * std::sin(y / 1495.f) + 52.f * std::cos(y / 400.f); };
			for (unsigned y = 0; y < h; ++y)
				for (unsigned x = 0; x < w; ++x) {
					float u = (x + .5f) / w, v = (y + .5f) / h;
					float z = 540 + 880 * std::abs(std::sin(u * 12.f)) + 234 * std::cos(v * 18.f);
					if (v > .5f)
						z = std::min(z, 250.f / (v - .5f));
					const bool empty = partialSky && (v < .3f + .1f * std::sin(u * 15.f));
					depthTex[y * w + x] = empty ? (reverse ? 0.f : 1.f) : a + b / z;
				}
			auto depth = Input(w, h, DXGI_FORMAT_R32_FLOAT, depthTex);
			auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			std::vector<Proxy> proxies;
			const float extent = proxyCount == 4096 ? 65536.f : 16384.f;
			Check(proxyCount >= 4, "too few proxies for the tie-order test");
			for (unsigned i = 0; i < proxyCount; ++i) {
				const float x = (rnd() - .5f) * extent, y = (rnd() - .5f) * extent, r = 35 + 280 * rnd();
				proxies.push_back({ { ox + x, oy + y, oz + ground(x, y) + r * .65f - 140.f, r }, { rnd(), rnd(), rnd(), float(i % 37 == 0) } });
			}
			// Coincident red and blue emitters make any change to equal-hit ordering visible.
			proxies[0] = { { ox - 300, oy + 1440, oz + 244, 197 }, { 1, 0, 0, .11f } };
			proxies[1] = { { ox + 310, oy + 570, oz + 124, 153 }, { 0, 1, 0, .23f } };
			proxies[2] = proxies[0];
			proxies[2].albedoEmissive = { 0, 0, 1, .11f };
			proxies[3] = { { ox - 400, oy + 1600, oz + 232, 100 }, { 0, 1, 1, 1 } };
			RCGI::ProxyGrid grid;
			grid.Build(std::span<const Proxy>(proxies), ox, oy);
			constexpr unsigned centerTile = RCGI::ProxyGrid::kHeader + (16 * 32 + 16) * RCGI::ProxyGrid::kStride;
			std::printf("%u proxies, %u overflow tiles, center candidates %u\n", proxyCount, grid.overflowTiles, grid.words[centerTile]);
			auto indices = Structured(grid.words);
			auto masks = Structured(grid.BuildMasks(std::span<const Proxy>(proxies)));
			auto bounds = Structured(proxies);
			constexpr unsigned tdim = 512;
			cb.terrain[0] = ox - 8192;
			cb.terrain[1] = oy - 8192;
			cb.terrain[2] = cb.terrain[3] = 1.f / 16384.f;
			cb.heights[0] = oz - 700;
			cb.heights[1] = oz + 300;
			std::vector<float> zmap(tdim * tdim);
			for (unsigned y = 0; y < tdim; ++y)
				for (unsigned x = 0; x < tdim; ++x)
					zmap[y * tdim + x] = .59f + ground(float(x * 32) - 8192, float(y * 32) - 8192) * .001f;
			auto ztex = Input(tdim, tdim, DXGI_FORMAT_R32_FLOAT, zmap);
			auto albedo = Solid(tdim, tdim, rgba, Half(.64f, .28f, .14f, 1));
			// Near cascades use a closest-depth pyramid starting at quarter resolution.
			std::array<std::vector<std::array<float, 2>>, 2> mip;
			std::array<D3D11_SUBRESOURCE_DATA, 2> levels{};
			for (unsigned i = 0; i < 2; ++i) {
				const unsigned scale = 4u << i;
				const unsigned columns = w / scale, rows = h / scale;
				mip[i].resize(columns * rows);
				for (unsigned y = 0; y < rows; ++y) {
					for (unsigned x = 0; x < columns; ++x) {
						float closest = reverse ? 0.f : 1.f;
						for (unsigned iy = 0; iy < scale; ++iy) {
							for (unsigned ix = 0; ix < scale; ++ix) {
								const float z = depthTex[w * (y * scale + iy) + x * scale + ix];
								closest = reverse ? std::max(z, closest) : std::min(z, closest);
							}
						}
						mip[i][y * columns + x] = { closest, closest };
					}
				}
				levels[i] = { mip[i].data(), columns * 8u, 0 };
			}
			Image hiz;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = cb.hiz[0] = w / 4;
			desc.Height = cb.hiz[1] = h / 4;
			desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.MipLevels = 2;
			desc.Format = DXGI_FORMAT_R32G32_FLOAT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			Require(device->CreateTexture2D(&desc, levels.data(), &hiz.texture));
			Require(device->CreateShaderResourceView(hiz.texture.Get(), nullptr, &hiz.srv));
			cb.hiz[2] = 4;
			auto radiance = Solid(w / 2, h / 2, rgba, Half(.321f, .87f, .154f, 1));

			ID3D11ShaderResourceView* resources[] = { ztex.srv.Get(), albedo.srv.Get(), bounds.srv.Get() };
			context->CSSetShaderResources(25, 3, resources);
			const auto skylight = Volume<Half4>(256, 256, 128, rgba, std::vector<Half4>(256 * 256 * 128, Half(1.25f, .13f, .09f, .24f)));

			// Both shaders see the same ranked lists, terrain and sample phases.
			const Shader prepare = reverse ? Compile(L"PrepareProbes", { "REVERSE_Z" }) : Compile(L"PrepareProbes");
			auto trace = [&](bool ao, const char* option = nullptr) {
				std::vector<const char*> defs{ "SKYLIGHTING", "DYNAMIC_CUBEMAPS" };
				if (reverse)
					defs.push_back("REVERSE_Z");
				if (ao)
					defs.push_back("RCGI_SEPARATE_AO");
				if (option)
					defs.push_back(option);
				return Compile(L"TraceCascade", defs);
			};
			const Shader scalar[] = { trace(false, "RCGI_SCALAR_GRID"), trace(true, "RCGI_SCALAR_GRID") };
			const Shader batched[] = { trace(false), trace(true) };
			const Shader cached[] = { trace(false, "RCGI_CACHED_ORIGIN"), trace(true, "RCGI_CACHED_ORIGIN") };
			unsigned pixels = 0;
			unsigned red = 0, blue = 0;
			for (unsigned level : { 0u, 1u, 2u, 3u }) {
				cb.level = level;
				cb.Size(w, h);
				const unsigned aw = cb.w * cb.angular, ah = cb.h * cb.angular;
				auto atlas = Texture(aw, ah, rgba), probes = Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT);
				auto origins = Texture(cb.w, cb.h, DXGI_FORMAT_R32G32B32A32_FLOAT);
				const bool local = level < cb.nearCount;
				auto visibility = local ? Texture(aw, ah, DXGI_FORMAT_R8_UNORM) : Image{};
				auto run = [&](bool grouped, bool reuse = false, bool tiled = false) {
					const bool separate = local && cb.useProxy;
					const Image* ao = separate ? &visibility : nullptr;
					cb.traceProbeTiles = tiled;
					cb.grid = grouped ? 2u : 1u;
					if (reuse) {
						Run(prepare, cb.w, cb.h, { &depth, &normals }, { &origins, &probes });
						const unsigned groupsX = tiled ? cb.angular * cb.angular : (aw + 7) / 8;
						const unsigned groupsY = tiled ? (cb.w + 7) / 8 : (ah + 7) / 8;
						const unsigned groupsZ = tiled ? (cb.h + 7) / 8 : 1;
						Run(cached[separate], groupsX * 8, groupsY * 8, { &depth, &normals, &hiz, &radiance, &indices, &masks, &origins, nullptr, &skylight },
							{ &atlas, nullptr, ao }, 8, groupsZ);
						return;
					}
					Run(grouped ? batched[separate] : scalar[separate], aw, ah, { &depth, &normals, &hiz, &radiance, &indices, grouped ? &masks : nullptr, nullptr, nullptr, &skylight }, { &atlas, &probes, ao });
				};
				for (unsigned k = 0; k < (benchmark ? 1u : 4u); ++k) {
					cb.hiz[3] = k * 47 + 23;
					run(false);
					const auto expected = Read<Half4>(atlas);
					const auto expectedAo = local ? Read<unsigned char>(visibility) : std::vector<unsigned char>{};
					if (level >= cb.nearCount) {
						for (const auto& v : expected) {
							red += v[0] > 0 && v[1] == 0 && v[2] == 0;
							blue += v[0] == 0 && v[1] == 0 && v[2] > 0;
						}
					}
					const auto probeValues = Read<float>(probes);
					const auto blocked = std::count_if(expected.begin(), expected.end(), [](const Half4& p) { return p[3] == 0; });
					Check(blocked > 0 && static_cast<size_t>(blocked) < expected.size(), "missing occlusion or open rays in exterior trace");
					run(true);
					Check(Read<Half4>(atlas) == expected, "batched trace changed radiance or visibility");
					Check(!local || Read<unsigned char>(visibility) == expectedAo, "batched changed screen visibility");
					Check(Read<float>(probes) == probeValues, "batched trace changed probe depth");
					run(true, true);
					Check(Read<Half4>(atlas) == expected, "reused origins changed radiance or visibility");
					Check(!local || Read<unsigned char>(visibility) == expectedAo, "reused origins changed screen visibility");
					Check(Read<float>(probes) == probeValues, "reused origins changed probe depth");
					const float untouched[4]{ -1.0f, -1.0f, -1.0f, -1.0f };
					context->ClearUnorderedAccessViewFloat(atlas.uav.Get(), untouched);
					run(true, true, true);
					Check(Read<Half4>(atlas) == expected, "tiled trace changed radiance or visibility");
					Check(!local || Read<unsigned char>(visibility) == expectedAo, "tiled changed screen visibility");
					if (local) {
						cb.useProxy = 0;
						run(false);
						const auto screenOnly = Read<Half4>(atlas);
						for (size_t p = 0; p < screenOnly.size(); ++p)
							Check(std::abs(expectedAo[p] / 255.f - XMConvertHalfToFloat(screenOnly[p][3])) < .0026f, "continuation changed screen visibility");
						run(true, true, true);
						Check(Read<Half4>(atlas) == screenOnly, "proxy-disabled tiled origin parity");
						cb.useProxy = 1;
					}
					pixels += aw * ah;
				}
				if (benchmark) {
					// Both paths advance the same jitter sequence for every measured batch.
					std::array<unsigned, 2> frameIndex{};
					const auto timings = ComparePasses([&](bool grouped) {
						cb.hiz[3] = frameIndex[grouped]++;
						run(true, grouped, grouped && level < cb.nearCount);
					});
					std::printf("2560x1440 %u proxies C%u, median GPU ms, 11 batches of 24 frames. Per ray %.4f, per probe %.4f (%.1f%% change)\n",
						proxyCount, level, timings[0], timings[1], 100. * (timings[1] / timings[0] - 1.));
				}
			}
			Check(red > 0 && blue == 0, "coincident proxy test did not retain first candidate");
			std::printf("%u exterior rays and probe depths identical, %u proxies, reverse Z %d\n", pixels, proxyCount, reverse);
			ID3D11ShaderResourceView* empty[3]{};
			context->CSSetShaderResources(25, 3, empty);
		}

		void Benchmark()
		{
			const auto capture = Compile(L"CaptureInterior");
			const auto environment = Compile(L"InteriorEnvironment", { "DYNAMIC_CUBEMAPS" });
			const auto compact = Compile(L"MergeInterior");
			const auto trace = Compile(L"TraceCascade", { "SKYLIGHTING", "DYNAMIC_CUBEMAPS" });
			const auto reduce = Compile(L"ReduceCascade");
			const auto merge = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT" });
			const auto empty = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT", "RCGI_EMPTY_INTERVAL" });
			constexpr unsigned w = 2560, h = 1440;
			cb = {};
			cb.spacing = 4;
			cb.steps = 10;
			cb.level = 1;
			cb.interior = .26f;
			cb.Size(w, h);
			cb.atlas[0] = w;
			cb.atlas[1] = h;
			cb.atlas[2] = 1.f / w;
			cb.atlas[3] = 1.f / h;
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[35][3] = 1;
			shared[38][0] = shared[39][0] = shared[40][0] = 3.5449077f;
			shared[42] = { 1, 1, 1, 1 };
			Constants(5, shared);
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			constexpr float a = 10000.f / 9990, b = -100000.f / 9990;
			std::array<Vec4, 45> frame{};
			for (unsigned k = 0; k < 4; ++k)
				frame[k][k] = frame[28 + k][k] = 1;
			for (int row : { 4, 8, 12, 16 }) {
				frame[row][0] = 1;
				frame[row + 1][1] = float(w) / h;
				frame[row + 2] = { 0, 0, a, b };
				frame[row + 3][2] = 1;
			}
			frame[32][0] = frame[34][3] = 1;
			frame[33][1] = float(h) / w;
			frame[35] = { 0, 0, 1 / b, -a / b };
			Constants(12, frame);
			auto cache = Structured(std::vector<std::array<unsigned, 8>>(64 * 64 * 32), true);
			auto table = Structured(std::vector<Vec4>(16 * 16), true);
			auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			auto motion = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{});
			auto color = Solid(w, h, rgba, Half(.5f, .2f, .1f, 1));
			auto misses = Solid(w, h, rgba, Half(0, 0, 0, 1));
			auto atlas = Texture(w, h, rgba);
			auto reduced = Texture(w / 2, h / 2, rgba);
			auto c2 = Texture(w / 16, h / 16, DXGI_FORMAT_R32_FLOAT);
			auto c3 = Texture(w / 32, h / 32, DXGI_FORMAT_R32_FLOAT);
			for (float z : { 64.f, 240.f, 900.f }) {
				auto depth = Solid(w, h, DXGI_FORMAT_R32_FLOAT, a + b / z);
				auto probes = Solid(w / 8, h / 8, DXGI_FORMAT_R32_FLOAT, a + b / z);
				auto run = [&](bool cacheEnabled) {
					if (cacheEnabled) {
						cb.level = 1;
						cb.Size(w, h);
						Run(capture, 64, 64, { &color, &depth, &normals, &motion }, { &cache }, 4, 8);
						Run(environment, 64, 64, {}, { &table });
						Run(compact, w, h, { &misses, &probes, &normals, &depth, &cache, &table }, { &atlas });
					} else {
						cb.level = 3;
						cb.Size(w, h);
						Run(trace, w, h, { &depth, &normals }, { &atlas, &c3 });
						cb.level = 2;
						cb.Size(w, h);
						Run(reduce, w / 2, h / 2, { &atlas }, { &reduced });
						Run(empty, w, h, { nullptr, &reduced, &depth, &c3 }, { &atlas, &c2 });
						cb.level = 1;
						cb.Size(w, h);
						Run(reduce, w / 2, h / 2, { &atlas }, { &reduced });
						Run(merge, w, h, { &misses, &reduced, &probes, &c2 }, { &atlas });
					}
				};
				auto timings = ComparePasses(run);
				std::printf("2560x1440 Z=%g, median GPU ms per terminal path, 11 batches of 24 frames. Reference %.4f, cache %.4f (%.1f%% change)\n",
					z, timings[0], timings[1], 100.0 * (timings[1] / timings[0] - 1.0));
			}
		}

		void InteriorCache(bool reverse)
		{
			const auto defs = reverse ? std::initializer_list<const char*>{ "REVERSE_Z" } : std::initializer_list<const char*>{};
			auto capture = Compile(L"CaptureInterior", defs);
			auto environment = Compile(L"InteriorEnvironment", defs);
			auto merge = Compile(L"MergeInterior", defs);
			auto trace = Compile(L"TraceCascade", defs);
			constexpr unsigned size = 64;
			cb = {};
			cb.level = 1;
			cb.spacing = 4;
			cb.steps = 10;
			cb.interior = .26f;
			cb.Size(size, size);
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[35][3] = 1;
			shared[38][0] = shared[39][0] = shared[40][0] = 3.5449077f;
			shared[42] = { 1, 1, 1, 1 };
			Constants(5, shared);
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			constexpr unsigned cells = 64 * 64 * 32;
			auto cache = Structured(std::vector<std::array<unsigned, 8>>(cells), true);
			auto table = Structured(std::vector<Vec4>(16 * 16), true);
			auto normals = Solid(size, size, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			auto backfaces = Solid(size, size, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff00ffffu);
			auto motion = Solid(size, size, DXGI_FORMAT_R32G32_FLOAT, Vec2{});
			auto moving = Solid(size, size, DXGI_FORMAT_R32G32_FLOAT, Vec2{ .4f, 0 });
			auto red = Solid(size, size, rgba, Half(1, 0, 0, 1));
			auto dark = Solid(size, size, rgba, Half(0, 0, 0, 1));
			const float a = (reverse ? -10.f : 10000.f) / 9990.f;
			const float b = (reverse ? 100000.f : -100000.f) / 9990.f;
			const float sky = reverse ? 0.f : 1.f;
			auto emitterDepth = Solid(size, size, DXGI_FORMAT_R32_FLOAT, a + b / 72);
			auto receiverDepth = Solid(size, size, DXGI_FORMAT_R32_FLOAT, a + b / 64);
			auto skyDepth = Solid(size, size, DXGI_FORMAT_R32_FLOAT, sky);
			auto occluder = Solid(size, size, DXGI_FORMAT_R32_FLOAT, a + b / 21);
			// The trace pass exports standard-Z probes even in reverse-Z builds.
			auto probes = Solid(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT, (10000.f - 100000.f / 64) / 9990);
			auto skyProbes = Solid(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT, 1.f);
			auto hands = Solid(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT, (10000.f - 100000.f / 14) / 9990);
			auto misses = Solid(size, size, rgba, Half(0, 0, 0, 1));
			auto hits = Solid(size, size, rgba, Half(0, 0.5f, 0.25f, 0));
			auto partial = Solid(size, size, rgba, Half(0, 0.5f, 0, 0.5f));
			auto atlas = Texture(size, size, rgba);
			// A lit wall at world Z=-72 disappears behind the camera as it turns
			// 180 degrees toward a receiver at +64. Only prior observations of
			// that wall can produce red light in the second view.
			auto camera = [&](float facing, float eyeX = 0.f, float eyeZ = 0.f) {
				std::array<Vec4, 45> frame{};
				frame[0][0] = frame[2][2] = frame[28][0] = frame[30][2] = facing;
				frame[1][1] = frame[3][3] = frame[29][1] = frame[31][3] = 1;
				for (int row : { 4, 8, 12, 16 }) {
					const float sign = row == 4 ? 1.f : facing;
					frame[row][0] = sign;
					frame[row + 1][1] = 1;
					frame[row + 2] = { 0, 0, sign * a, b };
					frame[row + 3][2] = sign;
				}
				frame[32][0] = frame[34][3] = facing;
				frame[33][1] = 1;
				frame[35] = { 0, 0, 1 / b, -a / b };
				frame[40][0] = frame[41][0] = eyeX;
				frame[40][2] = frame[41][2] = eyeZ;
				Constants(12, frame);
			};
			auto store = [&](const Image& color, const Image& z, const Image& normal, const Image& velocity, unsigned ms, bool reset) {
				cb.timeMS = ms;
				cb.reset = reset;
				Run(capture, 64, 64, { &color, &z, &normal, &velocity }, { &cache }, 4, 8);
			};
			auto turn = [&](unsigned ms, bool reset = false, float eyeX = 0.f) {
				camera(1, eyeX);
				store(dark, receiverDepth, normals, motion, ms, reset);
			};
			auto observe = [&](unsigned ms) {
				camera(-1);
				store(red, emitterDepth, normals, motion, ms, true);
			};
			auto pixel = [&](const Image& interval, const Image& probe, const Image& depth, const Image& normal) {
				Run(merge, size, size, { &interval, &probe, &normal, &depth, &cache, &table }, { &atlas });
				const auto data = Read<Half4>(atlas);
				for (const auto& p : data) {
					for (const auto v : p)
						Check(std::isfinite(XMConvertHalfToFloat(v)), "non-finite interior radiance");
					if (&interval == &misses)
						Check(p[3] == XMConvertFloatToHalf(1), "remembered light changed AO");
				}
				return data[4 * size + 4];
			};
			auto read = [&]() { return pixel(misses, probes, receiverDepth, normals); };
			Run(environment, cb.angular * 8, cb.angular * 8, {}, { &table });
			turn(1000, true);
			const auto fallback = read();
			Check(std::abs(XMConvertHalfToFloat(fallback[0]) - cb.interior) < 0.001, "empty cache fallback");
			observe(1100);
			turn(1116);
			const auto lit = read();
			const auto value = XMConvertHalfToFloat(lit[0]);
			std::printf("Interior reverse=%d red fallback %.5f, after turn %.5f\n", reverse, XMConvertHalfToFloat(fallback[0]), value);
			Check(value > 0.60f && value <= 0.75f && XMConvertHalfToFloat(lit[1]) < 0.15f, "missing remembered bounce");
			Check(pixel(hits, probes, receiverDepth, normals) == Half(0, .5f, .25f, 0), "opaque hit changed");
			auto mixed = pixel(partial, probes, receiverDepth, normals);
			Check(std::abs(XMConvertHalfToFloat(mixed[0]) - .13f) < .001f && std::abs(XMConvertHalfToFloat(mixed[1]) - .63f) < .001f &&
					  mixed[0] == mixed[2] && mixed[3] == XMConvertFloatToHalf(.5),
				"partial hit changed");
			Check(pixel(misses, probes, occluder, normals) == fallback, "light crossed visible blocker");
			Check(pixel(misses, probes, receiverDepth, backfaces) == fallback, "light crossed receiver");
			Check(pixel(misses, skyProbes, skyDepth, normals) == Half(0, 0, 0, 1), "interior sky contamination");
			Check(pixel(misses, hands, receiverDepth, normals) == Half(0, 0, 0, 1), "interior first-person contamination");
			cb.cacheWeight = 0;
			Check(read() == fallback, "zero cache weight");
			cb.cacheWeight = 0.65f;
			turn(1132, false, 34);
			Check(XMConvertHalfToFloat(read()[0]) > .60f, "world-anchored reuse after crossing a voxel");
			turn(2350);
			auto aged = XMConvertHalfToFloat(read()[0]);
			Check(aged > .27f && aged < value - 0.1f, "missing age fade");
			turn(2900);
			Check(read() == fallback, "expired cached light");
			// Remember a nearer wall from its other side. It must hide the
			// emitter from the receiver without radiating through the wall.
			observe(2920);
			camera(1, 0, -76);
			auto wall = Solid(size, size, DXGI_FORMAT_R32_FLOAT, a + b / 36);
			store(dark, wall, normals, motion, 2936, false);
			turn(2952);
			Check(read() == fallback, "light crossed a cached wall");
			observe(3000);
			turn(3016, true);
			Check(read() == fallback, "cell/history reset retained light");
			observe(3100);
			turn(3116, false, 2048);
			Check(read() == fallback, "wrapped slot leaked light");
			observe(3200);
			store(red, emitterDepth, normals, moving, 3216, false);
			turn(3232);
			Check(read() == fallback, "moving emitter retained");
			observe(3300);
			store(red, emitterDepth, backfaces, motion, 3316, false);
			turn(3332);
			Check(read() == fallback, "back-facing source retained");
			observe(3400);
			store(red, skyDepth, normals, motion, 3416, false);
			turn(3432);
			Check(read() == fallback, "removed geometry retained");
			camera(-1);
			shared[42] = { 2, 0.5f, 1, 1 };
			Constants(5, shared);
			auto exposed = Solid(size, size, rgba, Half(2, 0, 0, 1));
			store(exposed, emitterDepth, normals, motion, 3500, true);
			shared[42] = { 1, 1, 1, 1 };
			Constants(5, shared);
			turn(3516);
			Check(read() == lit, "pre-exposure changed remembered radiance");
			// One hot texel at the projected cell center should not turn the
			// entire 32-unit patch into a bright light after the camera turns.
			std::vector<Half4> spark(size * size, Half(1, 0, 0, 1));
			spark[38 * size + 38] = Half(16, 0, 0, 1);
			auto hot = Input(size, size, rgba, spark);
			camera(-1);
			store(hot, emitterDepth, normals, motion, 3600, true);
			turn(3616);
			auto filtered = read();
			std::printf("Isolated 16x highlight, cached red %.5f\n", XMConvertHalfToFloat(filtered[0]));
			Check(filtered == lit, "isolated highlight inflated the remembered surface");
			observe(UINT_MAX - 8u);
			turn(7);
			Check(read() == lit, "millisecond wrap");
			turn(1810);
			Check(read() == fallback, "expired across millisecond wrap");

			// Bind a real cube at the production slot. Every face has the same
			// color so the angular integral must reproduce it in every direction.
			D3D11_TEXTURE2D_DESC cubeDesc{};
			cubeDesc.Width = cubeDesc.Height = cubeDesc.MipLevels = cubeDesc.SampleDesc.Count = 1;
			cubeDesc.ArraySize = 6;
			cubeDesc.Format = rgba;
			cubeDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			cubeDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
			const auto texel = Half(.125f, .75f, .5f, 1);
			std::array<D3D11_SUBRESOURCE_DATA, 6> faces{};
			for (auto& face : faces)
				face = { &texel, sizeof(texel), 0 };
			ComPtr<ID3D11Texture2D> cube;
			ComPtr<ID3D11ShaderResourceView> view;
			Require(device->CreateTexture2D(&cubeDesc, faces.data(), &cube));
			Require(device->CreateShaderResourceView(cube.Get(), nullptr, &view));
			const auto cubeEnvironment = reverse ? Compile(L"InteriorEnvironment", { "REVERSE_Z", "DYNAMIC_CUBEMAPS" }) :
			                                       Compile(L"InteriorEnvironment", { "DYNAMIC_CUBEMAPS" });
			context->CSSetShaderResources(18, 1, view.GetAddressOf());
			cb.cubemaps = 1;
			Run(cubeEnvironment, cb.angular * 8, cb.angular * 8, {}, { &table });
			const auto fromCube = read();
			for (unsigned channel = 0; channel < 3; ++channel)
				Check(std::abs(XMConvertHalfToFloat(fromCube[channel]) - cb.interior * XMConvertHalfToFloat(texel[channel])) < .001f, "dynamic cubemap fallback");
			cb.cubemaps = 0;
			Run(cubeEnvironment, cb.angular * 8, cb.angular * 8, {}, { &table });
			Check(read() == fallback, "disabled dynamic cubemap");
			ID3D11ShaderResourceView* noCube = nullptr;
			context->CSSetShaderResources(18, 1, &noCube);

			// Check the compact table against the full outermost trace using a
			// non-uniform directional environment and all supported level counts.
			shared[38][1] = .75f;
			shared[39][2] = .55f;
			shared[40][3] = -.95f;
			Constants(5, shared);
			float worst = 0;
			cb.cacheWeight = 0;
			for (cb.count = 4; cb.count <= 6; ++cb.count) {
				cb.level = cb.count - 1;
				cb.Size(1, 1);
				const unsigned width = cb.angular;
				auto reference = Texture(width, width, rgba);
				auto probe = Texture(1, 1, DXGI_FORMAT_R32_FLOAT);
				Run(trace, width, width, { &receiverDepth, &normals }, { &reference, &probe });
				auto samples = Read<Half4>(reference);
				for (cb.nearCount = 1; cb.nearCount <= 3; ++cb.nearCount) {
					cb.level = cb.nearCount - 1;
					cb.Size(1, 1);
					Run(environment, cb.angular * 8, cb.angular * 8, {}, { &table });
					auto reduced = Texture(cb.angular, cb.angular, rgba);
					Run(merge, cb.angular, cb.angular, { &misses, &probe, &normals, &receiverDepth, &cache, &table }, { &reduced });
					auto coarse = Read<Half4>(reduced);
					const unsigned ratio = width / cb.angular;
					for (unsigned y = 0; y < cb.angular; ++y)
						for (unsigned x = 0; x < cb.angular; ++x)
							for (unsigned channel = 0; channel < 3; ++channel) {
								float mean = 0;
								for (unsigned j = 0; j < ratio; ++j)
									for (unsigned i = 0; i < ratio; ++i)
										mean += XMConvertHalfToFloat(samples[(y * ratio + j) * width + x * ratio + i][channel]);
								mean /= ratio * ratio;
								worst = std::max(worst, std::abs(mean - XMConvertHalfToFloat(coarse[y * cb.angular + x][channel])));
							}
				}
			}
			std::printf("Interior reverse=%d age fade %.5f, compact environment max error %.7f\n", reverse, aged, worst);
			Check(worst < 0.001f, "compact environment angular integration");
		}

		void ScreenExit()
		{
			// The eight rows sample different phases of the same ray. Jitter should
			// affect visible hits but never move the boundary of world-space tracing.
			const char* source = R"(
#define main TraceEntry
#include "RadianceCascadesGI/TraceCascade.cs.hlsl"
#undef main
[numthreads(8,8,1)] void main(uint2 p:SV_DispatchThreadID) {
	const float3 dirs[8] = {float3(1,0,0), float3(0,1,0), float3(.8,0,-.6), float3(0,0,-1),
	                      float3(0,0,1), float3(1,0,0), float3(0,0,-1), float3(-1,0,0)};
	const float end[8] = {105,200,130,150,150,150,150,97};
	float3 pos = float3(p.x==5 ? 140 : 0, 0, p.x==6 ? 5 : 100);
	rc_half3 light;
	rc_half trans;
	float exitT;
	TraceNearFieldInterval(pos,dirs[p.x],5,end[p.x],0,6,(p.y+.5)/8.,light,trans,exitT);
	OutCascadeAtlas[p]=float4(exitT,trans,light.r,light.g);
})";
			cb = {};
			cb.Size(32, 32);
			cb.useProxy = 1;
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			Constants(5, shared);
			std::array<Vec4, 45> frame{};
			for (unsigned i = 0; i < 4; ++i)
				frame[i][i] = 1;
			frame[4][0] = frame[5][1] = frame[7][2] = 1;
			auto output = Texture(8, 8, DXGI_FORMAT_R32G32B32A32_FLOAT);
			auto normals = Solid(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			auto light = Solid(16, 16, rgba, Half(0.75f, 0.25f, 0, 1));
			const float expected[8] = { 100, 100, 100 / 1.4f, 89.5f, -1, 5, 5, -1 };
			for (bool reverse : { false, true }) {
				auto shader = CompileSource(((reverse ? std::string("#define REVERSE_Z 1\n") : std::string{}) + source).c_str());
				frame[6][2] = (reverse ? -10.f : 10000.f) / 9990;
				frame[6][3] = (reverse ? 100000.f : -100000.f) / 9990;
				Constants(12, frame);
				auto depth = Solid(32, 32, DXGI_FORMAT_R32_FLOAT, reverse ? 0.f : 1.f);
				Run(shader, 8, 8, { &depth }, { &output });
				auto pixels = Read<Vec4>(output);
				for (unsigned i = 0; i < 64; ++i) {
					const float error = std::abs(pixels[i][0] - expected[i % 8]);
					if (!(error < 0.001f))
						std::fprintf(stderr, "Ray %u phase %u exit %f, expected %f\n", i % 8, i / 8, pixels[i][0], expected[i % 8]);
					Check(error < 0.001f && pixels[i][1] == 1.f, "world trace continuation");
				}
				// Put an opaque surface one unit beyond the ray origin.
				const auto z = 10000.f / 9990.f - 100000.f / (9990 * 101);
				auto plane = Solid(32, 32, DXGI_FORMAT_R32_FLOAT, reverse ? 1 - z : z);
				for (float strength : { 0.f, 0.5f, 1.f }) {
					cb.strength = strength;
					Run(shader, 8, 8, { &plane, &normals, nullptr, &light }, { &output });
					pixels = Read<Vec4>(output);
					for (unsigned i = 4; i < 64; i += 8) {
						const auto& hit = pixels[i];
						Check(hit[0] == -1 && hit[1] < 0.001f, "on-screen occluder missed");
						Check(std::abs(hit[2] - 0.75f * strength) < 0.001f && std::abs(hit[3] - 0.25f * strength) < 0.001f,
							"near hit radiance or strength");
					}
				}
			}
			std::puts("Screen edge, near plane and opaque hits passed for eight jitter phases with both depth conventions");
		}

		void MovingHistory()
		{
			// Move the same plane across the viewport with alternating estimates, then
			// uncover a different surface. The 3x3 current neighborhood has zero variance.
			constexpr unsigned w = 800, h = 8, center = (h / 2) * w + w / 2;
			cb = {};
			cb.Size(w, h);
			cb.blend = 0.85f;
			cb.maxFrames = 1.f / (1.f - cb.blend);
			const auto shader = Compile(L"BilateralFilter", { "RCGI_DIFFUSE_ONLY" });
			const auto depth = Solid(w, h, DXGI_FORMAT_R32_FLOAT, 0.9f);
			const auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			const auto aoLo = Solid<unsigned char>(w, h, DXGI_FORMAT_R8_UNORM, 52);
			const auto aoHi = Solid<unsigned char>(w, h, DXGI_FORMAT_R8_UNORM, 82);
			const auto yLo = Solid(w, h, rgba, Half(0.90f, 0, 0, 0));
			const auto yHi = Solid(w, h, rgba, Half(1.10f, 0, 0, 0));
			const auto chroma = Solid(w, h, DXGI_FORMAT_R16G16_FLOAT, 0u);
			Image history[2], ao[2], y[2], co[2];
			for (unsigned i = 0; i < 2; ++i) {
				history[i] = Texture(w, h, DXGI_FORMAT_R32_UINT);
				y[i] = Texture(w, h, rgba);
				co[i] = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
				ao[i] = Texture(w, h, DXGI_FORMAT_R8_UNORM);
			}
			for (float speed : { 0.f, 2.f, 4.f, 8.5f, -14.f }) {
				auto motion = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{ speed / w, 0 });
				std::array<Vec4, 45> frame{};
				for (unsigned i = 0; i < 4; ++i)
					frame[28 + i][i] = frame[32 + i][i] = 1;
				frame[16][0] = frame[17][1] = frame[19][3] = 100;
				frame[16][3] = 200 * speed / w;
				Constants(12, frame);
				float maxY = 0, minY = 2, maxAo = 0, minAo = 1;
				for (unsigned i = 0; i < 26; ++i) {
					unsigned curr = i & 1, prev = curr ^ 1;
					cb.reset = i == 0;
					Run(shader, w, h, { &depth, &normals, curr ? &aoHi : &aoLo, curr ? &yHi : &yLo, &chroma, nullptr, &motion, &ao[prev], &y[prev], &co[prev], nullptr, &history[prev] },
						{ &ao[curr], &y[curr], &co[curr], nullptr, &history[curr] });
					if (i >= 20) {
						const float l = XMConvertHalfToFloat(Read<Half4>(y[curr])[center][0]);
						const float a = Read<unsigned char>(ao[curr])[center] / 255.f;
						maxY = std::max(maxY, l);
						minY = std::min(minY, l);
						maxAo = std::max(maxAo, a);
						minAo = std::min(minAo, a);
					}
				}
				std::printf("Pan %5.1f px. Y swing %.5f, AO swing %.5f\n", speed, maxY - minY, maxAo - minAo);
				Check(maxY - minY < 0.04f && maxAo - minAo < 0.023f, "panning lost valid lighting history");
				Check(minY > 0.96f && maxY < 1.04f && minAo > 0.24f && maxAo < 0.29f, "panning changed mean illumination");

				// The last generated state is in slot 1. Force a disocclusion and an
				// independent object moving across the camera, keeping normals identical.
				auto reveal = [&](const Image& velocity, const Image& oldAo, const Image& oldLight) {
					Constants(12, frame);
					Run(shader, w, h, { &depth, &normals, &aoLo, &yLo, &chroma, nullptr, &velocity, &oldAo, &oldLight, &co[1], nullptr, &history[1] },
						{ &ao[0], &y[0], &co[0], nullptr, &history[0] });
					Check(Read<unsigned char>(ao[0])[center] == 52, "old shadow left a trail");
					const float luma = XMConvertHalfToFloat(Read<Half4>(y[0])[center][0]);
					Check(std::abs(luma - 0.9f) < 0.001f, "old light left a trail");
				};
				frame[19][3] = 106;
				reveal(motion, aoHi, yHi);
				Check((Read<unsigned>(history[0])[center] >> 26) == 2, "new plane retained history");
				frame[19][3] = 100;
				reveal(Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{ (speed + 6) / w, 0 }), aoHi, yHi);
				if (std::abs(speed) >= 4)
					reveal(Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{}), aoHi, yHi);
				reveal(motion, Solid<unsigned char>(w, h, DXGI_FORMAT_R8_UNORM, 228), yLo);
			}
			std::puts("Revealed surfaces, independent object motion and large occlusion changes passed");
		}

		void DoorPan(bool exterior, bool cacheEnabled = false)
		{
			// Fixed wall, two raised jambs and constant indirect illumination. Shift
			// the projection across the probe lattice. Compare the same wall pixels
			// after undoing each shift, including when the camera reverses.
			constexpr unsigned w = 224, h = 96;
			const auto trace = Compile(L"TraceCascade");
			Shader traceAo, reduceAo, mergeAo, resolveAo;
			if (exterior) {
				traceAo = Compile(L"TraceCascade", { "RCGI_SEPARATE_AO" });
				reduceAo = Compile(L"ReduceCascade", { "RCGI_SEPARATE_AO" });
				mergeAo = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT", "RCGI_SEPARATE_AO" });
				resolveAo = Compile(L"ResolveGI", { "RCGI_DIFFUSE_ONLY", "RCGI_SEPARATE_AO" });
			}
			Image cache, table, color;
			Shader capture, environment, mergeInterior;
			if (cacheEnabled) {
				cache = Structured(std::vector<std::array<unsigned, 8>>(64 * 64 * 32), true);
				table = Structured(std::vector<Vec4>(16 * 16), true);
				color = Solid(w, h, rgba, Half(0.2f, 0.15f, 0.1f, 1));
				capture = Compile(L"CaptureInterior");
				environment = Compile(L"InteriorEnvironment");
				mergeInterior = Compile(L"MergeInterior");
			}
			const auto reduce = Compile(L"ReduceCascade");
			const auto merge = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT" });
			const auto empty = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT", "RCGI_EMPTY_INTERVAL" });
			const auto resolve = Compile(L"ResolveGI", { "RCGI_DIFFUSE_ONLY" });
			const auto filter = Compile(L"BilateralFilter", { "RCGI_DIFFUSE_ONLY" });
			const auto decode = Decode();
			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[35][3] = exterior ? 0 : 1;
			shared[25] = { 0, 0, 1, 0 };
			shared[26] = { 1, 1, 1, 0 };
			shared[42] = { 1, 1, 1, 1 };
			shared[38][0] = shared[39][0] = shared[40][0] = 3.5449077f;
			Constants(5, shared);
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);
			const auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			const auto radiance = Solid(w / 2, h / 2, rgba, Half(0.2f, 0.15f, 0.1f, 1));
			// Slots 0/1 and 2/3 maintain independent histories for the two
			// lighting paths. Slot 4 holds the current unfiltered resolve.
			Image history[4], ao[5], sh[5], co[5];
			for (unsigned i = 0; i < 5; ++i) {
				ao[i] = Texture(w, h, DXGI_FORMAT_R8_UNORM);
				sh[i] = Texture(w, h, rgba);
				co[i] = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
				if (i < 4)
					history[i] = Texture(w, h, DXGI_FORMAT_R32_UINT);
			}
			const auto decoded = Texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT);
			constexpr float a = 10000.f / 9990, b = -100000.f / 9990;
			constexpr float fx = 2.f, fy = fx * w / h;
			// The exterior adds terrain and two world-space occluders behind the camera.
			const std::vector<Proxy> proxies{ { { 100, 300, 125, 140 }, { .6f, .2f, .2f, 0 } }, { { -300, 245, 40, 220 }, { .25f, .5f, .1f, 0 } } };
			RCGI::ProxyGrid grid;
			grid.Build(std::span<const Proxy>(proxies), 0, 0);
			const auto bounds = Structured(proxies);
			const auto indices = Structured(grid.words);
			const auto terrain = Solid(1, 1, DXGI_FORMAT_R32_FLOAT, 0.5f);
			const auto albedo = Solid(1, 1, rgba, Half(.18f, .12f, .09f, 1));
			ID3D11ShaderResourceView* world[] = { terrain.srv.Get(), albedo.srv.Get(), bounds.srv.Get() };
			context->CSSetShaderResources(25, 3, world);
			for (unsigned spacing : { 7u, 8u, 4u }) {
				cb = {};
				cb.spacing = spacing;
				cb.steps = spacing == 4 ? 10 : spacing == 7 ? 4 :
				                                              6;
				cb.blend = spacing == 4 ? 0.9f : 0.85f;
				cb.maxFrames = 1.f / (1.f - cb.blend);
				cb.sigma = 12;
				cb.normalPower = 16;
				cb.ao = spacing == 4 ? 1.0f : 0.24f;
				cb.primitives = static_cast<unsigned>(proxies.size());
				cb.terrain[0] = cb.terrain[1] = -4096;
				cb.terrain[2] = cb.terrain[3] = 1.f / 8192;
				cb.heights[0] = -300;
				cb.heights[1] = 100;
				cb.saturation = 0.9f;
				if (spacing == 4 && !exterior) {
					cb.interior = 0.26f;
					cb.strength = 1.05f;
					cb.saturation = 0.95f;
				}
				unsigned aw = 0, ah = 0;
				for (unsigned c = 0; c < cb.count; ++c) {
					cb.level = c;
					cb.Size(w, h);
					aw = std::max(aw, cb.w * cb.angular);
					ah = std::max(ah, cb.h * cb.angular);
				}
				cb.atlas[0] = float(aw);
				cb.atlas[1] = float(ah);
				cb.atlas[2] = 1.f / aw;
				cb.atlas[3] = 1.f / ah;
				cb.level = 0;
				cb.Size(w, h);
				const auto interval = Texture(aw, ah, rgba);
				const auto merged = Texture(aw, ah, rgba);
				const auto reduced = Texture(aw / 2, ah / 2, rgba);
				Image intervalAo, mergedAo, reducedAo;
				if (exterior) {
					intervalAo = Texture(aw, ah, DXGI_FORMAT_R8_UNORM);
					mergedAo = Texture(aw, ah, DXGI_FORMAT_R8_UNORM);
					reducedAo = Texture(aw / 2, ah / 2, DXGI_FORMAT_R8_UNORM);
				}
				const Image probes[2] = { Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT), Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT) };
				for (int speed : { 0, 3, 8 }) {
					int previousShift = 0;
					std::vector<Vec2> prior;
					double diffA = 0, diffY = 0, totalA = 0, totalY = 0, referenceError = 0;
					unsigned samples = 0;
					for (unsigned i = 0; i < 36; ++i) {
						const int shift = speed * (std::abs(int(i % 16) - 8) - 4);
						std::array<Vec4, 45> frame{};
						for (unsigned k = 0; k < 4; ++k) frame[k][k] = frame[28 + k][k] = 1;
						auto projection = [&](int row, int offset) {
							frame[row] = { fx, 0, 2.f * offset / w, 0 };
							frame[row + 1][1] = fy;
							frame[row + 2] = { 0, 0, a, b };
							frame[row + 3][2] = 1;
						};
						projection(4, shift);
						projection(8, shift);
						projection(12, shift);
						projection(16, previousShift);
						frame[32] = { 1 / fx, 0, 0, -2.f * shift / (w * fx) };
						frame[33][1] = 1 / fy;
						frame[34][3] = 1;
						frame[35] = { 0, 0, 1 / b, -a / b };
						if (exterior) {
							// Rotate the exterior view to look along -Y with +Z up.
							frame[1] = { 0, 0, 1, 0 };
							frame[2] = { 0, -1, 0, 0 };
							frame[29] = { 0, 0, -1, 0 };
							frame[30] = { 0, 1, 0, 0 };
							for (unsigned k = 12; k < 20; ++k) {
								const float y = frame[k][1];
								frame[k][1] = -frame[k][2];
								frame[k][2] = y;
							}
							std::swap(frame[33], frame[34]);
							for (float& v : frame[33]) v = -v;
						}
						Constants(12, frame);
						auto motion = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{ float(previousShift - shift) / w, 0 });
						previousShift = shift;
						std::vector<float> z(w * h);
						for (unsigned p = 0; p < z.size(); ++p) {
							int x = int(p % w) - int(w / 2) - shift;
							const float depth = (x >= -38 && x < -19) ? 214.f : (x >= 8 && x < 20) ? 225.f :
							                                                                         240.f;
							z[p] = a + b / depth;
						}
						auto depth = Input(w, h, DXGI_FORMAT_R32_FLOAT, z);
						cb.hiz[3] = i;
						cb.reset = i == 0;
						if (cacheEnabled) {
							cb.timeMS = 16 * i;
							Run(capture, 64, 64, { &color, &depth, &normals, &motion }, { &cache }, 4, 8);
							Run(environment, 64, 64, {}, { &table });
						}
						// Hold camera, inputs, phase and filter settings fixed. The
						// reference uses ordinary atlas alpha with proxies disabled.
						const unsigned curr = i & 1;
						for (unsigned pass = 0; pass <= unsigned(exterior); ++pass) {
							const bool proxy = exterior && pass == 0;
							cb.useProxy = cb.grid = proxy;
							for (int c = cacheEnabled ? 1 : 3; c >= 0; --c) {
								cb.level = c;
								cb.Size(w, h);
								const auto width = cb.w * cb.angular, height = cb.h * cb.angular;
								const auto* current = &probes[c & 1];
								const auto* farProbes = &probes[1 - (c & 1)];
								const bool skip = !proxy && c == 2;
								const bool local = proxy && cb.level < cb.nearCount;
								const bool farLocal = proxy && cb.level + 1 < cb.nearCount;
								if (!skip)
									Run(local ? traceAo : trace, width, height, { &depth, &normals, nullptr, &radiance, proxy ? &indices : nullptr },
										{ c == 3 ? &merged : &interval, current, local ? &intervalAo : nullptr });
								if (c == 3)
									continue;
								if (cacheEnabled && c == 1) {
									Run(mergeInterior, width, height, { &interval, current, &normals, &depth, &cache, &table }, { &merged });
									continue;
								}
								Run(farLocal ? reduceAo : reduce, cb.farW * cb.angular, cb.farH * cb.angular,
									{ &merged, farLocal ? &mergedAo : nullptr }, { &reduced, farLocal ? &reducedAo : nullptr });
								if (skip)
									Run(empty, width, height, { nullptr, &reduced, &depth, farProbes }, { &merged, current });
								else
									Run(local ? mergeAo : merge, width, height, { &interval, &reduced, current, farProbes, local ? &intervalAo : nullptr, farLocal ? &reducedAo : nullptr },
										{ &merged, nullptr, local ? &mergedAo : nullptr });
							}
							Run(proxy ? resolveAo : resolve, w, h, { &merged, &probes[0], &depth, &normals, nullptr, nullptr, nullptr, proxy ? &mergedAo : nullptr }, { &ao[4], &sh[4], &co[4] });
							const unsigned dst = curr + pass * 2, prev = dst ^ 1;
							Run(filter, w, h, { &depth, &normals, &ao[4], &sh[4], &co[4], nullptr, &motion, &ao[prev], &sh[prev], &co[prev], nullptr, &history[prev] },
								{ &ao[dst], &sh[dst], &co[dst], nullptr, &history[dst] });
						}
						if (i < 7)
							continue;
						Run(decode, w, h, { &sh[curr], &co[curr], &normals }, { &decoded });
						auto light = Read<Vec4>(decoded);
						auto shadow = Read<unsigned char>(ao[curr]);
						const auto reference = exterior ? Read<unsigned char>(ao[curr + 2]) : std::vector<unsigned char>{};
						std::vector<Vec2> current;
						for (int y = 24; y < 72; y += 2)
							for (int x = -54; x < 48; ++x) {
								const int p = y * w + w / 2 + x + shift;
								const Vec2 sample = { shadow[p] / 255.f, light[p][3] };
								Check(std::isfinite(sample[1]), "non-finite pan lighting");
								if (!prior.empty()) {
									auto old = prior[current.size()];
									diffA += std::abs(old[0] - sample[0]);
									diffY += std::abs(old[1] - sample[1]);
									if (exterior)
										referenceError += std::abs(sample[0] - reference[p] / 255.f);
									totalA += sample[0];
									totalY += sample[1];
									++samples;
								}
								current.push_back(sample);
							}
						prior = std::move(current);
					}
					const char* name = cacheEnabled ? "Cached door" : (exterior ? "Exterior" : "Door");
					std::printf("%s pan %u px, %u steps, speed %d. Mean AO %.6f Y %.6f, delta AO %.6f Y %.6f\n", name, spacing, cb.steps, speed, totalA / samples, totalY / samples, diffA / samples, diffY / samples);
					if (exterior)
						Check(referenceError / samples < 1.0 / 255, "exterior AO diverged from same-phase screen-only reference");
					if (spacing == 4) {
						const double expectedY = exterior ? 0.106 : 0.24;
						Check((exterior || std::abs(totalA / samples - .12) < 0.025) && std::abs(totalY / samples - expectedY) < 0.02, "lighting contrast lost at 4 px");
						Check(diffA / samples < (exterior ? 0.003 : 0.011) && diffY / samples < 0.003, "unstable pan at 4 px");
					} else if (exterior) {
						Check(totalY / samples > 0.08 && totalY / samples < 0.13, "exterior contrast lost");
						Check(diffA / samples < 0.003 && diffY / samples < 0.002, "unstable exterior pan");
					} else {
						Check(totalA / samples > 0.017 && totalA / samples < 0.049 && totalY / samples > 0.28 && totalY / samples < 0.34, "door contrast lost");
						Check(diffA / samples < 0.0045 && diffY / samples < 0.0075, "unstable door pan");
					}
				}
			}
		}

		void Interpolation(bool separateAo)
		{
			std::array<Vec4, 45> frame{};
			for (unsigned k = 0; k < 4; ++k) frame[28 + k][k] = frame[32 + k][k] = 1;
			Constants(12, frame);
			auto compileResolve = [&](std::vector<const char*> defs) {
				if (separateAo)
					defs.push_back("RCGI_SEPARATE_AO");
				return Compile(L"ResolveGI", defs);
			};
			const auto regular = compileResolve({ "RCGI_DIFFUSE_ONLY" });
			const auto reference = compileResolve({ "RCGI_DIFFUSE_ONLY", "RCGI_REFERENCE_RESOLVE" });
			const auto glossy = compileResolve({});
			const auto glossyRef = compileResolve({ "RCGI_REFERENCE_RESOLVE" });
			const auto decode = Decode();
			constexpr unsigned w = 131, h = 91;
			std::mt19937 rng(42);
			auto random = [&]() { return (rng() & 65535u) / 65535.f; };
			const auto shadow = Texture(w, h, DXGI_FORMAT_R8_UNORM);
			const auto light = Texture(w, h, rgba);
			const auto chroma = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
			const auto extra = Texture(w, h, rgba);
			const auto output = Texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT);
			float worst = 0, worstSpec = 0;
			int aoWorst = 0;
			unsigned pixels = 0;
			double ss = 0;
			for (unsigned spacing : { 4u, 7u, 8u, 16u }) {
				cb = {};
				cb.spacing = spacing;
				cb.Size(w, h);
				const auto aw = cb.w * 4 + 13, ah = cb.h * 4 + 15;
				cb.atlas[2] = 1.f / aw;
				cb.atlas[3] = 1.f / ah;
				std::vector<Half4> samples(aw * ah, Half(64, 64, 64, 1));
				for (unsigned y = 0; y < cb.h * 4; ++y)
					for (unsigned x = 0; x < cb.w * 4; ++x)
						samples[y * aw + x] = Half(4 * random(), random(), 2 * random(), random());
				std::vector<unsigned> normals(w * h);
				for (auto& n : normals) n = 0xff000000u | (rng() & 0xffffffu);
				const auto n = Input(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, normals);
				Image visibility;
				if (separateAo) {
					std::vector<unsigned char> values;
					for (auto& sample : samples) {
						values.push_back(static_cast<unsigned char>(std::round(XMConvertHalfToFloat(sample[3]) * 255)));
						sample[3] = 0;
					}
					visibility = Input(aw, ah, DXGI_FORMAT_R8_UNORM, values);
				}
				const auto atlas = Input(aw, ah, rgba, samples);
				for (int mode = 0; mode < 3; ++mode) {
					auto depth = Solid(w, h, DXGI_FORMAT_R32_FLOAT, 0.95f);
					std::vector<float> z(cb.w * cb.h, 0.95f);
					for (auto& d : z) {
						if (mode == 1)
							d = 0.935f + 0.03f * random();
						if (mode == 2)
							d = random() < 0.42f ? 1.f : 0.90f + 0.09f * random();
					}
					const auto probes = Input(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT, z);
					for (unsigned spec : { 0u, 1u }) {
						cb.glossy = spec;
						auto run = [&](const Shader& shader) {
							Run(shader, w, h, { &atlas, &probes, &depth, &n, nullptr, nullptr, nullptr, separateAo ? &visibility : nullptr }, { &shadow, &light, &chroma, spec ? &extra : nullptr });
							Run(decode, w, h, { &light, &chroma, &n }, { &output });
						};
						run(spec ? glossyRef : reference);
						const auto ref = Read<Vec4>(output);
						const auto ao = Read<unsigned char>(shadow);
						const auto s = spec ? Read<Half4>(extra) : std::vector<Half4>{};
						run(spec ? glossy : regular);
						const auto actual = Read<Vec4>(output);
						const auto av = Read<unsigned char>(shadow);
						const auto sv = spec ? Read<Half4>(extra) : std::vector<Half4>{};
						for (unsigned j = 0; j < w * h; ++j) {
							aoWorst = std::max(aoWorst, std::abs(int(ao[j]) - int(av[j])));
							for (unsigned c = 0; c < 4; ++c) {
								const auto e = std::abs(ref[j][c] - actual[j][c]);
								Check(std::isfinite(e), "nonfinite probe interpolation");
								ss += e * e;
								worst = std::max(worst, e);
								if (spec)
									worstSpec = std::max(worstSpec, std::abs(XMConvertHalfToFloat(s[j][c]) - XMConvertHalfToFloat(sv[j][c])));
							}
						}
						pixels += w * h;
					}
				}
			}
			std::printf("Interpolation %u pixels. RMS %.8f, max diffuse %.7f glossy %.7f AO %d/255\n", pixels, std::sqrt(ss / (4 * pixels)), worst, worstSpec, aoWorst);
			// Hardware bilinear interpolation may quantize fractional coordinates to 8 bits.
			Check(std::sqrt(ss / (4 * pixels)) < 0.003 && worst < 0.03f && worstSpec < 0.03f && aoWorst <= 2, "probe interpolation error");
		}

		void FilterTiles()
		{
			// The active viewport ends in partial groups. Leave out-of-view pixels bright
			// to catch reads outside the viewport even when they stay inside the allocation.
			constexpr unsigned w = 64, h = 40;
			constexpr unsigned pixels = w * h;
			std::mt19937 rng(6);
			std::vector<float> depth(pixels);
			std::vector<unsigned> normals(pixels);
			std::vector<unsigned char> ao(pixels);
			std::vector<Half4> y(pixels), spec(pixels);
			std::vector<std::array<unsigned short, 2>> co(pixels);
			for (unsigned i = 0; i < pixels; ++i) {
				const bool padding = i % w >= 59 || i / w >= 35;
				depth[i] = i % 23 == 0 ? 1.f : (i % 49 == 0 ? 0.f : 0.934f + 0.0001f * (rng() % 100));
				normals[i] = 0xff000000u | (rng() & 0xffffffu);
				ao[i] = static_cast<unsigned char>(rng() & 255);
				y[i] = Half(padding ? 42.f : 0.1f + (rng() % 500) * 0.001f, 0.15f, 0.1f, 0);
				spec[i] = Half(padding ? 12.f : 0.01f * (rng() % 100), 0.5f, 0.25f, 0.5f);
				co[i] = { XMConvertFloatToHalf(.0001f * (rng() % 500)), XMConvertFloatToHalf(-.0001f * (rng() % 500)) };
			}
			auto z = Input(w, h, DXGI_FORMAT_R32_FLOAT, depth);
			auto n = Input(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, normals);
			auto a = Input(w, h, DXGI_FORMAT_R8_UNORM, ao);
			auto s = Input(w, h, rgba, spec);
			auto l = Input(w, h, rgba, y);
			auto c = Input(w, h, DXGI_FORMAT_R16G16_FLOAT, co);
			auto outA = Texture(w, h, DXGI_FORMAT_R8_UNORM);
			auto outL = Texture(w, h, rgba);
			auto outC = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
			auto outS = Texture(w, h, rgba);
			auto outH = Texture(w, h, DXGI_FORMAT_R32_UINT);
			for (bool glossy : { false, true }) {
				auto tiled = glossy ? Compile(L"BilateralFilter") : Compile(L"BilateralFilter", { "RCGI_DIFFUSE_ONLY" });
				auto direct = glossy ? Compile(L"BilateralFilter", { "RCGI_REFERENCE_FILTER" }) : Compile(L"BilateralFilter", { "RCGI_DIFFUSE_ONLY", "RCGI_REFERENCE_FILTER" });
				for (bool tiny : { false, true }) {
					const unsigned width = tiny ? 1 : 59, height = tiny ? 1 : 35;
					cb = {};
					cb.Size(width, height);
					cb.reset = 1;
					cb.glossy = glossy;
					auto run = [&](const Shader& shader) {
						Run(shader, width, height, { &z, &n, &a, &l, &c, glossy ? &s : nullptr }, { &outA, &outL, &outC, glossy ? &outS : nullptr, &outH });
					};
					run(direct);
					const auto shadow = Read<unsigned char>(outA);
					const auto light = Read<Half4>(outL);
					const auto chroma = Read<unsigned>(outC);
					const auto surface = Read<unsigned>(outH);
					const auto glossyLight = glossy ? Read<Half4>(outS) : std::vector<Half4>{};
					run(tiled);
					const auto filtered = Read<Half4>(outL);
					Check(shadow == Read<unsigned char>(outA) && chroma == Read<unsigned>(outC) && surface == Read<unsigned>(outH), "different tile AO, chroma or depth");
					Check(light == filtered && (!glossy || glossyLight == Read<Half4>(outS)), "different tile lighting");
					for (unsigned row = 0; row < height; ++row)
						for (unsigned col = 0; col < width; ++col)
							Check(XMConvertHalfToFloat(filtered[row * w + col][0]) < 1, "filter read viewport padding");
				}
			}
			std::puts("Tile comparison passed in diffuse and glossy modes, 59x35 and 1x1 viewports");
		}

		void TreeSilhouettePan(bool enforce)
		{
			// Reproduce thin foreground trees against sky, thin objects against distant
			// hills, and a small HDR lantern flame panning across 4/8/16/32px probe grids.
			constexpr unsigned w = 256, h = 128, mw = w / 2, mh = h / 2;
			const auto prepare = Compile(L"PrepareRadiance");
			const auto trace = Compile(L"TraceCascade");
			const auto reduce = Compile(L"ReduceCascade");
			const auto merge = Compile(L"MergeCascade", { "RCGI_REDUCED_INPUT" });
			const auto resolve = Compile(L"ResolveGI", { "RCGI_DIFFUSE_ONLY" });
			const auto filter = Compile(L"BilateralFilter", { "RCGI_DIFFUSE_ONLY" });
			const auto decode = Decode();

			std::array<Vec4, 256> shared{};
			shared[33] = { 10000, 10, 9990, 100000 };
			shared[35][3] = 0;  // Exterior
			shared[25] = { 0, 0, 1, 0 };
			shared[26] = { 1, 1, 1, 0 };
			shared[42] = { 1, 1, 1, 1 };
			shared[38][0] = shared[39][0] = shared[40][0] = 3.5449077f;
			Constants(5, shared);
			std::array<Vec4, 512> features;
			features.fill(Vec4{ 1, 1, 1, 1 });
			Constants(6, features);

			const auto normals = Solid(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0xff008080u);
			Image history[2], ao[3], sh[3], co[3];
			for (unsigned i = 0; i < 3; ++i) {
				ao[i] = Texture(w, h, DXGI_FORMAT_R8_UNORM);
				sh[i] = Texture(w, h, rgba);
				co[i] = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
				if (i < 2)
					history[i] = Texture(w, h, DXGI_FORMAT_R32_UINT);
			}
			const auto decoded = Texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT);

			// 5-mip radiance pyramid built by PrepareRadiance just like runtime.
			D3D11_TEXTURE2D_DESC pyrDesc{};
			pyrDesc.Width = mw;
			pyrDesc.Height = mh;
			pyrDesc.MipLevels = 5;
			pyrDesc.ArraySize = 1;
			pyrDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
			pyrDesc.SampleDesc.Count = 1;
			pyrDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			Image pyramid;
			Require(device->CreateTexture2D(&pyrDesc, nullptr, &pyramid.texture));
			Require(device->CreateShaderResourceView(pyramid.texture.Get(), nullptr, &pyramid.srv));
			std::array<Image, 5> pyrMips;
			for (unsigned m = 0; m < 5; ++m) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = pyrDesc.Format;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				uavDesc.Texture2D.MipSlice = m;
				Require(device->CreateUnorderedAccessView(pyramid.texture.Get(), &uavDesc, &pyrMips[m].uav));
			}

			cb = {};
			cb.spacing = 4;
			cb.count = 4;
			cb.nearCount = 2;
			cb.steps = 10;
			cb.blend = 0.9f;
			cb.maxFrames = 10.f;
			cb.sigma = 12.f;
			cb.normalPower = 16.f;
			cb.sky = 0.15f;
			cb.strength = 1.0f;
			cb.ao = 1.0f;
			cb.saturation = 0.92f;
			unsigned aw = 0, ah = 0;
			for (unsigned c = 0; c < cb.count; ++c) {
				cb.level = c;
				cb.Size(w, h);
				aw = std::max(aw, cb.w * cb.angular);
				ah = std::max(ah, cb.h * cb.angular);
			}
			cb.atlas[0] = float(aw);
			cb.atlas[1] = float(ah);
			cb.atlas[2] = 1.f / aw;
			cb.atlas[3] = 1.f / ah;
			cb.level = 0;
			cb.Size(w, h);
			const auto interval = Texture(aw, ah, rgba);
			const auto merged = Texture(aw, ah, rgba);
			const auto reduced = Texture(aw / 2, ah / 2, rgba);
			const Image probes[2] = { Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT), Texture(cb.w, cb.h, DXGI_FORMAT_R32_FLOAT) };

			constexpr float a = 10000.f / 9990.f, b = -100000.f / 9990.f;
			constexpr float fx = 2.f, fy = fx * w / h;

			int previousShift = 0;
			std::vector<Vec2> priorTrunk, priorPost;
			double trunkMaxDY = 0, trunkSumDY = 0, trunkMinY = 1e9, trunkMaxY = 0;
			double postMaxDY = 0, postSumDY = 0, postMaxDA = 0;
			unsigned trunkSamples = 0, postSamples = 0;

			for (unsigned i = 0; i < 36; ++i) {
				const int shift = 3 * (std::abs(int(i % 16) - 8) - 4);
				std::array<Vec4, 45> frame{};
				for (unsigned k = 0; k < 4; ++k) frame[k][k] = frame[28 + k][k] = 1;
				auto projection = [&](int row, int offset) {
					frame[row] = { fx, 0, 2.f * offset / w, 0 };
					frame[row + 1][1] = fy;
					frame[row + 2] = { 0, 0, a, b };
					frame[row + 3][2] = 1;
				};
				projection(4, shift);
				projection(8, shift);
				projection(12, shift);
				projection(16, previousShift);
				frame[32] = { 1 / fx, 0, 0, -2.f * shift / (w * fx) };
				frame[33][1] = 1 / fy;
				frame[34][3] = 1;
				frame[35] = { 0, 0, 1 / b, -a / b };
				// Exterior view looking along -Y with +Z up
				frame[1] = { 0, 0, 1, 0 };
				frame[2] = { 0, -1, 0, 0 };
				frame[29] = { 0, 0, -1, 0 };
				frame[30] = { 0, 1, 0, 0 };
				for (unsigned k = 12; k < 20; ++k) {
					const float yv = frame[k][1];
					frame[k][1] = -frame[k][2];
					frame[k][2] = yv;
				}
				std::swap(frame[33], frame[34]);
				for (float& v : frame[33]) v = -v;
				Constants(12, frame);

				auto motion = Solid(w, h, DXGI_FORMAT_R32G32_FLOAT, Vec2{ float(previousShift - shift) / w, 0 });
				previousShift = shift;

				std::vector<float> z(w * h);
				std::vector<Half4> sceneColor(w * h, Half(0.18f, 0.16f, 0.12f, 1));
				for (unsigned y = 0; y < h; ++y) {
					for (unsigned xPix = 0; xPix < w; ++xPix) {
						const int x = int(xPix) - int(w / 2) - shift;
						const unsigned idx = y * w + xPix;
						// Thin 12px tree trunk in sky (top half) + 14px lantern post in front of distant hills (bottom half)
						if (x >= -46 && x < -34) {
							z[idx] = a + b / 220.f;
						} else if (y >= 52 && x >= 10 && x < 24) {
							z[idx] = a + b / 240.f;
						} else if (y >= 62 && y < 68 && x >= 28 && x < 34) {
							z[idx] = a + b / 235.f;
							sceneColor[idx] = Half(18.f, 7.f, 0.6f, 1.f);  // Tiny HDR lantern flame
						} else if (y < 52) {
							z[idx] = 1.0f;  // Open sky
						} else {
							z[idx] = a + b / 2400.f;  // Distant forest/hills (10x depth jump!)
						}
					}
				}
				auto depth = Input(w, h, DXGI_FORMAT_R32_FLOAT, z);
				auto colorTex = Input(w, h, rgba, sceneColor);
				cb.hiz[3] = i;
				cb.reset = i == 0;
				cb.level = 0;
				cb.Size(w, h);
				Run(prepare, mw, mh, { &colorTex, &depth }, { &pyrMips[0], &pyrMips[1], &pyrMips[2], &pyrMips[3], &pyrMips[4] }, 16);

				for (int c = 3; c >= 0; --c) {
					cb.level = c;
					cb.Size(w, h);
					const auto width = cb.w * cb.angular, height = cb.h * cb.angular;
					const auto* current = &probes[c & 1];
					const auto* farProbes = &probes[1 - (c & 1)];
					Run(trace, width, height, { &depth, &normals, nullptr, &pyramid }, { c == 3 ? &merged : &interval, current });
					if (c == 3)
						continue;
					Run(reduce, cb.farW * cb.angular, cb.farH * cb.angular, { &merged }, { &reduced });
					Run(merge, width, height, { &interval, &reduced, current, farProbes }, { &merged });
				}
				Run(resolve, w, h, { &merged, &probes[0], &depth, &normals }, { &ao[2], &sh[2], &co[2] });
				unsigned curr = i & 1, prev = curr ^ 1;
				Run(filter, w, h, { &depth, &normals, &ao[2], &sh[2], &co[2], nullptr, &motion, &ao[prev], &sh[prev], &co[prev], nullptr, &history[prev] },
					{ &ao[curr], &sh[curr], &co[curr], nullptr, &history[curr] });
				if (i < 10)
					continue;
				Run(decode, w, h, { &sh[curr], &co[curr], &normals }, { &decoded });
				auto light = Read<Vec4>(decoded);
				auto shadow = Read<unsigned char>(ao[curr]);

				std::vector<Vec2> curTrunk, curPost;
				for (unsigned y = 12; y < 44; y += 2) {
					for (int x = -44; x < -36; ++x) {
						const unsigned p = y * w + unsigned(int(w / 2) + x + shift);
						const Vec2 s = { shadow[p] / 255.f, light[p][3] };
						trunkMinY = std::min(trunkMinY, double(s[1]));
						trunkMaxY = std::max(trunkMaxY, double(s[1]));
						if (!priorTrunk.empty()) {
							const double dy = std::abs(priorTrunk[curTrunk.size()][1] - s[1]);
							trunkMaxDY = std::max(trunkMaxDY, dy);
							trunkSumDY += dy;
							++trunkSamples;
						}
						curTrunk.push_back(s);
					}
				}
				for (unsigned y = 56; y < 88; y += 2) {
					for (int x = 12; x < 22; ++x) {
						const unsigned p = y * w + unsigned(int(w / 2) + x + shift);
						const Vec2 s = { shadow[p] / 255.f, light[p][3] };
						if (!priorPost.empty()) {
							const double dy = std::abs(priorPost[curPost.size()][1] - s[1]);
							const double da = std::abs(priorPost[curPost.size()][0] - s[0]);
							postMaxDY = std::max(postMaxDY, dy);
							postMaxDA = std::max(postMaxDA, da);
							postSumDY += dy;
							++postSamples;
						}
						curPost.push_back(s);
					}
				}
				priorTrunk = std::move(curTrunk);
				priorPost = std::move(curPost);
			}
			std::printf("Tree-in-sky pan: Y [%.5f..%.5f], mean dY %.6f, max dY %.6f\n",
				trunkMinY, trunkMaxY, trunkSumDY / trunkSamples, trunkMaxDY);
			std::printf("Post+lantern pan: mean dY %.6f, max dY %.6f, max dAO %.6f\n",
				postSumDY / postSamples, postMaxDY, postMaxDA);
			if (enforce) {
				Check(trunkMinY > 0.08, "thin tree trunk lost sky radiance");
				Check(trunkMaxDY < 0.015 && (trunkSumDY / trunkSamples) < 0.004, "thin tree trunk flashed against sky");
				Check(postMaxDY < 0.035 && (postSumDY / postSamples) < 0.006 && postMaxDA < 0.06, "post near lantern/hills flickered");
			}
		}
	};
}

int main(int argc, char** argv)
{
	Test test;
	if (argc == 2 && std::strcmp(argv[1], "--tree") == 0) {
		test.SetReferenceFrame();
		test.TreeSilhouettePan(false);
		return 0;
	}
	if (argc == 2 && std::strcmp(argv[1], "--benchmark") == 0) {
		test.Benchmark();
		return 0;
	}
	if (argc == 2 && (std::strcmp(argv[1], "--exterior") == 0 || std::strcmp(argv[1], "--exterior-benchmark") == 0)) {
		const bool measure = std::strcmp(argv[1], "--exterior-benchmark") == 0;
		test.SetReferenceFrame();
		test.ProxyGridCoverage();
		test.GridListLengths();
		test.ExteriorTrace(measure, false, 4096, false);
		test.ExteriorTrace(measure, true, 52, true);
		return 0;
	}
	test.InteriorCache(false);
	test.InteriorCache(true);
	if (argc == 2 && std::strcmp(argv[1], "--interior") == 0)
		return 0;
	test.SetReferenceFrame();
	test.StepJitterGPU();
	test.Merge();
	test.Temporal();
	test.Resolve();
	test.WorldProxyTransportAndAO();
	test.PhysicalProxyEnergy();
	test.NRCBlockedTransport();
	test.Proxies();
	test.Prepare();
	test.Terminal();
	test.ScreenExit();
	test.Interpolation(false);
	test.Interpolation(true);
	test.MovingHistory();
	test.FilterTiles();
	test.DoorPan(false);
	test.DoorPan(false, true);
	test.DoorPan(true);
	test.TreeSilhouettePan(true);
	return 0;
}
