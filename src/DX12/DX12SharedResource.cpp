#include "DX12SharedResource.h"

#include <cstring>
#include <directx/d3dx12.h>
#include <format>

#include "DX12Bridge.h"
#include "Utils/D3D.h"

namespace
{
	std::wstring ToWideName(std::string_view name)
	{
		if (name.empty()) {
			return L"DX12SharedResource";
		}
		const int needed = MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
		if (needed <= 0) {
			return std::wstring(name.begin(), name.end());
		}
		std::wstring wide(static_cast<size_t>(needed), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), needed);
		return wide;
	}

	DXGI_FORMAT ResolveViewFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R32_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_UNORM;
		case DXGI_FORMAT_R24G8_TYPELESS:
			return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case DXGI_FORMAT_R16G16_TYPELESS:
			return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS:
			return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			return DXGI_FORMAT_R10G10B10A2_UNORM;
		default:
			return format;
		}
	}
}

// ---------------------------------------------------------------------------
// DX12SharedTexture
// ---------------------------------------------------------------------------

DX12SharedTexture::~DX12SharedTexture()
{
	Reset();
}

DX12SharedTexture::DX12SharedTexture(DX12SharedTexture&& a_other) noexcept :
	desc(a_other.desc),
	debugName(std::move(a_other.debugName)),
	currentState(a_other.currentState),
	resource11(std::move(a_other.resource11)),
	srv(std::move(a_other.srv)),
	uav(std::move(a_other.uav)),
	rtv(std::move(a_other.rtv)),
	resource12(std::move(a_other.resource12))
{
	a_other.desc = {};
	a_other.currentState = D3D12_RESOURCE_STATE_COMMON;
}

DX12SharedTexture& DX12SharedTexture::operator=(DX12SharedTexture&& a_other) noexcept
{
	if (this != &a_other) {
		Reset();
		desc = a_other.desc;
		debugName = std::move(a_other.debugName);
		currentState = a_other.currentState;
		resource11 = std::move(a_other.resource11);
		srv = std::move(a_other.srv);
		uav = std::move(a_other.uav);
		rtv = std::move(a_other.rtv);
		resource12 = std::move(a_other.resource12);
		a_other.desc = {};
		a_other.currentState = D3D12_RESOURCE_STATE_COMMON;
	}
	return *this;
}

