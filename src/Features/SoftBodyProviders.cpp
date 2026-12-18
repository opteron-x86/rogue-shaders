#define CS_VERTEX_DEFORMATION_EXPORT
#include "SoftBodyProviders.h"
#undef CS_VERTEX_DEFORMATION_EXPORT

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "Utils/D3D.h"

namespace
{
	using SoftBodyProviders::Publication;
	using SoftBodyProviders::Shape;
	using SoftBodyProviders::SurfaceRecords;

	struct BufferView
	{
		uint32_t stride;
		uint32_t count;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
	};

	using BufferViews = std::unordered_map<ID3D11Buffer*, BufferView>;

	struct SurfaceEntry
	{
		uint32_t generation;
		std::shared_ptr<const SurfaceRecords> records;
	};

	using SurfaceCache = std::unordered_map<const void*, SurfaceEntry>;

	template <class T>
	using RecordCopies = std::unordered_map<const T*, std::shared_ptr<const std::vector<T>>>;

	struct PublicationCopies
	{
		RecordCopies<CSVertexDeformationVertex> vertices;
		RecordCopies<CSVertexDeformationContact> contacts;
	};

	template <class T>
	std::shared_ptr<const std::vector<T>> CopyRecords(RecordCopies<T>& a_copies, const T* a_records, uint32_t a_count)
	{
		auto& copy = a_copies[a_records];
		if (!copy || copy->size() != a_count)
			copy = std::make_shared<const std::vector<T>>(a_records, a_records + a_count);
		return copy;
	}

	struct Provider
	{
		CSVertexDeformationRenderFrame callback = nullptr;
		void* userData = nullptr;
		std::shared_ptr<const Publication> publication;
		std::shared_ptr<const BufferViews> views;
		// A publishing worker can retain this cache without owning GPU references.
		std::shared_ptr<const SurfaceCache> surfaces;
		uint64_t published = 0;
		uint64_t sampled = 0;
		bool retiring = false;
		bool runningCallback = false;
	};

	struct RetiredPublication
	{
		std::shared_ptr<const Publication> publication;
		std::shared_ptr<const BufferViews> views;
	};

	struct Registry
	{
		std::mutex mutex;
		SoftBodyProviders::TimingStats timings;
		std::condition_variable callbackDone;
		std::map<CSVertexDeformationProvider, std::shared_ptr<Provider>> providers;
		std::vector<RetiredPublication> retired;
		winrt::com_ptr<ID3D11Device> device;
		std::thread::id renderThread;
		std::optional<uint64_t> lastRenderFrame;
		CSVertexDeformationProvider nextProvider = 1;
		bool ready = false;
		bool disabledNoticePending = false;
		bool gpuSupported = false;
		bool singleThreadedDevice = false;
	};

	Registry registry;
	thread_local bool inProviderCallback = false;

	using Clock = std::chrono::steady_clock;

	double ElapsedMs(Clock::time_point start)
	{
		return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
	}

	// Render thread only, from SetReady through Snapshot. Publish totals under the final lock.
	double frameLockMs = 0;
	double frameCallbackMs = 0;
	uint32_t frameCallbackCount = 0;

	std::unique_lock<std::mutex> LockForRender()
	{
		const auto start = Clock::now();
		std::unique_lock lock(registry.mutex);
		frameLockMs += ElapsedMs(start);
		return lock;
	}

	void FinishFrameTimings()
	{
		auto& stats = registry.timings;
		stats.callbackCount = frameCallbackCount;
		stats.callbackMs = frameCallbackMs;
		stats.lockMs = frameLockMs;
		stats.callbackEmaMs += 0.1 * (stats.callbackMs - stats.callbackEmaMs);
		stats.lockEmaMs += 0.1 * (stats.lockMs - stats.lockEmaMs);
	}

	void RetirePublication(Provider& a_provider)
	{
		if (a_provider.views && registry.singleThreadedDevice && registry.renderThread != std::this_thread::get_id()) {
			auto& retired = registry.retired.emplace_back();
			retired.publication = std::move(a_provider.publication);
			retired.views = std::move(a_provider.views);
		} else {
			a_provider.publication.reset();
			a_provider.views.reset();
		}
		a_provider.surfaces.reset();
	}

