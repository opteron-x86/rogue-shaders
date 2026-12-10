// Inspired by Unrimp rendering engine's separable blur implementation
// Credits: Christian Ofenberg and the Unrimp project (https://github.com/cofenberg/unrimp)
// License: MIT License

#include "BackgroundBlur.h"
#include "../Features/HDRDisplay.h"
#include "../Features/PerformanceOverlay.h"
#include "../Features/Upscaling.h"
#include "../Globals.h"
#include "../Menu.h"
#include "../ShaderCache.h"
#include "../State.h"
#include "../Util.h"
#include "ThemeManager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <imgui.h>
#include <imgui_internal.h>
#include <vector>

#include "RE/Skyrim.h"

using namespace std::literals;

// The scene is box-filtered to this fraction of its resolution, the level the finished blur is read back at
constexpr UINT BOX_DOWNSAMPLE_FACTOR = 4;

// Blur levels: the quarter-resolution box average, then dual-filter halvings to 1/8 and 1/16
constexpr size_t BLUR_LEVEL_COUNT = 3;

// Extra pixels added around scissor rect for anti-aliased rounded corner edges
constexpr float SCISSOR_AA_PADDING = 2.0f;

// Vertex count for a fullscreen triangle draw call
constexpr UINT FULLSCREEN_TRIANGLE_VERTICES = 3;

// How far a docked window's background vertices may sit from its rect: anti-aliased fills put their
// opaque vertices half a pixel inside the shape
constexpr float DOCKED_FILL_TOLERANCE = 0.5f;

// Encoding of the theme's glass tint, like every ImGui colour (the HDR UI composite decodes the UI with gamma 2.2)
constexpr float GLASS_TINT_GAMMA = 2.2f;

namespace BackgroundBlur
{
	// Module-local state
	namespace
	{
		std::mutex resourceMutex;
		bool enabled = false;
		bool csEditorActive = false;
		float fade = 1.0f;

		// Glass decision for the frame being built: PrepareGlassFrame makes it, RenderBackgroundBlur uses it up
		bool glassFrame = false;
		std::vector<ImGuiID> glassWindows;  // Windows whose WindowBg fill PrepareGlassFrame cleared this frame
		// False after a frame whose blur could not be drawn (no source, missing resources), so the next frame keeps
		// the window backgrounds instead of clearing them for glass that would not come; a drawn blur sets it again
		bool lastBlurDrawn = true;

		// DirectX resources (RAII managed)
		winrt::com_ptr<ID3D11VertexShader> vertexShader;
		winrt::com_ptr<ID3D11PixelShader> downsamplePixelShader;  // Scene to quarter resolution, 4x4 box average
		winrt::com_ptr<ID3D11PixelShader> downPixelShader;        // Dual filter, halves the resolution
		winrt::com_ptr<ID3D11PixelShader> upPixelShader;          // Dual filter, doubles the resolution
		winrt::com_ptr<ID3D11PixelShader> compositePixelShader;   // Rounded-rect composite, plain blur or glass
		winrt::com_ptr<ID3D11PixelShader> clearPixelShader;       // For rounded corner UI buffer clearing
		winrt::com_ptr<ID3D11Buffer> constantBuffer;
		winrt::com_ptr<ID3D11Buffer> windowConstantBuffer;  // For window rect, corner radius and glass
		winrt::com_ptr<ID3D11SamplerState> samplerState;
		winrt::com_ptr<ID3D11BlendState> blendState;
		winrt::com_ptr<ID3D11RasterizerState> rasterizerState;         // Blur passes
		winrt::com_ptr<ID3D11RasterizerState> scissorRasterizerState;  // Window composites

		// Blend state for blending the pre-multiplied UI buffer (HUD) into the downsampled scene
		winrt::com_ptr<ID3D11BlendState> compositeBlendState;

		struct BlurLevel
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11RenderTargetView> rtv;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			UINT width = 0;
			UINT height = 0;
		};

		// [0] = 1/4, [1] = 1/8, [2] = 1/16 of the source; after the up passes [0] holds the finished blur
		std::array<BlurLevel, BLUR_LEVEL_COUNT> blurLevels;

		// Cached SRV for non-upscaling path (avoids per-frame CreateShaderResourceView)
		winrt::com_ptr<ID3D11ShaderResourceView> cachedSourceSRV;
		ID3D11Texture2D* cachedSourceTexture = nullptr;  // raw pointer for cache invalidation check

		UINT textureWidth = 0;
		UINT textureHeight = 0;
		DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;

		bool initialized = false;
		bool initializationFailed = false;

		// Mirrors cbuffer BlurBuffer in BackgroundBlurDualFilter.hlsl
		struct BlurConstants
		{
			float texelSize[4];  // xy = texel size of the pass input in UV, zw = unused
		};
		static_assert(sizeof(BlurConstants) % 16 == 0, "BlurConstants must be 16-byte packed");

