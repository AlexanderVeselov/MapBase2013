#include "vrad_light.hlsli"

static const uint kLocalDisabled = 0xffffffffu; // RenderScene::kLocalDisabled

struct LocalBinding
{
    float3 origin;
    uint faces;
    float3 intensity;
    uint type;
    float3 direction;
    float inner;
    float3 attenuation;
    float outer;
    float exponent;
    uint in_ambient;
};

StructuredBuffer<uint> g_grid : register(t14);
StructuredBuffer<LocalBinding> g_local_bindings : register(t15);
Texture2D<float> g_local_depth : register(t4, space3);
Texture2D g_bounce : register(t5, space3);

float3 GridFloat3(uint i)
{
    return asfloat(uint3(g_grid[i], g_grid[i+1], g_grid[i+2]));
}

uint2 ClusterRange(float3 p)
{
    uint base = g_grid[0];
    int3 dims = int3(g_grid[base+4],g_grid[base+5],g_grid[base+6]);
    int3 xyz = clamp(int3(floor((p-GridFloat3(base))/asfloat(g_grid[base+3]))),0,dims-1);
    uint index = base + 7 + (xyz.z*dims.y + xyz.y)*dims.x + xyz.x;
    return uint2(g_grid[index],g_grid[index+1]);
}

uint CubeFace(float3 delta)
{
    float3 v = abs(delta);
    uint axis = v.x >= max(v.y,v.z) ? 0 : v.y >= v.z ? 1 : 2;
    return 2 * axis + (delta[axis] < 0 ? 1 : 0);
}

// A depth cube stores the axial ray parameter, not radial distance.
// Intersect each bilinear tap with the receiver plane before comparing.
// Rotation of the PCF disk: interleaved gradient noise (Jimenez 2014) over
// the pixel, offset per TAA jitter phase so the history averages the
// rotations. Without TAA the jitter is constant and so is the pattern.
float ShadowNoise()
{
#ifdef RN_SURFACE_COMPUTE
    // Compute callers (ray hits, tests) have no pixel: use a fixed rotation.
    return 0;
#endif
    uint phase = (asuint(g_jitter_ndc.x) * 747796405u ^ asuint(g_jitter_ndc.y) * 2891336453u) >> 26;
    float2 pixel = float2(s_pixel) + 5.588238 * float(phase);
    return frac(52.9829189 * frac(dot(pixel, float2(.06711056, .00583715))));
}

static const uint kStaticShadowTaps = 8;
static const float kStaticShadowRadius = 1.25; // cube texels

float StaticVisibility(uint id, LocalBinding light, float3 p, float3 normal)
{
    uint offset = g_grid[id*5], edge = g_grid[id*5+1];
    if (!edge) return 1;
    float3 delta = p - light.origin - (light.type == 0 ? light.direction*.03125 : 0);
    uint face = CubeFace(delta);
    float3 v = face < 2 ? delta : face < 4 ? delta.yzx : delta.zxy;
    float depth = abs(v.x);
    if (depth < .001) return 1;
    float2 grid = (v.yz / depth + 1) * (.5 * edge);
    float facing = dot(normal,delta);
    // One FP16 step of the stored depth plus half a cube texel in world units.
    // The receiver plane comes from screen derivatives at world coordinates in
    // the thousands, and its error grows with the tap offset; a smaller bias
    // turns the FP16 steps into rings parallel to the walls.
    float bias = depth * (.5 * 2.0 / edge) + .03125;
    // Point taps on a Vogel disk rotated per pixel and frame. Bilinear weights
    // of four texels reproduce the texel staircase along a shadow edge; the
    // rotated disk does not, and TAA averages its noise into a penumbra about
    // a texel wide. Each tap compares against the receiver plane through its
    // own texel ray, so the wider footprint adds no acne on slopes.
    float rotation = ShadowNoise() * 6.2831853;
    float visible = 0;
    [unroll] for (uint i = 0; i < kStaticShadowTaps; ++i)
    {
        float angle = i * 2.3999632 + rotation;
        float2 d = kStaticShadowRadius * sqrt((i + .5) / kStaticShadowTaps) * float2(cos(angle), sin(angle));
        uint2 xy = uint2(clamp(grid + d, 0, float(edge) - .001));
        uint k = (face*edge+xy.y)*edge+xy.x;
        float z = f16tof32(g_grid[offset+k/2] >> ((k&1)*16));
        float3 ray = VradCubeRay(face, (float2(xy)+.5)*(2.0/edge)-1);
        float denom = dot(normal,ray);
        float receiver = facing*denom > 0 ? facing / denom : depth;
        visible += receiver <= z * (1 + 1.0/1024) + bias;
    }
    return visible / kStaticShadowTaps;
}

