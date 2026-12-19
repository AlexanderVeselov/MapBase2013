// All quantities are linear, in VRAD's 0..255 light units until RGBExp32 export.
#include "vrad_light.hlsli"
struct SamplePoint
{
    float3 position;
    uint seed;
    float3 normal;
    uint flags;
    float3 basis;
    float luxel;
};
struct Surface
{
    float3 normal;
    uint sky;
    float3 uv0, uv1, uv2;
    uint material;
    float uvDensity;
};
struct Layer
{
    float3 u, v;
    uint address;
};
struct ShadingMaterial
{
    float3 tint;
    float cutoff;
    Layer base, second;
    uint blendMask;
};
struct Light
{
    float3 origin;
    int type;
    float3 intensity;
    float radius;
    float3 direction;
    float inner;
    float3 attenuation;
    float outer;
    float exponent;
    float3 fade;
};
struct Lighting
{
    float3 local;
    float3 environment;
    float3 indirect;
    float3 sky;
    float3 far;
};

RaytracingAccelerationStructure world : register(t0);
StructuredBuffer<Surface> surfaces : register(t1);
StructuredBuffer<Light> lights : register(t2);
StructuredBuffer<SamplePoint> samples : register(t3);
RWStructuredBuffer<uint> outputDepth : register(u9);
RWStructuredBuffer<Lighting> outputLight : register(u4);
StructuredBuffer<ShadingMaterial> materials : register(t6);
StructuredBuffer<uint> pixels : register(t7);
cbuffer g_RootConstants : register(b5)
{
    uint sampleCount;
    uint lightCount;
    uint bounceRays;
    uint skyRays;
    float3 skyOrigin;
    float skyScale;
    uint opaqueCount;
    uint maxBounces;
    uint passMode;          // 0: direct light only, 1: indirect light only, from the cache,
                            // 2: light depth cubes, 3: leaf ambient cube sides, 4: leaf ambient positions,
                            // 5: indirect light, gathered from the whole light in the cache
    uint cacheMask;         // light cache slots - 1
    float3 skyIrradiance;   // uniform sky: irradiance of an unoccluded plane, pi times its radiance
    float cacheCell;        // light cache cell size in world units
    uint sampleOffset;      // sweep of the samples: sample indices start at it times the ray count
    uint seedSalt;          // --seed: other random numbers for the whole bake
    uint whiteNoise;        // the viewer's comparison: independent random samples in place of Sobol
    uint rootPadding;
};

struct CacheEntry
{
    uint2 key;
    float3 irradiance;  // lights and sun
    float3 full;        // the luxels' whole light, for the final gather (passMode 5)
};
StructuredBuffer<CacheEntry> lightCache : register(t8);

static const uint miss = 0xffffffff;
static const float farDistance = 65536.0;
static const float bias = 0.125;

float4 Texel(uint index, bool srgb)
{
    uint packed = pixels[index];
    float4 c = float4((packed >> uint4(0,8,16,24)) & 255) / 255.0;
    // Decode before filtering. The mask is linear even for sRGB base maps.
    if (srgb) c.rgb = lerp(c.rgb/12.92, pow((c.rgb+0.055)/1.055, 2.4), step(0.04045, c.rgb));
    return c;
}

int2 Pair(float uv, int size, bool clampUV)
{
    int lo = int(floor((clampUV ? saturate(uv) : frac(uv))*size-0.5));
    if (clampUV) return clamp(int2(lo,lo+1),0,size-1);
    return int2(lo < 0 ? size-1 : lo, lo+1 == size ? 0 : lo+1);
}

float4 SampleLayer(Layer layer, float2 uv, float footprint, bool srgb)
{
    float3 st = float3(uv,1);
    uv = float2(dot(layer.u,st),dot(layer.v,st));
    uint addr = layer.address;
    uint2 size = uint2(pixels[addr],pixels[addr+1]);
    uint mips = pixels[addr+2], flags = pixels[addr+3];
    float scale = abs(layer.u.x*layer.v.y-layer.u.y*layer.v.x);
    float diameter = footprint*sqrt(float(size.x)*size.y*scale);
    uint level = min(mips-1,uint(log2(max(1.0,diameter))+0.5));
    size = max(1u,size >> level);
    uint start = pixels[addr+4+level];
    int2 x = Pair(uv.x,size.x,(flags & 4) != 0);
    int2 y = Pair(uv.y,size.y,(flags & 8) != 0)*size.x;
    float2 f = frac(uv*size-0.5);
    return lerp(lerp(Texel(start+y.x+x.x,srgb),Texel(start+y.x+x.y,srgb),f.x),
                lerp(Texel(start+y.y+x.x,srgb),Texel(start+y.y+x.y,srgb),f.x),f.y);
}

