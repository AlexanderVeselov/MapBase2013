#include "gpu_readback.h"
#include <cstdio>

int main(int argc, char** argv)
try
{
    using namespace gpu;
    bake::Check(argc == 3, "Expected shader directory and test shader path");
    std::unique_ptr<Api> api(Api::Create(ApiType::kD3D12));
    api->SetShaderPath(argv[1]);
    auto device = api->CreateDevice();
    auto pipeline = device->CreateComputePipeline(argv[2]);
    auto& queue = device->GetQueue(QueueType::kGraphics);
    auto cmd = queue.CreateCommandBuffer();

    // A flat unit-intensity texel packs as 128/255 in an overbright LDR page.
    float packed = 4.5947938f * std::pow((128.f / 255.f + .055f) / 1.055f, 2.4f);
    struct Pair { float x, y; };
    Pair const expected[] = {
        {99.f / 256, 3.f / 256}, {19.f / (81 * 256), 0}, {1, 2},
        {.75f, .75f}, {1, 0}, {1, std::sqrt(1.f / 3)}, {packed, packed}, {std::sqrt(2.f / 3), 0}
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
