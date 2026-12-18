#include "DX12Bridge.h"

#include <chrono>
#include <format>

#include "DX12ShaderCache.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Utils/D3D.h"
#include "Utils/Format.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "ui.dx12."

namespace
{
	winrt::com_ptr<IDXGIAdapter> ResolveMatchingAdapter(ID3D11Device* d3d11Device, IDXGIAdapter* optionalAdapter, LUID& outLuid)
	{
		outLuid = {};
		winrt::com_ptr<IDXGIAdapter> sourceAdapter;

		if (d3d11Device) {
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			if (SUCCEEDED(d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) && dxgiDevice) {
				dxgiDevice->GetAdapter(sourceAdapter.put());
			}
		}

		if (!sourceAdapter && optionalAdapter) {
			sourceAdapter.copy_from(optionalAdapter);
		}

		if (!sourceAdapter) {
			return nullptr;
		}

		DXGI_ADAPTER_DESC desc{};
		if (FAILED(sourceAdapter->GetDesc(&desc))) {
			return sourceAdapter;
		}
		outLuid = desc.AdapterLuid;

		// Re-enumerate via IDXGIFactory4::EnumAdapterByLuid so DX12 binds the exact same
		// physical GPU even when Streamline, DXVK, or hybrid-GPU shims wrap the DXGI adapter.
		winrt::com_ptr<IDXGIFactory4> factory;
		if (FAILED(sourceAdapter->GetParent(IID_PPV_ARGS(factory.put()))) || !factory) {
			CreateDXGIFactory1(IID_PPV_ARGS(factory.put()));
		}

		if (factory) {
			winrt::com_ptr<IDXGIAdapter> matchedAdapter;
			if (SUCCEEDED(factory->EnumAdapterByLuid(outLuid, IID_PPV_ARGS(matchedAdapter.put()))) && matchedAdapter) {
				return matchedAdapter;
			}
		}

		return sourceAdapter;
	}
}

DX12Bridge* DX12Bridge::GetSingleton()
{
	static DX12Bridge instance;
	return &instance;
}

DX12Bridge::~DX12Bridge()
{
	// During DLL teardown / process exit, blocking on GPU fences or touching drivers
	// under the Windows loader lock can hang shutdown; only drain when still live.
	if (globals::game::quitGame.load(std::memory_order_relaxed)) {
		if (fenceEvent) {
			CloseHandle(fenceEvent);
			fenceEvent = nullptr;
		}
		return;
	}
	Shutdown();
}

