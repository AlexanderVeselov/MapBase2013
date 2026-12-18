#include "bake.h"
#include <cctype>
#include <cstdlib>
#include <map>
#include <numbers>
#include <sstream>

namespace bake
{
namespace
{
using Entity = std::map<std::string, std::string>;
std::vector<Entity> Parse(std::string const& text)
{
    size_t i = 0;
    auto peek = [&]()
    {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        return i < text.size() ? text[i] : '\0';
    };
    auto quoted = [&]()
    {
        Check(peek() == '"', "Expected quoted BSP entity field");
        size_t start = ++i;
        while (i < text.size() && text[i] != '"')
            ++i;
        Check(i < text.size(), "Unterminated entity field");
        auto value = text.substr(start, i - start);
        ++i;
        return value;
    };
    std::vector<Entity> entities;
    while (peek())
    {
        Check(peek() == '{', "Invalid BSP entity");
        ++i;
        auto& e = entities.emplace_back();
        while (peek() != '}')
        {
            auto key = quoted();
            for (char& c : key)
                c = char(std::tolower(static_cast<unsigned char>(c)));
            e[key] = quoted();
        }
        ++i;
    }
    return entities;
}
float Number(std::string const& text)
{
    if (text.empty())
        return 0;
    float f = std::stof(text);
    Check(std::isfinite(f), "Non-finite light parameter");
    return f;
}
Vec Vector(std::string const& text)
{
    if (text.empty())
        return {};
    Vec v;
    Check(bool(std::istringstream(text) >> v.x >> v.y >> v.z), "Invalid entity vector");
    return v;
}
Vec Color(std::string const& text)
{
    std::istringstream stream(text);
    float r, g, b, scale = 255;
    Check(bool(stream >> r), "Missing light color");
    if (!(stream >> g))
        g = b = r;
    else
    {
        Check(bool(stream >> b), "Invalid light color");
        if (!(stream >> scale))
            scale = 255;
    }
    auto linear = [&](float v) { return std::pow(std::max(v, 0.f) / 255.f, 2.2f) * std::max(scale, 0.f); };
    return {linear(r), linear(g), linear(b)};
}
constexpr float rad = std::numbers::pi_v<float> / 180;
Vec Direction(Entity& e, std::vector<Entity>& all, Vec origin)
{
    if (!e["target"].empty())
        for (auto& other : all)
            if (other["targetname"] == e["target"])
                return Normal(Vector(other["origin"]) - origin);
    Vec angles = Vector(e["angles"]);
    float yaw = Number(e["angle"]), pitch = Number(e["pitch"]);
    if (yaw == -1 || yaw == -2)
        return {0, 0, yaw == -1 ? 1.f : -1.f};
    yaw = (yaw ? yaw : angles.y) * rad;
    pitch = (pitch ? pitch : angles.x) * rad;
    return {std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
}
}  // namespace

void FindSkyCamera(std::string const& entities, Scene& scene)
{
    for (auto& e : Parse(entities))
        if (e["classname"] == "sky_camera" && Number(e["scale"]) > 0)
        {
            scene.skyOrigin = Vector(e["origin"]);
            scene.skyScale = 1.f / Number(e["scale"]);
            return;
        }
}

bool FindPlayerStart(std::string const& entities, Vec& origin, float& yaw)
{
    for (auto& e : Parse(entities))
        if (e["classname"] == "info_player_start")
        {
            origin = Vector(e["origin"]);
            yaw = e["angles"].empty() ? 0 : Vector(e["angles"]).y;
            return true;
        }
    return false;
}

// VRAD's MakePatches offsets each brush model's faces by its entity origin
// (face_offset): BSP stores them around the model's origin brush.
std::vector<Vec> SubmodelOrigins(std::string const& entities, size_t models)
{
    std::vector<Vec> origins(models);
    for (auto& e : Parse(entities))
    {
        auto const& model = e["model"];
        if (model.size() < 2 || model[0] != '*' || e["origin"].empty()) continue;
        char* end = nullptr;
        unsigned long index = std::strtoul(model.c_str() + 1, &end, 10);
        if (*end == 0 && index > 0 && index < models)
            origins[index] = Vector(e["origin"]);
    }
    return origins;
}

// VRAD exports the polynomial to WORLDLIGHTS, but not its optional fade
// interval. Recover hard falloff from the matching Hammer entity when present.
void RestoreFades(std::string const& text, std::vector<Light>& lights)
{
    for (auto& light : lights)
    {
        if (light.type != Point && light.type != Spot) continue;
        float q = light.attenuation.z;
        if (q != 0)
        {
            float cap = -light.attenuation.y / (2 * q);
            if (cap > 0) light.fade = {cap, 10 * cap, cap};
        }
    }
    for (auto& e : Parse(text))
    {
        if ((e["classname"] != "light" && e["classname"] != "light_spot")
            || Number(e["style"]) != 0 || !Number(e["_hardfalloff"])) continue;
        float half = Number(e["_fifty_percent_distance"]);
        if (half <= 0) continue;
        float end = Number(e["_zero_percent_distance"]);
        if (end < half) end = 2 * half;
        Vec p = Vector(e["origin"]);
        for (auto& light : lights)
        {
            if (light.type != (e["classname"] == "light" ? Point : Spot)) continue;
            if (Dot(light.origin - p, light.origin - p) < .001f)
                light.fade = {.75f * end + .25f * half, end, 0};
        }
    }
}

std::vector<Light> ParseLights(std::string const& entities)
{
    auto all = Parse(entities);
    std::vector<Light> lights;
    bool environment = false;
    for (auto& e : all)
    {
        auto& name = e["classname"];
        if (name != "light" && name != "light_spot" && name != "light_environment")
            continue;
        Check(Number(e["style"]) == 0, "Only static light style 0 is supported");
        Light l{};
        l.origin = Vector(e["origin"]);
        l.intensity = Color(e["_light"]);
        l.direction = Direction(e, all, l.origin);
        if (name == "light_environment")
        {
            if (environment)
                continue;
            environment = true;
            l.type = Sun;
            lights.push_back(l);
            l.type = Sky;
            l.direction = {};
            l.intensity = e["_ambient"].empty() ? l.intensity * .5f : Color(e["_ambient"]);
            lights.push_back(l);
            continue;
        }
        l.type = Point;
        if (name == "light_spot")
        {
            float inner = Number(e["_inner_cone"]), outer = Number(e["_cone"]);
            if (inner <= 0)
                inner = 10;
            outer = std::max(inner, outer);
            if (inner != 180 || outer != 180)
            {
                l.type = Spot;
                l.inner = std::cos(std::min(inner, 90.f) * rad);
                l.outer = std::cos(std::min(outer, 90.f) * rad);
                l.exponent = std::max(0.f, Number(e["_exponent"]));
            }
        }
        auto coefficient = [&](char const* key) { return std::max(0.f, Number(e[key])); };
        float d50 = coefficient("_fifty_percent_distance");
        if (d50 > 0)
        {
            float d0 = coefficient("_zero_percent_distance");
            if (d0 <= d50)
                d0 = 2 * d50;
            // SolveInverseQuadraticMonotonic for (0,1), (d50,2), (d0,256).
            // VRAD nudges the middle ordinate towards the line, then rescales
            // all three coefficients to recover half intensity at d50.
            float a = 0, b = 0;
            float det = d50 * d0 * (d50-d0);
            for (float blend = 0; blend <= 1; blend += .05f)
            {
                float y = (1-blend)*2 + blend*(1 + 255*d50/d0);
                a = (d0*(y-1) - 255*d50) / det;
                b = (d0*d0*(1-y) + 255*d50*d50) / det;
                if (2*a + b >= 0) break;
            }
            l.attenuation = Vec{1,b,a} * (2 / (1 + d50*(b + d50*a)));
        }
        else
        {
            l.attenuation = {
                coefficient("_constant_attn"), coefficient("_linear_attn"), coefficient("_quadratic_attn")};
            if (l.attenuation.x < .001f) l.attenuation.x = 0;
            if (l.attenuation.y < .001f) l.attenuation.y = 0;
            if (l.attenuation.z < .001f) l.attenuation.z = 0;
            if (Dot(l.attenuation, l.attenuation) == 0)
                l.attenuation.x = 1;
            l.intensity = l.intensity * Dot(l.attenuation, {1, 100, 10000});
            l.radius = coefficient("_distance");
        }
        lights.push_back(l);
    }
    Check(!lights.empty(), "No static light entities found");
    Check(lights.size() <= 8192, "Too many world lights");
    return lights;
}
}  // namespace bake
