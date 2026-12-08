#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "NTCComputeDecoder.h"
#include "NTCFormat.h"

namespace ntc
{
	/** @brief Snapshot of dynamically probed NTC backends and DX12 hardware capabilities. */
	struct BackendStatus
	{
		bool initialized = false;
		bool libNtcLoaded = false;
		bool libNtcDecodeReady = false;
		uint32_t libNtcExportCount = 0u;
		std::string libNtcPath;
		std::string libNtcVersion;

		bool d3d11DecoderReady = false;
		bool dx12Ready = false;
		bool dx12Sm66 = false;
		bool dx12CoopVec = false;
		bool dxcAvailable = false;
		bool dx12DecoderReady = false;
		uint32_t maxShaderModel = 0u;
		std::string adapterName;

		std::string activeBackendLabel;
	};

	/** @brief Live runtime telemetry counters for Neural Texture Compression. */
	struct Telemetry
	{
		uint64_t decodedMaterialsTotal = 0ull;
		uint64_t cachedMaterialCount = 0ull;
		uint64_t cacheHits = 0ull;
		uint64_t cacheMisses = 0ull;
		uint64_t evictionCount = 0ull;
		uint64_t decodeFailures = 0ull;
		uint64_t negativeCacheEntries = 0ull;
		uint64_t truePbrInterceptHits = 0ull;
		uint64_t streamLodInterceptHits = 0ull;

		uint64_t cachedVramBytes = 0ull;
		uint64_t maxCacheVramBytes = 512ull * 1024ull * 1024ull;
		uint64_t totalArchiveDiskBytes = 0ull;
		uint64_t totalEquivalentBc7Bytes = 0ull;
		uint64_t totalUncompressedBytes = 0ull;
		uint64_t diskBytesSaved = 0ull;
		uint64_t vramBytesSaved = 0ull;

		double avgDecodeMs = 0.0;
		double lastDecodeMs = 0.0;
	};

	/** @brief Result of running the in-game built-in synthetic .rntc GPU decode self-test. */
	struct SelfTestResult
	{
		bool executed = false;
		bool passed = false;
		std::string errorMessage;
		std::string backendUsed;
		uint32_t width = 0u;
		uint32_t height = 0u;
		uint32_t mapCount = 0u;
		uint64_t archiveBytes = 0ull;
		uint64_t equivalentBc7Bytes = 0ull;
		uint64_t uncompressedBytes = 0ull;
		double compressionRatioVsBc7 = 0.0;
		double compressionRatioVsRaw = 0.0;
		double decodeMs = 0.0;
		std::shared_ptr<DecodedMaterialSet> decodedSet;
	};

	/**
	 * @brief Process-wide Neural Texture Compression codec service.
	 *
	 * Manages:
	 *  - Optional runtime LoadLibraryW("ntc.dll" / "libntc.dll") adapter for NVIDIA RTXNTC .ntc archives
	 *    (zero static linkage; graceful fallback when absent) and DX12Bridge Cooperative Vector capability probing.
	 *  - Built-in GPL-3.0 clean-room GPU .rntc compute decoder (D3D11 SM 5.0 + optional DX12 SM 6.6).
	 *  - Thread-safe VRAM-bounded LRU decode cache with multi-frame deferred GPU resource retirement.
	 *  - Fast O(1) negative path cache so TruePBR and StreamLOD checks incur zero disk overhead when no archive exists.
	 */
	class NTCCodec
	{
	public:
		/** @brief Returns the process-wide NTCCodec singleton. */
		static NTCCodec* GetSingleton();

		/** @brief Probes LibNTC + DX12Bridge capabilities and initializes the GPU RNTC compute decoder. */
		bool Initialize();

		/** @brief Releases cached decoded textures, GPU pipelines, and any dynamically loaded LibNTC DLL. */
		void Shutdown();

		/** @brief Re-probes DX12/DXC/LibNTC availability (e.g. after DX12Bridge initializes). */
		void RefreshBackendCapabilities();

		/** @brief Advances the deferred retirement ring once per frame so evicted GPU SRVs release safely. */
		void OnFrameBegin();

		/** @brief Drops compiled D3D11/DX12 decoder shaders so they recompile cleanly on next decode. */
		void ClearShaderCache();

