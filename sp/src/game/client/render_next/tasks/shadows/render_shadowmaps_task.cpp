#include "cbase.h"
#include "render_shadowmaps_task.h"
#include "../../core/render_task_context.h"
#include "../../backend/render_backend.h"
#include "../../core/texture_table.h"
#include "../../core/render_scene.h"
#include "../../core/render_settings.h"
#include "../../core/log.h"
#include "../../core/flashlight.h"
#include "../../backend/gpu_scene_resources.h"

#include "local_shadow_budget.h"
#include "mathlib/vmatrix.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace
{
constexpr uint32_t kMaxMaterialTextures = TextureTable::kTextureLimit;

bool OutsideCascade(RenderScene::CasterBounds const& bounds, ShadowMatrix const& cascade)
{
    // Test only the two light-space side axes. Off-camera and tall casters
    // still contribute if their projection crosses the receiver slice.
    for (int i = 0; i < 2; ++i)
    {
        auto& m = cascade.m;
        Vector axis(m[0][i],m[1][i],m[2][i]);
        Vector absolute(fabsf(axis.x),fabsf(axis.y),fabsf(axis.z));
        float distance = fabsf(DotProduct(bounds.center,axis)+m[3][i]);
        if (distance > 1.f + DotProduct(bounds.extent,absolute))
            return true;
    }
    return false;
}

// The static depth cubes already contain the BSP. The atlas adds props and
// moving entities to the selected lights, so each projection only has to
// cover those casters: it is aimed at them and narrowed to their angular size,
// and a face without casters gets no tile. A receiver outside the projection
// cannot be occluded by them, its light ray passes no caster.
// RenderSettings::LocalShadows sets the tile budget and quality.

// Tiles are 128 to 2048 texels, aligned to their size on a grid of 128.
constexpr int kMinTile = 128;
constexpr int kLevels = 5;
constexpr int kCells = int(RenderScene::kLocalResolution) / kMinTile;
// Caster rectangles snap outward to this many cells across the full face.
constexpr int kRectCells = 32;
static_assert(kRectCells <= 255); // one byte per StaticProjection coordinate

struct LocalTile
{
    Vector origin, forward, right, up;
    float tangent, range;
};

struct Frame
{
    Vector forward, right, up;
    float tangent;  // half extent of the full face or cone in tangent space
};

void Basis(Vector const& forward, Vector& right, Vector& up)
{
    Vector axis = std::abs(forward.z) < .95f ? Vector(0,0,1) : Vector(0,1,0);
    right = forward.Cross(axis);
    VectorNormalize(right);
    up = right.Cross(forward);
}

// A spot up to 55 degrees off axis renders one perspective over its cone.
// Wider ones use the cube: a single 140 degree cone (d2_prison_02 wall lamps)
// spreads each texel 2.8 times wider at its centre than a cube face does,
// and grazing walls stretch that into steps several units long.
bool SingleProjection(LocalSource const& light)
{
    return light.type == LocalSource::kSpot && light.outer > .5736f && light.direction.LengthSqr() > .001f;
}

// Whether a sphere can reach the cone of a spotlight rendered as a cube.
bool InsideCone(LocalSource const& light, Vector const& delta, float radius)
{
    if (light.type != LocalSource::kSpot || light.direction.LengthSqr() <= .001f)
        return true;
    float distance = delta.Length();
    if (distance <= radius)
        return true;
    Vector axis = light.direction;
    VectorNormalize(axis);
    float sine = radius / distance, cosine = std::sqrt(1 - sine * sine);
    float outer = std::clamp(light.outer, -1.f, 1.f), outer_sine = std::sqrt(1 - outer * outer);
    // cos(outer angle + angular radius of the sphere)
    float limit = outer * cosine - outer_sine * sine;
    return DotProduct(delta, axis) >= limit * distance;
}

Frame FaceFrame(LocalSource const& light, int face, bool cube)
{
    Frame f;
    f.tangent = 1.f;
    if (cube)
    {
        f.forward.Init();
        f.forward[face / 2] = (face & 1) ? -1.f : 1.f;
    }
    else
    {
        f.forward = light.direction;
        VectorNormalize(f.forward);
        float cosine = std::clamp(light.outer, .1f, .99999f);
        f.tangent = std::sqrt(1 - cosine*cosine) / cosine;
    }
    Basis(f.forward, f.right, f.up);
    return f;
}

bool OutsideTile(RenderScene::CasterBounds const& bounds, LocalTile const& tile)
{
    Vector delta = bounds.center - tile.origin;
    float radius = bounds.extent.Length();
    float z = DotProduct(tile.forward, delta);
    if (z + radius < 0.5f || z - radius > tile.range)
        return true;
    float extent = tile.tangent * z + radius * std::sqrt(1 + tile.tangent * tile.tangent);
    return std::abs(DotProduct(tile.right, delta)) > extent || std::abs(DotProduct(tile.up, delta)) > extent;
}

// Tangent-space rectangle of a convex solid with box topology (corner i and
// i ^ (1 << axis) share an edge), corners given relative to the light, in
// cells of the face grid [0, kRectCells]. The part in front of the near plane
// is the hull of the front corners and of the points where edges cross the
// plane, so their projections bound it exactly. Returns false if the solid
// misses the face.
bool HullRect(Frame const& f, Vector const (&points)[8], int16_t (&rect)[4])
{
    constexpr float near_z = .5f;
    float lo[2] = {FLT_MAX, FLT_MAX}, hi[2] = {-FLT_MAX, -FLT_MAX};
    Vector corner[8];
    for (int i = 0; i < 8; ++i)
        corner[i] = Vector(DotProduct(f.right, points[i]), DotProduct(f.up, points[i]),
            DotProduct(f.forward, points[i]));
    auto add = [&](Vector const& v) {
        float w = (std::max)(v.z, near_z);
        for (int i = 0; i < 2; ++i)
        {
            lo[i] = (std::min)(lo[i], v[i] / w);
            hi[i] = (std::max)(hi[i], v[i] / w);
        }
    };
    for (int i = 0; i < 8; ++i)
    {
        if (corner[i].z >= near_z)
            add(corner[i]);
        for (int axis = 0; axis < 3; ++axis)
        {
            int j = i ^ (1 << axis);
            if (j < i || (corner[i].z >= near_z) == (corner[j].z >= near_z))
                continue;
            float t = (near_z - corner[i].z) / (corner[j].z - corner[i].z);
            add(corner[i] + (corner[j] - corner[i]) * t);
        }
    }
    if (lo[0] > hi[0])
        return false;
    float scale = kRectCells / (2 * f.tangent);
    for (int i = 0; i < 2; ++i)
    {
        int first = (std::max)(0, int(std::floor((lo[i] + f.tangent) * scale)));
        int last = (std::min)(kRectCells, int(std::ceil((hi[i] + f.tangent) * scale)));
        if (first >= last)
            return false;
        rect[i] = int16_t(first);
        rect[i + 2] = int16_t(last);
    }
    return true;
}

// Rectangle of a world AABB. A long thin caster such as a pipe along a wall
// stays narrow, unlike its bounding sphere.
bool CasterRect(Frame const& f, Vector const& delta, Vector const& extent, int16_t (&rect)[4])
{
    if (std::abs(delta.x) <= extent.x && std::abs(delta.y) <= extent.y && std::abs(delta.z) <= extent.z)
    {
        // The light is inside the box: it may cover the whole face.
        rect[0] = rect[1] = 0;
        rect[2] = rect[3] = kRectCells;
        return true;
    }
    Vector corner[8];
    for (int i = 0; i < 8; ++i)
        corner[i] = delta + Vector(i & 1 ? extent.x : -extent.x, i & 2 ? extent.y : -extent.y,
            i & 4 ? extent.z : -extent.z);
    return HullRect(f, corner, rect);
}

// The camera frustum up to the light's reach, relative to the light. A caster
// can only darken a visible receiver if both project into the same part of
// the face, so the tile needs no more than the caster rectangle clipped to
// this one: a spot down a long corridor keeps its texels near the player.
struct ViewVolume
{
    Vector corner[8];
};

ViewVolume MakeViewVolume(RenderTaskContext const& context, LocalSource const& light)
{
    ViewVolume v;
    float far_distance = (std::min)(context.camera_origin.DistTo(light.origin) + light.radius, 16384.f);
    float distances[2] = {4.f, (std::max)(far_distance, 8.f)};
    for (int i = 0; i < 8; ++i)
    {
        float d = distances[i >> 2];
        Vector p = context.camera_origin + context.camera_forward * d
            + context.camera_right * ((i & 1 ? 1.f : -1.f) * context.tan_half_fov.x * d)
            + context.camera_up * ((i & 2 ? 1.f : -1.f) * context.tan_half_fov.y * d);
        v.corner[i] = p - light.origin;
    }
    return v;
}

// A symmetric perspective aimed at the centre of the caster rectangle, wide
// enough for its corners. The shader's receiver-plane bias assumes this form.
void FitProjection(Frame const& f, int16_t const (&rect)[4], Vector& forward, Vector& right, Vector& up,
    float& tangent)
{
    float cell = 2 * f.tangent / kRectCells;
    float x0 = rect[0] * cell - f.tangent, y0 = rect[1] * cell - f.tangent;
    float x1 = rect[2] * cell - f.tangent, y1 = rect[3] * cell - f.tangent;
    forward = f.forward + f.right * (.5f * (x0 + x1)) + f.up * (.5f * (y0 + y1));
    VectorNormalize(forward);
    Basis(forward, right, up);
    tangent = 0;
    for (float x : {x0, x1})
        for (float y : {y0, y1})
        {
            Vector corner = f.forward + f.right * x + f.up * y;
            float z = DotProduct(forward, corner);
            tangent = (std::max)({tangent, std::abs(DotProduct(right, corner)) / z,
                std::abs(DotProduct(up, corner)) / z});
        }
}

float FitTangent(Frame const& f, int16_t const (&rect)[4])
{
    Vector forward, right, up;
    float tangent;
    FitProjection(f, rect, forward, right, up, tangent);
    return tangent;
}

LocalTile MakeTile(LocalSource const& light, Frame const& f, int16_t const (&rect)[4], float fade, int size,
    uint32_t atlas_tile, ShadowMatrix& dst)
{
    Vector forward, right, up;
    float tangent;
    FitProjection(f, rect, forward, right, up, tangent);
    // Border texels hold casters just outside so PCF never crosses tiles.
    tangent *= size / (size - 6.f);
    float const near_z = .5f;
    float a = light.radius / (light.radius - near_z);
    // Row-vector, left handed, D3D depth [0,1]. w is distance along the axis.
    Vector rows[] = {right / tangent, up / tangent, forward * a, forward};
    for (int j = 0; j < 4; ++j)
    {
        for (int i = 0; i < 3; ++i) dst.m[i][j] = rows[j][i];
        dst.m[3][j] = -DotProduct(rows[j], light.origin);
    }
    dst.m[3][2] -= near_z * a;
    dst.split = light.radius;
    dst.fade_start = fade;
    dst.texel_size = 2.f * tangent / size;
    dst.inv_resolution = 1.f / size;
    dst.atlas_tile = atlas_tile;
    return {light.origin, forward, right, up, tangent, light.radius};
}

bool CastsLocalShadow(RenderScene const& scene, uint32_t index)
{
    RenderInstance const& instance = scene.instances[index];
    if (!scene.InActiveWorld(index) || instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
        || instance.is_visible == RenderInstance::kColorOnly || instance.is_visible == RenderInstance::kDecal
        || instance.is_visible == RenderInstance::kViewModel || instance.is_visible == RenderInstance::kWater)
        return false;
    return instance.material_index >= scene.materials.Size()
        || scene.materials[instance.material_index].blend == Material::kOpaque;
}

struct Caster
{
    uint32_t instance;
    float radius;
};

void GatherNearCasters(RenderScene const& scene, LocalSource const& light, bool spot,
    std::vector<Caster> const& casters, std::vector<Caster>& near)
{
    near.clear();
    for (auto const& c : casters)
    {
        Vector delta = scene.static_casters[c.instance].center - light.origin;
        if (delta.LengthSqr() < Square(light.radius + c.radius)
            && (spot || InsideCone(light, delta, c.radius)))
            near.push_back(c);
    }
}

// BSP lights (including their final grid radii) and static AABBs live until
// RenderScene::Reset. Props can arrive after world creation, on the first view.
// Cache geometry only: the live shadow policy can change even for a static prop.
void BuildStaticProjections(RenderScene& scene)
{
    auto& cache = scene.local_projections;
    cache = {};
    cache.instance_count = scene.static_instance_count;
    cache.faces.resize(scene.local_faces.size());
    std::vector<Caster> casters, near;
    auto const& bounds = scene.static_casters;
    for (uint32_t i = scene.world_instance_count; i < scene.static_instance_count && i < bounds.size(); ++i)
        if (bounds[i].extent.LengthSqr() > 0)
            casters.push_back({i, bounds[i].extent.Length()});

    for (auto const& light : scene.lightmap_atlas.local_sources)
    {
        if (light.type == LocalSource::kSurface)
            continue;
        bool const spot = SingleProjection(light);
        GatherNearCasters(scene, light, spot, casters, near);
        for (int face = 0; face < (spot ? 1 : 6); ++face)
        {
            Frame const f = FaceFrame(light, face, !spot);
            auto& range = cache.faces[6 * light.id + face];
            range.first = uint32_t(cache.projections.size());
            for (auto const& c : near)
            {
                auto const& box = bounds[c.instance];
                int16_t r[4];
                if (!CasterRect(f, box.center - light.origin, box.extent, r))
                    continue;
                // Bound memory in the 32-bit client. Keep the instance count so
                // an oversized scene falls back to live projection without retrying.
                constexpr size_t max_entries = (16u << 20) / sizeof(local_shadows::StaticProjection);
                if (cache.projections.size() == max_entries)
                {
                    cache.faces.clear();
                    std::vector<local_shadows::StaticProjection>().swap(cache.projections);
                    return;
                }
                cache.projections.push_back({c.instance, local_shadows::StaticProjection::Pack(r)});
            }
            range.count = uint32_t(cache.projections.size()) - range.first;
        }
    }
}

// The light editor moved or reshaped a light: replace its cached prop projections. Its faces
// are contiguous, as BuildStaticProjections appends them; the new ones go to the end.
void RebuildLightProjections(RenderScene& scene, LocalSource const& light)
{
    auto& cache = scene.local_projections;
    if (cache.faces.empty() || cache.instance_count != scene.static_instance_count
        || 6 * size_t(light.id) + 6 > cache.faces.size())
        return;
    auto* ranges = &cache.faces[6 * light.id];
    uint32_t first = UINT32_MAX, count = 0;
    for (int face = 0; face < 6; ++face)
        if (ranges[face].count)
        {
            first = (std::min)(first, ranges[face].first);
            count += ranges[face].count;
        }
    if (count)
    {
        cache.projections.erase(cache.projections.begin() + first, cache.projections.begin() + first + count);
        for (auto& range : cache.faces)
            if (range.count && range.first > first)
                range.first -= count;
    }
    for (int face = 0; face < 6; ++face)
        ranges[face] = {};

    std::vector<Caster> casters, near;
    auto const& bounds = scene.static_casters;
    for (uint32_t i = scene.world_instance_count; i < scene.static_instance_count && i < bounds.size(); ++i)
        if (bounds[i].extent.LengthSqr() > 0)
            casters.push_back({i, bounds[i].extent.Length()});
    bool const spot = SingleProjection(light);
    GatherNearCasters(scene, light, spot, casters, near);
    for (int face = 0; face < (spot ? 1 : 6); ++face)
    {
        Frame const f = FaceFrame(light, face, !spot);
        auto& range = ranges[face];
        range.first = uint32_t(cache.projections.size());
        for (auto const& c : near)
        {
            auto const& box = bounds[c.instance];
            int16_t r[4];
            if (CasterRect(f, box.center - light.origin, box.extent, r))
                cache.projections.push_back({c.instance, local_shadows::StaticProjection::Pack(r)});
        }
        range.count = uint32_t(cache.projections.size()) - range.first;
    }
}

// Face of a static depth cube as vrad_rt traces it (VradCubeRay): +X, -X, +Y, -Y, +Z, -Z with
// cyclic U and V, texel rows along V. Depth is the axial distance, at most FP16's 65504.
constexpr float kCubeNear = .25f;
constexpr float kCubeFar = 65504.f;

void CubeFaceMatrix(Vector const& origin, int face, ShadowMatrix& dst)
{
    int z = face / 2, x = (z + 1) % 3, y = (z + 2) % 3;
    Vector forward(0, 0, 0), right(0, 0, 0), down(0, 0, 0);
    forward[z] = (face & 1) ? -1.f : 1.f;
    right[x] = 1.f;
    down[y] = -1.f;  // NDC y is up, texel rows go down
    float const a = kCubeFar / (kCubeFar - kCubeNear);
    // Row-vector, D3D depth [0,1], as MakeTile.
    Vector rows[] = {right, down, forward * a, forward};
    dst = {};
    for (int j = 0; j < 4; ++j)
    {
        for (int i = 0; i < 3; ++i) dst.m[i][j] = rows[j][i];
        dst.m[3][j] = -DotProduct(rows[j], origin);
    }
    dst.m[3][2] -= kCubeNear * a;
}

// vrad_rt's depth cubes stop at the world's opaque brushes and faces, displacements and
// alpha-tested cutouts. The merged world batches hold the opaque ones with the invisible casters;
// $translucent brushes are window contents that let the light through.
bool CubeCaster(RenderScene const& scene, uint32_t index)
{
    RenderInstance const& instance = scene.instances[index];
    if (instance.index_count == 0 || instance.material_index >= scene.materials.Size())
        return false;
    return instance.is_visible == RenderInstance::kShadowOnly
        || (instance.is_visible == RenderInstance::kVisible && scene.materials[instance.material_index].alpha_test);
}

struct LocalSelection
{
    struct Tile
    {
        uint32_t slot;  // shadow matrix
        int x, y, size; // texels in the atlas
        LocalTile frustum;
    };
    std::vector<Tile> tiles;
    uint64_t texels = 0;
    uint32_t lights = 0, casters = 0, unbounded = 0;
};

std::vector<size_t> DirtyStaticTiles(RenderScene& scene, LocalSelection const& selection)
{
    auto& cache = scene.local_static_depth;
    uint32_t const count = scene.static_instance_count - scene.world_instance_count;
    bool const reset = !cache.initialized || cache.casters.size() != count;
    cache.casters.resize(count);
    std::vector<uint32_t> changed;
    for (uint32_t i = scene.world_instance_count; i < scene.static_instance_count; ++i)
    {
        std::array<uint32_t, 4> key{};
        if (CastsLocalShadow(scene, i))
        {
            key[0] = 1;
            auto const& instance = scene.instances[i];
            if (instance.material_index < scene.materials.Size() && scene.materials[instance.material_index].alpha_test)
            {
                auto const& material = scene.materials[instance.material_index];
                // SampleLayers uses model alpha after applying detail.
                bool const model = instance.static_color_offset != UINT32_MAX
                    || instance.ambient_cube_offset != RenderInstance::kInvalidAmbientCubeOffset
                    || instance.bone_count || instance.use_coverage;
                key = {material.detail_texture_id && model ? 3u : 2u, material.albedo_texture_id,
                    material.albedo2_texture_id, material.detail_texture_id};
            }
        }
        auto& previous = cache.casters[i - scene.world_instance_count];
        if (!reset && previous != key)
            changed.push_back(i);
        previous = key;
    }

    std::vector<size_t> dirty;
    std::vector<local_shadows::DepthTile> current;
    current.reserve(selection.tiles.size());
    for (auto const& tile : selection.tiles)
    {
        local_shadows::DepthTile key{tile.x, tile.y, tile.size, {}};
        std::memcpy(key.matrix.data(), scene.shadow_matrices[tile.slot].m, sizeof(key.matrix));
        // Use the same conservative bound as collect(), including casters
        // that stopped casting this frame. Their old depth must be erased.
        auto affects_tile = [&](uint32_t i) {
            auto const& bounds = scene.static_casters;
            return i >= bounds.size() || bounds[i].extent.LengthSqr() <= 0 || !OutsideTile(bounds[i], tile.frustum);
        };
        if (reset || !cache.Contains(key) || std::any_of(changed.begin(), changed.end(), affects_tile))
            dirty.push_back(current.size());
        current.push_back(key);
    }
    // Drop vacated regions: a larger tile may overwrite several smaller ones.
    cache.tiles.swap(current);
    cache.initialized = true;
    return dirty;
}

void SelectLocalLights(RenderTaskContext& context, LocalSelection& out)
{
    auto& scene = context.scene;
    auto const& bounds = scene.static_casters;
    auto const& cache = scene.local_projections;
    RenderSettings::LocalShadows const& local = context.settings.local_shadows;
    if (cache.instance_count != scene.static_instance_count)
        BuildStaticProjections(scene);

    // Zero disables a cached projection. Test visibility once per instance, not
    // once per face, and share the camera distance between all lights.
    uint32_t const first_live = cache.faces.empty() ? scene.world_instance_count : scene.static_instance_count;
    std::vector<float> camera_distance(first_live - scene.world_instance_count);
    std::vector<Caster> casters;
    for (uint32_t i = scene.world_instance_count; i < scene.instances.Size(); ++i)
    {
        if (!CastsLocalShadow(scene, i))
            continue;
        if (i >= bounds.size() || bounds[i].extent.LengthSqr() <= 0)
        {
            ++out.unbounded;
            continue;
        }
        auto const& box = bounds[i];
        float radius = box.extent.Length();
        if (i < first_live)
        {
            camera_distance[i - scene.world_instance_count] =
                (std::max)(context.camera_origin.DistTo(box.center) - radius, 16.f);
            ++out.casters;
        }
        else if (casters.empty() || bounds[casters.back().instance].center != box.center
            || bounds[casters.back().instance].extent != box.extent)
            casters.push_back({i, radius});
    }
    out.casters += uint32_t(casters.size());

    // Face rectangles of every candidate. Faces keep their previous rectangle
    // while the casters stay inside it and fill a quarter of it, so the static
    // prop cache survives small motion.
    std::vector<local_shadows::Candidate> candidates;
    std::vector<Caster> near;
    auto* bindings = scene.local_bindings.Data();
    for (auto const& light : scene.lightmap_atlas.local_sources)
    {
        // The grid and model light IDs are immutable. Update their shared binding
        // immediately on a world change, even for lights without a shadow tile.
        bool const visible = WorldPartition::Matches(scene.active_world, light.world);
        bindings[light.id].faces = visible ? 0u : RenderScene::kLocalDisabled;
        // Emissive surfaces are baked completely and shadow models only through their cubes.
        if (!visible || light.type == LocalSource::kSurface)
        {
            scene.local_fades[light.id] = 0;
            continue;
        }
        auto* state = &scene.local_faces[6 * light.id];
        Vector delta = light.origin - context.camera_origin;
        float dist = delta.Length();
        bool spot = SingleProjection(light);
        float importance = 0;
        float selection_range = (std::min)(light.radius, 2048.f);
        if (dist - selection_range <= 2048.f && DotProduct(delta, context.camera_forward) >= -selection_range - 64.f)
        {
            float radius = (std::min)(light.radius, 768.f);
            importance = radius / (dist + 64.f) * std::sqrt((std::min)(light.peak, 4.f));
            if (spot) importance *= 1.6f;
            if (local.only_light >= 0 && int(light.id) != local.only_light) importance = 0;
        }
        uint32_t cost = 0;
        if (importance > .001f || scene.local_fades[light.id] > 0)
        {
            GatherNearCasters(scene, light, spot, casters, near);
            ViewVolume view = MakeViewVolume(context, light);
            for (int face = 0; face < (spot ? 1 : 6); ++face)
            {
                Frame f = FaceFrame(light, face, !spot);
                int16_t rect[4] = {kRectCells, kRectCells, 0, 0};
                // Visible receivers on this face, grown by two cells so that
                // small camera motion keeps the rectangle and the prop cache.
                int16_t visible[4] = {0, 0, 0, 0};
                if (local.fit && HullRect(f, view.corner, visible))
                    for (int i = 0; i < 2; ++i)
                    {
                        visible[i] = int16_t((std::max)(visible[i] - 2, 0));
                        visible[i + 2] = int16_t((std::min)(visible[i + 2] + 2, kRectCells));
                    }
                else if (!local.fit)
                {
                    visible[2] = visible[3] = kRectCells;
                }
                // The caster closest to the camera relative to the light sets
                // the density: the shadow of a pipe next to the player matters
                // more than the mean of a corridor full of props.
                float ratio = 0;
                if (visible[0] < visible[2] && visible[1] < visible[3])
                {
                    if (!cache.faces.empty())
                    {
                        auto const range = cache.faces[6 * light.id + face];
                        for (uint32_t j = 0; j < range.count; ++j)
                        {
                            auto const& p = cache.projections[range.first + j];
                            float to_camera = camera_distance[p.instance - scene.world_instance_count];
                            int16_t r[4];
                            p.Unpack(r);
                            if (to_camera && local_shadows::IncludeProjection(r, visible, rect))
                                ratio = (std::max)(ratio, light.origin.DistTo(bounds[p.instance].center) / to_camera);
                        }
                    }
                    for (auto const& c : near)
                    {
                        auto const& box = bounds[c.instance];
                        int16_t r[4];
                        if (!CasterRect(f, box.center - light.origin, box.extent, r)
                            || !local_shadows::IncludeProjection(r, visible, rect))
                            continue;
                        float to_camera = (std::max)(context.camera_origin.DistTo(box.center) - c.radius, 16.f);
                        ratio = (std::max)(ratio, light.origin.DistTo(box.center) / to_camera);
                    }
                }
                bool empty = rect[0] >= rect[2];
                state[face].ratio = ratio;
                if (!empty && !local.fit)
                {
                    rect[0] = rect[1] = 0;
                    rect[2] = rect[3] = kRectCells;
                }
                auto& prev = state[face].rect;
                bool inside = !empty && prev[0] < prev[2] && rect[0] >= prev[0] && rect[1] >= prev[1]
                    && rect[2] <= prev[2] && rect[3] <= prev[3];
                int area = (rect[2] - rect[0]) * (rect[3] - rect[1]);
                int prev_area = (prev[2] - prev[0]) * (prev[3] - prev[1]);
                if (empty)
                    prev[0] = prev[1] = prev[2] = prev[3] = 0;
                else if (!inside || 4 * area < prev_area)
                    std::copy(rect, rect + 4, prev);
                cost += empty ? 0 : 1;
            }
        }
        else
        {
            for (int face = 0; face < 6; ++face)
                std::fill_n(state[face].rect, 4, int16_t(0));
        }
        if (!cost)
        {
            // Nothing to shadow: release the tiles immediately.
            scene.local_fades[light.id] = 0;
            continue;
        }
        candidates.push_back({light.id, cost, importance > .001f ? importance : 0.f});
    }
    float step = std::clamp(context.frame_time * 6.f, 0.f, 1.f);
    local_shadows::Schedule(candidates, scene.local_fades, local.tile_budget, step);

    std::vector<float> priority(scene.local_fades.size(), 0.f);
    for (auto const& c : candidates)
        priority[c.id] = c.priority;

    // Faces that keep casters keep their place and size unless the wanted
    // size moved a whole level away. Everything else is released first.
    auto* matrices = scene.shadow_matrices.Data();
    struct Request { LocalSource const* light; int face; uint32_t slot; float want; };
    std::vector<Request> requests;
    float const pixels = context.viewport_height * local.quality
        / (std::max)(context.tan_half_fov.y, .01f);
    uint32_t slot = RenderScene::kMaxShadowmaps;
    for (auto const& light : scene.lightmap_atlas.local_sources)
    {
        float fade = scene.local_fades[light.id];
        auto& binding = bindings[light.id];
        bool spot = SingleProjection(light);
        for (int face = 0; face < 6; ++face)
        {
            auto& state = scene.local_faces[6 * light.id + face];
            if (fade <= 0 || state.rect[0] >= state.rect[2] || (spot && face))
                state.level = -1;
        }
        if (fade <= 0)
            continue;
        binding.origin = light.origin;
        binding.faces = slot | (spot ? 0u : RenderScene::kLocalCubeFlag);
        ++out.lights;
        for (int face = 0; face < (spot ? 1 : 6); ++face, ++slot)
        {
            auto& state = scene.local_faces[6 * light.id + face];
            matrices[slot] = MakeIdentityShadowMatrix();
            matrices[slot].atlas_tile = RenderScene::kNoTile;
            if (state.rect[0] >= state.rect[2])
                continue;
            // A shadow texel at the casters should cover about one screen pixel.
            float tangent = FitTangent(FaceFrame(light, face, !spot), state.rect);
            float texels = tangent * state.ratio * pixels;
            float want = std::clamp(std::log2((std::max)(texels, 1.f) / kMinTile), 0.f, float(kLevels - 1));
            requests.push_back({&light, face, slot, want});
        }
    }

    // When the wanted area exceeds 90% of the atlas, the least important
    // lights drop a level first, one face at a time, so the lamp next to the
    // camera keeps its resolution.
    std::vector<int> levels(requests.size());
    std::vector<size_t> order(requests.size());
    uint64_t area = 0;
    for (size_t i = 0; i < requests.size(); ++i)
    {
        auto const& r = requests[i];
        // Hysteresis acts on the unconstrained level. Starting from last
        // frame's reduced level made the reduction alternate between frames
        // and rebuild the prop cache every frame on d1_town_01.
        auto& state = scene.local_faces[6 * r.light->id + r.face];
        if (state.desired < 0 || std::abs(r.want - state.desired) >= 1.f)
            state.desired = int16_t(r.want + .5f);
        levels[i] = state.desired;
        area += uint64_t(1) << (2 * levels[i]);
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return priority[requests[a].light->id] < priority[requests[b].light->id];
    });
    uint64_t const capacity = uint64_t(kCells * kCells) * 9 / 10;
    for (bool reduced = true; area > capacity && reduced;)
    {
        reduced = false;
        for (size_t i : order)
        {
            if (area <= capacity)
                break;
            if (levels[i] == 0)
                continue;
            area -= uint64_t(3) << (2 * (levels[i] - 1));
            --levels[i];
            reduced = true;
        }
    }
    auto target = [&](Request const& r) { return levels[&r - requests.data()]; };
    bool occupied[kCells][kCells] = {};
    auto mark = [&](int x, int y, int level, bool value) {
        for (int j = 0; j < 1 << level; ++j)
            for (int i = 0; i < 1 << level; ++i)
                occupied[y + j][x + i] = value;
    };
    std::vector<Request*> pending;
    for (auto& r : requests)
    {
        auto& state = scene.local_faces[6 * r.light->id + r.face];
        if (state.level >= 0 && state.level == target(r))
            mark(state.x, state.y, state.level, true);
        else
        {
            state.level = -1;
            pending.push_back(&r);
        }
    }
    std::stable_sort(pending.begin(), pending.end(), [&](Request const* a, Request const* b) {
        return priority[a->light->id] > priority[b->light->id];
    });
    for (Request* r : pending)
    {
        auto& state = scene.local_faces[6 * r->light->id + r->face];
        for (int level = target(*r); level >= 0 && state.level < 0; --level)
        {
            int size = 1 << level;
            for (int y = 0; y < kCells && state.level < 0; y += size)
                for (int x = 0; x < kCells && state.level < 0; x += size)
                {
                    bool free = true;
                    for (int j = 0; j < size && free; ++j)
                        for (int i = 0; i < size && free; ++i)
                            free = !occupied[y + j][x + i];
                    if (!free)
                        continue;
                    state.x = int16_t(x);
                    state.y = int16_t(y);
                    state.level = int16_t(level);
                    mark(x, y, level, true);
                }
        }
    }

    for (auto const& r : requests)
    {
        auto const& state = scene.local_faces[6 * r.light->id + r.face];
        if (state.level < 0)
            continue;  // the atlas is full: this face has no dynamic shadows
        LocalSelection::Tile tile;
        tile.slot = r.slot;
        tile.x = state.x * kMinTile;
        tile.y = state.y * kMinTile;
        tile.size = kMinTile << state.level;
        tile.frustum = MakeTile(*r.light, FaceFrame(*r.light, r.face, !SingleProjection(*r.light)), state.rect,
            scene.local_fades[r.light->id], tile.size, uint32_t(state.x) | uint32_t(state.y) << 8,
            matrices[r.slot]);
        out.texels += uint64_t(tile.size) * tile.size;
        out.tiles.push_back(tile);
        if (context.settings.local_shadows.stats == 2 && context.frame_index % 60 == 0)
            rn::Log(rn::LogLevel::kInfo, "  light %u (%s at %.0f %.0f %.0f, %.0f from camera) face %d: want %.0f, got %d; rect %d..%d x %d..%d, "
                "light / camera distance %.2f, tangent %.2f\n", r.light->id,
                SingleProjection(*r.light) ? "spot" : r.light->type == LocalSource::kSurface ? "surface" : "point",
                r.light->origin.x, r.light->origin.y, r.light->origin.z, r.light->origin.DistTo(context.camera_origin),
                r.face, kMinTile * std::exp2(r.want), tile.size, state.rect[0], state.rect[2], state.rect[1],
                state.rect[3], state.ratio, tile.frustum.tangent);
    }
    std::sort(out.tiles.begin(), out.tiles.end(), [](auto const& a, auto const& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });
    scene.local_bindings.MarkDirtyRange(0, scene.local_bindings.Size());
    scene.local_bindings.Sync(context.backend.device, *context.backend.cmd_buffer);
    if (slot > RenderScene::kMaxShadowmaps)
        scene.shadow_matrices.MarkDirtyRange(RenderScene::kMaxShadowmaps, slot - RenderScene::kMaxShadowmaps);
}