float4 BaseColor(Surface s, ShadingMaterial m, float2 bary, float footprint)
{
    if (!m.base.address) return float4(m.tint,1);
    float3 uv = s.uv0*(1-bary.x-bary.y) + s.uv1*bary.x + s.uv2*bary.y;
    float4 color = SampleLayer(m.base,uv.xy,footprint,true);
    if (m.second.address)
    {
        float weight = saturate(uv.z);
        if (m.blendMask)
        {
            Layer mask = m.base;
            mask.address = m.blendMask;
            float2 rg = SampleLayer(mask,uv.xy,footprint,false).rg;
            float lo = saturate(rg.y-rg.x);
            weight = smoothstep(lo,max(lo+1.0/255,saturate(rg.y+rg.x)),weight);
        }
        color = lerp(color,SampleLayer(m.second,uv.xy,footprint,true),weight);
    }
    return float4(color.rgb*m.tint,color.a);
}

uint Trace(float3 origin, float3 direction, float distance, out float t, out float2 bary)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001;
    ray.TMax = distance;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(world, RAY_FLAG_NONE, 255, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            Surface s = surfaces[opaqueCount+q.CandidatePrimitiveIndex()];
            ShadingMaterial m = materials[s.material];
            // Use mip 0 for visibility so narrow holes survive at long distances.
            if (BaseColor(s,m,q.CandidateTriangleBarycentrics(),0).a >= m.cutoff)
                q.CommitNonOpaqueTriangleHit();
        }
    }
    t = distance;
    bary = 0;
    if (q.CommittedStatus() == COMMITTED_NOTHING)
        return miss;
    t = q.CommittedRayT();
    bary = q.CommittedTriangleBarycentrics();
    return q.CommittedPrimitiveIndex() + q.CommittedGeometryIndex()*opaqueCount;
}

uint Trace(float3 origin, float3 direction, float distance, out float t)
{
    float2 bary;
    return Trace(origin,direction,distance,t,bary);
}

// After a ray reached a sky face: the 3D skybox can still block it.
bool PassesSkybox(float3 origin, float3 direction, uint flags)
{
    if (skyScale <= 0 || (flags & 4)) return true;
    float t;
    uint hit = Trace(skyOrigin + origin * skyScale, direction, farDistance, t);
    return hit == miss || surfaces[hit].sky != 0;
}

bool SeesSky(float3 origin, float3 direction, uint flags)
{
    float t;
    if (flags & 2) return false;
    uint hit = Trace(origin, direction, farDistance, t);
    if (hit != miss)
        if (surfaces[hit].sky == 0) return false;
    return PassesSkybox(origin, direction, flags);
}

float Random(uint seed)
{
    seed ^= seed >> 16;
    seed *= 0x7feb352d;
    seed ^= seed >> 15;
    seed *= 0x846ca68b;
    seed ^= seed >> 16;
    return float(seed >> 8) * (1.0 / 16777216.0);
}

uint Mix(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352d;
    x ^= x >> 15;
    x *= 0x846ca68b;
    x ^= x >> 16;
    return x;
}

// Low-discrepancy samples: the Owen-scrambled Sobol (0,2)-sequence, one pair of dimensions per
// use (Burley 2020, "Practical Hash-based Owen Scrambling"). Every prefix is well spread and the
// first 2^k points stratify the square, so the same samples serve N rays and a progressive sum.
// The order is shuffled per pair, which keeps the pairs independent of each other.
// Pairs: 0 the sky, 1 + b the direction of a path after b bounces, 40 the viewer's subpixel.
uint OwenScramble(uint x, uint seed)
{
    x = reversebits(x);
    x += seed;
    x ^= x * 0x6c50b47cu;
    x ^= x * 0xb82f1e52u;
    x ^= x * 0xc7afe638u;
    x ^= x * 0x8d22f6e6u;
    return reversebits(x);
}

float2 Sobol2(uint index, uint scramble, uint pair)
{
    uint seed = Mix(scramble ^ (pair * 0x9e3779b9u));
    if (whiteNoise)
    {
        uint h = Mix(Mix(index) ^ seed);
        return float2(Random(h), Random(h ^ 0x68bc21eb));
    }
    index = OwenScramble(index, seed);
    // Dimension 1 of Sobol: the direction numbers follow v ^= v >> 1.
    uint x = reversebits(index), y = 0;
    for (uint v = 0x80000000u, i = index; i; i >>= 1, v ^= v >> 1)
        if (i & 1) y ^= v;
    x = OwenScramble(x, Mix(seed ^ 0xa511e9b3));
    y = OwenScramble(y, Mix(seed ^ 0x63d83595));
    return float2(x >> 8, y >> 8) * (1.0 / 16777216.0);
}

