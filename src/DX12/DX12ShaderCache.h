#pragma once

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <winrt/base.h>

#include "DxcApiMinimal.h"

/** @brief Preprocessor macro passed to runtime DXC shader compilation. */
struct DX12ShaderDefine
{
	std::string name;
	std::string value;
};

/** @brief Configuration for compiling an HLSL shader into DXIL via DX12ShaderCache. */
struct DX12CompileOptions
{
	std::wstring sourcePath;
	std::string entryPoint = "main";
	std::string targetProfile = "cs_6_6";
	std::vector<DX12ShaderDefine> defines;
	std::vector<std::wstring> extraArgs;
	bool injectCapabilityDefines = true;
	bool enableDiskCache = true;
};

/** @brief Compiled DXIL shader bytecode returned by DX12ShaderCache. */
struct DX12ShaderBlob
{
	std::shared_ptr<const std::vector<uint8_t>> bytecode;
	std::string cacheKey;
	bool fromDiskCache = false;

	/** @brief Returns true when valid DXIL bytecode is present. */
	bool IsValid() const { return bytecode && !bytecode->empty(); }

	/** @brief Returns a D3D12_SHADER_BYTECODE view referencing the owned bytecode buffer. */
	D3D12_SHADER_BYTECODE GetD3D12Bytecode() const
	{
		if (!IsValid()) {
			return { nullptr, 0 };
		}
		return { bytecode->data(), bytecode->size() };
	}
};

/**
 * @brief Runtime DXC (dxcompiler.dll) HLSL-to-DXIL compiler and persistent disk cache.
 *
 * Dynamically loads dxcompiler.dll at runtime (searching plugin directory, Skyrim root, and
 * System32) and degrades gracefully with HasDXC() == false when absent. Resolves #include files
 * across Data/Shaders/ and package/Shaders/, injects DX12Bridge hardware capability defines
 * (DX12_SM66, DX12_DXR11, DX12_COOP_VEC, etc.), hashes source + transitive includes + defines
 * + profile using XXH3-128, and caches compiled DXIL containers atomically under
 * Data/ShaderCache/DX12/.
 */
class DX12ShaderCache
{
public:
	/** @brief Runtime cache and compilation counters for diagnostics. */
	struct Stats
	{
		size_t memoryEntries = 0;
		uint64_t memoryHits = 0;
		uint64_t diskHits = 0;
		uint64_t compiles = 0;
		uint64_t failures = 0;
	};

	/** @brief Returns the process-wide DX12ShaderCache singleton. */
	static DX12ShaderCache* GetSingleton();

	/**
	 * @brief Attempts to locate and load dxcompiler.dll once.
	 * @return True if DXC is available for runtime compilation, false otherwise.
	 */
	bool EnsureInitialized();

	/** @brief Releases cached DXIL blobs and unloads dynamically loaded DXC modules. */
	void Shutdown();

	/** @brief Returns true when dxcompiler.dll loaded and passed instance creation validation. */
	bool HasDXC() const;

	/** @brief Returns the UTF-8 path from which dxcompiler.dll was loaded, or empty if unavailable. */
	std::string GetDxcPath() const;

	/**
	 * @brief Compiles (or retrieves from memory/disk cache) a DXIL shader according to options.
	 * @param options Source path, entry point, target profile, defines, and cache flags.
	 * @return A DX12ShaderBlob (IsValid() == false on compile error or when DXC is unavailable).
	 */
	DX12ShaderBlob Compile(const DX12CompileOptions& options);

	/**
	 * @brief Convenience wrapper around Compile() for standard SM 6.6+ HLSL shader files.
	 * @param sourcePath Path to the HLSL source file (Data/Shaders/... or relative to shader roots).
	 * @param entryPoint HLSL entry function name (default: "main").
	 * @param targetProfile DXIL shader profile (e.g. "cs_6_6", "lib_6_6", "cs_6_9").
	 * @param defines Optional caller preprocessor defines.
	 * @return Compiled or cached DX12ShaderBlob.
	 */
	DX12ShaderBlob CompileFromFile(
		const std::wstring& sourcePath,
		const std::string& entryPoint = "main",
		const std::string& targetProfile = "cs_6_6",
		const std::vector<DX12ShaderDefine>& defines = {});

	/**
	 * @brief Creates a named D3D12 compute pipeline state object from a compiled DX12ShaderBlob.
	 * @param rootSignature Compatible D3D12 root signature.
	 * @param shaderBlob Compiled DXIL compute shader blob.
	 * @param debugName Debug name assigned via ID3D12PipelineState::SetName.
	 * @param device Optional D3D12 device (defaults to DX12Bridge::GetDevice()).
	 * @return Created ID3D12PipelineState on success, or empty com_ptr on failure.
	 */
	winrt::com_ptr<ID3D12PipelineState> CreateComputePipelineState(
		ID3D12RootSignature* rootSignature,
		const DX12ShaderBlob& shaderBlob,
		std::wstring_view debugName,
		ID3D12Device* device = nullptr);

	/**
	 * @brief Clears in-memory cached DXIL shaders and compile failure memoization, and optionally deletes Data/ShaderCache/DX12.
	 * @param deleteDisk When true, deletes cached .dxil files under Data/ShaderCache/DX12/.
	 */
	void ClearCache(bool deleteDisk = false);

	/**
	 * @brief Evicts cached DXIL entries that depend on a modified HLSL/HLSLI source file (for hot-reload).
	 * @param filePath Path of the modified shader or header file.
	 * @return True if one or more cached DX12 shaders were invalidated.
	 */
	bool InvalidateFile(const std::string& filePath);

	/** @brief Returns a snapshot of DXIL cache hit/compile/failure statistics. */
	Stats GetStats() const;

	/** @brief Returns the persistent DXIL disk cache root directory (Data/ShaderCache/DX12). */
	static std::filesystem::path GetDiskCacheDir();

private:
	DX12ShaderCache() = default;
	~DX12ShaderCache();

	DX12ShaderCache(const DX12ShaderCache&) = delete;
	DX12ShaderCache& operator=(const DX12ShaderCache&) = delete;

	struct CacheEntry
	{
		std::shared_ptr<const std::vector<uint8_t>> bytecode;
		std::vector<std::string> dependencies;
		std::filesystem::path diskPath;
	};

	bool LoadDxcLibraryLocked();
	std::filesystem::path GetDiskPathForKey(const std::string& keyHex) const;
	std::shared_ptr<const std::vector<uint8_t>> ReadDiskBlob(const std::filesystem::path& diskPath) const;
	bool WriteDiskBlobAtomic(const std::filesystem::path& diskPath, const std::vector<uint8_t>& bytes) const;
	void RegisterDependenciesLocked(const std::string& cacheKey, const std::vector<std::string>& deps);

	mutable std::mutex initMutex;
	bool initAttempted = false;
	std::atomic<bool> dxcAvailable{ false };
	HMODULE dxilModule = nullptr;
	HMODULE dxcModule = nullptr;
	DxcCreateInstanceProc dxcCreateInstance = nullptr;
	std::string loadedDxcPath;

	mutable std::mutex cacheMutex;
	std::unordered_map<std::string, CacheEntry> memoryCache;
	std::unordered_map<std::string, std::unordered_set<std::string>> dependencyToKeys;
	std::unordered_set<std::string> failedKeys;

	std::atomic<uint64_t> memoryHits{ 0 };
	std::atomic<uint64_t> diskHits{ 0 };
	std::atomic<uint64_t> compiles{ 0 };
	std::atomic<uint64_t> failures{ 0 };
};
