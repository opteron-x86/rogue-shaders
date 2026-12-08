#pragma once

#include <array>
#include <cstdint>
#include <d3d11_4.h>
#include <d3d12.h>
#include <string>
#include <string_view>
#include <winrt/base.h>

/**
 * @brief Shared D3D11/D3D12 2D texture wrapper using NT shared handles with tracked D3D12 state transitions.
 *
 * Creates an ID3D11Texture2D with D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE,
 * creates matching D3D11 SRV/UAV/RTV views according to BindFlags, opens the backing ID3D12Resource
 * via ID3D12Device::OpenSharedHandle, and names all D3D11 and D3D12 resources for RenderDoc.
 */
class DX12SharedTexture
{
public:
	DX12SharedTexture() = default;
	~DX12SharedTexture();

	DX12SharedTexture(const DX12SharedTexture&) = delete;
	DX12SharedTexture& operator=(const DX12SharedTexture&) = delete;
	DX12SharedTexture(DX12SharedTexture&& other) noexcept;
	DX12SharedTexture& operator=(DX12SharedTexture&& other) noexcept;

	/**
	 * @brief Creates the shared D3D11 texture, requested views, and paired D3D12 resource.
	 * @param desc Base D3D11 texture description (SHARED | SHARED_NTHANDLE are added automatically).
	 * @param debugName Resource name applied to both D3D11 (RenderDoc) and D3D12 objects.
	 * @param d3d11Device Optional D3D11.4 device (defaults to DX12Bridge::GetD3D11Device5()).
	 * @param d3d12Device Optional D3D12 device (defaults to DX12Bridge::GetDevice()).
	 * @return True on success, false if resource creation or shared-handle interop failed.
	 */
	bool Create(
		const D3D11_TEXTURE2D_DESC& desc,
		std::string_view debugName,
		ID3D11Device5* d3d11Device = nullptr,
		ID3D12Device* d3d12Device = nullptr);

	/** @brief Releases all held D3D11 and D3D12 resources and resets tracked state. */
	void Reset();

	/** @brief Returns true when both D3D11 and D3D12 backing textures are valid. */
	bool IsValid() const { return resource11 != nullptr && resource12 != nullptr; }

	/**
	 * @brief Emits a D3D12 transition barrier when the tracked state differs from targetState.
	 * @param cmdList Open D3D12 command list.
	 * @param targetState Desired D3D12 resource state.
	 */
	void Transition(ID3D12GraphicsCommandList* cmdList, D3D12_RESOURCE_STATES targetState);

	/** @brief Updates the tracked D3D12 state without emitting a barrier (e.g. after external SDK transitions). */
	void SetTrackedState(D3D12_RESOURCE_STATES state) { currentState = state; }

	/** @brief Returns the currently tracked D3D12 resource state. */
	D3D12_RESOURCE_STATES GetTrackedState() const { return currentState; }

	/** @brief Returns the D3D11 texture2D interface. */
	ID3D11Texture2D* GetResource11() const { return resource11.get(); }

	/** @brief Returns the D3D11 shader resource view, or nullptr if D3D11_BIND_SHADER_RESOURCE was not set. */
	ID3D11ShaderResourceView* GetSRV() const { return srv.get(); }

	/** @brief Returns the D3D11 unordered access view, or nullptr if D3D11_BIND_UNORDERED_ACCESS was not set. */
	ID3D11UnorderedAccessView* GetUAV() const { return uav.get(); }

	/** @brief Returns the D3D11 render target view, or nullptr if D3D11_BIND_RENDER_TARGET was not set. */
	ID3D11RenderTargetView* GetRTV() const { return rtv.get(); }

	/** @brief Returns the shared D3D12 resource interface. */
	ID3D12Resource* GetResource12() const { return resource12.get(); }

	/** @brief Returns the effective D3D11 texture description. */
	const D3D11_TEXTURE2D_DESC& GetDesc() const { return desc; }

	/** @brief Returns the debug name assigned to this shared texture. */
	const std::string& GetDebugName() const { return debugName; }

private:
	D3D11_TEXTURE2D_DESC desc{};
	std::string debugName;
	D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;

	winrt::com_ptr<ID3D11Texture2D> resource11;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	winrt::com_ptr<ID3D11RenderTargetView> rtv;
	winrt::com_ptr<ID3D12Resource> resource12;
};

