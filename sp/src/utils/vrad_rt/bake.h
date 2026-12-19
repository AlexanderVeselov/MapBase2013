#pragma once
#include "rt_lightmaps.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <span>
#include <stdexcept>
#include <vector>

namespace bake
{
using rtlight::Mode;
namespace fs = std::filesystem;
inline void Check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct Vec
{
    float x, y, z;
    Vec operator+(Vec b) const { return {x + b.x, y + b.y, z + b.z}; }
    Vec operator-(Vec b) const { return {x - b.x, y - b.y, z - b.z}; }
    Vec operator*(float s) const { return {x * s, y * s, z * s}; }
};
inline float Dot(Vec a, Vec b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
inline Vec Cross(Vec a, Vec b)
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline Vec Normal(Vec a)
{
    float len = std::sqrt(Dot(a, a));
    Check(std::isfinite(len) && len > 1e-8f, "Invalid direction or surface normal");
    return a * (1.0f / len);
}

struct Sample
{
    Vec position;
    uint32_t seed;
    Vec normal;
    uint32_t flags;
    Vec basis;
    float luxel;  // world size of a lightmap luxel: the light cache spreads the sample over it
};
struct Surface
{
    Vec normal;
    uint32_t sky;
    Vec uv0, uv1, uv2; // xy = normalized base UV, z = displacement blend
    uint32_t material;
    float uvDensity;
};
struct Layer
{
    Vec u{1,0,0}, v{0,1,0};
    uint32_t texture = 0;
};
struct ShadingMaterial
{
    Vec tint{1,1,1};
    float cutoff = -1;
    Layer base, second;
    uint32_t blendMask = 0;
};
enum class SurfaceRole { Diffuse, Blocker, Sky, Ignore };
struct SurfaceBinding
{
    SurfaceRole role = SurfaceRole::Blocker;
    uint32_t material = 0;
};
struct MaterialLibrary
{
    // Per texinfo, since two sides sharing one texdata can have different flags.
    std::vector<SurfaceBinding> bindings;
    // Index zero is an opaque black occluder with no texture.
    std::vector<ShadingMaterial> entries{ShadingMaterial{Vec{}}};
    std::vector<uint32_t> pixels{0};
};
enum LightType : int
{
    Emitter = 0,
    Point = 1,
    Spot = 2,
    Sun = 3,
    Sky = 5
};
struct Light
{
    Vec origin;
    LightType type;
    Vec intensity;
    float radius;
    Vec direction;
    float inner;
    Vec attenuation;
    float outer;
    float exponent;
    Vec fade;
};
struct Lighting
{
    // far: the part of local that RenderNext does not evaluate per pixel
    // (VradRuntimeWeight), already included in local.
    Vec local, environment, indirect, sky, far;
    Vec Resolve(Mode mode) const
    {
        if (mode == Mode::BounceSky)
            return indirect + sky + far;
        if (mode == Mode::Indirect)
            return indirect;
        if (mode == Mode::NoEnvironmentDirect)
            return indirect + local;
        if (mode == Mode::NoSun)
            return indirect + local + sky;
        return indirect + local + environment;
    }
};
static_assert(sizeof(Sample) == 48 && sizeof(Surface) == 60 && sizeof(Light) == 80 && sizeof(Lighting) == 60);
static_assert(sizeof(ShadingMaterial) == 76);

struct Scene
{
    MaterialLibrary const& materials;
    Vec skyOrigin{};
    float skyScale = 0;
    std::vector<Vec> vertices;  // three consecutive vertices per Surface
    std::vector<Surface> surfaces;
    std::vector<Light> lights;
    std::vector<Sample> samples;
};

struct Options
{
    enum class Layers { All, Ldr, Hdr } layers = Layers::All;
    fs::path input, output;
    fs::path directory, game;
    bool external = false;
    Mode bspMode = Mode::Full;
    bool indirectFile = true, noEnvFile = true;
    unsigned bounces = 8, rays = 16, skyRays = 32;
    float cacheCell = 16;  // light cache cell for path vertices, 0 traces every light there
    // Final gather: after the paths, the cache takes the luxels' whole light, and a second path
    // pass ends at the first vertex with a cell, reading all its light there.
    bool cacheFull = false;
    unsigned seed = 0;     // other random numbers, to measure the noise of a bake
    bool view = false;     // vrad_rt view: fly through the scene the bake traces
    unsigned width = 1280, height = 720;
};
// Leaf ambient lighting, traced after the lightmaps with their light cache. Candidate positions
// (normal: leaf mins, basis: leaf maxs) come back with local.x 1 where valid; select turns that
// into the cube sides to trace, one sample per side with the side's axis as the normal.
struct AmbientJob
{
    std::vector<Sample> candidates;
    std::function<std::vector<Sample>(std::vector<Lighting> const& valid)> select;
    std::vector<Lighting> sides;  // indirect: the light of each side, in select's order
};
// A leaf ambient sample: a lighting cube (+x, -x, +y, -y, +z, -z) in VRAD's units, the
// lightmaps' over 255, as the engine decodes the BSP's or the bake's leaf ambient lighting.
struct AmbientProbe
{
    Vec position;
    Vec cube[6];
};
// The GPU scene of a bake, handed to the viewer (view.h) in place of the path tracing pass.
struct ViewContext;
using ViewHook = std::function<void(ViewContext const&)>;
std::vector<Lighting> Trace(Scene const& scene, Options const& options, std::vector<uint32_t>& depths,
    AmbientJob* ambient = nullptr, ViewHook const* view = nullptr);
void RestoreFades(std::string const& entities, std::vector<Light>& lights);
std::vector<Light> ParseLights(std::string const& entities);
void FindSkyCamera(std::string const& entities, Scene& scene);
// The first info_player_start: origin and yaw in degrees. False when the map has none.
bool FindPlayerStart(std::string const& entities, Vec& origin, float& yaw);
std::vector<Vec> SubmodelOrigins(std::string const& entities, size_t models);
}  // namespace bake