// Cosine-weighted direction around n from a point of the unit square. The concentric map keeps
// the stratification of the square.
float3 CosineDirection(float3 n, float2 u)
{
    u = u * 2 - 1;
    float r, phi;
    if (abs(u.x) > abs(u.y))
    {
        r = u.x;
        phi = 0.78539816 * (u.y / u.x);
    }
    else if (u.y != 0)
    {
        r = u.y;
        phi = 1.57079633 - 0.78539816 * (u.x / u.y);
    }
    else
        return n;
    float2 disk = r * float2(cos(phi), sin(phi));
    float3 x = normalize(cross(abs(n.z) < 0.99 ? float3(0,0,1) : float3(0,1,0), n));
    return disk.x * x + disk.y * cross(n, x) + n * sqrt(saturate(1 - dot(disk, disk)));
}

// first: index of the first sky sample, scramble: the sampler's seed of the luxel or pixel.
Lighting Direct(float3 p, float3 normal, float3 basis, uint scramble, uint skyCount, uint flags, uint first = 0)
{
    bool shadows = (flags & 1) == 0;
    Lighting result = (Lighting)0;
    for (uint j = 0; j < lightCount; ++j)
    {
        Light l = lights[j];
        if (l.type == 5) // light_environment diffuse sky
        {
            float visible = 0, total = 0;
            for (uint i = 0; i < skyCount; ++i)
            {
                float3 d = CosineDirection(normal, Sobol2(first + i, scramble, 0));
                float weight = saturate(dot(basis, d)) / max(0.0001, dot(normal, d));
                total += weight;
                if (!shadows || SeesSky(p, d, flags)) visible += weight;
            }
            float3 sky = l.intensity * (visible / max(total, 0.0001));
            result.environment += sky;
            result.sky += sky;
        }
        else if (l.type == 3) // directional sun
        {
            float3 d = -l.direction;
            if (dot(normal, d) > 0 && (!shadows || SeesSky(p, d, flags)))
                result.environment += l.intensity * saturate(dot(basis, d));
        }
        else
        {
            float3 delta = l.origin - p;
            float d2 = dot(delta, delta);
            if (d2 <= 1.e-8) continue;
            float dist = sqrt(d2);
            float3 d = delta / dist;
            float weight = saturate(dot(basis, d));
            if (dot(normal, d) <= 0 || weight <= 0) continue;
            weight *= VradFalloff(l.type, d2, dot(-d,l.direction), l.attenuation,
                l.inner, l.outer, l.exponent, l.fade);
            if (weight <= 0) continue;
            float t;
            float endBias = l.type == 0 ? 0.03125 : 0.001;
            if (shadows && Trace(p, d, max(0.002, dist - endBias), t) != miss) continue;
            result.local += l.intensity * weight;
            float peak = max(l.intensity.x, max(l.intensity.y, l.intensity.z)) / 255;
            result.far += l.intensity * (weight
                * (1 - VradRuntimeWeight(dist, VradRuntimeRadius(l.type, peak, l.attenuation, l.fade))));
        }
    }
    return result;
}

// Direct irradiance (lights and sun, no sky) of the lightmap samples, averaged in world-space
// cells by dominant normal axis. Must match LightCacheKey and LightCacheHash in gpu.cpp.
uint2 LightCacheKey(int3 cell, float3 n)
{
    float3 a = abs(n);
    uint axis = a.x >= a.y && a.x >= a.z ? 0 : (a.y >= a.z ? 1 : 2);
    axis = axis * 2 + (n[axis] < 0 ? 1 : 0);
    return uint2((uint(cell.x) & 0xffff) | (uint(cell.y) << 16), (uint(cell.z) & 0xffff) | (axis << 16) | (1u << 24));
}

uint LightCacheHash(uint2 key)
{
    uint h = key.x * 0x9e3779b1u ^ key.y * 0x85ebca77u;
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h;
}