bool DX12Bridge::InitializeFromD3D11(ID3D11Device* a_d3d11Device, ID3D11DeviceContext* a_d3d11Context, IDXGIAdapter* a_optionalAdapter)
{
	std::scoped_lock lock(initMutex);

	if (ready.load(std::memory_order_acquire)) {
		return true;
	}

	if (!a_d3d11Device || !a_d3d11Context) {
		logger::warn("[DX12Bridge] InitializeFromD3D11 skipped: null D3D11 device or context");
		return false;
	}

	HRESULT hr = a_d3d11Device->QueryInterface(IID_PPV_ARGS(d3d11Device5.put()));
	if (FAILED(hr) || !d3d11Device5) {
		logger::warn("[DX12Bridge] ID3D11Device5 unavailable (HRESULT: 0x{:08X}); DX12 interop disabled", static_cast<uint32_t>(hr));
		ResetInternalState();
		return false;
	}

	hr = a_d3d11Context->QueryInterface(IID_PPV_ARGS(d3d11Context4.put()));
	if (FAILED(hr) || !d3d11Context4) {
		logger::warn("[DX12Bridge] ID3D11DeviceContext4 unavailable (HRESULT: 0x{:08X}); DX12 interop disabled", static_cast<uint32_t>(hr));
		ResetInternalState();
		return false;
	}

	LUID adapterLuid{};
	winrt::com_ptr<IDXGIAdapter> adapter = ResolveMatchingAdapter(a_d3d11Device, a_optionalAdapter, adapterLuid);
	if (!adapter) {
		logger::warn("[DX12Bridge] Failed to resolve matching DXGI adapter from D3D11 device");
		ResetInternalState();
		return false;
	}

	hr = D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(d3d12Device.put()));
	if (FAILED(hr) || !d3d12Device) {
		logger::warn("[DX12Bridge] D3D12CreateDevice (FL 12_0) failed (HRESULT: 0x{:08X}), trying FL 11_0", static_cast<uint32_t>(hr));
		hr = D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(d3d12Device.put()));
		if (FAILED(hr) || !d3d12Device) {
			logger::warn("[DX12Bridge] D3D12CreateDevice failed (HRESULT: 0x{:08X}); running in DX11-only mode", static_cast<uint32_t>(hr));
			ResetInternalState();
			return false;
		}
	}
	d3d12Device->SetName(L"DX12Bridge::Device");

	// Upgrade to ID3D12Device5 when available (enables DXR 1.1 / modern meta-commands).
	d3d12Device->QueryInterface(IID_PPV_ARGS(d3d12Device5.put()));

	// Create primary direct command queue (also shared with DX12SwapChain when Frame Gen is active).
	D3D12_COMMAND_QUEUE_DESC directQueueDesc{};
	directQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	directQueueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	directQueueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	directQueueDesc.NodeMask = 0;

	hr = d3d12Device->CreateCommandQueue(&directQueueDesc, IID_PPV_ARGS(directQueue.put()));
	if (FAILED(hr) || !directQueue) {
		logger::error("[DX12Bridge] Failed to create direct command queue (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		ResetInternalState();
		return false;
	}
	directQueue->SetName(L"DX12Bridge::DirectQueue");

	// Create optional dedicated async compute queue.
	D3D12_COMMAND_QUEUE_DESC computeQueueDesc{};
	computeQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
	computeQueueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	computeQueueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	computeQueueDesc.NodeMask = 0;

	if (SUCCEEDED(d3d12Device->CreateCommandQueue(&computeQueueDesc, IID_PPV_ARGS(computeQueue.put()))) && computeQueue) {
		computeQueue->SetName(L"DX12Bridge::ComputeQueue");
	} else {
		computeQueue = nullptr;
	}

	// Create shared D3D12 <-> D3D11 interop fence pair.
	hr = d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(d3d12Fence.put()));
	if (FAILED(hr) || !d3d12Fence) {
		logger::warn("[DX12Bridge] Failed to create shared D3D12 fence (HRESULT: 0x{:08X}); DX12 interop disabled", static_cast<uint32_t>(hr));
		ResetInternalState();
		return false;
	}
	d3d12Fence->SetName(L"DX12Bridge::SharedFence");

	HANDLE sharedFenceHandle = nullptr;
	hr = d3d12Device->CreateSharedHandle(d3d12Fence.get(), nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle);
	if (FAILED(hr) || !sharedFenceHandle) {
		logger::warn("[DX12Bridge] CreateSharedHandle for fence failed (HRESULT: 0x{:08X}); DX12 interop disabled", static_cast<uint32_t>(hr));
		ResetInternalState();
		return false;
	}

	hr = d3d11Device5->OpenSharedFence(sharedFenceHandle, IID_PPV_ARGS(d3d11Fence.put()));
	CloseHandle(sharedFenceHandle);
	if (FAILED(hr) || !d3d11Fence) {
		logger::warn("[DX12Bridge] ID3D11Device5::OpenSharedFence failed (HRESULT: 0x{:08X}); DX12 interop disabled", static_cast<uint32_t>(hr));
		ResetInternalState();
		return false;
	}
	Util::SetResourceName(d3d11Fence.get(), "DX12Bridge::SharedFence");

	fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!fenceEvent) {
		logger::error("[DX12Bridge] CreateEventW failed for fence synchronization");
		ResetInternalState();
		return false;
	}

	if (!CreateCommandRing(D3D12_COMMAND_LIST_TYPE_DIRECT, directRing, L"DX12Bridge::Direct")) {
		ResetInternalState();
		return false;
	}

	if (computeQueue && !CreateCommandRing(D3D12_COMMAND_LIST_TYPE_COMPUTE, computeRing, L"DX12Bridge::Compute")) {
		logger::warn("[DX12Bridge] Async compute command ring creation failed; falling back to direct queue");
		computeQueue = nullptr;
	}

	ProbeCapabilities(adapter.get());
	capabilities.ready = true;
	fenceValue.store(0, std::memory_order_relaxed);
	ready.store(true, std::memory_order_release);

	logger::info(
		"[DX12Bridge] Initialized on '{}' (LUID {:08X}:{:08X}) | SM {} | SM6.6={} | DXR1.1={} | CoopVec={} | VRS=Tier{} ({}px) | AsyncCompute={} | DXC={}",
		capabilities.adapterName,
		static_cast<uint32_t>(adapterLuid.HighPart),
		static_cast<uint32_t>(adapterLuid.LowPart),
		FormatShaderModel(capabilities.maxShaderModel),
		capabilities.sm66,
		capabilities.dxr11,
		capabilities.coopVec,
		capabilities.vrsTier,
		capabilities.vrsTileSize,
		capabilities.asyncCompute,
		capabilities.dxcAvailable);

	return true;
}

