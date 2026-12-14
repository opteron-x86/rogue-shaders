#pragma once

#ifdef ENABLE_LOOPBACK_SERVER
#	include "ShaderCache.h"
#	include "Utils/ShaderTrace.h"
#	include <cstdio>

// Opt-in developer capture. Only the render thread writes the stream.
// D3D results arrive several frames late, so the submitted frame ID is
// repeated on every pass and on the end-of-results record.
namespace FrameTrace
{
	inline FILE* output{};
	inline bool passes{};
	inline float presentMs{};
	inline const char* staticReuse = "none";
	inline uint32_t staticCandidates{}, staticSkipped{};
	inline std::atomic_uint32_t draws{}, dispatches{};
	inline ID3D11DeviceContext* immediate{};
	inline fmt::memory_buffer buffer;
	inline bool traceWaits{};
	inline thread_local bool renderWaits{};
	inline uint64_t submittingFrame{};

	inline void RecordWait(ID3D11DeviceChild* object, const char* operation, UINT mode, UINT flags, std::chrono::steady_clock::time_point start)
	{
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		if (ms < 0.5 || !output)
			return;

		char name[128]{};
		UINT size = sizeof(name) - 1;
		if (!object || FAILED(object->GetPrivateData(WKPDID_D3DDebugObjectName, &size, name)))
			name[0] = '\0';
		for (char& ch : name) {
			if (ch == '\t' || ch == '\r' || ch == '\n')
				ch = '_';
		}
		fmt::format_to(std::back_inserter(buffer), "C\t{}\t{}.{}.{}.{}\t{:.5f}\n", submittingFrame, operation, mode, flags, name, ms);
	}

