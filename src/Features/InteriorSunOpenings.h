#pragma once

#include "Buffer.h"
#include <d3d11_1.h>

namespace InteriorSunOpenings
{
	/** @brief Convert NiTransform to the row-vector convention used by the pane and shell shaders. */
	inline DirectX::XMMATRIX WorldMatrix(const RE::NiTransform& transform)
	{
		const auto& r = transform.rotate.entry;
		const auto& t = transform.translate;
		const float s = transform.scale;
		return DirectX::XMMatrixSet(
			s * r[0][0], s * r[1][0], s * r[2][0], 0,
			s * r[0][1], s * r[1][1], s * r[2][1], 0,
			s * r[0][2], s * r[1][2], s * r[2][2], 0,
			t.x, t.y, t.z, 1);
	}

	/** @brief Preserve the engine state touched by pane, shell and preview draws, including ranged constant buffers. */
	class GraphicsScope
	{
	public:
		explicit GraphicsScope(ID3D11DeviceContext* context);
		~GraphicsScope();
		GraphicsScope(const GraphicsScope&) = delete;
		GraphicsScope& operator=(const GraphicsScope&) = delete;

	private:
		ID3D11DeviceContext* ctx;
		winrt::com_ptr<ID3D11DeviceContext1> ctx1;
		winrt::com_ptr<ID3D11InputLayout> layout;
		winrt::com_ptr<ID3D11Buffer> vb, ib, vsConstants, psConstants, alphaReference;
		UINT stride{}, offset{}, indexOffset{}, first[3]{}, count[3]{};
		DXGI_FORMAT indexFormat{};
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11HullShader> hs;
		winrt::com_ptr<ID3D11DomainShader> ds;
		winrt::com_ptr<ID3D11GeometryShader> gs;
		winrt::com_ptr<ID3D11PixelShader> ps;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		ID3D11ShaderResourceView* inputs[2]{};
		winrt::com_ptr<ID3D11RasterizerState> raster;
		UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		winrt::com_ptr<ID3D11DepthStencilView> depth;
		winrt::com_ptr<ID3D11DepthStencilState> depthState;
		winrt::com_ptr<ID3D11BlendState> blend;
		float factor[4]{};
		UINT stencilRef{}, sampleMask{};
	};

	struct Projection
	{
		UINT target{}, slice{};
		float4x4 worldToShadow;
		D3D11_VIEWPORT viewport{};
		float3 direction{};
		float rimClearance{};
	};

	struct ShellShape
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiTransform transform;
		bool operator==(const ShellShape&) const = default;
	};

	struct ShadowMapPreview
	{
		static constexpr UINT kPreviewSize = 512;
		struct Cascade
		{
			std::unique_ptr<Texture2D> image;
			bool drawn{};
		};
		explicit ShadowMapPreview(size_t count) : cascades(count) {}
		/** Renders a native depth slice and its accepted entry mask for the feature menu. */
		void Draw(size_t index, const Projection& projection, ID3D11ShaderResourceView* entries, ID3D11VertexShader* fullscreen, ID3D11RasterizerState* raster);
		std::vector<Cascade> cascades;
		bool visibleThisFrame{};

	private:
		winrt::com_ptr<ID3D11PixelShader> shader;
		std::unique_ptr<ConstantBuffer> constants;
		bool failed{};
	};

	struct Detector
	{
		/** Updates the structural geometry used to find openings in the loaded interior. */
		void SetShell(std::vector<ShellShape> shapes);
		/** Prepares the native cascade projection for the cell's physical openings. */
		bool Prepare(Projection& projection, UINT target, UINT slice, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust, float minimumWidth, float maximumWidth, float depthDrop, int rimCoverage, bool doubleSided, bool traceRims);
		/** Combines admitted openings with authored panes and closes the remaining native shadow texels. */
		void Draw(const Projection& projection, ID3D11ShaderResourceView* panes, ID3D11RenderTargetView* mergedTarget, ID3D11ShaderResourceView* mergedEntries,
			ID3D11VertexShader* fullscreen, ID3D11RasterizerState* raster, ID3D11DepthStencilState* writeDepth,
			const std::array<winrt::com_ptr<ID3D11SamplerState>, 4>& materialSamplers, ShadowMapPreview* preview, size_t cascadeIndex);

	private:
		struct Grid
		{
			struct Level
			{
				std::unique_ptr<Texture2D> depth, rim;
			};
			std::vector<Level> levels;
			std::unique_ptr<Texture2D> candidates, centers;
			std::unique_ptr<Buffer> regions;
		};
		struct Face
		{
			std::unique_ptr<Buffer> cells, drawArgs;
			float4x4 gridToWorld;
		};
		bool Initialize();
		void BuildFace(Face& face, float3 axis, ID3D11RasterizerState* raster, const std::array<winrt::com_ptr<ID3D11SamplerState>, 4>& materialSamplers);
		void RefineRims();
		void FitGrid(float3 ray, float minimumWidth);
		void RasterizeShell(ID3D11RasterizerState* backCull, const std::array<winrt::com_ptr<ID3D11SamplerState>, 4>& materialSamplers);
		Grid grid;
		std::unique_ptr<Buffer> rimChanges, rimReadback;
		std::array<Face, 6> faces;
		std::vector<ShellShape> shell;
		bool failed{}, forceDoubleSided{}, traceRims{};
		float width{}, maximumWidth{}, drop{}, pitch{}, depthRange{};
		UINT coverage{};
		float3 u{}, v{}, gridOrigin{};
		float4x4 worldToClip{};
		std::unique_ptr<ConstantBuffer> constants, shapeConstants;
		winrt::com_ptr<ID3DBlob> shellBytecode;
		winrt::com_ptr<ID3D11VertexShader> shellVS, openingVS;
		winrt::com_ptr<ID3D11PixelShader> depthPS, cutoutPS;
		winrt::com_ptr<ID3D11RasterizerState> twoSidedRaster;
		winrt::com_ptr<ID3D11BlendState> nearestDepth, furthestEntry;
		std::unordered_map<UINT, winrt::com_ptr<ID3D11InputLayout>> layouts;
		winrt::com_ptr<ID3D11ComputeShader> reduceDepth, findRims, refineRims, findCenters, extendRims, makeEntries;
		winrt::com_ptr<ID3D11ComputeShader> seedRegions, joinRegions, measureRims, classifyOpenings;
		winrt::com_ptr<ID3D11PixelShader> merge, closeDepth;
	};
}
