#include "NTCCodec.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <fstream>

#include "DX12/DX12Bridge.h"
#include "DX12/DX12ShaderCache.h"
#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"

namespace ntc
{
	namespace
	{
		std::string NormalizeLookupKey(std::string_view a_text)
		{
			std::string out;
			out.reserve(a_text.size());
			for (const char ch : a_text) {
				if (ch == '/') {
					out.push_back('\\');
				} else {
					out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
				}
			}
			while (out.starts_with(".\\")) {
				out.erase(0, 2);
			}
			return out;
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

		bool ReadFileBytesCapped(const std::filesystem::path& a_path, size_t a_maxBytes, std::vector<uint8_t>& a_outBytes, std::string* a_outError)
		{
			std::ifstream ifs(a_path, std::ios::binary | std::ios::ate);
			if (!ifs.is_open()) {
				if (a_outError) {
					*a_outError = "Failed to open archive file";
				}
				return false;
			}
			const std::streamsize size = ifs.tellg();
			if (size <= 0 || static_cast<size_t>(size) > a_maxBytes) {
				if (a_outError) {
					*a_outError = "Archive file empty or exceeds maximum supported size";
				}
				return false;
			}
			ifs.seekg(0, std::ios::beg);
			a_outBytes.resize(static_cast<size_t>(size));
			if (!ifs.read(reinterpret_cast<char*>(a_outBytes.data()), size)) {
				a_outBytes.clear();
				if (a_outError) {
					*a_outError = "Failed to read archive bytes";
				}
				return false;
			}
			return true;
		}

		std::string StripKnownPbrMapSuffix(std::string_view a_stem)
		{
			static constexpr std::array<std::string_view, 13> kSuffixes = {
				"_basecolor", "_displacement", "_albedo", "_diffuse", "_normal",
				"_rmaos", "_height", "_emissive", "_d", "_n", "_p", "_h", "_m"
			};

			const std::string lower = NormalizeLookupKey(a_stem);
			for (const auto suffix : kSuffixes) {
				if (lower.size() > suffix.size() && lower.ends_with(suffix)) {
					return std::string(a_stem.substr(0, a_stem.size() - suffix.size()));
				}
			}
			return {};
		}

		bool BuildCandidateArchivePaths(
			std::string_view a_ddsTexturePath,
			bool a_preferLibNtc,
			bool a_libNtcReady,
			std::vector<std::filesystem::path>& a_outCandidates)
		{
			a_outCandidates.clear();
			if (a_ddsTexturePath.empty()) {
				return false;
			}

			std::string norm = NormalizeLookupKey(a_ddsTexturePath);
			if (!norm.starts_with("data\\")) {
				if (!norm.starts_with("textures\\")) {
					norm.insert(0, "data\\textures\\");
				} else {
					norm.insert(0, "data\\");
				}
			}

			const std::filesystem::path basePath(norm);
			const std::filesystem::path parentDir = basePath.parent_path();
			const std::string stem = basePath.stem().string();
			if (stem.empty()) {
				return false;
			}
			const std::string strippedStem = StripKnownPbrMapSuffix(stem);

			auto pushExt = [&](const char* a_ext) {
				a_outCandidates.push_back(parentDir / (stem + a_ext));
				if (!strippedStem.empty()) {
					a_outCandidates.push_back(parentDir / (strippedStem + a_ext));
				}
			};

			if (a_preferLibNtc && a_libNtcReady) {
				pushExt(".ntc");
				pushExt(".rntc");
			} else {
				pushExt(".rntc");
				if (a_libNtcReady) {
					pushExt(".ntc");
				}
			}
			return !a_outCandidates.empty();
		}

		template <typename FnPtr>
		bool ResolveSymbolAny(HMODULE a_mod, std::initializer_list<const char*> a_names, FnPtr& a_outFn)
		{
			for (const char* name : a_names) {
				if (auto proc = GetProcAddress(a_mod, name)) {
					a_outFn = reinterpret_cast<FnPtr>(proc);
					return true;
				}
			}
			return false;
		}
	}  // namespace