/**
 * @brief Shared D3D11/D3D12 structured or raw buffer wrapper with transparent upload/readback ring fallback.
 *
 * Attempts native NT shared handle interop (D3D11_RESOURCE_MISC_SHARED_NTHANDLE) first for zero-copy
 * GPU sharing. If the active GPU driver or DXVK/VKD3D-Proton rejects shared handles on buffers,
 * transparently creates a paired D3D12 DEFAULT heap buffer with triple-buffered UPLOAD and READBACK
 * rings plus a D3D11 staging buffer so callers can synchronize cleanly without platform-specific branches.
 */
class DX12SharedBuffer
{
public:
	/** @brief Creation parameters for a shared structured or raw GPU buffer. */
	struct Desc
	{
		uint32_t byteWidth = 0;
		uint32_t structureByteStride = 0;  ///< Non-zero for StructuredBuffer; 0 for Raw (ByteAddressBuffer).
		bool allowRawViews = false;        ///< Enables DXGI_FORMAT_R32_TYPELESS raw byte-address views.
		bool allowSRV = true;
		bool allowUAV = true;
		bool preferNativeShared = true;  ///< Try NT shared buffer handle before falling back to upload/readback ring.
	};

	DX12SharedBuffer() = default;
	~DX12SharedBuffer();

	DX12SharedBuffer(const DX12SharedBuffer&) = delete;
	DX12SharedBuffer& operator=(const DX12SharedBuffer&) = delete;
	DX12SharedBuffer(DX12SharedBuffer&& other) noexcept;
	DX12SharedBuffer& operator=(DX12SharedBuffer&& other) noexcept;

	/**
	 * @brief Creates the shared buffer (native NT shared handle or transparent upload/readback fallback).
	 * @param desc Buffer size, stride, and view flags.
	 * @param debugName Resource name applied to both D3D11 (RenderDoc) and D3D12 objects.
	 * @param d3d11Device Optional D3D11.4 device (defaults to DX12Bridge::GetD3D11Device5()).
	 * @param d3d12Device Optional D3D12 device (defaults to DX12Bridge::GetDevice()).
	 * @return True on success, false if creation failed on both native and fallback paths.
	 */
	bool Create(
		const Desc& desc,
		std::string_view debugName,
		ID3D11Device5* d3d11Device = nullptr,
		ID3D12Device* d3d12Device = nullptr);

	/** @brief Releases all D3D11 and D3D12 buffers, views, and upload/readback rings. */
	void Reset();

	/** @brief Returns true when both D3D11 and D3D12 backing buffers are valid. */
	bool IsValid() const { return resource11 != nullptr && resource12 != nullptr; }

	/** @brief Returns true when zero-copy NT shared handle interop is active; false when using the upload/readback ring fallback. */
	bool IsNativeShared() const { return nativeShared; }

	/**
	 * @brief Emits a D3D12 transition barrier when the tracked state differs from targetState.
	 * @param cmdList Open D3D12 command list.
	 * @param targetState Desired D3D12 resource state.
	 */
	void Transition(ID3D12GraphicsCommandList* cmdList, D3D12_RESOURCE_STATES targetState);

	/** @brief Updates the tracked D3D12 state without emitting a barrier. */
	void SetTrackedState(D3D12_RESOURCE_STATES state) { currentState = state; }

	/** @brief Returns the currently tracked D3D12 resource state. */
	D3D12_RESOURCE_STATES GetTrackedState() const { return currentState; }

	/**
	 * @brief Synchronizes D3D11 buffer contents into the D3D12 buffer.
	 *
	 * On the native shared path this is a zero-copy no-op (fences synchronize visibility).
	 * On the fallback path this copies D3D11 -> staging -> mapped D3D12 upload ring -> CopyBufferRegion.
	 *
	 * @param d3d11Context D3D11 immediate context (used on fallback path).
	 * @param cmdList Open D3D12 command list (used on fallback path).
	 * @param byteOffset Byte offset within the buffer.
	 * @param byteSize Number of bytes to sync (0 syncs from byteOffset to end of buffer).
	 * @return True on success.
	 */
	bool SyncFromD3D11(
		ID3D11DeviceContext* d3d11Context,
		ID3D12GraphicsCommandList* cmdList,
		uint64_t byteOffset = 0,
		uint64_t byteSize = 0);