// The flashlight's perspective in the convention of MakeTile, with its own
// horizontal and vertical extents. fade_start holds the near plane.
LocalTile UpdateFlashlightMatrix(RenderScene& scene, Flashlight const& light)
{
    Vector origin(light.origin[0], light.origin[1], light.origin[2]);
    Vector forward(light.forward[0], light.forward[1], light.forward[2]);
    Vector right(light.right[0], light.right[1], light.right[2]);
    Vector up(light.up[0], light.up[1], light.up[2]);
    float const near_z = (std::max)(light.near_z, .5f);
    float const far_z = (std::max)(light.far_z, near_z + 1.f);
    float const a = far_z / (far_z - near_z);
    float const size = float(RenderScene::kFlashlightResolution);
    auto& dst = scene.shadow_matrices.Data()[scene.flashlight_slot];
    dst = MakeIdentityShadowMatrix();
    Vector rows[] = {right / light.tan_half_fov[0], up / light.tan_half_fov[1], forward * a, forward};
    for (int j = 0; j < 4; ++j)
    {
        for (int i = 0; i < 3; ++i) dst.m[i][j] = rows[j][i];
        dst.m[3][j] = -DotProduct(rows[j], origin);
    }
    dst.m[3][2] -= near_z * a;
    float const tangent = (std::max)(light.tan_half_fov[0], light.tan_half_fov[1]);
    dst.split = far_z;
    dst.fade_start = near_z;
    dst.texel_size = 2.f * tangent / size;
    dst.inv_resolution = 1.f / size;
    scene.shadow_matrices.MarkDirtyRange(scene.flashlight_slot, 1);
    return {origin, forward, right, up, tangent, far_z};
}

