#pragma once

#include "../render_backend.h"
#include "../render_scene.h"
#include "mathlib/vmatrix.h"

#include <array>
#include <vector>

struct RenderTaskContext
{
    RenderBackendContext& backend;
    RenderBackendResources& backend_resources;
    RenderScene& scene;
    std::array<Vector, 8> const& camera_frustum_corners;
    uint32_t viewport_width = 0;
    uint32_t viewport_height = 0;
    bool shadowmaps_enabled = false;
    bool preserve_background = false;
    Vector camera_origin;
    Vector camera_forward;
    VMatrix const* clip_reprojection = nullptr; // current clip -> previous clip, row-vector convention
    Vector2D jitter_ndc = Vector2D(0.0f, 0.0f);
    bool taa_enabled = false;
};

class RenderTask
{
public:
    virtual ~RenderTask() = default;
    virtual char const* GetName() const = 0;
    virtual void Execute(RenderTaskContext& context) = 0;
};

class RenderGraph
{
public:
    void Reset();
    void AddTask(RenderTask& task);
    void Execute(RenderTaskContext& context) const;

private:
    std::vector<RenderTask*> tasks_;
};
