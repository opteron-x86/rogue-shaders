#pragma once

#include <d3d11.h>
#include <memory>
#include <vector>
#include <winrt/base.h>

#include "CSVertexDeformationAPI.h"

namespace SoftBodyProviders
{
	using SurfaceRecords = std::vector<CSVertexDeformationSurface>;
	using VertexRecords = std::vector<CSVertexDeformationVertex>;
	using ContactRecords = std::vector<CSVertexDeformationContact>;

	struct Shape
	{
		const void* geometry = nullptr;
		const void* vertexBuffer = nullptr;
		uint32_t generation = 0;
		uint32_t vertexCount = 0;
		uint32_t firstVertex = 0;
		uint32_t firstContact = 0;
		bool rest = false;
		// Shapes of one publication given the same records, such as layers drawn over a body, share one copy.
		std::shared_ptr<const VertexRecords> vertices;
		std::shared_ptr<const ContactRecords> contacts;
		std::shared_ptr<const SurfaceRecords> surfaces;
		winrt::com_ptr<ID3D11ShaderResourceView> vertexView;
		winrt::com_ptr<ID3D11ShaderResourceView> contactView;
	};

	struct Publication
	{
		uint64_t provider = 0;
		uint64_t serial = 0;
		std::vector<Shape> shapes;
	};

	struct TimingStats
	{
		double callbackMs = 0;
		double callbackEmaMs = 0;
		double lockMs = 0;
		double lockEmaMs = 0;
		double copyMs = 0;
		double copyEmaMs = 0;
		uint64_t lastSerial = 0;
		uint32_t providerCount = 0;
		uint32_t callbackCount = 0;
	};

	/** @brief Render-frame totals and the latest accepted publication across providers. */
	TimingStats GetTimingStats();

	D3D11_SHADER_RESOURCE_VIEW_DESC ViewOfRecords(uint32_t a_count);

	// Called once after loading the startup config, before any runtime config switches.
	void NotifyDisabledAtBoot();

	// These are called by the renderer in order on its render thread.
	void SetReady(ID3D11Device* a_device, bool a_ready);
	void RunCallbacks(uint64_t a_renderFrame, ID3D11DeviceContext* a_context);
	std::vector<std::shared_ptr<const Publication>> Snapshot();
}
