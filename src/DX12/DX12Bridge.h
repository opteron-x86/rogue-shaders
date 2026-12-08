#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <functional>
#include <mutex>
#include <string>
#include <winrt/base.h>

/**
 * @brief Unified Direct3D 12 compute and interop service shared across Rogue Shaders.
 *
 * Manages a single ID3D12Device matched to Skyrim's exact D3D11 DXGI adapter LUID,
 * shared D3D11/D3D12 interop fences, direct and optional async compute queues,
 * hardware capability tier probing (SM 6.6+, DXR 1.1, SM 6.9+ Cooperative Vectors),
 * and triple-buffered headless command recording rings.
 *
 * When Frame Generation is enabled, DX12SwapChain borrows this bridge's device, direct
 * queue, and shared fences rather than creating a conflicting DX12 device. When Frame
 * Generation is disabled, the bridge operates headlessly alongside Skyrim's native
 * DX11 swap chain without interfering with NVIDIA Reflex or Streamline.
 */
class DX12Bridge
{
public:
	/** @brief Cached hardware and runtime DX12 capability tiers probed once at initialization. */
	struct Capabilities
	{
		bool ready = false;
		bool sm66 = false;
		bool dxr11 = false;
		bool coopVec = false;
		bool asyncCompute = false;
		bool dxcAvailable = false;
		uint32_t maxShaderModel = 0;
		uint32_t vrsTier = 0;
		uint32_t vrsTileSize = 0;
		std::string adapterName;
	};

	/** @brief Returns the process-wide DX12Bridge singleton. */
	static DX12Bridge* GetSingleton();

	/**
	 * @brief Initializes the shared DX12 device and D3D11 interop fences on the exact GPU used by Skyrim's D3D11 device.
	 *
	 * Idempotent: returns true immediately if already initialized. Resolves the exact AdapterLuid from
	 * the D3D11 device's DXGI adapter so DX11 and DX12 always bind to the same GPU on multi-GPU systems
	 * and Linux Proton (DXVK + VKD3D-Proton).
	 *
	 * @param d3d11Device Skyrim's D3D11 device.
	 * @param d3d11Context Skyrim's immediate D3D11 device context.
	 * @param optionalAdapter Optional DXGI adapter hint if already resolved.
	 * @return True if the bridge is ready for DX12 compute and interop, false on graceful fallback.
	 */
	bool InitializeFromD3D11(ID3D11Device* d3d11Device, ID3D11DeviceContext* d3d11Context, IDXGIAdapter* optionalAdapter = nullptr);

	/**
	 * @brief Drains pending GPU work and releases all owned DX12 and interop resources.
	 */
	void Shutdown();

	/** @brief Returns whether the DX12 bridge initialized cleanly and is ready for submissions. */
	bool IsReady() const;

	/** @brief Returns the cached hardware capability tiers detected during initialization. */
	const Capabilities& GetCapabilities() const;

	/** @brief Returns the shared ID3D12Device, or nullptr when unavailable. */
	ID3D12Device* GetDevice() const;

	/** @brief Returns the upgraded ID3D12Device5 interface (required for DXR 1.1), or nullptr if unsupported. */
	ID3D12Device5* GetDevice5() const;

	/** @brief Returns the shared direct command queue, or nullptr when unavailable. */
	ID3D12CommandQueue* GetDirectQueue() const;

	/** @brief Returns the dedicated async compute command queue, or nullptr if unavailable. */
	ID3D12CommandQueue* GetComputeQueue() const;

	/** @brief Returns the upgraded D3D11.4 device interface used for shared fence/resource interop. */
	ID3D11Device5* GetD3D11Device5() const;

	/** @brief Returns the upgraded D3D11.4 immediate context interface used for shared fence signaling. */
	ID3D11DeviceContext4* GetD3D11Context4() const;

	/** @brief Returns the shared D3D11 fence paired with GetD3D12Fence(). */
	ID3D11Fence* GetD3D11Fence() const;

	/** @brief Returns the shared D3D12 fence paired with GetD3D11Fence(). */
	ID3D12Fence* GetD3D12Fence() const;

	/**
	 * @brief Signals the shared fence on the D3D11 immediate context and queues a GPU wait on the target DX12 queue.
	 * @param targetQueue DX12 command queue to wait on (defaults to the direct queue when null).
	 * @return The monotonically increasing fence value signaled, or 0 on failure.
	 */
	uint64_t SignalD3D11ToD3D12(ID3D12CommandQueue* targetQueue = nullptr);

