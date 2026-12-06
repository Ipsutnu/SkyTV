#include "Surface.h"
#include "Browser.h"
#include <atomic>
#include <chrono>
#include <tuple>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <imgui.h>
#include <backends/imgui_impl_dx11.h>

namespace Surface
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using PostProcessing = void (*)(RE::ImageSpaceManager*, std::uint32_t, RE::RENDER_TARGET, void*, bool);
        using PresentFunction = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        View state;
        std::mutex mutex;
        PostProcessing nextPostProcessing{};
        PresentFunction nextPresent{};
        bool insidePresent{};
        bool worldDrawn{};
        std::atomic_bool worldRequested{};
        thread_local bool drawingWorld{};
        using SetTargets = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
            ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
        using SetTargetsAndUavs = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
            ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
            ID3D11UnorderedAccessView* const*, const UINT*);
        using SetBlend = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);
        SetBlend nextSetBlend{};
        using ClearDepth = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
        ClearDepth nextClearDepth{};
        ID3D11DepthStencilView* observedMainDepth{};
        float mainDepthClear{-1.f};
        std::optional<bool> mainDepthComparedReversed;
        SetTargets nextSetTargets{};
        SetTargetsAndUavs nextSetTargetsAndUavs{};
        IDXGISwapChain* chain{};
        HWND window{};
        ImGuiContext* imgui{};
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        struct ScreenTexture
        {
            ComPtr<ID3D11Texture2D> texture;
            ComPtr<ID3D11ShaderResourceView> image;
            unsigned width{}, height{};
            std::uint64_t session{};
        };
        std::array<ScreenTexture, Browser::SlotCount> textures;

        std::optional<ImVec2> Project(RE::NiCamera& camera, const RE::NiPoint3& point, ImVec2 size)
        {
            float x{}, y{}, z{};
            if (!camera.WorldPtToScreenPt3(point, x, y, z, 0.001f) ||
                !std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 100 || std::abs(y) > 100) return {};
            return ImVec2{x * size.x, (1 - y) * size.y};
        }

        void UpdateTexture(ScreenTexture& screen, const Browser::Frame& frame)
        {
            if (screen.width != frame.width || screen.height != frame.height || !screen.image) {
                screen.image.Reset();
                screen.texture.Reset();
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = frame.width;
                desc.Height = frame.height;
                desc.MipLevels = desc.ArraySize = 1;
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.SampleDesc.Count = 1;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(device->CreateTexture2D(&desc, nullptr, &screen.texture)) ||
                    FAILED(device->CreateShaderResourceView(screen.texture.Get(), nullptr, &screen.image))) return;
                screen.width = frame.width;
                screen.height = frame.height;
            }
            context->UpdateSubresource(screen.texture.Get(), 0, nullptr, frame.pixels.data(), frame.width * 4, 0);
        }

        void RefreshTexture(unsigned slot, std::uint64_t session)
        {
            auto& buffer = textures[slot];
            if (buffer.session != session) {
                buffer = {};
                buffer.session = session;
            }
            Browser::UseSlot page(slot);
            if (auto frame = Browser::ReadFrame()) UpdateTexture(buffer, *frame);
        }

        struct WorldVertex { float clip[4], uv[2]; };
        ComPtr<ID3D11DeviceContext1> context1;
        ComPtr<ID3DDeviceContextState> worldState;
        ComPtr<ID3D11VertexShader> worldVS;
        ComPtr<ID3D11PixelShader> worldPS, blankPS;
        ComPtr<ID3D11InputLayout> worldLayout;
        ComPtr<ID3D11Buffer> worldVertices, worldDepthParams;
        std::atomic_bool sampleSceneDepth{}, reverseSampledDepth{}, detectSceneDepth{true};
        ComPtr<ID3D11DepthStencilState> worldDepth, reversedWorldDepth;
        ComPtr<ID3D11RasterizerState> worldRaster;
        ComPtr<ID3D11SamplerState> worldSampler;

        bool InitWorld()
        {
            if (worldState) return worldVertices && worldDepthParams && worldDepth && reversedWorldDepth && worldRaster && worldSampler;
            ComPtr<ID3D11Device1> device1;
            const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
            if (FAILED(device.As(&device1)) || FAILED(context.As(&context1)) ||
                FAILED(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
                    __uuidof(ID3D11Device), nullptr, &worldState))) return false;
            constexpr char shader[] = R"(
                Texture2D screenImage : register(t0);
                SamplerState screenSampler : register(s0);
                Texture2D<float> sceneDepth : register(t1);
                cbuffer DepthParams : register(b0) { float useDepth; float reverseDepth; float2 pad; }
                struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };
                V VS(float4 p : POSITION, float2 uv : TEXCOORD0) {
                    V v; v.p = p; v.uv = uv; return v;
                }
                void Occlude(float4 p) {
                    if (useDepth != 0) {
                        float scene = sceneDepth.Load(int3(int2(p.xy), 0));
                        float delta = reverseDepth != 0 ? scene - p.z : p.z - scene;
                        clip(0.0000002 - delta);
                    }
                }
                float4 PS(V v) : SV_Target {
                    Occlude(v.p);
                    return screenImage.Sample(screenSampler, v.uv);
                }
                float4 Blank(V v) : SV_Target {
                    Occlude(v.p);
                    return float4(.035, .045, .06, 1);
                }
            )";
            ComPtr<ID3DBlob> vs, ps, blank;
            const D3D11_INPUT_ELEMENT_DESC layout[]{
                {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
            if (FAILED(D3DCompile(shader, sizeof shader, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr)) ||
                FAILED(D3DCompile(shader, sizeof shader, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr)) ||
                FAILED(D3DCompile(shader, sizeof shader, nullptr, nullptr, nullptr, "Blank", "ps_5_0", 0, 0, &blank, nullptr)) ||
                FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &worldVS)) ||
                FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &worldPS)) ||
                FAILED(device->CreatePixelShader(blank->GetBufferPointer(), blank->GetBufferSize(), nullptr, &blankPS)) ||
                FAILED(device->CreateInputLayout(layout, 2, vs->GetBufferPointer(), vs->GetBufferSize(), &worldLayout))) return false;

            D3D11_BUFFER_DESC buffer{};
            buffer.ByteWidth = sizeof(WorldVertex) * 6;
            buffer.Usage = D3D11_USAGE_DEFAULT;
            buffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            D3D11_DEPTH_STENCIL_DESC depth{};
            depth.DepthEnable = TRUE;
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
            auto reversedDepth = depth;
            reversedDepth.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
            D3D11_RASTERIZER_DESC raster{};
            raster.FillMode = D3D11_FILL_SOLID;
            raster.CullMode = D3D11_CULL_NONE;
            raster.DepthClipEnable = TRUE;
            D3D11_SAMPLER_DESC sampler{};
            sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.MaxLOD = D3D11_FLOAT32_MAX;
            D3D11_BUFFER_DESC params{};
            params.ByteWidth = sizeof(float) * 4;
            params.Usage = D3D11_USAGE_DEFAULT;
            params.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            return SUCCEEDED(device->CreateBuffer(&buffer, nullptr, &worldVertices)) &&
                SUCCEEDED(device->CreateBuffer(&params, nullptr, &worldDepthParams)) &&
                SUCCEEDED(device->CreateDepthStencilState(&depth, &worldDepth)) &&
                SUCCEEDED(device->CreateDepthStencilState(&reversedDepth, &reversedWorldDepth)) &&
                SUCCEEDED(device->CreateRasterizerState(&raster, &worldRaster)) &&
                SUCCEEDED(device->CreateSamplerState(&sampler, &worldSampler));
        }

        bool DrawWorld(RE::NiCamera& camera, const Quad& quad, ID3D11RenderTargetView* target,
            const D3D11_TEXTURE2D_DESC& color, bool powered, unsigned slot)
        {
            if (REL::Module::IsVR() || !InitWorld()) return false;
            const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            if (!renderer) return false;
            const auto& main = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN];
            auto* mainDepth = reinterpret_cast<ID3D11DepthStencilView*>(main.views[0]);
            ComPtr<ID3D11RenderTargetView> activeColor;
            ComPtr<ID3D11DepthStencilView> activeDepth;
            ComPtr<ID3D11DepthStencilState> activeState;
            context->OMGetRenderTargets(1, &activeColor, &activeDepth);
            context->OMGetDepthStencilState(&activeState, nullptr);
            D3D11_DEPTH_STENCIL_DESC stateDesc{};
            stateDesc.DepthEnable = TRUE;
            stateDesc.DepthFunc = D3D11_COMPARISON_LESS;
            if (activeState) activeState->GetDesc(&stateDesc);

            const bool sceneBound = activeColor.Get() == target && activeDepth;
            auto* depth = sceneBound ? activeDepth.Get() : mainDepth;
            const auto comparison = stateDesc.DepthFunc;
            const bool hardwareReversed = sceneBound && stateDesc.DepthEnable &&
                (comparison == D3D11_COMPARISON_GREATER || comparison == D3D11_COMPARISON_GREATER_EQUAL);
            const bool unknownDepth = sceneBound && depth != mainDepth && (!stateDesc.DepthEnable ||
                (!hardwareReversed && comparison != D3D11_COMPARISON_LESS && comparison != D3D11_COMPARISON_LESS_EQUAL));
            D3D11_TEXTURE2D_DESC depthDesc{};
            if (depth) {
                ComPtr<ID3D11Resource> resource;
                ComPtr<ID3D11Texture2D> texture;
                depth->GetResource(&resource);
                if (SUCCEEDED(resource.As(&texture))) texture->GetDesc(&depthDesc);
            }
            const bool compatible = depth && depthDesc.Width == color.Width && depthDesc.Height == color.Height &&
                depthDesc.SampleDesc.Count == color.SampleDesc.Count &&
                depthDesc.SampleDesc.Quality == color.SampleDesc.Quality;
            if (observedMainDepth != mainDepth) {
                observedMainDepth = mainDepth;
                mainDepthClear = -1.f;
                mainDepthComparedReversed.reset();
            }
            if (sceneBound && stateDesc.DepthEnable) {
                if (hardwareReversed) mainDepthComparedReversed = true;
                else if (depth == mainDepth &&
                    (comparison == D3D11_COMPARISON_LESS || comparison == D3D11_COMPARISON_LESS_EQUAL))
                    mainDepthComparedReversed = false;
            }
            const bool manualSampling = sampleSceneDepth.load(std::memory_order_relaxed);
            const bool autoEnabled = detectSceneDepth.load(std::memory_order_relaxed);
            const bool forceReverse = reverseSampledDepth.load(std::memory_order_relaxed);
            // The depth test on the actual scene target can identify reverse Z even
            // when the renderer's nominal kMAIN clear goes through an unhooked path.
            const bool detectedReverse = hardwareReversed || mainDepthClear == 0.f ||
                (mainDepthClear < 0.f && mainDepthComparedReversed.value_or(false));
            const bool automaticReverse = autoEnabled && !manualSampling && detectedReverse;
            const bool requested = manualSampling || automaticReverse;
            auto* depthSRV = requested ? reinterpret_cast<ID3D11ShaderResourceView*>(main.depthSRV) : nullptr;
            if (depthSRV) {
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                depthSRV->GetDesc(&view);
                ComPtr<ID3D11Resource> resource;
                ComPtr<ID3D11Texture2D> texture;
                depthSRV->GetResource(&resource);
                D3D11_TEXTURE2D_DESC desc{};
                if (SUCCEEDED(resource.As(&texture))) texture->GetDesc(&desc);
                if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip != 0 ||
                    desc.Width != color.Width || desc.Height != color.Height || desc.SampleDesc.Count != 1)
                    depthSRV = nullptr;
            }
            const bool sampled = depthSRV != nullptr;
            const bool reversed = sampled ? (manualSampling ? forceReverse : automaticReverse) : hardwareReversed;
            const char* comparisonSource = !mainDepthComparedReversed ? "unknown" :
                *mainDepthComparedReversed ? "reverse" : "forward";
            const auto sampleStatus = std::tuple{requested, sampled, reversed, forceReverse, autoEnabled,
                manualSampling, detectedReverse, mainDepthClear, mainDepthComparedReversed};
            static std::optional<std::remove_cv_t<decltype(sampleStatus)>> lastSample;
            if (sampleStatus != lastSample) {
                lastSample = sampleStatus;
                SKSE::log::info("SkyTV depth SRV: requested={} active={} reversed={} manual={} forceReverse={} autoEnabled={} detectedReverse={} clear={} comparison={} source=kMAIN",
                    requested, sampled, reversed, manualSampling, forceReverse, autoEnabled, detectedReverse, mainDepthClear, comparisonSource);
            }
            D3D11_VIEWPORT sceneViewport{};
            UINT viewportCount = 1;
            if (sceneBound) context->RSGetViewports(&viewportCount, &sceneViewport);
            const auto reason = !compatible ? "skipped: absent or incompatible depth" :
                unknownDepth ? "skipped: unknown scene depth convention" : sceneBound ? "bound scene depth" : "main depth fallback";
            using Key = std::tuple<bool, bool, bool, bool, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                float, float, float, float>;
            static std::optional<Key> lastDepth;
            static auto nextDepthLog = std::chrono::steady_clock::time_point{};
            const Key key{compatible, unknownDepth, sceneBound, depth == mainDepth, unsigned(comparison),
                color.Width, color.Height, depthDesc.Width, depthDesc.Height, depthDesc.SampleDesc.Count,
                sceneViewport.TopLeftX, sceneViewport.TopLeftY, sceneViewport.Width, sceneViewport.Height};
            const auto now = std::chrono::steady_clock::now();
            if ((!lastDepth || *lastDepth != key) && now >= nextDepthLog) {
                lastDepth = key;
                nextDepthLog = now + std::chrono::seconds(3);
                SKSE::log::info("SkyTV depth: {}; target={} activeColor={} activeDSV={} mainDSV={} selectedDSV={} "
                    "color={}x{} samples={}/{} depth={}x{} samples={}/{} test={} func={} reversed={} "
                    "viewport=({},{} {}x{} depth=[{},{}])",
                    reason, static_cast<void*>(target), static_cast<void*>(activeColor.Get()),
                    static_cast<void*>(activeDepth.Get()), static_cast<void*>(mainDepth), static_cast<void*>(depth),
                    color.Width, color.Height, color.SampleDesc.Count, color.SampleDesc.Quality,
                    depthDesc.Width, depthDesc.Height, depthDesc.SampleDesc.Count, depthDesc.SampleDesc.Quality,
                    stateDesc.DepthEnable != FALSE, unsigned(comparison), reversed, sceneViewport.TopLeftX,
                    sceneViewport.TopLeftY, sceneViewport.Width, sceneViewport.Height, sceneViewport.MinDepth,
                    sceneViewport.MaxDepth);
            }
            if (!sampled && (!compatible || unknownDepth)) return false;

            const auto& m = camera.GetRuntimeData().worldToCam;
            const auto& frustum = camera.GetRuntimeData2().viewFrustum;
            float nearPlane = frustum.fNear;
            float farPlane = frustum.fFar;
            if (!frustum.bOrtho) {
                // Use the scene depth planes rather than the camera's culling frustum.
                const auto sceneCamera = REL::Relocation<std::uintptr_t>{REL::RelocationID(517032, 403540)}.address();
                const auto scenePlanes = reinterpret_cast<const float*>(sceneCamera + 0x40);
                if (std::isfinite(scenePlanes[0]) && std::isfinite(scenePlanes[1]) &&
                    scenePlanes[0] > 0.f && scenePlanes[1] > scenePlanes[0]) {
                    nearPlane = scenePlanes[0];
                    farPlane = scenePlanes[1];
                }
                if (!(nearPlane > 0.f && farPlane > nearPlane)) return false;
                static std::once_flag logged;
                std::call_once(logged, [&] {
                    SKSE::log::info("SkyTV world depth: scene near={} far={}, camera near={} far={}",
                        nearPlane, farPlane, frustum.fNear, frustum.fFar);
                });
            }
            const std::array<int, 6> indices{0, 1, 2, 0, 2, 3};
            Browser::UseSlot page(slot);
            const auto& image = textures[slot].image;
            const auto crop = Browser::CurrentCrop();
            const float uv[4][2]{{crop.left,crop.top},{crop.right,crop.top},
                {crop.right,crop.bottom},{crop.left,crop.bottom}};
            std::array<WorldVertex, 6> vertices{};
            for (std::size_t i = 0; i < vertices.size(); ++i) {
                const int corner = indices[i];
                const auto& p = quad[corner];
                auto& vertex = vertices[i];
                for (int row = 0; row < 4; ++row)
                    vertex.clip[row] = m[row][0]*p.x + m[row][1]*p.y + m[row][2]*p.z + m[row][3];
                // NiCamera's projection is also used for UI coordinates. Match the
                // hardware perspective depth expected by the main scene DSV.
                if (!frustum.bOrtho) {
                    const float scale = farPlane / (farPlane - nearPlane);
                    vertex.clip[2] = (vertex.clip[3] - nearPlane) * scale;
                }
                if (reversed) vertex.clip[2] = vertex.clip[3] - vertex.clip[2];
                vertex.uv[0] = uv[corner][0];
                vertex.uv[1] = uv[corner][1];
            }
            ComPtr<ID3DDeviceContextState> previous;
            context1->SwapDeviceContextState(worldState.Get(), &previous);
            context->OMSetRenderTargets(1, &target, sampled ? nullptr : depth);
            context->OMSetDepthStencilState(reversed ? reversedWorldDepth.Get() : worldDepth.Get(), 0);
            context->RSSetState(worldRaster.Get());
            float width = float(color.Width), height = float(color.Height);
            if (const auto* graphics = RE::BSGraphics::State::GetSingleton()) {
                const auto& runtime = graphics->GetRuntimeData();
                const auto scaled = [](float extent, float ratio) {
                    return ratio > 0.f && ratio <= 1.f ? std::max(1.f, std::round(extent * ratio)) : extent;
                };
                width = scaled(width, runtime.dynamicResolutionWidthRatio);
                height = scaled(height, runtime.dynamicResolutionHeightRatio);
            }
            const D3D11_VIEWPORT viewport = sceneViewport.Width > 0 && sceneViewport.Height > 0 ?
                sceneViewport : D3D11_VIEWPORT{0, 0, width, height, 0, 1};
            context->RSSetViewports(1, &viewport);
            context->UpdateSubresource(worldVertices.Get(), 0, nullptr, vertices.data(), 0, 0);
            const UINT stride = sizeof(WorldVertex), offset = 0;
            context->IASetVertexBuffers(0, 1, worldVertices.GetAddressOf(), &stride, &offset);
            context->IASetInputLayout(worldLayout.Get());
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(worldVS.Get(), nullptr, 0);
            context->PSSetShader(image && powered ? worldPS.Get() : blankPS.Get(), nullptr, 0);
            const std::array<float, 4> depthParams{float(sampled), float(reversed), 0.f, 0.f};
            context->UpdateSubresource(worldDepthParams.Get(), 0, nullptr, depthParams.data(), 0, 0);
            context->PSSetConstantBuffers(0, 1, worldDepthParams.GetAddressOf());
            ID3D11ShaderResourceView* inputs[]{image.Get(), depthSRV};
            context->PSSetShaderResources(0, 2, inputs);
            context->PSSetSamplers(0, 1, worldSampler.GetAddressOf());
            context->Draw(6, 0);
            context1->SwapDeviceContextState(previous.Get(), nullptr);
            return true;
        }

        View Snapshot()
        {
            std::scoped_lock lock(mutex);
            return state;
        }

        void DrawScene(ID3D11RenderTargetView* target, ID3D11Texture2D* color, const char* pass)
        {
            if (worldDrawn || drawingWorld || !target || !color) return;
            const auto view = Snapshot();
            if ((!view.screen || (view.fitted && !view.fittedSlot)) && view.remotes.empty()) return;
            auto* camera = RE::Main::WorldRootCamera();
            if (!camera) camera = SceneCamera();
            if (!camera) return;

            drawingWorld = true;
            D3D11_TEXTURE2D_DESC desc{};
            color->GetDesc(&desc);
            if (view.screen && (!view.fitted || view.fittedSlot != 0)) {
                if (view.ownerPowered) RefreshTexture(0, 0);
                worldDrawn = DrawWorld(*camera, *view.screen, target, desc, view.ownerPowered, 0);
            }
            for (const auto& panel : view.remotes) {
                if (panel.fitted) continue;
                if (panel.powered) RefreshTexture(panel.slot, panel.session);
                worldDrawn = DrawWorld(*camera, panel.quad, target, desc, panel.powered, panel.slot) || worldDrawn;
            }
            drawingWorld = false;

            static std::string_view lastPass;
            const std::string_view result = worldDrawn ? pass : "depth rejected";
            static auto nextPassLog = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if (result != lastPass && now >= nextPassLog) {
                nextPassLog = now + std::chrono::seconds(3);
                lastPass = result;
                SKSE::log::info("SkyTV world injection: {}", result);
            }
        }

        void BeforeSceneTargetChange(ID3D11DeviceContext* ctx, UINT count,
            ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* incomingDepth, const char* pass)
        {
            if (ctx != context.Get() || drawingWorld || worldDrawn ||
                !worldRequested.load(std::memory_order_relaxed) ||
                count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) return;
            const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            if (!renderer) return;
            const auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
            auto* target = reinterpret_cast<ID3D11RenderTargetView*>(main.RTV);
            if (!target) return;
            const auto* incomingColor = count && targets ? targets[0] : nullptr;
            ComPtr<ID3D11RenderTargetView> boundColor;
            ComPtr<ID3D11DepthStencilView> boundDepth;
            ctx->OMGetRenderTargets(1, &boundColor, &boundDepth);
            // Particle effects can use another color target or swap to a read-only
            // depth view. Draw into the scene while the opaque depth is still bound.
            if (boundColor.Get() == target && boundDepth &&
                (incomingColor != target || incomingDepth != boundDepth.Get()))
                DrawScene(target, reinterpret_cast<ID3D11Texture2D*>(main.texture), pass);
        }

        void STDMETHODCALLTYPE BeforeSetBlend(ID3D11DeviceContext* ctx, ID3D11BlendState* blend,
            const FLOAT factors[4], UINT mask)
        {
            if (ctx == context.Get() && blend && !drawingWorld && !worldDrawn &&
                worldRequested.load(std::memory_order_relaxed)) {
                D3D11_BLEND_DESC blendDesc{};
                blend->GetDesc(&blendDesc);
                const auto& colorBlend = blendDesc.RenderTarget[0];
                if (colorBlend.BlendEnable && colorBlend.DestBlend != D3D11_BLEND_ZERO &&
                    colorBlend.BlendOp == D3D11_BLEND_OP_ADD) {
                    const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
                    if (renderer) {
                        const auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
                        auto* target = reinterpret_cast<ID3D11RenderTargetView*>(main.RTV);
                        ComPtr<ID3D11RenderTargetView> activeColor;
                        ctx->OMGetRenderTargets(1, &activeColor, nullptr);
                        if (target && activeColor.Get() == target)
                            DrawScene(target, reinterpret_cast<ID3D11Texture2D*>(main.texture),
                                "scene before translucent blending");
                    }
                }
            }
            nextSetBlend(ctx, blend, factors, mask);
        }

        void STDMETHODCALLTYPE OnClearDepth(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* depth,
            UINT flags, FLOAT value, UINT8 stencil)
        {
            if (ctx == context.Get() && depth && (flags & D3D11_CLEAR_DEPTH)) {
                if (const auto* renderer = RE::BSGraphics::Renderer::GetSingleton()) {
                    const auto& main = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN];
                    auto* mainView = reinterpret_cast<ID3D11DepthStencilView*>(main.views[0]);
                    bool clearsMain = depth == mainView;
                    if (mainView && !clearsMain) {
                        // Render extensions can clear the same scene depth through another view.
                        ComPtr<ID3D11Resource> clearedResource, mainResource;
                        depth->GetResource(&clearedResource);
                        mainView->GetResource(&mainResource);
                        D3D11_DEPTH_STENCIL_VIEW_DESC clearedDesc{}, mainDesc{};
                        depth->GetDesc(&clearedDesc);
                        mainView->GetDesc(&mainDesc);
                        clearsMain = clearedResource.Get() == mainResource.Get() &&
                            clearedDesc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D &&
                            mainDesc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D &&
                            clearedDesc.Texture2D.MipSlice == mainDesc.Texture2D.MipSlice;
                    }
                    if (clearsMain && (value == 0.f || value == 1.f)) {
                        if (observedMainDepth != mainView) mainDepthComparedReversed.reset();
                        observedMainDepth = mainView;
                        mainDepthClear = value;
                    }
                }
            }
            nextClearDepth(ctx, depth, flags, value, stencil);
        }

        void STDMETHODCALLTYPE BeforeSetTargets(ID3D11DeviceContext* ctx, UINT count,
            ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth)
        {
            BeforeSceneTargetChange(ctx, count, targets, depth, "OMSetRenderTargets before scene target transition");
            nextSetTargets(ctx, count, targets, depth);
        }

        void STDMETHODCALLTYPE BeforeSetTargetsAndUavs(ID3D11DeviceContext* ctx, UINT count,
            ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth, UINT start,
            UINT uavCount, ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
        {
            BeforeSceneTargetChange(ctx, count, targets, depth, "OMSetRenderTargetsAndUnorderedAccessViews before scene target transition");
            nextSetTargetsAndUavs(ctx, count, targets, depth, start, uavCount, uavs, counts);
        }

        using PostResolveDepth = void (*)(RE::BSShaderAccumulator*, std::uint32_t);
        PostResolveDepth nextPostResolveDepth{};

        void BeforePostResolveDepth(RE::BSShaderAccumulator* accumulator, std::uint32_t flags)
        {
            if (!worldDrawn && !drawingWorld && worldRequested.load(std::memory_order_relaxed)) {
                const auto* data = accumulator->GetFlatRuntimeData();
                const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
                if (renderer && data && !data->firstPerson &&
                    data->renderMode == RE::BSShaderAccumulator::RENDER_MODE::kNormal) {
                    const auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
                    auto* target = reinterpret_cast<ID3D11RenderTargetView*>(main.RTV);
                    ComPtr<ID3D11RenderTargetView> boundColor;
                    context->OMGetRenderTargets(1, &boundColor, nullptr);
                    if (target && target == boundColor.Get())
                        DrawScene(target, reinterpret_cast<ID3D11Texture2D*>(main.texture),
                            "world accumulator before post-resolve effects");
                }
            }
            nextPostResolveDepth(accumulator, flags);
        }

        void BeforePostProcessing(RE::ImageSpaceManager* manager, std::uint32_t argument, RE::RENDER_TARGET target,
            void* effects, bool flag)
        {
            if (!worldDrawn && worldRequested.load(std::memory_order_relaxed)) {
                if (const auto* renderer = RE::BSGraphics::Renderer::GetSingleton()) {
                    const auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
                    DrawScene(reinterpret_cast<ID3D11RenderTargetView*>(main.RTV),
                        reinterpret_cast<ID3D11Texture2D*>(main.texture), "post-processing entry (see depth selection)");
                }
            }
            nextPostProcessing(manager, argument, target, effects, flag);
        }

        void RenderOverlay()
        {
            const auto view = Snapshot();
            if (!view.screen && !view.fitted && view.hint.empty()) return;

            ComPtr<ID3D11RenderTargetView> activeTarget;
            ComPtr<ID3D11DepthStencilView> activeDepth;
            context->OMGetRenderTargets(1, &activeTarget, &activeDepth);

            ComPtr<IDXGISwapChain3> flipChain;
            DXGI_SWAP_CHAIN_DESC swapDesc{};
            UINT index = 0;
            if (SUCCEEDED(chain->GetDesc(&swapDesc)) &&
                (swapDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                 swapDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) &&
                SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&flipChain))) &&
                reinterpret_cast<void*>(flipChain.Get()) == reinterpret_cast<void*>(chain)) {
                index = flipChain->GetCurrentBackBufferIndex();
            }
