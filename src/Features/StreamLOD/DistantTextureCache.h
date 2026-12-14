#pragma once

#include "NTC/NTCFormat.h"

#include <d3d11.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <winrt/base.h>

namespace streamlod
{
	class VirtualFileSystem;
}

namespace streamlod::adapter
{
	class DistantTextureCache
	{
		struct Texture;

	public:
		using Pending = std::shared_ptr<const Texture>;
		using View = winrt::com_ptr<ID3D11ShaderResourceView>;

		// Workers share the same pixels even if their uploads arrive out of order.
		Pending Prepare(const VirtualFileSystem& vfs, const std::string& path, std::uint32_t maxDim);

		// Only the render thread reads or writes the resident map.
		View Acquire(ID3D11Device* device, const std::string& path, const Pending& texture, std::uint32_t maxDim, ntc::MapSemantic semantic);
		bool Find(const std::string& path, View& out) const;
		std::size_t Size() const { return resident.size(); }
		void Clear();

	private:
		struct Entry
		{
			std::weak_ptr<Texture> pixels;
			bool uploaded = false;
		};
		std::mutex mutex;
		std::unordered_map<std::string, Entry> pending;
		std::unordered_map<std::string, View> resident;
	};
}