		/** @brief Updates the LRU decoded texture cache VRAM ceiling in megabytes (clamped 64..4096 MB). */
		void SetMaxCacheVramMB(uint32_t a_maxVramMB);

		/** @brief Evicts all cached decoded materials (safely deferred) and clears the negative path cache. */
		void ClearCache();

		/** @brief Clears only the negative file-lookup cache so newly added .rntc/.ntc archives are discovered. */
		void ClearNegativeCache();

		/** @brief Returns a thread-safe snapshot of active backend capabilities and LibNTC status. */
		BackendStatus GetBackendStatus(bool a_preferLibNtc = true, bool a_preferDx12 = true) const;

		/** @brief Returns a thread-safe snapshot of live decode, cache, disk, and VRAM telemetry. */
		Telemetry GetTelemetry() const;

		/** @brief Increments the TruePBR material interception telemetry counter. */
		void RecordTruePBRInterceptHit();

		/** @brief Increments the StreamLOD DDC interception telemetry counter. */
		void RecordStreamLODInterceptHit();

		/**
		 * @brief Looks up or decodes a sibling .rntc/.ntc neural archive for a Skyrim texture path.
		 *
		 * Optimized for per-material render hot paths: performs an O(1) LRU/negative-cache lookup
		 * before touching the filesystem, and returns nullptr seamlessly when no neural archive exists.
		 *
		 * @param a_ddsTexturePath Skyrim texture path (e.g. "textures\\pbr\\stone_d.dds").
		 * @param a_preferLibNtc Prefer .ntc via dynamic ntc.dll over .rntc when both exist and LibNTC is ready.
		 * @param a_preferDx12 Prefer DX12 SM 6.6 decoder when DX12Bridge + DXC are available.
		 * @return Shared pointer to the resident decoded material set, or nullptr to fall back to standard .dds.
		 */
		std::shared_ptr<const DecodedMaterialSet> ResolveAndDecodeForTexturePath(
			std::string_view a_ddsTexturePath,
			bool a_preferLibNtc,
			bool a_preferDx12);

		/**
		 * @brief Looks up or decodes a named neural archive under Data\\Textures\\NTC\\<key>.{rntc,ntc}.
		 *
		 * Intended for PBR TextureSet EditorIDs and StreamLOD DDC asset keys.
		 */
		std::shared_ptr<const DecodedMaterialSet> ResolveAndDecodeForKey(
			std::string_view a_assetKey,
			bool a_preferLibNtc,
			bool a_preferDx12);

		/**
		 * @brief Directly loads and decodes an explicit .rntc or .ntc archive file on disk (cached by path).
		 */
		std::shared_ptr<const DecodedMaterialSet> DecodeArchiveFile(
			const std::filesystem::path& a_archivePath,
			bool a_preferLibNtc,
			bool a_preferDx12,
			std::string* a_outError = nullptr);

		/**
		 * @brief Runs the built-in synthetic 4-map PBR .rntc GPU decode self-test on the live GPU.
		 *
		 * Constructs an in-memory .rntc archive, round-trips binary serialization + CRC32 validation,
		 * dispatches GPU compute decoding, and caches the decoded preview textures for DrawDebugSection().
		 */
		SelfTestResult RunSyntheticSelfTest(uint32_t a_resolution, bool a_preferDx12);

		/** @brief Returns the most recent synthetic self-test result (including decoded preview textures). */
		SelfTestResult GetLastSelfTestResult() const;

	private:
		NTCCodec() = default;
		~NTCCodec();

		NTCCodec(const NTCCodec&) = delete;
		NTCCodec& operator=(const NTCCodec&) = delete;

		static constexpr uint32_t kRetirementFrames = 4u;
		static constexpr size_t kMaxNegativeCacheEntries = 16384u;

		struct LibNtcAdapter
		{
			HMODULE moduleHandle = nullptr;
			std::string loadedPath;
			std::string versionString;
			uint32_t exportCount = 0u;
			bool probeAttempted = false;
			bool decodeReady = false;

