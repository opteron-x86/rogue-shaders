#include "ShaderWarmup.h"

#include <cstring>

#include "ShaderCache.h"
#include "Utils/D3D.h"
#include "Utils/Format.h"

namespace Util
{
	struct ShaderWarmup::Request
	{
		std::wstring path;
		Defines defines;
		std::string profile;
		std::once_flag started;
		bool bytecodeOnly = false;
		winrt::com_ptr<ID3DBlob> bytecode;
		winrt::com_ptr<ID3D11DeviceChild> shader;

		void Compile()
		{
			// The caller may already hold the last available pool slot.
			// Never wait for a job that has not started.
			std::call_once(started, [this]() {
				try {
					if (bytecodeOnly)
						bytecode = Util::PrecompileShader(path.c_str(), defines, profile.c_str());
					else if (globals::d3d::device && globals::state)
						shader.attach(Util::CompileShader(path.c_str(), defines, profile.c_str()));
				} catch (...) {
					logger::error("Could not create {} shader {}", profile, Util::WStringToString(path));
				}
			});
		}
	};

	ShaderWarmup::Request* ShaderWarmup::Find(const wchar_t* a_path, const Defines& a_defines, const char* a_profile) const
	{
		const auto sameString = [](const char* lhs, const char* rhs) {
			return lhs == rhs || (lhs && rhs && std::strcmp(lhs, rhs) == 0);
		};
		const auto sameDefine = [&](const auto& lhs, const auto& rhs) {
			return sameString(lhs.first, rhs.first) && sameString(lhs.second, rhs.second);
		};
		for (const auto& request : requests) {
			if (request->path == a_path && request->profile == a_profile &&
				std::ranges::equal(request->defines, a_defines, sameDefine))
				return request.get();
		}
		return nullptr;
	}

	void ShaderWarmup::Queue(const wchar_t* a_path, Defines a_defines, const char* a_profile, bool a_critical)
	{
		if (Find(a_path, a_defines, a_profile))
			return;
		auto request = std::make_shared<Request>();
		request->path = a_path;
		request->defines = std::move(a_defines);
		request->profile = a_profile;
		request->bytecodeOnly = a_critical;
		requests.push_back(request);
		// A reload drops the last owner of queued requests. In-flight results
		// stay in their old generation and are released when the worker exits.
		globals::shaderCache->EnqueueShaderWork([weak = std::weak_ptr{ request }] {
			if (auto job = weak.lock())
				job->Compile();
		},
			a_critical);
	}

	ID3D11DeviceChild* ShaderWarmup::Require(const wchar_t* a_path, const Defines& a_defines, const char* a_profile)
	{
		auto* request = Find(a_path, a_defines, a_profile);
		if (!request)
			return Util::CompileShader(a_path, a_defines, a_profile);

		request->Compile();
		if (request->bytecode) {
			// Only the owner touches the bytecode after call_once has returned.
			request->shader.attach(Util::CreatePreparedShader(a_path, a_profile, request->bytecode.get()));
			request->bytecode = nullptr;
			if (!request->shader)
				request->shader.attach(Util::CompileShader(a_path, a_defines, a_profile));
		}
		ID3D11DeviceChild* shader = nullptr;
		request->shader.copy_to(&shader);
		return shader;
	}
}