void DX12Bridge::Shutdown()
{
	std::scoped_lock initLock(initMutex);
	std::scoped_lock execLock(executeMutex);

	if (!ready.load(std::memory_order_acquire) && !d3d12Device) {
		return;
	}

	// Drain in-flight work before releasing queues and command allocators.
	if (d3d12Fence && fenceEvent) {
		if (directQueue) {
			const uint64_t val = SignalQueue(directQueue.get());
			if (val > 0) {
				WaitForFenceOnCPU(val, 2000);
			}
		}
		if (computeQueue) {
			const uint64_t val = SignalQueue(computeQueue.get());
			if (val > 0) {
				WaitForFenceOnCPU(val, 2000);
			}
		}
	}

	ResetInternalState();
	logger::info("[DX12Bridge] Shutdown complete");
}

bool DX12Bridge::IsReady() const
{
	return ready.load(std::memory_order_acquire);
}

const DX12Bridge::Capabilities& DX12Bridge::GetCapabilities() const
{
	return capabilities;
}

ID3D12Device* DX12Bridge::GetDevice() const
{
	return d3d12Device.get();
}

ID3D12Device5* DX12Bridge::GetDevice5() const
{
	return d3d12Device5.get();
}

ID3D12CommandQueue* DX12Bridge::GetDirectQueue() const
{
	return directQueue.get();
}

ID3D12CommandQueue* DX12Bridge::GetComputeQueue() const
{
	return computeQueue.get();
}

ID3D11Device5* DX12Bridge::GetD3D11Device5() const
{
	return d3d11Device5.get();
}

ID3D11DeviceContext4* DX12Bridge::GetD3D11Context4() const
{
	return d3d11Context4.get();
}

ID3D11Fence* DX12Bridge::GetD3D11Fence() const
{
	return d3d11Fence.get();
}

ID3D12Fence* DX12Bridge::GetD3D12Fence() const
{
	return d3d12Fence.get();
}

uint64_t DX12Bridge::SignalD3D11ToD3D12(ID3D12CommandQueue* a_targetQueue)
{
	if (!ready.load(std::memory_order_acquire)) {
		return 0;
	}

	std::scoped_lock lock(syncMutex);
	ID3D12CommandQueue* queue = a_targetQueue ? a_targetQueue : directQueue.get();
	if (!queue || !d3d11Context4 || !d3d11Fence || !d3d12Fence) {
		return 0;
	}

	const uint64_t val = fenceValue.fetch_add(1, std::memory_order_acq_rel) + 1;
	HRESULT hr = d3d11Context4->Signal(d3d11Fence.get(), val);
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] SignalD3D11ToD3D12 failed on D3D11 Signal (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return 0;
	}

	hr = queue->Wait(d3d12Fence.get(), val);
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] SignalD3D11ToD3D12 failed on D3D12 Wait (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return 0;
	}

	return val;
}