// Fixed light basis and depth interval. Translating the view can only move
// the XY projection by integral shadow texels, even with temporal jitter.
void UpdateCascades(RenderTaskContext& context)
{
    auto& scene = context.scene;
    auto const& light = scene.lights[0];
    Vector dir(light.direction[0],light.direction[1],light.direction[2]);
    VectorNormalize(dir);
    Vector axis = fabsf(dir.z) < .95f ? Vector(0,0,1) : Vector(0,1,0);
    Vector right, up;
    CrossProduct(dir, axis, right);
    VectorNormalize(right);
    CrossProduct(right, dir, up);
    float const z = 1.f / sun_csm::depth_span;
    for (int i = 0; i < sun_csm::count; ++i)
    {
        auto slice = sun_csm::Fit(i, context.tan_half_fov.x, context.tan_half_fov.y);
        Vector center = context.camera_origin + context.camera_forward * slice.center;
        float x = slice.Snap(DotProduct(right, center));
        float y = slice.Snap(DotProduct(up, center));
        float inv = 1.f / slice.radius;
        VMatrix matrix;
        matrix.Init(
            right.x*inv, right.y*inv, right.z*inv, -x*inv,
            up.x*inv, up.y*inv, up.z*inv, -y*inv,
            dir.x*z, dir.y*z, dir.z*z, .5f,
            0, 0, 0, 1);
        VMatrix gpu_matrix;
        MatrixTranspose(matrix, gpu_matrix);
        auto& dst = scene.shadow_matrices.Data()[i];
        std::memcpy(dst.m, gpu_matrix.Base(), sizeof(dst.m));
        dst.split = slice.end;
        dst.fade_start = slice.fade;
        dst.texel_size = slice.Texel();
        dst.inv_resolution = 1.f / sun_csm::resolution;
    }
    scene.shadow_matrices.MarkDirtyRange(0, sun_csm::count);
}
}