static const uint kLocalShadowTaps = 12;
static const float kLocalShadowRadius = 1.0; // texels, plus the bilinear footprint of each tap

float DynamicOcclusion(LocalBinding light, float3 p, float3 normal)
{
    uint face = light.faces & 65535;
    float3 delta = p - light.origin;
    if (light.faces & 65536) face += CubeFace(delta);
    SunCascade c = g_cascades[face];
    // No tile: no caster on this face, so nothing can occlude the receiver.
    if (c.atlas_tile == 0xffffffff) return 0;
    // Normal offset: a curved prop stores its own front faces in the tile, and
    // a plane fitted at the pixel misses them by up to a texel. Step towards
    // the light by about a texel in world units, more at grazing angles.
    float3 n = dot(normal,delta) > 0 ? -normal : normal;
    float distance = length(delta);
    float cosine = saturate(dot(n,-delta) / max(distance,1e-4));
    float texel = c.texel_size * mul(float4(p,1),c.world_to_shadow).w;
    p += n * (texel * (1 + 2 * (1 - cosine)));
    delta = p - light.origin;
    float4 clip = mul(float4(p,1),c.world_to_shadow);
    if (clip.z <= 0 || clip.z >= clip.w) return 0;
    float3 ndc = clip.xyz / clip.w;
    float2 uv = ndc.xy * float2(.5,-.5) + .5;
    float texels = rcp(c.inv_resolution);
    float2 grid = uv * texels - .5;
    if (any(grid < 0) || any(grid > texels-1)) return 0;

    // dz/dtexel for the receiver plane in perspective depth a + b / w.
    // Use the geometric normal so normal maps never move the shadow.
    float b = -.5 * c.split_depth / (c.split_depth - .5);
    float facing = dot(normal,delta);
    float2 projected = mul(float4(normal,0),c.world_to_shadow).xy * float2(1,-1);
    float tangent = .5 * c.texel_size * texels;
    float2 slope = b * c.texel_size * tangent * projected * (facing < 0 ? -1 : 1)
        / max(abs(facing), .04 * clip.w);
    float bias = 2.e-7 + abs(b) * c.texel_size * .04 / clip.w;
    // atlas_tile packs the tile corner in 128-texel cells of the 4096 atlas.
    float2 origin = float2(c.atlas_tile & 255, c.atlas_tile >> 8) * 128;
    // Vogel disk of bilinear 2 x 2 comparisons, rotated per pixel and frame.
    // Unlike a fixed grid it does not trace the texel staircase, and TAA
    // turns the remaining noise into a smooth penumbra. Taps stay inside the
    // tile, whose border texels already hold casters just outside the face.
    float rotation = ShadowNoise() * 6.2831853;
    float shadow = 0;
    [unroll] for (uint i = 0; i < kLocalShadowTaps; ++i)
    {
        float angle = i * 2.3999632 + rotation;
        float2 d = kLocalShadowRadius * sqrt((i + .5) / kLocalShadowTaps) * float2(cos(angle), sin(angle));
        float2 tap = clamp(grid + d, 0, texels - 1.001);
        // The comparison sampler is point filtered (CSM weighs its own taps):
        // gather the four comparisons around the tap and blend them.
        float2 base = floor(tap), f = tap - base;
        float4 lit = g_local_depth.GatherCmp(g_shadowmap_sampler, (origin + base + 1) / 4096,
            ndc.z + dot(slope,tap - grid) - bias);
        // Gather order: w (0,0), z (1,0), x (0,1), y (1,1).
        shadow += 1 - lerp(lerp(lit.w,lit.z,f.x), lerp(lit.x,lit.y,f.x), f.y);
    }
    shadow /= kLocalShadowTaps;
    float range = length(delta) / c.split_depth;
    return shadow * c.fade_start * (1 - smoothstep(.85,1,range));
}