	void NTCCodec::LibNtcAdapter::Probe()
	{
		if (probeAttempted) {
			return;
		}
		probeAttempted = true;

		std::vector<std::filesystem::path> searchDirs;
		auto addDir = [&](const std::filesystem::path& a_dir) {
			if (!a_dir.empty()) {
				searchDirs.push_back(a_dir);
			}
		};

		const auto modulePath = Util::PathHelpers::GetCurrentModuleRealPath();
		if (!modulePath.empty()) {
			addDir(modulePath.parent_path());
			addDir(modulePath.parent_path() / L"CommunityShaders");
		}
		addDir(std::filesystem::path(L"Data/SKSE/Plugins/CommunityShaders"));
		addDir(std::filesystem::path(L"Data/SKSE/Plugins"));
		addDir(GetExecutableDirectory());
		addDir(std::filesystem::current_path());

		static constexpr std::array<const wchar_t*, 2> kDllNames = { L"ntc.dll", L"libntc.dll" };

		std::error_code ec;
		for (const auto& dir : searchDirs) {
			for (const wchar_t* dllName : kDllNames) {
				const auto candidate = dir / dllName;
				if (!std::filesystem::is_regular_file(candidate, ec)) {
					continue;
				}
				moduleHandle = LoadLibraryW(candidate.c_str());
				if (moduleHandle) {
					loadedPath = Util::PathHelpers::ToUtf8(candidate);
					break;
				}
			}
			if (moduleHandle) {
				break;
			}
		}

		// Standard Windows search path fallback (Skyrim root, System32, PATH).
		if (!moduleHandle) {
			for (const wchar_t* dllName : kDllNames) {
				moduleHandle = LoadLibraryW(dllName);
				if (moduleHandle) {
					wchar_t resolvedBuf[MAX_PATH]{};
					const DWORD len = GetModuleFileNameW(moduleHandle, resolvedBuf, MAX_PATH);
					if (len > 0u && len < MAX_PATH) {
						loadedPath = Util::PathHelpers::ToUtf8(std::filesystem::path(resolvedBuf));
					} else {
						loadedPath = (dllName == kDllNames[0]) ? "ntc.dll" : "libntc.dll";
					}
					break;
				}
			}
		}

		if (!moduleHandle) {
			logger::info("[NTC] Optional LibNTC (ntc.dll/libntc.dll) not installed; using built-in GPL-3.0 RNTC GPU decoder");
			return;
		}

		exportCount = 0u;
		if (ResolveSymbolAny(moduleHandle, { "ntcCreateContext", "NtcCreateContext" }, fnCreateContext)) {
			++exportCount;
		}
		if (ResolveSymbolAny(moduleHandle, { "ntcDestroyContext", "NtcDestroyContext" }, fnDestroyContext)) {
			++exportCount;
		}
		if (ResolveSymbolAny(moduleHandle, { "ntcGetVersion", "NtcGetVersion" }, fnGetVersion)) {
			++exportCount;
		}
		if (ResolveSymbolAny(moduleHandle, { "ntcLoadTextureSetFromFile", "ntcLoadTextureSet", "NtcLoadTextureSet" }, fnLoadTextureSet)) {
			++exportCount;
		}
		if (ResolveSymbolAny(moduleHandle, { "ntcDestroyTextureSet", "NtcDestroyTextureSet" }, fnDestroyTextureSet)) {
			++exportCount;
		}
		if (ResolveSymbolAny(moduleHandle, { "ntcGetTextureSetMetadata", "NtcGetTextureSetMetadata" }, fnGetMetadata)) {
			++exportCount;
		}
		if (ResolveSymbolAny(moduleHandle, { "ntcDecompressTextureSet", "ntcDecodeTextureSet", "NtcDecompressTextureSet" }, fnDecompressRgba)) {
			++exportCount;
		}

		if (fnGetVersion) {
			if (const char* ver = fnGetVersion()) {
				versionString = ver;
			}
		}
		if (versionString.empty()) {
			versionString = "Dynamic C-ABI";
		}

		if (fnCreateContext && fnDestroyContext && fnLoadTextureSet && fnDestroyTextureSet && fnGetMetadata && fnDecompressRgba) {
			if (fnCreateContext(&context) == 0 && context != nullptr) {
				decodeReady = true;
			}
		}

		logger::info(
			"[NTC] Loaded optional LibNTC from '{}' (version={}, exports={}, decodeReady={})",
			loadedPath,
			versionString,
			exportCount,
			decodeReady);
	}

