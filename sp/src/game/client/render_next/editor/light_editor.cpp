#include "cbase.h"

#ifdef SOURCE_SDK_RENDER_NEXT

#include "imgui_source_panel.h"
#include "../core/render_scene.h"
#include "../source_adapter/lighting/source_static_prop_lighting.h"
#include "c_baseplayer.h"
#include "iviewrender.h"
#include "ivrenderview.h"
#include "mathlib/vmatrix.h"
#include "view_shared.h"

#include <imgui.h>
// Source's PLANE_X, PLANE_Y and PLANE_Z macros would rename ImGuizmo's color enumerators.
#pragma push_macro("PLANE_X")
#pragma push_macro("PLANE_Y")
#pragma push_macro("PLANE_Z")
#undef PLANE_X
#undef PLANE_Y
#undef PLANE_Z
#include <ImGuizmo.h>
#pragma pop_macro("PLANE_Z")
#pragma pop_macro("PLANE_Y")
#pragma pop_macro("PLANE_X")

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>

// The loaded level's scene when RenderNext draws it, else null (render_next.cpp).
RenderScene* GetRenderNextEditableScene();

namespace
{
constexpr char kToggleCommand[] = "rendernext_light_editor";
constexpr float kPickRadius = 10.0f;
constexpr float kGamma = 2.2f;
constexpr int kSun = -2;  // selected_ for the sun, RenderScene::lights[0]
ImU32 const kOrange = IM_COL32(255, 155, 0, 255);

char const* TypeName(uint32_t type)
{
    switch (type)
    {
    case LocalSource::kPoint: return "Point";
    default: return "Spot";
    }
}

bool Aims(LocalSource const& light)
{
    return light.type == LocalSource::kSpot;
}

// ImGuizmo's matrices multiply row vectors: the transpose of Source's VMatrix.
void ToRowVectorMatrix(VMatrix const& matrix, float (&out)[16])
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
            out[row * 4 + column] = matrix.m[column][row];
}

// Linear color and brightness of a light's intensity, the color as the sRGB a color picker shows.
void SplitIntensity(Vector const& intensity, float (&color)[3], float& brightness)
{
    brightness = (std::max)({intensity.x, intensity.y, intensity.z, 0.0f});
    for (int i = 0; i < 3; ++i)
        color[i] = brightness > 0.0f ? std::pow((std::max)(intensity[i], 0.0f) / brightness, 1.0f / kGamma) : 1.0f;
}

Vector JoinIntensity(float const (&color)[3], float brightness)
{
    Vector intensity;
    for (int i = 0; i < 3; ++i)
        intensity[i] = std::pow((std::max)(color[i], 0.0f), kGamma) * brightness;
    return intensity;
}

ImU32 DisplayColor(LocalSource const& light, int alpha = 255)
{
    float color[3], brightness;
    SplitIntensity(light.intensity, color, brightness);
    return IM_COL32(int(color[0] * 255.0f), int(color[1] * 255.0f), int(color[2] * 255.0f), alpha);
}

class LightEditorPanel final : public ImGuiSourcePanel
{
public:
    LightEditorPanel() : ImGuiSourcePanel("RenderNextLightEditor") {}

    // Selects the light with this WORLDLIGHTS number on the next frame.
    void SelectLight(uint32_t id) { pending_select_ = int64_t(id); }

protected:
    char const* ToggleCommand() const override { return kToggleCommand; }

    void OnViewClick(int x, int y) override
    {
        pending_click_ = true;
        click_ = ImVec2(float(x), float(y));
    }

