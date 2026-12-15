#include "DistantTextureCache.h"

#include "DistantMips.h"
#include "StreamLodNtcHook.h"
#include "streamlod/BsaArchive.h"

#include <vector>

namespace streamlod::adapter
{
	namespace
	{
		ntc::MapSemantic MapSemantic(DistantTextureSemantic semantic)
		{
			switch (semantic) {
			case DistantTextureSemantic::Albedo:
				return ntc::MapSemantic::Albedo;
			case DistantTextureSemantic::Normal:
				return ntc::MapSemantic::Normal;
			case DistantTextureSemantic::Rmaos:
				return ntc::MapSemantic::RMAOS;
			case DistantTextureSemantic::Glow:
				return ntc::MapSemantic::Emissive;
			}
			return ntc::MapSemantic::Unused;
		}

		using View = DistantTextureCache::View;

		// VFX clamps even narrow strips and arrays beyond ClampMipChain's four-texel floor.
		std::size_t VfxMipOffset(const DirectX::TexMetadata& meta, std::uint32_t maxDim)
		{
			std::size_t skip = 0;
			while (maxDim && skip + 1 < meta.mipLevels && std::max(meta.width >> skip, meta.height >> skip) > maxDim)
				++skip;
			return skip;
		}

		D3D11_SRV_DIMENSION ViewDimension(const DirectX::TexMetadata& meta)
		{
			if (meta.dimension == DirectX::TEX_DIMENSION_TEXTURE3D)
				return D3D11_SRV_DIMENSION_TEXTURE3D;
			if (meta.dimension == DirectX::TEX_DIMENSION_TEXTURE1D)
				return meta.arraySize > 1 ? D3D11_SRV_DIMENSION_TEXTURE1DARRAY : D3D11_SRV_DIMENSION_TEXTURE1D;
			if (meta.IsCubemap())
				return meta.arraySize > 6 ? D3D11_SRV_DIMENSION_TEXTURECUBEARRAY : D3D11_SRV_DIMENSION_TEXTURECUBE;
			return meta.arraySize > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : D3D11_SRV_DIMENSION_TEXTURE2D;
		}

		// Material shaders linearize albedo themselves. A typeless backing texture lets
		// VFX use the source sRGB tag without a second allocation or any alpha conversion.
		void UploadDds(ID3D11Device* device, const DirectX::ScratchImage& image, std::uint32_t maxDim,
			View& linear, View& vfx)
		{
			auto meta = image.GetMetadata();
			const auto skip = ClampMipChain(meta, maxDim);
			const auto* pixels = image.GetImages() + skip;
			const auto count = image.GetImageCount() - skip;
			const auto vfxSkip = VfxMipOffset(meta, maxDim);
			const auto format = meta.format;
			if (!DirectX::IsSRGB(format) && !vfxSkip) {
				if (FAILED(DirectX::CreateShaderResourceViewEx(device, pixels, count, meta, D3D11_USAGE_DEFAULT,
						D3D11_BIND_SHADER_RESOURCE, 0, 0, DirectX::CREATETEX_IGNORE_SRGB, linear.put())))
					return;
				winrt::com_ptr<ID3D11Resource> resource;
				linear->GetResource(resource.put());
				Util::SetResourceName(resource.get(), "StreamLOD::DistantDDS");
				Util::SetResourceName(linear.get(), "StreamLOD::DistantDDS SRV");
				vfx = linear;
				return;
			}

			// DirectXTex checks every subresource format against the metadata.
			// Copy only the descriptors, keeping their pointers to the shared pixels.
			std::vector<DirectX::Image> storage;
			if (DirectX::IsSRGB(format)) {
				meta.format = DirectX::MakeTypeless(format);
				storage.assign(pixels, pixels + count);
				for (auto& level : storage)
					level.format = meta.format;
				pixels = storage.data();
			}
			winrt::com_ptr<ID3D11Resource> resource;
			if (FAILED(DirectX::CreateTexture(device, pixels, count, meta, resource.put())))
				return;
			Util::SetResourceName(resource.get(), "StreamLOD::DistantDDS");

			const auto dimension = ViewDimension(meta);
			const auto layers = static_cast<UINT>(meta.IsCubemap() ? meta.arraySize / 6 : meta.arraySize);
			const auto makeView = [&](View& view, DXGI_FORMAT viewFormat, std::size_t firstMip, const char* name) {
				const CD3D11_SHADER_RESOURCE_VIEW_DESC desc(dimension, viewFormat, static_cast<UINT>(firstMip),
					static_cast<UINT>(meta.mipLevels - firstMip), 0, layers);
				if (SUCCEEDED(device->CreateShaderResourceView(resource.get(), &desc, view.put())))
					Util::SetResourceName(view.get(), name);
			};
			makeView(linear, DirectX::MakeLinear(format), 0, "StreamLOD::DistantDDS Linear SRV");
			makeView(vfx, format, vfxSkip, "StreamLOD::DistantDDS VFX SRV");
		}
	}