	void NTCCodec::LibNtcAdapter::Unload()
	{
		if (context && fnDestroyContext) {
			fnDestroyContext(context);
		}
		context = nullptr;
		decodeReady = false;
		fnCreateContext = nullptr;
		fnDestroyContext = nullptr;
		fnGetVersion = nullptr;
		fnLoadTextureSet = nullptr;
		fnDestroyTextureSet = nullptr;
		fnGetMetadata = nullptr;
		fnDecompressRgba = nullptr;

		if (moduleHandle) {
			FreeLibrary(moduleHandle);
			moduleHandle = nullptr;
		}
		loadedPath.clear();
		versionString.clear();
		exportCount = 0u;
		probeAttempted = false;
	}

	NTCCodec* NTCCodec::GetSingleton()
	{
		static NTCCodec instance;
		return &instance;
	}

	NTCCodec::~NTCCodec()
	{
		if (globals::game::quitGame.load(std::memory_order_relaxed)) {
			// Avoid FreeLibrary or GPU synchronization under loader lock during process exit.
			return;
		}
		Shutdown();
	}

	bool NTCCodec::Initialize()
	{
		std::scoped_lock lock(stateMutex);

		libNtc.Probe();

		// Ensure DX12Bridge is probed if D3D11 is already initialized.
		if (auto* bridge = DX12Bridge::GetSingleton()) {
			if (!bridge->IsReady() && globals::d3d::device && globals::d3d::context) {
				bridge->InitializeFromD3D11(globals::d3d::device, globals::d3d::context);
			}
			const auto& caps = bridge->GetCapabilities();
			dx12Ready = caps.ready;
			dx12Sm66 = caps.sm66;
			dx12CoopVec = caps.coopVec;
			maxShaderModel = caps.maxShaderModel;
			adapterName = caps.adapterName;
		}
		if (auto* dx12Cache = DX12ShaderCache::GetSingleton()) {
			dx12Cache->EnsureInitialized();
			dxcAvailable = dx12Cache->HasDXC();
		}

		const bool decoderOk = computeDecoder.Initialize();
		initialized = decoderOk || libNtc.decodeReady;

		logger::info(
			"[NTC] Initialized (RNTC_D3D11={}, DX12_SM66={}, DXC={}, CoopVec={}, LibNTC={})",
			decoderOk,
			dx12Sm66,
			dxcAvailable,
			dx12CoopVec,
			libNtc.moduleHandle != nullptr ? (libNtc.decodeReady ? "Ready" : "Loaded/Limited") : "NotInstalled");
		return initialized;
	}

	void NTCCodec::Shutdown()
	{
		ClearCache();
		{
			std::scoped_lock cacheLock(cacheMutex);
			for (auto& bucket : retirementRing) {
				bucket.clear();
			}
		}
		std::scoped_lock lock(stateMutex);
		lastSelfTest = {};
		computeDecoder.Shutdown();
		libNtc.Unload();
		initialized = false;
	}

	void NTCCodec::RefreshBackendCapabilities()
	{
		std::scoped_lock lock(stateMutex);
		if (auto* bridge = DX12Bridge::GetSingleton()) {
			const auto& caps = bridge->GetCapabilities();
			dx12Ready = caps.ready;
			dx12Sm66 = caps.sm66;
			dx12CoopVec = caps.coopVec;
			maxShaderModel = caps.maxShaderModel;
			adapterName = caps.adapterName;
		}
		if (auto* dx12Cache = DX12ShaderCache::GetSingleton()) {
			dxcAvailable = dx12Cache->HasDXC();
		}
	}

	void NTCCodec::OnFrameBegin()
	{
		std::scoped_lock cacheLock(cacheMutex);
		++frameCounter;
		const size_t slot = static_cast<size_t>(frameCounter % kRetirementFrames);
		retirementRing[slot].clear();
	}

	void NTCCodec::ClearShaderCache()
	{
		std::scoped_lock lock(stateMutex);
		computeDecoder.ClearShaderCache();
	}

	void NTCCodec::SetMaxCacheVramMB(uint32_t a_maxVramMB)
	{
		const uint64_t clampedMB = static_cast<uint64_t>(std::clamp(a_maxVramMB, 64u, 4096u));
		std::scoped_lock cacheLock(cacheMutex);
		maxCacheVramBytes = clampedMB * 1024ull * 1024ull;
		EvictToBudgetLocked();
	}

	void NTCCodec::ClearCache()
	{
		std::scoped_lock cacheLock(cacheMutex);
		for (auto& [key, entry] : lruCache) {
			RetireMaterialLocked(std::move(entry.material));
		}
		lruCache.clear();
		lruOrder.clear();
		aliasToCacheKey.clear();
		negativePathCache.clear();
		currentCachedVramBytes = 0ull;
		currentCachedUncompressedBytes = 0ull;
	}

