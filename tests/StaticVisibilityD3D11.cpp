// Run from the staged Data/Shaders folder. An optional argument names an
// earlier CullStatics.cs.hlsl to use as the independent draw-count reference.
// cl /std:c++20 /EHsc StaticVisibilityD3D11.cpp d3d11.lib d3dcompiler.lib
#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
	using Microsoft::WRL::ComPtr;
	using Float4 = std::array<float, 4>;
	using Uint4 = std::array<UINT, 4>;
	constexpr UINT models = 16387;  // Includes a partial dispatch group.
	constexpr UINT words = 4 * models + 1;

	void Require(HRESULT hr)
	{
		if (FAILED(hr)) {
			std::fprintf(stderr, "D3D error 0x%08lx\n", static_cast<unsigned long>(hr));
			std::exit(1);
		}
	}

	struct Instance
	{
		Float4 posScale;
		Float4 orientation{ 0, 0, 0, 1 };
		Uint4 meta{};
		Float4 tint{};
	};

	struct Bucket
	{
		Float4 sphere;
		UINT flags;
		UINT offset;
		UINT capacity = 1;
		float ready = 0;
	};

	struct Params
	{
		Float4 planes[6]{};
		Float4 limits{ 160000.f * 160000.f, 0, 800, 3.5f };
		Float4 hiz[2]{};
		Uint4 grid{};
		Uint4 mask{ 0, 0, models, 1 };
		Uint4 sizes{ models, models, 0, 0 };
		Float4 tiers{ 1900, 3000, 32000, 64000 };
		Float4 landmark{ 160000.f * 160000.f, 2, 0, 0 };
		Float4 landmarkTiers = tiers;
	};
	static_assert(sizeof(Params) == 240 && sizeof(Bucket) == 32 && sizeof(Instance) == 64);

	ComPtr<ID3D11ComputeShader> Compile(ID3D11Device* device, const char* path)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file) {
			std::fprintf(stderr, "Missing %s\n", path);
			std::exit(1);
		}
		std::string source{ std::istreambuf_iterator<char>(file), {} };
		ComPtr<ID3DBlob> code, errors;
		const D3D_SHADER_MACRO defines[] = { { "CSHADER", "1" }, {} };
		const HRESULT hr = D3DCompile(source.data(), source.size(), "StaticVisibility.hlsl", defines,
			D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (errors)
			std::fprintf(stderr, "%s", static_cast<const char*>(errors->GetBufferPointer()));
		Require(hr);
		ComPtr<ID3D11ComputeShader> shader;
		Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
		return shader;
	}
}

