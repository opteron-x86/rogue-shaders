#include "UniversalDenoiser.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <dxgi1_4.h>
#include <filesystem>
#include <format>
#include <vector>

#include "DX12Bridge.h"
#include "DX12ShaderCache.h"
#include "DX12SharedResource.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "ui.universal_denoiser."

namespace
{
	constexpr uint32_t kVendorIdNvidia = 0x10DEu;

	constexpr uint32_t kFlagDiffuseYSh = 1u << 0u;
	constexpr uint32_t kFlagDiffuseCoCg = 1u << 1u;
	constexpr uint32_t kFlagAO = 1u << 2u;
	constexpr uint32_t kFlagSpecular = 1u << 3u;
	constexpr uint32_t kFlagHasMotionVectors = 1u << 4u;

	constexpr uint32_t kMaxAtrousIterations = 5u;

	constexpr const wchar_t* kTemporalSM50Path = L"Data\\Shaders\\Common\\UniversalDenoiser\\DenoiserTemporal_SM50.cs.hlsl";
	constexpr const wchar_t* kAtrousSM50Path = L"Data\\Shaders\\Common\\UniversalDenoiser\\DenoiserAtrous_SM50.cs.hlsl";
	constexpr const wchar_t* kTemporalSM66Path = L"Data\\Shaders\\Common\\UniversalDenoiser\\DX12\\DenoiserTemporal_SM66.cs.hlsl";
	constexpr const wchar_t* kAtrousSM66Path = L"Data\\Shaders\\Common\\UniversalDenoiser\\DX12\\DenoiserAtrous_SM66.cs.hlsl";

	constexpr uint32_t Align256(size_t a_bytes)
	{
		return static_cast<uint32_t>((a_bytes + 255u) & ~size_t{ 255u });
	}

	float SanitizeFloatParam(float a_value, float a_min, float a_max, float a_default)
	{
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	std::filesystem::path GetExecutableDirectory()
	{
		wchar_t buf[MAX_PATH]{};
		const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
		if (len == 0u || len >= MAX_PATH) {
			return {};
		}
		return std::filesystem::path(buf).parent_path();
	}

	DXGI_FORMAT ResolveNonTypelessFormat(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_R32_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_FLOAT;
		case DXGI_FORMAT_R8_TYPELESS:
			return DXGI_FORMAT_R8_UNORM;
		case DXGI_FORMAT_R16G16_TYPELESS:
			return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS:
			return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			return DXGI_FORMAT_R10G10B10A2_UNORM;
		default:
			return a_format;
		}
	}

	struct TextureKey
	{
		uint32_t width = 0u;
		uint32_t height = 0u;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

		bool operator==(const TextureKey&) const = default;
	};

	bool ExtractTexture2DFromSRV(
		ID3D11ShaderResourceView* a_srv,
		winrt::com_ptr<ID3D11Texture2D>& a_outTex,
		D3D11_TEXTURE2D_DESC& a_outDesc,
		DXGI_FORMAT& a_outViewFormat)
	{
		if (!a_srv) {
			return false;
		}

		winrt::com_ptr<ID3D11Resource> res;
		a_srv->GetResource(res.put());
		if (!res) {
			return false;
		}

		if (FAILED(res->QueryInterface(IID_PPV_ARGS(a_outTex.put()))) || !a_outTex) {
			return false;
		}

		a_outTex->GetDesc(&a_outDesc);
		if (a_outDesc.Width == 0u || a_outDesc.Height == 0u || a_outDesc.SampleDesc.Count > 1u) {
			return false;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		a_srv->GetDesc(&srvDesc);
		a_outViewFormat = ResolveNonTypelessFormat(srvDesc.Format != DXGI_FORMAT_UNKNOWN ? srvDesc.Format : a_outDesc.Format);
		return true;
	}

	bool ExtractTexture2DFromUAV(
		ID3D11UnorderedAccessView* a_uav,
		winrt::com_ptr<ID3D11Texture2D>& a_outTex,
		D3D11_TEXTURE2D_DESC& a_outDesc,
		DXGI_FORMAT& a_outViewFormat)
	{
		if (!a_uav) {
			return false;
		}

		winrt::com_ptr<ID3D11Resource> res;
		a_uav->GetResource(res.put());
		if (!res) {
			return false;
		}

		if (FAILED(res->QueryInterface(IID_PPV_ARGS(a_outTex.put()))) || !a_outTex) {
			return false;
		}

		a_outTex->GetDesc(&a_outDesc);
		if (a_outDesc.Width == 0u || a_outDesc.Height == 0u || a_outDesc.SampleDesc.Count > 1u) {
			return false;
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		a_uav->GetDesc(&uavDesc);
		a_outViewFormat = ResolveNonTypelessFormat(uavDesc.Format != DXGI_FORMAT_UNKNOWN ? uavDesc.Format : a_outDesc.Format);
		return true;
	}

	void CopyTextureSubrectD3D11(
		ID3D11DeviceContext* a_ctx,
		ID3D11Texture2D* a_dst,
		const D3D11_TEXTURE2D_DESC& a_dstDesc,
		ID3D11Texture2D* a_src,
		const D3D11_TEXTURE2D_DESC& a_srcDesc,
		uint32_t a_width,
		uint32_t a_height)
	{
		if (!a_ctx || !a_dst || !a_src) {
			return;
		}

		if (a_dstDesc.Width == a_srcDesc.Width &&
			a_dstDesc.Height == a_srcDesc.Height &&
			a_dstDesc.MipLevels == 1u &&
			a_srcDesc.MipLevels == 1u &&
			a_dstDesc.ArraySize == 1u &&
			a_srcDesc.ArraySize == 1u &&
			a_dstDesc.Format == a_srcDesc.Format) {
			a_ctx->CopyResource(a_dst, a_src);
			return;
		}

		D3D11_BOX srcBox{};
		srcBox.left = 0u;
		srcBox.top = 0u;
		srcBox.front = 0u;
		srcBox.right = std::min({ a_width, a_srcDesc.Width, a_dstDesc.Width });
		srcBox.bottom = std::min({ a_height, a_srcDesc.Height, a_dstDesc.Height });
		srcBox.back = 1u;
		a_ctx->CopySubresourceRegion(a_dst, 0u, 0u, 0u, 0u, a_src, 0u, &srcBox);
	}

	uint32_t QueryAdapterVendorId(ID3D11Device* a_device)
	{
		if (!a_device) {
			return 0u;
		}
		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) || !dxgiDevice) {
			return 0u;
		}
		winrt::com_ptr<IDXGIAdapter> adapter;
		if (FAILED(dxgiDevice->GetAdapter(adapter.put())) || !adapter) {
			return 0u;
		}
		DXGI_ADAPTER_DESC desc{};
		if (FAILED(adapter->GetDesc(&desc))) {
			return 0u;
		}
		return desc.VendorId;
	}

	/** @brief RAII saver/restorer for D3D11 compute shader pipeline bindings touched by UniversalDenoiser. */
	class ScopedD3D11ComputeState
	{
	public:
		explicit ScopedD3D11ComputeState(ID3D11DeviceContext* a_ctx) :
			ctx(a_ctx)
		{
			if (!ctx) {
				return;
			}
			UINT numInstances = 0u;
			ctx->CSGetShader(savedShader.put(), nullptr, &numInstances);
			ctx->CSGetConstantBuffers(0u, 1u, savedCB.put());
			ctx->CSGetShaderResources(0u, static_cast<UINT>(savedSRVs.size()), savedSRVs.data());
			ctx->CSGetUnorderedAccessViews(0u, static_cast<UINT>(savedUAVs.size()), savedUAVs.data());
		}

		~ScopedD3D11ComputeState()
		{
			if (!ctx) {
				return;
			}

			// Unbind active views first so D3D11 never hits transient SRV/UAV overlap during restoration.
			std::array<ID3D11ShaderResourceView*, 13> nullSRVs{};
			std::array<ID3D11UnorderedAccessView*, 7> nullUAVs{};
			ctx->CSSetShaderResources(0u, static_cast<UINT>(nullSRVs.size()), nullSRVs.data());
			ctx->CSSetUnorderedAccessViews(0u, static_cast<UINT>(nullUAVs.size()), nullUAVs.data(), nullptr);

			ID3D11Buffer* cbPtr = savedCB.get();
			ctx->CSSetConstantBuffers(0u, 1u, &cbPtr);
			ctx->CSSetShaderResources(0u, static_cast<UINT>(savedSRVs.size()), savedSRVs.data());
			ctx->CSSetUnorderedAccessViews(0u, static_cast<UINT>(savedUAVs.size()), savedUAVs.data(), nullptr);
			ctx->CSSetShader(savedShader.get(), nullptr, 0u);

			for (auto* srv : savedSRVs) {
				if (srv) {
					srv->Release();
				}
			}
			for (auto* uav : savedUAVs) {
				if (uav) {
					uav->Release();
				}
			}
		}

		ScopedD3D11ComputeState(const ScopedD3D11ComputeState&) = delete;
		ScopedD3D11ComputeState& operator=(const ScopedD3D11ComputeState&) = delete;

	private:
		ID3D11DeviceContext* ctx = nullptr;
		winrt::com_ptr<ID3D11ComputeShader> savedShader;
		winrt::com_ptr<ID3D11Buffer> savedCB;
		std::array<ID3D11ShaderResourceView*, 13> savedSRVs{};
		std::array<ID3D11UnorderedAccessView*, 7> savedUAVs{};
	};

	struct DX11Texture2D
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		D3D11_TEXTURE2D_DESC desc{};

		bool Create(ID3D11Device* a_device, uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, const char* a_name)
		{
			Reset();
			if (!a_device || a_width == 0u || a_height == 0u) {
				return false;
			}

			desc = {};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = a_format;
			desc.SampleDesc = { 1u, 0u };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			HRESULT hr = a_device->CreateTexture2D(&desc, nullptr, texture.put());
			if (FAILED(hr) || !texture) {
				Reset();
				return false;
			}
			Util::SetResourceName(texture.get(), "%s", a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0u;
			srvDesc.Texture2D.MipLevels = 1u;
			hr = a_device->CreateShaderResourceView(texture.get(), &srvDesc, srv.put());
			if (FAILED(hr) || !srv) {
				Reset();
				return false;
			}
			Util::SetResourceName(srv.get(), "%s SRV", a_name);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0u;
			hr = a_device->CreateUnorderedAccessView(texture.get(), &uavDesc, uav.put());
			if (FAILED(hr) || !uav) {
				Reset();
				return false;
			}
			Util::SetResourceName(uav.get(), "%s UAV", a_name);
			return true;
		}

		void Reset()
		{
			uav = nullptr;
			srv = nullptr;
			texture = nullptr;
			desc = {};
		}

		bool IsValid() const { return texture != nullptr && srv != nullptr && uav != nullptr; }
	};

	struct DX12InternalTexture
	{
		winrt::com_ptr<ID3D12Resource> resource;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;

		bool Create(ID3D12Device* a_device, uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, const wchar_t* a_name)
		{
			Reset();
			if (!a_device || a_width == 0u || a_height == 0u) {
				return false;
			}

			const CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
			const CD3DX12_RESOURCE_DESC texDesc = CD3DX12_RESOURCE_DESC::Tex2D(
				a_format,
				a_width,
				a_height,
				1u,
				1u,
				1u,
				0u,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

			const HRESULT hr = a_device->CreateCommittedResource(
				&heapProps,
				D3D12_HEAP_FLAG_NONE,
				&texDesc,
				D3D12_RESOURCE_STATE_COMMON,
				nullptr,
				IID_PPV_ARGS(resource.put()));
			if (FAILED(hr) || !resource) {
				Reset();
				return false;
			}

			resource->SetName(a_name);
			format = a_format;
			state = D3D12_RESOURCE_STATE_COMMON;
			return true;
		}

		void Transition(ID3D12GraphicsCommandList* a_cmdList, D3D12_RESOURCE_STATES a_targetState)
		{
			if (!a_cmdList || !resource || state == a_targetState) {
				return;
			}
			const D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource.get(), state, a_targetState);
			a_cmdList->ResourceBarrier(1u, &barrier);
			state = a_targetState;
		}

		void Reset()
		{
			resource = nullptr;
			format = DXGI_FORMAT_UNKNOWN;
			state = D3D12_RESOURCE_STATE_COMMON;
		}

		bool IsValid() const { return resource != nullptr; }
	};
}  // namespace

