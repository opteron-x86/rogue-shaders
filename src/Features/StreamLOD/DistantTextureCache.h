#pragma once

#include <cstdint>
#include <d3d11.h>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <winrt/base.h>

namespace streamlod
{
	class VirtualFileSystem;
}

namespace streamlod::adapter
{
	enum class DistantTextureSemantic : std::uint8_t
	{
		Albedo,
		Normal,
		Rmaos,
		Glow
	};

	class DistantTextureCache
	{
		struct Texture;

	public:
		using Pending = std::shared_ptr<const Texture>;
		using View = winrt::com_ptr<ID3D11ShaderResourceView>;

		/** Workers share decoded pixels, even if their uploads arrive out of order. */
		Pending Prepare(const VirtualFileSystem& vfs, const std::string& path, std::uint32_t maxDim, bool forVfx = false);

		/** Resolve a material on the render thread. VFX omits the semantic to sample the original DDS color space. */
		View Acquire(ID3D11Device* device, const std::string& path, const Pending& texture, std::uint32_t maxDim,
			std::optional<DistantTextureSemantic> semantic);

		/** Look up a previously resolved material, including cached misses. */
		bool Find(const std::string& path, std::uint32_t maxDim, View& out) const;

		/** Retire all pending and resident entries after the owner has stopped its workers. */
		void Clear();

	private:
		struct CacheKey
		{
			CacheKey(const std::string& file, std::uint32_t maxDim) :
				path(file), effectiveMaxDim(maxDim < 64u ? 0u : maxDim)
			{}

			std::string path;
			std::uint32_t effectiveMaxDim;
			bool operator==(const CacheKey&) const = default;
		};

		struct CacheKeyHash
		{
			std::size_t operator()(const CacheKey& key) const noexcept
			{
				const auto h = std::hash<std::string>{}(key.path);
				return h ^ (key.effectiveMaxDim + 0x9e3779b9u + (h << 6u) + (h >> 2u));
			}
		};

		struct Entry
		{
			std::weak_ptr<Texture> pixels;
			bool materialReady = false;
			bool vfxReady = false;
		};

		struct Resident
		{
			View material;
			View vfx;
			// A VFX-first upload can supply the linear DDS fallback, but the
			// first material request still needs to run the semantic hook.
			bool materialResolved = false;
		};

		std::mutex mutex;
		std::unordered_map<CacheKey, Entry, CacheKeyHash> pending;
		std::unordered_map<CacheKey, Resident, CacheKeyHash> resident;
	};

	// Track each manager's live views independently of warm cache entries and sibling users.
	class ResidentTextureUsage
	{
	public:
		/** Count successful acquisitions before substituting fallback textures. */
		void Add(std::initializer_list<ID3D11ShaderResourceView*> views);
		/** Drop references when a material is evicted or replaced. */
		void Remove(std::initializer_list<ID3D11ShaderResourceView*> views);
		/** Forget all references when the manager releases its resident materials. */
		void Clear() { references_.clear(); }
		[[nodiscard]] std::uint32_t Size() const { return static_cast<std::uint32_t>(references_.size()); }

	private:
		std::unordered_map<ID3D11ShaderResourceView*, std::uint32_t> references_;
	};
}
