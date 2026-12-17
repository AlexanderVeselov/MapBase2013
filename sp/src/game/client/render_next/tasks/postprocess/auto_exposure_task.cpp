#include "cbase.h"
#include "auto_exposure_task.h"
#include "../../core/render_task_context.h"
#include "../../backend/render_backend.h"
#include "../../core/render_settings.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
// CLuminanceHistogramSystem::FindLocationOfPercentBrightPixels (mat_tonemap_algorithm 1) on the
// finer HDR histogram: the luminance above which the given percentage of pixels lies.
float FindLocationOfPercentBrightPixels(uint32_t const* histogram, uint32_t total, float percent_bright_pixels,
    float percent_target_to_snap_to = -1.0f)
{
    float const bin_width = AutoExposureTask::kSourceMaxLuminance / AutoExposureTask::kBinCount;
    float tested = 0.0f;
    for (int bin = AutoExposureTask::kBinCount - 1; bin >= 0; --bin)
    {
        float const needed = percent_bright_pixels / 100.0f - tested;
        float const fraction = float(histogram[bin]) / float(total);
        if (fraction >= needed)
        {
            float const max_lum = (bin + 1) * bin_width;
            float location = fraction > 0.0f ? max_lum - bin_width * (needed / fraction) : max_lum;
            location = (std::max)(bin * bin_width, (std::min)(max_lum, location));
            if (percent_target_to_snap_to >= 0.0f && location <= 1.0f)
            {
                // Sticky bin: Source keeps the scale while the border shares the target's bin. Its
                // 16 bins over [0, 1] are spaced as (i / 16)^1.5.
                float const target = percent_target_to_snap_to / 100.0f;
                int const coarse = (std::min)(15, int(std::pow(location, 1.0f / 1.5f) * 16.0f));
                float const coarse_min = std::pow(coarse / 16.0f, 1.5f);
                float const coarse_max = std::pow((coarse + 1) / 16.0f, 1.5f);
                if (coarse_min <= target && coarse_max >= target)
                    return target;
            }
            return location;
        }
        tested += fraction;
    }
    return -1.0f;
}

// CLuminanceHistogramSystem::GetTargetTonemapScalar (mat_tonemap_algorithm 1), without the
// multiply by the last scale.
float SourceTargetRatio(uint32_t const* histogram, uint32_t total, RenderSettings::Exposure const& settings)
{
    float const target = settings.source_percent_target;
    float location = FindLocationOfPercentBrightPixels(histogram, total, settings.source_percent_bright_pixels, target);
    if (location < 0.0f)
        location = target / 100.0f;
    location = (std::max)(0.0001f, location);
    float scalar = (target / 100.0f) / location;

    float const average_location = FindLocationOfPercentBrightPixels(histogram, total, 50.0f);
    if (average_location > 0.0f)
        scalar = (std::max)(scalar, (settings.source_min_avglum / 100.0f) / average_location);
    return scalar;
}

// The mean log2 luminance of the pixels between the low and high percentiles.
bool PercentileWindowAverage(uint32_t const* histogram, uint32_t total, RenderSettings::Exposure const& settings,
    float* average_ev)
{
    float const low_percent = settings.low_percent;
    float const high_percent = (std::max)(low_percent + 1.0f, settings.high_percent);
    double const low = total * double(low_percent) / 100.0;
    double const high = total * double((std::min)(100.0f, high_percent)) / 100.0;
    float const stops_per_bin = (AutoExposureTask::kLog2Max - AutoExposureTask::kLog2Min) / AutoExposureTask::kBinCount;
    double below = 0.0;
    double weighted_sum = 0.0;
    double weight = 0.0;
    for (uint32_t bin = 0; bin < AutoExposureTask::kBinCount; ++bin)
    {
        double const count = histogram[bin];
        double const inside = (std::min)(below + count, high) - (std::max)(below, low);
        if (inside > 0.0)
        {
            weighted_sum += inside * (AutoExposureTask::kLog2Min + (bin + 0.5f) * stops_per_bin);
            weight += inside;
        }
        below += count;
    }
    if (weight <= 0.0)
        return false;
    *average_ev = float(weighted_sum / weight);
    return true;
}
}

void AutoExposureTask::Initialize(gpu::DevicePtr const& device)
{
    pipeline_ = device->CreateComputePipeline("auto_exposure.cs");
    descriptor_set_ = pipeline_->CreateDescriptorSet();
    histogram_ = device->CreateBuffer(kBinCount * sizeof(uint32_t), sizeof(uint32_t),
        gpu::BufferFlags::kShaderResource | gpu::BufferFlags::kStorage);
    zeros_ = device->CreateBuffer(kBinCount * sizeof(uint32_t), sizeof(uint32_t), gpu::BufferFlags::kCpuAccess);
    std::memset(zeros_->Map(), 0, kBinCount * sizeof(uint32_t));
    zeros_->Unmap();
    descriptor_set_->BindBuffer(*histogram_, 1);
    recorded_mode_ = 0;
}

char const* AutoExposureTask::GetName() const
{
    return "AutoExposure";
}

