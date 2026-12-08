#include "DX12ShaderCache.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <format>
#include <fstream>
#include <map>
#include <set>

#include "DX12Bridge.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/ContentHash.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"

namespace
{
	constexpr std::string_view kDxilCacheFormatVersion = "ROGUE_DXIL_CACHE_V1";
	constexpr size_t kMinValidDxilBytes = 32;

	std::wstring Utf8ToWide(std::string_view text)
	{
		if (text.empty()) {
			return {};
		}
		const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
		if (needed <= 0) {
			return std::wstring(text.begin(), text.end());
		}
		std::wstring wide(static_cast<size_t>(needed), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), needed);
		return wide;
	}

	std::string NormalizeDependencyPath(const std::filesystem::path& path)
	{
		std::error_code ec;
		const auto canonical = std::filesystem::weakly_canonical(path, ec);
		const std::string utf8 = Util::PathHelpers::ToGenericUtf8(ec ? path : canonical);
		return Util::FixFilePath(utf8);
	}

	bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& outBytes)
	{
		std::ifstream ifs(path, std::ios::binary | std::ios::ate);
		if (!ifs.is_open()) {
			return false;
		}
		const std::streamsize size = ifs.tellg();
		if (size < 0) {
			return false;
		}
		ifs.seekg(0, std::ios::beg);
		outBytes.resize(static_cast<size_t>(size));
		if (size > 0 && !ifs.read(reinterpret_cast<char*>(outBytes.data()), size)) {
			outBytes.clear();
			return false;
		}
		return true;
	}

	std::vector<std::filesystem::path> BuildShaderSearchRoots(const std::filesystem::path& sourceDir)
	{
		std::vector<std::filesystem::path> roots;
		auto addUnique = [&](const std::filesystem::path& candidate) {
			if (candidate.empty()) {
				return;
			}
			std::error_code ec;
			if (!std::filesystem::is_directory(candidate, ec)) {
				return;
			}
			const auto norm = NormalizeDependencyPath(candidate);
			for (const auto& existing : roots) {
				if (NormalizeDependencyPath(existing) == norm) {
					return;
				}
			}
			roots.push_back(candidate);
		};

		addUnique(sourceDir);
		addUnique(std::filesystem::path(L"Data/Shaders"));
		addUnique(Util::PathHelpers::GetShadersRealPath());
		addUnique(std::filesystem::path(L"package/Shaders"));
		return roots;
	}

	std::filesystem::path ResolveIncludePath(
		const std::filesystem::path& includeRel,
		const std::filesystem::path& currentFileDir,
		const std::vector<std::filesystem::path>& searchRoots)
	{
		std::error_code ec;

		// Strip leading "./" or ".\\" that DXC emits for relative includes.
		std::wstring cleaned = includeRel.wstring();
		while (cleaned.starts_with(L"./") || cleaned.starts_with(L".\\")) {
			cleaned.erase(0, 2);
		}
		const std::filesystem::path relPath(cleaned);

		if (relPath.is_absolute() && std::filesystem::is_regular_file(relPath, ec)) {
			return relPath;
		}

		if (!currentFileDir.empty()) {
			const auto candidate = currentFileDir / relPath;
			if (std::filesystem::is_regular_file(candidate, ec)) {
				return candidate;
			}
		}

		for (const auto& root : searchRoots) {
			const auto candidate = root / relPath;
			if (std::filesystem::is_regular_file(candidate, ec)) {
				return candidate;
			}
		}

		// Also allow direct workspace-relative paths such as "Data/Shaders/..." or "package/Shaders/...".
		if (std::filesystem::is_regular_file(relPath, ec)) {
			return relPath;
		}

		return {};
	}

	std::filesystem::path ResolveShaderSourcePath(const std::wstring& requestedPath)
	{
		std::error_code ec;
		const std::filesystem::path raw(requestedPath);
		if (std::filesystem::is_regular_file(raw, ec)) {
			return raw;
		}

		// If caller passed "Data/Shaders/Foo.hlsl" and it isn't under CWD, try real mod Shaders or package/Shaders.
		std::wstring genericStr = raw.generic_wstring();
		std::wstring lowerStr = genericStr;
		std::transform(lowerStr.begin(), lowerStr.end(), lowerStr.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

		std::filesystem::path relativeToShaders = raw;
		if (lowerStr.starts_with(L"data/shaders/")) {
			relativeToShaders = std::filesystem::path(genericStr.substr(13));
		} else if (lowerStr.starts_with(L"package/shaders/")) {
			relativeToShaders = std::filesystem::path(genericStr.substr(16));
		}

		const auto searchRoots = BuildShaderSearchRoots({});
		for (const auto& root : searchRoots) {
			const auto candidate = root / relativeToShaders;
			if (std::filesystem::is_regular_file(candidate, ec)) {
				return candidate;
			}
		}

		return {};
	}

	/**
	 * @brief Lightweight scanner extracting #include "..." and #include <...> paths from HLSL source text.
	 */
	void ExtractIncludeDirectives(const std::vector<uint8_t>& bytes, std::vector<std::string>& outIncludes)
	{
		const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		size_t pos = 0;
		bool inBlockComment = false;

		while (pos < text.size()) {
			size_t lineEnd = text.find('\n', pos);
			if (lineEnd == std::string_view::npos) {
				lineEnd = text.size();
			}
			std::string_view line = text.substr(pos, lineEnd - pos);
			pos = (lineEnd < text.size()) ? (lineEnd + 1) : text.size();

			// Track multi-line block comments coarsely across lines.
			if (inBlockComment) {
				const size_t closePos = line.find("*/");
				if (closePos == std::string_view::npos) {
					continue;
				}
				line.remove_prefix(closePos + 2);
				inBlockComment = false;
			}

			size_t i = 0;
			while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) {
				++i;
			}

			if (i + 1 < line.size() && line[i] == '/' && line[i + 1] == '*') {
				const size_t closePos = line.find("*/", i + 2);
				if (closePos == std::string_view::npos) {
					inBlockComment = true;
					continue;
				}
				i = closePos + 2;
				while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
					++i;
				}
			}

			if (i >= line.size() || line[i] != '#') {
				continue;
			}
			++i;
			while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
				++i;
			}

			constexpr std::string_view kInclude = "include";
			if (line.size() - i < kInclude.size() || line.substr(i, kInclude.size()) != kInclude) {
				continue;
			}
			i += kInclude.size();
			while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
				++i;
			}
			if (i >= line.size()) {
				continue;
			}

			const char openDelim = line[i];
			char closeDelim = '\0';
			if (openDelim == '"') {
				closeDelim = '"';
			} else if (openDelim == '<') {
				closeDelim = '>';
			} else {
				continue;
			}

			++i;
			const size_t closePos = line.find(closeDelim, i);
			if (closePos != std::string_view::npos && closePos > i) {
				outIncludes.emplace_back(line.substr(i, closePos - i));
			}
		}
	}

	/**
	 * @brief Recursively collects the source file and all transitively reachable #include files for cache hashing.
	 */
	void CollectTransitiveFiles(
		const std::filesystem::path& rootFile,
		const std::vector<std::filesystem::path>& searchRoots,
		std::map<std::string, std::vector<uint8_t>>& outFileContents)
	{
		std::vector<std::filesystem::path> stack;
		stack.push_back(rootFile);

		while (!stack.empty()) {
			const auto current = std::move(stack.back());
			stack.pop_back();

			const std::string normKey = NormalizeDependencyPath(current);
			if (outFileContents.contains(normKey)) {
				continue;
			}

			std::vector<uint8_t> bytes;
			if (!ReadFileBytes(current, bytes)) {
				continue;
			}

			std::vector<std::string> directIncludes;
			ExtractIncludeDirectives(bytes, directIncludes);

			outFileContents.emplace(normKey, std::move(bytes));

			const auto currentDir = current.parent_path();
			for (const auto& inc : directIncludes) {
				const auto resolved = ResolveIncludePath(Utf8ToWide(inc), currentDir, searchRoots);
				if (!resolved.empty()) {
					stack.push_back(resolved);
				}
			}
		}
	}

	/**
	 * @brief Custom IDxcIncludeHandler resolving #include directives across Data/Shaders/ and package/Shaders/.
	 */
	class DX12IncludeHandler final : public IDxcIncludeHandler
	{
	public:
		DX12IncludeHandler(IDxcUtils* a_utils, std::filesystem::path a_sourceDir, std::vector<std::filesystem::path> a_searchRoots) :
			utils(a_utils), sourceDir(std::move(a_sourceDir)), searchRoots(std::move(a_searchRoots))
		{
			if (utils) {
				utils->AddRef();
			}
		}

		~DX12IncludeHandler()
		{
			if (utils) {
				utils->Release();
				utils = nullptr;
			}
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_ppvObject) override
		{
			if (!a_ppvObject) {
				return E_POINTER;
			}
			if (a_riid == __uuidof(IUnknown) || a_riid == __uuidof(IDxcIncludeHandler)) {
				*a_ppvObject = static_cast<IDxcIncludeHandler*>(this);
				AddRef();
				return S_OK;
			}
			*a_ppvObject = nullptr;
			return E_NOINTERFACE;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return refCount.fetch_add(1, std::memory_order_relaxed) + 1;
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG remaining = refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (remaining == 0) {
				delete this;
			}
			return remaining;
		}

		HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR a_filename, IDxcBlob** a_ppIncludeSource) override
		{
			if (!a_ppIncludeSource) {
				return E_POINTER;
			}
			*a_ppIncludeSource = nullptr;

			if (!a_filename || !utils) {
				return E_INVALIDARG;
			}

			const auto resolved = ResolveIncludePath(std::filesystem::path(a_filename), sourceDir, searchRoots);
			if (resolved.empty()) {
				return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
			}

			std::vector<uint8_t> bytes;
			if (!ReadFileBytes(resolved, bytes)) {
				return E_FAIL;
			}

			const std::string norm = NormalizeDependencyPath(resolved);
			if (includedSet.insert(norm).second) {
				includedPaths.push_back(norm);
			}

			winrt::com_ptr<IDxcBlobEncoding> blob;
			const HRESULT hr = utils->CreateBlob(
				bytes.empty() ? "" : reinterpret_cast<const void*>(bytes.data()),
				static_cast<UINT32>(bytes.size()),
				DXC_CP_UTF8,
				blob.put());
			if (FAILED(hr) || !blob) {
				return FAILED(hr) ? hr : E_FAIL;
			}

			*a_ppIncludeSource = blob.detach();
			return S_OK;
		}

		const std::vector<std::string>& GetIncludedPaths() const { return includedPaths; }

	private:
		std::atomic<ULONG> refCount{ 1 };
		IDxcUtils* utils = nullptr;
		std::filesystem::path sourceDir;
		std::vector<std::filesystem::path> searchRoots;
		std::unordered_set<std::string> includedSet;
		std::vector<std::string> includedPaths;
	};

	std::vector<DX12ShaderDefine> BuildEffectiveDefines(const DX12CompileOptions& options)
	{
		std::vector<DX12ShaderDefine> result;
		result.reserve(options.defines.size() + 16);

		auto addUnique = [&](std::string_view name, std::string_view value) {
			if (name.empty()) {
				return;
			}
			for (const auto& existing : result) {
				if (existing.name == name) {
					return;
				}
			}
			result.push_back({ std::string(name), std::string(value) });
		};

		for (const auto& def : options.defines) {
			addUnique(def.name, def.value);
		}

		addUnique("WINPC", "1");
		addUnique("DX12", "1");

		const std::string lowerProfile = Util::ToLower(options.targetProfile);
		if (lowerProfile.starts_with("cs_")) {
			addUnique("COMPUTESHADER", "1");
		} else if (lowerProfile.starts_with("ps_")) {
			addUnique("PSHADER", "1");
		} else if (lowerProfile.starts_with("vs_")) {
			addUnique("VSHADER", "1");
		} else if (lowerProfile.starts_with("lib_")) {
			addUnique("LIBSHADER", "1");
		}

		if (options.injectCapabilityDefines) {
			const auto& caps = DX12Bridge::GetSingleton()->GetCapabilities();
			if (caps.sm66) {
				addUnique("DX12_SM66", "1");
			}
			if (caps.maxShaderModel >= 0x67) {
				addUnique("DX12_SM67", "1");
			}
			if (caps.maxShaderModel >= 0x68) {
				addUnique("DX12_SM68", "1");
			}
			if (caps.maxShaderModel >= 0x69) {
				addUnique("DX12_SM69", "1");
			}
			if (caps.dxr11) {
				addUnique("DX12_DXR11", "1");
			}
			if (caps.coopVec) {
				addUnique("DX12_COOP_VEC", "1");
			}
			if (caps.asyncCompute) {
				addUnique("DX12_ASYNC_COMPUTE", "1");
			}
		}

		if (globals::state) {
			if (auto globalDefines = globals::state->GetDefines(); globalDefines && !globalDefines->empty()) {
				for (const auto& [name, val] : *globalDefines) {
					addUnique(name, val);
				}
			}
		}

		std::sort(result.begin(), result.end(), [](const DX12ShaderDefine& a, const DX12ShaderDefine& b) {
			return a.name < b.name;
		});
		return result;
	}

	std::string ComputeCacheKey(
		const DX12CompileOptions& options,
		const std::vector<DX12ShaderDefine>& effectiveDefines,
		bool debugCompile,
		const std::map<std::string, std::vector<uint8_t>>& fileContents)
	{
		Util::ContentHash::Hash128 key = Util::ContentHash::HashString(kDxilCacheFormatVersion);

		auto mixString = [&](std::string_view text) {
			key = Util::ContentHash::CombineHashes(key, Util::ContentHash::HashString(text));
		};

		mixString(options.entryPoint);
		mixString(Util::ToLower(options.targetProfile));
		mixString(debugCompile ? "DEBUG=1" : "DEBUG=0");

		for (const auto& def : effectiveDefines) {
			mixString(def.name);
			mixString("=");
			mixString(def.value);
		}

		for (const auto& arg : options.extraArgs) {
			mixString(Util::WStringToString(arg));
		}

		for (const auto& [normPath, bytes] : fileContents) {
			mixString(normPath);
			if (!bytes.empty()) {
				key = Util::ContentHash::CombineHashes(key, Util::ContentHash::HashBytes(bytes.data(), bytes.size()));
			}
		}

		return key.ToHex();
	}

	std::filesystem::path GetExecutableDirectory()
	{
		wchar_t exePath[MAX_PATH]{};
		const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
		if (len == 0 || len >= MAX_PATH) {
			return {};
		}
		return std::filesystem::path(exePath).parent_path();
	}

	bool IsValidDxilContainer(const std::vector<uint8_t>& bytes)
	{
		return bytes.size() >= kMinValidDxilBytes && std::memcmp(bytes.data(), "DXBC", 4) == 0;
	}
}