RenderShadowmapsTask::Modes RenderShadowmapsTask::SelectModes(RenderScene const& scene, bool requested,
    bool local_requested)
{
    Modes modes;
    modes.sun = requested && scene.no_sun_texture && scene.lights.Size() == 1;
    modes.local = requested && local_requested && scene.has_light_grid;
    return modes;
}

void RenderShadowmapsTask::Initialize(gpu::DevicePtr const& device, RenderScene const& scene,
    TextureTable const& texture_table)
{
    gpu::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.vs_filename = "render_shadowmap.vs";
    pipeline_desc.ps_filename = "render_shadowmap.ps";
    pipeline_desc.cull_mode = gpu::CullMode::kNone;
    pipeline_desc.depth_enabled = true;
    pipeline_desc.depth_write_enabled = true;
    pipeline_desc.depth_attachment_format = gpu::ImageFormat::kR32_Typeless;
    pipeline_ = device->CreateGraphicsPipeline(pipeline_desc);


    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.address_v = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.max_anisotropy = 8;
    texture_sampler_ = device->GetSampler(sampler_desc);

    descriptor_set_ = pipeline_->CreateDescriptorSet();
    UpdateSceneBindings(scene, texture_table);

    cube_pipeline_ = device->CreateComputePipeline("light_depth_cube.cs");
    cube_set_ = cube_pipeline_->CreateDescriptorSet();
    gpu::GraphicsPipelineDesc sky_desc = pipeline_desc;
    sky_desc.vs_filename = "light_depth_sky.vs";
    sky_desc.ps_filename = "light_depth_sky.ps";
    sky_pipeline_ = device->CreateGraphicsPipeline(sky_desc);
    sky_set_ = sky_pipeline_->CreateDescriptorSet();
}

