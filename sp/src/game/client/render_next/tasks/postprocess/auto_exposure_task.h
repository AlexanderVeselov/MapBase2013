#pragma once

#include "../../core/render_task.h"
#include "../../backend/render_backend.h"
#include "../../core/render_settings.h"

#include "gpu_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_pipeline.hpp"

// r_rendernext_autoexposure: measures the luminance histogram of the HDR scene color in place of
// Source's occlusion-query histogram.
//   1: Source's algorithm (mat_tonemap_algorithm 1) on the HDR color.
//   2: modern metering: log2 histogram with a center-weighted mask, average of a percentile window,
//      middle grey target with exposure compensation, adapted over time in EV.
class AutoExposureTask final : public RenderTask
{
public:
    static constexpr uint32_t kBinCount = 256;
    static constexpr float kSourceMaxLuminance = 4.0f;
    static constexpr float kLog2Min = -12.0f;
    static constexpr float kLog2Max = 8.0f;
    static constexpr float kWeightScale = 16.0f;

    struct Measurement
    {
        uint32_t mode = 0;
        // Mode 1: Source's target as a factor of the exposure the frame was rendered with.
        float target_ratio = 1.0f;
        // Mode 2: average log2 scene luminance of the percentile window, before compensation.
        float average_ev = 0.0f;
    };

    void Initialize(gpu::DevicePtr const& device);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

    // After the frame's commands completed. False if the frame was not measured.
    bool Resolve(Measurement* measurement);

    struct Adaptation
    {
        float exposure = 1.0f;
        // Diagnostics: the metered EV after the dark compensation, the target exposure and its range.
        float scene_ev = 0.0f;
        float target = 1.0f;
        float min_exposure = 0.0f;
        float max_exposure = 0.0f;
    };
    // Mode 2: moves the exposure dt seconds towards middle grey for the measured scene, within the
    // host's [min_exposure, max_exposure] (env_tonemap_controller) unless the settings replace it.
    // current_exposure is the one the host applies now; it restarts the adaptation when it jumps
    // (level load, spawn) away from the last result.
    Adaptation Adapt(Measurement const& measurement, RenderSettings::Exposure const& settings,
        float min_exposure, float max_exposure, float current_exposure, float dt);
    float GetAdaptedExposure() const { return adapted_exposure_; }

private:
    gpu::ComputePipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
    gpu::BufferPtr histogram_;
    gpu::BufferPtr zeros_;
    BufferReadback readback_;
    uint32_t recorded_mode_ = 0;
    // The metering settings of the recorded frame, which Resolve reads after it completed.
    RenderSettings::Exposure recorded_settings_;
    float adapted_exposure_ = 1.0f;
};