bool CachedLight(float3 position, float3 n, uint seed, out CacheEntry entry, bool jittered = true)
{
    entry = (CacheEntry)0;
    if (cacheCell <= 0) return false;
    // Jitter within the surface plane: a stochastic bilinear filter across cells. Near the edge
    // of a surface the jittered cell can be empty, then fall back to the cell of the hit itself.
    // The viewer can turn it off to show the cells.
    float3 jitter = (float3(Random(seed), Random(seed ^ 0x68bc21eb), Random(seed ^ 0x02e5be93)) - 0.5)
        * (jittered ? cacheCell : 0);
    jitter -= n * dot(jitter, n);
    for (uint attempt = 0; attempt < 2; ++attempt)
    {
        uint2 key = LightCacheKey(int3(floor((position + jitter * (1 - attempt)) / cacheCell)), n);
        uint slot = LightCacheHash(key) & cacheMask;
        for (uint probe = 0; probe < 32; ++probe, slot = (slot + 1) & cacheMask)
        {
            CacheEntry e = lightCache[slot];
            if (all(e.key == key))
            {
                entry = e;
                return true;
            }
            if (e.key.y == 0) break;
        }
    }
    return false;
}

bool CachedDirect(float3 position, float3 n, uint seed, out float3 irradiance, bool jittered = true)
{
    CacheEntry e;
    bool found = CachedLight(position, n, seed, e, jittered);
    irradiance = e.irradiance;
    return found;
}

// One diffuse path from a luxel (or a leaf ambient sample, ambient) along d. All quantities are
// irradiance in VRAD units: a surface reflects albedo times the irradiance it receives, and a
// cosine-distributed ray estimates the irradiance at its origin by the radiance it finds times pi.
// Each vertex adds its direct light from the cache (shadow rays to every light where the cache has
// no samples) and continues with one cosine ray. Rays that escape to the sky bring its radiance,
// except from the first vertex, whose sky is the explicit primary estimate.
// index, scramble: the path's sample of the sampler, for the directions after each bounce.
float3 TracePath(float3 origin, float3 d, float3 throughput, uint seed, uint flags, bool ambient, uint index,
    uint scramble)
{
    float3 indirect = 0;
    float3 reflectance = 1;
    for (uint bounce = 0; bounce < maxBounces; ++bounce)
    {
        float t;
        float2 bary;
        uint hit = Trace(origin, d, farDistance, t, bary);
        // A leaf ambient ray (CalcRayAmbientLighting, CLightSurface) meets only the drawn
        // faces from the front: it passes nodraw sides and the back of surfaces.
        if (ambient && bounce == 0)
            for (uint skip = 0; skip < 16 && hit != miss && !surfaces[hit].sky
                && (surfaces[hit].material == 0 || dot(surfaces[hit].normal, d) >= 0); ++skip)
            {
                origin += d * (t + 0.03125);
                hit = Trace(origin, d, farDistance, t, bary);
            }
        if (hit == miss) break;
        Surface surface = surfaces[hit];
        if (surface.sky)
        {
            // VRAD's leaf ambient rays take the sky ambient at any sky face, the 3D skybox
            // does not block them.
            if (ambient && bounce == 0)
                indirect += throughput * skyIrradiance;
            else if (bounce > 0 && PassesSkybox(origin, d, flags & 4))
                indirect += throughput * skyIrradiance;
            break;
        }
        // A solid nodraw hit absorbs the path and never evaluates a light or a texture.
        if (surface.material == 0) break;
        float3 n = surface.normal;
        if (dot(n, d) >= 0) break;
        // Approximate a diffuse ray cone by the angular spacing of the primary rays.
        float footprint = t*surface.uvDensity*rsqrt(bounceRays*max(0.1,-dot(n,d)));
        float3 albedo = saturate(BaseColor(surface,materials[surface.material],bary,footprint).rgb);
        throughput *= albedo;
        reflectance *= albedo;
        float3 b = origin + d * t + n * bias;
        // Final gather: the cell's whole light ends the path. Without a cell it goes on.
        CacheEntry cached;
        if (passMode == 5 && CachedLight(b, n, seed, cached))
        {
            indirect += throughput * cached.full;
            break;
        }
        // Never mask secondary illumination. Even a realtime sun contributes GI.
        float3 incident;
        if (!CachedDirect(b, n, seed, incident))
        {
            Lighting direct = Direct(b, n, n, seed, 0, flags & 4);
            incident = direct.local + direct.environment;
        }
        indirect += throughput * incident;
        // Russian roulette after the second bounce, by the path's remaining reflectance.
        seed = seed * 1664525u + 1013904223u;
        if (bounce >= 1)
        {
            float survive = clamp(max(reflectance.r, max(reflectance.g, reflectance.b)), 0.05, 0.95);
            if (Random(seed) >= survive) break;
            throughput /= survive;
            reflectance /= survive;
        }
        d = CosineDirection(n, Sobol2(index, scramble, 2 + bounce));
        origin = b;
    }
    return indirect;
}

