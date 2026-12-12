// Run from assembled Data/Shaders. Build with cl /std:c++20 /EHsc NativeEmittersD3D11.cpp d3d11.lib d3dcompiler.lib dxguid.lib
#define NOMINMAX
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string_view>

namespace
{
	using Microsoft::WRL::ComPtr;

	void Check(bool a_ok, const char* a_stage)
	{
		if (!a_ok) {
			std::fprintf(stderr, "Failed %s\n", a_stage);
			std::exit(1);
		}
	}

	void Require(HRESULT a_result)
	{
		if (FAILED(a_result)) {
			std::fprintf(stderr, "D3D failure 0x%08lx\n", static_cast<unsigned long>(a_result));
			std::exit(1);
		}
	}

	struct Includes : ID3DInclude
	{
		HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* bytes, UINT* size) noexcept override
		{
			std::ifstream file(name, std::ios::binary | std::ios::ate);
			if (!file)
				return E_FAIL;
			*size = static_cast<UINT>(file.tellg());
			auto* data = new char[*size];
			file.seekg(0).read(data, *size);
			*bytes = data;
			return S_OK;
		}

		HRESULT STDMETHODCALLTYPE Close(LPCVOID bytes) noexcept override
		{
			delete[] static_cast<const char*>(bytes);
			return S_OK;
		}
	};

	ComPtr<ID3DBlob> Compile(std::string_view a_source, const char* a_entry, const char* a_target)
	{
		Includes includes;
		ComPtr<ID3DBlob> code, errors;
		const auto result = D3DCompile(a_source.data(), a_source.size(), "native-emitter-test", nullptr, &includes,
			a_entry, a_target, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (FAILED(result) && errors)
			std::fprintf(stderr, "%s", static_cast<const char*>(errors->GetBufferPointer()));
		Require(result);
		return code;
	}

	void CheckBuffer(ID3DBlob& a_code, unsigned a_slot, unsigned a_size, std::string_view a_member, unsigned a_offset)
	{
		ComPtr<ID3D11ShaderReflection> reflection;
		Require(D3DReflect(a_code.GetBufferPointer(), a_code.GetBufferSize(), IID_PPV_ARGS(&reflection)));
		D3D11_SHADER_DESC shader{};
		Require(reflection->GetDesc(&shader));
		for (unsigned i = 0; i < shader.BoundResources; ++i) {
			D3D11_SHADER_INPUT_BIND_DESC input{};
			Require(reflection->GetResourceBindingDesc(i, &input));
			if (input.Type != D3D_SIT_CBUFFER || input.BindPoint != a_slot)
				continue;
			const auto buffer = reflection->GetConstantBufferByName(input.Name);
			D3D11_SHADER_BUFFER_DESC desc{};
			Require(buffer->GetDesc(&desc));
			Check(desc.Size == a_size, "constant buffer size");
			for (unsigned j = 0; j < desc.Variables; ++j) {
				D3D11_SHADER_VARIABLE_DESC variable{};
				Require(buffer->GetVariableByIndex(j)->GetDesc(&variable));
				if (std::string_view(variable.Name).ends_with(a_member)) {
					Check(variable.StartOffset == a_offset, "constant buffer member offset");
					return;
				}
			}
		}
		Check(false, "reflected constant buffer binding");
	}

	using Vector = std::array<float, 4>;

	struct Constants
	{
		unsigned int count = 32, enabled = 1;
		float intensity = 1;
		unsigned int mask = 1u << 31;
		Vector planes[32 * 3]{};
		Vector bounds[32]{};
	};
	static_assert(sizeof(Constants) == 2064);

	constexpr auto testShader = R"(
#define CSHADER
#define LIGHT_LIMIT_FIX
#include "DeferredCompositeCS.hlsl"
RWStructuredBuffer<float4> Results : register(u7);
[numthreads(1, 1, 1)]
void CheckNative(uint3 id : SV_DispatchThreadID)
{
	// Rotated room centered away from the camera. Test the high mask bit, unbounded
	// receivers, both sides of the soft edge, and legacy indices past the native budget.
	float3 origin = float3(7, -3, 0);
	float3 axis = normalize(float3(1, 1, 0));
	Results[0] = float4(
		NativeAreaVisibility(31, origin),
		NativeAreaVisibility(31, origin + 10.2 * axis),
		NativeAreaVisibility(31, origin - 10.5 * axis),
		NativeAreaVisibility(31, origin + float3(0, 0, 120)));
	Results[1] = float4(
		NativeAreaVisibility(0, origin + 15.0 * axis),
		NativeAreaVisibility(0, origin + float3(0, 0, 120)),
		NativeAreaVisibility(32, origin + float3(0, 0, 120)),
		NativeAreaVisibility(255, origin));

	// A finite wall crossing the ray 20 units from the emitter. Check the front,
	// contact ramp, side opening and vertical penumbra on a rotated receiver.
	const float3 light = float3(7, -3, 20);
	const float3 u = normalize(float3(-1, 1, 0));
	const float3 behind = light + 40 * axis;
	Results[2] = float4(
		NativeAreaVisibility(1, light + 10 * axis),
		NativeAreaVisibility(1, light + 20 * axis),
		NativeAreaVisibility(1, light + 24 * axis),
		NativeAreaVisibility(1, behind));
	Results[3] = float4(
		NativeAreaVisibility(1, behind + 18 * u),
		NativeAreaVisibility(1, behind + 20 * u),
		NativeAreaVisibility(1, behind + 22 * u),
		NativeAreaVisibility(1, light - 40 * axis));
	Results[4] = float4(
		NativeAreaVisibility(1, behind + float3(0, 0, 20)),
		NativeAreaVisibility(1, behind + float3(0, 0, 30)),
		NativeAreaVisibility(1, behind + float3(0, 0, 35)),
		NativeAreaVisibility(2, behind + float3(120, 0, -35)));
})";
}