	void NTCCodec::ClearNegativeCache()
	{
		std::scoped_lock cacheLock(cacheMutex);
		negativePathCache.clear();
	}

	BackendStatus NTCCodec::GetBackendStatus(bool a_preferLibNtc, bool a_preferDx12) const
	{
		std::scoped_lock lock(stateMutex);
		BackendStatus status{};
		status.initialized = initialized;
		status.libNtcLoaded = (libNtc.moduleHandle != nullptr);
		status.libNtcDecodeReady = libNtc.decodeReady;
		status.libNtcExportCount = libNtc.exportCount;
		status.libNtcPath = libNtc.loadedPath;
		status.libNtcVersion = libNtc.versionString;
		status.d3d11DecoderReady = computeDecoder.IsD3D11Ready();
		status.dx12Ready = dx12Ready;
		status.dx12Sm66 = dx12Sm66;
		status.dx12CoopVec = dx12CoopVec;
		status.dxcAvailable = dxcAvailable;
		status.dx12DecoderReady = computeDecoder.IsDX12PipelineReady();
		status.maxShaderModel = maxShaderModel;
		status.adapterName = adapterName;

		if (a_preferLibNtc && status.libNtcDecodeReady) {
			status.activeBackendLabel = status.dx12CoopVec ? "LibNTC (CoopVec Ready)" : "LibNTC (Decode-on-Load)";
		} else if (a_preferDx12 && status.dx12Ready && status.dx12Sm66 && status.dxcAvailable) {
			status.activeBackendLabel = "RNTC GPU (DX12 SM 6.6)";
		} else if (status.d3d11DecoderReady) {
			status.activeBackendLabel = "RNTC GPU (DX11 SM 5.0)";
		} else {
			status.activeBackendLabel = "Uninitialized";
		}

		return status;
	}

	Telemetry NTCCodec::GetTelemetry() const
	{
		std::scoped_lock cacheLock(cacheMutex);
		Telemetry t{};
		t.decodedMaterialsTotal = decodedMaterialsTotal;
		t.cachedMaterialCount = lruCache.size();
		t.cacheHits = cacheHits;
		t.cacheMisses = cacheMisses;
		t.evictionCount = evictionCount;
		t.decodeFailures = decodeFailures;
		t.negativeCacheEntries = negativePathCache.size();
		t.truePbrInterceptHits = truePbrInterceptHits.load(std::memory_order_relaxed);
		t.streamLodInterceptHits = streamLodInterceptHits.load(std::memory_order_relaxed);
		t.cachedVramBytes = currentCachedVramBytes;
		t.maxCacheVramBytes = maxCacheVramBytes;
		t.totalArchiveDiskBytes = totalArchiveDiskBytes;
		t.totalEquivalentBc7Bytes = totalEquivalentBc7Bytes;
		t.totalUncompressedBytes = totalUncompressedBytes;
		t.diskBytesSaved = (totalEquivalentBc7Bytes > totalArchiveDiskBytes) ?
		                       (totalEquivalentBc7Bytes - totalArchiveDiskBytes) :
		                       0ull;
		t.vramBytesSaved = (currentCachedUncompressedBytes > currentCachedVramBytes) ?
		                       (currentCachedUncompressedBytes - currentCachedVramBytes) :
		                       0ull;
		t.avgDecodeMs = (decodedMaterialsTotal > 0ull) ? (totalDecodeMsAccum / static_cast<double>(decodedMaterialsTotal)) : 0.0;
		t.lastDecodeMs = lastDecodeMs;
		return t;
	}

	void NTCCodec::RecordTruePBRInterceptHit()
	{
		truePbrInterceptHits.fetch_add(1ull, std::memory_order_relaxed);
	}

	void NTCCodec::RecordStreamLODInterceptHit()
	{
		streamLodInterceptHits.fetch_add(1ull, std::memory_order_relaxed);
	}

	void NTCCodec::RetireMaterialLocked(std::shared_ptr<DecodedMaterialSet> a_material)
	{
		if (!a_material) {
			return;
		}
		const size_t retireSlot = static_cast<size_t>((frameCounter + kRetirementFrames - 1ull) % kRetirementFrames);
		retirementRing[retireSlot].push_back(std::move(a_material));
	}