DX12ShaderCache* DX12ShaderCache::GetSingleton()
{
	static DX12ShaderCache instance;
	return &instance;
}

DX12ShaderCache::~DX12ShaderCache()
{
	// Avoid calling FreeLibrary inside C++ static destruction during DLL_PROCESS_DETACH.
	if (globals::game::quitGame.load(std::memory_order_relaxed)) {
		return;
	}
	Shutdown();
}

bool DX12ShaderCache::EnsureInitialized()
{
	if (dxcAvailable.load(std::memory_order_acquire)) {
		return true;
	}

	std::scoped_lock lock(initMutex);
	if (initAttempted) {
		return dxcAvailable.load(std::memory_order_acquire);
	}
	initAttempted = true;
	return LoadDxcLibraryLocked();
}

void DX12ShaderCache::Shutdown()
{
	ClearCache(false);

	std::scoped_lock lock(initMutex);
	dxcAvailable.store(false, std::memory_order_release);
	dxcCreateInstance = nullptr;
	loadedDxcPath.clear();
	initAttempted = false;

	if (dxcModule) {
		FreeLibrary(dxcModule);
		dxcModule = nullptr;
	}
	if (dxilModule) {
		FreeLibrary(dxilModule);
		dxilModule = nullptr;
	}
}

bool DX12ShaderCache::HasDXC() const
{
	return dxcAvailable.load(std::memory_order_acquire);
}