			// Dynamically queried C-ABI function pointers (optional NVIDIA RTXNTC LibNTC exports).
			using CreateContextFn = int (*)(void** outContext);
			using DestroyContextFn = void (*)(void* context);
			using GetVersionFn = const char* (*)();
			using LoadTextureSetFn = int (*)(void* context, const char* filePath, void** outTextureSet);
			using DestroyTextureSetFn = void (*)(void* textureSet);
			using GetMetadataFn = int (*)(void* textureSet, uint32_t* outWidth, uint32_t* outHeight, uint32_t* outChannelCount, uint32_t* outMapCount);
			using DecompressRgbaFn = int (*)(void* context, void* textureSet, uint32_t mapIndex, uint8_t* outRgba8, uint32_t rowPitchBytes);

			CreateContextFn fnCreateContext = nullptr;
			DestroyContextFn fnDestroyContext = nullptr;
			GetVersionFn fnGetVersion = nullptr;
			LoadTextureSetFn fnLoadTextureSet = nullptr;
			DestroyTextureSetFn fnDestroyTextureSet = nullptr;
			GetMetadataFn fnGetMetadata = nullptr;
			DecompressRgbaFn fnDecompressRgba = nullptr;
			void* context = nullptr;

			void Probe();
			void Unload();
		};

		struct CacheEntry
		{
			std::string key;
			std::shared_ptr<DecodedMaterialSet> material;
			std::list<std::string>::iterator lruIt;
		};

		std::shared_ptr<DecodedMaterialSet> DecodeRntcFileInternal(
			const std::filesystem::path& a_path,
			const std::string& a_cacheKey,
			bool a_preferDx12,
			std::string* a_outError);

		std::shared_ptr<DecodedMaterialSet> DecodeNtcViaLibNtcInternal(
			const std::filesystem::path& a_path,
			const std::string& a_cacheKey,
			std::string* a_outError);

		void InsertIntoCacheLocked(const std::string& a_key, const std::shared_ptr<DecodedMaterialSet>& a_material);
		void EvictToBudgetLocked();
		void RetireMaterialLocked(std::shared_ptr<DecodedMaterialSet> a_material);

		mutable std::mutex stateMutex;
		mutable std::mutex cacheMutex;

		bool initialized = false;
		LibNtcAdapter libNtc{};
		NTCComputeDecoder computeDecoder{};

		// Cached hardware capabilities snapshot from DX12Bridge / DX12ShaderCache
		bool dx12Ready = false;
		bool dx12Sm66 = false;
		bool dx12CoopVec = false;
		bool dxcAvailable = false;
		uint32_t maxShaderModel = 0u;
		std::string adapterName;

		// LRU cache (protected by cacheMutex)
		uint64_t maxCacheVramBytes = 512ull * 1024ull * 1024ull;
		uint64_t currentCachedVramBytes = 0ull;
		uint64_t currentCachedUncompressedBytes = 0ull;
		std::list<std::string> lruOrder;
		std::unordered_map<std::string, CacheEntry> lruCache;
		std::unordered_map<std::string, std::string> aliasToCacheKey;
		std::unordered_set<std::string> negativePathCache;

		// Deferred multi-frame GPU retirement ring (protected by cacheMutex)
		uint64_t frameCounter = 0ull;
		std::array<std::vector<std::shared_ptr<DecodedMaterialSet>>, kRetirementFrames> retirementRing{};

		// Telemetry counters (protected by cacheMutex or atomic)
		uint64_t decodedMaterialsTotal = 0ull;
		uint64_t cacheHits = 0ull;
		uint64_t cacheMisses = 0ull;
		uint64_t evictionCount = 0ull;
		uint64_t decodeFailures = 0ull;
		uint64_t totalArchiveDiskBytes = 0ull;
		uint64_t totalEquivalentBc7Bytes = 0ull;
		uint64_t totalUncompressedBytes = 0ull;
		double totalDecodeMsAccum = 0.0;
		double lastDecodeMs = 0.0;
		std::atomic<uint64_t> truePbrInterceptHits{ 0ull };
		std::atomic<uint64_t> streamLodInterceptHits{ 0ull };

		// Last synthetic self-test output (protected by stateMutex)
		SelfTestResult lastSelfTest{};
	};
}  // namespace ntc