	BufferView CreateBufferView(ID3D11Device* a_device, ID3D11Buffer* a_buffer, uint32_t a_stride)
	{
		winrt::com_ptr<ID3D11Device> owner;
		a_buffer->GetDevice(owner.put());
		if (owner.get() != a_device)
			return {};

		D3D11_BUFFER_DESC desc{};
		a_buffer->GetDesc(&desc);
		if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) || !(desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) ||
			desc.StructureByteStride != a_stride || desc.ByteWidth % a_stride != 0)
			return {};

		BufferView result{ a_stride, desc.ByteWidth / a_stride, {} };
		const auto view = SoftBodyProviders::ViewOfRecords(result.count);
		if (FAILED(a_device->CreateShaderResourceView(a_buffer, &view, result.view.put())))
			return {};
		Util::SetResourceName(result.view.get(), "SoftBody::Provider Records SRV");
		return result;
	}

	struct PublicationViews
	{
		ID3D11Device* device;
		const BufferViews* previous;
		BufferViews current;

		winrt::com_ptr<ID3D11ShaderResourceView> Get(ID3D11Buffer* a_buffer, uint32_t a_stride, uint32_t a_first, uint32_t a_count)
		{
			auto it = current.find(a_buffer);
			if (it == current.end()) {
				BufferView view{};
				if (previous) {
					if (const auto old = previous->find(a_buffer); old != previous->end())
						view = old->second;
				}
				if (!view.view)
					view = CreateBufferView(device, a_buffer, a_stride);
				it = current.emplace(a_buffer, std::move(view)).first;
			}
			const auto& view = it->second;
			if (view.stride != a_stride || static_cast<uint64_t>(a_first) + a_count > view.count)
				return {};
			return view.view;
		}
	};

	CSVertexDeformationResult CopyShape(const CSVertexDeformationShape& a_input, Shape& a_shape, PublicationViews& a_views, PublicationCopies& a_copies)
	{
		const bool rest = (a_input.flags & CS_VERTEX_DEFORMATION_SHAPE_REST) != 0;
		const uint32_t count = a_input.vertex_count;
		if (!count || count > UINT32_MAX / sizeof(CSVertexDeformationVertex) ||
			(!a_input.gpu_vertices && (a_input.gpu_contacts || a_input.first_vertex)) || (!a_input.gpu_contacts && a_input.first_contact) ||
			(a_input.gpu_vertices && (a_input.vertices || a_input.contacts)) ||
			(rest && (a_input.vertices || a_input.gpu_vertices || a_input.contacts)) || (!rest && !a_input.vertices && !a_input.gpu_vertices))
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		a_shape.geometry = a_input.geometry;
		a_shape.vertexBuffer = a_input.vertex_buffer;
		a_shape.generation = a_input.generation;
		a_shape.vertexCount = count;
		a_shape.firstVertex = a_input.first_vertex;
		a_shape.firstContact = a_input.first_contact;
		a_shape.rest = rest;

		if (a_input.gpu_vertices) {
			if (!a_views.device)
				return CS_VERTEX_DEFORMATION_NOT_READY;
			a_shape.vertexView = a_views.Get(a_input.gpu_vertices, sizeof(CSVertexDeformationVertex), a_input.first_vertex, count);
			if (a_input.gpu_contacts)
				a_shape.contactView = a_views.Get(a_input.gpu_contacts, sizeof(uint32_t), a_input.first_contact, count);
			if (!a_shape.vertexView || (a_input.gpu_contacts && !a_shape.contactView))
				return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;
		}
		if (a_input.vertices)
			a_shape.vertices = CopyRecords(a_copies.vertices, a_input.vertices, count);
		if (a_input.contacts)
			a_shape.contacts = CopyRecords(a_copies.contacts, a_input.contacts, count);
		return CS_VERTEX_DEFORMATION_OK;
	}

	bool ReuseSurface(Shape& a_shape, const SurfaceCache* a_previous)
	{
		if (!a_previous)
			return false;
		const auto found = a_previous->find(a_shape.geometry);
		if (found == a_previous->end() || found->second.generation != a_shape.generation ||
			found->second.records->size() != a_shape.vertexCount)
			return false;
		a_shape.surfaces = found->second.records;
		return true;
	}

	// Registration and boot configuration can arrive in either order under registry.mutex.
	void LogDisabledIfNeeded()
	{
		if (registry.disabledNoticePending && !registry.providers.empty() && !registry.ready && !registry.device) {
			registry.disabledNoticePending = false;
			logger::info("A provider registered while Soft Body was disabled. Soft Body is disabled by default; enable it under 'Disable at Boot' and restart the game if you want to use it.");
		}
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL RegisterProvider(const CSVertexDeformationProviderDesc* a_desc, CSVertexDeformationProvider* a_provider) noexcept
	try {
		if (!a_desc || a_desc->struct_size < sizeof(*a_desc) || a_desc->reserved || !a_provider)
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		auto provider = std::make_shared<Provider>();
		provider->callback = a_desc->render_frame;
		provider->userData = a_desc->user_data;
		std::lock_guard lock(registry.mutex);
		if (!registry.nextProvider)
			return CS_VERTEX_DEFORMATION_ERROR;
		const auto handle = registry.nextProvider;
		registry.providers.emplace(handle, std::move(provider));
		++registry.timings.providerCount;
		++registry.nextProvider;
		*a_provider = handle;
		LogDisabledIfNeeded();
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL PublishFrame(CSVertexDeformationProvider a_provider, const CSVertexDeformationFrame* a_frame) noexcept
	try {
		if (!a_frame || a_frame->struct_size < sizeof(*a_frame) || !a_frame->serial || (a_frame->shape_count && !a_frame->shapes))
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		std::shared_ptr<Provider> provider;
		std::shared_ptr<const BufferViews> previousViews;
		std::shared_ptr<const SurfaceCache> previousSurfaces;
		winrt::com_ptr<ID3D11Device> device;
		{
			std::lock_guard lock(registry.mutex);
			const auto it = registry.providers.find(a_provider);
			if (it == registry.providers.end() || it->second->retiring)
				return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
			provider = it->second;
			if (a_frame->serial <= provider->published)
				return CS_VERTEX_DEFORMATION_STALE_SERIAL;
			previousSurfaces = provider->surfaces;
			if (registry.ready && registry.gpuSupported && (!registry.singleThreadedDevice || registry.renderThread == std::this_thread::get_id())) {
				device = registry.device;
				previousViews = provider->views;
			}
		}

		const auto copyStart = Clock::now();
		auto publication = std::make_shared<Publication>();
		publication->provider = a_provider;
		publication->serial = a_frame->serial;
		publication->shapes.reserve(a_frame->shape_count);
		PublicationViews views{ device.get(), previousViews.get(), {} };
		PublicationCopies copies;
		std::unordered_set<const void*> seen;
		size_t surfaceCount = 0;
		size_t reusedSurfaces = 0;
		for (uint32_t i = 0; i < a_frame->shape_count; ++i) {
			const auto& input = a_frame->shapes[i];
			if (input.struct_size != sizeof(input) || !input.geometry || (input.flags & ~CS_VERTEX_DEFORMATION_SHAPE_REST))
				return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;
			if (!seen.insert(input.geometry).second)
				continue;
			auto& shape = publication->shapes.emplace_back();
			const auto result = CopyShape(input, shape, views, copies);
			if (result != CS_VERTEX_DEFORMATION_OK)
				return result;
			if (input.surfaces) {
				++surfaceCount;
				if (ReuseSurface(shape, previousSurfaces.get()))
					++reusedSurfaces;
				else
					shape.surfaces = std::make_shared<const SurfaceRecords>(input.surfaces, input.surfaces + shape.vertexCount);
			}
		}
		std::shared_ptr<const BufferViews> publishedViews;
		if (!views.current.empty())
			publishedViews = std::make_shared<BufferViews>(std::move(views.current));
		std::shared_ptr<const SurfaceCache> publishedSurfaces;
		if (previousSurfaces && reusedSurfaces == surfaceCount && previousSurfaces->size() == surfaceCount) {
			publishedSurfaces = previousSurfaces;
		} else if (surfaceCount) {
			auto surfaces = std::make_shared<SurfaceCache>();
			surfaces->reserve(surfaceCount);
			for (const auto& shape : publication->shapes) {
				if (shape.surfaces)
					surfaces->emplace(shape.geometry, SurfaceEntry{ shape.generation, shape.surfaces });
			}
			publishedSurfaces = std::move(surfaces);
		}

		const double copyMs = ElapsedMs(copyStart);
		std::lock_guard lock(registry.mutex);
		if (provider->retiring)
			return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
		if (publication->serial <= provider->published)
			return CS_VERTEX_DEFORMATION_STALE_SERIAL;
		if (publishedViews && (!registry.ready || registry.device.get() != device.get()))
			return CS_VERTEX_DEFORMATION_NOT_READY;
		RetirePublication(*provider);
		auto& stats = registry.timings;
		stats.lastSerial = publication->serial;
		stats.copyMs = copyMs;
		stats.copyEmaMs += 0.1 * (copyMs - stats.copyEmaMs);
		provider->published = publication->serial;
		provider->publication = std::move(publication);
		provider->views = std::move(publishedViews);
		provider->surfaces = std::move(publishedSurfaces);
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL GetStatus(CSVertexDeformationProvider a_provider, CSVertexDeformationStatus* a_status) noexcept
	try {
		if (!a_status || a_status->struct_size < sizeof(*a_status))
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		std::lock_guard lock(registry.mutex);
		const auto it = registry.providers.find(a_provider);
		if (it == registry.providers.end() || it->second->retiring)
			return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
		*a_status = {
			sizeof(*a_status), registry.ready, registry.ready && registry.gpuSupported, 0,
			it->second->published, it->second->sampled
		};
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL UnregisterProvider(CSVertexDeformationProvider a_provider) noexcept
	try {
		if (inProviderCallback)
			return CS_VERTEX_DEFORMATION_IN_CALLBACK;

		std::unique_lock lock(registry.mutex);
		const auto it = registry.providers.find(a_provider);
		if (it == registry.providers.end())
			return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
		const auto provider = it->second;
		if (!provider->retiring)
			--registry.timings.providerCount;
		provider->retiring = true;
		registry.callbackDone.wait(lock, [&provider] { return !provider->runningCallback; });
		RetirePublication(*provider);
		registry.providers.erase(a_provider);
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	constexpr CSVertexDeformationAPI api{
		sizeof(CSVertexDeformationAPI), CS_VERTEX_DEFORMATION_VERSION, RegisterProvider, PublishFrame, GetStatus, UnregisterProvider
	};
}

extern "C" const CSVertexDeformationAPI* CS_VERTEX_DEFORMATION_CALL CS_GetVertexDeformationAPI(uint32_t a_requestedVersion)
{
	return a_requestedVersion == api.version ? &api : nullptr;
}

D3D11_SHADER_RESOURCE_VIEW_DESC SoftBodyProviders::ViewOfRecords(uint32_t a_count)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_UNKNOWN;
	view.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
	view.BufferEx.NumElements = a_count;
	return view;
}

SoftBodyProviders::TimingStats SoftBodyProviders::GetTimingStats()
{
	std::lock_guard lock(registry.mutex);
	return registry.timings;
}

void SoftBodyProviders::NotifyDisabledAtBoot()
{
	std::lock_guard lock(registry.mutex);
	registry.disabledNoticePending = true;
	LogDisabledIfNeeded();
}

void SoftBodyProviders::SetReady(ID3D11Device* a_device, bool a_ready)
{
	// GPU references queued by other threads on a single-threaded device are released here.
	std::vector<RetiredPublication> retired;
	frameLockMs = 0;
	frameCallbackMs = 0;
	frameCallbackCount = 0;
	auto lock = LockForRender();
	registry.renderThread = std::this_thread::get_id();
	retired.swap(registry.retired);
	if (registry.device.get() != a_device) {
		for (const auto& [id, provider] : registry.providers) {
			if (provider->views)
				RetirePublication(*provider);
		}
		registry.device.copy_from(a_device);
		registry.gpuSupported = a_device && a_device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
		registry.singleThreadedDevice = a_device && (a_device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED);
		registry.lastRenderFrame.reset();
	}
	registry.ready = a_ready;
	if (!a_ready)
		FinishFrameTimings();
}

void SoftBodyProviders::RunCallbacks(uint64_t a_renderFrame, ID3D11DeviceContext* a_context)
{
	std::vector<std::pair<CSVertexDeformationProvider, std::shared_ptr<Provider>>> callbacks;
	{
		auto lock = LockForRender();
		if (!registry.ready || !a_context || registry.lastRenderFrame == a_renderFrame)
			return;
		registry.lastRenderFrame = a_renderFrame;
		for (const auto& [id, provider] : registry.providers) {
			if (provider->callback && !provider->retiring)
				callbacks.emplace_back(id, provider);
		}
	}

	for (const auto& [id, provider] : callbacks) {
		{
			auto lock = LockForRender();
			if (provider->retiring)
				continue;
			provider->runningCallback = true;
		}
		inProviderCallback = true;
		bool failed = false;
		const auto start = Clock::now();
		try {
			provider->callback(id, a_renderFrame, a_context, provider->userData);
		} catch (...) {
			failed = true;
		}
		frameCallbackMs += ElapsedMs(start);
		++frameCallbackCount;
		inProviderCallback = false;
		{
			auto lock = LockForRender();
			provider->runningCallback = false;
		}
		registry.callbackDone.notify_all();
		if (failed)
			SKSE::log::error("[Soft Body] Vertex deformation provider {} threw from its render callback", id);
	}
}

std::vector<std::shared_ptr<const Publication>> SoftBodyProviders::Snapshot()
{
	std::vector<std::shared_ptr<const Publication>> publications;
	auto lock = LockForRender();
	FinishFrameTimings();
	if (!registry.ready)
		return publications;
	publications.reserve(registry.providers.size());
	for (const auto& [id, provider] : registry.providers) {
		if (provider->publication && !provider->retiring) {
			publications.push_back(provider->publication);
			provider->sampled = provider->publication->serial;
		}
	}
	return publications;
}