void RenderShadowmapsTask::ResetLevel()
{
    // The image layouts are cleared with the level: make the cube image again.
    cube_depth_.reset();
    cube_depth_edge_ = 0;
    cube_pending_ = {};
    cube_sky_.reset();
    cube_sky_vertices_ = 0;
    cube_sky_uploaded_ = false;
}

void RenderShadowmapsTask::UpdateSceneBindings(RenderScene const& scene, TextureTable const& texture_table)
{
    std::vector<gpu::ImageDescriptor> image_descriptors(kMaxMaterialTextures);
    texture_table.BuildDescriptorArray(kMaxMaterialTextures, image_descriptors);

    descriptor_set_->Clear();
    bound_ids_ = nullptr;
    descriptor_set_->BindBuffer(*scene.shadow_matrices.GpuBuffer(), 9);
    descriptor_set_->BindBuffer(*scene.transforms.GpuBuffer(), 1);
    descriptor_set_->BindBuffer(*scene.instances.GpuBuffer(), 2);
    descriptor_set_->BindBuffer(*scene.bones.GpuBuffer(), 4);
    descriptor_set_->BindBuffer(*scene.materials.GpuBuffer(), 8);
    descriptor_set_->BindImageArray(image_descriptors, 0, 1);
    descriptor_set_->BindSampler(*texture_sampler_, 0, 2);
    texture_table.BindMaterialSamplers(*descriptor_set_);
}