std::string DX12ShaderCache::GetDxcPath() const
{
	std::scoped_lock lock(initMutex);
	return loadedDxcPath;
}

std::filesystem::path DX12ShaderCache::GetDiskCacheDir()
{
	return std::filesystem::path(L"Data") / L"ShaderCache" / L"DX12";
}

bool DX12ShaderCache::LoadDxcLibraryLocked()
{
	std::vector<std::filesystem::path> candidateDirs;
	auto addDir = [&](const std::filesystem::path& dir) {
		if (!dir.empty()) {
			candidateDirs.push_back(dir);
		}
	};

	const auto modulePath = Util::PathHelpers::GetCurrentModuleRealPath();
	if (!modulePath.empty()) {
		addDir(modulePath.parent_path());
		addDir(modulePath.parent_path() / L"CommunityShaders");
	}
	addDir(std::filesystem::path(L"Data/SKSE/Plugins/CommunityShaders"));
	addDir(std::filesystem::path(L"Data/SKSE/Plugins"));
	addDir(std::filesystem::path(L"Data/Shaders/DX12"));
	addDir(GetExecutableDirectory());
	addDir(std::filesystem::current_path());

	std::error_code ec;
	for (const auto& dir : candidateDirs) {
		const auto dxcCandidate = dir / L"dxcompiler.dll";
		if (!std::filesystem::is_regular_file(dxcCandidate, ec)) {
			continue;
		}

		// Pre-load sibling dxil.dll when present so DXC uses its matching validator/signer.
		const auto dxilCandidate = dir / L"dxil.dll";
		if (std::filesystem::is_regular_file(dxilCandidate, ec)) {
			dxilModule = LoadLibraryW(dxilCandidate.c_str());
		}

		dxcModule = LoadLibraryW(dxcCandidate.c_str());
		if (dxcModule) {
			loadedDxcPath = Util::PathHelpers::ToUtf8(dxcCandidate);
			break;
		}
		if (dxilModule) {
			FreeLibrary(dxilModule);
			dxilModule = nullptr;
		}
	}

	// Final fallback: search standard Windows loader paths (Skyrim root, System32, PATH).
	if (!dxcModule) {
		dxilModule = LoadLibraryW(L"dxil.dll");
		dxcModule = LoadLibraryW(L"dxcompiler.dll");
		if (dxcModule) {
			wchar_t resolvedBuf[MAX_PATH]{};
			const DWORD len = GetModuleFileNameW(dxcModule, resolvedBuf, MAX_PATH);
			if (len > 0 && len < MAX_PATH) {
				loadedDxcPath = Util::PathHelpers::ToUtf8(std::filesystem::path(resolvedBuf));
			} else {
				loadedDxcPath = "dxcompiler.dll";
			}
		} else if (dxilModule) {
			FreeLibrary(dxilModule);
			dxilModule = nullptr;
		}
	}

	if (!dxcModule) {
		logger::info("[DX12ShaderCache] dxcompiler.dll not found in plugin directory, Skyrim root, or System32; runtime DXIL compilation disabled (graceful fallback)");
		return false;
	}

	dxcCreateInstance = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dxcModule, "DxcCreateInstance"));
	if (!dxcCreateInstance) {
		logger::warn("[DX12ShaderCache] Loaded '{}' but DxcCreateInstance export is missing; disabling DXC", loadedDxcPath);
		FreeLibrary(dxcModule);
		dxcModule = nullptr;
		if (dxilModule) {
			FreeLibrary(dxilModule);
			dxilModule = nullptr;
		}
		loadedDxcPath.clear();
		return false;
	}

	// Smoke-test COM interface creation to verify ABI compatibility before exposing DXC as available.
	// Scope the COM pointers inside a block so both are released before any FreeLibrary() call on failure.
	HRESULT hrUtils = E_FAIL;
	HRESULT hrCompiler = E_FAIL;
	bool probeOk = false;
	{
		winrt::com_ptr<IDxcUtils> probeUtils;
		winrt::com_ptr<IDxcCompiler3> probeCompiler;
		hrUtils = dxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(probeUtils.put()));
		hrCompiler = dxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(probeCompiler.put()));
		probeOk = SUCCEEDED(hrUtils) && probeUtils != nullptr && SUCCEEDED(hrCompiler) && probeCompiler != nullptr;
	}
	if (!probeOk) {
		logger::warn(
			"[DX12ShaderCache] DxcCreateInstance probe failed (utils=0x{:08X}, compiler=0x{:08X}); disabling DXC",
			static_cast<uint32_t>(hrUtils),
			static_cast<uint32_t>(hrCompiler));
		dxcCreateInstance = nullptr;
		FreeLibrary(dxcModule);
		dxcModule = nullptr;
		if (dxilModule) {
			FreeLibrary(dxilModule);
			dxilModule = nullptr;
		}
		loadedDxcPath.clear();
		return false;
	}

	dxcAvailable.store(true, std::memory_order_release);
	logger::info("[DX12ShaderCache] Runtime DXC ready via '{}'", loadedDxcPath);
	return true;
}