void AutoExposureTask::Execute(RenderTaskContext& context)
{
    recorded_mode_ = 0;
    if (context.auto_exposure == 0 || context.exposure <= 0.0f)
        return;

    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    struct Constants
    {
        uint32_t region_min[2];
        uint32_t region_max[2];
        uint32_t mode;
        float inv_exposure;
        float log2_min;
        float bins_per_stop;
        float center_weight;
    } constants = {{0, 0}, {width, height}, context.auto_exposure, 1.0f / context.exposure, kLog2Min,
        kBinCount / (kLog2Max - kLog2Min), context.settings.exposure.center_weight};
    if (context.auto_exposure == 1)
    {
        // The exposure center region of CHistogram_entry_t::IssueQuery.
        uint32_t const skip_x = uint32_t(width * 0.5f * (1.0f - context.settings.exposure.source_center_region_x));
        uint32_t const skip_y = uint32_t(height * 0.5f * (1.0f - context.settings.exposure.source_center_region_y));
        constants.region_min[0] = skip_x;
        constants.region_min[1] = skip_y;
        constants.region_max[0] = width - skip_x;
        constants.region_max[1] = height - skip_y;
    }
    if (constants.region_max[0] <= constants.region_min[0] || constants.region_max[1] <= constants.region_min[1])
        return;

    auto& commands = *context.backend.cmd_buffer;
    commands.CopyBuffer(zeros_, 0, histogram_, 0, kBinCount * sizeof(uint32_t));
    ToUnorderedAccess(context.backend, histogram_);
    TransitionRenderImage(context.backend, context.backend_resources.hdr_color_texture, gpu::ImageLayout::kShaderRead);
    descriptor_set_->BindImage(*context.backend_resources.hdr_color_texture, 0);
    commands.BindPipeline(pipeline_);
    commands.BindDescriptorSet(descriptor_set_);
    commands.SetRootConstants(&constants, sizeof(constants));
    commands.Dispatch((constants.region_max[0] - constants.region_min[0] + 15) / 16,
        (constants.region_max[1] - constants.region_min[1] + 15) / 16, 1);
    readback_.Record(context.backend, histogram_);
    recorded_mode_ = context.auto_exposure;
    recorded_settings_ = context.settings.exposure;
}

bool AutoExposureTask::Resolve(Measurement* measurement)
{
    uint32_t const mode = recorded_mode_;
    recorded_mode_ = 0;
    if (mode == 0)
        return false;

    uint32_t histogram[kBinCount];
    void const* data = readback_.Map();
    if (!data)
        return false;
    std::memcpy(histogram, data, sizeof(histogram));
    readback_.Unmap();

    uint32_t total = 0;
    for (uint32_t count : histogram)
        total += count;
    if (total == 0)
        return false;

    measurement->mode = mode;
    if (mode == 1)
    {
        measurement->target_ratio = SourceTargetRatio(histogram, total, recorded_settings_);
        return true;
    }
    return PercentileWindowAverage(histogram, total, recorded_settings_, &measurement->average_ev);
}

AutoExposureTask::Adaptation AutoExposureTask::Adapt(Measurement const& measurement,
    RenderSettings::Exposure const& settings, float min_exposure, float max_exposure, float current_exposure, float dt)
{
    Adaptation result;
    // Exposure compensation curve: below the dark threshold the view adapts only partly.
    float scene_ev = measurement.average_ev;
    if (scene_ev < settings.dark_ev)
        scene_ev = settings.dark_ev + (scene_ev - settings.dark_ev) * settings.dark_adaptation;

    // Map the metered average to middle grey, within the map's (env_tonemap_controller) range.
    if (settings.min_exposure > 0.0f)
        min_exposure = settings.min_exposure;
    if (settings.max_exposure > 0.0f)
        max_exposure = settings.max_exposure;
    float const middle_grey_ev = std::log2(0.18f);
    float target_ev = middle_grey_ev + settings.compensation - scene_ev;
    target_ev = (std::max)(std::log2((std::max)(min_exposure, 1e-3f)),
        (std::min)(std::log2((std::max)(max_exposure, 1e-3f)), target_ev));

    // Frame-rate independent exponential adaptation in EV, faster towards bright views. The material
    // system drifts slightly from the scale set on it, so adapt from the last result and follow
    // the host's scale only when it was reset (level load, spawn) or forced.
    if (!(adapted_exposure_ > 0.0f) || std::fabs(std::log2((std::max)(current_exposure, 1e-3f) / adapted_exposure_)) > 0.25f)
        adapted_exposure_ = (std::max)(current_exposure, 1e-3f);
    float const current_ev = std::log2(adapted_exposure_);
    float const rate = target_ev < current_ev ? settings.speed_bright : settings.speed_dark;
    float const exposure_ev = current_ev + (target_ev - current_ev) * (1.0f - std::exp(-dt * rate));
    adapted_exposure_ = std::exp2(exposure_ev);

    result.exposure = adapted_exposure_;
    result.scene_ev = scene_ev;
    result.target = std::exp2(target_ev);
    result.min_exposure = min_exposure;
    result.max_exposure = max_exposure;
    return result;
}
