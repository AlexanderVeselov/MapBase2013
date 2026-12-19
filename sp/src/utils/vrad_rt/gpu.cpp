#include "gpu_readback.h"
#include "view.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <unordered_map>
// windef.h defines far away, which hides Lighting::far.
#undef far

namespace bake
{
namespace
{
using namespace gpu;

using readback::Transition;
using readback::SubmitAndRead;

struct Uploads
{
    Device& device;
    CommandBuffer& cmd;
    std::vector<BufferPtr> staging;
    template <class T>
    BufferPtr Copy(std::span<T const> data, BufferFlags flags = BufferFlags::kShaderResource)
    {
        auto src = device.CreateBuffer(data.size_bytes(), sizeof(T), BufferFlags::kCpuAccess);
        std::memcpy(src->Map(), data.data(), data.size_bytes());
        src->Unmap();
        staging.push_back(src);
        auto dst = device.CreateBuffer(data.size_bytes(), sizeof(T), flags);
        cmd.CopyBuffer(src, 0, dst, 0, data.size_bytes());
        Transition(cmd, *dst, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return dst;
    }
};

// Average the direct irradiance (lights and sun, without the sky that escaping paths bring) of
// the unbumped samples in world-space cells, one per dominant normal axis, weighted by the area
// of each luxel in the cell. The keys and the open-addressing table must match LightCacheKey
// and CachedDirect in bake.hlsl.
// full: the whole irradiance of the luxels (direct, sky and reflected), for the final gather.
struct CacheEntry
{
    uint32_t key[2];
    Vec irradiance;
    Vec full;
};
static_assert(sizeof(CacheEntry) == 32);

uint32_t LightCacheHash(uint32_t a, uint32_t b)
{
    uint32_t h = a * 0x9e3779b1u ^ b * 0x85ebca77u;
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h;
}

std::vector<CacheEntry> BuildLightCache(Scene const& scene, std::vector<Lighting> const& direct, float cell)
{
    struct Sum { Vec irradiance, full; float count = 0; };
    std::unordered_map<uint64_t, Sum> cells;
    cells.reserve(scene.samples.size());
    for (size_t i = 0; i < scene.samples.size(); ++i)
    {
        auto const& s = scene.samples[i];
        // Skip uncovered and unshadowed samples, and the bump planes of bumped faces.
        if ((s.flags & 9) || s.basis.x != s.normal.x || s.basis.y != s.normal.y || s.basis.z != s.normal.z)
            continue;
        // Offset along the normal like path vertices, so a surface on a cell boundary is consistent.
        Vec p = s.position + s.normal * 0.125f;
        float n[3] = {s.normal.x, s.normal.y, s.normal.z};
        float a[3] = {std::abs(n[0]), std::abs(n[1]), std::abs(n[2])};
        uint32_t axis = a[0] >= a[1] && a[0] >= a[2] ? 0 : (a[1] >= a[2] ? 1 : 2);
        uint32_t const sign = n[axis] < 0 ? 1 : 0;
        // Cover the luxel's square on the surface, not only the cell of its center: a luxel is
        // often several cells wide (lightmap scale 64 or 128), and a path vertex in a cell no
        // luxel center reaches would miss the cache. Points one cell apart step over the two
        // other axes and stay on the surface plane; each adds its share of the luxel's area to
        // its cell. A luxel no larger than a cell keeps to the cell of its center.
        uint32_t const b = (axis + 1) % 3, c = (axis + 2) % 3;
        float const luxel = std::max(s.luxel, 0.f);
        int const steps = std::max(1, int(std::ceil(luxel / cell - 0.01f)));
        float const step = luxel / float(steps);
        float const area = std::max(step, 1.f) * std::max(step, 1.f);
        Lighting const& l = direct[i];
        Vec const irradiance = (l.local + l.environment - l.sky) * area;
        Vec const full = (l.local + l.environment + l.indirect) * area;
        auto floorCell = [cell](float v) { return uint32_t(int32_t(std::floor(v / cell))); };
        for (int u = 0; u < steps; ++u)
            for (int v = 0; v < steps; ++v)
            {
                float du = (float(u) + 0.5f) * step - luxel / 2, dv = (float(v) + 0.5f) * step - luxel / 2;
                float q[3] = {p.x, p.y, p.z};
                q[b] += du;
                q[c] += dv;
                q[axis] -= (n[b] * du + n[c] * dv) / n[axis];
                uint32_t k0 = (floorCell(q[0]) & 0xffff) | (floorCell(q[1]) << 16);
                uint32_t k1 = (floorCell(q[2]) & 0xffff) | ((axis * 2 + sign) << 16) | (1u << 24);
                auto& sum = cells[uint64_t(k1) << 32 | k0];
                sum.irradiance = sum.irradiance + irradiance;
                sum.full = sum.full + full;
                sum.count += area;
            }
    }
    size_t size = 1024;
    while (size < cells.size() * 2)
        size *= 2;
    std::vector<CacheEntry> table(size);
    for (auto const& [key, sum] : cells)
    {
        uint32_t k0 = uint32_t(key), k1 = uint32_t(key >> 32);
        size_t slot = LightCacheHash(k0, k1) & (size - 1);
        while (table[slot].key[1])
            slot = (slot + 1) & (size - 1);
        table[slot] = {{k0, k1}, sum.irradiance * (1.f / sum.count), sum.full * (1.f / sum.count)};
    }
    std::fprintf(stderr, "Light cache: %zu cells of %g units in %zu slots\n", cells.size(), cell, size);
    return table;
}
// The viewer's cache, refined while it runs: every sweep traces the direct light and the paths of
// all luxels again with the next samples of their sequences, a slice per call, then averages them
// with the earlier sweeps and rebuilds the cache. The table keeps its size: the cells do not change.
using RunPass = std::function<void(uint32_t, BufferPtr const&, uint32_t, std::span<Lighting>,
    std::span<Sample const>, uint32_t)>;
class Refiner final : public CacheRefiner
{
public:
    Refiner(Scene const& scene, std::vector<Lighting> const& first, BufferPtr cache, uint32_t mask,
        Options const& options, std::function<BufferPtr(std::vector<CacheEntry> const&)> upload, RunPass run,
        uint32_t& sweep)
        : scene_(scene), first_(first), initial_(cache), cache_(cache), mask_(mask), options_(options),
          upload_(std::move(upload)), run_(std::move(run)), sweep_(sweep)
    {
        Reset();
    }
    bool Step(size_t budget) override
    {
        size_t count = std::min(budget, scene_.samples.size() - cursor_);
        std::span<Sample const> input = std::span<Sample const>(scene_.samples).subspan(cursor_, count);
        direct_.resize(count);
        paths_.resize(count);
        sweep_ = sweeps_;
        run_(0, cache_, mask_, direct_, input, options_.rays);
        run_(1, cache_, mask_, paths_, input, options_.rays);
        sweep_ = 0;
        for (size_t k = 0; k < count; ++k)
        {
            Lighting& s = sum_[cursor_ + k];
            Lighting const& d = direct_[k];
            s.local = s.local + d.local;
            s.environment = s.environment + d.environment;
            s.sky = s.sky + d.sky;
            s.far = s.far + d.far;
            s.indirect = s.indirect + paths_[k].indirect;
        }
        cursor_ += count;
        if (cursor_ < scene_.samples.size())
            return false;
        cursor_ = 0;
        ++sweeps_;
        std::vector<Lighting> mean(sum_.size());
        float const k = 1.f / float(sweeps_);
        for (size_t i = 0; i < sum_.size(); ++i)
        {
            Lighting const& s = sum_[i];
            mean[i] = {s.local * k, s.environment * k, s.indirect * k, s.sky * k, s.far * k};
        }
        auto entries = BuildLightCache(scene_, mean, options_.cacheCell);
        Check(entries.size() - 1 == mask_, "The refined light cache changed its cells");
        cache_ = upload_(entries);
        return true;
    }
    void Reset() override
    {
        sum_ = first_;
        sweeps_ = 1;
        cursor_ = 0;
        cache_ = initial_;
    }
    gpu::Buffer& Cache() override { return *cache_; }
    uint32_t Paths() const override { return sweeps_ * options_.rays; }
    float Progress() const override { return float(cursor_) / float(scene_.samples.size()); }
private:
    Scene const& scene_;
    std::vector<Lighting> const& first_;
    BufferPtr initial_, cache_;
    uint32_t mask_;
    Options const& options_;
    std::function<BufferPtr(std::vector<CacheEntry> const&)> upload_;
    RunPass run_;
    uint32_t& sweep_;
    std::vector<Lighting> sum_, direct_, paths_;
    uint32_t sweeps_ = 1;
    size_t cursor_ = 0;
};
}  // namespace

std::vector<Lighting> Trace(Scene const& scene, Options const& options, std::vector<uint32_t>& depths,
    AmbientJob* ambient, ViewHook const* view)
{
    using namespace gpu;
    std::unique_ptr<Api> api(Api::Create(ApiType::kD3D12));
    wchar_t exe[32768];
    DWORD length = GetModuleFileNameW(nullptr, exe, std::size(exe));
    Check(length && length < std::size(exe), "Cannot resolve executable path");
    api->SetShaderPath(fs::path(exe).parent_path().string().c_str());
    auto device = api->CreateDevice();
    Check(device->SupportsRayQuery(), "DXR 1.1 Ray Query is required");
    auto pipeline = device->CreateComputePipeline("bake.hlsl");
    auto& queue = device->GetQueue(QueueType::kGraphics);
    AccelerationStructurePtr blas, tlas;
    BufferPtr surfaces, lights, materials, pixels;
    uint32_t opaqueCount = 0;
    {
        auto cmd = queue.CreateCommandBuffer();
        Uploads upload{*device, *cmd};
        // Keep the hardware opaque path for ordinary geometry. DXR numbers
        // primitives separately for each geometry in the BLAS.
        std::vector<uint32_t> indices;
        std::vector<Surface> ordered;
        for (bool opaque : {true,false})
        {
            for (uint32_t i = 0; i < scene.surfaces.size(); ++i)
            {
                auto& s = scene.surfaces[i];
                if ((scene.materials.entries.at(s.material).cutoff < 0) != opaque) continue;
                indices.insert(indices.end(), {3*i, 3*i+1, 3*i+2});
                ordered.push_back(s);
            }
            if (opaque) opaqueCount = uint32_t(ordered.size());
        }
        AccelerationStructureGeometryDesc geo{};
        geo.vertex_buffer = upload.Copy<Vec>(scene.vertices, BufferFlags::kAccelerationStructureBuildInput);
        geo.index_buffer = upload.Copy<uint32_t>(indices, BufferFlags::kAccelerationStructureBuildInput);
        geo.vertex_stride = sizeof(Vec);
        geo.vertex_count = uint32_t(indices.size());
        std::vector<AccelerationStructureGeometryDesc> geometries;
        geo.index_count = 3*opaqueCount;
        if (geo.index_count) geometries.push_back(geo);
        geo.opaque = false;
        geo.index_offset = geo.index_count*sizeof(uint32_t);
        geo.index_count = geo.vertex_count-geo.index_count;
        if (geo.index_count) geometries.push_back(geo);
        blas = device->CreateBottomLevelAccelerationStructure(geometries);
        cmd->BuildBottomLevelAccelerationStructure(*blas, geometries);
        tlas = device->CreateTopLevelAccelerationStructure(1);
        AccelerationStructureInstanceDesc instance{};
        instance.bottom_level = blas.get();
        cmd->BuildTopLevelAccelerationStructure(*tlas, {instance});
        surfaces = upload.Copy<Surface>(ordered);
        materials = upload.Copy<ShadingMaterial>(scene.materials.entries);
        pixels = upload.Copy<uint32_t>(scene.materials.pixels);
        lights = upload.Copy<Light>(scene.lights);
        queue.Submit(std::move(cmd));
        queue.WaitIdle();
    }

    // The shadow pass shares the light pass TLAS and alpha-test logic.
    // Allocate complete cubes, reducing the larger resolutions first.
    // A point or spot light gets about one texel per world unit at a quarter
    // of the radius RenderNext lights per pixel: d2_prison_02 wall lamps cast
    // pipe shadows a few units wide, which 256 texels turned into steps.
    std::vector<uint32_t> edges(scene.lights.size());
    size_t words = 0;
    unsigned largest = 0;
    for (unsigned i = 0; i < edges.size(); ++i)
    {
        auto const& l = scene.lights[i];
        if (l.type > Spot) continue;
        float peak = std::max({l.intensity.x,l.intensity.y,l.intensity.z});
        unsigned edge = peak > 16384 ? 64 : peak > 512 ? 32 : 16;
        if (l.type != Emitter)
        {
            float radius = rtlight::RuntimeRadius(uint32_t(l.type), peak / 255, l.attenuation.x, l.attenuation.y,
                l.attenuation.z, l.fade.x, l.fade.y, l.fade.z);
            for (edge = 128; edge < 1024 && edge < radius / 2; edge *= 2) {}
        }
        edges[i] = edge;
        largest = std::max(largest, edge);
        words += 3 * edge * edge;
    }
    for (unsigned edge = largest; words > (24u << 20); edge /= 2)
    {
        Check(edge > 8, "Static shadow atlas overflow");
        for (auto& size : edges)
            if (size == edge)
            {
                size /= 2;
                words -= 9 * size * size;
            }
    }
    auto depth = device->CreateBuffer(options.external && words ? words * 4 : 4, 4, BufferFlags::kStorage);
    if (options.external)
    {
        size_t directory = rtlight::depthStride * (edges.size()+1);
        depths.resize(directory + words);
        depths[2] = uint32_t(edges.size());
        if (words)
        {
            auto cmd = queue.CreateCommandBuffer();
            Uploads upload{*device, *cmd};
            auto samples = upload.Copy<Sample>(std::span(scene.samples).first(1));
            auto cache = upload.Copy<CacheEntry>(std::vector<CacheEntry>(1));
            auto dummy = device->CreateBuffer(sizeof(Lighting), sizeof(Lighting), BufferFlags::kStorage);
            Transition(*cmd, *depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Transition(*cmd, *dummy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            auto bindings = pipeline->CreateDescriptorSet();
            bindings->BindAccelerationStructure(*tlas, 0);
            bindings->BindBuffer(*surfaces, 1);
            bindings->BindBuffer(*lights, 2);
            bindings->BindBuffer(*samples, 3);
            bindings->BindBuffer(*dummy, 4);
            bindings->BindBuffer(*materials, 6);
            bindings->BindBuffer(*pixels, 7);
            bindings->BindBuffer(*cache, 8);
            bindings->BindBuffer(*depth, 9);
            cmd->BindPipeline(pipeline);
            cmd->BindDescriptorSet(bindings);
            uint32_t offset = 0;
            for (unsigned i = 0; i < edges.size(); ++i)
            {
                uint32_t edge = edges[i];
                if (!edge) continue;
                auto record = depths.data() + rtlight::depthStride * (i+1);
                record[0] = uint32_t(directory) + offset;
                record[1] = edge;
                std::memcpy(record + 2, &scene.lights[i].fade, sizeof(Vec));
                uint32_t count = 3 * edge * edge;
                uint32_t constants[20] = {count, uint32_t(edges.size()), edge, i, 0,0,0,0, opaqueCount,0,2,offset};
                cmd->SetRootConstants(constants, sizeof(constants));
                cmd->Dispatch((count+63)/64,1,1);
                offset += count;
            }
            SubmitAndRead(*device, queue, std::move(cmd), *depth, std::span(depths).subspan(directory));
            depth = device->CreateBuffer(4,4,BufferFlags::kStorage);
        }
    }

    std::vector<Lighting> result(scene.samples.size());
    // A fixed work budget can starve the GPU: d1_trainstation_02 used just
    // two thread groups per synchronous readback. Start conservatively, then
    // scale by measured dispatch + readback time. Keep a hard ceiling in case
    // the next region is much more expensive (e.g. moving from sky to indoors).
    using Clock = std::chrono::steady_clock;
    Vec skyIrradiance{};
    for (auto const& l : scene.lights)
        if (l.type == Sky) skyIrradiance = skyIrradiance + l.intensity;
    bool const indirect = options.bounces && options.rays;
    bool const gather = indirect && options.cacheFull && options.cacheCell > 0;
    size_t const total = result.size() * (view || !indirect ? 1 : gather ? 3 : 2);
    size_t done = 0;
    auto lastReport = Clock::now();
    std::fprintf(stderr, "DXR: 0%% (0/%zu samples, %zu lights)\n", total, scene.lights.size());

    // Pass 0 writes the direct light of every sample. Pass 1 path traces the indirect light,
    // reading the direct light of path vertices from the cache built out of pass 0.
    bool quiet = false;  // the viewer refines its cache without progress lines
    uint32_t sweep = 0;  // the viewer's refinement continues the samples of the luxels
    auto run = [&](uint32_t pass, BufferPtr const& cache, uint32_t cacheMask, std::span<Lighting> out,
        std::span<Sample const> input, uint32_t rays) {
        // Cached vertices cost a lookup. Russian roulette ends most paths after two or three.
        size_t work = pass == 0 ? options.skyRays + scene.lights.size() : pass == 4 ? 6 : pass == 5 ? rays * 2
            : rays * std::min(options.bounces, 3u) * (options.cacheCell > 0 ? 8 : scene.lights.size());
        auto limit = [work](size_t budget) {
            return std::clamp<size_t>(budget / std::max<size_t>(work, 1) / 64, 1, 1024) * 64;
        };
        size_t batch = limit(1u << 28);
        // At very low occupancy a single wave can already exceed the timing
        // target. Do not keep shrinking the dispatch in response to that latency.
        size_t const minBatch = limit(1u << 26);
        size_t const maxBatch = limit(1u << 30);
        for (size_t first = 0; first < out.size();)
        {
            auto start = Clock::now();
            size_t count = std::min(batch, out.size() - first);
            auto cmd = queue.CreateCommandBuffer();
            Uploads upload{*device, *cmd};
            auto samples = upload.Copy<Sample>(input.subspan(first, count));
            auto output = device->CreateBuffer(count * sizeof(Lighting), sizeof(Lighting), BufferFlags::kStorage);
            Transition(*cmd, *output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            auto bindings = pipeline->CreateDescriptorSet();
            bindings->BindAccelerationStructure(*tlas, 0);
            bindings->BindBuffer(*surfaces, 1);
            bindings->BindBuffer(*lights, 2);
            bindings->BindBuffer(*samples, 3);
            bindings->BindBuffer(*output, 4);
            Transition(*cmd, *depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            bindings->BindBuffer(*depth, 9);
            bindings->BindBuffer(*materials, 6);
            bindings->BindBuffer(*pixels, 7);
            bindings->BindBuffer(*cache, 8);
            struct Constants
            {
                uint32_t count, lights, rays, skyRays;
                Vec skyOrigin;
                float skyScale;
                uint32_t opaqueCount, maxBounces, pass, cacheMask;
                Vec skyIrradiance;
                float cacheCell;
                uint32_t sampleOffset, padding[3];
            } constants{uint32_t(count), uint32_t(scene.lights.size()), rays, options.skyRays,
                scene.skyOrigin, scene.skyScale, opaqueCount, options.bounces, pass, cacheMask, skyIrradiance,
                options.cacheCell, sweep, {options.seed, 0, 0}};
            static_assert(sizeof(Constants) == 80);
            cmd->BindPipeline(pipeline);
            cmd->BindDescriptorSet(bindings);
            cmd->SetRootConstants(&constants, sizeof(constants));
            cmd->Dispatch(uint32_t((count + 63) / 64), 1, 1);
            SubmitAndRead(*device, queue, std::move(cmd), *output, out.subspan(first, count));
            first += count;
            // The leaf ambient passes are not part of the progress RenderNext reads.
            bool const progress = !quiet && (pass <= 1 || pass == 5);
            done += progress ? count : 0;
            auto now = Clock::now();
            if (progress && (now - lastReport >= std::chrono::seconds(2) || done == total))
            {
                std::fprintf(stderr, "DXR: %zu%% (%zu/%zu samples, batch %zu)\n",
                    done * 100 / total, done, total, batch);
                lastReport = now;
            }
            // Grow at most twofold towards 50 ms. Leave room for contention
            // before backing off so a single slow submission does not starve DXR.
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
            if (ms < 35 || ms > 250)
            {
                size_t target = ms > 250 ? batch / 2 : batch * 50 / std::max<size_t>(1, ms);
                batch = std::clamp<size_t>(target / 64 * 64, minBatch, std::min(maxBatch, batch * 2));
            }
        }
    };

    auto upload = [&](std::vector<CacheEntry> const& entries) {
        auto cmd = queue.CreateCommandBuffer();
        Uploads copy{*device, *cmd};
        auto buffer = copy.Copy<CacheEntry>(entries);
        queue.Submit(std::move(cmd));
        queue.WaitIdle();
        return buffer;
    };
    std::vector<CacheEntry> empty(1);
    auto none = upload(empty);
    run(0, none, 0, result, scene.samples, options.rays);
    if (!indirect && !view)
        return result;

    uint32_t mask = 0;
    BufferPtr cache = none;
    if (options.cacheCell > 0)
    {
        auto entries = BuildLightCache(scene, result, options.cacheCell);
        mask = uint32_t(entries.size() - 1);
        cache = upload(entries);
    }
    auto traceAmbient = [&] {
        if (!ambient || ambient->candidates.empty())
            return;
        std::vector<Lighting> valid(ambient->candidates.size());
        run(4, cache, mask, valid, ambient->candidates, 1);
        auto sides = ambient->select(valid);
        ambient->sides.resize(sides.size());
        // VRAD casts 162 rays per sample. Few samples need little time: trace four times the
        // lightmaps' paths per side to keep the noise out of the sample selection.
        if (!sides.empty())
            run(3, cache, mask, ambient->sides, sides, std::min(options.rays * 4, 1024u));
    };
    // The viewer can gather from the whole light of the luxels: trace their paths first.
    bool const viewGather = view && indirect && options.cacheCell > 0;
    if (view && !viewGather)
    {
        traceAmbient();
        (*view)(ViewContext{*device, queue, *tlas, *surfaces, *lights, *materials, *pixels, *cache, mask,
            opaqueCount, skyIrradiance, false, nullptr});
        return result;
    }
    std::vector<Lighting> paths(result.size());
    run(1, cache, mask, paths, scene.samples, options.rays);
    for (size_t i = 0; i < result.size(); ++i)
        result[i].indirect = paths[i].indirect;
    // Final gather: the cache now holds the whole light of the luxels, and the paths end at the
    // first vertex that finds a cell. The direct light in the cache is unchanged.
    if (gather || viewGather)
    {
        cache = upload(BuildLightCache(scene, result, options.cacheCell));
        if (view)
        {
            traceAmbient();
            Refiner refiner(scene, result, cache, mask, options, upload, run, sweep);
            quiet = true;
            (*view)(ViewContext{*device, queue, *tlas, *surfaces, *lights, *materials, *pixels, *cache, mask,
                opaqueCount, skyIrradiance, true, &refiner});
            return result;
        }
        run(5, cache, mask, paths, scene.samples, options.rays);
        for (size_t i = 0; i < result.size(); ++i)
            result[i].indirect = paths[i].indirect;
    }
    traceAmbient();
    return result;
}
}  // namespace bake