DX12ShaderBlob DX12ShaderCache::CompileFromFile(
	const std::wstring& a_sourcePath,
	const std::string& a_entryPoint,
	const std::string& a_targetProfile,
	const std::vector<DX12ShaderDefine>& a_defines)
{
	DX12CompileOptions opts{};
	opts.sourcePath = a_sourcePath;
	opts.entryPoint = a_entryPoint;
	opts.targetProfile = a_targetProfile;
	opts.defines = a_defines;
	return Compile(opts);
}

DX12ShaderBlob DX12ShaderCache::Compile(const DX12CompileOptions& a_options)
{
	DX12ShaderBlob result{};

	const std::filesystem::path resolvedSource = ResolveShaderSourcePath(a_options.sourcePath);
	if (resolvedSource.empty()) {
		logger::error("[DX12ShaderCache] Shader source not found: {}", Util::WStringToString(a_options.sourcePath));
		failures.fetch_add(1, std::memory_order_relaxed);
		return result;
	}

	const auto sourceDir = resolvedSource.parent_path();
	const auto searchRoots = BuildShaderSearchRoots(sourceDir);

	std::map<std::string, std::vector<uint8_t>> transitiveFiles;
	CollectTransitiveFiles(resolvedSource, searchRoots, transitiveFiles);

	const std::string sourceNormKey = NormalizeDependencyPath(resolvedSource);
	const auto sourceIt = transitiveFiles.find(sourceNormKey);
	if (sourceIt == transitiveFiles.end()) {
		logger::error("[DX12ShaderCache] Failed to read shader source '{}'", Util::PathHelpers::ToUtf8(resolvedSource));
		failures.fetch_add(1, std::memory_order_relaxed);
		return result;
	}

	const bool debugCompile = SIE::ShaderCache::IsDebugCompile();
	const auto effectiveDefines = BuildEffectiveDefines(a_options);
	const std::string cacheKey = ComputeCacheKey(a_options, effectiveDefines, debugCompile, transitiveFiles);
	result.cacheKey = cacheKey;

	// 1. Check in-memory cache and failure memoization.
	{
		std::scoped_lock lock(cacheMutex);
		if (const auto it = memoryCache.find(cacheKey); it != memoryCache.end()) {
			memoryHits.fetch_add(1, std::memory_order_relaxed);
			result.bytecode = it->second.bytecode;
			return result;
		}
		if (failedKeys.contains(cacheKey)) {
			return result;
		}
	}

	std::vector<std::string> dependencyPaths;
	dependencyPaths.reserve(transitiveFiles.size());
	for (const auto& [depPath, _] : transitiveFiles) {
		dependencyPaths.push_back(depPath);
	}

	const auto diskPath = GetDiskPathForKey(cacheKey);

	// 2. Check persistent disk cache (works even before or without invoking dxcompiler.dll).
	if (a_options.enableDiskCache) {
		if (auto diskBlob = ReadDiskBlob(diskPath)) {
			diskHits.fetch_add(1, std::memory_order_relaxed);
			{
				std::scoped_lock lock(cacheMutex);
				CacheEntry entry{};
				entry.bytecode = diskBlob;
				entry.dependencies = dependencyPaths;
				entry.diskPath = diskPath;
				memoryCache.insert_or_assign(cacheKey, std::move(entry));
				RegisterDependenciesLocked(cacheKey, dependencyPaths);
			}
			result.bytecode = std::move(diskBlob);
			result.fromDiskCache = true;
			return result;
		}
	}

	// 3. Compile via runtime dxcompiler.dll.
	if (!EnsureInitialized() || !dxcCreateInstance) {
		return result;
	}

	winrt::com_ptr<IDxcUtils> utils;
	winrt::com_ptr<IDxcCompiler3> compiler;
	if (FAILED(dxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.put()))) || !utils ||
		FAILED(dxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.put()))) || !compiler) {
		logger::error("[DX12ShaderCache] Failed to instantiate per-compile DXC interfaces for '{}'", Util::PathHelpers::ToUtf8(resolvedSource));
		failures.fetch_add(1, std::memory_order_relaxed);
		return result;
	}

	// Create custom include handler resolving Data/Shaders/ and package/Shaders/.
	winrt::com_ptr<DX12IncludeHandler> includeHandler;
	includeHandler.attach(new DX12IncludeHandler(utils.get(), sourceDir, searchRoots));

	// Build DXC command-line arguments.
	std::vector<std::wstring> argStorage;
	argStorage.reserve(32 + effectiveDefines.size() * 2 + a_options.extraArgs.size() + searchRoots.size() * 2);

	argStorage.push_back(resolvedSource.wstring());
	argStorage.push_back(L"-E");
	argStorage.push_back(Utf8ToWide(a_options.entryPoint));
	argStorage.push_back(L"-T");
	argStorage.push_back(Utf8ToWide(a_options.targetProfile));

	if (debugCompile) {
		argStorage.push_back(L"-Zi");
		argStorage.push_back(L"-Od");
		argStorage.push_back(L"-Qembed_debug");
	} else {
		argStorage.push_back(L"-O3");
		argStorage.push_back(L"-Qstrip_reflect");
	}

	for (const auto& root : searchRoots) {
		argStorage.push_back(L"-I");
		argStorage.push_back(root.wstring());
	}

	for (const auto& def : effectiveDefines) {
		argStorage.push_back(L"-D");
		if (def.value.empty()) {
			argStorage.push_back(Utf8ToWide(def.name));
		} else {
			argStorage.push_back(Utf8ToWide(std::format("{}={}", def.name, def.value)));
		}
	}

	for (const auto& extra : a_options.extraArgs) {
		if (!extra.empty()) {
			argStorage.push_back(extra);
		}
	}

	std::vector<LPCWSTR> rawArgs;
	rawArgs.reserve(argStorage.size());
	for (const auto& arg : argStorage) {
		rawArgs.push_back(arg.c_str());
	}

	const auto& sourceBytes = sourceIt->second;
	DxcBuffer sourceBuffer{};
	sourceBuffer.Ptr = sourceBytes.empty() ? "" : reinterpret_cast<const void*>(sourceBytes.data());
	sourceBuffer.Size = sourceBytes.size();
	sourceBuffer.Encoding = DXC_CP_UTF8;

	winrt::com_ptr<IDxcResult> compileResult;
	const HRESULT compileHr = compiler->Compile(
		&sourceBuffer,
		rawArgs.data(),
		static_cast<UINT32>(rawArgs.size()),
		includeHandler.get(),
		IID_PPV_ARGS(compileResult.put()));

	auto recordFailure = [&]() {
		failures.fetch_add(1, std::memory_order_relaxed);
		std::scoped_lock lock(cacheMutex);
		failedKeys.insert(cacheKey);
	};

	if (FAILED(compileHr) || !compileResult) {
		logger::error(
			"[DX12ShaderCache] IDxcCompiler3::Compile failed for '{}:{}' ({}) (HRESULT: 0x{:08X})",
			Util::PathHelpers::ToUtf8(resolvedSource),
			a_options.entryPoint,
			a_options.targetProfile,
			static_cast<uint32_t>(compileHr));
		recordFailure();
		return result;
	}

	winrt::com_ptr<IDxcBlobUtf8> errors;
	if (compileResult->HasOutput(DXC_OUT_ERRORS)) {
		compileResult->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(errors.put()), nullptr);
	}

	HRESULT statusHr = S_OK;
	compileResult->GetStatus(&statusHr);
	if (FAILED(statusHr)) {
		const char* errText = (errors && errors->GetStringPointer() && errors->GetStringLength() > 0) ?
		                          errors->GetStringPointer() :
		                          "Unknown DXC compilation error";
		logger::error(
			"[DX12ShaderCache] DXC compile error for '{}:{}' ({}):\n{}",
			Util::PathHelpers::ToUtf8(resolvedSource),
			a_options.entryPoint,
			a_options.targetProfile,
			errText);
		recordFailure();
		return result;
	}

	if (errors && errors->GetStringPointer() && errors->GetStringLength() > 0) {
		logger::debug(
			"[DX12ShaderCache] DXC warnings for '{}:{}' ({}):\n{}",
			Util::PathHelpers::ToUtf8(resolvedSource),
			a_options.entryPoint,
			a_options.targetProfile,
			errors->GetStringPointer());
	}

	winrt::com_ptr<IDxcBlob> objectBlob;
	if (!compileResult->HasOutput(DXC_OUT_OBJECT) ||
		FAILED(compileResult->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(objectBlob.put()), nullptr)) ||
		!objectBlob || !objectBlob->GetBufferPointer() || objectBlob->GetBufferSize() == 0) {
		logger::error(
			"[DX12ShaderCache] DXC produced no DXIL object output for '{}:{}' ({})",
			Util::PathHelpers::ToUtf8(resolvedSource),
			a_options.entryPoint,
			a_options.targetProfile);
		recordFailure();
		return result;
	}

	const auto* rawPtr = static_cast<const uint8_t*>(objectBlob->GetBufferPointer());
	auto bytecode = std::make_shared<std::vector<uint8_t>>(rawPtr, rawPtr + objectBlob->GetBufferSize());

	// Merge any dynamically resolved includes from the DXC include handler into dependency tracking.
	for (const auto& incPath : includeHandler->GetIncludedPaths()) {
		if (std::ranges::find(dependencyPaths, incPath) == dependencyPaths.end()) {
			dependencyPaths.push_back(incPath);
		}
	}

	if (a_options.enableDiskCache) {
		WriteDiskBlobAtomic(diskPath, *bytecode);
	}

	compiles.fetch_add(1, std::memory_order_relaxed);
	{
		std::scoped_lock lock(cacheMutex);
		CacheEntry entry{};
		entry.bytecode = bytecode;
		entry.dependencies = dependencyPaths;
		entry.diskPath = diskPath;
		memoryCache.insert_or_assign(cacheKey, std::move(entry));
		RegisterDependenciesLocked(cacheKey, dependencyPaths);
	}

	result.bytecode = std::move(bytecode);
	result.fromDiskCache = false;
	return result;
}

