#include "AsyncShaderSet.h"

#include "ShaderCache.h"

namespace Util
{
	void AsyncShaderSet::Enqueue(std::wstring a_path, std::string a_entry, Defines a_defines, Stage a_stage, Assign a_assign)
	{
		static_assert(static_cast<int>(Stage::Compute) == static_cast<int>(SIE::ShaderCache::StandaloneShaderClass::Compute));
		static_assert(static_cast<int>(Stage::Hull) == static_cast<int>(SIE::ShaderCache::StandaloneShaderClass::Hull));
		static_assert(static_cast<int>(Stage::Domain) == static_cast<int>(SIE::ShaderCache::StandaloneShaderClass::Domain));
		++outstanding;
		uint32_t generation;
		{
			std::scoped_lock lock(shared->mutex);
			generation = shared->generation;
		}
		globals::shaderCache->EnqueueStandaloneShaderCompile(std::move(a_path), std::move(a_entry), std::move(a_defines),
			static_cast<SIE::ShaderCache::StandaloneShaderClass>(a_stage),
			[state = shared, generation, assign = std::move(a_assign)](ID3D11DeviceChild* a_shader) mutable {
				std::scoped_lock lock(state->mutex);
				if (state->generation != generation) {
					if (a_shader)
						a_shader->Release();
					return;
				}
				state->finished.push_back({ std::move(assign), a_shader });
				state->lastCompletion = std::chrono::steady_clock::now();
			});
	}

	void AsyncShaderSet::Publish(PublishMode mode)
	{
		if (!outstanding)
			return;
		static const bool onWine = GetModuleHandleW(L"winevulkan.dll") != nullptr;
		std::vector<Finished> finished;
		{
			std::scoped_lock lock(shared->mutex);
			// Under DXVK the shader object can arrive before its Vulkan
			// pipeline. First use of cold fog kernels waited up to 56 ms at
			// Present. Allow that work to overlap other frames. Count from
			// worker completion so preloaded shaders need no extra frames.
			if (mode != PublishMode::Immediate && onWine) {
				// A large cloud cubemap shader took another 650 ms on the
				// driver's workers. Keep drawing the sky without clouds
				// during that interval. No waits or queries on the render thread.
				const auto delay = mode == PublishMode::AfterCloudWarmup ?
				                       std::chrono::milliseconds(1000) :
				                       std::chrono::milliseconds(64);
				if (std::chrono::steady_clock::now() - shared->lastCompletion < delay)
					return;
			}
			finished.swap(shared->finished);
		}
		assert(finished.size() <= outstanding);
		outstanding -= static_cast<uint32_t>(finished.size());
		for (auto& [assign, shader] : finished) {
			if (shader)
				assign(shader);
		}
	}

	void AsyncShaderSet::Cancel()
	{
		std::scoped_lock lock(shared->mutex);
		++shared->generation;
		for (const auto& entry : shared->finished) {
			if (entry.shader)
				entry.shader->Release();
		}
		shared->finished.clear();
		outstanding = 0;
	}
}
