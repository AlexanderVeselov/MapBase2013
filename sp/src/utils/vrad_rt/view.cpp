#include "view.h"
#include "gpu_command_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_image.hpp"
#include "gpu_imgui.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_swapchain.hpp"

#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#include <imgui.h>

#include <chrono>
#include <cstring>
#include <numbers>

namespace bake
{
namespace
{
using namespace gpu;

// view.hlsl's ViewConstants.
struct ViewConstants
{
    Vec position;
    uint32_t frame;
    Vec forward;
    uint32_t mode;
    Vec right;
    float exposure;
    Vec up;
    float pixelAngle;
    uint32_t width, height;
    uint32_t displayOnly, cacheView;
};
static_assert(sizeof(ViewConstants) == 80);

// bake.hlsl's g_RootConstants, as Trace fills them for the path pass.
struct RootConstants
{
    uint32_t count, lights, rays, skyRays;
    Vec skyOrigin;
    float skyScale;
    uint32_t opaqueCount, maxBounces, pass, cacheMask;
    Vec skyIrradiance;
    float cacheCell;
    uint32_t sampleOffset, padding[3];
};
static_assert(sizeof(RootConstants) == 80);

constexpr char const* kModes[] = {"Lit: albedo x luxel", "Luxel: direct + indirect", "Direct", "Indirect",
    "Albedo", "Surfaces as rays see them"};

struct Window
{
    GLFWwindow* handle = nullptr;
    Window(unsigned width, unsigned height, char const* title)
    {
        Check(glfwInit() == GLFW_TRUE, "Cannot initialize GLFW");
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
        handle = glfwCreateWindow(int(width), int(height), title, nullptr, nullptr);
        if (!handle)
            glfwTerminate();
        Check(handle != nullptr, "Cannot create the viewer window");
    }
    ~Window()
    {
        glfwDestroyWindow(handle);
        glfwTerminate();
    }
};

double scrollDelta = 0;

// probes.hlsli's ProbeConstants.
struct ProbeConstants
{
    Vec position;
    float radius;
    Vec forward;
    float exposure;
    Vec right;
    uint32_t firstProbe;
    Vec up;
    uint32_t padding;
};
static_assert(sizeof(ProbeConstants) == 64);

// A unit icosphere of 320 triangles, as a triangle list.
std::vector<Vec> Icosphere()
{
    float const g = 1.61803399f;
    std::vector<Vec> v = {{-1, g, 0}, {1, g, 0}, {-1, -g, 0}, {1, -g, 0}, {0, -1, g}, {0, 1, g}, {0, -1, -g},
        {0, 1, -g}, {g, 0, -1}, {g, 0, 1}, {-g, 0, -1}, {-g, 0, 1}};
    std::vector<Vec> tris;
    uint32_t const faces[] = {0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4, 11, 10, 2, 10, 7, 6,
        7, 1, 8, 3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8, 3, 8, 9, 4, 9, 5, 2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1};
    for (uint32_t i : faces)
        tris.push_back(Normal(v[i]));
    for (int level = 0; level < 2; ++level)
    {
        std::vector<Vec> next;
        for (size_t t = 0; t < tris.size(); t += 3)
        {
            Vec a = tris[t], b = tris[t + 1], c = tris[t + 2];
            Vec ab = Normal(a + b), bc = Normal(b + c), ca = Normal(c + a);
            next.insert(next.end(), {a, ab, ca, b, bc, ab, c, ca, bc, ab, bc, ca});
        }
        tris.swap(next);
    }
    return tris;
}
}  // namespace

void RunViewer(ViewContext const& context, Scene const& scene, Options const& options, ViewCamera camera,
    std::vector<std::vector<AmbientProbe>> const& probeSets, std::vector<char const*> const& probeNames)
{
    Device& device = context.device;
    Queue& queue = context.queue;
    unsigned const width = options.width, height = options.height;
    Window window(width, height, "vrad_rt view");
    auto swapchain = device.CreateSwapchain(glfwGetWin32Window(window.handle), width, height, 2);
    auto imgui = device.CreateImGuiRenderer(window.handle, *swapchain);
    glfwSetScrollCallback(window.handle, [](GLFWwindow*, double, double y) { scrollDelta += y; });
    ImGui::GetIO().IniFilename = nullptr;

    auto pipeline = device.CreateComputePipeline("view.hlsl");
    auto accumulation = device.CreateImage(width, height, ImageFormat::kRGBA32_Float, ImageFlags::kStorage);
    auto output = device.CreateImage(width, height, swapchain->GetFormat(),
        ImageFlags::kStorage | ImageFlags::kShaderResource);
    auto constants = device.CreateBuffer(sizeof(ViewConstants), sizeof(ViewConstants),
        BufferFlags::kConstant | BufferFlags::kCpuAccess);
    auto bindings = pipeline->CreateDescriptorSet();
    bindings->SetSkipMissingBindings(true);
    bindings->BindAccelerationStructure(context.tlas, 0);
    bindings->BindBuffer(context.surfaces, 1);
    bindings->BindBuffer(context.lights, 2);
    bindings->BindBuffer(context.materials, 6);
    bindings->BindBuffer(context.pixels, 7);
    CacheRefiner* refiner = context.refiner;
    bindings->BindBuffer(refiner ? refiner->Cache() : context.cache, 8);
    int cachePaths = int(options.rays);
    size_t refineBudget = 16384;
    bindings->BindBuffer(*constants, 12);
    bindings->BindImage(*accumulation, 10);
    bindings->BindImage(*output, 11);
    auto sceneDepth = device.CreateImage(width, height, ImageFormat::kR32_Float,
        ImageFlags::kStorage | ImageFlags::kShaderResource);
    bindings->BindImage(*sceneDepth, 13);

    // The leaf ambient samples, rasterized over the image and hidden by the first hit's distance.
    GraphicsPipelineDesc probeDesc;
    probeDesc.vs_filename = "probes_vs.hlsl";
    probeDesc.ps_filename = "probes_ps.hlsl";
    probeDesc.cull_mode = CullMode::kNone;
    probeDesc.depth_enabled = true;
    probeDesc.depth_func = DepthFunc::kLess;
    probeDesc.depth_attachment_format = ImageFormat::kD32_Float;
    probeDesc.color_attachment_formats = {swapchain->GetFormat()};
    auto probePipeline = device.CreateGraphicsPipeline(probeDesc);
    auto probeDepth = device.CreateImage(width, height, ImageFormat::kD32_Float, ImageFlags::kDepthStencil);
    std::vector<AmbientProbe> allProbes;
    std::vector<uint32_t> firstProbe;
    for (auto const& set : probeSets)
    {
        firstProbe.push_back(uint32_t(allProbes.size()));
        allProbes.insert(allProbes.end(), set.begin(), set.end());
    }
    if (allProbes.empty())
        allProbes.resize(1);
    auto icosphere = Icosphere();
    auto upload = [&](void const* data, size_t size, size_t stride) {
        auto buffer = device.CreateBuffer(size, stride, BufferFlags::kCpuAccess | BufferFlags::kShaderResource);
        std::memcpy(buffer->Map(), data, size);
        buffer->Unmap();
        return buffer;
    };
    auto probeBuffer = upload(allProbes.data(), allProbes.size() * sizeof(AmbientProbe), sizeof(AmbientProbe));
    auto sphereBuffer = upload(icosphere.data(), icosphere.size() * sizeof(Vec), sizeof(Vec));
    auto probeConstants = device.CreateBuffer(sizeof(ProbeConstants), sizeof(ProbeConstants),
        BufferFlags::kConstant | BufferFlags::kCpuAccess);
    auto probeBindings = probePipeline->CreateDescriptorSet();
    probeBindings->BindBuffer(*probeConstants, 0);
    probeBindings->BindBuffer(*probeBuffer, 1);
    probeBindings->BindBuffer(*sphereBuffer, 2);
    probeBindings->BindImage(*sceneDepth, 3);
    int probeSet = 0;  // 0: none, else the set's index plus one
    float probeRadius = 6;
    ImageLayout probeDepthLayout = ImageLayout::kUndefined;

    int mode = 0, bounces = int(options.bounces), maxSamples = 4096;
    float exposure = 0, speed = 400, fov = 90;
    bool useCache = options.cacheCell > 0 && context.cacheMask > 0;
    bool cacheAtHit = false, cacheCells = true, gather = false, whiteNoise = false;
    uint32_t frame = 0;
    bool firstFrame = true;
    ImageLayout outputLayout = ImageLayout::kUndefined;
    double lastX = 0, lastY = 0;
    bool looking = false;
    using Clock = std::chrono::steady_clock;
    auto last = Clock::now();
    float frameMs = 0;
    float shownExposure = exposure;

    while (!glfwWindowShouldClose(window.handle))
    {
        glfwPollEvents();
        auto now = Clock::now();
        float dt = std::min(0.1f, std::chrono::duration<float>(now - last).count());
        last = now;
        frameMs = frameMs * 0.9f + dt * 100.f;

        imgui->NewFrame();
        auto& io = ImGui::GetIO();
        bool reset = false;
        ImGui::SetNextWindowPos({8, 8}, ImGuiCond_Once);
        ImGui::SetNextWindowBgAlpha(0.8f);
        ImGui::Begin("vrad_rt", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::Text("%u samples per pixel, %.1f ms per frame", frame, frameMs);
        ImGui::Text("Position %.0f %.0f %.0f", camera.origin.x, camera.origin.y, camera.origin.z);
        for (int i = 0; i < int(std::size(kModes)); ++i)
            reset |= ImGui::RadioButton(kModes[i], &mode, i);
        ImGui::SliderFloat("Exposure", &exposure, -8, 8, "%.1f stops");
        reset |= ImGui::SliderInt("Bounces", &bounces, 1, 64);
        if (options.cacheCell > 0 && context.cacheMask > 0)
        {
            reset |= ImGui::Checkbox("Light cache at path vertices", &useCache);
            ImGui::BeginDisabled(!useCache);
            reset |= ImGui::Checkbox("Light cache at the camera hit", &cacheAtHit);
            ImGui::SameLine();
            reset |= ImGui::Checkbox("Show cells", &cacheCells);
            if (context.fullCache)
                reset |= ImGui::Checkbox("Final gather: paths end at a cell with its whole light", &gather);
            ImGui::EndDisabled();
        }
        reset |= ImGui::Checkbox("Random samples in place of Sobol (to compare)", &whiteNoise);
        if (!probeSets.empty())
        {
            ImGui::RadioButton("No leaf ambient", &probeSet, 0);
            for (size_t i = 0; i < probeSets.size(); ++i)
            {
                char label[96];
                std::snprintf(label, sizeof(label), "%s: %zu samples", probeNames[i], probeSets[i].size());
                ImGui::SameLine();
                ImGui::RadioButton(label, &probeSet, int(i + 1));
            }
            if (probeSet)
                ImGui::SliderFloat("Sphere radius", &probeRadius, 1, 32, "%.0f units");
        }
        reset |= ImGui::SliderFloat("Field of view", &fov, 30, 120, "%.0f deg");
        ImGui::SliderFloat("Speed", &speed, 16, 4096, "%.0f units/s", ImGuiSliderFlags_Logarithmic);
        ImGui::SliderInt("Stop at samples", &maxSamples, 1, 65536, "%d", ImGuiSliderFlags_Logarithmic);
        if (refiner)
        {
            ImGui::SliderInt("Cache paths per luxel", &cachePaths, int(options.rays), 4096, "%d",
                ImGuiSliderFlags_Logarithmic);
            bool refining = refiner->Paths() < uint32_t(cachePaths);
            ImGui::Text("Cache: %u paths per luxel%s", refiner->Paths(), refining ? ", refining" : "");
            if (refining)
            {
                ImGui::SameLine();
                ImGui::ProgressBar(refiner->Progress(), {120, 0});
            }
            if (ImGui::Button("Reset cache"))
            {
                refiner->Reset();
                bindings->BindBuffer(refiner->Cache(), 8);
                reset = true;
            }
            ImGui::SameLine();
        }
        reset |= ImGui::Button("Restart");
        ImGui::TextDisabled("Right mouse: look. WASD, Space/Ctrl: move. Shift: faster. Wheel: speed.");
        ImGui::End();

        // Right mouse button looks around, the keys fly.
        bool right = glfwGetMouseButton(window.handle, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS;
        double x, y;
        glfwGetCursorPos(window.handle, &x, &y);
        if (right && !looking && !io.WantCaptureMouse)
        {
            looking = true;
            glfwSetInputMode(window.handle, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
            glfwGetCursorPos(window.handle, &x, &y);
        }
        else if (!right && looking)
        {
            looking = false;
            glfwSetInputMode(window.handle, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
        }
        if (looking && (x != lastX || y != lastY))
        {
            camera.yaw -= float(x - lastX) * 0.15f;
            camera.pitch = std::clamp(camera.pitch - float(y - lastY) * 0.15f, -89.f, 89.f);
            reset = true;
        }
        lastX = x;
        lastY = y;
        if (scrollDelta != 0 && !io.WantCaptureMouse)
            speed = std::clamp(speed * std::pow(1.25f, float(scrollDelta)), 16.f, 4096.f);
        scrollDelta = 0;

        float const yaw = camera.yaw * std::numbers::pi_v<float> / 180;
        float const pitch = camera.pitch * std::numbers::pi_v<float> / 180;
        Vec forward{std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
        Vec side{std::sin(yaw), -std::cos(yaw), 0};
        Vec up = Cross(side, forward);
        if (!io.WantCaptureKeyboard)
        {
            auto key = [&](int k) { return glfwGetKey(window.handle, k) == GLFW_PRESS ? 1.f : 0.f; };
            Vec move = forward * (key(GLFW_KEY_W) - key(GLFW_KEY_S)) + side * (key(GLFW_KEY_D) - key(GLFW_KEY_A))
                + Vec{0, 0, 1} * (key(GLFW_KEY_SPACE) - key(GLFW_KEY_LEFT_CONTROL));
            if (Dot(move, move) > 0)
            {
                float boost = key(GLFW_KEY_LEFT_SHIFT) ? 4.f : 1.f;
                camera.origin = camera.origin + Normal(move) * (speed * boost * dt);
                reset = true;
            }
        }
        // One frame in flight: the constants are rewritten while the GPU is idle.
        queue.WaitIdle();
        // Refine the cache a slice at a time, about 20 ms per frame. A finished sweep brings a new
        // cache, which restarts the image where the cache shows.
        if (refiner && refiner->Paths() < uint32_t(cachePaths))
        {
            auto start = Clock::now();
            if (refiner->Step(refineBudget))
            {
                bindings->BindBuffer(refiner->Cache(), 8);
                reset |= useCache;
            }
            else
            {
                float ms = std::chrono::duration<float, std::milli>(Clock::now() - start).count();
                refineBudget = std::clamp<size_t>(size_t(float(refineBudget) * 20.f / std::max(ms, 1.f)),
                    4096, 1u << 20);
            }
        }
        if (reset)
            frame = 0;
        bool const trace = frame < uint32_t(maxSamples);
        bool const redisplay = !trace && exposure != shownExposure;
        shownExposure = exposure;
        float const tanHalf = std::tan(fov * std::numbers::pi_v<float> / 360);
        ViewConstants view{camera.origin, frame, forward, uint32_t(mode), side * tanHalf, exposure,
            up * (tanHalf * float(height) / float(width)), 2 * tanHalf / float(width), width, height, redisplay ? 1u : 0u,
            uint32_t(useCache && cacheAtHit ? 1 + (cacheCells ? 2 : 0) : 0)};
        std::memcpy(constants->Map(), &view, sizeof(view));
        constants->Unmap();
        RootConstants root{width * height, uint32_t(scene.lights.size()), options.rays, options.skyRays,
            scene.skyOrigin, scene.skyScale, context.opaqueCount, uint32_t(bounces), useCache && gather ? 5u : 1u,
            useCache ? context.cacheMask : 0, context.skyIrradiance, useCache ? options.cacheCell : 0, 0,
            {0, whiteNoise ? 1u : 0u, 0}};

        auto cmd = queue.CreateCommandBuffer();
        if (firstFrame)
        {
            cmd->TransitionBarrier(accumulation, ImageLayout::kUndefined, ImageLayout::kShaderReadWrite);
            cmd->TransitionBarrier(sceneDepth, ImageLayout::kUndefined, ImageLayout::kShaderReadWrite);
        }
        firstFrame = false;
        if (trace || redisplay || outputLayout == ImageLayout::kUndefined)
        {
            cmd->TransitionBarrier(output, outputLayout, ImageLayout::kShaderReadWrite);
            cmd->BindPipeline(pipeline);
            cmd->BindDescriptorSet(bindings);
            cmd->SetRootConstants(&root, sizeof(root));
            cmd->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            cmd->TransitionBarrier(output, ImageLayout::kShaderReadWrite, ImageLayout::kCopySrc);
            outputLayout = ImageLayout::kCopySrc;
            if (trace)
                ++frame;
        }
        auto target = swapchain->GetCurrentImage();
        cmd->TransitionBarrier(target, ImageLayout::kPresent, ImageLayout::kCopyDst);
        cmd->CopyImage(target, output);
        cmd->TransitionBarrier(target, ImageLayout::kCopyDst, ImageLayout::kRenderTarget);
        size_t const shownProbes = probeSet ? probeSets[probeSet - 1].size() : 0;
        if (shownProbes)
        {
            ProbeConstants pc{camera.origin, probeRadius, forward, exposure, side * tanHalf,
                firstProbe[probeSet - 1], up * (tanHalf * float(height) / float(width)), 0};
            std::memcpy(probeConstants->Map(), &pc, sizeof(pc));
            probeConstants->Unmap();
            cmd->TransitionBarrier(sceneDepth, ImageLayout::kShaderReadWrite, ImageLayout::kShaderRead);
            cmd->TransitionBarrier(probeDepth, probeDepthLayout, ImageLayout::kCopyDst);
            cmd->ClearDepthImage(probeDepth, 1);
            cmd->TransitionBarrier(probeDepth, ImageLayout::kCopyDst, ImageLayout::kRenderTarget);
            probeDepthLayout = ImageLayout::kRenderTarget;
            cmd->BindPipeline(probePipeline);
            cmd->BindDescriptorSet(probeBindings);
            cmd->SetViewport(Viewport{0, 0, float(width), float(height), 0, 1});
            cmd->SetScissor(Rect{0, 0, int32_t(width), int32_t(height)});
            cmd->SetRenderTarget(target, probeDepth);
            cmd->Draw(uint32_t(icosphere.size()), uint32_t(shownProbes));
            cmd->TransitionBarrier(sceneDepth, ImageLayout::kShaderRead, ImageLayout::kShaderReadWrite);
        }
        imgui->Render(*cmd);
        cmd->TransitionBarrier(target, ImageLayout::kRenderTarget, ImageLayout::kPresent);
        queue.Submit(std::move(cmd));
        swapchain->Present();
    }
    queue.WaitIdle();
}
}  // namespace bake
