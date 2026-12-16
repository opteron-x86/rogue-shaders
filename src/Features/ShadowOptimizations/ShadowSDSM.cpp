#include "ShadowSDSM.h"

#include "HiZPyramid.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

bool ShadowSDSM::Initialize()
{
	auto* device = globals::d3d::device;
	shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
		L"Data\\Shaders\\ShadowOptimizations\\SDSMReduceCS.hlsl", {}, "cs_5_0")));
	if (!shader)
		return false;
	Util::SetResourceName(shader.get(), "ShadowSDSM::Reduce CS");

	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(ShadowSplits::Range);
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	DX::ThrowIfFailed(device->CreateBuffer(&desc, nullptr, result.put()));
	Util::SetResourceName(result.get(), "ShadowSDSM::DepthRange");
	D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
	view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	view.Format = DXGI_FORMAT_R32G32_FLOAT;
	view.Buffer.NumElements = 1;
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(result.get(), &view, output.put()));
	Util::SetResourceName(output.get(), "ShadowSDSM::DepthRange UAV");

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (UINT i = 0; i < ring.size(); ++i) {
		DX::ThrowIfFailed(device->CreateBuffer(&desc, nullptr, ring[i].staging.put()));
		Util::SetResourceName(ring[i].staging.get(), "ShadowSDSM::Readback %u", i);
	}
	return true;
}

void ShadowSDSM::ResetHistory()
{
	measured = {};
	history = {};
	for (auto& slot : ring)
		slot.discard = slot.pending;
}

void ShadowSDSM::Reduce()
{
	auto* ctx = globals::d3d::context;
	const auto* pyramid = globals::hiZPyramid;
	auto* input = pyramid ? pyramid->GetSRV() : nullptr;
	if (!input || pyramid->GetMipCount() < 3 || !globals::state->sharedDataCB) {
		ResetHistory();
		return;
	}
	if (failed)
		return;
	if (!shader) {
		try {
			failed = !Initialize();
		} catch (const std::exception& e) {
			logger::warn("[Shadow SDSM] Reduction unavailable: {}", e.what());
			failed = true;
		}
		if (failed)
			return;
	}

	auto& slot = ring[cursor];
	if (slot.pending) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = ctx->Map(slot.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
			return;  // Drop this submission, never overwrite a busy slot.
		if (FAILED(hr)) {
			failed = true;
			ResetHistory();
			return;
		}
		ShadowSplits::Range sample{};
		std::memcpy(&sample, mapped.pData, sizeof(sample));
		ctx->Unmap(slot.staging.get(), 0);
		if (!slot.discard && sample.maxZ >= sample.minZ && sample.minZ > 0 && std::isfinite(sample.maxZ)) {
			measured = sample;
			history.Update(sample);
		}
	}

	winrt::com_ptr<ID3D11ComputeShader> previous;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	winrt::com_ptr<ID3D11Buffer> cb;
	ctx->CSGetShader(previous.put(), nullptr, nullptr);
	ctx->CSGetShaderResources(0, 1, srv.put());
	ctx->CSGetUnorderedAccessViews(0, 1, uav.put());
	ctx->CSGetConstantBuffers(5, 1, cb.put());
	auto* shared = globals::state->sharedDataCB->CB();
	ctx->CSSetShader(shader.get(), nullptr, 0);
	ctx->CSSetConstantBuffers(5, 1, &shared);
	ctx->CSSetShaderResources(0, 1, &input);
	auto* target = output.get();
	ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
	ctx->Dispatch(1, 1, 1);
	target = uav.get();
	input = srv.get();
	shared = cb.get();
	ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
	ctx->CSSetShaderResources(0, 1, &input);
	ctx->CSSetConstantBuffers(5, 1, &shared);
	ctx->CSSetShader(previous.get(), nullptr, 0);
	ctx->CopyResource(slot.staging.get(), result.get());
	slot.pending = true;
	slot.discard = false;
	cursor = (cursor + 1) % ring.size();
}

