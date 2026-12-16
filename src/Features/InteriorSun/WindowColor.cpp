#include "WindowColor.h"

#include "Utils/D3D.h"

namespace InteriorSunWindows
{
	std::optional<bool> ColorClassifier::Check(ID3D11ShaderResourceView* diffuse)
	{
		auto* device = globals::d3d::device;
		auto* ctx = globals::d3d::context;
		auto [it, inserted] = probes.try_emplace(diffuse);
		auto& probe = it->second;
		if (!inserted) {
			if (probe.readback) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const auto hr = ctx->Map(probe.readback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
				if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
					return std::nullopt;
				DX::ThrowIfFailed(hr);
				probe.colored = *static_cast<const UINT*>(mapped.pData) != 0;
				ctx->Unmap(probe.readback.get(), 0);
				probe.readback = nullptr;
			}
			return probe.colored;
		}
		probe.source.copy_from(diffuse);
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(UINT);
		if (!shader) {
			shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data\\Shaders\\InteriorSun\\WindowColorCS.hlsl", {}, "cs_5_0")));
			if (!shader)
				throw std::runtime_error("WindowColorCS unavailable");
			Util::SetResourceName(shader.get(), "InteriorSun::ClassifyWindow CS");
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			DX::ThrowIfFailed(device->CreateBuffer(&desc, nullptr, result.put()));
			Util::SetResourceName(result.get(), "InteriorSun::ColorVote");
			D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			view.Buffer.NumElements = 1;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(result.get(), &view, output.put()));
			Util::SetResourceName(output.get(), "InteriorSun::ColorVote UAV");
		}
		desc.BindFlags = 0;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		DX::ThrowIfFailed(device->CreateBuffer(&desc, nullptr, probe.readback.put()));
		Util::SetResourceName(probe.readback.get(), "InteriorSun::ColorVote Readback");

		winrt::com_ptr<ID3D11ComputeShader> previous;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		ctx->CSGetShader(previous.put(), nullptr, nullptr);
		ctx->CSGetShaderResources(0, 1, srv.put());
		ctx->CSGetUnorderedAccessViews(0, 1, uav.put());
		auto* target = output.get();
		ctx->CSSetShader(shader.get(), nullptr, 0);
		ctx->CSSetShaderResources(0, 1, &diffuse);
		ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
		ctx->Dispatch(1, 1, 1);
		target = uav.get();
		auto* source = srv.get();
		ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
		ctx->CSSetShaderResources(0, 1, &source);
		ctx->CSSetShader(previous.get(), nullptr, 0);
		ctx->CopyResource(probe.readback.get(), result.get());
		return std::nullopt;
	}

	bool ColorMap::Initialize(const wchar_t* path)
	{
		auto* device = globals::d3d::device;
		shader.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(path, {}, "ps_5_0", "TransmittancePS")));
		if (!shader)
			return false;
		Util::SetResourceName(shader.get(), "InteriorSun::Transmittance PS");

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = size;
		desc.ArraySize = 2;
		desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		texture = std::make_unique<Texture2D>(desc, "InteriorSun::Transmittance");
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srv.Format = desc.Format;
		srv.Texture2DArray.ArraySize = desc.ArraySize;
		srv.Texture2DArray.MipLevels = 1;
		texture->CreateSRV(srv);
		for (UINT i = 0; i < targets.size(); ++i) {
			D3D11_RENDER_TARGET_VIEW_DESC rtv{};
			rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			rtv.Format = desc.Format;
			rtv.Texture2DArray.FirstArraySlice = i;
			rtv.Texture2DArray.ArraySize = 1;
			DX::ThrowIfFailed(device->CreateRenderTargetView(texture->resource.get(), &rtv, targets[i].put()));
			Util::SetResourceName(targets[i].get(), "InteriorSun::Transmittance %u RTV", i);
		}
		D3D11_BLEND_DESC blend{};
		auto& rt = blend.RenderTarget[0];
		rt.BlendEnable = true;
		rt.SrcBlend = D3D11_BLEND_DEST_COLOR;
		rt.DestBlend = D3D11_BLEND_ZERO;
		rt.BlendOp = D3D11_BLEND_OP_ADD;
		rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
		rt.BlendOpAlpha = D3D11_BLEND_OP_MAX;
		rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(device->CreateBlendState(&blend, multiply.put()));
		Util::SetResourceName(multiply.get(), "InteriorSun::MultiplyTransmittance");
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_NONE;
		rs.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rs, raster.put()));
		Util::SetResourceName(raster.get(), "InteriorSun::TransmittanceRaster");
		return true;
	}

	ID3D11ShaderResourceView* ColorMap::Preview(UINT slice)
	{
		if (!preview) {
			auto desc = texture->desc;
			desc.ArraySize = 1;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			preview = std::make_unique<Texture2D>(desc, "InteriorSun::TransmittancePreview");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Format = desc.Format;
			srv.Texture2D.MipLevels = 1;
			preview->CreateSRV(srv);
		}
		globals::d3d::context->CopySubresourceRegion(preview->resource.get(), 0, 0, 0, 0, texture->resource.get(), slice, nullptr);
		return preview->srv.get();
	}
}