    void BuildFrame() override
    {
        RenderScene* scene = GetRenderNextEditableScene();
        CViewSetup const* setup = view ? view->GetPlayerViewSetup() : nullptr;
        if (!scene || !setup)
        {
            ImGui::SetNextWindowPos(ImVec2(16, 16), ImGuiCond_Always);
            ImGui::Begin("Lights", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
            ImGui::TextUnformatted("Load a map with r_rendernext 1 to edit its lights.");
            ImGui::End();
            pending_click_ = false;
            return;
        }
        if (scene != scene_ || scene->level_serial != level_serial_)
        {
            // A new level: the indices and originals belong to the old one.
            scene_ = scene;
            level_serial_ = scene->level_serial;
            selected_ = -1;
            originals_.clear();
            sun_edited_ = false;
            ambient_edited_ = false;
        }

        VMatrix world_to_view, view_to_projection, world_to_pixels;
        render->GetMatricesForView(*setup, &world_to_view, &view_to_projection, &world_to_projection_,
            &world_to_pixels);
        viewport_ = ImVec4(float(setup->x), float(setup->y), float(setup->width), float(setup->height));
        eye_ = setup->origin;
        AngleVectors(setup->angles, &eye_forward_);

        ImGuizmo::SetOrthographic(false);
        ImGuizmo::BeginFrame();
        ImGuizmo::SetDrawlist(ImGui::GetBackgroundDrawList());
        ImGuizmo::SetRect(viewport_.x, viewport_.y, viewport_.z, viewport_.w);

        if (pending_select_ >= 0)
        {
            auto const& lights = Lights(*scene);
            for (int i = 0; i < int(lights.size()); ++i)
                if (lights[i].id == uint32_t(pending_select_) && Visible(*scene, lights[i]))
                {
                    selected_ = i;
                    scroll_to_selected_ = true;
                }
            pending_select_ = -1;
        }
        HandleHotkeys();
        DrawLightMarkers(*scene);
        if (pending_click_ && !ImGuizmo::IsOver())
            Pick(*scene);
        pending_click_ = false;
        if (selected_ == kSun)
            DrawSunGizmo(*scene, world_to_view, view_to_projection);
        else
            DrawGizmo(*scene, world_to_view, view_to_projection);
        DrawWindow(*scene);
    }

private:
    std::vector<LocalSource>& Lights(RenderScene& scene) const { return scene.lightmap_atlas.local_sources; }

    // Point and spot lights of the active world. Emissive surfaces are baked completely
    // (rtlight::RuntimeRadius), so the editor leaves them out.
    bool Visible(RenderScene const& scene, LocalSource const& light) const
    {
        return light.type != LocalSource::kSurface && WorldPartition::Matches(scene.active_world, light.world);
    }

    bool Project(Vector const& point, ImVec2& out) const
    {
        VMatrix const& m = world_to_projection_;
        float const x = m[0][0] * point.x + m[0][1] * point.y + m[0][2] * point.z + m[0][3];
        float const y = m[1][0] * point.x + m[1][1] * point.y + m[1][2] * point.z + m[1][3];
        float const w = m[3][0] * point.x + m[3][1] * point.y + m[3][2] * point.z + m[3][3];
        if (w <= 0.1f)
            return false;
        out.x = viewport_.x + (x / w * 0.5f + 0.5f) * viewport_.z;
        out.y = viewport_.y + (0.5f - y / w * 0.5f) * viewport_.w;
        return true;
    }

    void Line3D(ImDrawList* draw, Vector const& a, Vector const& b, ImU32 color, float thickness = 1.0f) const
    {
        ImVec2 pa, pb;
        if (Project(a, pa) && Project(b, pb))
            draw->AddLine(pa, pb, color, thickness);
    }

    // A circle of radius around center, in the plane of axes u and v.
    void Circle3D(ImDrawList* draw, Vector const& center, Vector const& u, Vector const& v, float radius,
        ImU32 color) const
    {
        constexpr int kSegments = 32;
        Vector previous = center + u * radius;
        for (int i = 1; i <= kSegments; ++i)
        {
            float const angle = 2.0f * M_PI_F * i / kSegments;
            Vector const next = center + (u * std::cos(angle) + v * std::sin(angle)) * radius;
            Line3D(draw, previous, next, color);
            previous = next;
        }
    }

    void DrawShape(ImDrawList* draw, LocalSource const& light, bool selected) const
    {
        ImU32 const color = selected ? kOrange : DisplayColor(light, 160);
        if (light.type == LocalSource::kPoint)
        {
            if (selected)
            {
                float const radius = 16.0f;
                Circle3D(draw, light.origin, Vector(1, 0, 0), Vector(0, 1, 0), radius, color);
                Circle3D(draw, light.origin, Vector(1, 0, 0), Vector(0, 0, 1), radius, color);
                Circle3D(draw, light.origin, Vector(0, 1, 0), Vector(0, 0, 1), radius, color);
            }
            return;
        }
        Vector forward = light.direction, right, up;
        VectorNormalize(forward);
        VectorVectors(forward, right, up);
        // The spotlight's outer cone, and the inner one when selected.
        float const length = selected ? 64.0f : 32.0f;
        auto cone = [&](float cosine, ImU32 cone_color) {
            float const angle = std::acos(std::clamp(cosine, -1.0f, 1.0f));
            float const radius = length * std::tan((std::min)(angle, 1.5f));
            Vector const end = light.origin + forward * length;
            Circle3D(draw, end, right, up, radius, cone_color);
            for (Vector const& side : {right, -right, up, -up})
                Line3D(draw, light.origin, end + side * radius, cone_color);
        };
        cone(light.outer, color);
        if (selected)
            cone(light.inner, IM_COL32(255, 155, 0, 110));
    }

    void DrawLightMarkers(RenderScene& scene) const
    {
        ImDrawList* draw = ImGui::GetBackgroundDrawList();
        auto const& lights = Lights(scene);
        for (int i = 0; i < int(lights.size()); ++i)
        {
            LocalSource const& light = lights[i];
            if (!Visible(scene, light))
                continue;
            ImVec2 position;
            if (!Project(light.origin, position))
                continue;
            bool const selected = i == selected_;
            DrawShape(draw, light, selected);
            draw->AddCircleFilled(position, 5.0f, DisplayColor(light));
            draw->AddCircle(position, 5.0f, IM_COL32(0, 0, 0, 196));
            if (selected)
                draw->AddCircle(position, 9.0f, kOrange, 0, 2.0f);
            if (originals_.count(light.id))
                draw->AddCircleFilled(ImVec2(position.x + 6.0f, position.y - 6.0f), 2.5f, kOrange);
        }
    }

    void Pick(RenderScene& scene)
    {
        auto const& lights = Lights(scene);
        int best = -1;
        float best_distance = kPickRadius * kPickRadius;
        for (int i = 0; i < int(lights.size()); ++i)
        {
            ImVec2 position;
            if (!Visible(scene, lights[i]) || !Project(lights[i].origin, position))
                continue;
            float const dx = position.x - click_.x, dy = position.y - click_.y;
            float const distance = dx * dx + dy * dy;
            if (distance <= best_distance)
            {
                best_distance = distance;
                best = i;
            }
        }
        selected_ = best;
        scroll_to_selected_ = best >= 0;
    }

    void HandleHotkeys()
    {
        if (ImGui::GetIO().WantTextInput)
            return;
        if (ImGui::IsKeyPressed(ImGuiKey_W, false))
            operation_ = ImGuizmo::TRANSLATE;
        if (ImGui::IsKeyPressed(ImGuiKey_E, false))
            operation_ = ImGuizmo::ROTATE;
        if (ImGui::IsKeyPressed(ImGuiKey_Q, false))
            local_axes_ = !local_axes_;
    }

    // The sun: the light_environment's direct light. RenderNext lights the world with it per pixel
    // (with the no-sun lightmaps and the sun's shadow maps) and Source lights the models with it.
    static bool HasSun(RenderScene const& scene) { return scene.lights.Size() != 0; }

    static Vector SunDirection(RenderScene const& scene)
    {
        SceneLight const& sun = scene.lights[0];
        return Vector(sun.direction[0], sun.direction[1], sun.direction[2]);
    }

    static Vector SunIntensity(RenderScene const& scene)
    {
        SceneLight const& sun = scene.lights[0];
        return Vector(sun.radiance[0], sun.radiance[1], sun.radiance[2]);
    }

    void CommitSun(RenderScene& scene, Vector direction, Vector const& intensity)
    {
        if (VectorNormalize(direction) < 1e-4f)
            return;
        SceneLight& sun = scene.lights.Data()[0];
        if (!sun_edited_)
        {
            sun_original_ = sun;
            sun_edited_ = true;
        }
        ApplySun(scene, direction, intensity);
    }

    static void ApplySun(RenderScene& scene, Vector const& direction, Vector const& intensity)
    {
        SceneLight& sun = scene.lights.Data()[0];
        for (int i = 0; i < 3; ++i)
        {
            sun.direction[i] = direction[i];
            sun.radiance[i] = intensity[i];
        }
        scene.lights.MarkDirtyRange(0, 1);
        EditSunLight(direction, intensity);
    }

    void RevertAmbient()
    {
        if (!ambient_edited_)
            return;
        ambient_edited_ = false;
        EditSkyAmbient(ambient_original_);
    }

    void RevertSun(RenderScene& scene)
    {
        if (!sun_edited_ || !HasSun(scene))
            return;
        sun_edited_ = false;
        SceneLight const& sun = sun_original_;
        ApplySun(scene, Vector(sun.direction[0], sun.direction[1], sun.direction[2]),
            Vector(sun.radiance[0], sun.radiance[1], sun.radiance[2]));
    }

    // A rotation gizmo in front of the camera; the line shows where the sunlight goes.
    void DrawSunGizmo(RenderScene& scene, VMatrix const& world_to_view, VMatrix const& view_to_projection)
    {
        if (!HasSun(scene))
            return;
        Vector forward = SunDirection(scene), right, up;
        VectorNormalize(forward);
        VectorVectors(forward, right, up);
        Vector const left = -right;
        Vector const center = eye_ + eye_forward_ * 96.0f;
        Line3D(ImGui::GetBackgroundDrawList(), center, center + forward * 24.0f, kOrange, 2.0f);
        float model[16] = {
            forward.x, forward.y, forward.z, 0.0f,
            left.x, left.y, left.z, 0.0f,
            up.x, up.y, up.z, 0.0f,
            center.x, center.y, center.z, 1.0f};
        float view_matrix[16], projection[16];
        ToRowVectorMatrix(world_to_view, view_matrix);
        ToRowVectorMatrix(view_to_projection, projection);
        float const snap[3] = {snap_angle_, snap_angle_, snap_angle_};
        if (ImGuizmo::Manipulate(view_matrix, projection, ImGuizmo::ROTATE,
                local_axes_ ? ImGuizmo::LOCAL : ImGuizmo::WORLD, model, nullptr, snap_ ? snap : nullptr))
            CommitSun(scene, Vector(model[0], model[1], model[2]), SunIntensity(scene));
    }

    void DrawSunInspector(RenderScene& scene)
    {
        ImGui::SeparatorText("Sun");
        ImGui::TextUnformatted("light_environment");
        ImGui::Checkbox("Local (Q)", &local_axes_);
        ImGui::SameLine();
        ImGui::Checkbox("Snap", &snap_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("degrees", &snap_angle_, 0.5f, 1.0f, 90.0f, "%.0f");

        Vector direction = SunDirection(scene), intensity = SunIntensity(scene);
        bool changed = false;
        QAngle angles;
        VectorAngles(direction, angles);
        float pitch_yaw[2] = {angles.x, angles.y};
        if (ImGui::DragFloat2("Pitch, yaw", pitch_yaw, 0.5f, 0.0f, 0.0f, "%.1f"))
        {
            AngleVectors(QAngle(pitch_yaw[0], pitch_yaw[1], 0.0f), &direction);
            changed = true;
        }
        float color[3], brightness;
        SplitIntensity(intensity, color, brightness);
        bool color_changed = ImGui::ColorEdit3("Color", color, ImGuiColorEditFlags_NoAlpha);
        color_changed |= ImGui::DragFloat("Brightness", &brightness, (std::max)(brightness * 0.01f, 0.01f), 0.0f,
            1e7f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        if (color_changed)
        {
            intensity = JoinIntensity(color, brightness);
            changed = true;
        }
        if (ImGui::Button("Sun where the view looks"))
        {
            direction = -eye_forward_;
            changed = true;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!sun_edited_ && !ambient_edited_);
        bool const revert = ImGui::Button("Revert");
        ImGui::EndDisabled();
        if (revert)
        {
            RevertSun(scene);
            RevertAmbient();
        }
        else if (changed)
            CommitSun(scene, direction, intensity);

        // The light_environment's _ambient: the sky's light from every direction.
        Vector ambient;
        if (GetSkyAmbient(ambient))
        {
            ImGui::SeparatorText("Ambient");
            float ambient_color[3], ambient_brightness;
            SplitIntensity(ambient, ambient_color, ambient_brightness);
            bool ambient_changed = ImGui::ColorEdit3("Ambient color", ambient_color, ImGuiColorEditFlags_NoAlpha);
            ambient_changed |= ImGui::DragFloat("Ambient brightness", &ambient_brightness,
                (std::max)(ambient_brightness * 0.01f, 0.001f), 0.0f, 1e7f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            if (ambient_changed && !revert)
            {
                if (!ambient_edited_)
                {
                    ambient_original_ = ambient;
                    ambient_edited_ = true;
                }
                EditSkyAmbient(JoinIntensity(ambient_color, ambient_brightness));
            }
        }
    }

    void DrawGizmo(RenderScene& scene, VMatrix const& world_to_view, VMatrix const& view_to_projection)
    {
        auto& lights = Lights(scene);
        if (selected_ < 0 || selected_ >= int(lights.size()) || !Visible(scene, lights[selected_]))
            return;
        LocalSource& light = lights[selected_];
        ImGuizmo::OPERATION const operation = Aims(light) ? operation_ : ImGuizmo::TRANSLATE;

        Vector forward = light.direction, right, up;
        if (forward.LengthSqr() < 1e-6f)
            forward = Vector(1, 0, 0);
        VectorNormalize(forward);
        VectorVectors(forward, right, up);
        Vector const left = -right;
        float model[16] = {
            forward.x, forward.y, forward.z, 0.0f,
            left.x, left.y, left.z, 0.0f,
            up.x, up.y, up.z, 0.0f,
            light.origin.x, light.origin.y, light.origin.z, 1.0f};
        float view_matrix[16], projection[16];
        ToRowVectorMatrix(world_to_view, view_matrix);
        ToRowVectorMatrix(view_to_projection, projection);
        float const step = operation == ImGuizmo::ROTATE ? snap_angle_ : snap_distance_;
        float const snap[3] = {step, step, step};
        bool const local = local_axes_ && Aims(light);
        if (!ImGuizmo::Manipulate(view_matrix, projection, operation, local ? ImGuizmo::LOCAL : ImGuizmo::WORLD,
                model, nullptr, snap_ ? snap : nullptr))
            return;
        LocalSource edited = light;
        edited.origin = Vector(model[12], model[13], model[14]);
        if (Aims(light))
        {
            Vector direction(model[0], model[1], model[2]);
            if (VectorNormalize(direction) > 1e-4f)
                edited.direction = direction;
        }
        Commit(scene, selected_, edited);
    }

    // Applies an edited copy of light index to the scene and to the per-pixel lights' bindings.
    void Commit(RenderScene& scene, int index, LocalSource const& edited)
    {
        LocalSource& light = Lights(scene)[index];
        if (!originals_.count(light.id))
            originals_.emplace(light.id, light);
        Vector const previous = light.origin;
        light = edited;
        Refresh(scene, light, previous);
    }

    static void Refresh(RenderScene& scene, LocalSource& light, Vector const& previous_origin)
    {
        // Selection importance, as bsp_loader.cpp derives it: the intensity 128 units away.
        float const peak = (std::max)({light.intensity.x, light.intensity.y, light.intensity.z});
        light.peak = peak / (std::max)(1.0f, light.attenuation.x + 128.0f * light.attenuation.y
            + 16384.0f * light.attenuation.z);
        // Models find the light by the position of their Source light (AppendLightingBlock).
        if (previous_origin != light.origin)
        {
            int const type = int(light.type);
            scene.local_ids.erase(std::make_tuple(previous_origin.x, previous_origin.y, previous_origin.z, type));
            scene.local_ids[std::make_tuple(light.origin.x, light.origin.y, light.origin.z, type)] = light.id;
        }
        EditWorldLight(light.id, light.origin, light.direction, light.intensity, light.attenuation, light.inner,
            light.outer, light.exponent);
        // The shadow maps task renders its depth cube again and rebuilds its grid cells, also
        // when the per-pixel lights are turned on later or the lightmaps are reloaded.
        auto queue = [&](std::vector<uint32_t>& ids)
        {
            if (std::find(ids.begin(), ids.end(), light.id) == ids.end())
                ids.push_back(light.id);
        };
        queue(scene.edited_lights);
        queue(scene.edited_light_ids);
        if (light.id >= scene.local_bindings.Size())
            return;
        LocalShadowBinding& binding = scene.local_bindings.Data()[light.id];
        binding.origin = light.origin;
        binding.intensity = light.intensity;
        binding.direction = light.direction;
        binding.inner = light.inner;
        binding.attenuation = light.attenuation;
        binding.outer = light.outer;
        binding.exponent = light.exponent;
        scene.local_bindings.MarkDirtyRange(light.id, 1);
    }

    void Revert(RenderScene& scene, int index)
    {
        LocalSource& light = Lights(scene)[index];
        auto original = originals_.find(light.id);
        if (original == originals_.end())
            return;
        Vector const previous = light.origin;
        light = original->second;
        originals_.erase(original);
        Refresh(scene, light, previous);
    }

    void DrawWindow(RenderScene& scene)
    {
        auto& lights = Lights(scene);
        ImGui::SetNextWindowPos(ImVec2(16, 16), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(380, 0), ImGuiCond_FirstUseEver);
        bool open = true;
        ImGui::Begin("RenderNext Lights", &open, ImGuiWindowFlags_AlwaysAutoResize);

        static ConVarRef shadows("r_dynamic_shadows");
        static ConVarRef local_shadows("r_dynamic_shadows_local");
        // Static shadows are the baked ones; the dynamic sun and local shadows draw over them.
        ImGui::TextUnformatted("Shadows");
        int mode = shadows.GetInt();
        for (auto const& [label, value] : {std::pair<char const*, int>{"Static", 0}, {"Dynamic", 1},
                 {"Ray traced", 2}})
        {
            ImGui::SameLine();
            if (ImGui::RadioButton(label, mode == value))
                shadows.SetValue(value);
        }
        bool local = local_shadows.GetBool();
        ImGui::BeginDisabled(mode == 0);
        if (ImGui::Checkbox("Per-pixel local lights", &local))
            local_shadows.SetValue(local ? 1 : 0);
        ImGui::EndDisabled();
        ImGui::Separator();
        if (!shadows.GetBool() || !local_shadows.GetBool() || scene.local_bindings.Size() <= 1)
        {
            ImGui::TextWrapped("Per-pixel local lights are off (r_dynamic_shadows, r_dynamic_shadows_local): "
                "edits show after the lightmaps are baked again.");
        }
        if (HasSun(scene) && scene.shadowmap_textures.empty())
        {
            ImGui::TextWrapped("The sun's shadow maps are off (r_dynamic_shadows): the world keeps the baked sun.");
        }

        int visible = HasSun(scene) ? 1 : 0;
        for (auto const& light : lights)
            visible += Visible(scene, light);
        ImGui::Text("%d lights, %d edited", visible, int(originals_.size()) + (sun_edited_ || ambient_edited_ ? 1 : 0));
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##filter", "Filter by number or type", filter_, sizeof(filter_));

        if (ImGui::BeginChild("##lights", ImVec2(0, 180), ImGuiChildFlags_Borders))
        {
            char const* sun_label = sun_edited_ || ambient_edited_ ? "Sun  (edited)##sun" : "Sun##sun";
            if (HasSun(scene) && (!filter_[0] || Q_stristr(sun_label, filter_)))
            {
                bool const selected = selected_ == kSun;
                if (selected)
                    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
                if (ImGui::Selectable(sun_label, selected))
                    selected_ = kSun;
                if (selected)
                    ImGui::PopStyleColor();
            }
            for (int i = 0; i < int(lights.size()); ++i)
            {
                LocalSource const& light = lights[i];
                if (!Visible(scene, light))
                    continue;
                char label[96];
                Q_snprintf(label, sizeof(label), "#%u  %s%s##%d", light.id, TypeName(light.type),
                    originals_.count(light.id) ? "  (edited)" : "", i);
                if (filter_[0] && !Q_stristr(label, filter_))
                    continue;
                bool const selected = i == selected_;
                // VGUI lists draw the selected row in black on orange.
                if (selected)
                    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
                if (ImGui::Selectable(label, selected))
                    selected_ = i;
                if (selected)
                {
                    ImGui::PopStyleColor();
                    if (scroll_to_selected_)
                        ImGui::SetScrollHereY();
                }
            }
            scroll_to_selected_ = false;
        }
        ImGui::EndChild();

        if (selected_ == kSun && HasSun(scene))
            DrawSunInspector(scene);
        else if (selected_ >= 0 && selected_ < int(lights.size()))
            DrawInspector(scene, selected_);
        else
            ImGui::TextWrapped("Click a light or pick one from the list.");

        ImGui::Separator();
        ImGui::BeginDisabled(originals_.empty() && !sun_edited_ && !ambient_edited_);
        if (ImGui::Button("Revert all"))
        {
            for (int i = 0; i < int(lights.size()); ++i)
                Revert(scene, i);
            RevertSun(scene);
            RevertAmbient();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();

        // bakemap: vrad_rt bakes the map again, with the edited lights (GetEditedWorldLights), and the
        // lightmaps are reloaded.
        ImGui::SeparatorText("Lightmaps");
        static ConVarRef bake_rays("r_dynamic_shadows_bake_rays");
        if (bake_paths_ <= 0)
            bake_paths_ = bake_rays.IsValid() ? bake_rays.GetInt() : 64;
        ImGui::SetNextItemWidth(70);
        ImGui::DragInt("paths per sample", &bake_paths_, 1.0f, 1, 1024, "%d", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SameLine();
        if (ImGui::Button("Bake lightmaps"))
        {
            char command[32];
            Q_snprintf(command, sizeof(command), "bakemap %d\n", bake_paths_);
            engine->ClientCmd_Unrestricted(command);
        }
        ImGui::End();
        if (!open)
            Close();
    }

    void DrawInspector(RenderScene& scene, int index)
    {
        LocalSource light = Lights(scene)[index];
        bool changed = false;
        ImGui::SeparatorText("Light");
        ImGui::Text("#%u  %s light", light.id, TypeName(light.type));

        ImGui::TextUnformatted("Gizmo");
        ImGui::SameLine();
        if (ImGui::RadioButton("Move (W)", operation_ == ImGuizmo::TRANSLATE))
            operation_ = ImGuizmo::TRANSLATE;
        ImGui::BeginDisabled(!Aims(light));
        ImGui::SameLine();
        if (ImGui::RadioButton("Rotate (E)", operation_ == ImGuizmo::ROTATE))
            operation_ = ImGuizmo::ROTATE;
        ImGui::SameLine();
        ImGui::Checkbox("Local (Q)", &local_axes_);
        ImGui::EndDisabled();
        ImGui::Checkbox("Snap", &snap_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("units", &snap_distance_, 0.5f, 1.0f, 256.0f, "%.0f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("degrees", &snap_angle_, 0.5f, 1.0f, 90.0f, "%.0f");

        changed |= ImGui::DragFloat3("Position", &light.origin.x, 1.0f, 0.0f, 0.0f, "%.1f");
        if (Aims(light))
        {
            QAngle angles;
            VectorAngles(light.direction, angles);
            float pitch_yaw[2] = {angles.x, angles.y};
            if (ImGui::DragFloat2("Pitch, yaw", pitch_yaw, 0.5f, 0.0f, 0.0f, "%.1f"))
            {
                AngleVectors(QAngle(pitch_yaw[0], pitch_yaw[1], 0.0f), &light.direction);
                changed = true;
            }
        }

        float color[3], brightness;
        SplitIntensity(light.intensity, color, brightness);
        bool color_changed = ImGui::ColorEdit3("Color", color, ImGuiColorEditFlags_NoAlpha);
        color_changed |= ImGui::DragFloat("Brightness", &brightness, (std::max)(brightness * 0.01f, 0.01f), 0.0f,
            1e7f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        if (color_changed)
        {
            light.intensity = JoinIntensity(color, brightness);
            changed = true;
        }

        changed |= ImGui::DragFloat3("Attenuation", &light.attenuation.x, 0.0001f, 0.0f, 1e6f, "%.5f",
            ImGuiSliderFlags_AlwaysClamp);
        if (light.type == LocalSource::kSpot)
        {
            // stopdot and stopdot2: the cosines of the inner and outer half angles.
            float inner = RAD2DEG(std::acos(std::clamp(light.inner, -1.0f, 1.0f)));
            float outer = RAD2DEG(std::acos(std::clamp(light.outer, -1.0f, 1.0f)));
            bool cone = ImGui::DragFloat("Inner angle", &inner, 0.25f, 0.0f, 90.0f, "%.1f",
                ImGuiSliderFlags_AlwaysClamp);
            cone |= ImGui::DragFloat("Outer angle", &outer, 0.25f, 0.0f, 90.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            if (cone)
            {
                inner = (std::min)(inner, outer);
                light.inner = std::cos(DEG2RAD(inner));
                light.outer = std::cos(DEG2RAD(outer));
                changed = true;
            }
            changed |= ImGui::DragFloat("Exponent", &light.exponent, 0.05f, 0.0f, 64.0f, "%.2f",
                ImGuiSliderFlags_AlwaysClamp);
        }

        if (ImGui::Button("Place at crosshair"))
        {
            trace_t trace;
            UTIL_TraceLine(eye_, eye_ + eye_forward_ * MAX_TRACE_LENGTH, MASK_SOLID, C_BasePlayer::GetLocalPlayer(),
                COLLISION_GROUP_NONE, &trace);
            if (trace.fraction < 1.0f)
            {
                light.origin = trace.endpos + trace.plane.normal * 16.0f;
                changed = true;
            }
        }
        if (Aims(light))
        {
            ImGui::SameLine();
            if (ImGui::Button("Aim along view"))
            {
                light.direction = eye_forward_;
                changed = true;
            }
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!originals_.count(light.id));
        if (ImGui::Button("Revert"))
        {
            Revert(scene, index);
            changed = false;
        }
        ImGui::EndDisabled();

        if (changed)
            Commit(scene, index, light);
    }

    RenderScene* scene_ = nullptr;
    uint32_t level_serial_ = 0;  // RenderScene::level_serial
    int selected_ = -1;
    bool scroll_to_selected_ = false;
    bool pending_click_ = false;
    int64_t pending_select_ = -1;
    ImVec2 click_;
    std::unordered_map<uint32_t, LocalSource> originals_;
    bool sun_edited_ = false;
    bool ambient_edited_ = false;
    Vector ambient_original_;
    int bake_paths_ = 0;  // bakemap's paths per sample
    SceneLight sun_original_;
    char filter_[64] = {};

    ImGuizmo::OPERATION operation_ = ImGuizmo::TRANSLATE;
    bool local_axes_ = false;
    bool snap_ = false;
    float snap_distance_ = 8.0f;
    float snap_angle_ = 15.0f;

    VMatrix world_to_projection_;
    ImVec4 viewport_;
    Vector eye_, eye_forward_;
};

vgui::DHANDLE<LightEditorPanel> g_light_editor;
}

static LightEditorPanel* LightEditor()
{
    if (!g_light_editor.Get())
        g_light_editor = new LightEditorPanel();
    return g_light_editor.Get();
}

CON_COMMAND_F(rendernext_light_editor, "Open or close the RenderNext light editor.", FCVAR_CLIENTDLL)
{
    LightEditorPanel* editor = LightEditor();
    if (editor->IsOpen())
        editor->Close();
    else
        editor->Open();
}

CON_COMMAND_F(rendernext_light_editor_select, "rendernext_light_editor_select <number>: open the RenderNext light "
    "editor with the light of this WORLDLIGHTS number selected.", FCVAR_CLIENTDLL)
{
    if (args.ArgC() != 2)
    {
        Msg("Usage: rendernext_light_editor_select <light number>\n");
        return;
    }
    LightEditorPanel* editor = LightEditor();
    editor->SelectLight(uint32_t(atoi(args[1])));
    if (!editor->IsOpen())
        editor->Open();
}

#endif