int main(int argc, char** argv)
{
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)))
		Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));

	const auto current = Compile(device.Get(), "StreamLOD/CullStatics.cs.hlsl");
	const auto reference = argc > 1 ? Compile(device.Get(), argv[1]) : current;
	std::vector<Instance> instances(models);
	std::vector<Bucket> buckets(models);
	for (UINT i = 0; i < models; ++i) {
		instances[i].posScale = { float(i * 139 % 195001), float(i * 117 % 45000), 0, 1 };
		instances[i].meta = { i, UINT(i % 17 != 0), 0, 0 };
		buckets[i] = { { 0, 0, 0, float(40 + i * 353 % 1597) }, i | ((i % 4) << 24) | (UINT(i % 11 == 0) << 26), i * 3 };
	}

	auto buffer = [&](UINT size, UINT bind, UINT flags, UINT stride, const void* initial = nullptr) {
		const D3D11_BUFFER_DESC desc{ size, bind ? D3D11_USAGE_DEFAULT : D3D11_USAGE_STAGING, bind,
			bind ? 0u : UINT(D3D11_CPU_ACCESS_READ), flags, stride };
		const D3D11_SUBRESOURCE_DATA data{ initial, 0, 0 };
		ComPtr<ID3D11Buffer> result;
		Require(device->CreateBuffer(&desc, initial ? &data : nullptr, &result));
		return result;
	};
	auto structured = [&](const auto& values) {
		const UINT stride = sizeof(values.front());
		auto b = buffer(models * stride, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride, values.data());
		ComPtr<ID3D11ShaderResourceView> view;
		Require(device->CreateShaderResourceView(b.Get(), nullptr, &view));
		return view;
	};
	const auto scene = structured(instances);
	const auto index = structured(buckets);
	ID3D11ShaderResourceView* inputs[] = { scene.Get(), nullptr, index.Get(), nullptr };
	context->CSSetShaderResources(0, 4, inputs);

	auto raw = [&](ID3D11Buffer* target, UINT n) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
		desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		desc.Format = DXGI_FORMAT_R32_TYPELESS;
		desc.Buffer = { 0, n, D3D11_BUFFER_UAV_FLAG_RAW };
		ComPtr<ID3D11UnorderedAccessView> view;
		Require(device->CreateUnorderedAccessView(target, &desc, &view));
		return view;
	};
	auto cb = buffer(sizeof(Params), D3D11_BIND_CONSTANT_BUFFER, 0, 0);
	auto indices = buffer(3 * models * 4, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4);
	auto counts = buffer(words * 4, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0);
	auto total = buffer(4, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0);
	auto staging = buffer(words * 4, 0, 0, 0);
	ComPtr<ID3D11UnorderedAccessView> visible;
	Require(device->CreateUnorderedAccessView(indices.Get(), nullptr, &visible));
	const auto countsView = raw(counts.Get(), words);
	const auto totalView = raw(total.Get(), 1);
	ID3D11UnorderedAccessView* outputs[] = { visible.Get(), countsView.Get(), totalView.Get() };
	context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
	context->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
	// Unbound frame constants give a camera at the origin. No depth pyramid is needed.
	auto dispatch = [&](ID3D11ComputeShader* shader, const Params& params) {
		const UINT zero[4]{};
		context->ClearUnorderedAccessViewUint(countsView.Get(), zero);
		context->ClearUnorderedAccessViewUint(totalView.Get(), zero);
		context->UpdateSubresource(cb.Get(), 0, nullptr, &params, 0, 0);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((models + 63) / 64, 1, 1);
		context->CopyResource(staging.Get(), counts.Get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
		auto* p = static_cast<const UINT*>(mapped.pData);
		std::vector<UINT> result(p, p + words);
		context->Unmap(staging.Get(), 0);
		return result;
	};

	UINT guarded = 0, culled = 0;
	constexpr UINT trials = 32;
	for (UINT k = 0; k < trials; ++k) {
		Params params{};
		params.planes[0] = { 1, 0, 0, 10000 };
		params.mask[3] = 1u | (k % 7 == 0 ? 8u : 0u);
		const auto full = dispatch(reference.Get(), params);
		const float maxDistance = 160000.f - 2000.f * k;
		params.limits[0] = maxDistance * maxDistance;
		params.limits[3] += 0.25f * k;
		params.tiers[2] -= 500.f * k;
		params.tiers[3] -= 1100.f * k;
		const auto original = dispatch(reference.Get(), params);
		params.landmark[2] = params.landmark[0];
		params.landmark[3] = 3.5f;
		const auto tracked = dispatch(current.Get(), params);
		if (tracked.back() != 1u || !std::equal(original.begin(), original.begin() + 3 * models, tracked.begin())) {
			std::fprintf(stderr, "Draw counts changed or marker missing in trial %u\n", k);
			return 1;
		}
		for (UINT i = 0; i < models; ++i) {
			const auto occupied = [i](const auto& counts) {
				return (counts[3 * i] | counts[3 * i + 1] | counts[3 * i + 2]) != 0;
			};
			const bool extra = tracked[3 * models + i] != 0;
			if ((extra || occupied(tracked)) != occupied(full) || (extra && occupied(tracked))) {
				std::fprintf(stderr, "Wrong full-detail occupancy in trial %u model %u\n", k, i);
				return 1;
			}
			guarded += extra;
			culled += !occupied(full);
		}
	}
	// Test a maximum camera displacement, opposite 64-unit offsets
	// between the eye and frame constants, and a rotating clip plane.
	std::array<Float4, 64> frame{};
	auto eye = buffer(sizeof(frame), D3D11_BIND_CONSTANT_BUFFER, 0, 0);
	context->CSSetConstantBuffers(12, 1, eye.GetAddressOf());
	UINT rejected = 0, retained = 0, attached = 0;
	for (UINT k = 0; k < trials; ++k) {
		const float sign = k % 2 ? -1.f : 1.f;
		const float angle = k * 0.21f;
		Params full{};
		full.planes[k % 6] = { std::cos(angle), std::sin(angle), 0, 10000.f };
		full.limits[1] = 8192.f * 8192.f;
		full.grid = { 5u, 2u, 5u, 1u };
		full.mask[0] = 0x1ffffffu;
		Params original = full;
		original.limits[0] = 92000.f * 92000.f;
		original.limits[3] = 8.f;
		frame[40][0] = -64.f * sign;
		context->UpdateSubresource(eye.Get(), 0, nullptr, &frame, 0, 0);
		const auto exact = dispatch(reference.Get(), original);
		original.mask[3] |= 16u;
		original.landmark[2] = original.landmark[0];
		original.landmark[3] = full.limits[3];
		const auto tracked = dispatch(current.Get(), original);
		if (tracked.back() != 3u || !std::equal(exact.begin(), exact.begin() + 3 * models, tracked.begin()))
			return 1;

		const float turn = angle + 0.119f * sign;
		full.planes[k % 6] = { std::cos(turn), std::sin(turn), 0, 9840.f };
		frame[40][0] = 160.f * sign;
		context->UpdateSubresource(eye.Get(), 0, nullptr, &frame, 0, 0);
		for (const bool crossing : { false, true }) {
			if (crossing)
				full.grid[3] = 0u;
			const auto moved = dispatch(reference.Get(), full);
			for (UINT i = 0; i < models; ++i) {
				const auto empty = [i](const auto& counts) {
					return (counts[3 * i] | counts[3 * i + 1] | counts[3 * i + 2]) == 0;
				};
				const UINT flags = tracked[3 * models + i];
				const bool skip = empty(tracked) && (flags & (crossing ? 7u : 3u)) == 0;
				if (skip && !empty(moved)) {
					std::fprintf(stderr, "Missed moving model %u in trial %u, changing grid %d\n", i, k, int(crossing));
					return 1;
				}
				rejected += skip;
				retained += !skip && !empty(moved) && empty(tracked);
				attached += (flags & 4u) != 0;
			}
		}
	}
	std::printf("%u moving comparisons, %u rejected, %u retained, %u cell guards\n",
		2 * trials * models, rejected, retained, attached);
	if (!rejected || !retained || !attached)
		return 1;
	std::printf("%u model comparisons, %u guarded, %u empty at full detail\n", trials * models, guarded, culled);
	return guarded == 0 || culled == 0;
}
