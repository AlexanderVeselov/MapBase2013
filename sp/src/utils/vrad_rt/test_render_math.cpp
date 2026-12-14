#include "gpu_readback.h"
#include <cstdio>
#include <fstream>

int main(int argc, char** argv)
try
{
    using namespace gpu;
    bake::Check(argc == 3 || argc == 5, "Expected shader directory and test shader path");
    std::unique_ptr<Api> api(Api::Create(ApiType::kD3D12));
    api->SetShaderPath(argv[1]);
    auto device = api->CreateDevice();
    auto pipeline = device->CreateComputePipeline(argv[2]);
    auto& queue = device->GetQueue(QueueType::kGraphics);
    auto cmd = queue.CreateCommandBuffer();

    if (argc == 5)
    {
        // test_vrad_reference.py supplies one cluster, six WORLDLIGHTS, and
        // floor receivers reconstructed from the SDK's own lightmap axes.
        std::ifstream input(argv[3], std::ios::binary);
        auto bindings = pipeline->CreateDescriptorSet();
        std::vector<BufferPtr> keep;
        auto bind = [&](unsigned slot, unsigned stride) {
            uint32_t size = 0;
            input.read(reinterpret_cast<char*>(&size),4);
            bake::Check(size && size % stride == 0 && size <= (128u << 20), "Invalid fixture size");
            auto staging = device->CreateBuffer(size, stride, BufferFlags::kCpuAccess);
            input.read(static_cast<char*>(staging->Map()),size);
            staging->Unmap();
            bake::Check(bool(input), "Truncated fixture");
            auto dst = device->CreateBuffer(size, stride, BufferFlags::kShaderResource);
            cmd->CopyBuffer(staging, 0, dst, 0, size);
            bake::readback::Transition(*cmd,*dst,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bindings->BindBuffer(*dst,slot);
            keep.push_back(staging);
            keep.push_back(dst);
            return size;
        };
        bind(11,4);
        bind(14,4);
        bind(15,72);
        auto bytes = bind(16,12);
        std::vector<bake::Vec> values(bytes/12);
        auto output = device->CreateBuffer(bytes,12,BufferFlags::kStorage);
        bake::readback::Transition(*cmd,*output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bindings->BindBuffer(*output,0);
        cmd->BindPipeline(pipeline);
        cmd->BindDescriptorSet(bindings);
        cmd->Dispatch((bytes/12+63)/64,1,1);
        bake::readback::SubmitAndRead(*device, queue, std::move(cmd), *output, std::span(values));
        std::ofstream out(argv[4], std::ios::binary);
        out.write(reinterpret_cast<char const*>(values.data()),bytes);
        return out ? 0 : 1;
    }

    // A flat unit-intensity texel packs as 128/255 in an overbright LDR page.
    float packed = 4.5947938f * std::pow((128.f / 255.f + .055f) / 1.055f, 2.4f);
    struct Pair { float x, y; };
    Pair const expected[] = {
        {99.f / 256, 3.f / 256}, {19.f / (81 * 256), 0}, {1, 2},
        {.75f, .75f}, {1, 0}, {1, std::sqrt(1.f / 3)}, {packed, packed}, {std::sqrt(2.f / 3), 0},
        {1.f/321,1.f/6}, {.75f/16,.75f/8}, {1.6f,0}, {.1f,0}
    };
    Pair values[std::size(expected)]{};
    auto output = device->CreateBuffer(sizeof(values), sizeof(Pair), BufferFlags::kStorage);
    bake::readback::Transition(*cmd, *output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto bindings = pipeline->CreateDescriptorSet();
    bindings->BindBuffer(*output, 0);
    cmd->BindPipeline(pipeline);
    cmd->BindDescriptorSet(bindings);
    cmd->Dispatch(1, 1, 1);
    bake::readback::SubmitAndRead(*device, queue, std::move(cmd), *output, std::span<Pair>(values));
    for (size_t i = 0; i < std::size(values); ++i)
    {
        Pair a = values[i], b = expected[i];
        if (!(std::abs(a.x - b.x) < 1e-4f && std::abs(a.y - b.y) < 1e-4f))
        {
            std::fprintf(stderr, "Render math case %zu: GPU (%g, %g), expected (%g, %g)\n", i, a.x, a.y, b.x, b.y);
            return 1;
        }
    }
    return 0;
}
catch (std::exception const& error)
{
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