winrt::com_ptr<ID3D12PipelineState> DX12ShaderCache::CreateComputePipelineState(
	ID3D12RootSignature* a_rootSignature,
	const DX12ShaderBlob& a_shaderBlob,
	std::wstring_view a_debugName,
	ID3D12Device* a_device)
{
	winrt::com_ptr<ID3D12PipelineState> pso;
	ID3D12Device* device = a_device ? a_device : DX12Bridge::GetSingleton()->GetDevice();
	if (!device || !a_rootSignature || !a_shaderBlob.IsValid()) {
		return pso;
	}

	D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = a_rootSignature;
	psoDesc.CS = a_shaderBlob.GetD3D12Bytecode();

	const HRESULT hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pso.put()));
	if (FAILED(hr) || !pso) {
		logger::error("[DX12ShaderCache] CreateComputePipelineState failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return {};
	}

	if (!a_debugName.empty()) {
		std::wstring ownedName(a_debugName);
		pso->SetName(ownedName.c_str());
	}
	return pso;
}

void DX12ShaderCache::ClearCache(bool a_deleteDisk)
{
	{
		std::scoped_lock lock(cacheMutex);
		memoryCache.clear();
		dependencyToKeys.clear();
		failedKeys.clear();
	}

	if (a_deleteDisk) {
		std::error_code ec;
		const auto cacheDir = GetDiskCacheDir();
		if (std::filesystem::exists(cacheDir, ec)) {
			std::filesystem::remove_all(cacheDir, ec);
			if (ec) {
				logger::warn("[DX12ShaderCache] Failed to delete disk cache '{}': {}", Util::PathHelpers::ToUtf8(cacheDir), ec.message());
			} else {
				logger::info("[DX12ShaderCache] Deleted DXIL disk cache '{}'", Util::PathHelpers::ToUtf8(cacheDir));
			}
		}
	}
}