	/**
	 * @brief Uploads CPU data into the D3D12 buffer via the upload ring.
	 * @param cmdList Open D3D12 command list.
	 * @param data Source CPU bytes.
	 * @param byteSize Number of bytes to copy.
	 * @param byteOffset Destination byte offset in the D3D12 buffer.
	 * @return True on success.
	 */
	bool UploadFromCPU(
		ID3D12GraphicsCommandList* cmdList,
		const void* data,
		uint64_t byteSize,
		uint64_t byteOffset = 0);

	/**
	 * @brief Records a D3D12 copy into the readback ring for subsequent D3D11 synchronization.
	 *
	 * On the native shared path this is a zero-copy no-op.
	 *
	 * @param cmdList Open D3D12 command list.
	 * @param byteOffset Byte offset within the buffer.
	 * @param byteSize Number of bytes to read back (0 copies from byteOffset to end of buffer).
	 * @return True on success.
	 */
	bool RecordReadbackToCPU(
		ID3D12GraphicsCommandList* cmdList,
		uint64_t byteOffset = 0,
		uint64_t byteSize = 0);

	/**
	 * @brief Copies completed D3D12 readback ring data into the D3D11 buffer after GPU completion.
	 *
	 * Caller must ensure the command list that called RecordReadbackToCPU has completed on the GPU
	 * (e.g. via DX12Bridge::WaitForFenceOnCPU) before invoking this on the fallback path.
	 * On the native shared path this is a zero-copy no-op.
	 *
	 * @param d3d11Context D3D11 immediate context.
	 * @param byteOffset Byte offset within the buffer.
	 * @param byteSize Number of bytes to sync (0 syncs from byteOffset to end of buffer).
	 * @return True on success.
	 */
	bool SyncToD3D11AfterReadback(
		ID3D11DeviceContext* d3d11Context,
		uint64_t byteOffset = 0,
		uint64_t byteSize = 0);

	/** @brief Returns the D3D11 buffer interface. */
	ID3D11Buffer* GetResource11() const { return resource11.get(); }

	/** @brief Returns the D3D11 shader resource view, or nullptr if not created. */
	ID3D11ShaderResourceView* GetSRV() const { return srv.get(); }

	/** @brief Returns the D3D11 unordered access view, or nullptr if not created. */
	ID3D11UnorderedAccessView* GetUAV() const { return uav.get(); }

	/** @brief Returns the D3D12 buffer interface. */
	ID3D12Resource* GetResource12() const { return resource12.get(); }

	/** @brief Returns the D3D12 GPU virtual address of the backing buffer, or 0 if invalid. */
	D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const { return resource12 ? resource12->GetGPUVirtualAddress() : 0; }

	/** @brief Returns the buffer size in bytes. */
	uint32_t GetByteWidth() const { return desc.byteWidth; }

	/** @brief Returns the structure stride in bytes (0 for raw/unstructured buffers). */
	uint32_t GetStructureByteStride() const { return desc.structureByteStride; }

	/** @brief Returns the debug name assigned to this buffer. */
	const std::string& GetDebugName() const { return debugName; }

private:
	static constexpr uint32_t kRingSize = 3;

	bool CreateD3D11Views(ID3D11Device5* d3d11Device);
	bool EnsureUploadRing(ID3D12Device* d3d12Device);
	bool EnsureReadbackRing(ID3D12Device* d3d12Device);
	bool CreateFallbackResources(ID3D11Device5* d3d11Device, ID3D12Device* d3d12Device);

	Desc desc{};
	std::string debugName;
	bool nativeShared = false;
	D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;

	winrt::com_ptr<ID3D12Device> ownerDevice12;
	winrt::com_ptr<ID3D11Buffer> resource11;
	winrt::com_ptr<ID3D11Buffer> staging11;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	winrt::com_ptr<ID3D12Resource> resource12;

	std::array<winrt::com_ptr<ID3D12Resource>, kRingSize> uploadRing{};
	std::array<void*, kRingSize> uploadMapped{};
	uint32_t uploadIndex = 0;

	std::array<winrt::com_ptr<ID3D12Resource>, kRingSize> readbackRing{};
	uint32_t readbackIndex = 0;
	uint32_t lastReadbackIndex = 0;
};
