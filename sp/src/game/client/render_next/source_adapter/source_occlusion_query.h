#pragma once

#include <memory>

class IShaderAPI;

// Keep the SDK shader API and d3d9.h in separate translation units. Both define D3DFORMAT.
struct SourceQueryDeleter
{
    IShaderAPI* api = nullptr;
    void operator()(void* handle) const;
};

using SourceOcclusionQuery = std::unique_ptr<void, SourceQueryDeleter>;
SourceOcclusionQuery CreateSourceOcclusionQuery();