struct UniversalDenoiser::VendorProbes
{
	struct DllProbe
	{
		HMODULE module = nullptr;
		bool ownsHandle = false;
		bool available = false;
		std::string loadedPath;

		void Release()
		{
			if (module && ownsHandle && !globals::game::quitGame.load(std::memory_order_relaxed)) {
				FreeLibrary(module);
			}
			module = nullptr;
			ownsHandle = false;
			available = false;
			loadedPath.clear();
		}
	};

	bool probed = false;
	DllProbe dlssRR{};
	DllProbe ffxDenoiser{};
	DllProbe nrd{};

	~VendorProbes()
	{
		Reset();
	}

	void Reset()
	{
		dlssRR.Release();
		ffxDenoiser.Release();
		nrd.Release();
		probed = false;
	}

	static bool HasAnyExport(HMODULE a_mod, std::initializer_list<const char*> a_exports)
	{
		if (!a_mod) {
			return false;
		}
		for (const char* name : a_exports) {
			if (GetProcAddress(a_mod, name) != nullptr) {
				return true;
			}
		}
		return false;
	}

	static std::vector<std::filesystem::path> BuildSearchDirs(const wchar_t* a_subdir)
	{
		std::vector<std::filesystem::path> dirs;
		auto pushDir = [&](const std::filesystem::path& a_dir) {
			if (!a_dir.empty()) {
				dirs.push_back(a_dir);
			}
		};

		if (a_subdir && a_subdir[0] != L'\0') {
			pushDir(std::filesystem::path(a_subdir));
		}

		const auto modulePath = Util::PathHelpers::GetCurrentModuleRealPath();
		if (!modulePath.empty()) {
			const auto modDir = modulePath.parent_path();
			pushDir(modDir);
			pushDir(modDir / L"CommunityShaders");
		}
		pushDir(std::filesystem::path(L"Data/SKSE/Plugins/CommunityShaders"));
		pushDir(std::filesystem::path(L"Data/SKSE/Plugins"));
		pushDir(GetExecutableDirectory());
		return dirs;
	}

	static void ProbeLibrary(
		DllProbe& a_probe,
		const wchar_t* a_dllName,
		const wchar_t* a_preferredSubdir,
		bool a_allowLoadFromDisk,
		std::initializer_list<const char*> a_expectedExports)
	{
		a_probe.Release();

		// Prefer an already-loaded module handle (zero side effects, non-owning).
		if (HMODULE existing = GetModuleHandleW(a_dllName)) {
			a_probe.module = existing;
			a_probe.ownsHandle = false;
			a_probe.available = HasAnyExport(existing, a_expectedExports);

			wchar_t pathBuf[MAX_PATH]{};
			const DWORD len = GetModuleFileNameW(existing, pathBuf, MAX_PATH);
			a_probe.loadedPath = (len > 0u && len < MAX_PATH) ? Util::PathHelpers::ToUtf8(std::filesystem::path(pathBuf)) : Util::WStringToString(a_dllName);
			return;
		}

		if (!a_allowLoadFromDisk) {
			return;
		}

		std::error_code ec;
		const auto searchDirs = BuildSearchDirs(a_preferredSubdir);
		for (const auto& dir : searchDirs) {
			const auto candidate = dir / a_dllName;
			if (!std::filesystem::is_regular_file(candidate, ec)) {
				continue;
			}
			HMODULE loaded = LoadLibraryW(candidate.c_str());
			if (!loaded) {
				continue;
			}
			const bool hasExport = HasAnyExport(loaded, a_expectedExports);
			if (!hasExport) {
				FreeLibrary(loaded);
				continue;
			}
			a_probe.module = loaded;
			a_probe.ownsHandle = true;
			a_probe.available = true;
			a_probe.loadedPath = Util::PathHelpers::ToUtf8(candidate);
			return;
		}
	}
};

struct UniversalDenoiser::DX11Resources
{
	winrt::com_ptr<ID3D11ComputeShader> temporalCS;
	winrt::com_ptr<ID3D11ComputeShader> atrousCS;
	winrt::com_ptr<ID3D11ComputeShader> copyDepthCS;
	winrt::com_ptr<ID3D11Buffer> constantBuffer;

	DX11Texture2D dummyZero1x1;
	DX11Texture2D dummyUavFloat4;
	DX11Texture2D dummyUavFloat2;
	DX11Texture2D dummyUavFloat1;

	std::array<DX11Texture2D, 2> histDiffuseYSh{};
	std::array<DX11Texture2D, 2> histDiffuseCoCg{};
	std::array<DX11Texture2D, 2> histAO{};
	std::array<DX11Texture2D, 2> histSpecular{};
	std::array<DX11Texture2D, 2> histMoments{};
	std::array<DX11Texture2D, 2> histGeo{};

	std::array<DX11Texture2D, 2> atrousDiffuseYSh{};
	std::array<DX11Texture2D, 2> atrousDiffuseCoCg{};
	std::array<DX11Texture2D, 2> atrousAO{};
	std::array<DX11Texture2D, 2> atrousSpecular{};
	std::array<DX11Texture2D, 2> atrousVariance{};

	uint32_t width = 0u;
	uint32_t height = 0u;
	uint32_t historyIndex = 0u;
	bool shadersAttempted = false;
	bool copyDepthAttempted = false;

	void ReleaseShaders()
	{
		temporalCS = nullptr;
		atrousCS = nullptr;
		copyDepthCS = nullptr;
		shadersAttempted = false;
		copyDepthAttempted = false;
	}

	void ReleaseWorkingTextures()
	{
		for (uint32_t i = 0u; i < 2u; ++i) {
			histDiffuseYSh[i].Reset();
			histDiffuseCoCg[i].Reset();
			histAO[i].Reset();
			histSpecular[i].Reset();
			histMoments[i].Reset();
			histGeo[i].Reset();

			atrousDiffuseYSh[i].Reset();
			atrousDiffuseCoCg[i].Reset();
			atrousAO[i].Reset();
			atrousSpecular[i].Reset();
			atrousVariance[i].Reset();
		}
		width = 0u;
		height = 0u;
		historyIndex = 0u;
	}

	void Reset()
	{
		ReleaseWorkingTextures();
		dummyZero1x1.Reset();
		dummyUavFloat4.Reset();
		dummyUavFloat2.Reset();
		dummyUavFloat1.Reset();
		constantBuffer = nullptr;
		ReleaseShaders();
	}