		// Mirrors cbuffer WindowBuffer in BackgroundBlurComposite.hlsl
		struct WindowConstants
		{
			float windowRect[4];     // x = minX, y = minY, z = maxX, w = maxY (in pixels)
			float windowParams[4];   // x = cornerRadius, y = screenWidth, z = screenHeight, w = fullscreen
			float fadeParams[4];     // x = fade, y = glass (1 = frosted glass), zw = blurred texture texel size in UV
			float glassTint[4];      // rgb = tint (display gamma, BT.709), w = saturation multiplier
			float glassScrim[4];     // x = tint opacity min, y = tint opacity max, z = luminance pivot, w = opacity per unit of luminance
			float glassSurface[4];   // x = grain, y = edge light, z = top edge light scale, w = light tint (1 = opacity follows darkness)
			float glassEncoding[4];  // x = backdrop linear (1) or signed gamma 2.2 (0), y = backdrop value of UI white, z = BT.2020 primaries (1)
		};
		static_assert(sizeof(WindowConstants) % 16 == 0, "WindowConstants must be 16-byte packed");

		/** @brief Glass look and backdrop encoding for one frame, shared by every window. */
		struct GlassParams
		{
			float tint[3] = {};
			float saturation = 1.0f;
			float opacityMin = 0.0f;
			float opacityMax = 0.0f;
			float grain = 0.0f;
			float edgeLight = 0.0f;
			bool lightTint = false;
			bool backdropLinear = false;
			float uiWhite = 1.0f;
			bool bt2020 = false;
		};

		/** @brief One composite: a window's rect, or the whole screen in CS editor mode. */
		struct CompositeTarget
		{
			ImVec2 min;
			ImVec2 max;
			float cornerRadius = 0.0f;
			bool glass = false;
			bool fullscreen = false;
		};
		std::vector<CompositeTarget> compositeTargets;  // Rebuilt each frame, kept for its capacity

		struct UIBufferViews
		{
			ID3D11ShaderResourceView* srv = nullptr;
			ID3D11RenderTargetView* rtv = nullptr;
		};

		/** @brief Saves the pipeline state the blur passes change and restores it when it goes out of scope. */
		class PipelineStateGuard
		{
		public:
			explicit PipelineStateGuard(ID3D11DeviceContext* a_context) :
				context(a_context)
			{
				context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, renderTargets, &depthStencil);
				context->OMGetBlendState(&blend, blendFactor, &sampleMask);
				context->RSGetState(&rasterizer);
				context->RSGetViewports(&viewportCount, viewports);
				context->RSGetScissorRects(&scissorCount, scissors);
				context->IAGetInputLayout(&inputLayout);
				context->IAGetPrimitiveTopology(&topology);
				context->VSGetShader(&vertex, nullptr, nullptr);
				context->GSGetShader(&geometry, nullptr, nullptr);
				context->PSGetShader(&pixel, nullptr, nullptr);
				context->PSGetConstantBuffers(0, CONSTANT_BUFFER_COUNT, constantBuffers);
				context->PSGetShaderResources(0, 1, &shaderResource);
				context->PSGetSamplers(0, 1, &sampler);
			}

			~PipelineStateGuard()
			{
				context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, renderTargets, depthStencil);
				context->OMSetBlendState(blend, blendFactor, sampleMask);
				context->RSSetState(rasterizer);
				context->RSSetViewports(viewportCount, viewports);
				context->RSSetScissorRects(scissorCount, scissors);
				context->IASetInputLayout(inputLayout);
				context->IASetPrimitiveTopology(topology);
				context->VSSetShader(vertex, nullptr, 0);
				context->GSSetShader(geometry, nullptr, 0);
				context->PSSetShader(pixel, nullptr, 0);
				context->PSSetConstantBuffers(0, CONSTANT_BUFFER_COUNT, constantBuffers);
				context->PSSetShaderResources(0, 1, &shaderResource);
				context->PSSetSamplers(0, 1, &sampler);