uint64_t DX12Bridge::SignalD3D12ToD3D11(ID3D12CommandQueue* a_sourceQueue)
{
	if (!ready.load(std::memory_order_acquire)) {
		return 0;
	}

	std::scoped_lock lock(syncMutex);
	ID3D12CommandQueue* queue = a_sourceQueue ? a_sourceQueue : directQueue.get();
	if (!queue || !d3d11Context4 || !d3d11Fence || !d3d12Fence) {
		return 0;
	}

	const uint64_t val = fenceValue.fetch_add(1, std::memory_order_acq_rel) + 1;
	HRESULT hr = queue->Signal(d3d12Fence.get(), val);
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] SignalD3D12ToD3D11 failed on D3D12 Signal (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return 0;
	}

	hr = d3d11Context4->Wait(d3d11Fence.get(), val);
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] SignalD3D12ToD3D11 failed on D3D11 Wait (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return 0;
	}

	return val;
}

uint64_t DX12Bridge::SignalQueue(ID3D12CommandQueue* a_queue)
{
	if (!d3d12Fence) {
		return 0;
	}

	std::scoped_lock lock(syncMutex);
	ID3D12CommandQueue* queue = a_queue ? a_queue : directQueue.get();
	if (!queue) {
		return 0;
	}

	const uint64_t val = fenceValue.fetch_add(1, std::memory_order_acq_rel) + 1;
	const HRESULT hr = queue->Signal(d3d12Fence.get(), val);
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] SignalQueue failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return 0;
	}

	return val;
}

bool DX12Bridge::WaitForFenceOnCPU(uint64_t a_value, uint32_t a_timeoutMs)
{
	if (!d3d12Fence || a_value == 0) {
		return true;
	}

	const uint64_t completed = d3d12Fence->GetCompletedValue();
	if (completed == UINT64_MAX) {
		logger::error("[DX12Bridge] WaitForFenceOnCPU detected device removal (completed == UINT64_MAX)");
		return false;
	}
	if (completed >= a_value) {
		return true;
	}

	std::scoped_lock lock(waitMutex);
	if (!d3d12Fence || !fenceEvent) {
		return false;
	}

	using namespace std::chrono;
	const auto start = steady_clock::now();
	for (;;) {
		// A timed-out registration can signal this event during a later wait.
		// Only the fence value proves that the requested work has finished.
		const uint64_t current = d3d12Fence->GetCompletedValue();
		if (current == UINT64_MAX) {
			logger::error("[DX12Bridge] WaitForFenceOnCPU detected device removal (completed == UINT64_MAX)");
			return false;
		}
		if (current >= a_value)
			return true;

		DWORD remainingMs = INFINITE;
		if (a_timeoutMs != INFINITE) {
			const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
			if (elapsed >= milliseconds(a_timeoutMs)) {
				logger::warn("[DX12Bridge] WaitForFenceOnCPU({}) timed out (completed={})", a_value, current);
				return false;
			}
			remainingMs = a_timeoutMs - static_cast<DWORD>(elapsed.count());
		}

		if (!ResetEvent(fenceEvent)) {
			logger::error("[DX12Bridge] ResetEvent failed (error {})", GetLastError());
			return false;
		}
		const HRESULT hr = d3d12Fence->SetEventOnCompletion(a_value, fenceEvent);
		if (FAILED(hr)) {
			logger::error("[DX12Bridge] SetEventOnCompletion({}) failed (HRESULT: 0x{:08X})", a_value, static_cast<uint32_t>(hr));
			return false;
		}

		const DWORD waitRes = WaitForSingleObject(fenceEvent, remainingMs);
		if (waitRes != WAIT_OBJECT_0) {
			logger::warn("[DX12Bridge] WaitForFenceOnCPU({}) returned {} (completed={})", a_value, waitRes, d3d12Fence->GetCompletedValue());
			return false;
		}
	}
}

