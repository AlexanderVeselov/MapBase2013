#include "scene_lighting.hlsli"

cbuffer g_RootConstants : register(b1)
{
    uint g_draw_instance_id;
};

StructuredBuffer<float4x4> g_scene_transforms : register(t1);

struct InstanceData
{
    float4 color;
    uint vertex_offset;
    uint index_offset;
    uint index_count;
    uint material_index;
    uint transform_index;
    uint local_cubemap;
    uint ambient_cube_offset;
    uint bone_offset;
    uint bone_count;
    uint is_visible;
    uint static_color_offset;
    uint lightmap_index;
    uint use_coverage;
    uint eyeball;
};

StructuredBuffer<InstanceData> g_scene_instances : register(t2);

// The scene instances of the current instanced draw, starting at g_draw_instance_id.
StructuredBuffer<uint> g_draw_instance_ids : register(t16);

StructuredBuffer<uint> g_static_colors : register(t3);
StructuredBuffer<float4x4> g_scene_bones : register(t4);
StructuredBuffer<float4x4> g_scene_prev_transforms : register(t6);
StructuredBuffer<float4x4> g_scene_prev_bones : register(t13);

struct VSInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 texcoord : TEXCOORD0;
    float2 lightmap_texcoord : TEXCOORD1;
    float4 bone_weights : BLENDWEIGHT;
    uint4 bone_indices : BLENDINDICES;
    float blend_weight : TEXCOORD2;
    float4 tangent : TANGENT;
};

struct VSOutput
{
    float4 position : SV_POSITION;
    float3 normal : NORMAL;
    float2 texcoord : TEXCOORD0;
    float2 lightmap_texcoord : TEXCOORD1;
    uint material_index : TEXCOORD2;
    float3 color : TEXCOORD3;
    float4 curr_clip_position : TEXCOORD4;
    float4 prev_clip_position : TEXCOORD5;
    float3 world_position : TEXCOORD6;
    nointerpolation uint lighting_kind : TEXCOORD7;
    nointerpolation uint lightmap_index : TEXCOORD8;
    float blend_weight : TEXCOORD9;
    nointerpolation uint ambient_cube_offset : TEXCOORD10;
    nointerpolation float4 modulation : TEXCOORD11;
    nointerpolation uint local_cubemap : TEXCOORD12;
    float4 tangent : TEXCOORD13;
    nointerpolation uint use_coverage : TEXCOORD14;
    nointerpolation uint instance_id : TEXCOORD15;
    nointerpolation uint view_model : TEXCOORD16;
    float clip_distance : SV_ClipDistance0;
};

float3 VertexShaderAmbientLight(const float3 worldNormal, uint ambient_cube_offset)
{
    float3 nSquared = worldNormal * worldNormal;
    int3 isNegative = (worldNormal < 0.0f);
    float3 ambientCube[6];
    [unroll]
    for (uint face_index = 0; face_index < 6; ++face_index)
    {
        ambientCube[face_index] = g_scene_ambient_cubes[ambient_cube_offset + face_index].rgb;
    }

    return nSquared.x * ambientCube[isNegative.x]
        + nSquared.y * ambientCube[isNegative.y + 2]
        + nSquared.z * ambientCube[isNegative.z + 4];
}