// x: static visibility (BSP, baked), y: x reduced by props and movers.
float2 LocalVisibility(uint id, LocalBinding light, float3 p, float3 normal, bool dynamicShadows)
{
    float visible = StaticVisibility(id,light,p,normal);
    float2 result = visible;
    // Near a model's terminator only the BSP shadows it (TerminatorBlend).
    [branch] if (dynamicShadows && visible > 0 && light.faces && !s_view_model)
        result.y *= 1 - DynamicOcclusion(light,p,normal) * TerminatorBlend(normalize(light.origin - p));
    return result;
}

// Model lights are already selected by the Source light cache. Keep its
// style and ambient modulation while sharing the BSP falloff and shadow maps.
float ModelFalloff(uint id, float3 p, float3 normal, float3 L)
{
    LocalBinding light = g_local_bindings[id];
    if (light.faces == kLocalDisabled) return 0;
    float3 delta = light.origin-p;
    float falloff = VradFalloff(light.type,dot(delta,delta),dot(-L,light.direction),
        light.attenuation,light.inner,light.outer,light.exponent,GridFloat3(5*id+2),true);
    float2 visibility = LocalVisibility(id,light,p,normal,true);
    s_local_loss = max(s_local_loss, visibility.x-visibility.y);
    return falloff * visibility.y;
}

// Whether Source made this light one of the model's material lights: the Source lighting block
// tags them with their binding id (source_model_manager.cpp AppendLightingBlock).
bool ModelSelectsLight(uint block, uint id)
{
    uint count = (uint)g_scene_ambient_cubes[block].w;
    for (uint i = 0; i < count; ++i)
        if (((uint)g_scene_ambient_cubes[block + 6 + i * 4].w >> 2) == id)
            return true;
    return false;
}

void AccumulateLocal(float3 p, float3 plane, float3 N, float3 S, float3 T,
    bool bumped, bool dynamicShadows, bool leafAmbient, bool halfLambert,
    bool phong, float3 reflection, float exponent, inout float3 specular, inout float3 direct[4],
    uint model_block = 0xffffffffu)
{
    uint2 range = ClusterRange(p);
    float3 total = 0, blocked = 0;
    [loop] for (uint i = range.x; i < range.y; ++i)
    {
        uint id = g_grid[i];
        LocalBinding light = g_local_bindings[id];
        if (light.faces == kLocalDisabled || (leafAmbient && light.in_ambient)) continue;
        float3 delta = light.origin-p;
        float d2 = dot(delta,delta);
        if (d2 <= 1.e-8 || (!halfLambert && dot(delta,N) <= 0)) continue;
        float3 fade = GridFloat3(5*id+2);
        float peak = max(light.intensity.x,max(light.intensity.y,light.intensity.z));
        float radius = VradRuntimeRadius(light.type,peak,light.attenuation,fade);
        if (d2 >= radius*radius) continue;
        float3 L = delta * rsqrt(d2);
        // The rest of the light is baked into BounceSky (VradRuntimeWeight).
        // A model takes the material light shape (no cone cosine) from the lights Source picked
        // for it; a surface light it folded into the ambient cube keeps its cosine
        // (WorldLightAngle), as does the share the CPU took out of that cube.
        bool material = model_block != 0xffffffffu && (light.type != 0 || ModelSelectsLight(model_block, id));
        float attenuation = VradRuntimeWeight(sqrt(d2),radius) * VradFalloff(light.type,d2,dot(-L,light.direction),
            light.attenuation,light.inner,light.outer,light.exponent,fade,material);
        if (attenuation <= 0) continue;
        float2 shadows = LocalVisibility(id,light,p,plane,dynamicShadows);
        float visibility = shadows.y;
        float3 energy = light.intensity * (attenuation * g_light_styles[0]);
        float cosine = dot(N,L);
        if (halfLambert)
        {
            cosine = cosine*.5 + .5;
            cosine *= cosine;
        }
        float3 flat = energy * saturate(cosine);
        // SpecularAndRimTerms masks with N.L, even under half-Lambert.
        if (phong)
            specular += energy * (saturate(dot(N,L)) * visibility * pow(saturate(dot(reflection,L)), exponent));
        // The debug view shows only what props and movers take away.
        total += flat * shadows.x;
        blocked += flat * (shadows.x-visibility);
        direct[0] += flat * visibility;
        if (bumped && visibility > 0)
        {
            float4 projection = SunProjections(float3(dot(S,L),dot(T,L),dot(N,L)));
            [unroll] for (int j = 1; j < 4; ++j)
                direct[j] += energy * (visibility * projection[j]);
        }
    }
    s_local_loss = blocked / max(total,1.e-8);
}