	struct DistantTextureCache::Texture
	{
		std::once_flag started;
		DirectX::ScratchImage image;
	};

	DistantTextureCache::Pending DistantTextureCache::Prepare(
		const VirtualFileSystem& vfs, const std::string& path, std::uint32_t maxDim, bool forVfx)
	{
		if (path.empty())
			return {};

		const CacheKey key(path, maxDim);
		std::shared_ptr<Texture> texture;
		{
			std::scoped_lock lock(mutex);
			auto& entry = pending[key];
			if (forVfx ? entry.vfxReady : entry.materialReady)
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
				texture->image = PrepareDistantMips(*bytes, key.effectiveMaxDim);
		});
		return texture;
	}

	bool DistantTextureCache::Find(const std::string& path, std::uint32_t maxDim, View& out) const
	{
		const auto it = resident.find({ path, maxDim });
		if (it == resident.end() || !it->second.materialResolved)
			return false;
		out = it->second.material;
		return true;
	}

	DistantTextureCache::View DistantTextureCache::Acquire(
		ID3D11Device* device, const std::string& path, const Pending& texture, std::uint32_t maxDim,
		std::optional<DistantTextureSemantic> semantic)
	{
		if (path.empty() || !device)
			return {};

		const CacheKey key(path, maxDim);
		auto& views = resident[key];
		if (semantic) {
			if (views.materialResolved)
				return views.material;
			if (auto neural = TryAcquireStreamLodNeuralTexture(path, MapSemantic(*semantic)))
				views.material = std::move(neural);
		} else if (views.vfx) {
			return views.vfx;
		}

		if (!(semantic ? views.material : views.vfx) && texture && texture->image.GetImageCount()) {
			View linear, vfx;
			UploadDds(device, texture->image, key.effectiveMaxDim, linear, vfx);
			if (!views.materialResolved)
				views.material = std::move(linear);
			views.vfx = std::move(vfx);
		}
		if (semantic)
			views.materialResolved = true;
		{
			std::scoped_lock lock(mutex);
			auto& entry = pending[key];
			entry.materialReady = views.materialResolved || views.material;
			entry.vfxReady = views.vfx != nullptr;
			if (entry.materialReady && entry.vfxReady)
				entry.pixels.reset();
		}
		return semantic ? views.material : views.vfx;
	}

	void DistantTextureCache::Clear()
	{
		resident.clear();
		std::scoped_lock lock(mutex);
		pending.clear();
	}

	void ResidentTextureUsage::Add(std::initializer_list<ID3D11ShaderResourceView*> views)
	{
		for (auto* view : views)
			if (view)
				++references_[view];
	}

	void ResidentTextureUsage::Remove(std::initializer_list<ID3D11ShaderResourceView*> views)
	{
		for (auto* view : views) {
			const auto it = references_.find(view);
			if (it != references_.end() && --it->second == 0)
				references_.erase(it);
		}
	}
}