VSOutput main(VSInput input, uint vertex_id : SV_VertexID, uint draw_instance : SV_InstanceID)
{
    VSOutput output;
    uint instance_id = g_draw_instance_ids[g_draw_instance_id + draw_instance];
    InstanceData instance_data = g_scene_instances[instance_id];
    output.instance_id = instance_id;

    float3 world_position_xyz;
    float3 prev_world_position_xyz;
    float3 world_normal;
    float3 world_tangent;
    bool is_skinned = instance_data.bone_count > 0 && instance_data.bone_offset != 0xFFFFFFFFu;
    if (is_skinned)
    {
        world_position_xyz = float3(0.0f, 0.0f, 0.0f);
        prev_world_position_xyz = 0.0f;
        world_normal = float3(0.0f, 0.0f, 0.0f);
        world_tangent = float3(0.0f, 0.0f, 0.0f);
        [unroll]
        for (uint influence_index = 0; influence_index < 4; ++influence_index)
        {
            float bone_weight = input.bone_weights[influence_index];
            if (bone_weight <= 0.0f)
            {
                continue;
            }

            uint bone_index = input.bone_indices[influence_index];
            if (bone_index >= instance_data.bone_count)
            {
                continue;
            }

            // Both palettes use this frame's offsets and already include the entity transform.
            uint slot = instance_data.bone_offset + bone_index;
            float4x4 bone_matrix = g_scene_bones[slot];
            world_position_xyz += mul(float4(input.position, 1.0f), bone_matrix).xyz * bone_weight;
            prev_world_position_xyz += mul(float4(input.position, 1.0f), g_scene_prev_bones[slot]).xyz * bone_weight;
            world_normal += mul(input.normal, (float3x3)bone_matrix) * bone_weight;
            world_tangent += mul(input.tangent.xyz, (float3x3)bone_matrix) * bone_weight;
        }
    }
    else
    {
        float4x4 model = g_scene_transforms[instance_data.transform_index];
        float4 static_world_position = mul(float4(input.position, 1.0f), model);
        world_position_xyz = static_world_position.xyz;
        prev_world_position_xyz = mul(float4(input.position, 1.0f), g_scene_prev_transforms[instance_data.transform_index]).xyz;
        world_normal = mul(input.normal, (float3x3)model);
        world_tangent = mul(input.tangent.xyz, (float3x3)model);
    }

    float4 world_position = float4(world_position_xyz, 1.0f);
    bool const view_model = instance_data.is_visible == 5u; // RenderInstance::kViewModel
    output.view_model = view_model ? 1u : 0u;
    output.curr_clip_position = mul(world_position, view_model ? g_view_model_view_projection : g_view_projection);
    // Sub-pixel TAA jitter is applied only to the rasterized position; velocity stays unjittered.
    output.position = output.curr_clip_position;
    output.position.xy += g_jitter_ndc * output.position.w;
    // CViewRender::DrawViewModels: DepthRange(0, 0.1) keeps view models in front of the world.
    if (view_model)
        output.position.z *= 0.1f;
    output.normal = normalize(world_normal);
    output.lightmap_texcoord = input.lightmap_texcoord;
    [branch] if (instance_data.eyeball != 0xFFFFFFFFu)
    {
        // eyes_vs20: the normal runs from the eyeball origin, half flattened along $eyeup, and
        // the iris is a planar projection. Models use no lightmap, so it takes the iris coordinates.
        float4x4 eye = g_scene_bones[instance_data.eyeball];
        float3 eye_normal = world_position_xyz - eye[0].xyz;
        float normal_dot_up = -dot(eye_normal, eye[1].xyz) * 0.5f;
        output.normal = normalize(normal_dot_up * eye[1].xyz + eye_normal);
        output.lightmap_texcoord = float2(dot(eye[2], world_position), dot(eye[3], world_position));
    }
    // SkinPositionNormalAndTangentSpace leaves the tangent unnormalized.
    output.tangent = float4(world_tangent, input.tangent.w);
    output.world_position = world_position_xyz;
    output.clip_distance = (world_position_xyz.z - g_clip_z) * g_clip_sign;
    output.texcoord = input.texcoord;
    output.material_index = instance_data.material_index;
    output.lightmap_index = instance_data.lightmap_index;
    output.blend_weight = input.blend_weight;
    output.ambient_cube_offset = instance_data.ambient_cube_offset;
    output.modulation = instance_data.color;
    output.local_cubemap = instance_data.local_cubemap;
    output.use_coverage = instance_data.use_coverage;

    output.prev_clip_position = mul(float4(prev_world_position_xyz, 1.0f),
        view_model ? g_prev_view_model_view_projection : g_prev_view_projection);

    float3 vertex_color = float3(1.0f, 1.0f, 1.0f);
    output.lighting_kind = 0;
    if (instance_data.static_color_offset != 0xFFFFFFFFu)
    {
        // VHV is D3DCOLOR (BGRA). VertexLitGeneric applies overbright before GammaToLinear.
        uint index = instance_data.static_color_offset + vertex_id;
        uint bgra = g_static_colors[index];
        float3 rgb = float3((bgra >> 16) & 255, (bgra >> 8) & 255, bgra & 255);
        vertex_color = pow(rgb * (2.0f / 255.0f), 2.2f);
        output.lighting_kind = 1;
        if (g_dynamic_light_count != 0)
        {
            MaterialData material = g_scene_materials[instance_data.material_index];
            // Bump-mapped, light-warped and Phong materials evaluate the light against the pixel normal.
            if (material.bump_texture_id == 0 && material.light_warp_id == 0 && (material.flags & (MATERIAL_PHONG | MATERIAL_UNLIT)) == 0)
            {
                float3 unused;
                vertex_color += EvaluateDynamicLights(output.world_position, output.normal, 0.0f, 1,
                    (material.flags & MATERIAL_HALF_LAMBERT) != 0, false, 1.0f, unused);
            }
        }
    }
    else if (instance_data.ambient_cube_offset != 0xFFFFFFFFu)
    {
        vertex_color = VertexShaderAmbientLight(output.normal, instance_data.ambient_cube_offset);
        MaterialData material = g_scene_materials[instance_data.material_index];
        // VertexLitGeneric without a bump map lights the local lights per vertex (DoLighting).
        if (!LocalLightCount() && material.bump_texture_id == 0 && material.light_warp_id == 0 && (material.flags & (MATERIAL_PHONG | MATERIAL_UNLIT)) == 0)
        {
            float3 unused = 0.0f;
            vertex_color += EvaluateModelLocalLights(instance_data.ambient_cube_offset, output.world_position,
                output.normal, (material.flags & MATERIAL_HALF_LAMBERT) != 0, false, 0.0f, 1.0f, unused);
        }
        output.lighting_kind = 2;
    }

    output.color = vertex_color;
    return output;
}
