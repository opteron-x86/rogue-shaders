#pragma once

#include <algorithm>
#include <cstdint>
#include <d3d11.h>
#include <winrt/base.h>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild* resource, const char* format, ...);
}

/** @brief Render-thread-only comparison of a completed post result with the live result. */
class PostProcessingReference
{
public:
	int split = 50;  // percentage of the image covered from the left

	bool Active() const { return pending || texture; }
	bool Held() const { return static_cast<bool>(texture); }
	bool Failed() const { return failed; }

	/** @brief Replace the held image with the next clean frame, never the current wipe. */
	void Request(uint32_t frame)
	{
		Clear();
		pending = true;
		lastFrame = frame;
	}

	/** @brief Release the only GPU resource. No view or reference to a game target is retained. */
	void Clear()
	{
		texture = nullptr;
		pending = failed = false;
	}

	/** @brief A missed world pass means the pipeline, camera or scene may have changed. */
	void EndFrame(uint32_t frame)
	{
		if (Active() && lastFrame != frame)
			Clear();
	}

	/** @brief Capture or overwrite a region of the unbound, fully processed game target. */
	void Apply(ID3D11DeviceContext* context, ID3D11Texture2D* target, uint32_t frame)
	{
		if (!Active())
			return;
		if (!context || !target || frame - lastFrame > 1u) {
			Clear();
			return;
		}

		D3D11_TEXTURE2D_DESC desc;
		target->GetDesc(&desc);
		winrt::com_ptr<ID3D11Device> device, targetDevice;
		context->GetDevice(device.put());
		target->GetDevice(targetDevice.put());
		if (device != targetDevice || !Supported(desc)) {
			Clear();
			failed = true;
			return;
		}

		lastFrame = frame;
		if (pending) {
			pending = false;
			desc.MipLevels = 1;  // The game target may have a mip chain. Only mip 0 carries the resolved post result.
			desc.BindFlags = desc.CPUAccessFlags = desc.MiscFlags = 0;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.put()))) {
				failed = true;
				return;
			}
			Util::SetResourceName(texture.get(), "PostProcessing::ReferenceFrame");
			context->CopySubresourceRegion(texture.get(), 0, 0, 0, 0, target, 0, nullptr);
			return;
		}

		D3D11_TEXTURE2D_DESC held;
		texture->GetDesc(&held);
		winrt::com_ptr<ID3D11Device> heldDevice;
		texture->GetDevice(heldDevice.put());
		if (device != heldDevice || desc.Width != held.Width || desc.Height != held.Height || desc.Format != held.Format) {
			Clear();
			return;
		}

		const auto width = (desc.Width * std::clamp(split, 0, 100) + 50u) / 100u;
		if (width) {
			const D3D11_BOX box{ 0, 0, 0, width, desc.Height, 1 };
			context->CopySubresourceRegion(target, 0, 0, 0, 0, texture.get(), 0, &box);
		}
	}

private:
	static bool Supported(const D3D11_TEXTURE2D_DESC& desc)
	{
		if (desc.Usage != D3D11_USAGE_DEFAULT || desc.ArraySize != 1 ||
			desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0)
			return false;
		switch (desc.Format) {
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
			return true;
		default:
			return false;
		}
	}

	winrt::com_ptr<ID3D11Texture2D> texture;
	uint32_t lastFrame = 0;
	bool pending = false;
	bool failed = false;
};
