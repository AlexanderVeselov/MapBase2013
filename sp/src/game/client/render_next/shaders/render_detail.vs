#include "scene_lighting.hlsli"

// Detail sprites (CDetailObjectSystem): six vertices per DetailQuad, shaded by render_translucent.ps
// with the detail material.
cbuffer g_RootConstants : register(b1)
{
    uint g_detail_material;
};

struct DetailQuad
{
    float3 origin;
    uint color;
    float3 width;
    float padding0;
    float3 height;
    float padding1;
    float3 sway;
    float padding2;
    float4 uv; // upper left, lower right
};

StructuredBuffer<DetailQuad> g_detail_quads : register(t17);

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

VSOutput main(uint vertex_id : SV_VertexID)
{
    // MATERIAL_QUADS: corners (0, 1, 2) and (0, 2, 3).
    static const uint kCorners[6] = {0, 1, 2, 0, 2, 3};
    DetailQuad quad = g_detail_quads[vertex_id / 6];
    uint corner = kCorners[vertex_id % 6];

    // CDetailModel::DrawSwayingQuad: the sway moves the first and last corners.
    float3 position = quad.origin;
    float2 uv = quad.uv.xy;
    if (corner == 0)
        position += quad.sway;
    else if (corner == 1)
    {
        position += quad.height;
        uv = quad.uv.xw;
    }
    else if (corner == 2)
    {
        position += quad.height + quad.width;
        uv = quad.uv.zw;
    }
    else
    {
        position += quad.width + quad.sway;
        uv = quad.uv.zy;
    }

    VSOutput output = (VSOutput)0;
    output.curr_clip_position = mul(float4(position, 1.0f), g_view_projection);
    output.prev_clip_position = mul(float4(position, 1.0f), g_prev_view_projection);
    output.position = output.curr_clip_position;
    output.position.xy += g_jitter_ndc * output.position.w;
    output.world_position = position;
    output.clip_distance = (position.z - g_clip_z) * g_clip_sign;
    float3 normal = cross(quad.height, quad.width);
    output.normal = normal * rsqrt(max(dot(normal, normal), 1e-12f));
    output.texcoord = uv;
    output.material_index = g_detail_material;
    output.ambient_cube_offset = 0xFFFFFFFFu;
    output.color = 1.0f;

    // The vertex color modulates in linear space (UnlitGeneric's GammaToLinear with bSRGBWrite), and
    // the vertex alpha. Materials flagged MATERIAL_LINEAR_MODULATION convert it in the pixel shader.
    float4 color = float4(quad.color & 255, (quad.color >> 8) & 255, (quad.color >> 16) & 255, quad.color >> 24) / 255.0f;
    MaterialData material = g_scene_materials[g_detail_material];
    bool const linear_modulation = (material.flags & MATERIAL_LINEAR_MODULATION) != 0;
    output.modulation = float4(linear_modulation ? color.rgb : pow(color.rgb, 2.2f), color.a);
    return output;
}
