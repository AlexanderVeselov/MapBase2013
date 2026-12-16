#include "cbase.h"
#include "auto_exposure_task.h"
#include "../../core/render_task_context.h"
#include "../../backend/render_backend.h"
#include "convar.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
ConVar r_rendernext_exposure_low_percent("r_rendernext_exposure_low_percent", "50", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: the darkest percentage of the metered pixels, left out of the average.",
    true, 0.0f, true, 99.0f);
ConVar r_rendernext_exposure_high_percent("r_rendernext_exposure_high_percent", "95", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: the percentile above which the brightest pixels are left out of the average.",
    true, 1.0f, true, 100.0f);
ConVar r_rendernext_exposure_center_weight("r_rendernext_exposure_center_weight", "0.5", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: center-weighted metering. 0 = the whole view counts equally, 1 = the corners do not count.",
    true, 0.0f, true, 1.0f);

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
float SourceTargetRatio(uint32_t const* histogram, uint32_t total)
{
    static ConVarRef percent_target("mat_tonemap_percent_target");
    static ConVarRef percent_bright_pixels("mat_tonemap_percent_bright_pixels");
    static ConVarRef min_avglum("mat_tonemap_min_avglum");
    float const target = percent_target.GetFloat();
    float location = FindLocationOfPercentBrightPixels(histogram, total, percent_bright_pixels.GetFloat(), target);
    if (location < 0.0f)
        location = target / 100.0f;
    location = (std::max)(0.0001f, location);
    float scalar = (target / 100.0f) / location;

    float const average_location = FindLocationOfPercentBrightPixels(histogram, total, 50.0f);
    if (average_location > 0.0f)
        scalar = (std::max)(scalar, (min_avglum.GetFloat() / 100.0f) / average_location);
    return scalar;
}

// The mean log2 luminance of the pixels between the low and high percentiles.
bool PercentileWindowAverage(uint32_t const* histogram, uint32_t total, float* average_ev)
{
    float const low_percent = r_rendernext_exposure_low_percent.GetFloat();
    float const high_percent = (std::max)(low_percent + 1.0f, r_rendernext_exposure_high_percent.GetFloat());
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
        kBinCount / (kLog2Max - kLog2Min), r_rendernext_exposure_center_weight.GetFloat()};
    if (context.auto_exposure == 1)
    {
        // The exposure center region of CHistogram_entry_t::IssueQuery.
        static ConVarRef region_x("mat_exposure_center_region_x");
        static ConVarRef region_y("mat_exposure_center_region_y");
        uint32_t const skip_x = uint32_t(width * 0.5f * (1.0f - region_x.GetFloat()));
        uint32_t const skip_y = uint32_t(height * 0.5f * (1.0f - region_y.GetFloat()));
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
        measurement->target_ratio = SourceTargetRatio(histogram, total);
        return true;
    }
    return PercentileWindowAverage(histogram, total, &measurement->average_ev);
}