	/**
	 * @brief Signals the shared fence on the source DX12 queue and queues a GPU wait on the D3D11 immediate context.
	 * @param sourceQueue DX12 command queue to signal from (defaults to the direct queue when null).
	 * @return The monotonically increasing fence value signaled, or 0 on failure.
	 */
	uint64_t SignalD3D12ToD3D11(ID3D12CommandQueue* sourceQueue = nullptr);

	/**
	 * @brief Signals the shared fence on a DX12 command queue without stalling D3D11.
	 * @param queue DX12 command queue to signal from (defaults to the direct queue when null).
	 * @return The monotonically increasing fence value signaled, or 0 on failure.
	 */
	uint64_t SignalQueue(ID3D12CommandQueue* queue = nullptr);

	/**
	 * @brief Blocks the calling CPU thread until the shared DX12 fence reaches or exceeds the target value.
	 * @param value Target fence value.
	 * @param timeoutMs Maximum wait duration in milliseconds before returning false.
	 * @return True if the fence reached value, false on timeout or error.
	 */
	bool WaitForFenceOnCPU(uint64_t value, uint32_t timeoutMs = 5000);

	/**
	 * @brief Records and submits a headless DX12 compute pass using a managed command allocator/list ring.
	 *
	 * @param recordFn Callback invoked with a reset, open ID3D12GraphicsCommandList4 to record commands.
	 * @param syncFromD3D11 When true, inserts a D3D11 -> D3D12 GPU fence wait before execution.
	 * @param syncBackToD3D11 When true, inserts a D3D12 -> D3D11 GPU fence wait after execution.
	 * @param useAsyncCompute When true and an async compute queue is available, executes on the compute queue.
	 * @return True if the pass recorded and submitted cleanly, false otherwise.
	 */
	bool ExecuteComputePass(
		const std::function<void(ID3D12GraphicsCommandList4*)>& recordFn,
		bool syncFromD3D11 = true,
		bool syncBackToD3D11 = true,
		bool useAsyncCompute = false);

	/** @brief Records whether DX12SwapChain is actively presenting through this bridge (for diagnostics). */
	void SetSwapChainActive(bool active);

	/** @brief Returns true when DX12SwapChain is actively presenting through this bridge. */
	bool IsSwapChainActive() const;

	/** @brief Formats a D3D_SHADER_MODEL numeric value (e.g. 0x66) into a readable label ("6.6"). */
	static std::string FormatShaderModel(uint32_t shaderModel);

	/** @brief Draws localized ImGui diagnostics for DX12 capabilities and shader cache status. */
	void DrawStatusSection();

private:
	DX12Bridge() = default;
	~DX12Bridge();

	DX12Bridge(const DX12Bridge&) = delete;
	DX12Bridge& operator=(const DX12Bridge&) = delete;

	static constexpr uint32_t kCommandRingSize = 3;
	static constexpr uint32_t kFenceWaitTimeoutMs = 5000;

	struct CommandSlot
	{
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commandList;
		uint64_t fenceValue = 0;
	};

	struct CommandRing
	{
		std::array<CommandSlot, kCommandRingSize> slots{};
		uint32_t nextIndex = 0;
	};

	bool CreateCommandRing(D3D12_COMMAND_LIST_TYPE type, CommandRing& ring, const wchar_t* prefix);
	void ResetCommandRing(CommandRing& ring);
	void ProbeCapabilities(IDXGIAdapter* adapter);
	void ResetInternalState();

	mutable std::mutex initMutex;
	std::mutex syncMutex;
	std::mutex waitMutex;
	std::mutex executeMutex;

	Capabilities capabilities{};
	std::atomic<bool> ready{ false };
	std::atomic<bool> swapChainActive{ false };
	std::atomic<uint64_t> fenceValue{ 0 };

	winrt::com_ptr<ID3D11Device5> d3d11Device5;
	winrt::com_ptr<ID3D11DeviceContext4> d3d11Context4;
	winrt::com_ptr<ID3D11Fence> d3d11Fence;

	winrt::com_ptr<ID3D12Device> d3d12Device;
	winrt::com_ptr<ID3D12Device5> d3d12Device5;
	winrt::com_ptr<ID3D12CommandQueue> directQueue;
	winrt::com_ptr<ID3D12CommandQueue> computeQueue;
	winrt::com_ptr<ID3D12Fence> d3d12Fence;

	HANDLE fenceEvent = nullptr;

	CommandRing directRing{};
	CommandRing computeRing{};
};
