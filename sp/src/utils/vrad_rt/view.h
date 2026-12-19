#pragma once
#include "bake.h"
#include "gpu_acceleration_structure.hpp"
#include "gpu_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_queue.hpp"

namespace bake
{
// What Trace has on the GPU once the direct light and its cache are ready.
struct ViewContext
{
    gpu::Device& device;
    gpu::Queue& queue;
    gpu::AccelerationStructure& tlas;
    gpu::Buffer& surfaces;
    gpu::Buffer& lights;
    gpu::Buffer& materials;
    gpu::Buffer& pixels;
    gpu::Buffer& cache;
    uint32_t cacheMask;
    uint32_t opaqueCount;
    Vec skyIrradiance;
    bool fullCache;  // the cache holds the luxels' whole light too
    struct CacheRefiner* refiner;  // null without the full cache
};
// Refines the light cache while the viewer runs (gpu.cpp).
struct CacheRefiner
{
    virtual ~CacheRefiner() = default;
    // Traces the next budget samples of the sweep. True when a sweep ended and Cache() changed.
    virtual bool Step(size_t budget) = 0;
    virtual void Reset() = 0;  // back to the cache of the start
    virtual gpu::Buffer& Cache() = 0;
    virtual uint32_t Paths() const = 0;  // paths per luxel in the current cache
    virtual float Progress() const = 0;  // of the sweep in progress
};
struct ViewCamera
{
    Vec origin;
    float yaw = 0, pitch = 0;  // degrees, pitch up
};
// Opens a window and path traces the scene from a free-flying camera until it is closed.
// probeSets: the leaf ambient samples to show, named by probeNames.
void RunViewer(ViewContext const& context, Scene const& scene, Options const& options, ViewCamera camera,
    std::vector<std::vector<AmbientProbe>> const& probeSets, std::vector<char const*> const& probeNames);
}  // namespace bake
