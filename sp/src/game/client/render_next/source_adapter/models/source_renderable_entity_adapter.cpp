#include "cbase.h"
#include "source_renderable_entity_adapter.h"
#include "model_types.h"
#include "../source_scene_cache.h"
#include "../materials/source_texture_manager.h"

#include "c_baseanimating.h"
#include "c_baseflex.h"
#include "c_baseviewmodel.h"
#include "cliententitylist.h"
#include "clientleafsystem.h"
#include "engine/ICollideable.h"
#include "engine/istaticpropmgr.h"
#include "gamebspfile.h"
#include "engine/ivmodelinfo.h"
#include "icliententity.h"
#include "model_types.h"
#include "../source_scene_utils.h"
#include "source_model_manager.h"
#include "../lighting/source_static_prop_lighting.h"
#include "dlight.h"
#include "iefx.h"

#include <cstring>

#include <cstdlib>
#include <unordered_map>
#include <vector>

namespace
{
ConVar r_dynamic_shadows_grates("r_dynamic_shadows_grates", "1", FCVAR_ARCHIVE,
    "Cast dynamic sun shadows from alpha-tested fences and grates marked Disable Shadows in the BSP.");

ReflectionProbe& NearestProbe(std::vector<ReflectionProbe>& probes, Vector const& origin)
{
    ReflectionProbe* nearest = &probes.front();
    float best_distance = nearest->origin.DistToSqr(origin);
    for (auto& probe : probes)
    {
        float distance = probe.origin.DistToSqr(origin);
        if (distance < best_distance)
        {
            nearest = &probe;
            best_distance = distance;
        }
    }
    return *nearest;
}

// The Eyes shader constants of every eyeball, in bodypart, model and eyeball order, as rows
// $eyeorigin, $eyeup, $irisu and $irisv. They match what studiorender writes into the eye
// materials: the eye looks at the view target, turned by twice zoffset to the side, and the
// iris is projected along that axis with iris_scale texels per unit. $eyeup stays in bone space.
// Returns the slot of the first eyeball, or kNoEyeball for a model without eyes.
uint32_t AppendEyeballs(studiohdr_t* studio_hdr, matrix3x4_t const* bone_to_world, uint32_t bone_count,
    Vector const* view_target, RenderScene& scene, float* flex_weights, float* flex_delayed_weights, int flex_count)
{
    uint32_t first = RenderInstance::kNoEyeball;
    for (int body_part_index = 0; body_part_index < studio_hdr->numbodyparts; ++body_part_index)
    {
        mstudiobodyparts_t* body_part = studio_hdr->pBodypart(body_part_index);
        for (int model_index = 0; model_index < body_part->nummodels; ++model_index)
        {
            mstudiomodel_t* model = body_part->pModel(model_index);
            for (int eyeball_index = 0; eyeball_index < model->numeyeballs; ++eyeball_index)
            {
                mstudioeyeball_t const* eyeball = model->pEyeball(eyeball_index);
                matrix3x4_t const& bone = bone_to_world[uint32_t(eyeball->bone) < bone_count ? eyeball->bone : 0];
                Vector origin, up, forward;
                VectorTransform(eyeball->org, bone, origin);
                VectorRotate(eyeball->up, bone, up);
                Vector const head_up = up;
                if (view_target)
                    forward = *view_target - origin;
                else
                    VectorRotate(eyeball->forward, bone, forward);
                VectorNormalize(forward);
                Vector right = CrossProduct(forward, up);
                VectorNormalize(right);
                forward += right * (2.0f * eyeball->zoffset);
                VectorNormalize(forward);
                right = CrossProduct(forward, up);
                VectorNormalize(right);
                up = CrossProduct(right, forward);
                VectorNormalize(up);
                // Eyelid FACS: the lid targets are heights on the eyeball. Their angles around the
                // eyeball center are blended by the lowered, neutral and raised flex rule weights,
                // the lid turns with the eye's pitch, and the lid flexdesc takes the resulting
                // height, which drives the lid flexes. Matches the weights studiorender leaves.
                float const radius = eyeball->radius;
                float const pitch = asinf(clamp(DotProduct(forward, head_up), -1.0f, 1.0f));
                auto lid = [&](int const (&desc)[3], float const (&target)[3], int lid_desc)
                {
                    if (eyeball->m_bNonFACS || lid_desc < 0 || lid_desc >= flex_count || radius <= 0.0f)
                        return;
                    for (float* weights : {flex_weights, flex_delayed_weights})
                    {
                        float angle = 0.0f;
                        for (int k = 0; k < 3; ++k)
                            if (desc[k] >= 0 && desc[k] < flex_count)
                                angle += weights[desc[k]] * asinf(clamp(target[k] / radius, -1.0f, 1.0f));
                        weights[lid_desc] = radius * sinf(angle + pitch);
                    }
                };
                if (flex_weights && flex_delayed_weights)
                {
                    lid(eyeball->upperflexdesc, eyeball->uppertarget, eyeball->upperlidflexdesc);
                    lid(eyeball->lowerflexdesc, eyeball->lowertarget, eyeball->lowerlidflexdesc);
                }
                Vector const iris_u = right * -eyeball->iris_scale;
                Vector const iris_v = up * -eyeball->iris_scale;

                SceneBoneMatrix constants = {};
                float const rows[4][4] = {
                    {origin.x, origin.y, origin.z, 0.0f},
                    {eyeball->up.x, eyeball->up.y, eyeball->up.z, 0.0f},
                    {iris_u.x, iris_u.y, iris_u.z, 0.5f - DotProduct(origin, iris_u)},
                    {iris_v.x, iris_v.y, iris_v.z, 0.5f - DotProduct(origin, iris_v)}};
                std::memcpy(constants.m, rows, sizeof(rows));
                uint32_t const slot = scene.bones.Append(constants).offset;
                if (first == RenderInstance::kNoEyeball)
                    first = slot;
            }
        }
    }
    return first;
}

bool TryParseBrushSubmodelIndex(char const* model_name, int& out_submodel_index)
{
    if (!model_name || model_name[0] != '*')
    {
        return false;
    }

    char* parse_end = nullptr;
    long parsed_value = std::strtol(model_name + 1, &parse_end, 10);
    if (parse_end == model_name + 1 || !parse_end || *parse_end != '\0' || parsed_value <= 0)
    {
        return false;
    }

    out_submodel_index = static_cast<int>(parsed_value);
    return true;
}
}