bool DX12Bridge::ExecuteComputePass(
	const std::function<void(ID3D12GraphicsCommandList4*)>& a_recordFn,
	bool a_syncFromD3D11,
	bool a_syncBackToD3D11,
	bool a_useAsyncCompute)
{
	if (!ready.load(std::memory_order_acquire) || !a_recordFn) {
		return false;
	}

	std::scoped_lock lock(executeMutex);

	const bool useCompute = a_useAsyncCompute && capabilities.asyncCompute && computeQueue != nullptr;
	ID3D12CommandQueue* queue = useCompute ? computeQueue.get() : directQueue.get();
	CommandRing& ring = useCompute ? computeRing : directRing;

	if (!queue) {
		return false;
	}

	CommandSlot& slot = ring.slots[ring.nextIndex];
	if (!slot.allocator || !slot.commandList) {
		return false;
	}

	if (slot.fenceValue > 0 && !WaitForFenceOnCPU(slot.fenceValue, kFenceWaitTimeoutMs)) {
		return false;
	}

	HRESULT hr = slot.allocator->Reset();
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] CommandAllocator::Reset failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return false;
	}

	hr = slot.commandList->Reset(slot.allocator.get(), nullptr);
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] CommandList::Reset failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return false;
	}

	a_recordFn(slot.commandList.get());

	hr = slot.commandList->Close();
	if (FAILED(hr)) {
		logger::error("[DX12Bridge] CommandList::Close failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return false;
	}

	if (a_syncFromD3D11) {
		if (SignalD3D11ToD3D12(queue) == 0) {
			return false;
		}
	}

	ID3D12CommandList* cmdLists[] = { slot.commandList.get() };
	queue->ExecuteCommandLists(1, cmdLists);

	if (a_syncBackToD3D11) {
		slot.fenceValue = SignalD3D12ToD3D11(queue);
	} else {
		slot.fenceValue = SignalQueue(queue);
	}

	ring.nextIndex = (ring.nextIndex + 1) % kCommandRingSize;
	return slot.fenceValue != 0;
}

void DX12Bridge::SetSwapChainActive(bool a_active)
{
	swapChainActive.store(a_active, std::memory_order_relaxed);
}

bool DX12Bridge::IsSwapChainActive() const
{
	return swapChainActive.load(std::memory_order_relaxed);
}

std::string DX12Bridge::FormatShaderModel(uint32_t a_shaderModel)
{
	if (a_shaderModel == 0) {
		return "None";
	}
	const uint32_t major = (a_shaderModel >> 4) & 0xFu;
	const uint32_t minor = a_shaderModel & 0xFu;
	return std::format("{}.{}", major, minor);
}