char const* RenderShadowmapsTask::GetName() const
{
    return "RenderShadowmaps";
}

void RenderShadowmapsTask::Execute(RenderTaskContext& context)
{
    bool const sun = context.shadowmaps_enabled && !context.rt_sun_shadows;
    bool const local = bool(context.scene.local_atlas);
    bool const flashlight = context.flashlight && context.flashlight->shadows && context.scene.flashlight_depth;
    if (!sun && !local && !flashlight)
    {
        return;
    }

    gpu::BufferPtr const& vertex_buffer = context.scene.vertices.GpuBuffer();
    gpu::BufferPtr const& index_buffer = context.scene.indices.GpuBuffer();
    if (!vertex_buffer || !index_buffer || context.scene.instances.Size() == 0)
    {
        return;
    }

    LightCube cube;
    if (local) cube = BeginLightCube(context);
    LocalSelection selection;
    if (local) SelectLocalLights(context, selection);
    if (sun) UpdateCascades(context);
    LocalTile flashlight_tile{};
    if (flashlight) flashlight_tile = UpdateFlashlightMatrix(context.scene, *context.flashlight);
    context.scene.shadow_matrices.Sync(context.backend.device, *context.backend.cmd_buffer);
    auto& commands = *context.backend.cmd_buffer;
    auto& scene = context.scene;

    // First the draws of every target into one id list, then one upload, then the recording.
    struct TargetDraws
    {
        uint32_t matrix = 0;
        uint32_t first = 0;
        uint32_t end = 0;
    };
    draws_.Clear();
    auto collect = [&](uint32_t matrix, LocalTile const* tile, uint32_t first, uint32_t end)
    {
        draws_.Split();
        TargetDraws target_draws{matrix, draws_.DrawCount(), 0};
        auto accept = [&](uint32_t instance_index)
        {
            RenderInstance const& instance = scene.instances[instance_index];
            if (!scene.InActiveWorld(instance_index) || instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
                || instance.is_visible == RenderInstance::kColorOnly || instance.is_visible == RenderInstance::kDecal
                || instance.is_visible == RenderInstance::kViewModel || instance.is_visible == RenderInstance::kWater)
            {
                return false;
            }
            if (instance.material_index < scene.materials.Size()
                && scene.materials[instance.material_index].blend != Material::kOpaque)
            {
                return false;
            }

            auto const& bounds = scene.static_casters;
            return !(instance_index < bounds.size() && bounds[instance_index].extent.LengthSqr() > 0
                && (tile ? OutsideTile(bounds[instance_index], *tile)
                    : OutsideCascade(bounds[instance_index], scene.shadow_matrices[matrix])));
        };
        // Static instances with the same geometry become one instanced draw.
        ForEachInstanceGrouped(scene, first, (std::min)(end, scene.static_instance_count), [&](uint32_t instance_index)
        {
            if (accept(instance_index))
                draws_.Add(instance_index, scene.instances[instance_index]);
        });
        for (uint32_t instance_index = (std::max)(first, scene.static_instance_count); instance_index < end; ++instance_index)
        {
            if (!accept(instance_index))
                continue;
            RenderInstance const& instance = scene.instances[instance_index];
            uint32_t first_draw = instance_index;
            uint32_t count = instance.index_count;
            if (!instance.bone_count
                && instance.ambient_cube_offset == RenderInstance::kInvalidAmbientCubeOffset
                && !scene.materials[instance.material_index].alpha_test)
            {
                while (instance_index + 1 < end)
                {
                    auto const& next = scene.instances[instance_index + 1];
                    if (!scene.InActiveWorld(instance_index + 1) || next.transform_index != instance.transform_index
                        || next.vertex_offset != instance.vertex_offset
                        || next.index_offset != instance.index_offset + count || next.is_visible != instance.is_visible
                        || next.bone_count || next.ambient_cube_offset != RenderInstance::kInvalidAmbientCubeOffset
                        || scene.materials[next.material_index].alpha_test
                        || scene.materials[next.material_index].blend != Material::kOpaque)
                        break;
                    count += next.index_count;
                    ++instance_index;
                }
            }
            draws_.Add(first_draw, instance, 0, count);
        }
        target_draws.end = draws_.DrawCount();
        return target_draws;
    };

    std::array<TargetDraws, RenderScene::kMaxShadowmaps> cascade_draws{};
    if (sun)
        for (uint32_t i = 0; i < RenderScene::kMaxShadowmaps; ++i)
            cascade_draws[i] = collect(i, nullptr, 0, scene.instances.Size());
    TargetDraws flashlight_draws;
    if (flashlight)
    {
        // Source's flashlight depth pass: everything opaque, the world included.
        flashlight_draws = collect(scene.flashlight_slot, &flashlight_tile, 0, scene.instances.Size());
    }
    bool const initialize_atlas = !scene.local_static_depth.initialized;
    std::vector<size_t> dirty_tiles;
    std::vector<TargetDraws> local_static_draws, local_dynamic_draws;
    if (local)
    {
        dirty_tiles = DirtyStaticTiles(scene, selection);
        for (size_t i : dirty_tiles)
        {
            auto const& tile = selection.tiles[i];
            local_static_draws.push_back(collect(tile.slot, &tile.frustum, scene.world_instance_count, scene.static_instance_count));
        }
        for (auto const& tile : selection.tiles)
            local_dynamic_draws.push_back(collect(tile.slot, &tile.frustum, scene.static_instance_count, scene.instances.Size()));
    }
    TargetDraws cube_draws;
    if (cube.active)
    {
        draws_.Split();
        cube_draws.first = draws_.DrawCount();
        ForEachInstanceGrouped(scene, 0, scene.world_instance_count, [&](uint32_t instance_index)
        {
            if (CubeCaster(scene, instance_index))
                draws_.Add(instance_index, scene.instances[instance_index]);
        });
        cube_draws.end = draws_.DrawCount();
    }
    // Targets are cleared even without draws.
    draws_.Sync(context.backend.device, commands, context.settings.indirect_draws);
    draws_.Bind(*descriptor_set_, bound_ids_);
    commands.BindPipeline(pipeline_);
    commands.BindDescriptorSet(descriptor_set_);
    commands.SetVertexBuffer(vertex_buffer, sizeof(Vertex));
    commands.SetIndexBuffer(index_buffer);

    auto record = [&](TargetDraws const& target_draws)
    {
        // The first root word varies per draw. The second is shared by this cascade or tile.
        commands.SetRootConstants(&target_draws.matrix, sizeof(uint32_t), sizeof(uint32_t));
        draws_.RecordRange(context.backend, pipeline_, descriptor_set_, target_draws.first, target_draws.end);
        return target_draws.end - target_draws.first;
    };
    auto target = [&](gpu::ImagePtr const& image)
    {
        TransitionRenderImage(context.backend, image, gpu::ImageLayout::kRenderTarget);
        commands.SetRenderTargets({}, image);
        commands.ClearDepthImage(image, 1.f);
    };
    auto viewport = [&](int x, int y, int size)
    {
        commands.SetViewport(gpu::Viewport{float(x), float(y), float(size), float(size), 0.f, 1.f});
        commands.SetScissor(gpu::Rect{x, y, size, size});
    };
    if (sun)
    {
        viewport(0, 0, RenderScene::kShadowmapResolution);
        for (uint32_t i = 0; i < RenderScene::kMaxShadowmaps; ++i)
        {
            auto const& image = scene.shadowmap_textures[i];
            target(image);
            record(cascade_draws[i]);
            TransitionRenderImage(context.backend, image, gpu::ImageLayout::kShaderRead);
        }
    }
    if (flashlight)
    {
        auto const& image = scene.flashlight_depth;
        viewport(0, 0, RenderScene::kFlashlightResolution);
        target(image);
        record(flashlight_draws);
        TransitionRenderImage(context.backend, image, gpu::ImageLayout::kShaderRead);
    }
    if (local)
    {
        auto const& image = scene.local_atlas;
        auto const& cached = scene.local_static_atlas;
        auto draw_tile = [&](size_t i, TargetDraws const& draws)
        {
            auto const& tile = selection.tiles[i];
            viewport(tile.x, tile.y, tile.size);
            return record(draws);
        };
        uint32_t static_draws = 0;
        if (initialize_atlas || !dirty_tiles.empty())
        {
            if (initialize_atlas || dirty_tiles.size() == selection.tiles.size())
                target(cached);
            else
            {
                TransitionRenderImage(context.backend, cached, gpu::ImageLayout::kRenderTarget);
                commands.SetRenderTargets({}, cached);
                std::vector<gpu::Rect> regions;
                for (size_t i : dirty_tiles)
                {
                    auto const& tile = selection.tiles[i];
                    regions.push_back({tile.x, tile.y, tile.size, tile.size});
                }
                ClearDepthRegions(context.backend, cached, regions);
            }
            for (size_t j = 0; j < dirty_tiles.size(); ++j)
                static_draws += draw_tile(dirty_tiles[j], local_static_draws[j]);
            TransitionRenderImage(context.backend, cached, gpu::ImageLayout::kCopySrc);
        }
        TransitionRenderImage(context.backend, image, gpu::ImageLayout::kCopyDst);
        commands.CopyImage(image, cached);
        TransitionRenderImage(context.backend, image, gpu::ImageLayout::kRenderTarget);
        commands.SetRenderTargets({}, image);
        uint32_t dynamic_draws = 0;
        for (size_t i = 0; i < local_dynamic_draws.size(); ++i)
            dynamic_draws += draw_tile(i, local_dynamic_draws[i]);
        if (context.settings.local_shadows.stats && (!dirty_tiles.empty() || context.frame_index % 60 == 0))
        {
            int sizes[kLevels] = {};
            for (auto const& tile : selection.tiles)
                for (int level = 0; level < kLevels; ++level)
                    sizes[level] += tile.size == kMinTile << level;
            rn::Log(rn::LogLevel::kInfo, "Local shadows: %u lights, %u tiles (128..2048: %d %d %d %d %d, %.0f%% of atlas), %u casters "
                "(%u without bounds), %u static draws (%u dirty tiles), %u dynamic draws.\n", selection.lights,
                unsigned(selection.tiles.size()), sizes[0], sizes[1], sizes[2], sizes[3], sizes[4],
                100.0 * selection.texels / (double(RenderScene::kLocalResolution) * RenderScene::kLocalResolution),
                selection.casters, selection.unbounded, static_draws, unsigned(dirty_tiles.size()), dynamic_draws);
        }
    }

    if (cube.active)
    {
        uint32_t const edge = cube.edge;
        if (!cube_depth_ || cube_depth_edge_ < edge)
        {
            if (cube_depth_)
                context.backend.image_layouts.erase(cube_depth_.get());
            cube_depth_ = context.backend.device->CreateImage(6 * edge, edge, gpu::ImageFormat::kR32_Typeless,
                gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kDepthStencil);
            cube_depth_edge_ = edge;
        }
        target(cube_depth_);
        for (uint32_t face = 0; face < 6; ++face)
        {
            viewport(int(face * edge), 0, int(edge));
            TargetDraws face_draws = cube_draws;
            face_draws.matrix = scene.light_cube_slot + face;
            record(face_draws);
        }
        // Last: the world draws share one pipeline binding.
        if (cube_sky_vertices_)
        {
            commands.BindPipeline(sky_pipeline_);
            commands.BindDescriptorSet(sky_set_);
            for (uint32_t face = 0; face < 6; ++face)
            {
                viewport(int(face * edge), 0, int(edge));
                uint32_t const constants[2] = {0, scene.light_cube_slot + face};
                commands.SetRootConstants(constants, sizeof(constants));
                commands.Draw(cube_sky_vertices_, 1, 0, 0);
            }
        }
        TransitionRenderImage(context.backend, cube_depth_, gpu::ImageLayout::kShaderRead);
        PackLightCube(context, cube);
    }

    context.backend.cmd_buffer->SetViewport(gpu::Viewport{0.0f, 0.0f, static_cast<float>(context.viewport_width),
        static_cast<float>(context.viewport_height), 0.0f, 1.0f});
    context.backend.cmd_buffer->SetScissor(gpu::Rect{0, 0, static_cast<int32_t>(context.viewport_width),
        static_cast<int32_t>(context.viewport_height)});
}

