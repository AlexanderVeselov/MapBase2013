#pragma once

#include <vector>

class RenderTask;
struct RenderTaskContext;

class RenderGraph
{
public:
    void Reset();
    void AddTask(RenderTask& task);
    void Execute(RenderTaskContext& context) const;

private:
    std::vector<RenderTask*> tasks_;
};