	bool EnsureShaders()
	{
		if (temporalCS && atrousCS) {
			return true;
		}
		if (shadersAttempted) {
			return false;
		}
		shadersAttempted = true;

		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(kTemporalSM50Path, {}, "cs_5_0", "main"))) {
			temporalCS.attach(raw);
			Util::SetResourceName(temporalCS.get(), "UniversalDenoiser::TemporalSM50CS");
		}
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(kAtrousSM50Path, {}, "cs_5_0", "main"))) {
			atrousCS.attach(raw);
			Util::SetResourceName(atrousCS.get(), "UniversalDenoiser::AtrousSM50CS");
		}

		if (!temporalCS || !atrousCS) {
			logger::warn("[UniversalDenoiser] Failed to compile DX11 SM 5.0 SVGF++ compute shaders");
			return false;
		}
		return true;
	}

	bool EnsureCopyDepthShader()
	{
		if (copyDepthCS) {
			return true;
		}
		if (copyDepthAttempted) {
			return false;
		}
		copyDepthAttempted = true;

		const std::vector<std::pair<const char*, const char*>> defines = { { "DENOISER_COPY_DEPTH_ONLY", "1" } };
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(kTemporalSM50Path, defines, "cs_5_0", "main"))) {
			copyDepthCS.attach(raw);
			Util::SetResourceName(copyDepthCS.get(), "UniversalDenoiser::CopyDepthToR32FCS");
		}
		return copyDepthCS != nullptr;
	}

	bool EnsureStaticBuffers(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
	{
		if (!a_device || !a_context) {
			return false;
		}

		if (!constantBuffer) {
			D3D11_BUFFER_DESC cbDesc{};
			cbDesc.ByteWidth = Align256(sizeof(UniversalDenoiserCB));
			cbDesc.Usage = D3D11_USAGE_DYNAMIC;
			cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

			const HRESULT hr = a_device->CreateBuffer(&cbDesc, nullptr, constantBuffer.put());
			if (FAILED(hr) || !constantBuffer) {
				logger::error("[UniversalDenoiser] Failed to create DX11 constant buffer (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
				return false;
			}
			Util::SetResourceName(constantBuffer.get(), "UniversalDenoiser::DX11CB");
		}

		if (!dummyZero1x1.IsValid()) {
			if (!dummyZero1x1.Create(a_device, 1u, 1u, DXGI_FORMAT_R16G16B16A16_FLOAT, "UniversalDenoiser::DX11DummyZero")) {
				return false;
			}
			constexpr float kZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			a_context->ClearUnorderedAccessViewFloat(dummyZero1x1.uav.get(), kZero);
		}

		if (!dummyUavFloat4.IsValid() &&
			!dummyUavFloat4.Create(a_device, 1u, 1u, DXGI_FORMAT_R16G16B16A16_FLOAT, "UniversalDenoiser::DX11DummyUavF4")) {
			return false;
		}
		if (!dummyUavFloat2.IsValid() &&
			!dummyUavFloat2.Create(a_device, 1u, 1u, DXGI_FORMAT_R16G16_FLOAT, "UniversalDenoiser::DX11DummyUavF2")) {
			return false;
		}
		if (!dummyUavFloat1.IsValid() &&
			!dummyUavFloat1.Create(a_device, 1u, 1u, DXGI_FORMAT_R16_FLOAT, "UniversalDenoiser::DX11DummyUavF1")) {
			return false;
		}

		return true;
	}

	bool EnsureWorkingTextures(ID3D11Device* a_device, uint32_t a_width, uint32_t a_height, bool& a_outResized)
	{
		a_outResized = false;
		if (width == a_width && height == a_height && histDiffuseYSh[0].IsValid() && atrousVariance[0].IsValid()) {
			return true;
		}

		ReleaseWorkingTextures();
		a_outResized = true;

		for (uint32_t i = 0u; i < 2u; ++i) {
			const auto idxStr = std::to_string(i);
			if (!histDiffuseYSh[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, ("UniversalDenoiser::DX11HistDiffY[" + idxStr + "]").c_str()) ||
				!histDiffuseCoCg[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16_FLOAT, ("UniversalDenoiser::DX11HistCoCg[" + idxStr + "]").c_str()) ||
				!histAO[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16_FLOAT, ("UniversalDenoiser::DX11HistAO[" + idxStr + "]").c_str()) ||
				!histSpecular[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, ("UniversalDenoiser::DX11HistSpec[" + idxStr + "]").c_str()) ||
				!histMoments[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R32G32B32A32_FLOAT, ("UniversalDenoiser::DX11HistMoments[" + idxStr + "]").c_str()) ||
				!histGeo[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R32G32B32A32_FLOAT, ("UniversalDenoiser::DX11HistGeo[" + idxStr + "]").c_str()) ||
				!atrousDiffuseYSh[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, ("UniversalDenoiser::DX11AtrousDiffY[" + idxStr + "]").c_str()) ||
				!atrousDiffuseCoCg[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16_FLOAT, ("UniversalDenoiser::DX11AtrousCoCg[" + idxStr + "]").c_str()) ||
				!atrousAO[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16_FLOAT, ("UniversalDenoiser::DX11AtrousAO[" + idxStr + "]").c_str()) ||
				!atrousSpecular[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, ("UniversalDenoiser::DX11AtrousSpec[" + idxStr + "]").c_str()) ||
				!atrousVariance[i].Create(a_device, a_width, a_height, DXGI_FORMAT_R16G16_FLOAT, ("UniversalDenoiser::DX11AtrousVariance[" + idxStr + "]").c_str())) {
				ReleaseWorkingTextures();
				logger::error("[UniversalDenoiser] Failed to allocate DX11 working textures ({}x{})", a_width, a_height);
				return false;
			}
		}

		width = a_width;
		height = a_height;
		historyIndex = 0u;
		return true;
	}

	bool UploadCB(ID3D11DeviceContext* a_context, const UniversalDenoiserCB& a_data)
	{
		if (!a_context || !constantBuffer) {
			return false;
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(a_context->Map(constantBuffer.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) || !mapped.pData) {
			return false;
		}
		std::memcpy(mapped.pData, &a_data, sizeof(UniversalDenoiserCB));
		a_context->Unmap(constantBuffer.get(), 0u);
		return true;
	}
};

struct UniversalDenoiser::DX12Resources
{
	// 1 temporal pass (13 SRV + 7 UAV = 20) + up to 6 À-trous passes (6 * (6 SRV + 5 UAV) = 66) = 86 descriptors/frame.
	static constexpr uint32_t kTemporalSrvCount = 13u;
	static constexpr uint32_t kTemporalUavCount = 7u;
	static constexpr uint32_t kAtrousSrvCount = 6u;
	static constexpr uint32_t kAtrousUavCount = 5u;
	static constexpr uint32_t kMaxAtrousDispatches = kMaxAtrousIterations + 1u;
	static constexpr uint32_t kDescriptorsPerFrame = (kTemporalSrvCount + kTemporalUavCount) + kMaxAtrousDispatches * (kAtrousSrvCount + kAtrousUavCount);
	static constexpr uint32_t kDescriptorRingFrames = 3u;
	static constexpr uint32_t kTotalDescriptors = kDescriptorsPerFrame * kDescriptorRingFrames;

	static constexpr uint32_t kCbSlotStride = Align256(sizeof(UniversalDenoiserCB));
	static constexpr uint32_t kCbRingSlots = (1u + kMaxAtrousDispatches) * kDescriptorRingFrames;

	winrt::com_ptr<ID3D12RootSignature> temporalRootSig;
	winrt::com_ptr<ID3D12RootSignature> atrousRootSig;
	winrt::com_ptr<ID3D12PipelineState> temporalPSO;
	winrt::com_ptr<ID3D12PipelineState> atrousPSO;
	winrt::com_ptr<ID3D12DescriptorHeap> descriptorHeap;
	UINT descriptorStride = 0u;
	uint32_t frameRingIndex = 0u;

	winrt::com_ptr<ID3D12Resource> cbUploadRing;
	uint8_t* cbMapped = nullptr;
	uint32_t cbRingIndex = 0u;

	// Shared D3D11 <-> D3D12 input & output interop textures.
	DX12SharedTexture inDiffuseYSh;
	DX12SharedTexture inDiffuseCoCg;
	DX12SharedTexture inAO;
	DX12SharedTexture inSpecular;
	DX12SharedTexture inDepth;  // Always plain single-plane R32_FLOAT
	DX12SharedTexture inNormalRoughness;
	DX12SharedTexture inMotionVectors;

	DX12SharedTexture outDiffuseYSh;
	DX12SharedTexture outDiffuseCoCg;
	DX12SharedTexture outAO;
	DX12SharedTexture outSpecular;

	DX12SharedTexture dummyZero1x1;
	DX12InternalTexture dummyUavFloat4;
	DX12InternalTexture dummyUavFloat2;
	DX12InternalTexture dummyUavFloat1;

	TextureKey inDiffuseYKey{};
	TextureKey inDiffuseCoCgKey{};
	TextureKey inAOKey{};
	TextureKey inSpecKey{};
	TextureKey inDepthKey{};
	TextureKey inNormalKey{};
	TextureKey inMVKey{};

	TextureKey outDiffuseYKey{};
	TextureKey outDiffuseCoCgKey{};
	TextureKey outAOKey{};
	TextureKey outSpecKey{};

	// Pure DX12 DEFAULT-heap internal history and À-trous ping-pong textures (zero interop copy overhead).
	std::array<DX12InternalTexture, 2> histDiffuseYSh{};
	std::array<DX12InternalTexture, 2> histDiffuseCoCg{};
	std::array<DX12InternalTexture, 2> histAO{};
	std::array<DX12InternalTexture, 2> histSpecular{};
	std::array<DX12InternalTexture, 2> histMoments{};
	std::array<DX12InternalTexture, 2> histGeo{};

	std::array<DX12InternalTexture, 2> atrousDiffuseYSh{};
	std::array<DX12InternalTexture, 2> atrousDiffuseCoCg{};
	std::array<DX12InternalTexture, 2> atrousAO{};
	std::array<DX12InternalTexture, 2> atrousSpecular{};
	std::array<DX12InternalTexture, 2> atrousVariance{};

	uint32_t width = 0u;
	uint32_t height = 0u;
	uint32_t historyIndex = 0u;
	bool pipelineAttempted = false;
	bool pipelineReady = false;
	bool interopFailed = false;

	~DX12Resources()
	{
		Reset(false);
	}

	static void DrainDX12Gpu()
	{
		if (globals::game::quitGame.load(std::memory_order_relaxed)) {
			return;
		}
		if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
			const uint64_t val = bridge->SignalQueue();
			if (val > 0u) {
				bridge->WaitForFenceOnCPU(val, 2000u);
			}
		}
	}

	void ReleaseWorkingTextures(bool a_waitForGpu)
	{
		if (a_waitForGpu) {
			DrainDX12Gpu();
		}

		for (uint32_t i = 0u; i < 2u; ++i) {
			histDiffuseYSh[i].Reset();
			histDiffuseCoCg[i].Reset();
			histAO[i].Reset();
			histSpecular[i].Reset();
			histMoments[i].Reset();
			histGeo[i].Reset();

			atrousDiffuseYSh[i].Reset();
			atrousDiffuseCoCg[i].Reset();
			atrousAO[i].Reset();
			atrousSpecular[i].Reset();
			atrousVariance[i].Reset();
		}

		inDiffuseYSh.Reset();
		inDiffuseCoCg.Reset();
		inAO.Reset();
		inSpecular.Reset();
		inDepth.Reset();
		inNormalRoughness.Reset();
		inMotionVectors.Reset();

		outDiffuseYSh.Reset();
		outDiffuseCoCg.Reset();
		outAO.Reset();
		outSpecular.Reset();

		inDiffuseYKey = {};
		inDiffuseCoCgKey = {};
		inAOKey = {};
		inSpecKey = {};
		inDepthKey = {};
		inNormalKey = {};
		inMVKey = {};
		outDiffuseYKey = {};
		outDiffuseCoCgKey = {};
		outAOKey = {};
		outSpecKey = {};

		width = 0u;
		height = 0u;
		historyIndex = 0u;
	}

	void ReleasePipeline(bool a_waitForGpu)
	{
		if (a_waitForGpu) {
			DrainDX12Gpu();
		}
		temporalPSO = nullptr;
		atrousPSO = nullptr;
		temporalRootSig = nullptr;
		atrousRootSig = nullptr;
		pipelineAttempted = false;
		pipelineReady = false;
		interopFailed = false;
	}

	void Reset(bool a_waitForGpu)
	{
		if (a_waitForGpu) {
			DrainDX12Gpu();
		}

		ReleaseWorkingTextures(false);

		dummyZero1x1.Reset();
		dummyUavFloat4.Reset();
		dummyUavFloat2.Reset();
		dummyUavFloat1.Reset();

		if (cbUploadRing && cbMapped) {
			cbUploadRing->Unmap(0u, nullptr);
		}
		cbMapped = nullptr;
		cbUploadRing = nullptr;
		cbRingIndex = 0u;

		descriptorHeap = nullptr;
		descriptorStride = 0u;
		frameRingIndex = 0u;

		ReleasePipeline(false);
	}

	static bool CreateComputeRootSignature(
		ID3D12Device* a_device,
		uint32_t a_srvCount,
		uint32_t a_uavCount,
		const wchar_t* a_debugName,
		winrt::com_ptr<ID3D12RootSignature>& a_outSig)
	{
		CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, a_srvCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
		CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, a_uavCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

		std::array<CD3DX12_ROOT_PARAMETER1, 3> params{};
		params[0].InitAsConstantBufferView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
		params[1].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
		params[2].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

		CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.Init_1_1(static_cast<UINT>(params.size()), params.data(), 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

		winrt::com_ptr<ID3DBlob> serialized;
		winrt::com_ptr<ID3DBlob> errors;
		HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, serialized.put(), errors.put());
		if (FAILED(hr) || !serialized) {
			logger::warn("[UniversalDenoiser] Failed to serialize DX12 root signature (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
			return false;
		}

		hr = a_device->CreateRootSignature(0u, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(a_outSig.put()));
		if (FAILED(hr) || !a_outSig) {
			logger::warn("[UniversalDenoiser] CreateRootSignature failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
			return false;
		}
		a_outSig->SetName(a_debugName);
		return true;
	}

	bool EnsurePipeline(ID3D12Device* a_device)
	{
		if (pipelineReady) {
			return true;
		}
		if (pipelineAttempted) {
			return false;
		}
		pipelineAttempted = true;

		if (!a_device) {
			return false;
		}

		auto* shaderCache = DX12ShaderCache::GetSingleton();
		if (!shaderCache || !shaderCache->EnsureInitialized()) {
			return false;
		}

		if (!CreateComputeRootSignature(a_device, kTemporalSrvCount, kTemporalUavCount, L"UniversalDenoiser::DX12TemporalRootSig", temporalRootSig) ||
			!CreateComputeRootSignature(a_device, kAtrousSrvCount, kAtrousUavCount, L"UniversalDenoiser::DX12AtrousRootSig", atrousRootSig)) {
			temporalRootSig = nullptr;
			atrousRootSig = nullptr;
			return false;
		}

		const DX12ShaderBlob temporalBlob = shaderCache->CompileFromFile(kTemporalSM66Path, "main", "cs_6_6");
		const DX12ShaderBlob atrousBlob = shaderCache->CompileFromFile(kAtrousSM66Path, "main", "cs_6_6");
		if (!temporalBlob.IsValid() || !atrousBlob.IsValid()) {
			logger::info("[UniversalDenoiser] DX12 SM 6.6 SVGF++ shaders unavailable (dxcompiler.dll absent or compile failed); using DX11 SM 5.0 fallback");
			temporalRootSig = nullptr;
			atrousRootSig = nullptr;
			return false;
		}

		temporalPSO = shaderCache->CreateComputePipelineState(temporalRootSig.get(), temporalBlob, L"UniversalDenoiser::DX12TemporalSM66PSO", a_device);
		atrousPSO = shaderCache->CreateComputePipelineState(atrousRootSig.get(), atrousBlob, L"UniversalDenoiser::DX12AtrousSM66PSO", a_device);
		if (!temporalPSO || !atrousPSO) {
			temporalPSO = nullptr;
			atrousPSO = nullptr;
			temporalRootSig = nullptr;
			atrousRootSig = nullptr;
			return false;
		}

		if (!descriptorHeap) {
			D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
			heapDesc.NumDescriptors = kTotalDescriptors;
			heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			const HRESULT hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptorHeap.put()));
			if (FAILED(hr) || !descriptorHeap) {
				ReleasePipeline(false);
				return false;
			}
			descriptorHeap->SetName(L"UniversalDenoiser::DX12DescriptorHeap");
			descriptorStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		}

		if (!cbUploadRing) {
			const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
			const CD3DX12_RESOURCE_DESC bufDesc = CD3DX12_RESOURCE_DESC::Buffer(static_cast<UINT64>(kCbSlotStride) * kCbRingSlots);
			HRESULT hr = a_device->CreateCommittedResource(
				&uploadHeap,
				D3D12_HEAP_FLAG_NONE,
				&bufDesc,
				D3D12_RESOURCE_STATE_GENERIC_READ,
				nullptr,
				IID_PPV_ARGS(cbUploadRing.put()));
			if (FAILED(hr) || !cbUploadRing) {
				ReleasePipeline(false);
				return false;
			}
			cbUploadRing->SetName(L"UniversalDenoiser::DX12CbUploadRing");

			const D3D12_RANGE emptyRead{ 0u, 0u };
			void* mappedPtr = nullptr;
			hr = cbUploadRing->Map(0u, &emptyRead, &mappedPtr);
			if (FAILED(hr) || !mappedPtr) {
				cbUploadRing = nullptr;
				ReleasePipeline(false);
				return false;
			}
			cbMapped = static_cast<uint8_t*>(mappedPtr);
			cbRingIndex = 0u;
		}

		pipelineReady = true;
		logger::info("[UniversalDenoiser] DX12 SM 6.6 wave-optimized SVGF++ pipeline ready (temporal={}, atrous={})",
			temporalBlob.fromDiskCache ? "disk" : "compiled",
			atrousBlob.fromDiskCache ? "disk" : "compiled");
		return true;
	}

	bool EnsureDummyTextures(ID3D11DeviceContext* a_ctx11, ID3D12Device* a_dev12)
	{
		if (!dummyZero1x1.IsValid()) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = 1u;
			desc.Height = 1u;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			desc.SampleDesc = { 1u, 0u };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (!dummyZero1x1.Create(desc, "UniversalDenoiser::DX12DummyZero1x1")) {
				return false;
			}
			constexpr float kZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			a_ctx11->ClearUnorderedAccessViewFloat(dummyZero1x1.GetUAV(), kZero);
		}

		if (!dummyUavFloat4.IsValid() &&
			!dummyUavFloat4.Create(a_dev12, 1u, 1u, DXGI_FORMAT_R16G16B16A16_FLOAT, L"UniversalDenoiser::DX12DummyUavF4")) {
			return false;
		}
		if (!dummyUavFloat2.IsValid() &&
			!dummyUavFloat2.Create(a_dev12, 1u, 1u, DXGI_FORMAT_R16G16_FLOAT, L"UniversalDenoiser::DX12DummyUavF2")) {
			return false;
		}
		if (!dummyUavFloat1.IsValid() &&
			!dummyUavFloat1.Create(a_dev12, 1u, 1u, DXGI_FORMAT_R16_FLOAT, L"UniversalDenoiser::DX12DummyUavF1")) {
			return false;
		}

		return true;
	}

	bool EnsureInternalTextures(ID3D12Device* a_dev12, uint32_t a_width, uint32_t a_height, bool& a_outResized)
	{
		a_outResized = false;
		if (width == a_width && height == a_height && histDiffuseYSh[0].IsValid() && atrousVariance[0].IsValid()) {
			return true;
		}

		ReleaseWorkingTextures(true);
		a_outResized = true;

		for (uint32_t i = 0u; i < 2u; ++i) {
			const auto idx = std::to_wstring(i);
			if (!histDiffuseYSh[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, (L"UniversalDenoiser::DX12HistDiffY[" + idx + L"]").c_str()) ||
				!histDiffuseCoCg[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16_FLOAT, (L"UniversalDenoiser::DX12HistCoCg[" + idx + L"]").c_str()) ||
				!histAO[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16_FLOAT, (L"UniversalDenoiser::DX12HistAO[" + idx + L"]").c_str()) ||
				!histSpecular[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, (L"UniversalDenoiser::DX12HistSpec[" + idx + L"]").c_str()) ||
				!histMoments[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R32G32B32A32_FLOAT, (L"UniversalDenoiser::DX12HistMoments[" + idx + L"]").c_str()) ||
				!histGeo[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R32G32B32A32_FLOAT, (L"UniversalDenoiser::DX12HistGeo[" + idx + L"]").c_str()) ||
				!atrousDiffuseYSh[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, (L"UniversalDenoiser::DX12AtrousDiffY[" + idx + L"]").c_str()) ||
				!atrousDiffuseCoCg[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16_FLOAT, (L"UniversalDenoiser::DX12AtrousCoCg[" + idx + L"]").c_str()) ||
				!atrousAO[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16_FLOAT, (L"UniversalDenoiser::DX12AtrousAO[" + idx + L"]").c_str()) ||
				!atrousSpecular[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16B16A16_FLOAT, (L"UniversalDenoiser::DX12AtrousSpec[" + idx + L"]").c_str()) ||
				!atrousVariance[i].Create(a_dev12, a_width, a_height, DXGI_FORMAT_R16G16_FLOAT, (L"UniversalDenoiser::DX12AtrousVariance[" + idx + L"]").c_str())) {
				ReleaseWorkingTextures(false);
				logger::error("[UniversalDenoiser] Failed to allocate DX12 internal textures ({}x{})", a_width, a_height);
				return false;
			}
		}

		width = a_width;
		height = a_height;
		historyIndex = 0u;
		return true;
	}

	bool EnsureSharedTexture(
		DX12SharedTexture& a_tex,
		TextureKey& a_cachedKey,
		uint32_t a_width,
		uint32_t a_height,
		DXGI_FORMAT a_format,
		UINT a_bindFlags,
		const char* a_name)
	{
		const TextureKey wanted{ a_width, a_height, a_format };
		if (a_tex.IsValid() && a_cachedKey == wanted) {
			return true;
		}
		if (a_tex.IsValid()) {
			DrainDX12Gpu();
		}

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1u;
		desc.ArraySize = 1u;
		desc.Format = a_format;
		desc.SampleDesc = { 1u, 0u };
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = a_bindFlags;
		if (!a_tex.Create(desc, a_name)) {
			return false;
		}
		a_cachedKey = wanted;
		return true;
	}

	D3D12_GPU_VIRTUAL_ADDRESS UploadCB(const UniversalDenoiserCB& a_data)
	{
		const uint32_t slot = cbRingIndex;
		cbRingIndex = (cbRingIndex + 1u) % kCbRingSlots;
		const uint64_t offset = static_cast<uint64_t>(slot) * kCbSlotStride;
		std::memcpy(cbMapped + offset, &a_data, sizeof(UniversalDenoiserCB));
		return cbUploadRing->GetGPUVirtualAddress() + offset;
	}

	void WriteSrv2D(ID3D12Device* a_dev12, uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_format) const
	{
		const CD3DX12_CPU_DESCRIPTOR_HANDLE handle(descriptorHeap->GetCPUDescriptorHandleForHeapStart(), static_cast<INT>(a_slot), descriptorStride);
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MostDetailedMip = 0u;
		srvDesc.Texture2D.MipLevels = 1u;
		srvDesc.Texture2D.PlaneSlice = 0u;
		srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
		a_dev12->CreateShaderResourceView(a_res, &srvDesc, handle);
	}

	void WriteUav2D(ID3D12Device* a_dev12, uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_format) const
	{
		const CD3DX12_CPU_DESCRIPTOR_HANDLE handle(descriptorHeap->GetCPUDescriptorHandleForHeapStart(), static_cast<INT>(a_slot), descriptorStride);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = a_format;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uavDesc.Texture2D.MipSlice = 0u;
		uavDesc.Texture2D.PlaneSlice = 0u;
		a_dev12->CreateUnorderedAccessView(a_res, nullptr, &uavDesc, handle);
	}
};

