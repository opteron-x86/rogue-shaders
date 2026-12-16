#pragma once

#include <d3d11.h>
#include <winrt/base.h>

namespace SparseVolumetricsDetail
{
	// Intercepting a single particle pass must not invalidate the game's
	// state cache. Save exactly the bindings changed by the instanced draw.
	// Keep the current targets, depth surface and camera viewport bound.
	struct SavedFlamePass
	{
		ID3D11DeviceContext* ctx;
		winrt::com_ptr<ID3D11InputLayout> layout;
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11GeometryShader> gs;
		winrt::com_ptr<ID3D11HullShader> hs;
		winrt::com_ptr<ID3D11DomainShader> ds;
		winrt::com_ptr<ID3D11PixelShader> ps;
		winrt::com_ptr<ID3D11Buffer> vsCB;
		winrt::com_ptr<ID3D11Buffer> psCB;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		winrt::com_ptr<ID3D11BlendState> blend;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		winrt::com_ptr<ID3D11DepthStencilState> depth;
		ID3D11ShaderResourceView* views[3]{};
		float factors[4]{};
		UINT mask = 0;
		UINT stencil = 0;

		explicit SavedFlamePass(ID3D11DeviceContext* a_ctx) : ctx(a_ctx)
		{
			ctx->IAGetInputLayout(layout.put());
			ctx->IAGetPrimitiveTopology(&topology);
			ctx->VSGetShader(vs.put(), nullptr, nullptr);
			ctx->GSGetShader(gs.put(), nullptr, nullptr);
			ctx->HSGetShader(hs.put(), nullptr, nullptr);
			ctx->DSGetShader(ds.put(), nullptr, nullptr);
			ctx->PSGetShader(ps.put(), nullptr, nullptr);
			ctx->VSGetConstantBuffers(0, 1, vsCB.put());
			ctx->PSGetConstantBuffers(0, 1, psCB.put());
			ctx->PSGetShaderResources(0, 3, views);
			ctx->PSGetSamplers(0, 1, sampler.put());
			ctx->RSGetState(raster.put());
			ctx->OMGetBlendState(blend.put(), factors, &mask);
			ctx->OMGetDepthStencilState(depth.put(), &stencil);
		}

		~SavedFlamePass()
		{
			auto* vCB = vsCB.get();
			auto* pCB = psCB.get();
			auto* sample = sampler.get();
			ctx->IASetInputLayout(layout.get());
			ctx->IASetPrimitiveTopology(topology);
			ctx->VSSetShader(vs.get(), nullptr, 0);
			ctx->GSSetShader(gs.get(), nullptr, 0);
			ctx->HSSetShader(hs.get(), nullptr, 0);
			ctx->DSSetShader(ds.get(), nullptr, 0);
			ctx->PSSetShader(ps.get(), nullptr, 0);
			ctx->VSSetConstantBuffers(0, 1, &vCB);
			ctx->PSSetConstantBuffers(0, 1, &pCB);
			ctx->PSSetShaderResources(0, 3, views);
			ctx->PSSetSamplers(0, 1, &sample);
			ctx->RSSetState(raster.get());
			ctx->OMSetBlendState(blend.get(), factors, mask);
			ctx->OMSetDepthStencilState(depth.get(), stencil);
			for (auto* view : views)
				if (view)
					view->Release();
		}
	};
}