bool ShadowSDSM::Override(RE::BSShadowDirectionalLight* light, const RE::NiCamera* view, float* starts, float* ends, float lambda) const
{
	auto& maps = light->GetRuntimeData().shadowmapDescriptors;
	const auto count = std::min({ light->shadowMapCount, maps.size(), 3u });
	if (!history.stable.maxZ || !view || count < 2)
		return false;
	const auto& vf = view->GetRuntimeData2().viewFrustum;
	static const auto* distance = reinterpret_cast<const float*>(REL::RelocationID(528314, 415263).address());
	const float engineEnd = ends[count - 1];
	const float shadowDistance = (engineEnd > vf.fNear + 1.0f && std::isfinite(engineEnd)) ? std::min(*distance, engineEnd) : *distance;
	const auto splits = ShadowSplits::Practical(history.stable, vf.fNear, shadowDistance, lambda, count);
	if (!splits.end[0] || vf.bOrtho)
		return false;

	// SetFrameCamera has already constructed the ortho cameras. Moving receiver
	// boundaries alone would sample the wrong slice and buy no texel density.
	// Fit a rotation-invariant sphere to each new view interval and retain
	// Skyrim's sunward depth extent for off-screen casters.
	const float x = std::max(std::abs(vf.fLeft), std::abs(vf.fRight));
	const float y = std::max(std::abs(vf.fTop), std::abs(vf.fBottom));
	const float slopeSq = x * x + y * y;
	if (!(slopeSq > 0 && slopeSq < 100))
		return false;
	const auto& axes = view->world.rotate.entry;
	const RE::NiPoint3 forward{ axes[0][0], axes[1][0], axes[2][0] };
	// Validate all descriptors before committing any changes.
	for (uint32_t i = 0; i < count; ++i) {
		const auto* camera = maps[i].camera.get();
		if (!camera || !camera->GetRuntimeData2().viewFrustum.bOrtho)
			return false;
		const auto& m = maps[i].lightTransform;
		if (!(std::abs(m.m[3][3] - 1.0f) < 0.001f && std::abs(camera->GetRuntimeData().worldToCam[3][3] - 1.0f) < 0.001f))
			return false;
	}

	for (uint32_t i = 0; i < count; ++i) {
		const float a = splits.start[i], b = splits.end[i];
		const auto [centerDepth, extent] = ShadowSplits::Fit(a, b, slopeSq);
		const auto center = view->world.translate + forward * centerDepth;

		auto& desc = maps[i];
		auto& camera = *desc.camera;
		const auto& r = camera.world.rotate.entry;
		const RE::NiPoint3 right{ r[0][2], r[1][2], r[2][2] };
		const RE::NiPoint3 up{ r[0][1], r[1][1], r[2][1] };
		const auto shift = center - camera.world.translate;
		camera.world.translate += right * right.Dot(shift) + up * up.Dot(shift);
		if (!camera.parent)
			camera.local.translate = camera.world.translate;
		auto& ortho = camera.GetRuntimeData2().viewFrustum;
		ortho.fRight = ortho.fTop = extent;
		ortho.fLeft = ortho.fBottom = -extent;
		auto& w2c = camera.GetRuntimeData().worldToCam;
		auto& m = desc.lightTransform;
		for (int j = 0; j < 3; ++j) {
			w2c[0][j] = r[j][2] / extent;
			w2c[1][j] = r[j][1] / extent;
			m.m[j][0] = 0.5f * w2c[0][j];
			m.m[j][1] = -0.5f * w2c[1][j];
		}
		w2c[0][3] = -right.Dot(camera.world.translate) / extent;
		w2c[1][3] = -up.Dot(camera.world.translate) / extent;
		m.m[3][0] = 0.5f + 0.5f * w2c[0][3];
		m.m[3][1] = 0.5f - 0.5f * w2c[1][3];
		Util::ComputeFrustumPlanes(desc.clipPlanes, ortho, camera.world, 2.0f);
		starts[i] = a;
		ends[i] = b;
	}
	return true;
}
