#pragma once

struct RenderTaskContext;

class RenderTask
{
public:
    virtual ~RenderTask() = default;
    virtual char const* GetName() const = 0;
    virtual void Execute(RenderTaskContext& context) = 0;
};