int main()
{
	const auto ps = Compile("#define PSHADER\n#define LIGHT_LIMIT_FIX\n#define ENABLE_LL\n#define DEFERRED\n#include \"Lighting.hlsl\"\n", "main", "ps_5_0");
	CheckBuffer(*ps.Get(), 3, 1248, "NativeWindowDelta", 1232);
	const auto cs = Compile(testShader, "CheckNative", "cs_5_0");
	CheckBuffer(*cs.Get(), 0, sizeof(Constants), "NativeLightBounds", 1552);

	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
	ComPtr<ID3D11ComputeShader> shader;
	Require(device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &shader));
	context->CSSetShader(shader.Get(), nullptr, 0);

	ComPtr<ID3D11Buffer> constants, output, staging;
	ComPtr<ID3D11UnorderedAccessView> view;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(Constants);
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	Require(device->CreateBuffer(&desc, nullptr, &constants));
	context->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
	desc.ByteWidth = 5 * sizeof(Vector);
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	desc.StructureByteStride = sizeof(Vector);
	Require(device->CreateBuffer(&desc, nullptr, &output));
	Require(device->CreateUnorderedAccessView(output.Get(), nullptr, &view));
	context->CSSetUnorderedAccessViews(7, 1, view.GetAddressOf(), nullptr);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	Require(device->CreateBuffer(&desc, nullptr, &staging));

	Constants values{};
	const float k = std::sqrt(0.5f);
	values.planes[93] = { k / 10, k / 10, 0, -4 * k / 10 };
	values.planes[94] = { -k / 20, k / 20, 0, 10 * k / 20 };
	values.planes[95] = { 0, 0, 1.0f / 100, 0 };
	values.bounds[0] = values.bounds[1] = values.bounds[31] = { 7, -3, 20, 76 * 76 };
	values.planes[3] = values.planes[6] = { k / 20, k / 20, 0, 0.065f };
	values.planes[4] = values.planes[7] = { -k / 10, k / 10, 0, 2.5f };
	values.planes[5] = { 0, 0, 1.0f / 15, 1 };
	// Slot 2 translates the camera for the same test, with partial plank transmission.
	values.planes[8] = { 0, 0, 1.0f / 15, 0.88f };
	values.bounds[2] = { 127, -3, -15, 76 * 76 };
	constexpr std::array<float, 20> expected{ 1, 0.5f, 0, 0, 1, 0, 1, 1, 1, 1, 0.5f, 0, 0, 0.5f, 1, 1, 0, 0.5f, 1, 0.12f };
	for (bool legacy : { false, true }) {
		if (legacy) {
			values = {};
			values.mask = 0;
			values.count = 256;
		}
		context->UpdateSubresource(constants.Get(), 0, nullptr, &values, 0, 0);
		context->Dispatch(1, 1, 1);
		context->CopyResource(staging.Get(), output.Get());
		D3D11_MAPPED_SUBRESOURCE read{};
		Require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &read));
		const auto* result = static_cast<const float*>(read.pData);
		for (size_t i = 0; i < expected.size(); ++i)
			Check(std::abs(result[i] - (legacy ? 1.0f : expected[i])) < 0.0001f, "room visibility");
		context->Unmap(staging.Get(), 0);
	}
	std::puts("D3D11 native light bindings, room edges, panel shadows, reach and standard catalog passed");
}