#if SKY_GUEST_BUILD
            static bool tracedOverlay = false;
            const bool traceOverlay = !tracedOverlay && spdlog::should_log(spdlog::level::debug);
            if (traceOverlay) SKSE::log::debug("FG test: before overlay GetBuffer");
#endif
            ComPtr<ID3D11Texture2D> backBuffer;
            if (FAILED(chain->GetBuffer(index, IID_PPV_ARGS(&backBuffer))) &&
                FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;

#if SKY_GUEST_BUILD
            if (traceOverlay) SKSE::log::debug("FG test: after overlay GetBuffer");
#endif
            auto target = activeTarget;
            ComPtr<ID3D11Resource> resource;
            ComPtr<ID3D11Texture2D> color;
            if (target) {
                target->GetResource(&resource);
                resource.As(&color);
            }
            // A depth-bound target is typically a scene pass, not the proxy UI.
            if (!color || (activeDepth && color.Get() != backBuffer.Get())) {
                color = backBuffer;
                target.Reset();
                if (FAILED(device->CreateRenderTargetView(color.Get(), nullptr, &target))) return;
            }
            D3D11_TEXTURE2D_DESC desc{};
            color->GetDesc(&desc);
            if (!desc.Width || !desc.Height) return;
            auto* camera = SceneCamera();
            if (!camera) return;
            const auto oldContext = ImGui::GetCurrentContext();
            if (!imgui) {
                imgui = ImGui::CreateContext();
                ImGui::SetCurrentContext(imgui);
                ImGui::GetIO().IniFilename = nullptr;
                if (!ImGui_ImplDX11_Init(device.Get(), context.Get())) {
                    ImGui::DestroyContext(imgui);
                    imgui = nullptr;
                    ImGui::SetCurrentContext(oldContext);
                    return;
                }
            }
            ImGui::SetCurrentContext(imgui);
            if (view.fitted && view.powered) {
                const auto panel = std::ranges::find(view.remotes, view.fittedSlot, &RemotePanel::slot);
                RefreshTexture(view.fittedSlot, panel == view.remotes.end() ? 0 : panel->session);
            }
            const ImVec2 size{float(desc.Width), float(desc.Height)};
            auto& io = ImGui::GetIO();
            io.DisplaySize = size;
            io.DeltaTime = 1.0f / 60.0f;
            ImGui_ImplDX11_NewFrame();
            ImGui::NewFrame();
            auto& draw = *ImGui::GetForegroundDrawList();
            if (view.fitted) {
                draw.AddRectFilled({0, 0}, size, IM_COL32_BLACK);
                const float w = FitWidth(size.x, size.y);
                const float h = w * Browser::Height / Browser::Width;
                const ImVec2 start{(size.x - w) / 2, (size.y - h) / 2};
                Browser::UseSlot page(view.fittedSlot);
                const auto& image = textures[view.fittedSlot].image;
                const auto crop = Browser::CurrentCrop();
                if (image && view.powered) draw.AddImage((ImTextureID)(intptr_t)image.Get(), start, {start.x + w, start.y + h},
                    {crop.left, crop.top}, {crop.right, crop.bottom});
                else draw.AddText({start.x + 20, start.y + 20}, IM_COL32_WHITE, Browser::Status().c_str());
            }
            if (view.preview && view.screen) {
                for (std::size_t i = 0; i < view.screen->size(); ++i) {
                    const auto a = Project(*camera, (*view.screen)[i], size);
                    const auto b = Project(*camera, (*view.screen)[(i + 1) % view.screen->size()], size);
                    if (a && b) draw.AddLine(*a, *b, IM_COL32(100, 210, 255, 255), 2.f);
                }
            }
            std::optional<ImVec2> previous;
            unsigned count{};
            for (const auto& mark : view.marks) {
                const auto point = Project(*camera, mark, size);
                ++count;
                if (point) {
                    if (previous) draw.AddLine(*previous, *point, IM_COL32(122, 211, 255, 255), 2);
                    draw.AddCircleFilled(*point, 5, IM_COL32(122, 211, 255, 255));
                    draw.AddText({point->x + 9, point->y - 8}, IM_COL32_WHITE, std::to_string(count).c_str());
                }
                previous = point;
            }
            if (view.target) {
                if (auto point = Project(*camera, *view.target, size)) {
                    if (previous) draw.AddLine(*previous, *point, IM_COL32(122, 211, 255, 180), 1);
                    draw.AddCircle(*point, 6, IM_COL32_WHITE, 16, 2);
                }
            }
            const ImVec2 aim{size.x / 2, size.y / 2};
            if (view.active && !view.menu) draw.AddCircleFilled({view.cursor.x * size.x, view.cursor.y * size.y}, 4, IM_COL32_WHITE);
            if (view.menu) {
                const auto start = MenuOrigin({view.menuOrigin.x * size.x, view.menuOrigin.y * size.y}, size.x, size.y);
                const ImVec2 cursor{view.menuCursor.x * size.x, view.menuCursor.y * size.y};
                draw.AddRectFilled({start.x, start.y}, {start.x + MenuWidth, start.y + MenuRow * ContextOptions.size()},
                    IM_COL32(20, 24, 32, 250), 4);
                for (std::size_t i = 0; i < ContextOptions.size(); ++i) {
                    const float y = start.y + MenuRow * i;
                    const bool enabled = i != 4 || view.hasLink;
                    if (enabled && cursor.x >= start.x && cursor.x < start.x + MenuWidth && cursor.y >= y && cursor.y < y + MenuRow)
                        draw.AddRectFilled({start.x, y}, {start.x + MenuWidth, y + MenuRow}, IM_COL32(57, 83, 110, 255), 3);
                    draw.AddText({start.x + 10, y + 5}, enabled ? IM_COL32_WHITE : IM_COL32(135, 144, 155, 255), ContextOptions[i]);
                }
                draw.AddCircleFilled(cursor, 4, IM_COL32_WHITE);
            }
            if (view.address) {
                const auto x = std::max(8.f, aim.x - 310);
                draw.AddRectFilled({x, 50}, {size.x - x, 100}, IM_COL32(20, 24, 32, 250), 4);
                draw.PushClipRect({x + 10, 50}, {size.x - x - 10, 100}, true);
                draw.AddText({x + 10, 56}, IM_COL32(166, 204, 240, 255), "YouTube link or search");
                draw.AddText({x + 10, 77}, IM_COL32_WHITE, view.text.c_str());
                draw.PopClipRect();
            }
            if (!view.hint.empty()) {
                const auto textSize = ImGui::CalcTextSize(view.hint.c_str());
                const ImVec2 position{(size.x - textSize.x) / 2, size.y * 0.88f};
                draw.AddRectFilled({position.x - 12, position.y - 7},
                    {position.x + textSize.x + 12, position.y + textSize.y + 7}, IM_COL32(15, 18, 25, 220), 4);
                draw.AddText(position, IM_COL32_WHITE, view.hint.c_str());
            }
            ImGui::Render();

            std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> oldTargets{};
            context->OMGetRenderTargets(static_cast<UINT>(oldTargets.size()), oldTargets.data(), nullptr);
            context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
#if SKY_GUEST_BUILD
            if (traceOverlay) SKSE::log::debug("FG test: before overlay ImGui draw");
#endif
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
#if SKY_GUEST_BUILD
            if (traceOverlay) {
                SKSE::log::debug("FG test: after overlay ImGui draw");
                tracedOverlay = true;
            }
#endif
            context->OMSetRenderTargets(static_cast<UINT>(oldTargets.size()), oldTargets.data(), activeDepth.Get());
            for (auto* previousTarget : oldTargets) if (previousTarget) previousTarget->Release();
            ImGui::SetCurrentContext(oldContext);
        }

        HRESULT STDMETHODCALLTYPE Present(IDXGISwapChain* swapChain, UINT interval, UINT flags)
        {
            if (swapChain == chain && !insidePresent && !(flags & DXGI_PRESENT_TEST)) {
                insidePresent = true;
                RenderOverlay();
                worldDrawn = false;
                insidePresent = false;
            }
            return nextPresent(swapChain, interval, flags);
        }

    }

    float FitWidth(float width, float height)
    {
        return std::min(width, height * Browser::Width / Browser::Height);
    }

    Point MenuOrigin(Point aim, float width, float height)
    {
        const float rows = MenuRow * ContextOptions.size();
        const float margin = 10;
        const float x = aim.x + MenuWidth + margin > width ? aim.x - MenuWidth : aim.x;
        const float y = aim.y + rows + margin > height ? aim.y - rows : aim.y;
        return {std::max(0.f, x), std::max(0.f, y)};
    }

    RE::NiCamera* SceneCamera()
    {
        const auto* camera = RE::PlayerCamera::GetSingleton();
        if (camera && camera->cameraRoot) {
            for (const auto& child : camera->cameraRoot->GetChildren()) {
                if (auto* lens = child ? netimmerse_cast<RE::NiCamera*>(child.get()) : nullptr) return lens;
            }
        }
        return RE::Main::WorldRootCamera();
    }

    bool Install()
    {
        if (nextPresent) return true;
        if (REL::Module::IsVR()) return false;
        const auto* renderer = RE::BSGraphics::Renderer::GetCurrentRenderWindow();
        if (!renderer || !renderer->swapChain) return false;
        chain = reinterpret_cast<IDXGISwapChain*>(renderer->swapChain);
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(chain->GetDesc(&desc)) || !desc.OutputWindow ||
            FAILED(chain->GetDevice(IID_PPV_ARGS(&device)))) return false;
        device->GetImmediateContext(&context);

        const auto call = REL::Relocation<std::uintptr_t>{REL::RelocationID(100430, 107148)}.address() +
            REL::Relocate(0x1F0, 0x1E7);
        if (*reinterpret_cast<const std::uint8_t*>(call) != 0xE8) {
            SKSE::log::error("SkyTV: unsupported scene post-processing call");
            return false;
        }
        auto** vtable = *reinterpret_cast<void***>(chain);
        constexpr std::size_t presentSlot = 8;
        if (!vtable || !vtable[presentSlot] || !context) return false;
        auto** contextTable = *reinterpret_cast<void***>(context.Get());
        constexpr std::size_t setTargetsSlot = 33, setTargetsAndUavsSlot = 34;
        if (!contextTable || !contextTable[setTargetsSlot] || !contextTable[setTargetsAndUavsSlot]) return false;

        constexpr std::size_t setBlendSlot = 35;
        if (contextTable[setBlendSlot]) {
            nextSetBlend = reinterpret_cast<SetBlend>(contextTable[setBlendSlot]);
            REL::safe_write(reinterpret_cast<std::uintptr_t>(&contextTable[setBlendSlot]),
                reinterpret_cast<std::uintptr_t>(&BeforeSetBlend));
        }
        constexpr std::size_t clearDepthSlot = 53;
        if (contextTable[clearDepthSlot]) {
            nextClearDepth = reinterpret_cast<ClearDepth>(contextTable[clearDepthSlot]);
            REL::safe_write(reinterpret_cast<std::uintptr_t>(&contextTable[clearDepthSlot]),
                reinterpret_cast<std::uintptr_t>(&OnClearDepth));
        }

        nextSetTargets = reinterpret_cast<SetTargets>(contextTable[setTargetsSlot]);
        nextSetTargetsAndUavs = reinterpret_cast<SetTargetsAndUavs>(contextTable[setTargetsAndUavsSlot]);
        REL::safe_write(reinterpret_cast<std::uintptr_t>(&contextTable[setTargetsSlot]),
            reinterpret_cast<std::uintptr_t>(&BeforeSetTargets));
        REL::safe_write(reinterpret_cast<std::uintptr_t>(&contextTable[setTargetsAndUavsSlot]),
            reinterpret_cast<std::uintptr_t>(&BeforeSetTargetsAndUavs));

        REL::Relocation<std::uintptr_t> accumulatorTable{RE::VTABLE_BSShaderAccumulator[0]};
        nextPostResolveDepth = reinterpret_cast<PostResolveDepth>(
            accumulatorTable.write_vfunc(0x2B, &BeforePostResolveDepth));

        nextPostProcessing = reinterpret_cast<PostProcessing>(
            SKSE::GetTrampoline().write_call<5>(call, &BeforePostProcessing, true));
        nextPresent = reinterpret_cast<PresentFunction>(vtable[presentSlot]);
        REL::safe_write(reinterpret_cast<std::uintptr_t>(&vtable[presentSlot]),
            reinterpret_cast<std::uintptr_t>(&Present));
        window = desc.OutputWindow;
        SKSE::log::info("SkyTV: scene, depth-unbind and Present hooks installed");
        return true;

    }

    void Publish(View view)
    {
        std::scoped_lock lock(mutex);
        worldRequested.store((view.screen && (!view.fitted || view.fittedSlot)) || !view.remotes.empty(), std::memory_order_relaxed);
        state = std::move(view);
    }

    bool AutomaticSceneDepth() { return detectSceneDepth.load(std::memory_order_relaxed); }
    void SetAutomaticSceneDepth(bool enabled) { detectSceneDepth.store(enabled, std::memory_order_relaxed); }

    bool SceneDepthSampling() { return sampleSceneDepth.load(std::memory_order_relaxed); }
    bool ReverseSampledDepth() { return reverseSampledDepth.load(std::memory_order_relaxed); }
    void SetSceneDepthSampling(bool enabled) { sampleSceneDepth.store(enabled, std::memory_order_relaxed); }
    void SetReverseSampledDepth(bool enabled) { reverseSampledDepth.store(enabled, std::memory_order_relaxed); }

    HWND Window() { return window; }
}

