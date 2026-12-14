#pragma once

#include <memory>
#include <vector>

#include "AsyncShaderSet.h"

namespace Util
{
	/** Prepare a one-use bytecode hint for a subsequent CompileShader call. */
	void PrefetchShader(const wchar_t* path, const AsyncShaderSet::Defines& defines, const char* profile, const char* entry);

	/** Fill the content store during game data load, before device creation. */
	void WarmFirstFrameShaders();

	/**
	 * @brief Prepares the exact permutations required by a render pass.
	 * The owner calls Queue, Require and Clear on the render thread. Workers
	 * only own individual requests, never the renderer or its shader slots.
	 */
	class ShaderWarmup
	{
	public:
		using Defines = AsyncShaderSet::Defines;

		/** Define names and values must be string literals. */
		void Queue(const wchar_t* a_path, Defines a_defines, const char* a_profile, bool a_critical = false);

		/** Returns one owned reference, matching CompileShader. An immediate
		 * draw can start queued work itself, or join an already running compile. */
		ID3D11DeviceChild* Require(const wchar_t* a_path, const Defines& a_defines, const char* a_profile);

		/** Queue a missing optional pass and return one owned reference only
		 * after a worker publishes it. Never take over or wait for its compile. */
		ID3D11DeviceChild* TryGet(const wchar_t* a_path, const Defines& a_defines, const char* a_profile);

		/** Notify pre-device jobs that the driver can now prepare their shaders. */
		void DeviceReady();

		void Clear() { requests.clear(); }

	private:
		struct Request;
		std::vector<std::shared_ptr<Request>> requests;
		Request* Find(const wchar_t* a_path, const Defines& a_defines, const char* a_profile) const;
	};
}