UniversalDenoiser* UniversalDenoiser::GetSingleton()
{
	static UniversalDenoiser instance;
	return &instance;
}

UniversalDenoiser* UniversalDenoiser::GetReflections()
{
	static UniversalDenoiser instance;
	return &instance;
}

UniversalDenoiser::~UniversalDenoiser()
{
	if (globals::game::quitGame.load(std::memory_order_relaxed)) {
		return;
	}
	Shutdown();
}

bool UniversalDenoiser::Initialize(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
{
	std::scoped_lock lock(stateMutex);

	ID3D11Device* targetDevice = a_device ? a_device : globals::d3d::device;
	ID3D11DeviceContext* targetContext = a_context ? a_context : globals::d3d::context;
	if (!targetDevice || !targetContext) {
		logger::warn("[UniversalDenoiser] Initialize skipped: null D3D11 device or context");
		return false;
	}

	if (initialized && d3d11Device.get() == targetDevice && d3d11Context.get() == targetContext) {
		RefreshBackendAvailabilityLocked();
		return availability.dx12SM66 || availability.dx11SM50;
	}

	// Clean up prior device resources if re-initializing on a different device.
	if (dx12) {
		dx12->Reset(true);
	}
	if (dx11) {
		dx11->Reset();
	}

	d3d11Device.copy_from(targetDevice);
	d3d11Context.copy_from(targetContext);
	adapterVendorId = QueryAdapterVendorId(d3d11Device.get());

	if (!vendorProbes) {
		vendorProbes = std::make_unique<VendorProbes>();
	}
	if (!dx11) {
		dx11 = std::make_unique<DX11Resources>();
	}
	if (!dx12) {
		dx12 = std::make_unique<DX12Resources>();
	}

	// Ensure shared DX12Bridge is initialized when supported on this GPU.
	if (auto* bridge = DX12Bridge::GetSingleton(); bridge && !bridge->IsReady()) {
		bridge->InitializeFromD3D11(d3d11Device.get(), d3d11Context.get());
	}

	ProbeVendorLibraries();
	RefreshBackendAvailabilityLocked();

	lastDenoisedFrame = UINT32_MAX;
	lastExecutedTier = DenoiserTier::Auto;
	activeTier = availability.dx12SM66 ? DenoiserTier::DX12SM66SVGF : DenoiserTier::DX11SM50SVGF;
	initialized = true;

	logger::info(
		"[UniversalDenoiser] Initialized (Vendor=0x{:04X}) | DLSS_RR={} | FFX_Denoiser={} | DX12_SM66={} | NRD={} | DX11_SM50={}",
		adapterVendorId,
		availability.dlssRR,
		availability.ffxDenoiser,
		availability.dx12SM66,
		availability.nrd,
		availability.dx11SM50);

	return availability.dx12SM66 || availability.dx11SM50;
}

void UniversalDenoiser::Shutdown()
{
	std::scoped_lock lock(stateMutex);

	if (dx12) {
		dx12->Reset(true);
		dx12.reset();
	}
	if (dx11) {
		dx11->Reset();
		dx11.reset();
	}
	if (vendorProbes) {
		vendorProbes->Reset();
		vendorProbes.reset();
	}

	d3d11Context = nullptr;
	d3d11Device = nullptr;
	adapterVendorId = 0u;
	lastDenoisedFrame = UINT32_MAX;
	lastExecutedTier = DenoiserTier::Auto;
	activeTier = DenoiserTier::DX11SM50SVGF;
	availability = {};
	loggedDlssFallback = false;
	loggedNrdFallback = false;
	initialized = false;
}

void UniversalDenoiser::ClearShaderCache()
{
	std::scoped_lock lock(stateMutex);

	queuedResetHistory.store(true, std::memory_order_relaxed);
	Util::ClearShaderCompileFailures();

	if (dx11) {
		dx11->ReleaseShaders();
	}
	if (dx12) {
		dx12->ReleasePipeline(true);
	}
	if (auto* cache = DX12ShaderCache::GetSingleton()) {
		cache->InvalidateFile("Common/UniversalDenoiser/DX12/DenoiserTemporal_SM66.cs.hlsl");
		cache->InvalidateFile("Common/UniversalDenoiser/DX12/DenoiserAtrous_SM66.cs.hlsl");
	}
	RefreshBackendAvailabilityLocked();
}

void UniversalDenoiser::ProbeVendorLibraries()
{
	if (!vendorProbes || vendorProbes->probed) {
		return;
	}
	vendorProbes->probed = true;

	// Tier 1: NVIDIA RTX Streamline DLSS Ray Reconstruction probe (zero static linkage; never load on non-NVIDIA).
	const bool isNvidia = (adapterVendorId == kVendorIdNvidia);
	VendorProbes::ProbeLibrary(
		vendorProbes->dlssRR,
		L"sl.dlss_d.dll",
		L"Data\\Shaders\\Upscaling\\Streamline",
		isNvidia,
		{ "slGetPluginJSONConfig", "slOnPluginLoad", "slGetPluginFunction" });
	if (!isNvidia) {
		vendorProbes->dlssRR.available = false;
	}

	// Tier 2: AMD FidelityFX Denoiser / FSR Ray Regeneration optional DLL probe.
	VendorProbes::ProbeLibrary(
		vendorProbes->ffxDenoiser,
		L"amd_fidelityfx_denoiser_dx12.dll",
		L"Data\\Shaders\\Upscaling\\FidelityFX",
		true,
		{ "ffxCreateContext", "ffxDispatch", "ffxQuery", "ffxDenoiserContextCreate" });

	// Tier 3: Optional NVIDIA Real-Time Denoisers (NRD) dynamic DLL probe.
	VendorProbes::ProbeLibrary(
		vendorProbes->nrd,
		L"NRD.dll",
		L"Data\\SKSE\\Plugins\\CommunityShaders",
		true,
		{ "nrdGetLibraryDesc", "nrdCreateInstance", "nrdDestroyInstance", "GetLibraryDesc" });
}

void UniversalDenoiser::RefreshBackendAvailabilityLocked()
{
	availability.dlssRR = vendorProbes && vendorProbes->dlssRR.available;
	availability.ffxDenoiser = vendorProbes && vendorProbes->ffxDenoiser.available;
	availability.nrd = vendorProbes && vendorProbes->nrd.available;

	auto* bridge = DX12Bridge::GetSingleton();
	auto* dxcCache = DX12ShaderCache::GetSingleton();
	const bool dx12BridgeOk = bridge && bridge->IsReady() && bridge->GetCapabilities().sm66;
	const bool dxcOk = dxcCache && (dxcCache->HasDXC() || dxcCache->EnsureInitialized());
	const bool dx12NotFailed = !dx12 || (!dx12->interopFailed && (!dx12->pipelineAttempted || dx12->pipelineReady));

	availability.dx12SM66 = dx12BridgeOk && dxcOk && dx12NotFailed;
	availability.dx11SM50 = (d3d11Device != nullptr) && (!dx11 || (!dx11->shadersAttempted || (dx11->temporalCS && dx11->atrousCS)));
}

DenoiserTier UniversalDenoiser::ResolvePreferredTierLocked(DenoiserTier a_requestedTier)
{
	RefreshBackendAvailabilityLocked();

	const auto bestBuiltIn = [&]() -> DenoiserTier {
		if (availability.dx12SM66) {
			return DenoiserTier::DX12SM66SVGF;
		}
		return DenoiserTier::DX11SM50SVGF;
	};

	switch (a_requestedTier) {
	case DenoiserTier::DLSSRayReconstruction:
		if (!loggedDlssFallback) {
			loggedDlssFallback = true;
			if (availability.dlssRR) {
				logger::info("[UniversalDenoiser] sl.dlss_d.dll detected; split L1-SH/AO/Specular GI pass routes through built-in SVGF++ tier");
			} else {
				logger::info("[UniversalDenoiser] DLSS Ray Reconstruction unavailable on this system; falling back to built-in SVGF++");
			}
		}
		return bestBuiltIn();

	case DenoiserTier::OptionalNRD:
		if (!loggedNrdFallback) {
			loggedNrdFallback = true;
			if (availability.nrd) {
				logger::info("[UniversalDenoiser] NRD.dll detected; split L1-SH/AO/Specular GI pass routes through built-in SVGF++ tier");
			} else {
				logger::info("[UniversalDenoiser] Optional NRD.dll not installed; falling back to built-in SVGF++");
			}
		}
		return bestBuiltIn();

	case DenoiserTier::DX12SM66SVGF:
		return availability.dx12SM66 ? DenoiserTier::DX12SM66SVGF : DenoiserTier::DX11SM50SVGF;

	case DenoiserTier::DX11SM50SVGF:
		return DenoiserTier::DX11SM50SVGF;

	case DenoiserTier::Auto:
	default:
		return bestBuiltIn();
	}
}

bool UniversalDenoiser::CopyDepthToR32FDX11Locked(
	ID3D11ShaderResourceView* a_srcDepthSRV,
	ID3D11UnorderedAccessView* a_dstDepthUAV,
	const UniversalDenoiserCB& a_cbData)
{
	if (!d3d11Context || !dx11 || !a_srcDepthSRV || !a_dstDepthUAV) {
		return false;
	}
	if (!dx11->EnsureStaticBuffers(d3d11Device.get(), d3d11Context.get()) || !dx11->EnsureCopyDepthShader()) {
		return false;
	}

	ScopedD3D11ComputeState stateGuard(d3d11Context.get());
	if (!dx11->UploadCB(d3d11Context.get(), a_cbData)) {
		return false;
	}

	std::array<ID3D11ShaderResourceView*, 13> nullSRVs{};
	std::array<ID3D11UnorderedAccessView*, 7> nullUAVs{};
	d3d11Context->CSSetShaderResources(0u, static_cast<UINT>(nullSRVs.size()), nullSRVs.data());
	d3d11Context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(nullUAVs.size()), nullUAVs.data(), nullptr);

	ID3D11Buffer* cbPtr = dx11->constantBuffer.get();
	d3d11Context->CSSetConstantBuffers(0u, 1u, &cbPtr);
	d3d11Context->CSSetShaderResources(4u, 1u, &a_srcDepthSRV);
	d3d11Context->CSSetUnorderedAccessViews(0u, 1u, &a_dstDepthUAV, nullptr);
	d3d11Context->CSSetShader(dx11->copyDepthCS.get(), nullptr, 0u);

	const uint32_t gx = (a_cbData.Width + 7u) / 8u;
	const uint32_t gy = (a_cbData.Height + 7u) / 8u;
	d3d11Context->Dispatch(gx, gy, 1u);
	return true;
}