void SourceRenderableEntityAdapter::UpdateRenderableEntities(RenderScene& scene, CClientRenderablesList const* renderables,
    bool view_models, SourceSceneBuildCache& build_cache,
    SourceModelManager& model_manager, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager)
{
    drawn_entities_.clear();
    model_manager.BeginFrameVertices(scene);
    if (scene.track_motion)
        scene.motion_history.BeginFrame();
    scene.prev_transforms.Truncate(build_cache.static_transform_count);
    scene.prev_bones.Clear();
    scene.transforms.Truncate(build_cache.static_transform_count);
    scene.bones.Clear();
    scene.ambient_cubes.Truncate(build_cache.static_lighting_count);
    scene.instances.Truncate(scene.static_instance_count);
    if (scene.partition.Count())
        scene.instance_worlds.resize(scene.static_instance_count);
    scene.static_casters.resize(scene.static_instance_count);

    auto bind_reflections = [&](uint32_t first_instance, Vector const& lighting_origin)
    {
        if (scene.reflection_probes.empty())
            return;
        ReflectionProbe* probe = nullptr;
        for (uint32_t i = first_instance; i < scene.instances.Size(); ++i)
        {
            RenderInstance& instance = scene.instances.Data()[i];
            if (!(scene.materials[instance.material_index].flags & Material::kLocalCubemap))
                continue;
            if (!probe)
            {
                probe = &NearestProbe(scene.reflection_probes, lighting_origin);
                if (probe->texture_id == UINT32_MAX)
                {
                    probe->texture_id = texture_manager.LoadTexture(device, cmd_buffer, image_layouts,
                        probe->texture_name.c_str(), SourceTextureManager::Usage::kCubemap);
                }
            }
            instance.local_cubemap = probe->texture_id;
        }
    };

    if (!build_cache.pending_props.empty() && staticpropmgr && modelinfo)
    {
        auto const& props = build_cache.pending_props;
        build_cache.props.reserve(props.size());
        for (auto const& prop : props)
        {
            ICollideable* collideable = staticpropmgr->GetStaticPropByIndex(prop.index);
            IClientUnknown* unknown = collideable ? collideable->GetIClientUnknown() : nullptr;
            IClientRenderable* renderable = unknown ? unknown->GetClientRenderable() : nullptr;
            if (!renderable || !renderable->GetModel())
                continue;
            matrix3x4_t transform;
            AngleMatrix(prop.angles, prop.origin, transform);
            Vector lighting_origin = prop.lighting_origin;
            if (!(prop.flags & STATIC_PROP_USE_LIGHTING_ORIGIN))
                modelinfo->GetIlluminationPoint(renderable->GetModel(), renderable, prop.origin, prop.angles, &lighting_origin);

            uint32_t first = scene.instances.Size();
            if (!model_manager.LoadModel(prop.model_name.c_str(), prop.skin, 0, transform, &lighting_origin, scene,
                    RenderInstance::kInvalidBoneOffset, 0, device, cmd_buffer, image_layouts, texture_manager, material_manager,
                    nullptr, &prop))
                continue;
            scene.SetInstanceWorld(first, prop.world);
            bind_reflections(first, lighting_origin);
            // Legacy maps often disable shadows for the whole fence. Include the
            // opaque frame along with the mesh when the selected skin has a grate.
            bool const no_shadow = (prop.flags & STATIC_PROP_NO_SHADOW) != 0;
            bool grate = false;
            for (uint32_t i = first; i < scene.instances.Size(); ++i)
            {
                RenderInstance& instance = scene.instances.Data()[i];
                instance.is_visible = no_shadow ? RenderInstance::kHidden : RenderInstance::kShadowOnly;
                if (no_shadow && (scene.materials[instance.material_index].flags & Material::kGrate))
                    grate = true;
            }
            bool ambient_lit = first < scene.instances.Size()
                && scene.instances[first].ambient_cube_offset != RenderInstance::kInvalidAmbientCubeOffset;
            Vector bounds_min, bounds_max;
            collideable->WorldSpaceSurroundingBounds(&bounds_min, &bounds_max);
            // Cull by the rendered vertices. A prop's collision hull can be
            // much smaller than its mesh, especially for fences and foliage.
            scene.static_casters.resize(scene.instances.Size());
            for (uint32_t i = first; i < scene.instances.Size(); ++i)
            {
                RenderInstance const& instance = scene.instances[i];
                Vector lo(FLT_MAX,FLT_MAX,FLT_MAX), hi(-FLT_MAX,-FLT_MAX,-FLT_MAX);
                for (uint32_t j = 0; j < instance.index_count; ++j)
                {
                    uint32_t v = instance.vertex_offset + scene.indices[instance.index_offset+j];
                    Vector p;
                    VectorTransform(scene.vertices[v].pos,transform,p);
                    lo = lo.Min(p);
                    hi = hi.Max(p);
                }
                if (instance.index_count)
                    scene.static_casters[i] = {(hi+lo)*.5f,(hi-lo)*.5f};
            }
            studiohdr_t const* studio_hdr = modelinfo->GetStudiomodel(renderable->GetModel());
            bool const ambient_boost = studio_hdr && (studio_hdr->flags & STUDIOHDR_FLAGS_AMBIENT_BOOST);
            build_cache.props[renderable] = {first, scene.instances.Size(), lighting_origin, bounds_min, bounds_max,
                ambient_lit, ambient_boost, no_shadow, grate};
            if (grate)
                build_cache.grates.push_back(&build_cache.props[renderable]);
        }
        scene.prev_transforms.Append(scene.transforms.Data() + build_cache.static_transform_count,
            scene.transforms.Data() + scene.transforms.Size());
        build_cache.static_transform_count = scene.transforms.Size();
        for (uint32_t i = scene.world_instance_count; i < scene.instances.Size(); ++i)
            build_cache.baked_color_offsets.push_back(scene.instances[i].static_color_offset);
        scene.static_instance_count = scene.instances.Size();
        scene.static_order_count = UINT32_MAX;
        DevMsg("RenderNext: %u/%u static props, %u VHV, %u vertex colors.\n",
            unsigned(build_cache.props.size()), unsigned(props.size()), scene.vhv_count, scene.static_colors.Size());
        build_cache.pending_props.clear();
    }

    using PropRange = SourceSceneBuildCache::PropRange;
    ++build_cache.frame;
    bool const shadows = scene.local_atlas || !scene.shadowmap_textures.empty();
    bool const grate_shadows = shadows && r_dynamic_shadows_grates.GetBool();
    auto update_prop = [&](PropRange const& range, bool visible, float opacity)
    {
        bool const caster = !range.no_shadow || (range.grate && grate_shadows);
        uint32_t const visibility = visible
            ? (caster ? RenderInstance::kVisible : RenderInstance::kColorOnly)
            : (caster ? RenderInstance::kShadowOnly : RenderInstance::kHidden);
        bool const use_cache = visible && (range.ambient_lit || shadows);
        uint32_t const cube = use_cache ? range.lighting_offset
            : (range.ambient_lit ? 0u : RenderInstance::kInvalidAmbientCubeOffset);
        for (uint32_t i = range.first; i < range.end; ++i)
        {
            auto& instance = scene.instances.Data()[i];
            uint32_t const baked = use_cache ? UINT32_MAX : build_cache.baked_color_offsets[i - scene.world_instance_count];
            if (instance.is_visible == visibility && instance.color[3] == opacity
                && instance.ambient_cube_offset == cube && instance.static_color_offset == baked)
                continue;
            instance.is_visible = visibility;
            instance.color[3] = opacity;
            instance.ambient_cube_offset = cube;
            instance.static_color_offset = baked;
            scene.instances.MarkPatch(i);
        }
    };

    // Follow Source's visibility list, including static props moved into the translucent
    // group by distance fading. Never suppress the native draw for an unhandled prop.
    if (renderables && !build_cache.props.empty())
    {
        // Static prop lighting only changes with light styles, dynamic lights, the shadow map
        // mode or the light editor; rebuild it (engine samples plus traces) only then.
        uint64_t lighting_signature = 14695981039346656037ull;
        auto hash = [&](uint32_t value) { lighting_signature = (lighting_signature ^ value) * 1099511628211ull; };
        for (int style : build_cache.prop_light_styles)
        {
            float value = engine->LightStyleValue(style);
            uint32_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            hash(bits);
        }
        hash(scene.shadowmap_textures.empty() ? 0u : 1u);
        hash(scene.local_atlas ? 1u : 0u);
        hash(WorldLightEdits());  // the light editor
        dlight_t* active_dlights[MAX_DLIGHTS];
        bool const dynamic_lights = effects && effects->CL_GetActiveDLights(active_dlights) != 0;

        // Static lighting blocks have variable length. Repack lazily on a light change,
        // keeping all offsets stable as props enter and leave the view in between.
        if (dynamic_lights || build_cache.lighting_signature != lighting_signature || !build_cache.lighting_generation)
        {
            scene.ambient_cubes.Clear();
            ++build_cache.lighting_generation;
            build_cache.lighting_signature = dynamic_lights ? 0 : lighting_signature;
        }

        static ConVarRef draw_props("r_drawstaticprops", true);
        bool draw = !draw_props.IsValid() || draw_props.GetBool();
        auto submit_group = [&](int group)
        {
            for (int n = 0; n < renderables->m_RenderGroupCounts[group]; ++n)
            {
                auto* renderable = renderables->m_RenderGroups[group][n].m_pRenderable;
                auto it = build_cache.props.find(renderable);
                if (it == build_cache.props.end())
                    continue;
                float opacity = renderable->GetFxBlend() / 255.0f;
                PropRange& range = it->second;
                if (!range.last_seen)
                    build_cache.active_props.push_back(&range);
                range.last_seen = build_cache.frame;
                bool const visible = draw && opacity > 0.0f;
                if (visible && (range.ambient_lit || shadows)
                    && range.lighting_generation != build_cache.lighting_generation)
                {
                    if (!range.base_lighting.valid || range.base_lighting.edits != WorldLightEdits())
                        ComputeStaticPropBaseLighting(range.lighting_origin, range.bounds_min, range.bounds_max,
                            range.base_lighting);
                    range.lighting_offset = scene.ambient_cubes.Size();
                    if (range.base_lighting.valid)
                        AppendStaticPropLighting(range.lighting_origin, range.base_lighting, range.ambient_boost,
                            dynamic_lights, scene);
                    else
                        AppendAmbientCube(range.lighting_origin, range.ambient_boost, scene);
                    range.lighting_generation = build_cache.lighting_generation;
                }
                update_prop(range, visible, opacity);
            }
        };
        for (int group = RENDER_GROUP_OPAQUE_STATIC_HUGE; group <= RENDER_GROUP_OPAQUE_STATIC; group += 2)
            submit_group(group);
        submit_group(RENDER_GROUP_TRANSLUCENT_ENTITY);
    }

    build_cache.static_lighting_count = scene.ambient_cubes.Size();

    // Restore only props that disappeared from the Source list. Off-screen grates
    // also need a refresh when their shadow policy changes.
    auto& active = build_cache.active_props;
    for (size_t i = 0; i < active.size();)
    {
        PropRange& range = *active[i];
        if (range.last_seen == build_cache.frame)
        {
            ++i;
            continue;
        }
        update_prop(range, false, 1.f);
        range.last_seen = 0;
        active[i] = active.back();
        active.pop_back();
    }
    if (grate_shadows != build_cache.grate_shadows && !build_cache.grates.empty())
    {
        for (auto* range : build_cache.grates)
            if (!range->last_seen)
                update_prop(*range, false, 1.f);
        build_cache.grate_shadows = grate_shadows;
    }

    // Without a list the view draws the world alone (the water reflection without entities).
    if (!renderables || !cl_entitylist || !modelinfo)
    {
        return;
    }

    std::unordered_map<int, std::vector<BrushModelSourceRange const*>> brush_range_lookup;
    brush_range_lookup.reserve(build_cache.brush_model_ranges.size());
    for (BrushModelSourceRange const& brush_range : build_cache.brush_model_ranges)
    {
        brush_range_lookup[brush_range.submodel_index].push_back(&brush_range);
    }

    int highest_entity_index = cl_entitylist->GetHighestEntityIndex();
    if (highest_entity_index < 0)
    {
        return;
    }

    // LightcacheGetDynamic takes a cache cell's lighting origin from the first model drawn in it.
    // Claim the cells in CRendering3dView::DrawOpaqueRenderables order: the opaque entity buckets
    // with NPCs held back to the end, then the translucent entities.
    if (renderables)
    {
        auto claim = [&](IClientRenderable* renderable)
        {
            model_t const* model = renderable ? renderable->GetModel() : nullptr;
            if (!model || modelinfo->GetModelType(model) != mod_studio || build_cache.props.count(renderable))
                return;
            Vector lighting_origin;
            modelinfo->GetIlluminationPoint(model, renderable, renderable->GetRenderOrigin(),
                renderable->GetRenderAngles(), &lighting_origin);
            ClaimDynamicModelLighting(lighting_origin);
        };
        std::vector<IClientRenderable*> npcs;
        for (int bucket = 0; bucket < RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS; ++bucket)
        {
            int const group = RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket;
            for (int n = 0; n < renderables->m_RenderGroupCounts[group]; ++n)
            {
                IClientRenderable* renderable = renderables->m_RenderGroups[group][n].m_pRenderable;
                IClientUnknown* unknown = renderable ? renderable->GetIClientUnknown() : nullptr;
                C_BaseEntity* entity = unknown ? unknown->GetBaseEntity() : nullptr;
                if (entity && entity->IsNPC())
                    npcs.push_back(renderable);
                else
                    claim(renderable);
            }
        }
        for (IClientRenderable* renderable : npcs)
            claim(renderable);
        for (int n = 0; n < renderables->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY]; ++n)
            claim(renderables->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY][n].m_pRenderable);
    }

    // CViewRender::DrawViewModels draws the leaf system's view model renderables.
    view_models_.RemoveAll();
    view_model_scratch_.RemoveAll();
    if (view_models)
    {
        ClientLeafSystem()->CollateViewModelRenderables(view_models_, view_model_scratch_);
        view_models_.AddVectorToTail(view_model_scratch_);
    }

    for (int entity_index = 0; entity_index <= highest_entity_index; ++entity_index)
    {
        IClientEntity* entity = cl_entitylist->GetClientEntity(entity_index);
        if (!entity || entity->IsDormant())
        {
            continue;
        }

        IClientRenderable* renderable = entity->GetClientRenderable();
        if (!renderable || !renderable->ShouldDraw() || renderable->UsesPowerOfTwoFrameBufferTexture()
            || renderable->UsesFullFrameBufferTexture() || renderable->IgnoresZBuffer()
            || renderable->GetRenderClipPlane() || renderable->GetFxBlend() != 255)
        {
            continue;
        }

        IClientUnknown* client_unknown = renderable->GetIClientUnknown();
        C_BaseEntity* base_entity = client_unknown ? client_unknown->GetBaseEntity() : nullptr;
        // func_areaportalwindow reports full FX blend but fades itself by view distance in
        // DrawModel (render->SetBlend); leave it to the engine, like other blended entities.
        ClientClass const* client_class = entity->GetClientClass();
        if (client_class && !V_strcmp(client_class->m_pNetworkName, "CFuncAreaPortalWindow"))
            continue;
        C_BaseAnimating* base_animating = base_entity ? base_entity->GetBaseAnimating() : nullptr;
        bool const view_model = view_models_.Find(renderable) != view_models_.InvalidIndex();
        if (base_animating && base_animating->IsViewModel()
            && (!view_model || !static_cast<C_BaseViewModel*>(base_animating)->DrawsPlainModel()))
        {
            continue;
        }

        model_t const* model = renderable->GetModel();
        if (!model)
        {
            continue;
        }

        modtype_t model_type = static_cast<modtype_t>(modelinfo->GetModelType(model));
        uint32_t const first_instance = scene.instances.Size();
        uint32_t transform_index = 0;
        uint32_t instance_count = 0;
        int submodel_index = 0;

        if (model_type == mod_studio)
        {
            char const* model_name = modelinfo->GetModelName(model);
            if (!model_name || model_name[0] == '\0')
            {
                continue;
            }

            matrix3x4_t model_to_world;
            AngleMatrix(entity->GetAbsAngles(), entity->GetAbsOrigin(), model_to_world);
            uint32_t bone_offset = RenderInstance::kInvalidBoneOffset;
            uint32_t bone_count = 0;
            StudioModelPose pose;
            if (base_entity)
            {
                if (base_animating)
                {
                    CStudioHdr* studio_hdr = base_animating->GetModelPtr();
                    if (studio_hdr)
                    {
                        matrix3x4_t bone_to_world[MAXSTUDIOBONES];
                        if (base_animating->SetupBones(bone_to_world, MAXSTUDIOBONES, BONE_USED_BY_ANYTHING, gpGlobals->curtime))
                        {
                            bone_count = static_cast<uint32_t>((std::min)(studio_hdr->numbones(), static_cast<int>(MAXSTUDIOBONES)));
                            bone_offset = scene.bones.Size();
                            for (uint32_t bone_index = 0; bone_index < bone_count; ++bone_index)
                            {
                                matrix3x4_t skin_matrix;
                                ConcatTransforms(bone_to_world[bone_index], studio_hdr->pBone(static_cast<int>(bone_index))->poseToBone,
                                    skin_matrix);
                                scene.bones.Append(MakeSceneBoneMatrix(skin_matrix));
                            }

                            // CModelRender::DrawModel: SetupWeights runs the flex rules and aims the
                            // eyes (C_BaseFlex::SetViewTarget) before studiorender draws. Entities
                            // without flex rules keep zero weights, and studiorender still applies the
                            // eyelid FACS and the flexes to them; their eyes look straight ahead.
                            studiohdr_t* render_hdr = const_cast<studiohdr_t*>(studio_hdr->GetRenderHdr());
                            C_BaseFlex* flex = dynamic_cast<C_BaseFlex*>(base_animating);
                            bool const flexed = render_hdr->numflexdesc > 0;
                            Vector view_target;
                            if (flexed)
                            {
                                int const count = (std::min)(render_hdr->numflexdesc, MAXSTUDIOFLEXDESC);
                                flex_weights_.assign(count, 0.0f);
                                flex_delayed_weights_.assign(count, 0.0f);
                                renderable->SetupWeights(bone_to_world, count, flex_weights_.data(), flex_delayed_weights_.data());
                                if (flex)
                                    view_target = flex->SetViewTarget(studio_hdr);
                            }
                            pose.eyeball_offset = AppendEyeballs(render_hdr, bone_to_world, bone_count,
                                flex ? &view_target : nullptr, scene, flexed ? flex_weights_.data() : nullptr,
                                flexed ? flex_delayed_weights_.data() : nullptr, static_cast<int>(flex_weights_.size()));
                            if (flexed)
                            {
                                pose.flex_weights = flex_weights_.data();
                                pose.flex_delayed_weights = flex_delayed_weights_.data();
                                pose.flex_count = static_cast<int>(flex_weights_.size());
                                pose.key = renderable;
                            }
                        }
                    }
                }
            }

            float modulation[3];
            renderable->GetColorModulation(modulation);
            Vector lighting_origin;
            modelinfo->GetIlluminationPoint(model, renderable, renderable->GetRenderOrigin(),
                renderable->GetRenderAngles(), &lighting_origin);
            if (!model_manager.LoadModel(model_name, renderable->GetSkin(), renderable->GetBody(), model_to_world, &lighting_origin,
                    scene, bone_offset, bone_count, device, cmd_buffer, image_layouts, texture_manager, material_manager, modulation,
                    nullptr, &pose))
            {
                continue;
            }
            bind_reflections(first_instance, lighting_origin);
        }
        else if (model_type == mod_brush)
        {
            if (!TryParseBrushSubmodelIndex(modelinfo->GetModelName(model), submodel_index))
            {
                continue;
            }

            auto submodel_it = brush_range_lookup.find(submodel_index);
            if (submodel_it == brush_range_lookup.end() || submodel_it->second.empty())
            {
                continue;
            }

            bool has_valid_range = false;
            for (BrushModelSourceRange const* brush_range : submodel_it->second)
            {
                if (brush_range && brush_range->first_vertex <= scene.vertices.Size()
                    && brush_range->first_index + brush_range->index_count <= scene.indices.Size())
                {
                    has_valid_range = true;
                    break;
                }
            }

            if (!has_valid_range)
            {
                continue;
            }

            matrix3x4_t model_to_world;
            AngleMatrix(entity->GetAbsAngles(), entity->GetAbsOrigin(), model_to_world);
            transform_index = scene.transforms.Append(MakeSceneTransform(model_to_world)).offset;

            for (BrushModelSourceRange const* brush_range : submodel_it->second)
            {
                if (!brush_range || brush_range->first_vertex > scene.vertices.Size()
                    || brush_range->first_index + brush_range->index_count > scene.indices.Size())
                {
                    continue;
                }

                AddRenderInstance(scene.instances, brush_range->first_vertex, brush_range->first_index,
                    brush_range->index_count, brush_range->material_index, transform_index, brush_range->lightmap_index);
                ++instance_count;
            }

            if (instance_count == 0)
            {
                continue;
            }
        }
        else
        {
            continue;
        }

        if (view_model)
        {
            for (uint32_t i = first_instance; i < scene.instances.Size(); ++i)
                scene.instances.Data()[i].is_visible = RenderInstance::kViewModel;
        }

        if (scene.local_atlas || scene.partition.Count())
        {
            Vector lo, hi;
            renderable->GetRenderBoundsWorldspace(lo, hi);
            scene.SetInstanceWorld(first_instance, scene.partition.ForBounds(lo.Base(), hi.Base()));
            if (scene.local_atlas)
            {
                scene.static_casters.resize(scene.instances.Size());
                for (uint32_t i = first_instance; i < scene.instances.Size(); ++i)
                    scene.static_casters[i] = {(hi + lo) * .5f, (hi - lo) * .5f};
            }
        }

        // A model's mesh ranges share a transform and palette. Preserve gaps
        // left by rejected models so both frames use the same GPU indices.
        RenderInstance const& instance = scene.instances[first_instance];
        scene.prev_transforms.Append(scene.transforms.Data() + scene.prev_transforms.Size(),
            scene.transforms.Data() + scene.transforms.Size());
        if (scene.prev_bones.Size() < scene.bones.Size())
            scene.prev_bones.Append(scene.bones.Data() + scene.prev_bones.Size(), scene.bones.Data() + scene.bones.Size());
        C_BaseEntity* parent = base_entity ? base_entity->GetMoveParent() : nullptr;
        if (scene.track_motion)
        {
            scene.motion_history.Update(entity_index,
                {static_cast<uint32_t>(entity->GetRefEHandle().ToInt()), model,
                    parent ? static_cast<uint32_t>(parent->GetRefEHandle().ToInt()) : UINT32_MAX,
                    static_cast<uint8_t>(base_entity ? base_entity->GetParentAttachment() : 0),
                    static_cast<uint8_t>(base_entity ? base_entity->m_ubInterpolationFrame : 0)},
                scene.prev_transforms.Data()[instance.transform_index],
                instance.bone_count ? scene.prev_bones.Data() + instance.bone_offset : nullptr, instance.bone_count);
        }
        drawn_entities_.insert(renderable);
    }
}