	void NTCCodec::EvictToBudgetLocked()
	{
		while (currentCachedVramBytes > maxCacheVramBytes && lruOrder.size() > 1u) {
			const std::string oldestKey = lruOrder.back();
			lruOrder.pop_back();
			if (const auto it = lruCache.find(oldestKey); it != lruCache.end()) {
				const uint64_t entryVram = it->second.material ? it->second.material->totalVramBytes : 0ull;
				const uint64_t entryUncomp = it->second.material ? it->second.material->uncompressedBytes : 0ull;
				currentCachedVramBytes = (currentCachedVramBytes >= entryVram) ? (currentCachedVramBytes - entryVram) : 0ull;
				currentCachedUncompressedBytes = (currentCachedUncompressedBytes >= entryUncomp) ? (currentCachedUncompressedBytes - entryUncomp) : 0ull;
				RetireMaterialLocked(std::move(it->second.material));
				lruCache.erase(it);
				++evictionCount;
			}
		}
	}

	void NTCCodec::InsertIntoCacheLocked(const std::string& a_key, const std::shared_ptr<DecodedMaterialSet>& a_material)
	{
		if (!a_material) {
			return;
		}

		if (const auto existing = lruCache.find(a_key); existing != lruCache.end()) {
			const uint64_t oldVram = existing->second.material ? existing->second.material->totalVramBytes : 0ull;
			const uint64_t oldUncomp = existing->second.material ? existing->second.material->uncompressedBytes : 0ull;
			currentCachedVramBytes = (currentCachedVramBytes >= oldVram) ? (currentCachedVramBytes - oldVram) : 0ull;
			currentCachedUncompressedBytes = (currentCachedUncompressedBytes >= oldUncomp) ? (currentCachedUncompressedBytes - oldUncomp) : 0ull;
			RetireMaterialLocked(std::move(existing->second.material));
			lruOrder.erase(existing->second.lruIt);
			lruCache.erase(existing);
		}

		lruOrder.push_front(a_key);
		CacheEntry entry{};
		entry.key = a_key;
		entry.material = a_material;
		entry.lruIt = lruOrder.begin();
		lruCache.emplace(a_key, std::move(entry));

		currentCachedVramBytes += a_material->totalVramBytes;
		currentCachedUncompressedBytes += a_material->uncompressedBytes;
		++decodedMaterialsTotal;
		totalArchiveDiskBytes += a_material->archiveBytes;
		totalEquivalentBc7Bytes += a_material->equivalentBc7Bytes;
		totalUncompressedBytes += a_material->uncompressedBytes;
		totalDecodeMsAccum += a_material->decodeMs;
		lastDecodeMs = a_material->decodeMs;

		EvictToBudgetLocked();
	}

	std::shared_ptr<DecodedMaterialSet> NTCCodec::DecodeRntcFileInternal(
		const std::filesystem::path& a_path,
		const std::string& a_cacheKey,
		bool a_preferDx12,
		std::string* a_outError)
	{
		std::vector<uint8_t> rawBytes;
		if (!ReadFileBytesCapped(a_path, kMaxArchiveBytes, rawBytes, a_outError)) {
			return nullptr;
		}

		RntcArchive archive{};
		if (!RntcArchive::Parse(rawBytes.data(), rawBytes.size(), archive, a_outError)) {
			logger::warn("[NTC] Failed to parse '{}': {}", Util::PathHelpers::ToUtf8(a_path), a_outError ? *a_outError : "invalid archive");
			return nullptr;
		}

		std::shared_ptr<DecodedMaterialSet> decoded;
		if (!computeDecoder.DecodeArchive(archive, a_cacheKey, a_preferDx12, decoded, a_outError)) {
			logger::warn("[NTC] GPU decode failed for '{}': {}", Util::PathHelpers::ToUtf8(a_path), a_outError ? *a_outError : "decode error");
			return nullptr;
		}

		return decoded;
	}