bool UniversalDenoiser::ExecuteDX12SM66Locked(const DenoiserInputDesc& a_desc, const UniversalDenoiserCB& a_baseCB)
{
	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady() || !bridge->GetCapabilities().sm66 || !dx12 || dx12->interopFailed) {
		return false;
	}

	ID3D12Device* dev12 = bridge->GetDevice();
	if (!dev12 || !d3d11Context) {
		return false;
	}

	if (!dx12->EnsurePipeline(dev12)) {
		return false;
	}
	if (!dx12->EnsureDummyTextures(d3d11Context.get(), dev12)) {
		dx12->interopFailed = true;
		return false;
	}

	bool resized = false;
	if (!dx12->EnsureInternalTextures(dev12, a_desc.width, a_desc.height, resized)) {
		dx12->interopFailed = true;
		return false;
	}

	const bool hasDiffY = (a_baseCB.ChannelFlags & kFlagDiffuseYSh) != 0u;
	const bool hasDiffCoCg = (a_baseCB.ChannelFlags & kFlagDiffuseCoCg) != 0u;
	const bool hasAO = (a_baseCB.ChannelFlags & kFlagAO) != 0u;
	const bool hasSpec = (a_baseCB.ChannelFlags & kFlagSpecular) != 0u;
	const bool hasMV = (a_baseCB.ChannelFlags & kFlagHasMotionVectors) != 0u;

	winrt::com_ptr<ID3D11Texture2D> srcDiffYTex, srcDiffCoCgTex, srcAOTex, srcSpecTex, srcDepthTex, srcNormalTex, srcMVTex;
	D3D11_TEXTURE2D_DESC srcDiffYDesc{}, srcDiffCoCgDesc{}, srcAODesc{}, srcSpecDesc{}, srcDepthDesc{}, srcNormalDesc{}, srcMVDesc{};
	DXGI_FORMAT srcDiffYFmt = DXGI_FORMAT_UNKNOWN, srcDiffCoCgFmt = DXGI_FORMAT_UNKNOWN, srcAOFmt = DXGI_FORMAT_UNKNOWN,
				srcSpecFmt = DXGI_FORMAT_UNKNOWN, srcDepthFmt = DXGI_FORMAT_UNKNOWN, srcNormalFmt = DXGI_FORMAT_UNKNOWN,
				srcMVFmt = DXGI_FORMAT_UNKNOWN;

	if (!ExtractTexture2DFromSRV(a_desc.depthSRV, srcDepthTex, srcDepthDesc, srcDepthFmt) ||
		!ExtractTexture2DFromSRV(a_desc.normalRoughnessSRV, srcNormalTex, srcNormalDesc, srcNormalFmt)) {
		return false;
	}

	if ((hasDiffY && !ExtractTexture2DFromSRV(a_desc.noisyDiffuseYSh, srcDiffYTex, srcDiffYDesc, srcDiffYFmt)) ||
		(hasDiffCoCg && !ExtractTexture2DFromSRV(a_desc.noisyDiffuseCoCg, srcDiffCoCgTex, srcDiffCoCgDesc, srcDiffCoCgFmt)) ||
		(hasAO && !ExtractTexture2DFromSRV(a_desc.noisyAO, srcAOTex, srcAODesc, srcAOFmt)) ||
		(hasSpec && !ExtractTexture2DFromSRV(a_desc.noisySpecular, srcSpecTex, srcSpecDesc, srcSpecFmt)) ||
		(hasMV && !ExtractTexture2DFromSRV(a_desc.motionVectorSRV, srcMVTex, srcMVDesc, srcMVFmt))) {
		return false;
	}

	winrt::com_ptr<ID3D11Texture2D> dstDiffYTex, dstDiffCoCgTex, dstAOTex, dstSpecTex;
	D3D11_TEXTURE2D_DESC dstDiffYDesc{}, dstDiffCoCgDesc{}, dstAODesc{}, dstSpecDesc{};
	DXGI_FORMAT dstDiffYFmt = DXGI_FORMAT_UNKNOWN, dstDiffCoCgFmt = DXGI_FORMAT_UNKNOWN, dstAOFmt = DXGI_FORMAT_UNKNOWN,
				dstSpecFmt = DXGI_FORMAT_UNKNOWN;

	if ((hasDiffY && !ExtractTexture2DFromUAV(a_desc.outDiffuseYShUAV, dstDiffYTex, dstDiffYDesc, dstDiffYFmt)) ||
		(hasDiffCoCg && !ExtractTexture2DFromUAV(a_desc.outDiffuseCoCgUAV, dstDiffCoCgTex, dstDiffCoCgDesc, dstDiffCoCgFmt)) ||
		(hasAO && !ExtractTexture2DFromUAV(a_desc.outAOUAV, dstAOTex, dstAODesc, dstAOFmt)) ||
		(hasSpec && !ExtractTexture2DFromUAV(a_desc.outSpecularUAV, dstSpecTex, dstSpecDesc, dstSpecFmt))) {
		return false;
	}

	// Ensure shared input & output interop textures (always plain single-plane R32_FLOAT for depth).
	if (!dx12->EnsureSharedTexture(dx12->inDepth, dx12->inDepthKey, a_desc.width, a_desc.height, DXGI_FORMAT_R32_FLOAT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "UniversalDenoiser::DX12InDepthR32F") ||
		!dx12->EnsureSharedTexture(dx12->inNormalRoughness, dx12->inNormalKey, a_desc.width, a_desc.height, srcNormalFmt,
			D3D11_BIND_SHADER_RESOURCE, "UniversalDenoiser::DX12InNormalRoughness")) {
		dx12->interopFailed = true;
		return false;
	}

	if ((hasDiffY && (!dx12->EnsureSharedTexture(dx12->inDiffuseYSh, dx12->inDiffuseYKey, a_desc.width, a_desc.height, srcDiffYFmt, D3D11_BIND_SHADER_RESOURCE, "UniversalDenoiser::DX12InDiffuseYSh") ||
						 !dx12->EnsureSharedTexture(dx12->outDiffuseYSh, dx12->outDiffuseYKey, a_desc.width, a_desc.height, dstDiffYFmt, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "UniversalDenoiser::DX12OutDiffuseYSh"))) ||
		(hasDiffCoCg && (!dx12->EnsureSharedTexture(dx12->inDiffuseCoCg, dx12->inDiffuseCoCgKey, a_desc.width, a_desc.height, srcDiffCoCgFmt, D3D11_BIND_SHADER_RESOURCE, "UniversalDenoiser::DX12InDiffuseCoCg") ||
							!dx12->EnsureSharedTexture(dx12->outDiffuseCoCg, dx12->outDiffuseCoCgKey, a_desc.width, a_desc.height, dstDiffCoCgFmt, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "UniversalDenoiser::DX12OutDiffuseCoCg"))) ||
		(hasAO && (!dx12->EnsureSharedTexture(dx12->inAO, dx12->inAOKey, a_desc.width, a_desc.height, srcAOFmt, D3D11_BIND_SHADER_RESOURCE, "UniversalDenoiser::DX12InAO") ||
					  !dx12->EnsureSharedTexture(dx12->outAO, dx12->outAOKey, a_desc.width, a_desc.height, dstAOFmt, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "UniversalDenoiser::DX12OutAO"))) ||
		(hasSpec && (!dx12->EnsureSharedTexture(dx12->inSpecular, dx12->inSpecKey, a_desc.width, a_desc.height, srcSpecFmt, D3D11_BIND_SHADER_RESOURCE, "UniversalDenoiser::DX12InSpecular") ||
						!dx12->EnsureSharedTexture(dx12->outSpecular, dx12->outSpecKey, a_desc.width, a_desc.height, dstSpecFmt, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "UniversalDenoiser::DX12OutSpecular"))) ||
		(hasMV && !dx12->EnsureSharedTexture(dx12->inMotionVectors, dx12->inMVKey, a_desc.width, a_desc.height, srcMVFmt, D3D11_BIND_SHADER_RESOURCE, "UniversalDenoiser::DX12InMotionVectors"))) {
		dx12->interopFailed = true;
		return false;
	}

	// Copy D3D11 inputs into shared interop textures before D3D11->D3D12 fence handoff.
	const bool directDepthCopy =
		(srcDepthDesc.Format == DXGI_FORMAT_R32_FLOAT) &&
		((srcDepthDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0u) &&
		(srcDepthDesc.Width == a_desc.width) &&
		(srcDepthDesc.Height == a_desc.height) &&
		(srcDepthDesc.MipLevels == 1u);

	if (directDepthCopy) {
		d3d11Context->CopyResource(dx12->inDepth.GetResource11(), srcDepthTex.get());
	} else if (!CopyDepthToR32FDX11Locked(a_desc.depthSRV, dx12->inDepth.GetUAV(), a_baseCB)) {
		return false;
	}

	CopyTextureSubrectD3D11(d3d11Context.get(), dx12->inNormalRoughness.GetResource11(), dx12->inNormalRoughness.GetDesc(), srcNormalTex.get(), srcNormalDesc, a_desc.width, a_desc.height);
	if (hasDiffY) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dx12->inDiffuseYSh.GetResource11(), dx12->inDiffuseYSh.GetDesc(), srcDiffYTex.get(), srcDiffYDesc, a_desc.width, a_desc.height);
	}
	if (hasDiffCoCg) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dx12->inDiffuseCoCg.GetResource11(), dx12->inDiffuseCoCg.GetDesc(), srcDiffCoCgTex.get(), srcDiffCoCgDesc, a_desc.width, a_desc.height);
	}
	if (hasAO) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dx12->inAO.GetResource11(), dx12->inAO.GetDesc(), srcAOTex.get(), srcAODesc, a_desc.width, a_desc.height);
	}
	if (hasSpec) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dx12->inSpecular.GetResource11(), dx12->inSpecular.GetDesc(), srcSpecTex.get(), srcSpecDesc, a_desc.width, a_desc.height);
	}
	if (hasMV) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dx12->inMotionVectors.GetResource11(), dx12->inMotionVectors.GetDesc(), srcMVTex.get(), srcMVDesc, a_desc.width, a_desc.height);
	}

	const uint32_t prevIdx = dx12->historyIndex;
	const uint32_t currIdx = prevIdx ^ 1u;

	UniversalDenoiserCB temporalCB = a_baseCB;
	if (resized || lastExecutedTier != DenoiserTier::DX12SM66SVGF) {
		temporalCB.ResetHistory = 1u;
	}
	temporalCB.StepSize = 0u;
	temporalCB.IterationIndex = 0u;
	temporalCB.WriteFinalOutput = 0u;

	const uint32_t frameDescriptorBase = dx12->frameRingIndex * DX12Resources::kDescriptorsPerFrame;
	dx12->frameRingIndex = (dx12->frameRingIndex + 1u) % DX12Resources::kDescriptorRingFrames;

	// Populate Temporal pass descriptors (13 SRVs + 7 UAVs).
	uint32_t cursor = frameDescriptorBase;
	const uint32_t temporalSrvStart = cursor;
	dx12->WriteSrv2D(dev12, cursor++, hasDiffY ? dx12->inDiffuseYSh.GetResource12() : dx12->dummyZero1x1.GetResource12(), hasDiffY ? dx12->inDiffuseYKey.format : DXGI_FORMAT_R16G16B16A16_FLOAT);
	dx12->WriteSrv2D(dev12, cursor++, hasDiffCoCg ? dx12->inDiffuseCoCg.GetResource12() : dx12->dummyZero1x1.GetResource12(), hasDiffCoCg ? dx12->inDiffuseCoCgKey.format : DXGI_FORMAT_R16G16B16A16_FLOAT);
	dx12->WriteSrv2D(dev12, cursor++, hasAO ? dx12->inAO.GetResource12() : dx12->dummyZero1x1.GetResource12(), hasAO ? dx12->inAOKey.format : DXGI_FORMAT_R16G16B16A16_FLOAT);
	dx12->WriteSrv2D(dev12, cursor++, hasSpec ? dx12->inSpecular.GetResource12() : dx12->dummyZero1x1.GetResource12(), hasSpec ? dx12->inSpecKey.format : DXGI_FORMAT_R16G16B16A16_FLOAT);
	dx12->WriteSrv2D(dev12, cursor++, dx12->inDepth.GetResource12(), DXGI_FORMAT_R32_FLOAT);
	dx12->WriteSrv2D(dev12, cursor++, dx12->inNormalRoughness.GetResource12(), dx12->inNormalKey.format);
	dx12->WriteSrv2D(dev12, cursor++, hasMV ? dx12->inMotionVectors.GetResource12() : dx12->dummyZero1x1.GetResource12(), hasMV ? dx12->inMVKey.format : DXGI_FORMAT_R16G16B16A16_FLOAT);
	dx12->WriteSrv2D(dev12, cursor++, dx12->histDiffuseYSh[prevIdx].resource.get(), dx12->histDiffuseYSh[prevIdx].format);
	dx12->WriteSrv2D(dev12, cursor++, dx12->histDiffuseCoCg[prevIdx].resource.get(), dx12->histDiffuseCoCg[prevIdx].format);
	dx12->WriteSrv2D(dev12, cursor++, dx12->histAO[prevIdx].resource.get(), dx12->histAO[prevIdx].format);
	dx12->WriteSrv2D(dev12, cursor++, dx12->histSpecular[prevIdx].resource.get(), dx12->histSpecular[prevIdx].format);
	dx12->WriteSrv2D(dev12, cursor++, dx12->histMoments[prevIdx].resource.get(), dx12->histMoments[prevIdx].format);
	dx12->WriteSrv2D(dev12, cursor++, dx12->histGeo[prevIdx].resource.get(), dx12->histGeo[prevIdx].format);

	const uint32_t temporalUavStart = cursor;
	dx12->WriteUav2D(dev12, cursor++, dx12->histDiffuseYSh[currIdx].resource.get(), dx12->histDiffuseYSh[currIdx].format);
	dx12->WriteUav2D(dev12, cursor++, dx12->histDiffuseCoCg[currIdx].resource.get(), dx12->histDiffuseCoCg[currIdx].format);
	dx12->WriteUav2D(dev12, cursor++, dx12->histAO[currIdx].resource.get(), dx12->histAO[currIdx].format);
	dx12->WriteUav2D(dev12, cursor++, dx12->histSpecular[currIdx].resource.get(), dx12->histSpecular[currIdx].format);
	dx12->WriteUav2D(dev12, cursor++, dx12->histMoments[currIdx].resource.get(), dx12->histMoments[currIdx].format);
	dx12->WriteUav2D(dev12, cursor++, dx12->atrousVariance[0].resource.get(), dx12->atrousVariance[0].format);
	dx12->WriteUav2D(dev12, cursor++, dx12->histGeo[currIdx].resource.get(), dx12->histGeo[currIdx].format);

	const uint32_t requestedIters = std::min(a_baseCB.IterationCount, kMaxAtrousIterations);
	const uint32_t atrousPassCount = std::max(1u, requestedIters);

	struct AtrousPassDesc
	{
		D3D12_GPU_VIRTUAL_ADDRESS cbAddr = 0u;
		uint32_t srvStart = 0u;
		uint32_t uavStart = 0u;
		uint32_t srcIdx = 0u;
		uint32_t dstIdx = 0u;
		bool isFirst = false;
		bool isLast = false;
	};
	std::array<AtrousPassDesc, DX12Resources::kMaxAtrousDispatches> atrousPasses{};

	const D3D12_GPU_VIRTUAL_ADDRESS temporalCbAddr = dx12->UploadCB(temporalCB);

	for (uint32_t iter = 0u; iter < atrousPassCount; ++iter) {
		auto& pass = atrousPasses[iter];
		pass.isFirst = (iter == 0u);
		pass.isLast = (iter + 1u == atrousPassCount);
		pass.srcIdx = iter & 1u;
		pass.dstIdx = pass.srcIdx ^ 1u;

		UniversalDenoiserCB iterCB = temporalCB;
		iterCB.IterationIndex = iter;
		iterCB.StepSize = (requestedIters == 0u) ? 0u : (1u << iter);
		iterCB.WriteFinalOutput = pass.isLast ? 1u : 0u;
		pass.cbAddr = dx12->UploadCB(iterCB);

		auto& srcY = pass.isFirst ? dx12->histDiffuseYSh[currIdx] : dx12->atrousDiffuseYSh[pass.srcIdx];
		auto& srcCoCg = pass.isFirst ? dx12->histDiffuseCoCg[currIdx] : dx12->atrousDiffuseCoCg[pass.srcIdx];
		auto& srcAO = pass.isFirst ? dx12->histAO[currIdx] : dx12->atrousAO[pass.srcIdx];
		auto& srcSpec = pass.isFirst ? dx12->histSpecular[currIdx] : dx12->atrousSpecular[pass.srcIdx];

		pass.srvStart = cursor;
		dx12->WriteSrv2D(dev12, cursor++, srcY.resource.get(), srcY.format);
		dx12->WriteSrv2D(dev12, cursor++, srcCoCg.resource.get(), srcCoCg.format);
		dx12->WriteSrv2D(dev12, cursor++, srcAO.resource.get(), srcAO.format);
		dx12->WriteSrv2D(dev12, cursor++, srcSpec.resource.get(), srcSpec.format);
		dx12->WriteSrv2D(dev12, cursor++, dx12->histGeo[currIdx].resource.get(), dx12->histGeo[currIdx].format);
		dx12->WriteSrv2D(dev12, cursor++, dx12->atrousVariance[pass.srcIdx].resource.get(), dx12->atrousVariance[pass.srcIdx].format);

		pass.uavStart = cursor;
		if (pass.isLast) {
			dx12->WriteUav2D(dev12, cursor++, hasDiffY ? dx12->outDiffuseYSh.GetResource12() : dx12->dummyUavFloat4.resource.get(), hasDiffY ? dx12->outDiffuseYKey.format : dx12->dummyUavFloat4.format);
			dx12->WriteUav2D(dev12, cursor++, hasDiffCoCg ? dx12->outDiffuseCoCg.GetResource12() : dx12->dummyUavFloat2.resource.get(), hasDiffCoCg ? dx12->outDiffuseCoCgKey.format : dx12->dummyUavFloat2.format);
			dx12->WriteUav2D(dev12, cursor++, hasAO ? dx12->outAO.GetResource12() : dx12->dummyUavFloat1.resource.get(), hasAO ? dx12->outAOKey.format : dx12->dummyUavFloat1.format);
			dx12->WriteUav2D(dev12, cursor++, hasSpec ? dx12->outSpecular.GetResource12() : dx12->dummyUavFloat4.resource.get(), hasSpec ? dx12->outSpecKey.format : dx12->dummyUavFloat4.format);
		} else {
			dx12->WriteUav2D(dev12, cursor++, dx12->atrousDiffuseYSh[pass.dstIdx].resource.get(), dx12->atrousDiffuseYSh[pass.dstIdx].format);
			dx12->WriteUav2D(dev12, cursor++, dx12->atrousDiffuseCoCg[pass.dstIdx].resource.get(), dx12->atrousDiffuseCoCg[pass.dstIdx].format);
			dx12->WriteUav2D(dev12, cursor++, dx12->atrousAO[pass.dstIdx].resource.get(), dx12->atrousAO[pass.dstIdx].format);
			dx12->WriteUav2D(dev12, cursor++, dx12->atrousSpecular[pass.dstIdx].resource.get(), dx12->atrousSpecular[pass.dstIdx].format);
		}
		dx12->WriteUav2D(dev12, cursor++, dx12->atrousVariance[pass.dstIdx].resource.get(), dx12->atrousVariance[pass.dstIdx].format);
	}

	const uint32_t dispatchX = (a_desc.width + 7u) / 8u;
	const uint32_t dispatchY = (a_desc.height + 7u) / 8u;

	// Record Temporal + all À-trous wavelet passes inside a single DX12 command list submission
	// (one D3D11->DX12 wait in, one DX12->D3D11 signal out).
	const bool ok = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = dx12->descriptorHeap->GetGPUDescriptorHandleForHeapStart();
			ID3D12DescriptorHeap* heaps[] = { dx12->descriptorHeap.get() };
			a_cmdList->SetDescriptorHeaps(1u, heaps);

			// Transition shared inputs & previous history to NON_PIXEL_SHADER_RESOURCE.
			dx12->inDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->inNormalRoughness.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->dummyZero1x1.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasDiffY) {
				dx12->inDiffuseYSh.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			if (hasDiffCoCg) {
				dx12->inDiffuseCoCg.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			if (hasAO) {
				dx12->inAO.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			if (hasSpec) {
				dx12->inSpecular.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			if (hasMV) {
				dx12->inMotionVectors.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}

			dx12->histDiffuseYSh[prevIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->histDiffuseCoCg[prevIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->histAO[prevIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->histSpecular[prevIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->histMoments[prevIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->histGeo[prevIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

			// Transition Temporal UAV targets to UNORDERED_ACCESS.
			dx12->histDiffuseYSh[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12->histDiffuseCoCg[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12->histAO[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12->histSpecular[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12->histMoments[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12->atrousVariance[0].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12->histGeo[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			// Pass 1: Temporal Reprojection + Moment Accumulation + Variance Estimation.
			a_cmdList->SetComputeRootSignature(dx12->temporalRootSig.get());
			a_cmdList->SetPipelineState(dx12->temporalPSO.get());
			a_cmdList->SetComputeRootConstantBufferView(0u, temporalCbAddr);
			a_cmdList->SetComputeRootDescriptorTable(1u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(temporalSrvStart), dx12->descriptorStride));
			a_cmdList->SetComputeRootDescriptorTable(2u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(temporalUavStart), dx12->descriptorStride));
			a_cmdList->Dispatch(dispatchX, dispatchY, 1u);

			// Pass 2..N: Multi-pass À-trous Edge-Stopping Wavelet Filter.
			a_cmdList->SetComputeRootSignature(dx12->atrousRootSig.get());
			a_cmdList->SetPipelineState(dx12->atrousPSO.get());

			dx12->histGeo[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

			for (uint32_t iter = 0u; iter < atrousPassCount; ++iter) {
				const auto& pass = atrousPasses[iter];

				if (pass.isFirst) {
					dx12->histDiffuseYSh[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					dx12->histDiffuseCoCg[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					dx12->histAO[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					dx12->histSpecular[currIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				} else {
					dx12->atrousDiffuseYSh[pass.srcIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					dx12->atrousDiffuseCoCg[pass.srcIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					dx12->atrousAO[pass.srcIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					dx12->atrousSpecular[pass.srcIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				}
				dx12->atrousVariance[pass.srcIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

				if (pass.isLast) {
					if (hasDiffY) {
						dx12->outDiffuseYSh.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					} else {
						dx12->dummyUavFloat4.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
					if (hasDiffCoCg) {
						dx12->outDiffuseCoCg.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					} else {
						dx12->dummyUavFloat2.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
					if (hasAO) {
						dx12->outAO.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					} else {
						dx12->dummyUavFloat1.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
					if (hasSpec) {
						dx12->outSpecular.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					} else {
						dx12->dummyUavFloat4.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
				} else {
					dx12->atrousDiffuseYSh[pass.dstIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					dx12->atrousDiffuseCoCg[pass.dstIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					dx12->atrousAO[pass.dstIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					dx12->atrousSpecular[pass.dstIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
				dx12->atrousVariance[pass.dstIdx].Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

				a_cmdList->SetComputeRootConstantBufferView(0u, pass.cbAddr);
				a_cmdList->SetComputeRootDescriptorTable(1u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(pass.srvStart), dx12->descriptorStride));
				a_cmdList->SetComputeRootDescriptorTable(2u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(pass.uavStart), dx12->descriptorStride));
				a_cmdList->Dispatch(dispatchX, dispatchY, 1u);
			}

			// Return all D3D11/D3D12 shared textures to COMMON before handing back to D3D11.
			dx12->inDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12->inNormalRoughness.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12->dummyZero1x1.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasDiffY) {
				dx12->inDiffuseYSh.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12->outDiffuseYSh.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			}
			if (hasDiffCoCg) {
				dx12->inDiffuseCoCg.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12->outDiffuseCoCg.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			}
			if (hasAO) {
				dx12->inAO.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12->outAO.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			}
			if (hasSpec) {
				dx12->inSpecular.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12->outSpecular.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			}
			if (hasMV) {
				dx12->inMotionVectors.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			}
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/false);

	if (!ok) {
		return false;
	}

	// Copy denoised outputs from shared DX12 interop textures into caller's D3D11 output textures.
	if (hasDiffY) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dstDiffYTex.get(), dstDiffYDesc, dx12->outDiffuseYSh.GetResource11(), dx12->outDiffuseYSh.GetDesc(), a_desc.width, a_desc.height);
	}
	if (hasDiffCoCg) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dstDiffCoCgTex.get(), dstDiffCoCgDesc, dx12->outDiffuseCoCg.GetResource11(), dx12->outDiffuseCoCg.GetDesc(), a_desc.width, a_desc.height);
	}
	if (hasAO) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dstAOTex.get(), dstAODesc, dx12->outAO.GetResource11(), dx12->outAO.GetDesc(), a_desc.width, a_desc.height);
	}
	if (hasSpec) {
		CopyTextureSubrectD3D11(d3d11Context.get(), dstSpecTex.get(), dstSpecDesc, dx12->outSpecular.GetResource11(), dx12->outSpecular.GetDesc(), a_desc.width, a_desc.height);
	}

	dx12->historyIndex = currIdx;
	return true;
}

bool UniversalDenoiser::ExecuteDX11SM50Locked(const DenoiserInputDesc& a_desc, const UniversalDenoiserCB& a_baseCB)
{
	if (!d3d11Device || !d3d11Context || !dx11) {
		return false;
	}
	if (!dx11->EnsureStaticBuffers(d3d11Device.get(), d3d11Context.get()) || !dx11->EnsureShaders()) {
		return false;
	}

	bool resized = false;
	if (!dx11->EnsureWorkingTextures(d3d11Device.get(), a_desc.width, a_desc.height, resized)) {
		return false;
	}

	ScopedD3D11ComputeState stateGuard(d3d11Context.get());

	auto unbindAll = [&]() {
		std::array<ID3D11ShaderResourceView*, 13> nullSRVs{};
		std::array<ID3D11UnorderedAccessView*, 7> nullUAVs{};
		d3d11Context->CSSetShaderResources(0u, static_cast<UINT>(nullSRVs.size()), nullSRVs.data());
		d3d11Context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(nullUAVs.size()), nullUAVs.data(), nullptr);
	};

	const bool hasDiffY = (a_baseCB.ChannelFlags & kFlagDiffuseYSh) != 0u;
	const bool hasDiffCoCg = (a_baseCB.ChannelFlags & kFlagDiffuseCoCg) != 0u;
	const bool hasAO = (a_baseCB.ChannelFlags & kFlagAO) != 0u;
	const bool hasSpec = (a_baseCB.ChannelFlags & kFlagSpecular) != 0u;
	const bool hasMV = (a_baseCB.ChannelFlags & kFlagHasMotionVectors) != 0u;

	const uint32_t prevIdx = dx11->historyIndex;
	const uint32_t currIdx = prevIdx ^ 1u;

	UniversalDenoiserCB cb = a_baseCB;
	if (resized || lastExecutedTier != DenoiserTier::DX11SM50SVGF) {
		cb.ResetHistory = 1u;
	}
	cb.StepSize = 0u;
	cb.IterationIndex = 0u;
	cb.WriteFinalOutput = 0u;

	if (!dx11->UploadCB(d3d11Context.get(), cb)) {
		return false;
	}

	const uint32_t dispatchX = (a_desc.width + 7u) / 8u;
	const uint32_t dispatchY = (a_desc.height + 7u) / 8u;

	// Pass 1: Temporal Reprojection + Moment Accumulation + Initial Variance Estimation.
	unbindAll();
	ID3D11Buffer* cbPtr = dx11->constantBuffer.get();
	d3d11Context->CSSetConstantBuffers(0u, 1u, &cbPtr);

	const std::array<ID3D11ShaderResourceView*, 13> temporalSRVs = {
		hasDiffY ? a_desc.noisyDiffuseYSh : dx11->dummyZero1x1.srv.get(),
		hasDiffCoCg ? a_desc.noisyDiffuseCoCg : dx11->dummyZero1x1.srv.get(),
		hasAO ? a_desc.noisyAO : dx11->dummyZero1x1.srv.get(),
		hasSpec ? a_desc.noisySpecular : dx11->dummyZero1x1.srv.get(),
		a_desc.depthSRV,
		a_desc.normalRoughnessSRV,
		hasMV ? a_desc.motionVectorSRV : dx11->dummyZero1x1.srv.get(),
		dx11->histDiffuseYSh[prevIdx].srv.get(),
		dx11->histDiffuseCoCg[prevIdx].srv.get(),
		dx11->histAO[prevIdx].srv.get(),
		dx11->histSpecular[prevIdx].srv.get(),
		dx11->histMoments[prevIdx].srv.get(),
		dx11->histGeo[prevIdx].srv.get()
	};
	const std::array<ID3D11UnorderedAccessView*, 7> temporalUAVs = {
		dx11->histDiffuseYSh[currIdx].uav.get(),
		dx11->histDiffuseCoCg[currIdx].uav.get(),
		dx11->histAO[currIdx].uav.get(),
		dx11->histSpecular[currIdx].uav.get(),
		dx11->histMoments[currIdx].uav.get(),
		dx11->atrousVariance[0].uav.get(),
		dx11->histGeo[currIdx].uav.get()
	};

	d3d11Context->CSSetShaderResources(0u, static_cast<UINT>(temporalSRVs.size()), temporalSRVs.data());
	d3d11Context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(temporalUAVs.size()), temporalUAVs.data(), nullptr);
	d3d11Context->CSSetShader(dx11->temporalCS.get(), nullptr, 0u);
	d3d11Context->Dispatch(dispatchX, dispatchY, 1u);
	unbindAll();

	// Pass 2..N: Multi-pass À-trous Edge-Stopping Wavelet Filter (or StepSize == 0 passthrough).
	const uint32_t requestedIters = std::min(cb.IterationCount, kMaxAtrousIterations);
	const uint32_t atrousPassCount = std::max(1u, requestedIters);

	d3d11Context->CSSetShader(dx11->atrousCS.get(), nullptr, 0u);

	for (uint32_t iter = 0u; iter < atrousPassCount; ++iter) {
		const bool isFirst = (iter == 0u);
		const bool isLast = (iter + 1u == atrousPassCount);
		const uint32_t srcIdx = iter & 1u;
		const uint32_t dstIdx = srcIdx ^ 1u;

		cb.IterationIndex = iter;
		cb.StepSize = (requestedIters == 0u) ? 0u : (1u << iter);
		cb.WriteFinalOutput = isLast ? 1u : 0u;
		if (!dx11->UploadCB(d3d11Context.get(), cb)) {
			return false;
		}

		const std::array<ID3D11ShaderResourceView*, 6> atrousSRVs = {
			isFirst ? dx11->histDiffuseYSh[currIdx].srv.get() : dx11->atrousDiffuseYSh[srcIdx].srv.get(),
			isFirst ? dx11->histDiffuseCoCg[currIdx].srv.get() : dx11->atrousDiffuseCoCg[srcIdx].srv.get(),
			isFirst ? dx11->histAO[currIdx].srv.get() : dx11->atrousAO[srcIdx].srv.get(),
			isFirst ? dx11->histSpecular[currIdx].srv.get() : dx11->atrousSpecular[srcIdx].srv.get(),
			dx11->histGeo[currIdx].srv.get(),
			dx11->atrousVariance[srcIdx].srv.get()
		};

		const std::array<ID3D11UnorderedAccessView*, 5> atrousUAVs = {
			isLast ? (hasDiffY ? a_desc.outDiffuseYShUAV : dx11->dummyUavFloat4.uav.get()) : dx11->atrousDiffuseYSh[dstIdx].uav.get(),
			isLast ? (hasDiffCoCg ? a_desc.outDiffuseCoCgUAV : dx11->dummyUavFloat2.uav.get()) : dx11->atrousDiffuseCoCg[dstIdx].uav.get(),
			isLast ? (hasAO ? a_desc.outAOUAV : dx11->dummyUavFloat1.uav.get()) : dx11->atrousAO[dstIdx].uav.get(),
			isLast ? (hasSpec ? a_desc.outSpecularUAV : dx11->dummyUavFloat4.uav.get()) : dx11->atrousSpecular[dstIdx].uav.get(),
			dx11->atrousVariance[dstIdx].uav.get()
		};

		d3d11Context->CSSetShaderResources(0u, static_cast<UINT>(atrousSRVs.size()), atrousSRVs.data());
		d3d11Context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(atrousUAVs.size()), atrousUAVs.data(), nullptr);
		d3d11Context->Dispatch(dispatchX, dispatchY, 1u);
		unbindAll();
	}

	dx11->historyIndex = currIdx;
	return true;
}

bool UniversalDenoiser::Denoise(const DenoiserInputDesc& a_desc, DenoiserTier a_requestedTier)
{
	if (a_desc.width == 0u || a_desc.height == 0u || !a_desc.depthSRV || !a_desc.normalRoughnessSRV) {
		return false;
	}

	uint32_t channelFlags = 0u;
	if (a_desc.noisyDiffuseYSh && a_desc.outDiffuseYShUAV) {
		channelFlags |= kFlagDiffuseYSh;
	}
	if (a_desc.noisyDiffuseCoCg && a_desc.outDiffuseCoCgUAV) {
		channelFlags |= kFlagDiffuseCoCg;
	}
	if (a_desc.noisyAO && a_desc.outAOUAV) {
		channelFlags |= kFlagAO;
	}
	if (a_desc.noisySpecular && a_desc.outSpecularUAV) {
		channelFlags |= kFlagSpecular;
	}
	if (a_desc.motionVectorSRV) {
		channelFlags |= kFlagHasMotionVectors;
	}

	if ((channelFlags & (kFlagDiffuseYSh | kFlagDiffuseCoCg | kFlagAO | kFlagSpecular)) == 0u) {
		return false;
	}

	if (!initialized && globals::d3d::device && globals::d3d::context) {
		Initialize(globals::d3d::device, globals::d3d::context);
	}

	std::scoped_lock lock(stateMutex);
	if (!initialized || !d3d11Device || !d3d11Context) {
		return false;
	}

	// Build sanitized constant buffer shared identically by SM 6.6 and SM 5.0 paths.
	UniversalDenoiserCB baseCB{};
	baseCB.Width = a_desc.width;
	baseCB.Height = a_desc.height;
	baseCB.FrameIndex = a_desc.frameIndex;
	baseCB.StepSize = 1u;

	baseCB.RcpWidth = 1.0f / static_cast<float>(a_desc.width);
	baseCB.RcpHeight = 1.0f / static_cast<float>(a_desc.height);
	baseCB.TemporalAlpha = SanitizeFloatParam(a_desc.temporalAlpha, 0.02f, 1.0f, 0.1f);
	baseCB.PhiDepth = SanitizeFloatParam(a_desc.phiDepth, 0.05f, 16.0f, 1.0f);

	baseCB.PhiNormal = SanitizeFloatParam(a_desc.phiNormal, 1.0f, 512.0f, 128.0f);
	baseCB.PhiLuminance = SanitizeFloatParam(a_desc.phiLuminance, 0.1f, 32.0f, 4.0f);
	baseCB.HistoryMaxLength = 32.0f;
	baseCB.RoughnessLobeWeight = 1.0f;

	float4 cameraData{ 353840.0f, 15.0f, 353825.0f, 5307600.0f };
	if (globals::state) {
		const float4& sharedCam = globals::state->GetSharedData().CameraData;
		if (std::isfinite(sharedCam.w) && sharedCam.w > 0.0f && sharedCam.x > sharedCam.y) {
			cameraData = sharedCam;
		}
	}
	baseCB.CameraFar = cameraData.x;
	baseCB.CameraNear = cameraData.y;
	baseCB.CameraRange = cameraData.z;
	baseCB.CameraFarNear = cameraData.w;

	const bool frameDiscontinuous = (lastDenoisedFrame != UINT32_MAX) && (a_desc.frameIndex != lastDenoisedFrame + 1u);
	const bool stateReset = globals::state && globals::state->ShouldResetHistory();
	const bool uiReset = queuedResetHistory.exchange(false, std::memory_order_relaxed);
	const bool resetHistory = a_desc.resetHistory || frameDiscontinuous || stateReset || uiReset || ((channelFlags & kFlagHasMotionVectors) == 0u);

	baseCB.ReverseZ = a_desc.reverseZ ? 1u : 0u;
	baseCB.ResetHistory = resetHistory ? 1u : 0u;
	baseCB.IterationIndex = 0u;
	baseCB.IterationCount = std::min(a_desc.atrousIterations, kMaxAtrousIterations);

	baseCB.ChannelFlags = channelFlags;
	baseCB.WriteFinalOutput = 0u;
	baseCB.HistoryWritePass = 0u;
	baseCB.Pad0 = 0u;

	const DenoiserTier preferred = ResolvePreferredTierLocked(a_requestedTier);
	bool succeeded = false;

	if (preferred == DenoiserTier::DX12SM66SVGF) {
		if (ExecuteDX12SM66Locked(a_desc, baseCB)) {
			activeTier = DenoiserTier::DX12SM66SVGF;
			lastExecutedTier = DenoiserTier::DX12SM66SVGF;
			succeeded = true;
		} else {
			// Seamless live fallback to DX11 SM 5.0 SVGF++ on any DX12/DXC failure.
			RefreshBackendAvailabilityLocked();
		}
	}

	if (!succeeded) {
		if (ExecuteDX11SM50Locked(a_desc, baseCB)) {
			activeTier = DenoiserTier::DX11SM50SVGF;
			lastExecutedTier = DenoiserTier::DX11SM50SVGF;
			succeeded = true;
		}
	}

	if (succeeded) {
		lastDenoisedFrame = a_desc.frameIndex;
	}
	RefreshBackendAvailabilityLocked();
	return succeeded;
}

DenoiserTier UniversalDenoiser::GetActiveTier() const
{
	std::scoped_lock lock(stateMutex);
	return activeTier;
}

std::string UniversalDenoiser::GetActiveTierLabel() const
{
	std::scoped_lock lock(stateMutex);
	switch (activeTier) {
	case DenoiserTier::DLSSRayReconstruction:
		return "Tier 1: DLSS Ray Reconstruction";
	case DenoiserTier::DX12SM66SVGF:
		return availability.ffxDenoiser ?
		           "Tier 2: DX12 SM 6.6 Wave SVGF++ (FidelityFX Probe Ready)" :
		           "Tier 2: DX12 SM 6.6 Wave SVGF++";
	case DenoiserTier::DX11SM50SVGF:
		return "Tier 3: DX11 SM 5.0 SVGF++";
	case DenoiserTier::OptionalNRD:
		return "Tier 3: NVIDIA NRD";
	case DenoiserTier::Auto:
	default:
		return "Auto";
	}
}

UniversalDenoiser::BackendAvailability UniversalDenoiser::GetAvailability() const
{
	std::scoped_lock lock(stateMutex);
	return availability;
}

void UniversalDenoiser::DrawControlsUI(DenoiserTier& a_selectedTier, float& a_temporalAlpha, uint32_t& a_atrousIterations)
{
	BackendAvailability avail{};
	DenoiserTier currentActive = DenoiserTier::DX11SM50SVGF;
	{
		std::scoped_lock lock(stateMutex);
		RefreshBackendAvailabilityLocked();
		avail = availability;
		currentActive = activeTier;
	}

	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;

	ImGui::PushID("UniversalDenoiserControls");

	ImGui::SeparatorText(T(TKEY("heading"), "Universal Denoiser (SVGF++)"));

	const char* activeLabel = nullptr;
	switch (currentActive) {
	case DenoiserTier::DLSSRayReconstruction:
		activeLabel = T(TKEY("tier_active_dlss_rr"), "Tier 1: DLSS Ray Reconstruction");
		break;
	case DenoiserTier::DX12SM66SVGF:
		activeLabel = T(TKEY("tier_active_dx12_sm66"), "Tier 2: DX12 SM 6.6 Wave SVGF++");
		break;
	case DenoiserTier::OptionalNRD:
		activeLabel = T(TKEY("tier_active_nrd"), "Tier 3: NVIDIA NRD");
		break;
	case DenoiserTier::DX11SM50SVGF:
	default:
		activeLabel = T(TKEY("tier_active_dx11_sm50"), "Tier 3: DX11 SM 5.0 SVGF++");
		break;
	}

	ImGui::Text(T(TKEY("active_tier_line"), "Active Denoiser Tier: %s"), activeLabel);

	const std::array<const char*, 5> tierLabels = {
		T(TKEY("tier_auto"), "Auto (Best Available)"),
		T(TKEY("tier_dlss_rr"), "Tier 1: DLSS Ray Reconstruction (Probe)"),
		T(TKEY("tier_dx12_sm66"), "Tier 2: DX12 SM 6.6 Wave SVGF++"),
		T(TKEY("tier_dx11_sm50"), "Tier 3: DX11 SM 5.0 SVGF++"),
		T(TKEY("tier_nrd"), "Tier 3: Optional NRD (Probe)")
	};

	int tierIdx = std::clamp(static_cast<int>(a_selectedTier), 0, static_cast<int>(tierLabels.size()) - 1);
	if (ImGui::Combo(T(TKEY("denoiser_tier"), "Denoiser Tier"), &tierIdx, tierLabels.data(), static_cast<int>(tierLabels.size()))) {
		a_selectedTier = static_cast<DenoiserTier>(tierIdx);
		queuedResetHistory.store(true, std::memory_order_relaxed);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("denoiser_tier_tooltip"),
									 "Selects the preferred denoiser backend across Tier 1 (DLSS RR probe), Tier 2 (DX12 SM 6.6 wave SVGF++), and Tier 3 (universal DX11 SM 5.0 SVGF++ / NRD probe). Automatically falls back if a tier is unavailable."));
	}

	a_temporalAlpha = SanitizeFloatParam(a_temporalAlpha, 0.02f, 1.0f, 0.1f);
	ImGui::SliderFloat(T(TKEY("temporal_alpha"), "Temporal Blend Alpha"), &a_temporalAlpha, 0.02f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("temporal_alpha_tooltip"),
									 "Minimum weight of the current frame during temporal accumulation. Lower values reduce noise further on static scenes; higher values respond faster to rapid lighting changes."));
	}

	int iterInt = static_cast<int>(std::min(a_atrousIterations, kMaxAtrousIterations));
	if (ImGui::SliderInt(T(TKEY("atrous_iterations"), "Wavelet Passes (À-trous)"), &iterInt, 0, static_cast<int>(kMaxAtrousIterations), "%d", ImGuiSliderFlags_AlwaysClamp)) {
		a_atrousIterations = static_cast<uint32_t>(std::clamp(iterInt, 0, static_cast<int>(kMaxAtrousIterations)));
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("atrous_iterations_tooltip"),
									 "Number of edge-stopping À-trous wavelet passes (3-5 recommended; 0 runs temporal accumulation only). Preserves foliage silhouettes and roughness-aware glossy specular lobes."));
	}

	if (Util::Button(T(TKEY("reset_history_btn"), "Reset Temporal History"))) {
		queuedResetHistory.store(true, std::memory_order_relaxed);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("reset_history_tooltip"), "Clears accumulated temporal radiance and luminance moments on the next frame."));
	}

	const auto drawAvailabilityBadge = [&](bool a_ready) {
		Util::Badge(
			a_ready ? T(TKEY("status_available"), "Available") : T(TKEY("status_unavailable"), "Not Installed"),
			a_ready ? palette.SuccessColor : palette.Disable);
	};

	if (ImGui::BeginTable("##UniversalDenoiserBackends", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH)) {
		ImGui::TableSetupColumn(T(TKEY("col_backend"), "Backend"), ImGuiTableColumnFlags_WidthFixed, 240.0f * Util::GetUIScale());
		ImGui::TableSetupColumn(T(TKEY("col_status"), "Status"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("backend_dlss_rr"), "DLSS Ray Reconstruction (sl.dlss_d.dll)"));
		ImGui::TableNextColumn();
		drawAvailabilityBadge(avail.dlssRR);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("backend_ffx"), "FidelityFX Denoiser (amd_fidelityfx_denoiser_dx12.dll)"));
		ImGui::TableNextColumn();
		drawAvailabilityBadge(avail.ffxDenoiser);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("backend_dx12_sm66"), "DX12 SM 6.6 Wave SVGF++ (Built-in)"));
		ImGui::TableNextColumn();
		drawAvailabilityBadge(avail.dx12SM66);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("backend_dx11_sm50"), "DX11 SM 5.0 SVGF++ (Built-in)"));
		ImGui::TableNextColumn();
		drawAvailabilityBadge(avail.dx11SM50);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("backend_nrd"), "NVIDIA NRD (NRD.dll)"));
		ImGui::TableNextColumn();
		drawAvailabilityBadge(avail.nrd);

		ImGui::EndTable();
	}

	ImGui::PopID();
}

#undef I18N_KEY_PREFIX