void DX12Bridge::DrawStatusSection()
{
	ImGui::SeparatorText(T(TKEY("bridge_heading"), "DX12 Core Bridge"));

	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const bool isReady = IsReady();
	const auto& caps = capabilities;

	if (!isReady) {
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("bridge_unavailable"), "DX12 Bridge inactive (running in DX11-only fallback mode)."));
		return;
	}

	const char* modeLabel = IsSwapChainActive() ?
	                            T(TKEY("mode_unified_swapchain"), "Unified (Shared with DX12 SwapChain)") :
	                            T(TKEY("mode_headless_compute"), "Headless Compute (Native DX11 SwapChain)");

	const auto smStr = FormatShaderModel(caps.maxShaderModel);
	const auto* dxcCache = DX12ShaderCache::GetSingleton();
	const bool dxcLoaded = dxcCache->HasDXC();
	const auto cacheStats = dxcCache->GetStats();

	const auto drawBoolBadge = [&](bool supported) {
		Util::Badge(
			supported ? T(TKEY("tier_supported"), "Supported") : T(TKEY("tier_unavailable"), "Unavailable"),
			supported ? palette.SuccessColor : palette.Disable);
	};

	if (ImGui::BeginTable("##DX12BridgeStatusTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH)) {
		ImGui::TableSetupColumn(T(TKEY("col_property"), "Property"), ImGuiTableColumnFlags_WidthFixed);
		ImGui::TableSetupColumn(T(TKEY("col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_adapter"), "Adapter"));
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(caps.adapterName.c_str());

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_mode"), "Bridge Mode"));
		ImGui::TableNextColumn();
		ImGui::TextColored(palette.InfoColor, "%s", modeLabel);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_shader_model"), "Max Shader Model"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("shader_model_value"), "SM %s"), smStr.c_str());

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_sm66"), "SM 6.6+ Baseline"));
		ImGui::TableNextColumn();
		drawBoolBadge(caps.sm66);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_dxr11"), "DXR 1.1 Inline Ray Tracing"));
		ImGui::TableNextColumn();
		drawBoolBadge(caps.dxr11);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_coop_vec"), "Cooperative Vectors (SM 6.9+)"));
		ImGui::TableNextColumn();
		drawBoolBadge(caps.coopVec);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_vrs_tier"), "Variable Rate Shading (VRS)"));
		ImGui::TableNextColumn();
		if (caps.vrsTier >= static_cast<uint32_t>(D3D12_VARIABLE_SHADING_RATE_TIER_2)) {
			ImGui::TextColored(palette.SuccessColor, T(TKEY("vrs_tier2_value"), "Tier 2 (%upx tile)"), caps.vrsTileSize);
		} else if (caps.vrsTier == static_cast<uint32_t>(D3D12_VARIABLE_SHADING_RATE_TIER_1)) {
			ImGui::TextColored(palette.InfoColor, "%s", T(TKEY("vrs_tier1_value"), "Tier 1 (Per-Draw)"));
		} else {
			drawBoolBadge(false);
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_async_compute"), "Async Compute Queue"));
		ImGui::TableNextColumn();
		drawBoolBadge(caps.asyncCompute);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_dxc_compiler"), "Runtime DXC (dxcompiler.dll)"));
		ImGui::TableNextColumn();
		drawBoolBadge(dxcLoaded);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_dxil_cache"), "DXIL Cache"));
		ImGui::TableNextColumn();
		ImGui::Text(
			T(TKEY("dxil_cache_stats"), "%zu cached (%llu disk hits, %llu compiled, %llu failed)"),
			cacheStats.memoryEntries,
			static_cast<unsigned long long>(cacheStats.diskHits),
			static_cast<unsigned long long>(cacheStats.compiles),
			static_cast<unsigned long long>(cacheStats.failures));

		ImGui::EndTable();
	}

	if (Util::Button(T(TKEY("clear_dxil_cache_btn"), "Clear DXIL Shader Cache"))) {
		DX12ShaderCache::GetSingleton()->ClearCache(true);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("clear_dxil_cache_tooltip"), "Clears in-memory and on-disk compiled DXIL shader blobs under Data/ShaderCache/DX12."));
	}
}

bool DX12Bridge::CreateCommandRing(D3D12_COMMAND_LIST_TYPE a_type, CommandRing& a_ring, const wchar_t* a_prefix)
{
	a_ring.nextIndex = 0;
	for (uint32_t i = 0; i < kCommandRingSize; ++i) {
		auto& slot = a_ring.slots[i];
		slot.fenceValue = 0;

		HRESULT hr = d3d12Device->CreateCommandAllocator(a_type, IID_PPV_ARGS(slot.allocator.put()));
		if (FAILED(hr) || !slot.allocator) {
			logger::error("[DX12Bridge] CreateCommandAllocator[{}] failed (HRESULT: 0x{:08X})", i, static_cast<uint32_t>(hr));
			ResetCommandRing(a_ring);
			return false;
		}
		const auto allocName = std::format(L"{}Allocator[{}]", a_prefix, i);
		slot.allocator->SetName(allocName.c_str());

		hr = d3d12Device->CreateCommandList(0, a_type, slot.allocator.get(), nullptr, IID_PPV_ARGS(slot.commandList.put()));
		if (FAILED(hr) || !slot.commandList) {
			logger::error("[DX12Bridge] CreateCommandList[{}] failed (HRESULT: 0x{:08X})", i, static_cast<uint32_t>(hr));
			ResetCommandRing(a_ring);
			return false;
		}
		const auto listName = std::format(L"{}CmdList[{}]", a_prefix, i);
		slot.commandList->SetName(listName.c_str());

		hr = slot.commandList->Close();
		if (FAILED(hr)) {
			logger::error("[DX12Bridge] Initial CommandList::Close[{}] failed (HRESULT: 0x{:08X})", i, static_cast<uint32_t>(hr));
			ResetCommandRing(a_ring);
			return false;
		}
	}
	return true;
}