bool DX12ShaderCache::InvalidateFile(const std::string& a_filePath)
{
	if (a_filePath.empty()) {
		return false;
	}

	const std::string normalizedQuery = Util::FixFilePath(a_filePath);
	std::vector<std::filesystem::path> diskPathsToRemove;
	size_t evictedCount = 0;

	const auto matchesPathSuffix = [](std::string_view full, std::string_view suffix) {
		if (full == suffix) {
			return true;
		}
		return full.size() > suffix.size() && full.ends_with(suffix) && full[full.size() - suffix.size() - 1] == '/';
	};

	{
		std::scoped_lock lock(cacheMutex);
		std::unordered_set<std::string> keysToEvict;

		for (const auto& [depPath, keys] : dependencyToKeys) {
			if (matchesPathSuffix(depPath, normalizedQuery) || matchesPathSuffix(normalizedQuery, depPath)) {
				keysToEvict.insert(keys.begin(), keys.end());
			}
		}

		if (keysToEvict.empty()) {
			failedKeys.clear();
			return false;
		}

		for (const auto& key : keysToEvict) {
			if (const auto it = memoryCache.find(key); it != memoryCache.end()) {
				if (!it->second.diskPath.empty()) {
					diskPathsToRemove.push_back(it->second.diskPath);
				}
				for (const auto& dep : it->second.dependencies) {
					if (auto depIt = dependencyToKeys.find(dep); depIt != dependencyToKeys.end()) {
						depIt->second.erase(key);
						if (depIt->second.empty()) {
							dependencyToKeys.erase(depIt);
						}
					}
				}
				memoryCache.erase(it);
				++evictedCount;
			}
			failedKeys.erase(key);
		}
		failedKeys.clear();
	}

	for (const auto& diskPath : diskPathsToRemove) {
		std::error_code ec;
		std::filesystem::remove(diskPath, ec);
	}

	if (evictedCount > 0) {
		logger::debug("[DX12ShaderCache] Invalidated {} cached DXIL shader(s) for '{}'", evictedCount, a_filePath);
		return true;
	}
	return false;
}