// The viewer (view.hlsl) includes these functions and has its own entry point.
#ifndef VRAD_VIEW
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= sampleCount) return;
    // Static visibility is light-space depth, independent of luxel density,
    // intensity and camera. Each dispatch writes one cube of FP16 pairs.
    if (passMode == 2)
    {
        uint edge = bounceRays;
        Light light = lights[skyRays];
        float3 origin = light.origin + (light.type == 0 ? light.direction * .03125 : 0);
        uint pair = 0;
        [unroll] for (uint k = 0; k < 2; ++k)
        {
            uint i = id.x * 2 + k;
            float2 uv = (float2(i % edge, (i / edge) % edge) + .5) * (2.0 / edge) - 1;
            float3 ray = VradCubeRay(i / (edge * edge), uv);
            float distance;
            Trace(origin, ray, 65504, distance);
            pair |= f32tof16(distance) << (16 * k);
        }
        outputDepth[cacheMask + id.x] = pair;
        return;
    }
    SamplePoint s = samples[id.x];
    // GenerateLeafSamplePosition (leaf_ambient_lighting.cpp): a candidate is rejected when a ray
    // from it to a face of the leaf bounds (normal: mins, basis: maxs) starts in a solid or hits
    // the back of a surface. VRAD traces the leaf's brushes and displacements; here every
    // surface, whose solid brush faces and one-sided displacements show their back from inside.
    if (passMode == 4)
    {
        Lighting valid = (Lighting)0;
        valid.local.x = 1;
        for (uint j = 0; j < 6; ++j)
        {
            uint axis = j % 3;
            float3 end = s.position;
            end[axis] = j < 3 ? s.normal[axis] : s.basis[axis];
            float3 delta = end - s.position;
            float length = sqrt(dot(delta, delta));
            if (length <= 0.001) continue;
            float t;
            uint hit = Trace(s.position, delta / length, length, t);
            if (hit != miss && (t <= 0.002 || dot(delta, surfaces[hit].normal) > 0))
            {
                valid.local.x = 0;
                break;
            }
        }
        outputLight[id.x] = valid;
        return;
    }
    if (s.flags & 8)
    {
        outputLight[id.x] = (Lighting)0;
        return;
    }
    // A leaf ambient sample is a point in space, which VRAD traces from without an offset.
    float3 p = s.position + s.normal * (passMode == 3 ? 0 : bias);
    Lighting result = (Lighting)0;
    if (passMode == 0)
    {
        outputLight[id.x] = Direct(p, s.normal, s.basis, Mix(s.seed ^ seedSalt * 0x9e3779b9u), skyRays, s.flags,
            sampleOffset * skyRays);
        return;
    }

    // Diffuse path tracing, cosine-weighted around the normal (TracePath).
    float total = 0;
    uint const scramble = Mix(s.seed ^ seedSalt * 0x9e3779b9u);
    for (uint i = 0; i < bounceRays; ++i)
    {
        uint seed = (s.seed ^ seedSalt * 0x85ebca77u) * 1664525u + i * 0x9e3779b9u;
        uint index = sampleOffset * bounceRays + i;
        float3 d = CosineDirection(s.normal, Sobol2(index, scramble, 1));
        float weight = saturate(dot(s.basis, d)) / max(0.0001, dot(s.normal, d));
        total += weight;
        result.indirect += TracePath(p, d, weight, seed, s.flags, passMode == 3, index, scramble);
    }
    result.indirect /= max(total, 0.0001);
    // A leaf ambient cube side (ComputeAmbientFromSphericalSamples): the light reflected by the
    // surfaces and the sky seen around the normal, then the direct light of the dim emissive
    // surfaces the engine leaves to the cube (AddEmitSurfaceLights, IsLeafAmbientSurfaceLight:
    // peak / 512^2 < 0.005 in WORLDLIGHTS units, 255 times smaller than these).
    if (passMode == 3)
    {
        for (uint j = 0; j < lightCount; ++j)
        {
            Light l = lights[j];
            if (l.type != 0 || max(l.intensity.x, max(l.intensity.y, l.intensity.z)) >= 0.005 * 262144 * 255)
                continue;
            float3 delta = l.origin - s.position;
            float d2 = dot(delta, delta);
            if (d2 <= 1.e-8 || (l.radius != 0 && d2 > l.radius * l.radius)) continue;
            float dist = sqrt(d2);
            float3 d = delta / dist;
            float angle = -dot(d, l.direction);
            float side = dot(s.normal, d);
            if (angle <= 0.01 || side <= 0) continue;
            float t;
            if (Trace(s.position, d, max(0.002, dist - 0.03125), t) != miss) continue;
            result.indirect += l.intensity * (side * angle / max(1, d2));
        }
    }
    outputLight[id.x] = result;
}
#endif
