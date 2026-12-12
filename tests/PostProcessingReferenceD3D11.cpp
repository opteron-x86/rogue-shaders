// cl /std:c++20 /EHsc PostProcessingReferenceD3D11.cpp d3d11.lib dxguid.lib
#define NOMINMAX
#include "../src/Features/PostProcessing/ReferenceFrame.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

static unsigned allocations = 0;

void Util::SetResourceName(ID3D11DeviceChild*, const char*, ...)
{
	++allocations;
}

namespace
{
	void Check(bool ok, const char* stage)
	{
		if (!ok) {
			std::fprintf(stderr, "Failed %s\n", stage);
			std::exit(1);
		}
	}

	struct Fixture
	{
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;

		Fixture()
		{
			for (auto driver : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP })
				if (SUCCEEDED(D3D11CreateDevice(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put())))
					return;
			Check(false, "D3D11CreateDevice");
		}

		winrt::com_ptr<ID3D11Texture2D> Make(DXGI_FORMAT format, unsigned width = 5, unsigned array = 1)
		{
			D3D11_TEXTURE2D_DESC desc{ width, 3, 2, array, format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
			winrt::com_ptr<ID3D11Texture2D> texture;
			Check(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, texture.put())), "render target");
			return texture;
		}

		unsigned Bytes(DXGI_FORMAT format) const
		{
			return format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? 8 : 4;
		}

		void Fill(ID3D11Texture2D* target, unsigned char fill)
		{
			D3D11_TEXTURE2D_DESC desc;
			target->GetDesc(&desc);
			const auto pitch = desc.Width * Bytes(desc.Format);
			std::vector<unsigned char> data(pitch * desc.Height, fill);
			context->UpdateSubresource(target, 0, nullptr, data.data(), pitch, 0);
		}

		void Verify(ID3D11Texture2D* target, unsigned width, unsigned char left, unsigned char right)
		{
			D3D11_TEXTURE2D_DESC desc;
			target->GetDesc(&desc);
			desc.MipLevels = 1;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.BindFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			Check(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, staging.put())), "readback staging");
			context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, target, 0, nullptr);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			Check(SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)), "readback");
			for (unsigned y = 0; y < desc.Height; ++y) {
				auto* row = static_cast<unsigned char*>(mapped.pData) + mapped.RowPitch * y;
				for (unsigned x = 0; x < desc.Width * Bytes(desc.Format); ++x)
					Check(row[x] == (x < width * Bytes(desc.Format) ? left : right), "exact split bytes");
			}
			context->Unmap(staging.get(), 0);
		}
	};
}

int main()
{
	Fixture gpu;
	PostProcessingReference reference;
	constexpr DXGI_FORMAT formats[] = {
		DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R11G11B10_FLOAT,
		DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM,
		DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM,
		DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_TYPELESS
	};
	for (auto format : formats) {
		const auto before = allocations;
		auto output = gpu.Make(format);
		auto* target = output.get();
		auto apply = [&](unsigned frame, unsigned char fill) {
			gpu.Fill(target, fill);
			reference.Apply(gpu.context.get(), target, frame);
			reference.EndFrame(frame);
		};
		apply(0, 1);
		Check(!reference.Active() && allocations == before, "idle path");
		reference.Request(0);
		reference.EndFrame(0);
		apply(1, 2);
		Check(reference.Held(), "next processed frame");
		gpu.Verify(target, 0, 0, 2);
		reference.split = 50;
		apply(2, 3);
		gpu.Verify(target, 3, 2, 3);
		reference.split = 0;
		apply(3, 4);
		gpu.Verify(target, 0, 0, 4);
		reference.split = 100;
		apply(4, 5);
		gpu.Verify(target, 5, 2, 0);
		Check(allocations == before + 1, "one texture while held");
		reference.Request(4);
		apply(5, 6);
		reference.split = 20;
		apply(6, 7);
		gpu.Verify(target, 1, 6, 7);
		reference.Clear();
		apply(7, 8);
		gpu.Verify(target, 0, 0, 8);
		Check(!reference.Active() && allocations == before + 2, "clear and replacement");
	}

	Fixture second;
	auto output = gpu.Make(DXGI_FORMAT_R8G8B8A8_UNORM);
	auto hold = [&] {
		reference.Request(10);
		gpu.Fill(output.get(), 2);
		reference.Apply(gpu.context.get(), output.get(), 11);
		Check(reference.Held(), "hold");
	};
	hold();
	reference.EndFrame(12);
	Check(!reference.Active(), "missed post pass");
	hold();
	reference.Apply(gpu.context.get(), output.get(), 14);
	Check(!reference.Active(), "frame gap");
	hold();
	reference.Apply(gpu.context.get(), gpu.Make(DXGI_FORMAT_R8G8B8A8_UNORM, 6).get(), 12);
	Check(!reference.Active(), "resize");
	hold();
	reference.Apply(gpu.context.get(), gpu.Make(DXGI_FORMAT_B8G8R8A8_UNORM).get(), 12);
	Check(!reference.Active(), "format change");
	hold();
	auto other = second.Make(DXGI_FORMAT_R8G8B8A8_UNORM);
	second.Fill(other.get(), 4);
	reference.Apply(second.context.get(), other.get(), 12);
	second.Verify(other.get(), 0, 0, 4);
	Check(!reference.Active(), "device change");
	reference.Request(15);
	reference.Apply(gpu.context.get(), gpu.Make(DXGI_FORMAT_R8G8B8A8_UNORM, 5, 2).get(), 16);
	Check(!reference.Active() && reference.Failed(), "array rejection");
	std::puts("PASS 11 formats, mips, split, replace, clear, stale frames, resize, format/device and array guards");
}