RenderShadowmapsTask::LightCube RenderShadowmapsTask::BeginLightCube(RenderTaskContext& context)
{
    auto& scene = context.scene;
    auto find = [&](uint32_t id) -> LocalSource*
    {
        for (auto& light : scene.lightmap_atlas.local_sources)
            if (light.id == id)
                return &light;
        return nullptr;
    };
    // Frames are submitted and waited for: last frame's cube has arrived.
    if (cube_pending_.active)
    {
        LightCube const done = cube_pending_;
        cube_pending_ = {};
        LocalSource* light = find(done.light);
        void const* words = cube_readback_.Map();
        if (light && words)
        {
            if (UpdateLightGridCells(scene, *light, static_cast<uint32_t const*>(words), done.edge, done.origin,
                    done.direction))
            {
                UploadLightGrid(context.backend.device, *context.backend.cmd_buffer, scene);
                // The cached prop projections cover the new radius.
                RebuildLightProjections(scene, *light);
            }
            else
                rn::Log(rn::LogLevel::kWarning, "RenderNext: no room in the light grid for edited light %u.\n", done.light);
        }
        if (words)
            cube_readback_.Unmap();
    }

    size_t const stride = LightmapAtlas::kStaticDepthRecordWords;
    while (!scene.edited_lights.empty())
    {
        uint32_t const id = scene.edited_lights.front();
        scene.edited_lights.erase(scene.edited_lights.begin());
        LocalSource* light = find(id);
        if (!light || !scene.has_light_grid || stride * (size_t(id) + 1) > scene.light_depth_records.size()
            || scene.light_cube_slot == 0 || !cube_pipeline_)
            continue;
        uint32_t const* record = &scene.light_depth_records[stride * id];
        if (!record[1])
            continue;
        // Surface lights are not edited, so the cube origin is the light's.
        Vector const origin = light->origin;
        // The projections follow the new position now (they only cover the old radius until the
        // grid update), the cached tiles must not keep the old position's shadows.
        RebuildLightProjections(scene, *light);
        for (int face = 0; face < 6; ++face)
            CubeFaceMatrix(origin, face, scene.shadow_matrices.Data()[scene.light_cube_slot + face]);
        scene.shadow_matrices.MarkDirtyRange(scene.light_cube_slot, 6);
        if (!cube_sky_uploaded_)
        {
            // The sky faces of the level, once.
            auto const& sky = scene.sky_triangles;
            cube_sky_vertices_ = uint32_t(sky.size() / 3 * 3);
            cube_sky_uploaded_ = true;
            if (cube_sky_vertices_)
            {
                cube_sky_ = context.backend.device->CreateBuffer(cube_sky_vertices_ * sizeof(Vector), sizeof(Vector),
                    gpu::BufferFlags::kShaderResource);
                UploadBufferData(context.backend.device, *context.backend.cmd_buffer, cube_sky_staging_, cube_sky_,
                    sky.data(), cube_sky_vertices_ * sizeof(Vector));
                sky_set_->BindBuffer(*cube_sky_, 0);
            }
        }
        if (cube_sky_vertices_)
            sky_set_->BindBuffer(*scene.shadow_matrices.GpuBuffer(), 9);
        LightCube cube;
        cube.active = true;
        cube.light = id;
        cube.offset = record[0];
        cube.edge = record[1];
        cube.origin = origin;
        cube.direction = light->direction;
        return cube;
    }
    return {};
}

