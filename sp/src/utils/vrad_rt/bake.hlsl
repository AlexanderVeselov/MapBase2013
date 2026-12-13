// All quantities are linear, in VRAD's 0..255 light units until RGBExp32 export.
struct SamplePoint
{
    float3 position;
    uint seed;
    float3 normal;
    uint flags;
    float3 basis;
    float padding;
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
    float3 padding;
};
struct Lighting
{
    float3 local;
    float3 environment;
    float3 indirect;
    float3 sky;
};

RaytracingAccelerationStructure world : register(t0);
StructuredBuffer<Surface> surfaces : register(t1);
StructuredBuffer<Light> lights : register(t2);
StructuredBuffer<SamplePoint> samples : register(t3);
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
};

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

bool SeesSky(float3 origin, float3 direction, uint flags)
{
    float t;
    if (flags & 2) return false;
    uint hit = Trace(origin, direction, farDistance, t);
    if (hit != miss)
        if (surfaces[hit].sky == 0) return false;
    if (skyScale <= 0 || (flags & 4)) return true;
    hit = Trace(skyOrigin + origin * skyScale, direction, farDistance, t);
    if (hit == miss) return true;
    return surfaces[hit].sky != 0;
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

// Cosine-weighted hemisphere, stratified in radius and rotated per luxel.
float3 Hemisphere(float3 n, uint i, uint count, uint seed)
{
    float u = (float(i) + Random(seed)) / float(count);
    float phi = 6.28318530718 * frac(i * 0.61803398875 + Random(seed ^ 0x9e3779b9));
    float3 x = normalize(cross(abs(n.z) < 0.99 ? float3(0,0,1) : float3(0,1,0), n));
    return sqrt(u) * (x * cos(phi) + cross(n, x) * sin(phi)) + n * sqrt(saturate(1-u));
}

Lighting Direct(float3 p, float3 normal, float3 basis, uint seed, uint skyCount, uint flags)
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
                float3 d = Hemisphere(normal, i, skyCount, seed);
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
            float dist = length(delta);
            if (dist <= 0.01 || (l.radius > 0 && dist > l.radius)) continue;
            float3 d = delta / dist;
            float weight = saturate(dot(basis, d));
            if (dot(normal, d) <= 0 || weight <= 0) continue;
            if (l.type == 0) // .rad light-emitting patch
            {
                weight *= saturate(dot(-d, l.direction));
                if (weight <= 0) continue;
                l.attenuation = float3(0,0,1);
            }
            if (l.type == 2)
            {
                float cone = dot(-d, l.direction);
                if (cone <= l.outer) continue;
                float fade = saturate((cone-l.outer) / max(l.inner-l.outer, 1e-6));
                weight *= cone * pow(fade, l.exponent > 0 ? l.exponent : 1);
            }
            float t;
            float endBias = l.type == 0 ? 0.03125 : 0.001;
            if (shadows && Trace(p, d, max(0.002, dist - endBias), t) != miss) continue;
            float r = max(1.0, dist);
            result.local += l.intensity * (weight / max(1e-8, dot(l.attenuation, float3(1,r,r*r))));
        }
    }
    return result;
}

[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= sampleCount) return;
    SamplePoint s = samples[id.x];
    if (s.flags & 8)
    {
        outputLight[id.x] = (Lighting)0;
        return;
    }
    float3 p = s.position + s.normal * bias;
    Lighting result = Direct(p, s.normal, s.basis, s.seed, skyRays, s.flags);
    float total = 0;
    for (uint i = 0; i < bounceRays; ++i)
    {
        float3 d = Hemisphere(s.normal, i, bounceRays, s.seed ^ 0xa53b1f37);
        float weight = saturate(dot(s.basis, d)) / max(0.0001, dot(s.normal, d));
        total += weight;
        float t;
        float2 bary;
        uint hit = Trace(p, d, farDistance, t, bary);
        if (hit == miss) continue;
        Surface surface = surfaces[hit];
        // A solid nodraw hit absorbs this ray. Keep its weight in the denominator
        // and never evaluate a light or a texture there. Sky is in primary direct.
        if (surface.material == 0) continue;
        float3 n = surface.normal;
        if (dot(n, d) >= 0) continue;
        float3 b = p + d * t + n * bias;
        Lighting incident = Direct(b, n, n, s.seed * 1664525u + i, 1, s.flags & 4);
        // Never mask secondary illumination. Even a realtime sun contributes GI.
        // Approximate a diffuse ray cone by the angular spacing of the rays.
        float footprint = t*surface.uvDensity*rsqrt(bounceRays*max(0.1,-dot(n,d)));
        float3 albedo = BaseColor(surface,materials[surface.material],bary,footprint).rgb;
        result.indirect += weight * saturate(albedo) * (incident.local + incident.environment);
    }
    result.indirect /= max(total, 0.0001);
    outputLight[id.x] = result;
}