void DX12Bridge::ResetCommandRing(CommandRing& a_ring)
{
	for (auto& slot : a_ring.slots) {
		slot.commandList = nullptr;
		slot.allocator = nullptr;
		slot.fenceValue = 0;
	}
	a_ring.nextIndex = 0;
}

void DX12Bridge::ProbeCapabilities(IDXGIAdapter* a_adapter)
{
	capabilities = {};

	if (a_adapter) {
		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(a_adapter->GetDesc(&desc))) {
			capabilities.adapterName = Util::WStringToString(desc.Description);
		}
	}

	// Step down from SM 6.9 to SM 6.0 because CheckFeatureSupport returns E_INVALIDARG
	// when queried with a shader model newer than the installed runtime knows.
	static constexpr std::array<uint32_t, 10> kShaderModels = {
		0x69, 0x68, 0x67, 0x66, 0x65, 0x64, 0x63, 0x62, 0x61, 0x60
	};
	for (const uint32_t candidate : kShaderModels) {
		D3D12_FEATURE_DATA_SHADER_MODEL smData{};
		smData.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(candidate);
		if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smData, sizeof(smData)))) {
			capabilities.maxShaderModel = static_cast<uint32_t>(smData.HighestShaderModel);
			break;
		}
	}
	capabilities.sm66 = capabilities.maxShaderModel >= static_cast<uint32_t>(D3D_SHADER_MODEL_6_6);

	D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
		capabilities.dxr11 = (d3d12Device5 != nullptr) && (opts5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1);
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS6 opts6{};
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opts6, sizeof(opts6)))) {
		capabilities.vrsTier = static_cast<uint32_t>(opts6.VariableShadingRateTier);
		capabilities.vrsTileSize = static_cast<uint32_t>(opts6.ShadingRateImageTileSize);
	}

	// Cooperative Vectors require SM 6.9+ and an Agility SDK / driver runtime that advertises the tier.
	capabilities.coopVec = false;
#if defined(D3D12_COOPERATIVE_VECTOR_TIER_1_0)
	if (capabilities.maxShaderModel >= 0x69) {
		D3D12_FEATURE_DATA_D3D12_OPTIONS_COOPERATIVE_VECTORS coopOpts{};
		if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS_COOPERATIVE_VECTORS, &coopOpts, sizeof(coopOpts)))) {
			capabilities.coopVec = coopOpts.CooperativeVectorTier >= D3D12_COOPERATIVE_VECTOR_TIER_1_0;
		}
	}
#endif

	capabilities.asyncCompute = (computeQueue != nullptr);
	capabilities.dxcAvailable = DX12ShaderCache::GetSingleton()->EnsureInitialized();
}

void DX12Bridge::ResetInternalState()
{
	ready.store(false, std::memory_order_release);
	swapChainActive.store(false, std::memory_order_relaxed);

	ResetCommandRing(computeRing);
	ResetCommandRing(directRing);

	if (fenceEvent) {
		CloseHandle(fenceEvent);
		fenceEvent = nullptr;
	}

	d3d11Fence = nullptr;
	d3d12Fence = nullptr;
	computeQueue = nullptr;
	directQueue = nullptr;
	d3d12Device5 = nullptr;
	d3d12Device = nullptr;
	d3d11Context4 = nullptr;
	d3d11Device5 = nullptr;
	capabilities = {};
	fenceValue.store(0, std::memory_order_relaxed);
}

#undef I18N_KEY_PREFIX