bool DX12SharedTexture::Create(
	const D3D11_TEXTURE2D_DESC& a_desc,
	std::string_view a_debugName,
	ID3D11Device5* a_d3d11Device,
	ID3D12Device* a_d3d12Device)
{
	Reset();

	auto* bridge = DX12Bridge::GetSingleton();
	ID3D11Device5* dev11 = a_d3d11Device ? a_d3d11Device : bridge->GetD3D11Device5();
	ID3D12Device* dev12 = a_d3d12Device ? a_d3d12Device : bridge->GetDevice();

	if (!dev11 || !dev12) {
		logger::error("[DX12SharedTexture] Cannot create '{}': DX11/DX12 device unavailable", a_debugName);
		return false;
	}

	if (a_desc.Width == 0 || a_desc.Height == 0) {
		logger::error("[DX12SharedTexture] Cannot create '{}': invalid dimensions {}x{}", a_debugName, a_desc.Width, a_desc.Height);
		return false;
	}

	debugName = a_debugName.empty() ? "DX12SharedTexture" : std::string(a_debugName);
	desc = a_desc;
	if (desc.MipLevels == 0) {
		desc.MipLevels = 1;
	}
	if (desc.ArraySize == 0) {
		desc.ArraySize = 1;
	}
	if (desc.SampleDesc.Count == 0) {
		desc.SampleDesc.Count = 1;
	}
	desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	HRESULT hr = dev11->CreateTexture2D(&desc, nullptr, resource11.put());
	if (FAILED(hr) || !resource11) {
		logger::error("[DX12SharedTexture] CreateTexture2D failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		Reset();
		return false;
	}
	Util::SetResourceName(resource11.get(), "%s", debugName.c_str());

	winrt::com_ptr<IDXGIResource1> dxgiResource;
	hr = resource11->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
	if (FAILED(hr) || !dxgiResource) {
		logger::error("[DX12SharedTexture] QueryInterface(IDXGIResource1) failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		Reset();
		return false;
	}

	HANDLE sharedHandle = nullptr;
	hr = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle);
	if (FAILED(hr) || !sharedHandle) {
		logger::error("[DX12SharedTexture] CreateSharedHandle failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		Reset();
		return false;
	}

	hr = dev12->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(resource12.put()));
	CloseHandle(sharedHandle);
	if (FAILED(hr) || !resource12) {
		logger::error("[DX12SharedTexture] ID3D12Device::OpenSharedHandle failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		Reset();
		return false;
	}
	const std::wstring wideName = ToWideName(debugName);
	resource12->SetName(wideName.c_str());

	const DXGI_FORMAT viewFormat = ResolveViewFormat(desc.Format);

	if (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = viewFormat;
		if (desc.ArraySize > 1) {
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MostDetailedMip = 0;
			srvDesc.Texture2DArray.MipLevels = desc.MipLevels;
			srvDesc.Texture2DArray.FirstArraySlice = 0;
			srvDesc.Texture2DArray.ArraySize = desc.ArraySize;
		} else {
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0;
			srvDesc.Texture2D.MipLevels = desc.MipLevels;
		}

		hr = dev11->CreateShaderResourceView(resource11.get(), &srvDesc, srv.put());
		if (FAILED(hr)) {
			logger::error("[DX12SharedTexture] CreateShaderResourceView failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
			Reset();
			return false;
		}
		Util::SetResourceName(srv.get(), "%s SRV", debugName.c_str());
	}

	if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = viewFormat;
		if (desc.ArraySize > 1) {
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.MipSlice = 0;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = desc.ArraySize;
		} else {
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;
		}

		hr = dev11->CreateUnorderedAccessView(resource11.get(), &uavDesc, uav.put());
		if (FAILED(hr)) {
			logger::error("[DX12SharedTexture] CreateUnorderedAccessView failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
			Reset();
			return false;
		}
		Util::SetResourceName(uav.get(), "%s UAV", debugName.c_str());
	}

	if (desc.BindFlags & D3D11_BIND_RENDER_TARGET) {
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = viewFormat;
		if (desc.ArraySize > 1) {
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			rtvDesc.Texture2DArray.MipSlice = 0;
			rtvDesc.Texture2DArray.FirstArraySlice = 0;
			rtvDesc.Texture2DArray.ArraySize = desc.ArraySize;
		} else {
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			rtvDesc.Texture2D.MipSlice = 0;
		}

		hr = dev11->CreateRenderTargetView(resource11.get(), &rtvDesc, rtv.put());
		if (FAILED(hr)) {
			logger::error("[DX12SharedTexture] CreateRenderTargetView failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
			Reset();
			return false;
		}
		Util::SetResourceName(rtv.get(), "%s RTV", debugName.c_str());
	}

	currentState = D3D12_RESOURCE_STATE_COMMON;
	return true;
}

void DX12SharedTexture::Reset()
{
	rtv = nullptr;
	uav = nullptr;
	srv = nullptr;
	resource12 = nullptr;
	resource11 = nullptr;
	desc = {};
	debugName.clear();
	currentState = D3D12_RESOURCE_STATE_COMMON;
}

void DX12SharedTexture::Transition(ID3D12GraphicsCommandList* a_cmdList, D3D12_RESOURCE_STATES a_targetState)
{
	if (!a_cmdList || !resource12 || currentState == a_targetState) {
		return;
	}

	const D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
		resource12.get(),
		currentState,
		a_targetState);
	a_cmdList->ResourceBarrier(1, &barrier);
	currentState = a_targetState;
}

// ---------------------------------------------------------------------------
// DX12SharedBuffer
// ---------------------------------------------------------------------------

DX12SharedBuffer::~DX12SharedBuffer()
{
	Reset();
}

DX12SharedBuffer::DX12SharedBuffer(DX12SharedBuffer&& a_other) noexcept :
	desc(a_other.desc),
	debugName(std::move(a_other.debugName)),
	nativeShared(a_other.nativeShared),
	currentState(a_other.currentState),
	ownerDevice12(std::move(a_other.ownerDevice12)),
	resource11(std::move(a_other.resource11)),
	staging11(std::move(a_other.staging11)),
	srv(std::move(a_other.srv)),
	uav(std::move(a_other.uav)),
	resource12(std::move(a_other.resource12)),
	uploadRing(std::move(a_other.uploadRing)),
	uploadMapped(a_other.uploadMapped),
	uploadIndex(a_other.uploadIndex),
	readbackRing(std::move(a_other.readbackRing)),
	readbackIndex(a_other.readbackIndex),
	lastReadbackIndex(a_other.lastReadbackIndex)
{
	a_other.desc = {};
	a_other.nativeShared = false;
	a_other.currentState = D3D12_RESOURCE_STATE_COMMON;
	a_other.uploadMapped.fill(nullptr);
	a_other.uploadIndex = 0;
	a_other.readbackIndex = 0;
	a_other.lastReadbackIndex = 0;
}

DX12SharedBuffer& DX12SharedBuffer::operator=(DX12SharedBuffer&& a_other) noexcept
{
	if (this != &a_other) {
		Reset();
		desc = a_other.desc;
		debugName = std::move(a_other.debugName);
		nativeShared = a_other.nativeShared;
		currentState = a_other.currentState;
		ownerDevice12 = std::move(a_other.ownerDevice12);
		resource11 = std::move(a_other.resource11);
		staging11 = std::move(a_other.staging11);
		srv = std::move(a_other.srv);
		uav = std::move(a_other.uav);
		resource12 = std::move(a_other.resource12);
		uploadRing = std::move(a_other.uploadRing);
		uploadMapped = a_other.uploadMapped;
		uploadIndex = a_other.uploadIndex;
		readbackRing = std::move(a_other.readbackRing);
		readbackIndex = a_other.readbackIndex;
		lastReadbackIndex = a_other.lastReadbackIndex;

		a_other.desc = {};
		a_other.nativeShared = false;
		a_other.currentState = D3D12_RESOURCE_STATE_COMMON;
		a_other.uploadMapped.fill(nullptr);
		a_other.uploadIndex = 0;
		a_other.readbackIndex = 0;
		a_other.lastReadbackIndex = 0;
	}
	return *this;
}

bool DX12SharedBuffer::Create(
	const Desc& a_desc,
	std::string_view a_debugName,
	ID3D11Device5* a_d3d11Device,
	ID3D12Device* a_d3d12Device)
{
	Reset();

	auto* bridge = DX12Bridge::GetSingleton();
	ID3D11Device5* dev11 = a_d3d11Device ? a_d3d11Device : bridge->GetD3D11Device5();
	ID3D12Device* dev12 = a_d3d12Device ? a_d3d12Device : bridge->GetDevice();

	if (!dev11 || !dev12) {
		logger::error("[DX12SharedBuffer] Cannot create '{}': DX11/DX12 device unavailable", a_debugName);
		return false;
	}

	if (a_desc.byteWidth == 0) {
		logger::error("[DX12SharedBuffer] Cannot create '{}': byteWidth is 0", a_debugName);
		return false;
	}

	if (a_desc.structureByteStride > 0 && (a_desc.byteWidth % a_desc.structureByteStride) != 0) {
		logger::error("[DX12SharedBuffer] Cannot create '{}': byteWidth ({}) is not a multiple of structureByteStride ({})",
			a_debugName, a_desc.byteWidth, a_desc.structureByteStride);
		return false;
	}

	if (a_desc.structureByteStride == 0 && a_desc.allowRawViews && (a_desc.byteWidth % 4) != 0) {
		logger::error("[DX12SharedBuffer] Cannot create '{}': raw buffer byteWidth ({}) must be a multiple of 4",
			a_debugName, a_desc.byteWidth);
		return false;
	}

	desc = a_desc;
	debugName = a_debugName.empty() ? "DX12SharedBuffer" : std::string(a_debugName);
	ownerDevice12.copy_from(dev12);

	const UINT bindFlags =
		(desc.allowSRV ? D3D11_BIND_SHADER_RESOURCE : 0u) |
		(desc.allowUAV ? D3D11_BIND_UNORDERED_ACCESS : 0u);
	UINT viewMiscFlags = 0;
	if (desc.structureByteStride > 0) {
		viewMiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	} else if (desc.allowRawViews) {
		viewMiscFlags |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	}

	HRESULT sharedHr = E_FAIL;
	if (desc.preferNativeShared) {
		D3D11_BUFFER_DESC bufDesc{};
		bufDesc.ByteWidth = desc.byteWidth;
		bufDesc.Usage = D3D11_USAGE_DEFAULT;
		bufDesc.BindFlags = bindFlags;
		bufDesc.CPUAccessFlags = 0;
		bufDesc.MiscFlags = viewMiscFlags | D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		bufDesc.StructureByteStride = desc.structureByteStride;

		sharedHr = dev11->CreateBuffer(&bufDesc, nullptr, resource11.put());
		if (SUCCEEDED(sharedHr) && resource11) {
			winrt::com_ptr<IDXGIResource1> dxgiResource;
			sharedHr = resource11->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
			if (SUCCEEDED(sharedHr) && dxgiResource) {
				HANDLE sharedHandle = nullptr;
				sharedHr = dxgiResource->CreateSharedHandle(
					nullptr,
					DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
					nullptr,
					&sharedHandle);
				if (SUCCEEDED(sharedHr) && sharedHandle) {
					sharedHr = dev12->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(resource12.put()));
					CloseHandle(sharedHandle);
				}
			}
		}

		if (SUCCEEDED(sharedHr) && resource11 && resource12) {
			Util::SetResourceName(resource11.get(), "%s", debugName.c_str());
			resource12->SetName(ToWideName(debugName).c_str());
			if (!CreateD3D11Views(dev11)) {
				Reset();
				return false;
			}
			nativeShared = true;
			currentState = D3D12_RESOURCE_STATE_COMMON;
			return true;
		}

		// Clean up partial native attempt before creating the upload/readback ring fallback.
		resource12 = nullptr;
		resource11 = nullptr;
		logger::info(
			"[DX12SharedBuffer] '{}' NT shared buffer handle unavailable (HRESULT: 0x{:08X}); using D3D12 upload/readback ring fallback",
			debugName, static_cast<uint32_t>(sharedHr));
	}

	if (!CreateFallbackResources(dev11, dev12)) {
		Reset();
		return false;
	}

	return true;
}

void DX12SharedBuffer::Reset()
{
	for (uint32_t i = 0; i < kRingSize; ++i) {
		if (uploadRing[i] && uploadMapped[i]) {
			uploadRing[i]->Unmap(0, nullptr);
		}
		uploadMapped[i] = nullptr;
		uploadRing[i] = nullptr;
		readbackRing[i] = nullptr;
	}

	uav = nullptr;
	srv = nullptr;
	staging11 = nullptr;
	resource11 = nullptr;
	resource12 = nullptr;
	ownerDevice12 = nullptr;

	desc = {};
	debugName.clear();
	nativeShared = false;
	currentState = D3D12_RESOURCE_STATE_COMMON;
	uploadIndex = 0;
	readbackIndex = 0;
	lastReadbackIndex = 0;
}

void DX12SharedBuffer::Transition(ID3D12GraphicsCommandList* a_cmdList, D3D12_RESOURCE_STATES a_targetState)
{
	if (!a_cmdList || !resource12 || currentState == a_targetState) {
		return;
	}

	const D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
		resource12.get(),
		currentState,
		a_targetState);
	a_cmdList->ResourceBarrier(1, &barrier);
	currentState = a_targetState;
}

bool DX12SharedBuffer::SyncFromD3D11(
	ID3D11DeviceContext* a_d3d11Context,
	ID3D12GraphicsCommandList* a_cmdList,
	uint64_t a_byteOffset,
	uint64_t a_byteSize)
{
	if (!IsValid()) {
		return false;
	}

	if (nativeShared) {
		return true;
	}

	if (!a_d3d11Context || !a_cmdList || !staging11) {
		return false;
	}

	if (a_byteOffset >= desc.byteWidth) {
		return false;
	}
	const uint64_t copyBytes = (a_byteSize == 0) ? (desc.byteWidth - a_byteOffset) : a_byteSize;
	if (a_byteOffset + copyBytes > desc.byteWidth) {
		return false;
	}

	if (a_byteOffset == 0 && copyBytes == desc.byteWidth) {
		a_d3d11Context->CopyResource(staging11.get(), resource11.get());
	} else {
		D3D11_BOX srcBox{};
		srcBox.left = static_cast<UINT>(a_byteOffset);
		srcBox.right = static_cast<UINT>(a_byteOffset + copyBytes);
		srcBox.top = 0;
		srcBox.bottom = 1;
		srcBox.front = 0;
		srcBox.back = 1;
		a_d3d11Context->CopySubresourceRegion(staging11.get(), 0, static_cast<UINT>(a_byteOffset), 0, 0, resource11.get(), 0, &srcBox);
	}

	D3D11_MAPPED_SUBRESOURCE mapped{};
	const HRESULT hr = a_d3d11Context->Map(staging11.get(), 0, D3D11_MAP_READ, 0, &mapped);
	if (FAILED(hr) || !mapped.pData) {
		logger::error("[DX12SharedBuffer] Map(READ) failed on '{}' staging buffer (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		return false;
	}

	const auto* srcBytes = static_cast<const uint8_t*>(mapped.pData) + a_byteOffset;
	const bool ok = UploadFromCPU(a_cmdList, srcBytes, copyBytes, a_byteOffset);
	a_d3d11Context->Unmap(staging11.get(), 0);
	return ok;
}

bool DX12SharedBuffer::UploadFromCPU(
	ID3D12GraphicsCommandList* a_cmdList,
	const void* a_data,
	uint64_t a_byteSize,
	uint64_t a_byteOffset)
{
	if (!a_cmdList || !a_data || !resource12 || a_byteSize == 0) {
		return false;
	}

	if (a_byteOffset + a_byteSize > desc.byteWidth) {
		return false;
	}

	if (!EnsureUploadRing(ownerDevice12.get())) {
		return false;
	}

	const uint32_t slot = uploadIndex;
	uploadIndex = (uploadIndex + 1) % kRingSize;

	auto* dstBytes = static_cast<uint8_t*>(uploadMapped[slot]) + a_byteOffset;
	std::memcpy(dstBytes, a_data, static_cast<size_t>(a_byteSize));

	Transition(a_cmdList, D3D12_RESOURCE_STATE_COPY_DEST);
	a_cmdList->CopyBufferRegion(resource12.get(), a_byteOffset, uploadRing[slot].get(), a_byteOffset, a_byteSize);
	return true;
}

bool DX12SharedBuffer::RecordReadbackToCPU(
	ID3D12GraphicsCommandList* a_cmdList,
	uint64_t a_byteOffset,
	uint64_t a_byteSize)
{
	if (!IsValid()) {
		return false;
	}

	if (nativeShared) {
		return true;
	}

	if (!a_cmdList || a_byteOffset >= desc.byteWidth) {
		return false;
	}

	const uint64_t copyBytes = (a_byteSize == 0) ? (desc.byteWidth - a_byteOffset) : a_byteSize;
	if (a_byteOffset + copyBytes > desc.byteWidth) {
		return false;
	}

	if (!EnsureReadbackRing(ownerDevice12.get())) {
		return false;
	}

	const uint32_t slot = readbackIndex;
	lastReadbackIndex = slot;
	readbackIndex = (readbackIndex + 1) % kRingSize;

	Transition(a_cmdList, D3D12_RESOURCE_STATE_COPY_SOURCE);
	a_cmdList->CopyBufferRegion(readbackRing[slot].get(), a_byteOffset, resource12.get(), a_byteOffset, copyBytes);
	return true;
}

bool DX12SharedBuffer::SyncToD3D11AfterReadback(
	ID3D11DeviceContext* a_d3d11Context,
	uint64_t a_byteOffset,
	uint64_t a_byteSize)
{
	if (!IsValid()) {
		return false;
	}

	if (nativeShared) {
		return true;
	}

	if (!a_d3d11Context || !staging11 || !readbackRing[lastReadbackIndex] || a_byteOffset >= desc.byteWidth) {
		return false;
	}

	const uint64_t copyBytes = (a_byteSize == 0) ? (desc.byteWidth - a_byteOffset) : a_byteSize;
	if (a_byteOffset + copyBytes > desc.byteWidth) {
		return false;
	}

	const D3D12_RANGE readRange{ static_cast<SIZE_T>(a_byteOffset), static_cast<SIZE_T>(a_byteOffset + copyBytes) };
	void* readPtr = nullptr;
	HRESULT hr = readbackRing[lastReadbackIndex]->Map(0, &readRange, &readPtr);
	if (FAILED(hr) || !readPtr) {
		logger::error("[DX12SharedBuffer] Readback Map failed on '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		return false;
	}

	D3D11_MAPPED_SUBRESOURCE mapped11{};
	hr = a_d3d11Context->Map(staging11.get(), 0, D3D11_MAP_WRITE, 0, &mapped11);
	if (FAILED(hr) || !mapped11.pData) {
		const D3D12_RANGE emptyWrite{ 0, 0 };
		readbackRing[lastReadbackIndex]->Unmap(0, &emptyWrite);
		logger::error("[DX12SharedBuffer] Staging Map(WRITE) failed on '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		return false;
	}

	std::memcpy(
		static_cast<uint8_t*>(mapped11.pData) + a_byteOffset,
		static_cast<const uint8_t*>(readPtr) + a_byteOffset,
		static_cast<size_t>(copyBytes));

	a_d3d11Context->Unmap(staging11.get(), 0);
	const D3D12_RANGE emptyWrite{ 0, 0 };
	readbackRing[lastReadbackIndex]->Unmap(0, &emptyWrite);

	if (a_byteOffset == 0 && copyBytes == desc.byteWidth) {
		a_d3d11Context->CopyResource(resource11.get(), staging11.get());
	} else {
		D3D11_BOX srcBox{};
		srcBox.left = static_cast<UINT>(a_byteOffset);
		srcBox.right = static_cast<UINT>(a_byteOffset + copyBytes);
		srcBox.top = 0;
		srcBox.bottom = 1;
		srcBox.front = 0;
		srcBox.back = 1;
		a_d3d11Context->CopySubresourceRegion(resource11.get(), 0, static_cast<UINT>(a_byteOffset), 0, 0, staging11.get(), 0, &srcBox);
	}

	return true;
}

bool DX12SharedBuffer::CreateD3D11Views(ID3D11Device5* a_d3d11Device)
{
	if (desc.allowSRV) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		if (desc.structureByteStride > 0) {
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = desc.byteWidth / desc.structureByteStride;
		} else if (desc.allowRawViews) {
			srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			srvDesc.BufferEx.FirstElement = 0;
			srvDesc.BufferEx.NumElements = desc.byteWidth / 4;
			srvDesc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		} else {
			srvDesc.Format = DXGI_FORMAT_R32_UINT;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = std::max(1u, desc.byteWidth / 4);
		}

		const HRESULT hr = a_d3d11Device->CreateShaderResourceView(resource11.get(), &srvDesc, srv.put());
		if (FAILED(hr)) {
			logger::error("[DX12SharedBuffer] CreateShaderResourceView failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
			return false;
		}
		Util::SetResourceName(srv.get(), "%s SRV", debugName.c_str());
	}

	if (desc.allowUAV) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0;
		if (desc.structureByteStride > 0) {
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.Buffer.NumElements = desc.byteWidth / desc.structureByteStride;
			uavDesc.Buffer.Flags = 0;
		} else if (desc.allowRawViews) {
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.Buffer.NumElements = desc.byteWidth / 4;
			uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		} else {
			uavDesc.Format = DXGI_FORMAT_R32_UINT;
			uavDesc.Buffer.NumElements = std::max(1u, desc.byteWidth / 4);
			uavDesc.Buffer.Flags = 0;
		}

		const HRESULT hr = a_d3d11Device->CreateUnorderedAccessView(resource11.get(), &uavDesc, uav.put());
		if (FAILED(hr)) {
			logger::error("[DX12SharedBuffer] CreateUnorderedAccessView failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
			return false;
		}
		Util::SetResourceName(uav.get(), "%s UAV", debugName.c_str());
	}

	return true;
}

bool DX12SharedBuffer::EnsureUploadRing(ID3D12Device* a_d3d12Device)
{
	if (uploadRing[0] && uploadMapped[0]) {
		return true;
	}
	if (!a_d3d12Device) {
		return false;
	}

	const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
	const CD3DX12_RESOURCE_DESC uploadDesc = CD3DX12_RESOURCE_DESC::Buffer(desc.byteWidth);
	const D3D12_RANGE emptyReadRange{ 0, 0 };

	const auto cleanupPartialUpload = [&]() {
		for (uint32_t j = 0; j < kRingSize; ++j) {
			if (uploadRing[j] && uploadMapped[j]) {
				uploadRing[j]->Unmap(0, nullptr);
			}
			uploadMapped[j] = nullptr;
			uploadRing[j] = nullptr;
		}
	};

	for (uint32_t i = 0; i < kRingSize; ++i) {
		HRESULT hr = a_d3d12Device->CreateCommittedResource(
			&uploadHeap,
			D3D12_HEAP_FLAG_NONE,
			&uploadDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(uploadRing[i].put()));
		if (FAILED(hr) || !uploadRing[i]) {
			logger::error("[DX12SharedBuffer] Failed to create upload ring[{}] for '{}' (HRESULT: 0x{:08X})", i, debugName, static_cast<uint32_t>(hr));
			cleanupPartialUpload();
			return false;
		}

		const std::wstring name = std::format(L"{}::Upload[{}]", ToWideName(debugName), i);
		uploadRing[i]->SetName(name.c_str());

		hr = uploadRing[i]->Map(0, &emptyReadRange, &uploadMapped[i]);
		if (FAILED(hr) || !uploadMapped[i]) {
			logger::error("[DX12SharedBuffer] Failed to map upload ring[{}] for '{}' (HRESULT: 0x{:08X})", i, debugName, static_cast<uint32_t>(hr));
			cleanupPartialUpload();
			return false;
		}
	}

	uploadIndex = 0;
	return true;
}

bool DX12SharedBuffer::EnsureReadbackRing(ID3D12Device* a_d3d12Device)
{
	if (readbackRing[0]) {
		return true;
	}
	if (!a_d3d12Device) {
		return false;
	}

	const CD3DX12_HEAP_PROPERTIES readbackHeap(D3D12_HEAP_TYPE_READBACK);
	const CD3DX12_RESOURCE_DESC readbackDesc = CD3DX12_RESOURCE_DESC::Buffer(desc.byteWidth);

	for (uint32_t i = 0; i < kRingSize; ++i) {
		const HRESULT hr = a_d3d12Device->CreateCommittedResource(
			&readbackHeap,
			D3D12_HEAP_FLAG_NONE,
			&readbackDesc,
			D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr,
			IID_PPV_ARGS(readbackRing[i].put()));
		if (FAILED(hr) || !readbackRing[i]) {
			logger::error("[DX12SharedBuffer] Failed to create readback ring[{}] for '{}' (HRESULT: 0x{:08X})", i, debugName, static_cast<uint32_t>(hr));
			for (uint32_t j = 0; j < kRingSize; ++j) {
				readbackRing[j] = nullptr;
			}
			return false;
		}

		const std::wstring name = std::format(L"{}::Readback[{}]", ToWideName(debugName), i);
		readbackRing[i]->SetName(name.c_str());
	}

	readbackIndex = 0;
	lastReadbackIndex = 0;
	return true;
}

bool DX12SharedBuffer::CreateFallbackResources(ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device)
{
	const UINT bindFlags =
		(desc.allowSRV ? D3D11_BIND_SHADER_RESOURCE : 0u) |
		(desc.allowUAV ? D3D11_BIND_UNORDERED_ACCESS : 0u);
	UINT viewMiscFlags = 0;
	if (desc.structureByteStride > 0) {
		viewMiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	} else if (desc.allowRawViews) {
		viewMiscFlags |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	}

	D3D11_BUFFER_DESC bufDesc{};
	bufDesc.ByteWidth = desc.byteWidth;
	bufDesc.Usage = D3D11_USAGE_DEFAULT;
	bufDesc.BindFlags = bindFlags;
	bufDesc.CPUAccessFlags = 0;
	bufDesc.MiscFlags = viewMiscFlags;
	bufDesc.StructureByteStride = desc.structureByteStride;

	HRESULT hr = a_d3d11Device->CreateBuffer(&bufDesc, nullptr, resource11.put());
	if (FAILED(hr) || !resource11) {
		logger::error("[DX12SharedBuffer] Fallback D3D11 CreateBuffer failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		return false;
	}
	Util::SetResourceName(resource11.get(), "%s", debugName.c_str());

	D3D11_BUFFER_DESC stagingDesc{};
	stagingDesc.ByteWidth = desc.byteWidth;
	stagingDesc.Usage = D3D11_USAGE_STAGING;
	stagingDesc.BindFlags = 0;
	stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
	stagingDesc.MiscFlags = 0;
	stagingDesc.StructureByteStride = 0;

	hr = a_d3d11Device->CreateBuffer(&stagingDesc, nullptr, staging11.put());
	if (FAILED(hr) || !staging11) {
		logger::error("[DX12SharedBuffer] Fallback D3D11 staging buffer creation failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		return false;
	}
	Util::SetResourceName(staging11.get(), "%s Staging11", debugName.c_str());

	if (!CreateD3D11Views(a_d3d11Device)) {
		return false;
	}

	const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
	const D3D12_RESOURCE_FLAGS resFlags = desc.allowUAV ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
	const CD3DX12_RESOURCE_DESC defaultDesc = CD3DX12_RESOURCE_DESC::Buffer(desc.byteWidth, resFlags);

	hr = a_d3d12Device->CreateCommittedResource(
		&defaultHeap,
		D3D12_HEAP_FLAG_NONE,
		&defaultDesc,
		D3D12_RESOURCE_STATE_COMMON,
		nullptr,
		IID_PPV_ARGS(resource12.put()));
	if (FAILED(hr) || !resource12) {
		logger::error("[DX12SharedBuffer] Fallback D3D12 buffer creation failed for '{}' (HRESULT: 0x{:08X})", debugName, static_cast<uint32_t>(hr));
		return false;
	}
	resource12->SetName(ToWideName(debugName).c_str());

	if (!EnsureUploadRing(a_d3d12Device) || !EnsureReadbackRing(a_d3d12Device)) {
		return false;
	}

	nativeShared = false;
	currentState = D3D12_RESOURCE_STATE_COMMON;
	return true;
}