void RenderShadowmapsTask::PackLightCube(RenderTaskContext& context, LightCube const& cube)
{
    auto& commands = *context.backend.cmd_buffer;
    uint32_t const words = 3 * cube.edge * cube.edge;
    size_t const bytes = size_t(words) * sizeof(uint32_t);
    if (!cube_words_ || cube_words_->GetSize() != bytes)
        cube_words_ = context.backend.device->CreateBuffer(bytes, sizeof(uint32_t),
            gpu::BufferFlags::kShaderResource | gpu::BufferFlags::kStorage);
    struct
    {
        uint32_t edge;
        float a;       // far / (far - near)
        float near_a;  // near * a
        uint32_t words;
    } constants{cube.edge, kCubeFar / (kCubeFar - kCubeNear), 0.f, words};
    constants.near_a = kCubeNear * constants.a;

    ToUnorderedAccess(context.backend, cube_words_);
    cube_set_->BindImage(*cube_depth_, 0);
    cube_set_->BindBuffer(*cube_words_, 1);
    commands.BindPipeline(cube_pipeline_);
    commands.BindDescriptorSet(cube_set_);
    commands.SetRootConstants(&constants, sizeof(constants));
    commands.Dispatch((words + 63) / 64, 1, 1);
    // The shaders see the new cube this frame, the grid follows once it is read back.
    commands.CopyBuffer(cube_words_, 0, context.scene.light_grid, uint64_t(cube.offset) * sizeof(uint32_t), bytes);
    cube_readback_.Record(context.backend, cube_words_);
    cube_pending_ = cube;
}
