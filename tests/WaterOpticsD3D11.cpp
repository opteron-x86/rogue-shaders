// Run from the assembled Data/Shaders folder.
// cl /std:c++20 /EHsc WaterOpticsD3D11.cpp d3d11.lib d3dcompiler.lib
#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>

namespace
{
	using Microsoft::WRL::ComPtr;

	void Require(HRESULT hr)
	{
		if (FAILED(hr)) {
			std::fprintf(stderr, "D3D error 0x%08lx\n", static_cast<unsigned long>(hr));
			std::exit(1);
		}
	}

	// Linear scene, looking along +Y, Z up. Stub only the engine state.
	constexpr char source[] = R"(
#include "Common/Game.hlsli"
struct Config { uint flags; float waterClarity; };
static const Config WaterSWEParams[1] = { { 1u, 4.1 } };
namespace WaterEffects { static const uint SWE_FLAG_IN_INTERIOR = 8; }
namespace Permutation {
    static const uint PixelShaderDescriptor = 0;
    namespace WaterFlags { static const uint Interior = 1; }
}
namespace SharedData {
    struct Settings { bool EnableWater; };
    static const Settings enbSettings = {false};
}
namespace FrameBuffer {
    static const float4x4 CameraViewProj = float4x4(
        1,0,0,0, 0,0,1.78,0, 0,0,0,1, 0,1,0,0);
}
namespace ColorManagement {
    float3 LinearToScene(float3 x) { return x; }
    float3 SceneToLinear(float3 x) { return x; }
}
#include "WaterEffects/WaterOptics.hlsli"

RWBuffer<uint> status : register(u0);
[numthreads(8,8,1)]
void main(uint2 id : SV_DispatchThreadID)
{
    float2 uv = (float2(id) + 0.5) / 512.0;
    float z = exp2(-2.0 + 16.0 * uv.x);
    float d = exp2(-5.0 + 18.0 * uv.y);
    float3 n = normalize(float3(uv - 0.5, 0.6));
    float3 incident = normalize(float3(uv.x * 2.0 - 1.0, 1.0, -uv.y));
    float3 flat = WaterEffects::TransmittedRay(incident, float3(0,0,1));
    float3 ray = WaterEffects::TransmittedRay(incident, n);
    float2 pos = WaterEffects::BedUV(uv, ray, z, d);
    uint failures = 0;
    if (!all(isfinite(ray)) || ray.z >= 0 || abs(length(ray) - 1) > 1e-4 ||
        length(flat.xy * 1.33468 - incident.xy) > 1e-4) failures |= 1;
    if (!all(isfinite(pos)) || any(abs(pos - uv) > min(uv, 1 - uv) / 3.0 + 1e-6))
        failures |= 2;
    if (any(abs(WaterEffects::BedUV(uv, ray, z, 0) - uv) > 1e-6)) failures |= 4;
    float3 transmission = WaterEffects::ThroughWater(1, 0, d, -ray.z);
    float path = d * GAME_UNIT_TO_M / max(0.45, -ray.z);
    float3 expected = exp(-path * float3(1.60, 1.0, 0.97) / 4.1);
    if (!all(isfinite(transmission)) || any(abs(transmission - expected) > 1e-5)) failures |= 8;
    if (any(abs(WaterEffects::ThroughWater(uv.x, uv.x, d, -ray.z) - uv.x) > 1e-5))
        failures |= 16;
    // A distant bed seen at grazing incidence must still move vertically
    // with the slope. Saturating projected Y used to lock it to one row.
    float3 eye = normalize(float3((uv.x - 0.5) * 0.33, 1, -0.08 - uv.y * 0.21));
    float3 a = WaterEffects::TransmittedRay(eye, normalize(float3(0, 0.18, 1)));
    float3 b = WaterEffects::TransmittedRay(eye, normalize(float3(0, -0.18, 1)));
    float2 p = 0.5 + float2(0.5, -0.89) * eye.xz / eye.y;
    float bank = 180.0 + 220.0 * uv.x;
    if (abs(WaterEffects::BedUV(p, a, bank, 256).y -
            WaterEffects::BedUV(p, b, bank, 256).y) < 2.0 / 1440.0) failures |= 32;
    status[id.y * 512 + id.x] = failures;
}
)";
}

int main()
{
	ComPtr<ID3DBlob> code, errors;
	auto hr = D3DCompile(source, sizeof(source) - 1, "test.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
		"main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (FAILED(hr) && errors)
		std::fprintf(stderr, "%s", static_cast<const char*>(errors->GetBufferPointer()));
	Require(hr);
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> ctx;
	Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx));
	ComPtr<ID3D11ComputeShader> shader;
	Require(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
	constexpr UINT cases = 512 * 512;
	D3D11_BUFFER_DESC desc{ cases * sizeof(UINT), D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS };
	ComPtr<ID3D11Buffer> buffer, readback;
	Require(device->CreateBuffer(&desc, nullptr, &buffer));
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	Require(device->CreateBuffer(&desc, nullptr, &readback));

	D3D11_UNORDERED_ACCESS_VIEW_DESC view{ DXGI_FORMAT_R32_UINT, D3D11_UAV_DIMENSION_BUFFER };
	view.Buffer.NumElements = cases;
	ComPtr<ID3D11UnorderedAccessView> output;
	Require(device->CreateUnorderedAccessView(buffer.Get(), &view, &output));
	constexpr UINT sentinel[4] = { ~0u, ~0u, ~0u, ~0u };
	ctx->ClearUnorderedAccessViewUint(output.Get(), sentinel);
	ctx->CSSetShader(shader.Get(), nullptr, 0);
	ctx->CSSetUnorderedAccessViews(0, 1, output.GetAddressOf(), nullptr);
	ctx->Dispatch(64, 64, 1);
	ctx->CopyResource(readback.Get(), buffer.Get());
	D3D11_MAPPED_SUBRESOURCE mapped{};
	Require(ctx->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped));
	auto* results = static_cast<const UINT*>(mapped.pData);
	UINT bad = 0, flags = 0;
	for (UINT i = 0; i < cases; ++i) {
		bad += results[i] != 0;
		flags |= results[i];
	}
	ctx->Unmap(readback.Get(), 0);
	std::printf("Water optics: %u/%u failed (mask 0x%x)\n", bad, cases, flags);
	return bad ? 1 : 0;
}
