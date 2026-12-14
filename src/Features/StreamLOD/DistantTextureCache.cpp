#include "DistantTextureCache.h"

#include "DistantMips.h"
#include "StreamLodNtcHook.h"
#include "streamlod/BsaArchive.h"

namespace streamlod::adapter
{
	struct DistantTextureCache::Texture
	{
		std::once_flag started;
		DirectX::ScratchImage image;
	};

	DistantTextureCache::Pending DistantTextureCache::Prepare(
		const VirtualFileSystem& vfs, const std::string& path, std::uint32_t maxDim)
	{
		if (path.empty())
			return {};

		std::shared_ptr<Texture> texture;
		{
			std::scoped_lock lock(mutex);
			auto& entry = pending[path];
			if (entry.uploaded)
				return {};
			texture = entry.pixels.lock();
			if (!texture) {
				texture = std::make_shared<Texture>();
				entry.pixels = texture;
			}
		}

		// Never hold the map lock during archive access. The last cancelled
		// job also releases its pixels, so a later request can retry.
		std::call_once(texture->started, [&] {
			if (auto bytes = vfs.ReadFile(path))
				texture->image = PrepareDistantMips(*bytes, maxDim);
		});
		return texture;
	}

	bool DistantTextureCache::Find(const std::string& path, View& out) const
	{
		const auto it = resident.find(path);
		if (it == resident.end())
			return false;
		out = it->second;
		return true;
	}

	DistantTextureCache::View DistantTextureCache::Acquire(
		ID3D11Device* device, const std::string& path, const Pending& texture, std::uint32_t maxDim, ntc::MapSemantic semantic)
	{
		View view;
		if (path.empty() || !device || Find(path, view))
			return view;

		view = TryAcquireStreamLodNeuralTexture(path, semantic);
		if (!view && texture && texture->image.GetImageCount() != 0) {
			const auto& image = texture->image;
			auto meta = image.GetMetadata();
			// Bark and foliage may share a file but use different limits.
			const auto skip = ClampMipChain(meta, maxDim);
			// The shader linearizes albedo once, even for _SRGB sources.
			if (FAILED(DirectX::CreateShaderResourceViewEx(device, image.GetImages() + skip, image.GetImageCount() - skip,
					meta, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0, DirectX::CREATETEX_IGNORE_SRGB, view.put())))
				view = nullptr;
		}
		resident.emplace(path, view);
		{
			std::scoped_lock lock(mutex);
			auto& entry = pending[path];
			entry.uploaded = true;
			entry.pixels.reset();
		}
		return view;
	}

	void DistantTextureCache::Clear()
	{
		resident.clear();
		std::scoped_lock lock(mutex);
		pending.clear();
	}
}