				for (auto* rtv : renderTargets)
					Release(rtv);
				for (auto* buffer : constantBuffers)
					Release(buffer);
				Release(depthStencil);
				Release(blend);
				Release(rasterizer);
				Release(inputLayout);
				Release(vertex);
				Release(geometry);
				Release(pixel);
				Release(shaderResource);
				Release(sampler);
			}

			PipelineStateGuard(const PipelineStateGuard&) = delete;
			PipelineStateGuard& operator=(const PipelineStateGuard&) = delete;

		private:
			static constexpr UINT CONSTANT_BUFFER_COUNT = 2;  // b0 blur, b1 window

			static void Release(IUnknown* object)
			{
				if (object)
					object->Release();
			}

			ID3D11DeviceContext* context;
			ID3D11RenderTargetView* renderTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
			ID3D11DepthStencilView* depthStencil = nullptr;
			ID3D11BlendState* blend = nullptr;
			FLOAT blendFactor[4] = {};
			UINT sampleMask = 0;
			ID3D11RasterizerState* rasterizer = nullptr;
			UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
			UINT scissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
			ID3D11InputLayout* inputLayout = nullptr;
			D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
			ID3D11VertexShader* vertex = nullptr;
			ID3D11GeometryShader* geometry = nullptr;
			ID3D11PixelShader* pixel = nullptr;
			ID3D11Buffer* constantBuffers[CONSTANT_BUFFER_COUNT] = {};
			ID3D11ShaderResourceView* shaderResource = nullptr;
			ID3D11SamplerState* sampler = nullptr;
		};

		bool ShouldUseD3D12UIBufferForBlur()
		{
			return globals::features::hdrDisplay.ShouldUseD3D12UIBuffer();
		}

		UIBufferViews GetD3D12UIBufferViews(const DX12SwapChain::BlurResources& res)
		{
			return { res.uiBufferSRV, res.uiBufferRTV };
		}

		UIBufferViews GetHDRUIBufferViews(HDRDisplay& hdr, Upscaling& upscaling)
		{
			if (upscaling.d3d12SwapChainActive && ShouldUseD3D12UIBufferForBlur())
				return GetD3D12UIBufferViews(upscaling.GetBlurResources());

			if (hdr.uiTexture && hdr.uiTexture->srv && hdr.uiTexture->rtv)
				return { hdr.uiTexture->srv.get(), hdr.uiTexture->rtv.get() };

			return {};
		}

		bool IsMainOrLoadingMenuOpen()
		{
			auto* state = globals::state;
			return state && state->IsMainOrLoadingMenuOpen(globals::game::ui);
		}

		bool IsStartupMenuBlurSourceReady(SIE::ShaderCache* shaderCache)
		{
			return !shaderCache || (shaderCache->menuLoaded && !shaderCache->IsCompiling());
		}

		bool ShouldSkipStartupMenuBlur()
		{
			return IsMainOrLoadingMenuOpen() &&
			       !IsStartupMenuBlurSourceReady(globals::shaderCache);
		}

		bool IsPerformanceOverlay(const ImGuiWindow* window)
		{
			return window->Name && std::string_view(window->Name).ends_with(PerformanceOverlay::kWindowId);
		}

		/**
		 * @brief Whether a window gets the per-window blur: displayed root windows and docked windows that draw a
		 * background, except tooltips and the Performance Overlay. A docked window inside a dock host that gets the
		 * blur is covered by the host's composite. PrepareGlassFrame and RenderBackgroundBlur both ask this, so the
		 * windows whose WindowBg fill is cleared are exactly the ones the glass is drawn behind.
		 */
		bool IsBlurredWindow(const ImGuiWindow* window)
		{
			// Active is still true after Render (WasActive is stale until the next NewFrame); Hidden windows are not drawn
			if (!window || !window->Active || window->Hidden || window->SkipItems)
				return false;

			// Child windows, popups and menus belong to their parent; docked windows are visually independent
			if (window->ParentWindow && !window->DockIsActive)
				return false;

			if (window->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_NoBackground))
				return false;

			// The Performance Overlay stays over gameplay with its own opacity and no blur
			if (IsPerformanceOverlay(window))
				return false;

			if (window->DockIsActive && window->DockNode && IsBlurredWindow(window->DockNode->HostWindow))
				return false;

			return true;
		}

		/**
		 * @brief Sets the alpha of a window's WindowBg fill. ImGui draws a window's background before anything else in
		 * it, so the fill is the run of fill-coloured vertices that opens the window's draw list; a docked window's
		 * background goes into its dock host's list instead, so there it is the fill-coloured vertices inside the
		 * window's rect. Only vertices with alpha are the fill's body; its zero-alpha anti-aliasing fringe is left alone.
		 * @return True when a visible fill was found, i.e. the window's background is the theme's WindowBg.
		 */
		bool SetWindowFillAlpha(const ImGuiWindow& window, ImU32 fillRGB, float alpha)
		{
			const ImU32 fillColor = fillRGB | (static_cast<ImU32>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f) << IM_COL32_A_SHIFT);
			bool found = false;
			const auto patch = [&](ImDrawVert& vertex) {
				if ((vertex.col & IM_COL32_A_MASK) == 0)
					return;
				vertex.col = fillColor;
				found = true;
			};

			if (window.DockIsActive) {
				const ImGuiWindow* host = window.DockNode ? window.DockNode->HostWindow : nullptr;
				if (!host || !host->DrawList)
					return false;
				ImRect rect = window.Rect();
				rect.Expand(DOCKED_FILL_TOLERANCE);
				for (auto& vertex : host->DrawList->VtxBuffer) {
					if ((vertex.col & ~IM_COL32_A_MASK) == fillRGB && rect.Contains(vertex.pos))
						patch(vertex);
				}
				return found;
			}

			// ImGui skips a transparent fill, so a window that zeroed its background alpha to draw its own backdrop opens
			// with that backdrop instead and has nothing to clear. A dock host always zeroes its own, so its run is the
			// fills of its docked windows.
			if (!window.DrawList)
				return false;
			for (auto& vertex : window.DrawList->VtxBuffer) {
				if ((vertex.col & ~IM_COL32_A_MASK) != fillRGB)
					break;
				patch(vertex);
			}
			return found;
		}

		/** @brief Whether this frame's blur can draw glass, judged before the blur runs. */
		bool IsGlassAvailable()
		{
			// The CS Editor's fullscreen blur sits behind its own dimming layers and windows, so it stays plain
			if (!enabled || !initialized || initializationFailed || csEditorActive || fade <= 0.0f || !lastBlurDrawn)
				return false;
			const auto* menu = globals::menu;
			if (!menu || !menu->GetTheme().GlassEnabled)
				return false;
			return !ShouldSkipStartupMenuBlur();
		}

		bool IsSrgbFormat(DXGI_FORMAT format)
		{
			return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
			       format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
		}

		/**
		 * @brief The theme's glass look, clamped again since the shader takes it verbatim, and how the backdrop is encoded.
		 * @param hdr HDR Display when the blur runs on its scene texture, else null (SDR back buffer).
		 */
		GlassParams ResolveGlassParams(const HDRDisplay* hdr, DXGI_FORMAT backdropFormat)
		{
			using C = ThemeManager::Constants;
			const auto& theme = globals::menu->GetTheme();
			const auto clampField = [](float value, float lo, float hi, float fallback) {
				return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
			};

			GlassParams params;
			const float tint[3] = { theme.GlassTint.x, theme.GlassTint.y, theme.GlassTint.z };
			const float defaultTint[3] = { C::GLASS_DEFAULT_TINT.x, C::GLASS_DEFAULT_TINT.y, C::GLASS_DEFAULT_TINT.z };
			constexpr float bt709Luminance[3] = { 0.2126f, 0.7152f, 0.0722f };
			float tintLuminance = 0.0f;
			for (size_t i = 0; i < 3; ++i) {
				params.tint[i] = clampField(tint[i], 0.0f, 1.0f, defaultTint[i]);
				tintLuminance += bt709Luminance[i] * std::pow(params.tint[i], GLASS_TINT_GAMMA);
			}
			params.lightTint = tintLuminance > C::GLASS_LIGHT_TINT_LUMINANCE;
			params.saturation = clampField(theme.GlassSaturation, 0.0f, C::GLASS_SATURATION_MAX, C::GLASS_DEFAULT_SATURATION);
			params.opacityMin = clampField(theme.GlassOpacityMin, 0.0f, 1.0f, C::GLASS_DEFAULT_OPACITY_MIN);
			params.opacityMax = (std::max)(params.opacityMin, clampField(theme.GlassOpacityMax, 0.0f, 1.0f, C::GLASS_DEFAULT_OPACITY_MAX));
			params.grain = clampField(theme.GlassGrain, 0.0f, C::GLASS_GRAIN_MAX, C::GLASS_DEFAULT_GRAIN);
			params.edgeLight = clampField(theme.GlassEdgeLight, 0.0f, C::GLASS_EDGE_LIGHT_MAX, C::GLASS_DEFAULT_EDGE_LIGHT);

			if (!hdr) {
				// SDR: the back buffer holds display gamma, unless an sRGB view linearises it
				params.backdropLinear = IsSrgbFormat(backdropFormat);
				return params;
			}

			// HDR: the blur runs on hdrTexture before HDROutputCS composites the UI and encodes PQ, so the backdrop is the
			// scene as that shader reads it, where 1.0 is paper white: linear when Linear Lighting or Post Processing owns
			// the output (Post Processing in BT.2020 primaries), signed gamma 2.2 otherwise. The UI lands at uiBrightness
			// times paper white, except over the main menu and loading screens. Mirrors HDROutputCS.hlsl.
			const auto data = hdr->BuildHDRData();
			const bool mainOrLoading = data.pad0 > 0.5f;
			const bool postProcessingOutput = !mainOrLoading &&
			                                  globals::state->GetSharedData().TonemapOwner == static_cast<uint>(State::TonemapOwner::kPostProcessing);
			params.backdropLinear = data.isSceneLinear > 0.5f || postProcessingOutput;
			params.bt2020 = postProcessingOutput;
			const float uiWhite = mainOrLoading ? 1.0f : data.uiBrightness;
			params.uiWhite = std::isfinite(uiWhite) && uiWhite > 0.0f ? uiWhite : 1.0f;
			return params;
		}

		// Release all blur texture resources; caller must hold resourceMutex
		void ReleaseBlurTextures()
		{
			for (auto& level : blurLevels)
				level = {};
			textureWidth = 0;
			textureHeight = 0;
			textureFormat = DXGI_FORMAT_UNKNOWN;
		}

		// Create a Texture2D with associated RTV and SRV
		bool CreateTextureSet(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc,
			winrt::com_ptr<ID3D11Texture2D>& tex,
			winrt::com_ptr<ID3D11RenderTargetView>& rtv,
			winrt::com_ptr<ID3D11ShaderResourceView>& srv,
			const char* name)
		{
			if (FAILED(device->CreateTexture2D(&desc, nullptr, tex.put()))) {
				logger::error("Failed to create {} texture", name);
				return false;
			}
			Util::SetResourceName(tex.get(), "BackgroundBlur::%s", name);
			if (FAILED(device->CreateRenderTargetView(tex.get(), nullptr, rtv.put()))) {
				logger::error("Failed to create {} RTV", name);
				return false;
			}
			Util::SetResourceName(rtv.get(), "BackgroundBlur::%s RTV", name);
			if (FAILED(device->CreateShaderResourceView(tex.get(), nullptr, srv.put()))) {
				logger::error("Failed to create {} SRV", name);
				return false;
			}
			Util::SetResourceName(srv.get(), "BackgroundBlur::%s SRV", name);
			return true;
		}

		/** @brief (Re)creates the blur levels for a source of this size and format; a no-op when they already match. */
		void CreateBlurTextures(UINT width, UINT height, DXGI_FORMAT format)
		{
			std::lock_guard<std::mutex> lock(resourceMutex);

			if (width == textureWidth && height == textureHeight && format == textureFormat && blurLevels[0].texture) {
				return;
			}

			auto device = globals::d3d::device;
			if (!device) {
				return;
			}

			ReleaseBlurTextures();

			static constexpr std::array<const char*, BLUR_LEVEL_COUNT> levelNames = { "blur 1/4", "blur 1/8", "blur 1/16" };

			D3D11_TEXTURE2D_DESC texDesc = {};
			texDesc.Width = (std::max)(1u, width / BOX_DOWNSAMPLE_FACTOR);
			texDesc.Height = (std::max)(1u, height / BOX_DOWNSAMPLE_FACTOR);
			texDesc.MipLevels = 1;
			texDesc.ArraySize = 1;
			texDesc.Format = format;
			texDesc.SampleDesc.Count = 1;
			texDesc.Usage = D3D11_USAGE_DEFAULT;
			texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

			for (size_t i = 0; i < BLUR_LEVEL_COUNT; ++i) {
				auto& level = blurLevels[i];
				if (!CreateTextureSet(device, texDesc, level.texture, level.rtv, level.srv, levelNames[i])) {
					ReleaseBlurTextures();
					return;
				}
				level.width = texDesc.Width;
				level.height = texDesc.Height;
				texDesc.Width = (std::max)(1u, texDesc.Width / 2);
				texDesc.Height = (std::max)(1u, texDesc.Height / 2);
			}

			textureWidth = width;
			textureHeight = height;
			textureFormat = format;
		}

		/** @brief Binds the state every blur and composite pass shares; caller holds resourceMutex and a PipelineStateGuard. */
		void BindSharedState(ID3D11DeviceContext* context)
		{
			context->IASetInputLayout(nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->VSSetShader(vertexShader.get(), nullptr, 0);
			context->GSSetShader(nullptr, nullptr, 0);
			ID3D11SamplerState* sampler = samplerState.get();
			context->PSSetSamplers(0, 1, &sampler);
			ID3D11Buffer* buffers[2] = { constantBuffer.get(), windowConstantBuffer.get() };
			context->PSSetConstantBuffers(0, 2, buffers);
		}

		/**
		 * @brief Blurs the source once for the frame: a 4x4 box down to quarter resolution, the HUD blended in, then the dual
		 * filter down to 1/16 and back up. Leaves the result in blurLevels[0]. Caller holds resourceMutex.
		 */
		void BuildBlurredBackdrop(ID3D11DeviceContext* context, ID3D11ShaderResourceView* sourceSRV, UINT sourceWidth, UINT sourceHeight,
			ID3D11ShaderResourceView* uiBufferSRV, bool blurHud)
		{
			ID3D11ShaderResourceView* nullSRV = nullptr;
			context->RSSetState(rasterizerState.get());
			context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);

			const auto runPass = [&](ID3D11PixelShader* shader, ID3D11ShaderResourceView* input, UINT inputWidth, UINT inputHeight, const BlurLevel& output) {
				const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<FLOAT>(output.width), static_cast<FLOAT>(output.height), 0.0f, 1.0f };
				context->RSSetViewports(1, &viewport);
				ID3D11RenderTargetView* rtv = output.rtv.get();
				context->OMSetRenderTargets(1, &rtv, nullptr);
				const BlurConstants constants{ { 1.0f / static_cast<float>(inputWidth), 1.0f / static_cast<float>(inputHeight), 0.0f, 0.0f } };
				context->UpdateSubresource(constantBuffer.get(), 0, nullptr, &constants, 0, 0);
				context->PSSetShader(shader, nullptr, 0);
				context->PSSetShaderResources(0, 1, &input);
				context->Draw(FULLSCREEN_TRIANGLE_VERTICES, 0);
				context->PSSetShaderResources(0, 1, &nullSRV);
			};

			runPass(downsamplePixelShader.get(), sourceSRV, sourceWidth, sourceHeight, blurLevels[0]);

			// Blend the UI buffer (pre-multiplied alpha) in at quarter resolution, so the HUD under a window blurs with the scene.
			// The HUD is only blurred and cleared at full strength; while fading it stays sharp, so it never pops
			if (blurHud && uiBufferSRV && compositeBlendState) {
				context->OMSetBlendState(compositeBlendState.get(), nullptr, 0xFFFFFFFF);
				runPass(downsamplePixelShader.get(), uiBufferSRV, sourceWidth, sourceHeight, blurLevels[0]);
				context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
			}

			for (size_t i = 1; i < BLUR_LEVEL_COUNT; ++i) {
				const auto& input = blurLevels[i - 1];
				runPass(downPixelShader.get(), input.srv.get(), input.width, input.height, blurLevels[i]);
			}

			// Back up: by now each level's downsampled content has been read, so it takes the upsampled result
			for (size_t i = BLUR_LEVEL_COUNT - 1; i > 0; --i) {
				const auto& input = blurLevels[i];
				runPass(upPixelShader.get(), input.srv.get(), input.width, input.height, blurLevels[i - 1]);
			}
		}

		/**
		 * @brief Draws the blurred backdrop into the target behind one window, masked to its rounded rect, as plain blur or
		 * glass, then cuts the same shape out of the UI buffer. Caller holds resourceMutex and has bound the shared state.
		 */
		void CompositeWindow(ID3D11DeviceContext* context, ID3D11RenderTargetView* targetRTV, UINT width, UINT height,
			const CompositeTarget& target, const GlassParams& glass, ID3D11RenderTargetView* uiBufferRTV, bool clearHud)
		{
			using C = ThemeManager::Constants;

			const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<FLOAT>(width), static_cast<FLOAT>(height), 0.0f, 1.0f };
			context->RSSetViewports(1, &viewport);

			// Expand scissor rect slightly for anti-aliased rounded corner edges
			D3D11_RECT scissorRect;
			scissorRect.left = static_cast<LONG>((std::max)(0.0f, target.min.x - SCISSOR_AA_PADDING));
			scissorRect.top = static_cast<LONG>((std::max)(0.0f, target.min.y - SCISSOR_AA_PADDING));
			scissorRect.right = static_cast<LONG>((std::min)(static_cast<FLOAT>(width), target.max.x + SCISSOR_AA_PADDING));
			scissorRect.bottom = static_cast<LONG>((std::min)(static_cast<FLOAT>(height), target.max.y + SCISSOR_AA_PADDING));
			context->RSSetState(scissorRasterizerState.get());
			context->RSSetScissorRects(1, &scissorRect);

			// Window constants are shared by the composite and the UI buffer clear
			const auto& blurred = blurLevels[0];
			const auto flag = [](bool value) { return value ? 1.0f : 0.0f; };
			const WindowConstants constants{
				{ target.min.x, target.min.y, target.max.x, target.max.y },
				{ target.cornerRadius, static_cast<float>(width), static_cast<float>(height), flag(target.fullscreen) },
				{ fade, flag(target.glass), 1.0f / static_cast<float>(blurred.width), 1.0f / static_cast<float>(blurred.height) },
				{ glass.tint[0], glass.tint[1], glass.tint[2], glass.saturation },
				{ glass.opacityMin, glass.opacityMax, C::GLASS_LUMA_PIVOT, C::GLASS_LUMA_SLOPE },
				{ glass.grain, glass.edgeLight, C::GLASS_EDGE_LIGHT_TOP_SCALE, flag(glass.lightTint) },
				{ flag(glass.backdropLinear), glass.uiWhite, flag(glass.bt2020), 0.0f },
			};
			context->UpdateSubresource(windowConstantBuffer.get(), 0, nullptr, &constants, 0, 0);

			context->OMSetRenderTargets(1, &targetRTV, nullptr);
			context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);
			context->PSSetShader(compositePixelShader.get(), nullptr, 0);
			ID3D11ShaderResourceView* blurredSRV = blurred.srv.get();
			context->PSSetShaderResources(0, 1, &blurredSRV);
			context->Draw(FULLSCREEN_TRIANGLE_VERTICES, 0);
			ID3D11ShaderResourceView* nullSRV = nullptr;
			context->PSSetShaderResources(0, 1, &nullSRV);

			// Clear UI buffer where blur was drawn (prevents HUD showing through)
			if (clearHud && uiBufferRTV) {
				context->OMSetRenderTargets(1, &uiBufferRTV, nullptr);
				// Unblended on purpose: a fade-scaled blend blacked out and flickered the D3D12 UI buffer
				context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
				context->PSSetShader(clearPixelShader.get(), nullptr, 0);
				context->Draw(FULLSCREEN_TRIANGLE_VERTICES, 0);
			}
		}

	}  // anonymous namespace

	bool Initialize()
	{
		std::lock_guard<std::mutex> lock(resourceMutex);

		if (initialized || initializationFailed) {
			return initialized;
		}

		auto device = globals::d3d::device;
		if (!device) {
			initializationFailed = true;
			return false;
		}

		// Compile shaders
		auto compileShader = [&](auto& shader, const wchar_t* path, const char* target, const char* entry, const char* name) -> bool {
			shader.attach(static_cast<decltype(shader.get())>(Util::CompileShader(path, {}, target, entry)));
			if (!shader) {
				logger::error("Failed to compile {}", name);
				initializationFailed = true;
				return false;
			}
			Util::SetResourceName(shader.get(), "BackgroundBlur::%s", entry);
			return true;
		};

		constexpr auto blurShaderPath = L"Data\\Shaders\\Menu\\BackgroundBlurDualFilter.hlsl";
		constexpr auto compositeShaderPath = L"Data\\Shaders\\Menu\\BackgroundBlurComposite.hlsl";
		if (!compileShader(vertexShader, blurShaderPath, "vs_5_0", "VS_Main", "blur vertex shader") ||
			!compileShader(downsamplePixelShader, blurShaderPath, "ps_5_0", "PS_Downsample", "blur downsample pixel shader") ||
			!compileShader(downPixelShader, blurShaderPath, "ps_5_0", "PS_Down", "blur down pixel shader") ||
			!compileShader(upPixelShader, blurShaderPath, "ps_5_0", "PS_Up", "blur up pixel shader") ||
			!compileShader(compositePixelShader, compositeShaderPath, "ps_5_0", "PS_Main", "composite blur pixel shader") ||
			!compileShader(clearPixelShader, compositeShaderPath, "ps_5_0", "PS_Clear", "clear pixel shader"))
			return false;

		auto checkCreate = [&](HRESULT hr, const char* name) -> bool {
			if (FAILED(hr)) {
				logger::error("Failed to create {}", name);
				initializationFailed = true;
				return false;
			}
			return true;
		};

		// Create constant buffers
		D3D11_BUFFER_DESC cbDesc = {};
		cbDesc.Usage = D3D11_USAGE_DEFAULT;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

		cbDesc.ByteWidth = sizeof(BlurConstants);
		if (!checkCreate(device->CreateBuffer(&cbDesc, nullptr, constantBuffer.put()), "blur constant buffer"))
			return false;
		Util::SetResourceName(constantBuffer.get(), "BackgroundBlur::BlurCB");

		cbDesc.ByteWidth = sizeof(WindowConstants);
		if (!checkCreate(device->CreateBuffer(&cbDesc, nullptr, windowConstantBuffer.put()), "window constant buffer"))
			return false;
		Util::SetResourceName(windowConstantBuffer.get(), "BackgroundBlur::WindowCB");

		// Create sampler state
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (!checkCreate(device->CreateSamplerState(&samplerDesc, samplerState.put()), "blur sampler state"))
			return false;
		Util::SetResourceName(samplerState.get(), "BackgroundBlur::Sampler");

		// Window composite: straight alpha over the scene, writing the mask times the fade to alpha
		D3D11_BLEND_DESC blendDesc = {};
		blendDesc.RenderTarget[0].BlendEnable = TRUE;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (!checkCreate(device->CreateBlendState(&blendDesc, blendState.put()), "blur blend state"))
			return false;
		Util::SetResourceName(blendState.get(), "BackgroundBlur::BlendState");

		// UI buffer into the downsample: pre-multiplied alpha (SrcBlend=ONE, DestBlendAlpha=INV_SRC_ALPHA)
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		if (!checkCreate(device->CreateBlendState(&blendDesc, compositeBlendState.put()), "composite blend state"))
			return false;
		Util::SetResourceName(compositeBlendState.get(), "BackgroundBlur::CompositeBlendState");

		// Rasterizer states: blur passes cover their whole target, window composites are scissored to the window
		D3D11_RASTERIZER_DESC rsDesc = {};
		rsDesc.FillMode = D3D11_FILL_SOLID;
		rsDesc.CullMode = D3D11_CULL_NONE;
		rsDesc.FrontCounterClockwise = FALSE;
		rsDesc.DepthClipEnable = TRUE;
		if (!checkCreate(device->CreateRasterizerState(&rsDesc, rasterizerState.put()), "rasterizer state"))
			return false;
		Util::SetResourceName(rasterizerState.get(), "BackgroundBlur::RasterizerState");

		rsDesc.ScissorEnable = TRUE;
		if (!checkCreate(device->CreateRasterizerState(&rsDesc, scissorRasterizerState.put()), "scissor rasterizer state"))
			return false;
		Util::SetResourceName(scissorRasterizerState.get(), "BackgroundBlur::ScissorRasterizerState");

		initialized = true;
		return true;
	}

	void PrepareGlassFrame(const std::unordered_map<ImGuiID, float>& fillAlphaFloor)
	{
		glassWindows.clear();
		glassFrame = IsGlassAvailable();
		if (!glassFrame)
			return;

		ImGuiContext* ctx = ImGui::GetCurrentContext();
		if (!ctx) {
			glassFrame = false;
			return;
		}

		// GetColorU32 scales only the alpha by the style alpha, so the RGB identifies the fill at any fade
		const ImU32 fillRGB = ImGui::GetColorU32(ImGuiCol_WindowBg) & ~IM_COL32_A_MASK;
		for (ImGuiWindow* window : ctx->Windows) {
			if (!IsBlurredWindow(window))
				continue;
			const auto floorIt = fillAlphaFloor.find(window->ID);
			const float keepAlpha = floorIt != fillAlphaFloor.end() && floorIt->second >= ThemeManager::Constants::OVERLAP_ALPHA_EPSILON ? floorIt->second : 0.0f;
			if (SetWindowFillAlpha(*window, fillRGB, keepAlpha))
				glassWindows.push_back(window->ID);
		}
	}

	void ReleaseSourceCache()
	{
		cachedSourceSRV = nullptr;
		cachedSourceTexture = nullptr;
	}

	void Cleanup()
	{
		std::lock_guard<std::mutex> lock(resourceMutex);

		vertexShader = nullptr;
		downsamplePixelShader = nullptr;
		downPixelShader = nullptr;
		upPixelShader = nullptr;
		compositePixelShader = nullptr;
		clearPixelShader = nullptr;
		constantBuffer = nullptr;
		windowConstantBuffer = nullptr;
		samplerState = nullptr;
		blendState = nullptr;
		compositeBlendState = nullptr;
		rasterizerState = nullptr;
		scissorRasterizerState = nullptr;

		ReleaseBlurTextures();

		ReleaseSourceCache();

		enabled = false;
		initialized = false;
		initializationFailed = false;
		glassFrame = false;
		glassWindows.clear();
		lastBlurDrawn = true;
	}

	void SetEnabled(bool enable)
	{
		enabled = enable;
	}

	void SetFade(float newFade)
	{
		fade = std::clamp(newFade, 0.0f, 1.0f);
	}

	void SetCSEditorActive(bool active)
	{
		csEditorActive = active;
	}

	void RenderBackgroundBlur()
	{
		// This frame's glass decision is used up here, drawn or not; a frame PrepareGlassFrame did not see gets none
		const bool glass = std::exchange(glassFrame, false);

		if (!enabled || fade <= 0.0f) {
			return;
		}

		if (!initialized || initializationFailed) {
			return;
		}

		auto device = globals::d3d::device;
		auto context = globals::d3d::context;
		if (!device || !context) {
			return;
		}

		// Check if upscaling with D3D12 swap chain is active
		auto& upscaling = globals::features::upscaling;
		bool useUpscalingBackbuffer = upscaling.d3d12SwapChainActive;

		auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
		bool hdrActive = hdr &&
		                 hdr->settings.enableHDR && hdr->hdrDataCB && hdr->outputTexture &&
		                 hdr->hdrTexture && hdr->hdrTexture->resource && hdr->hdrTexture->srv && hdr->hdrTexture->rtv;

		// Startup main/loading back buffer can be black until DataLoaded and initial shader work finish.
		if (ShouldSkipStartupMenuBlur())
			return;

		// Every return from here on is a blur that could not be drawn
		lastBlurDrawn = false;

		winrt::com_ptr<ID3D11Texture2D> currentTexture;
		winrt::com_ptr<ID3D11RenderTargetView> currentRTV;
		ID3D11ShaderResourceView* sourceSRV = nullptr;  // Non-owning; lifetime managed elsewhere
		UIBufferViews uiBuffer;

		if (hdrActive) {
			// HDR (any FG state): blur hdrTexture in place before ApplyHDR composites the UI. It holds the scene as
			// HDROutputCS reads it (see ResolveGlassParams); the plain blur works on those values as they are.
			// ApplyHDR then composites vanilla UI + ImGui on top of the blurred scene.
			currentTexture = hdr->hdrTexture->resource;
			sourceSRV = hdr->hdrTexture->srv.get();
			currentRTV = hdr->hdrTexture->rtv;

			uiBuffer = GetHDRUIBufferViews(*hdr, upscaling);
		} else if (useUpscalingBackbuffer) {
			// When D3D12 swap chain is active, get all resources in one call
			auto res = upscaling.GetBlurResources();
			if (!res.backbufferTex || !res.backbufferRTV || !res.backbufferSRV) {
				return;
			}
			currentTexture.copy_from(res.backbufferTex);
			currentRTV.copy_from(res.backbufferRTV);
			sourceSRV = res.backbufferSRV;

			// D3D12 HDR/FG can route vanilla UI into a separate buffer.
			if (ShouldUseD3D12UIBufferForBlur())
				uiBuffer = GetD3D12UIBufferViews(res);
		} else {
			// Normal path: get current render target
			ID3D11RenderTargetView* rawRTV = nullptr;
			context->OMGetRenderTargets(1, &rawRTV, nullptr);
			if (!rawRTV) {
				return;
			}
			currentRTV.attach(rawRTV);  // Takes ownership of the AddRef from OMGetRenderTargets

			// Get render target texture
			winrt::com_ptr<ID3D11Resource> currentRT;
			currentRTV->GetResource(currentRT.put());

			winrt::com_ptr<ID3D11Texture2D> tex;
			if (FAILED(currentRT->QueryInterface(IID_PPV_ARGS(tex.put()))) || !tex) {
				return;
			}
			currentTexture = tex;

			// Cache SRV for non-upscaling path (avoids CreateShaderResourceView every frame)
			if (cachedSourceTexture != currentTexture.get()) {
				cachedSourceSRV = nullptr;
				HRESULT hr = device->CreateShaderResourceView(currentTexture.get(), nullptr, cachedSourceSRV.put());
				if (FAILED(hr)) {
					logger::error("Failed to create cached source SRV for blur");
					return;
				}
				cachedSourceTexture = currentTexture.get();
			}
			sourceSRV = cachedSourceSRV.get();
		}

		D3D11_TEXTURE2D_DESC texDesc;
		currentTexture->GetDesc(&texDesc);

		// Create blur textures if needed (check format too for HDR toggle)
		CreateBlurTextures(texDesc.Width, texDesc.Height, texDesc.Format);

		// Snapshot the clean scene before the in-place HDR blur, for clean captures.
		if (hdrActive) {
			hdr->SnapshotCleanScene();
		}

		// What to composite, back to front: the CS editor takes one fullscreen pass (cheaper than per window, and it
		// keeps its own dimming, so no glass); otherwise every blurred window, as glass when PrepareGlassFrame cleared its fill
		compositeTargets.clear();
		if (csEditorActive) {
			compositeTargets.push_back({ ImVec2(0.0f, 0.0f), ImVec2(static_cast<float>(texDesc.Width), static_cast<float>(texDesc.Height)), 0.0f, false, true });
		} else if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
			for (ImGuiWindow* window : ctx->Windows) {
				if (!IsBlurredWindow(window))
					continue;
				// Rect() spans the whole window, title bar, custom headers and footers included
				const ImRect rect = window->Rect();
				const bool windowGlass = glass && std::ranges::find(glassWindows, window->ID) != glassWindows.end();
				compositeTargets.push_back({ rect.Min, rect.Max, window->WindowRounding, windowGlass, false });
			}
		}

		if (compositeTargets.empty()) {
			lastBlurDrawn = true;  // Nothing to draw is not a failure
			return;
		}

		const GlassParams glassParams = glass ? ResolveGlassParams(hdrActive ? hdr : nullptr, texDesc.Format) : GlassParams{};

		std::lock_guard<std::mutex> lock(resourceMutex);

		if (!vertexShader || !downsamplePixelShader || !downPixelShader || !upPixelShader || !compositePixelShader || !clearPixelShader ||
			!blurLevels[0].srv) {
			return;
		}

		{
			const PipelineStateGuard stateGuard(context);
			BindSharedState(context);

			// The HUD is only blurred and cleared at full strength; while fading it stays sharp, so it never pops
			const bool blurHud = fade >= 1.0f;
			BuildBlurredBackdrop(context, sourceSRV, texDesc.Width, texDesc.Height, uiBuffer.srv, blurHud);

			for (const auto& target : compositeTargets)
				CompositeWindow(context, currentRTV.get(), texDesc.Width, texDesc.Height, target, glassParams, uiBuffer.rtv, blurHud);
		}

		lastBlurDrawn = true;
	}

}  // namespace BackgroundBlur