DX12ShaderCache::Stats DX12ShaderCache::GetStats() const
{
	Stats s{};
	{
		std::scoped_lock lock(cacheMutex);
		s.memoryEntries = memoryCache.size();
	}
	s.memoryHits = memoryHits.load(std::memory_order_relaxed);
	s.diskHits = diskHits.load(std::memory_order_relaxed);
	s.compiles = compiles.load(std::memory_order_relaxed);
	s.failures = failures.load(std::memory_order_relaxed);
	return s;
}

std::filesystem::path DX12ShaderCache::GetDiskPathForKey(const std::string& a_keyHex) const
{
	const std::string shard = a_keyHex.size() >= 2 ? a_keyHex.substr(0, 2) : "00";
	return GetDiskCacheDir() / shard / (a_keyHex + ".dxil");
}

std::shared_ptr<const std::vector<uint8_t>> DX12ShaderCache::ReadDiskBlob(const std::filesystem::path& a_diskPath) const
{
	std::error_code ec;
	if (!std::filesystem::is_regular_file(a_diskPath, ec)) {
		return nullptr;
	}

	auto bytes = std::make_shared<std::vector<uint8_t>>();
	if (!ReadFileBytes(a_diskPath, *bytes) || !IsValidDxilContainer(*bytes)) {
		std::filesystem::remove(a_diskPath, ec);
		return nullptr;
	}
	return bytes;
}