	std::shared_ptr<DecodedMaterialSet> NTCCodec::DecodeNtcViaLibNtcInternal(
		const std::filesystem::path& a_path,
		const std::string& a_cacheKey,
		std::string* a_outError)
	{
		std::scoped_lock lock(stateMutex);
		if (!libNtc.decodeReady || !libNtc.context || !globals::d3d::device || !globals::d3d::context) {
			if (a_outError) {
				*a_outError = "LibNTC (ntc.dll) is not installed or lacks C-ABI decode exports";
			}
			return nullptr;
		}

		const auto t0 = std::chrono::steady_clock::now();
		const std::string utf8Path = Util::PathHelpers::ToUtf8(a_path);

		void* textureSet = nullptr;
		if (libNtc.fnLoadTextureSet(libNtc.context, utf8Path.c_str(), &textureSet) != 0 || !textureSet) {
			if (a_outError) {
				*a_outError = "LibNTC failed to load .ntc texture set";
			}
			return nullptr;
		}

		uint32_t width = 0u;
		uint32_t height = 0u;
		uint32_t channelCount = 0u;
		uint32_t mapCount = 0u;
		const int metaRc = libNtc.fnGetMetadata(textureSet, &width, &height, &channelCount, &mapCount);
		if (metaRc != 0 || width < kMinTextureDimension || height < kMinTextureDimension ||
			width > kMaxTextureDimension || height > kMaxTextureDimension || mapCount == 0u) {
			libNtc.fnDestroyTextureSet(textureSet);
			if (a_outError) {
				*a_outError = "LibNTC returned invalid texture set metadata";
			}
			return nullptr;
		}

		const uint32_t clampedMaps = std::min<uint32_t>(mapCount, kMaxMaps);
		auto decoded = std::make_shared<DecodedMaterialSet>();
		decoded->key = a_cacheKey;
		decoded->backendUsed = "LibNTC (Decode-on-Load)";
		decoded->width = width;
		decoded->height = height;
		decoded->mapCount = clampedMaps;

		std::error_code ec;
		decoded->archiveBytes = std::filesystem::file_size(a_path, ec);

		static constexpr std::array<MapSemantic, kMaxMaps> kDefaultOrder = {
			MapSemantic::Albedo, MapSemantic::Normal, MapSemantic::RMAOS, MapSemantic::Height
		};

		std::vector<uint8_t> staging(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
		const uint32_t rowPitch = width * 4u;

		for (uint32_t m = 0u; m < clampedMaps; ++m) {
			if (libNtc.fnDecompressRgba(libNtc.context, textureSet, m, staging.data(), rowPitch) != 0) {
				libNtc.fnDestroyTextureSet(textureSet);
				if (a_outError) {
					*a_outError = std::format("LibNTC failed decompressing map {}", m);
				}
				return nullptr;
			}

			const MapSemantic sem = kDefaultOrder[m];
			const bool isSrgb = (sem == MapSemantic::Albedo);
			const DXGI_FORMAT srvFormat = isSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
			const uint32_t mipLevels = Util::MipChainLength(width, height, 16u);

			try {
				D3D11_TEXTURE2D_DESC texDesc{};
				texDesc.Width = width;
				texDesc.Height = height;
				texDesc.MipLevels = mipLevels;
				texDesc.ArraySize = 1u;
				texDesc.Format = srvFormat;
				texDesc.SampleDesc = { 1u, 0u };
				texDesc.Usage = D3D11_USAGE_DEFAULT;
				texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
				texDesc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

				const std::string debugName = std::format("NTC::LibNTC::{}::{}", a_cacheKey, MapSemanticName(sem));
				auto tex = eastl::make_unique<Texture2D>(texDesc, debugName.c_str());

				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = srvFormat;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MostDetailedMip = 0u;
				srvDesc.Texture2D.MipLevels = mipLevels;
				tex->CreateSRV(srvDesc);

				globals::d3d::context->UpdateSubresource(tex->resource.get(), 0u, nullptr, staging.data(), rowPitch, 0u);
				globals::d3d::context->GenerateMips(tex->srv.get());

				auto& map = decoded->maps[m];
				map.semantic = sem;
				map.width = width;
				map.height = height;
				map.mipLevels = mipLevels;
				map.format = srvFormat;
				map.vramBytes = Util::ResourceBytes(tex->resource.get());
				map.bsTexture.texture = tex->resource.get();
				map.bsTexture.UAV = nullptr;
				map.bsTexture.resourceView = tex->srv.get();
				map.bsTexture.height = static_cast<uint16_t>(std::min<uint32_t>(height, 65535u));
				map.bsTexture.width = static_cast<uint16_t>(std::min<uint32_t>(width, 65535u));
				map.bsTexture.mips = static_cast<uint8_t>(std::min<uint32_t>(mipLevels, 255u));
				map.bsTexture.format = static_cast<uint8_t>(srvFormat);
				map.bsTexture.refCount = 1u;
				map.texture = std::move(tex);
				decoded->totalVramBytes += map.vramBytes;
			} catch (...) {
				libNtc.fnDestroyTextureSet(textureSet);
				if (a_outError) {
					*a_outError = "Failed to upload LibNTC decoded texture to D3D11";
				}
				return nullptr;
			}
		}

		libNtc.fnDestroyTextureSet(textureSet);

		const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
		decoded->equivalentBc7Bytes = static_cast<uint64_t>(clampedMaps) * ((pixels * 4ull) / 3ull + 148ull);
		decoded->uncompressedBytes = static_cast<uint64_t>(clampedMaps) * ((pixels * 16ull) / 3ull);

		const auto t1 = std::chrono::steady_clock::now();
		decoded->decodeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
		return decoded;
	}

	std::shared_ptr<const DecodedMaterialSet> NTCCodec::DecodeArchiveFile(
		const std::filesystem::path& a_archivePath,
		bool a_preferLibNtc,
		bool a_preferDx12,
		std::string* a_outError)
	{
		const std::string cacheKey = NormalizeLookupKey(Util::PathHelpers::ToUtf8(a_archivePath));
		if (cacheKey.empty()) {
			return nullptr;
		}

		// Fast path: LRU cache hit
		{
			std::scoped_lock cacheLock(cacheMutex);
			if (const auto it = lruCache.find(cacheKey); it != lruCache.end()) {
				lruOrder.splice(lruOrder.begin(), lruOrder, it->second.lruIt);
				++cacheHits;
				return it->second.material;
			}
			++cacheMisses;
		}

		const std::string ext = NormalizeLookupKey(Util::PathHelpers::ToUtf8(a_archivePath.extension()));
		std::shared_ptr<DecodedMaterialSet> decoded;
		if (ext == ".ntc") {
			if (a_preferLibNtc) {
				decoded = DecodeNtcViaLibNtcInternal(a_archivePath, cacheKey, a_outError);
			} else if (a_outError) {
				*a_outError = "LibNTC disabled by settings for .ntc archive";
			}
		} else {
			decoded = DecodeRntcFileInternal(a_archivePath, cacheKey, a_preferDx12, a_outError);
		}

		std::scoped_lock cacheLock(cacheMutex);
		if (!decoded) {
			++decodeFailures;
			return nullptr;
		}
		InsertIntoCacheLocked(cacheKey, decoded);
		return decoded;
	}

	std::shared_ptr<const DecodedMaterialSet> NTCCodec::ResolveAndDecodeForTexturePath(
		std::string_view a_ddsTexturePath,
		bool a_preferLibNtc,
		bool a_preferDx12)
	{
		if (a_ddsTexturePath.empty()) {
			return nullptr;
		}

		const std::string lookupKey = NormalizeLookupKey(a_ddsTexturePath);

		// O(1) fast path: check negative cache and alias->LRU cache under a single lock.
		{
			std::scoped_lock cacheLock(cacheMutex);
			if (negativePathCache.contains(lookupKey)) {
				return nullptr;
			}
			if (const auto aliasIt = aliasToCacheKey.find(lookupKey); aliasIt != aliasToCacheKey.end()) {
				if (const auto cacheIt = lruCache.find(aliasIt->second); cacheIt != lruCache.end()) {
					lruOrder.splice(lruOrder.begin(), lruOrder, cacheIt->second.lruIt);
					++cacheHits;
					return cacheIt->second.material;
				}
			}
		}

		bool libNtcReady = false;
		{
			std::scoped_lock lock(stateMutex);
			libNtcReady = libNtc.decodeReady;
		}

		std::vector<std::filesystem::path> candidates;
		if (!BuildCandidateArchivePaths(a_ddsTexturePath, a_preferLibNtc, libNtcReady, candidates)) {
			return nullptr;
		}

		std::filesystem::path foundPath;
		std::error_code ec;
		for (const auto& cand : candidates) {
			if (std::filesystem::is_regular_file(cand, ec)) {
				foundPath = cand;
				break;
			}
		}

		if (foundPath.empty()) {
			std::scoped_lock cacheLock(cacheMutex);
			if (negativePathCache.size() >= kMaxNegativeCacheEntries) {
				negativePathCache.clear();
			}
			negativePathCache.insert(lookupKey);
			return nullptr;
		}

		std::string decodeErr;
		auto decoded = DecodeArchiveFile(foundPath, a_preferLibNtc, a_preferDx12, &decodeErr);
		if (!decoded) {
			std::scoped_lock cacheLock(cacheMutex);
			if (negativePathCache.size() >= kMaxNegativeCacheEntries) {
				negativePathCache.clear();
			}
			negativePathCache.insert(lookupKey);
			return nullptr;
		}

		{
			std::scoped_lock cacheLock(cacheMutex);
			aliasToCacheKey.insert_or_assign(lookupKey, decoded->key);
		}
		return decoded;
	}

	std::shared_ptr<const DecodedMaterialSet> NTCCodec::ResolveAndDecodeForKey(
		std::string_view a_assetKey,
		bool a_preferLibNtc,
		bool a_preferDx12)
	{
		if (a_assetKey.empty()) {
			return nullptr;
		}
		const std::string virtualPath = std::format("Data\\Textures\\NTC\\{}.dds", a_assetKey);
		return ResolveAndDecodeForTexturePath(virtualPath, a_preferLibNtc, a_preferDx12);
	}

	SelfTestResult NTCCodec::RunSyntheticSelfTest(uint32_t a_resolution, bool a_preferDx12)
	{
		const uint32_t res = std::clamp(a_resolution, 64u, 2048u);
		SelfTestResult result{};
		result.executed = true;
		result.width = res;
		result.height = res;

		// 1. Construct analytical 4-map PBR archive in memory.
		const RntcArchive generated = BuildSyntheticTestArchive(res, res);

		// 2. Round-trip through canonical binary serialization + CRC32 verification.
		std::vector<uint8_t> binaryBlob;
		std::string err;
		if (!generated.Serialize(binaryBlob, &err)) {
			result.errorMessage = err.empty() ? "Synthetic archive serialization failed" : err;
			std::scoped_lock lock(stateMutex);
			lastSelfTest = result;
			return result;
		}

		RntcArchive parsed{};
		if (!RntcArchive::Parse(binaryBlob.data(), binaryBlob.size(), parsed, &err)) {
			result.errorMessage = err.empty() ? "Synthetic archive parse/CRC verification failed" : err;
			std::scoped_lock lock(stateMutex);
			lastSelfTest = result;
			return result;
		}

		// 3. Dispatch live GPU compute decode.
		std::shared_ptr<DecodedMaterialSet> decoded;
		if (!computeDecoder.DecodeArchive(parsed, "SyntheticSelfTest", a_preferDx12, decoded, &err) || !decoded) {
			result.errorMessage = err.empty() ? "GPU RNTC decode dispatch failed" : err;
			std::scoped_lock lock(stateMutex);
			lastSelfTest = result;
			return result;
		}

		result.passed = true;
		result.backendUsed = decoded->backendUsed;
		result.mapCount = decoded->mapCount;
		result.archiveBytes = decoded->archiveBytes;
		result.equivalentBc7Bytes = decoded->equivalentBc7Bytes;
		result.uncompressedBytes = decoded->uncompressedBytes;
		result.compressionRatioVsBc7 = (decoded->archiveBytes > 0ull) ?
		                                   (static_cast<double>(decoded->equivalentBc7Bytes) / static_cast<double>(decoded->archiveBytes)) :
		                                   0.0;
		result.compressionRatioVsRaw = (decoded->archiveBytes > 0ull) ?
		                                   (static_cast<double>(decoded->uncompressedBytes) / static_cast<double>(decoded->archiveBytes)) :
		                                   0.0;
		result.decodeMs = decoded->decodeMs;
		result.decodedSet = decoded;

		// Retire any previous self-test preview safely and store the new result.
		{
			std::scoped_lock lock(stateMutex);
			if (lastSelfTest.decodedSet) {
				std::scoped_lock cacheLock(cacheMutex);
				RetireMaterialLocked(std::move(lastSelfTest.decodedSet));
			}
			lastSelfTest = result;
		}

		logger::info(
			"[NTC] Synthetic {}x{} GPU self-test PASSED ({}, {} maps, {:.2f} ms, {:.1f} KB RNTC vs {:.1f} KB BC7 = {:.2f}x)",
			result.width,
			result.height,
			result.backendUsed,
			result.mapCount,
			result.decodeMs,
			static_cast<double>(result.archiveBytes) / 1024.0,
			static_cast<double>(result.equivalentBc7Bytes) / 1024.0,
			result.compressionRatioVsBc7);

		return result;
	}

	SelfTestResult NTCCodec::GetLastSelfTestResult() const
	{
		std::scoped_lock lock(stateMutex);
		return lastSelfTest;
	}
}  // namespace ntc