	struct ReadQuery
	{
		static HRESULT WINAPI thunk(ID3D11DeviceContext* context, ID3D11Asynchronous* query, void* data, UINT size, UINT flags)
		{
			if (!renderWaits || context != immediate)
				return func(context, query, data, size, flags);
			const auto start = std::chrono::steady_clock::now();
			const HRESULT hr = func(context, query, data, size, flags);
			RecordWait(query, "GetData", size, flags, start);
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <size_t Slot, typename... Args>
	struct Command
	{
		static void WINAPI thunk(ID3D11DeviceContext* context, Args... args)
		{
			if (context == immediate)
				(Slot >= 41 ? dispatches : draws).fetch_add(1, std::memory_order_relaxed);
			func(context, args...);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <size_t Slot, typename... Args>
	void Count()
	{
		stl::detour_vfunc<Slot, Command<Slot, Args...>>(immediate);
	}

	inline bool Requested()
	{
		char mode[2]{};
		return GetEnvironmentVariableA("RS_FRAME_TRACE", mode, sizeof(mode)) == 1 && mode[0] == '1';
	}

	inline void Open(ID3D11DeviceContext* context)
	{
		if (immediate)
			return;
		char mode[16]{};
		const auto length = GetEnvironmentVariableA("RS_FRAME_TRACE", mode, sizeof(mode));
		if (!length || length >= sizeof(mode))
			return;
		const std::string_view setting(mode);
		if (setting != "1" && setting != "frames")
			return;
		if (fopen_s(&output, "RS-frames.tsv", "wb") != 0)
			return;
		immediate = context;
		buffer.reserve(256 * 1024);
		passes = setting == "1";
		if (passes) {
			traceWaits = GetEnvironmentVariableA("RS_TRACE_WAITS", mode, sizeof(mode)) == 1 && mode[0] == '1';
			if (traceWaits)
				stl::detour_vfunc<29, ReadQuery>(immediate);
			Count<12, UINT, UINT, INT>();  // DrawIndexed
			Count<13, UINT, UINT>();       // Draw
			Count<20, UINT, UINT, UINT, INT, UINT>();
			Count<21, UINT, UINT, UINT, UINT>();
			Count<38>();  // DrawAuto
			Count<39, ID3D11Buffer*, UINT>();
			Count<40, ID3D11Buffer*, UINT>();
			Count<41, UINT, UINT, UINT>();  // Dispatch
			Count<42, ID3D11Buffer*, UINT>();
		}
		fmt::format_to(std::back_inserter(buffer), "RS1\t{}\n", setting);
	}

	// Frame.* sections are consecutive on the render thread. Other timers
	// (world loads, GI, etc.) can be nested inside those sections.
	inline void Section(const char* name)
	{
		if (!output || !passes)
			return;
		using Clock = std::chrono::steady_clock;
		const auto now = Clock::now();
		static auto start = now;
		const auto ms = std::chrono::duration<double, std::milli>(now - std::exchange(start, now)).count();
		if (ms >= 0.25)
			fmt::format_to(std::back_inserter(buffer), "C\t{}\tFrame.{}\t{:.5f}\n", submittingFrame, name, ms);
	}

	template <typename Stats>
	void StaticResidency(const Stats& s)
	{
		if (output && passes)
			fmt::format_to(std::back_inserter(buffer), "L\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
				submittingFrame, s.residentModels, s.residentSubmeshes, s.totalTriangles, s.inRangeVariants,
				s.pendingPrepare, s.pendingUpload, s.uniqueTexturesResident, s.missingDiffuseTextures,
				s.skippedOrFailed, s.evictedModels, s.lastVisibleInstances, s.visibleReadbackValid ? 1 : 0);
	}

	inline void RecordCompile(const char* stage, double ms)
	{
		fmt::format_to(std::back_inserter(buffer), "C\t{}\t{}\t{:.5f}\n", submittingFrame, stage, ms);
	}

	inline void Frame(uint64_t id, float ms, int queries)
	{
		ShaderTrace::record = passes ? RecordCompile : nullptr;
		renderWaits = traceWaits;
		Section("End");
		submittingFrame = id + 1;
		FILETIME ft;
		GetSystemTimeAsFileTime(&ft);
		const auto us = (((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) - 116444736000000000ULL) / 10;
		const auto player = globals::game::player;
		const auto pos = player ? player->GetPosition() : RE::NiPoint3{};
		const auto cache = globals::shaderCache;
		fmt::format_to(std::back_inserter(buffer),
			"F\t{}\t{}\t{:.4f}\t{:.4f}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.5f}\t{}\t{}\t{}\n",
			id, us, ms, std::exchange(presentMs, 0.0f), draws.exchange(0), dispatches.exchange(0), queries,
			cache->GetTotalTasks(), cache->GetCompletedTasks(), cache->GetStandalonePending(),
			pos.x, pos.y, pos.z, player ? player->GetAngleZ() : 0.0f,
			std::exchange(staticReuse, "none"), std::exchange(staticCandidates, 0u), std::exchange(staticSkipped, 0u));

		static ULONGLONG next{};
		static size_t written{};
		const auto now = GetTickCount64();
		if (now >= next || buffer.size() > 192 * 1024) {
			next = now + 80;
			const auto bytes = std::fwrite(buffer.data(), 1, buffer.size(), output);
			written += bytes;
			if (bytes != buffer.size() || std::fflush(output) || written >= 512ull * 1024 * 1024) {
				std::fclose(output);
				output = nullptr;
				ShaderTrace::record = nullptr;
				renderWaits = false;
			}
			buffer.clear();
		}
	}

	inline void Pass(uint64_t id, std::string_view name, float gpu, float cpu, uint32_t drawCount, uint32_t dispatchCount)
	{
		if (output && passes)
			fmt::format_to(std::back_inserter(buffer), "P\t{}\t{}\t{:.5f}\t{:.5f}\t{}\t{}\n",
				id, name, gpu, cpu, drawCount, dispatchCount);
	}

	inline void Resolved(uint64_t id, int count)
	{
		if (output && passes)
			fmt::format_to(std::back_inserter(buffer), "R\t{}\t{}\n", id, count);
	}
}

namespace FrameTrace
{
	// Report slow sections of the submitting thread, including work done
	// before the GPU profiler starts its first pass. C records precede F.
	class CpuStages
	{
		using Clock = std::chrono::steady_clock;
		bool active = output && passes;
		Clock::time_point start = active ? Clock::now() : Clock::time_point{};

	public:
		void Mark(const char* label)
		{
			if (!active)
				return;
			const auto now = Clock::now();
			const auto ms = std::chrono::duration<double, std::milli>(now - std::exchange(start, now)).count();
			if (ms >= 0.25)
				fmt::format_to(std::back_inserter(buffer), "C\t{}\t{}\t{:.5f}\n", submittingFrame, label, ms);
		}
	};
}
#else
namespace FrameTrace
{
	inline void Section(const char*) noexcept {}

	struct CpuStages
	{
		void Mark(const char*) const noexcept {}
	};
}
#endif
