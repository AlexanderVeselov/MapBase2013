#pragma once

struct RenderSettings;

// The renderer options from Source's console variables, read once per frame.
void ReadSourceRenderSettings(RenderSettings& out_settings);

// Routes the renderer log (rn::Log) to Msg, DevMsg and Warning.
void InstallSourceLog();