bool DX12ShaderCache::WriteDiskBlobAtomic(const std::filesystem::path& a_diskPath, const std::vector<uint8_t>& a_bytes) const
{
	if (!IsValidDxilContainer(a_bytes)) {
		return false;
	}

	std::error_code ec;
	std::filesystem::create_directories(a_diskPath.parent_path(), ec);
	if (ec) {
		return false;
	}

	static std::atomic<uint64_t> tempCounter{ 0 };
	auto tmpPath = a_diskPath;
	tmpPath += std::format(".{}.tmp", tempCounter.fetch_add(1, std::memory_order_relaxed));

	{
		std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
		if (!ofs.is_open()) {
			return false;
		}
		ofs.write(reinterpret_cast<const char*>(a_bytes.data()), static_cast<std::streamsize>(a_bytes.size()));
		if (!ofs.good()) {
			ofs.close();
			std::filesystem::remove(tmpPath, ec);
			return false;
		}
	}

	std::filesystem::rename(tmpPath, a_diskPath, ec);
	if (ec) {
		std::filesystem::remove(a_diskPath, ec);
		ec.clear();
		std::filesystem::rename(tmpPath, a_diskPath, ec);
		if (ec) {
			std::filesystem::remove(tmpPath, ec);
			return false;
		}
	}

	return true;
}

void DX12ShaderCache::RegisterDependenciesLocked(const std::string& a_cacheKey, const std::vector<std::string>& a_deps)
{
	for (const auto& dep : a_deps) {
		dependencyToKeys[dep].insert(a_cacheKey);
	}
}
