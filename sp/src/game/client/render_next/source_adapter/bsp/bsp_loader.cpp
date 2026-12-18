#include "bsp_loader.h"
#include "../materials/source_material_manager.h"
#include "../materials/source_texture_manager.h"
#include "rt_lightmaps.h"
#include "lightmap_baker.h"
#include "cdll_int.h"
#include "cdll_client_int.h"
#include "convar.h"
#include "../decals/decal_geometry.h"
#include "../../core/render_scene.h"
#include "../../backend/gpu_scene_resources.h"
#include "../lighting/source_static_prop_lighting.h"
#include "../source_scene_utils.h"
#include "bspfile.h"
#include "gamebspfile.h"
#include "mathlib/compressed_vector.h"
#include "filesystem.h"
#include "tier1/utlbuffer.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterial.h"

#include <algorithm>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <array>
#include <string>
#include <unordered_map>
#include <functional>
#include <vector>

extern IMaterialSystemHardwareConfig* g_pMaterialSystemHardwareConfig;

extern ConVar r_dynamic_shadows;
extern ConVar r_rendernext;
static ConVar r_dynamic_shadows_autobake("r_dynamic_shadows_autobake", "1", FCVAR_ARCHIVE,
    "Wait for vrad_rt to build missing dynamic shadow lightmaps and cache them for later loads.");

static ConVar r_dynamic_shadows_bake_rays("r_dynamic_shadows_bake_rays", "64", FCVAR_ARCHIVE,
    "Indirect light paths per lightmap sample when vrad_rt builds dynamic shadow lightmaps. More paths bake "
    "longer with less noise; each value is cached separately and applies on the next map load.",
    true, 1.0f, true, 1024.0f);

static bool ShouldBakeShadows()
{
    return r_rendernext.GetBool() && r_dynamic_shadows.GetBool() && r_dynamic_shadows_autobake.GetBool();
}
// Paths per sample of a pending bakemap, 0 when none. Set by the console, read by the render thread
// on its next frame (the console runs on the main thread between frames).
static int g_rebake_rays = 0;
static bool g_rebake_done = false;

void RequestLightmapRebake(int rays)
{
    g_rebake_rays = rays;
}

static ConVar r_rendernext_lightmaps("r_rendernext_lightmaps", "3", 0,
    "RenderNext world lighting: 0 BSP, 1 RT indirect, 2 RT indirect + local direct, 3 RT full.",
    true, 0.0f, true, 3.0f);

static int RequestedLightmaps()
{
    return r_dynamic_shadows.GetBool() ? 3 : r_rendernext_lightmaps.GetInt();
}

template<typename T>
bool ReadLump(uint8_t const* file_data, size_t file_size, lump_t const& l, std::vector<T>& out)
{
    if (l.fileofs <= 0 || l.filelen <= 0) return true; // empty is ok
    if (l.filelen % (int)sizeof(T) != 0) return false;
    if (static_cast<size_t>(l.fileofs) + static_cast<size_t>(l.filelen) > file_size) return false;

    const size_t count = (size_t)l.filelen / sizeof(T);
    out.resize(count);

    std::memcpy(out.data(), file_data + l.fileofs, static_cast<size_t>(l.filelen));
    return !out.empty();
}

inline void CalcUV(const Vector& p, const texinfo_t& ti, float uv[2])
{
    Vector uAxis(ti.textureVecsTexelsPerWorldUnits[0][0], ti.textureVecsTexelsPerWorldUnits[0][1], ti.textureVecsTexelsPerWorldUnits[0][2]);
    Vector vAxis(ti.textureVecsTexelsPerWorldUnits[1][0], ti.textureVecsTexelsPerWorldUnits[1][1], ti.textureVecsTexelsPerWorldUnits[1][2]);

    uv[0] = p.Dot(uAxis) + ti.textureVecsTexelsPerWorldUnits[0][3];
    uv[1] = p.Dot(vAxis) + ti.textureVecsTexelsPerWorldUnits[1][3];
}

inline void CalcLightmapUV(const Vector& p, const texinfo_t& ti, const dface_t& face, float uv[2])
{
    Vector uAxis(ti.lightmapVecsLuxelsPerWorldUnits[0][0], ti.lightmapVecsLuxelsPerWorldUnits[0][1], ti.lightmapVecsLuxelsPerWorldUnits[0][2]);
    Vector vAxis(ti.lightmapVecsLuxelsPerWorldUnits[1][0], ti.lightmapVecsLuxelsPerWorldUnits[1][1], ti.lightmapVecsLuxelsPerWorldUnits[1][2]);

    uv[0] = p.Dot(uAxis) + ti.lightmapVecsLuxelsPerWorldUnits[0][3] - static_cast<float>(face.m_LightmapTextureMinsInLuxels[0]);
    uv[1] = p.Dot(vAxis) + ti.lightmapVecsLuxelsPerWorldUnits[1][3] - static_cast<float>(face.m_LightmapTextureMinsInLuxels[1]);
}

struct PackedLightmapRect
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool valid = false;
    uint32_t lightmap_index = 0;
};

PackedLightmapRect PackLightmapRect(int width, int height, int max_row_width, int& cursor_x, int& cursor_y,
    int& current_row_height, int& atlas_width, int& atlas_height)
{
    PackedLightmapRect rect;
    if (width <= 0 || height <= 0)
    {
        return rect;
    }

    if (cursor_x + width > max_row_width)
    {
        cursor_x = 0;
        cursor_y += current_row_height;
        current_row_height = 0;
    }

    rect.x = cursor_x;
    rect.y = cursor_y;
    rect.width = width;
    rect.height = height;
    rect.valid = true;

    cursor_x += width;
    current_row_height = (std::max)(current_row_height, height);
    atlas_width = (std::max)(atlas_width, cursor_x);
    atlas_height = (std::max)(atlas_height, cursor_y + current_row_height);
    return rect;
}

uint16_t EncodeLightmapComponent(float linear)
{
    float16 encoded;
    encoded.SetFloat((std::min)(linear, 65504.0f));
    return encoded.GetBits();
}

Vector DecodeLightmapLuxel(ColorRGBExp32 const& sample)
{
    return Vector(TexLightToLinear(sample.r, sample.exponent), TexLightToLinear(sample.g, sample.exponent),
        TexLightToLinear(sample.b, sample.exponent));
}

void ConvertLdrLightmapLuxels(std::array<Vector, 4>& luxels, int directions)
{
    // Source's LDR atlas stores half of the gamma-encoded flat light. Match the flat map's
    // brightness by scaling the directional average to it in that packed color space.
    static constexpr float kOverbright = 2.0f;
    // mathlib LinearToLightmap indexes its table with round(linear * 1024) over 0..4, so light
    // below half a step is black in Source.
    for (int direction = 0; direction < directions; ++direction)
        for (int channel = 0; channel < 3; ++channel)
            luxels[direction][channel] = (std::min)(RoundFloatToInt((std::max)(luxels[direction][channel], 0.0f) * 1024.0f), 4095) / 1024.0f;
    for (int channel = 0; channel < 3; ++channel)
        luxels[0][channel] = LinearToGammaFullRange(luxels[0][channel]) / kOverbright;

    if (directions == 4)
    {
        Vector average = (luxels[1] + luxels[2] + luxels[3]) / 3.0f;
        for (int channel = 0; channel < 3; ++channel)
        {
            float scale = average[channel] > 0.0f ? luxels[0][channel] / average[channel] : 0.0f;
            for (int direction = 1; direction < 4; ++direction)
                luxels[direction][channel] *= scale;
        }

        // Redistribute overbright directional values in the same order as Source's LDR packer.
        std::array<int, 3> order = {3, 2, 1};
        auto sort_pair = [&](int& a, int& b) {
            if (VectorMaximum(luxels[a]) < VectorMaximum(luxels[b]))
                std::swap(a, b);
        };
        sort_pair(order[0], order[1]);
        sort_pair(order[1], order[2]);
        sort_pair(order[0], order[1]);
        for (int direction : order)
        {
            float peak = VectorMaximum(luxels[direction]);
            if (peak <= 1.0f)
                continue;
            Vector excess = luxels[direction] * ((peak - 1.0f) / peak);
            luxels[direction] -= excess;
            for (int other : order)
                if (other != direction)
                    luxels[other] += excess * 0.5f;
        }
    }

    // Decode the 8-bit LDR representation before bilinear filtering in our linear atlas.
    static const std::array<float, 256> decoded = [] {
        std::array<float, 256> values;
        float lightmap_scale = GammaToLinearFullRange(kOverbright);
        for (size_t i = 0; i < values.size(); ++i)
            values[i] = lightmap_scale * SrgbGammaToLinear(i / 255.0f);
        return values;
    }();
    for (int direction = 0; direction < directions; ++direction)
    {
        Vector& color = luxels[direction];
        ColorClamp(color);
        for (int channel = 0; channel < 3; ++channel)
            color[channel] = decoded[RoundFloatToByte(color[channel] * 255.0f)];
    }
}

char const* GetTexdataString(std::vector<int32_t> const& string_table, std::vector<char> const& string_data,
    int name_string_table_id)
{
    if (name_string_table_id < 0 || name_string_table_id >= static_cast<int>(string_table.size()))
    {
        return nullptr;
    }

    int string_offset = string_table[name_string_table_id];
    if (string_offset < 0 || string_offset >= static_cast<int>(string_data.size()))
    {
        return nullptr;
    }

    return string_data.data() + string_offset;
}

bool GetFaceQuadPoints(dface_t const& face, std::vector<int32_t> const& surfedges, std::vector<dedge_t> const& edges,
    std::vector<dvertex_t> const& vertexes, Vector out_points[4])
{
    if (face.numedges != 4)
    {
        return false;
    }

    if (face.firstedge < 0 || face.firstedge + face.numedges > static_cast<int>(surfedges.size()))
    {
        return false;
    }

    for (int point_index = 0; point_index < 4; ++point_index)
    {
        int32_t surfedge = surfedges[face.firstedge + point_index];
        int edge_index = std::abs(surfedge);
        if (edge_index < 0 || edge_index >= static_cast<int>(edges.size()))
        {
            return false;
        }

        int vertex_slot = surfedge < 0 ? 1 : 0;
        uint16_t vertex_index = edges[edge_index].v[vertex_slot];
        if (vertex_index >= vertexes.size())
        {
            return false;
        }

        out_points[point_index] = vertexes[vertex_index].point;
    }

    return true;
}

int FindNearestQuadCorner(Vector const& start_position, Vector const points[4])
{
    int best_index = 0;
    float best_distance_sq = FLT_MAX;
    for (int point_index = 0; point_index < 4; ++point_index)
    {
        Vector delta = points[point_index] - start_position;
        float distance_sq = delta.Dot(delta);
        if (distance_sq < best_distance_sq)
        {
            best_distance_sq = distance_sq;
            best_index = point_index;
        }
    }

    return best_index;
}

Vector BilerpVector(Vector const& p00, Vector const& p01, Vector const& p10, Vector const& p11, float s, float t)
{
    return p00 * ((1.0f - s) * (1.0f - t))
        + p01 * ((1.0f - s) * t)
        + p10 * (s * (1.0f - t))
        + p11 * (s * t);
}

void BilerpUV(float const uv00[2], float const uv01[2], float const uv10[2], float const uv11[2], float s, float t, float out_uv[2])
{
    out_uv[0] = uv00[0] * ((1.0f - s) * (1.0f - t))
        + uv01[0] * ((1.0f - s) * t)
        + uv10[0] * (s * (1.0f - t))
        + uv11[0] * (s * t);
    out_uv[1] = uv00[1] * ((1.0f - s) * (1.0f - t))
        + uv01[1] * ((1.0f - s) * t)
        + uv10[1] * (s * (1.0f - t))
        + uv11[1] * (s * t);
}

struct BspLoadData
{
    std::vector<dvertex_t> vertexes;
    std::vector<dedge_t> edges;
    std::vector<int32_t> surfedges;
    std::vector<dface_t> faces;
    // Smoothed vertex normals (LUMP_VERTNORMALS), indexed per face vertex from the face's
    // first entry in LUMP_VERTNORMALINDICES, as the engine's MSurf_FirstVertNormal.
    std::vector<Vector> vertnormals;
    std::vector<uint16_t> vertnormalindices;
    std::vector<uint32_t> face_first_vertnormal;
    std::vector<dmodel_t> models;
    std::vector<texinfo_t> texinfo;
    std::vector<dtexdata_t> texdata;
    std::vector<ddispinfo_t> dispinfo;
    std::vector<CDispVert> dispverts;
    std::vector<CDispTri> disptris;
    std::vector<ColorRGBExp32> lighting;
    std::vector<ColorRGBExp32> no_sun_lighting, bounce_lighting;
    std::vector<int32_t> texdata_string_table;
    std::vector<char> texdata_string_data;
    std::vector<dplane_t> planes;
    std::vector<doverlay_t> overlays;
};

std::array<std::string, 3> GetBspFilesystemCandidates(char const* filename)
{
    std::string requested_name = filename ? filename : "";
    std::replace(requested_name.begin(), requested_name.end(), '\\', '/');

    std::array<std::string, 3> candidates = {};
    candidates[0] = requested_name;

    if (!requested_name.empty() && requested_name.find('/') == std::string::npos)
    {
        candidates[1] = "maps/" + requested_name;
    }

    if (!requested_name.empty() && requested_name.find(".bsp") == std::string::npos)
    {
        if (requested_name.find('/') == std::string::npos)
        {
            candidates[2] = "maps/" + requested_name + ".bsp";
        }
        else if (candidates[1].empty())
        {
            candidates[2] = requested_name + ".bsp";
        }
    }

    return candidates;
}

bool ReadBspFileBytes(char const* filename, CUtlBuffer& out_buffer, std::string& path)
{
    out_buffer.Clear();

    if (!g_pFullFileSystem || !filename || filename[0] == '\0')
    {
        return false;
    }

    for (std::string const& candidate : GetBspFilesystemCandidates(filename))
    {
        if (candidate.empty())
        {
            continue;
        }

        if (g_pFullFileSystem->ReadFile(candidate.c_str(), "GAME", out_buffer))
        {
            path = candidate;
            return true;
        }
    }

    return false;
}

bool LoadBspHeader(uint8_t const* file_data, size_t file_size, dheader_t& out_header)
{
    if (!file_data || file_size < sizeof(dheader_t))
    {
        return false;
    }

    std::memcpy(&out_header, file_data, sizeof(dheader_t));

    if (out_header.ident != IDBSPHEADER)
    {
        return false;
    }

    return out_header.version >= MINBSPVERSION && out_header.version <= BSPVERSION;
}

bool LoadBspGeometryLumps(uint8_t const* file_data, size_t file_size, dheader_t const& header, BspLoadData& out_data)
{
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_VERTEXES], out_data.vertexes)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_EDGES], out_data.edges)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_SURFEDGES], out_data.surfedges)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_FACES], out_data.faces)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_VERTNORMALS], out_data.vertnormals)
        || !ReadLump(file_data, file_size, header.lumps[LUMP_VERTNORMALINDICES], out_data.vertnormalindices))
    {
        out_data.vertnormals.clear();
        out_data.vertnormalindices.clear();
    }
    out_data.face_first_vertnormal.resize(out_data.faces.size());
    uint32_t first_vertnormal = 0;
    for (size_t i = 0; i < out_data.faces.size(); ++i)
    {
        out_data.face_first_vertnormal[i] = first_vertnormal;
        first_vertnormal += static_cast<uint32_t>((std::max)(out_data.faces[i].numedges, short(0)));
    }
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_MODELS], out_data.models)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_PLANES], out_data.planes)) return false;
    // Overlays are optional: a failed read only drops them.
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_OVERLAYS], out_data.overlays))
        out_data.overlays.clear();
    return true;
}

bool LoadBspMaterialLumps(uint8_t const* file_data, size_t file_size, dheader_t const& header, BspLoadData& out_data)
{
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_TEXINFO], out_data.texinfo)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_TEXDATA], out_data.texdata)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_TEXDATA_STRING_TABLE], out_data.texdata_string_table)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_TEXDATA_STRING_DATA], out_data.texdata_string_data)) return false;
    return true;
}

bool LoadBspDisplacementLumps(uint8_t const* file_data, size_t file_size, dheader_t const& header, BspLoadData& out_data)
{
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_DISPINFO], out_data.dispinfo)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_DISP_VERTS], out_data.dispverts)) return false;
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_DISP_TRIS], out_data.disptris)) return false;
    return true;
}

static_assert(LocalSource::kSurface == emit_surface && LocalSource::kPoint == emit_point
    && LocalSource::kSpot == emit_spotlight, "LocalSource types follow emittype_t");
static_assert(LightmapAtlas::kStaticDepthRecordWords == rtlight::depthStride, "RTLM depth record layout");

// The runtime radius of each local source from the fade of its depth record (rtlight::RuntimeRadius).
static void SetRuntimeRadii(LightmapAtlas& atlas)
{
    auto const& data = atlas.static_depths;
    for (auto& light : atlas.local_sources)
    {
        light.runtime_radius = 0.0f;
        size_t const record = size_t(rtlight::depthStride) * light.id;
        if (record + rtlight::depthStride > data.size())
            continue;
        float fade[3];
        std::memcpy(fade, data.data() + record + 2, sizeof(fade));
        light.runtime_radius = rtlight::RuntimeRadius(light.type, (std::max)({light.intensity.x, light.intensity.y,
            light.intensity.z}), light.attenuation.x, light.attenuation.y, light.attenuation.z, fade[0], fade[1],
            fade[2]);
    }
}

bool LoadBspLightingLumps(uint8_t const* file_data, size_t file_size, dheader_t const& header,
    BspLoadData& out_data, LightmapAtlas& atlas)
{
    if (!ReadLump(file_data, file_size, header.lumps[LUMP_LIGHTING], out_data.lighting)) return false;
    bool const prefer_hdr = g_pMaterialSystemHardwareConfig && g_pMaterialSystemHardwareConfig->GetHDREnabled();
    if (prefer_hdr || out_data.lighting.empty())
    {
        std::vector<ColorRGBExp32> hdr_lighting;
        std::vector<dface_t> hdr_faces;
        if (!ReadLump(file_data, file_size, header.lumps[LUMP_LIGHTING_HDR], hdr_lighting)) return false;
        if (!ReadLump(file_data, file_size, header.lumps[LUMP_FACES_HDR], hdr_faces)) return false;
        if (!hdr_lighting.empty() && hdr_faces.size() == out_data.faces.size())
        {
            out_data.faces.swap(hdr_faces);
            out_data.lighting.swap(hdr_lighting);
            atlas.hdr = true;
        }
    }
    // Keep exactly vrad_rt's indexing, including style-zero sky and sun entries.
    std::vector<dworldlight_t> world;
    if (ReadLump(file_data, file_size, header.lumps[atlas.hdr ? LUMP_WORLDLIGHTS_HDR : LUMP_WORLDLIGHTS], world))
    {
        for (auto const& light : world)
        {
            if (light.style != 0) continue;
            uint32_t id = ++atlas.world_light_count;
            if (light.type != emit_point && light.type != emit_spotlight && light.type != emit_surface) continue;
            float peak = (std::max)({light.intensity.x, light.intensity.y, light.intensity.z});
            if (!(peak > 0) || !light.origin.IsValid() || !light.normal.IsValid()) continue;
            // VRAD uses _distance for the model light cache. The dynamic
            // shadow frustum is tightened to the static depth cube at upload.
            float radius = 65536.f;
            float q = light.type == emit_surface ? 1.f : light.quadratic_attn;
            atlas.local_sources.push_back({light.origin, light.normal, radius, light.stopdot2,
                peak / (std::max)(1.f, light.constant_attn + 128.f * light.linear_attn + 16384.f*q),
                uint32_t(light.type), id, light.intensity,
                Vector(light.constant_attn,light.linear_attn,light.quadratic_attn), light.stopdot, light.exponent,
                uint32_t((light.flags & DWL_FLAGS_INAMBIENTCUBE) != 0)});
        }
    }
    atlas.requested_mode = RequestedLightmaps();
    atlas.autobake_requested = ShouldBakeShadows();
    atlas.leaf_ambient.clear();
    lump_t const& leaf_lump = header.lumps[LUMP_LEAFS];
    uint32_t const leaf_count = uint32_t(leaf_lump.filelen
        / (leaf_lump.version == 0 ? sizeof(dleaf_version_0_t) : sizeof(dleaf_t)));
    auto load = [&](rtlight::Mode mode, std::vector<ColorRGBExp32>& target)
    {
        std::string path = atlas.source_path.substr(0, atlas.source_path.rfind('.')) + rtlight::Suffix(mode, atlas.hdr);
        CUtlBuffer data(0, 0, CUtlBuffer::READ_ONLY);
        size_t bytes = out_data.lighting.size() * sizeof(ColorRGBExp32);
        if (g_pFullFileSystem->Size(path.c_str(), "GAME") == bytes + sizeof(rtlight::Header)
            && g_pFullFileSystem->ReadFile(path.c_str(), "GAME", data)
            && rtlight::Load(data.Base(), data.TellPut(), rtlight::FileMode(mode, atlas.hdr), atlas.source_hash,
                target.data(), bytes))
        {
            Msg("RenderNext lightmaps: loaded %s (%u bytes)\n", path.c_str(), static_cast<unsigned>(bytes));
            return true;
        }
        return false;
    };
    if (atlas.requested_mode != 0)
    {
        auto mode = atlas.requested_mode == 3 ? rtlight::Mode::Full : static_cast<rtlight::Mode>(atlas.requested_mode);
        bool const loaded = load(mode, out_data.lighting);
        if (mode == rtlight::Mode::Full && !out_data.lighting.empty())
        {
            // A manual pair always wins. Never mix a manually baked Full with
            // an automatically generated NoSun (their indirect light may differ).
            auto& no_sun = out_data.no_sun_lighting;
            no_sun.resize(out_data.lighting.size());
            auto& bounce = out_data.bounce_lighting;
            bounce.resize(out_data.lighting.size());
            if (loaded && load(rtlight::Mode::NoSun, no_sun))
            {
                auto path = atlas.source_path.substr(0, atlas.source_path.rfind('.'))
                    + rtlight::Suffix(rtlight::Mode::Depth, atlas.hdr);
                CUtlBuffer data(0, 0, CUtlBuffer::READ_ONLY);
                if (load(rtlight::Mode::BounceSky, bounce)
                    && g_pFullFileSystem->Size(path.c_str(), "GAME") <= rtlight::maxDepthBytes
                    && g_pFullFileSystem->ReadFile(path.c_str(), "GAME", data)
                    && rtlight::LoadDepth(data.Base(), data.TellPut(), atlas.hdr, atlas.source_hash,
                        bounce.data(), bounce.size()*sizeof(ColorRGBExp32), atlas.static_depths))
                {
                    // A manual pair's leaf ambient lighting is optional: without it, the BSP's.
                    auto ambient_path = atlas.source_path.substr(0, atlas.source_path.rfind('.'))
                        + rtlight::Suffix(rtlight::Mode::Ambient, atlas.hdr);
                    CUtlBuffer ambient(0, 0, CUtlBuffer::READ_ONLY);
                    if (g_pFullFileSystem->Size(ambient_path.c_str(), "GAME") <= rtlight::maxAmbientBytes
                        && g_pFullFileSystem->ReadFile(ambient_path.c_str(), "GAME", ambient)
                        && !rtlight::LoadAmbient(ambient.Base(), ambient.TellPut(), atlas.hdr, atlas.source_hash,
                            leaf_count, atlas.leaf_ambient))
                        Warning("RenderNext lightmaps: invalid %s, using the BSP's leaf ambient lighting.\n",
                            ambient_path.c_str());
                    return true;
                }
                bounce.clear();
                Msg("RenderNext: manual pair without matching per-light depths, using baked local lighting.\n");
                return true;
            }
            if (loaded && g_rebake_rays > 0)
                Warning("bakemap: the lightmaps next to the BSP win over the bake, remove them first.\n");
            int suns = 0;
            bool unsupported = false;
            for (auto const& light : world)
                if (light.type == emit_skylight)
                {
                    ++suns;
                    unsupported |= light.style != 0 || light.normal.LengthSqr() < 1e-10f;
                }
            bool const rebake = g_rebake_rays > 0;
            bool const supported = !unsupported && (suns == 1 || (suns == 0 && !atlas.local_sources.empty()));
            if (rebake && !supported)
                Warning("bakemap: vrad_rt supports one static sun, or no sun and local lights.\n");
            bool bake = (atlas.autobake_requested || rebake) && supported;
            // The light editor's changes go to vrad_rt in a copy of the BSP with them in its
            // WORLDLIGHTS lump. The copy's hash keys the cache, apart from the map's own bake.
            lump_t const& lights_lump = header.lumps[atlas.hdr ? LUMP_WORLDLIGHTS_HDR : LUMP_WORLDLIGHTS];
            std::vector<dworldlight_t> edited;
            std::vector<uint8_t> edited_bsp;
            uint8_t const* bake_data = file_data;
            uint64_t bake_hash = atlas.source_hash;
            if (lights_lump.fileofs > 0 && size_t(lights_lump.fileofs) + size_t(lights_lump.filelen) <= file_size
                && GetEditedWorldLights(file_data + lights_lump.fileofs, size_t(lights_lump.filelen), edited))
            {
                edited_bsp.assign(file_data, file_data + file_size);
                std::memcpy(edited_bsp.data() + lights_lump.fileofs, edited.data(), size_t(lights_lump.filelen));
                bake_data = edited_bsp.data();
                bake_hash = rtlight::Hash(bake_data, file_size);
                Msg("RenderNext lightmaps: with the light editor's changes.\n");
            }
            auto load_or_bake = [&](uint8_t const* data, uint64_t hash, bool allow_bake)
            {
                return LoadOrBakeShadowLightmaps(engine->GetGameDirectory(), hash, atlas.hdr, data, file_size,
                    out_data.lighting.size() * sizeof(ColorRGBExp32), out_data.lighting.data(), no_sun.data(),
                    allow_bake, rebake ? g_rebake_rays : r_dynamic_shadows_bake_rays.GetInt(),
                    bounce.data(), atlas.static_depths, leaf_count, atlas.leaf_ambient, rebake && allow_bake);
            };
            // Without a bake of the changes, the map's own lightmaps are better than none.
            if ((!loaded || r_dynamic_shadows.GetBool() || rebake) && engine
                && (load_or_bake(bake_data, bake_hash, bake)
                    || (bake_data != file_data && !bake && load_or_bake(file_data, atlas.source_hash, false))))
            {
                g_rebake_done = rebake && bake;
                return true;
            }
            no_sun.clear();
            bounce.clear();
        }
        if (loaded) return true;
        if (atlas.requested_mode != 3)
            Warning("RenderNext lightmaps: missing or invalid RTLM, using BSP.\n");
    }
    Msg("RenderNext lightmaps: %s BSP %s\n", atlas.hdr ? "HDR" : "LDR", atlas.source_path.c_str());
    return true;
}

using LightmapLayerSink = std::function<void(int layer, std::vector<uint16_t>& pixels)>;

std::vector<PackedLightmapRect> BuildLightmapAtlas(BspLoadData const& bsp, LightmapAtlas& atlas,
    MirroredBuffer<FaceLightmap>& lightmaps, LightmapLayerSink const& sink = {})
{
    constexpr int kMaxAtlasDimension = 16384;
    constexpr int kAtlasWidth = 4096;
    std::vector<PackedLightmapRect> rects(bsp.faces.size());
    lightmaps.Append(FaceLightmap{});
    int cursor_x = 1, cursor_y = 0, row_height = 1;

    for (size_t i = 0; i < bsp.faces.size(); ++i)
    {
        dface_t const& face = bsp.faces[i];
        if (face.lightofs < 0 || face.lightofs % sizeof(ColorRGBExp32) != 0
            || face.texinfo < 0 || static_cast<size_t>(face.texinfo) >= bsp.texinfo.size()
            || face.styles[0] == 255)
            continue;

        int luxels_x = face.m_LightmapTextureSizeInLuxels[0];
        int luxels_y = face.m_LightmapTextureSizeInLuxels[1];
        if (luxels_x < 0 || luxels_y < 0 || luxels_x >= kMaxAtlasDimension - 2 || luxels_y >= kMaxAtlasDimension - 2)
            continue;

        unsigned style_count = 0;
        FaceLightmap lightmap;
        for (; style_count < MAXLIGHTMAPS && face.styles[style_count] != 255; ++style_count)
        {
            unsigned const shift = style_count * 8;
            lightmap.styles = (lightmap.styles & ~(255u << shift)) | (uint32_t(face.styles[style_count]) << shift);
        }

        lightmap.samples_per_style = (bsp.texinfo[face.texinfo].flags & SURF_BUMPLIGHT) ? 4 : 1;
        size_t const sample_offset = static_cast<size_t>(face.lightofs) / sizeof(ColorRGBExp32);
        size_t const sample_count = size_t(luxels_x + 1) * (luxels_y + 1) * style_count * lightmap.samples_per_style;
        if (sample_offset > bsp.lighting.size() || sample_count > bsp.lighting.size() - sample_offset)
            continue;

        PackedLightmapRect& rect = rects[i];
        rect = PackLightmapRect((luxels_x + 3) * lightmap.samples_per_style, (luxels_y + 3) * style_count,
            kAtlasWidth, cursor_x, cursor_y, row_height, atlas.width, atlas.height);
        if (atlas.width > kMaxAtlasDimension || atlas.height > kMaxAtlasDimension)
        {
            atlas = {};
            lightmaps.Clear();
            lightmaps.Append(FaceLightmap{});
            Warning("RenderNext lightmap atlas exceeded the maximum texture dimensions.\n");
            return std::vector<PackedLightmapRect>(bsp.faces.size());
        }

        rect.lightmap_index = lightmaps.Append(lightmap).offset;
        for (unsigned style_slot = 0; style_slot < style_count; ++style_slot)
            atlas.styles.set(face.styles[style_slot]);
    }

    if (lightmaps.Size() == 1)
        return rects;

    atlas.pixel_count = size_t(atlas.width) * atlas.height * 4;
    bool const ldr = g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_NONE;
    // Pack one layer at a time. A sink uploads and releases each before the next is allocated:
    // three layers of a large map do not fit the 32-bit address space next to the BSP.
    auto pack_layer = [&](std::vector<ColorRGBExp32> const& source, std::vector<uint16_t>& layer_pixels, int layer)
    {
        layer_pixels.assign(atlas.pixel_count, EncodeLightmapComponent(1.0f));
        for (size_t i = 0; i < rects.size(); ++i)
        {
            PackedLightmapRect const& rect = rects[i];
            if (!rect.valid)
                continue;

            dface_t const& face = bsp.faces[i];
            FaceLightmap& lightmap = lightmaps.Data()[rect.lightmap_index];
            int const width = face.m_LightmapTextureSizeInLuxels[0] + 1;
            int const height = face.m_LightmapTextureSizeInLuxels[1] + 1;
            int const directions = lightmap.samples_per_style;
            int const style_count = rect.height / (height + 2);
            int const luxel_count = width * height;
            // Keep all pages linear when runtime locals can be switched on.
            // The distant solar term is recovered from Full minus NoSun.
            bool const pack_ldr = ldr && atlas.local_sources.empty() && style_count == 1 && face.styles[0] == 0;
            // 1: styled LDR. 2: full page already packed, NoSun still linear
            // so the shader can insert direct sun before the nonlinear transfer.
            lightmap.ldr_transfer = !ldr ? 0u : pack_ldr ? 2u : 1u;
            lightmap.direction_stride = float(width + 2) / atlas.width;
            lightmap.style_stride = float(height + 2) / atlas.height;

            auto pack = [&](std::vector<ColorRGBExp32> const& lighting, std::vector<uint16_t>& pixels) {
                ColorRGBExp32 const* samples = lighting.data() + face.lightofs / sizeof(ColorRGBExp32);
                // VRAD packs each style as one flat map followed by the three directional maps.
                for (int style = 0; style < style_count; ++style)
                {
                    int const base_y = rect.y + (height + 2) * style;
                    for (int y = -1; y <= height; ++y)
                    {
                        for (int x = -1; x <= width; ++x)
                        {
                            int const index = std::clamp(y, 0, height - 1) * width + std::clamp(x, 0, width - 1);
                            std::array<Vector, 4> luxels;
                            for (int direction = 0; direction < directions; ++direction)
                                luxels[direction] = DecodeLightmapLuxel(samples[index + luxel_count * direction]);
                            if (pack_ldr && layer == 0)
                                ConvertLdrLightmapLuxels(luxels, directions);
                            for (int direction = 0; direction < directions; ++direction)
                            {
                                int const base_x = rect.x + (width + 2) * direction;
                                uint16_t* pixel = pixels.data() + (size_t(base_y + y + 1) * atlas.width + base_x + x + 1) * 4;
                                for (int channel = 0; channel < 3; ++channel)
                                    pixel[channel] = EncodeLightmapComponent(luxels[direction][channel]);
                            }
                        }
                    }
                    samples += luxel_count * directions;
                }
            };
            pack(source, layer_pixels);
        }
        if (sink)
            sink(layer, layer_pixels);
    };
    pack_layer(bsp.lighting, atlas.pixels, 0);
    if (!bsp.no_sun_lighting.empty())
        pack_layer(bsp.no_sun_lighting, atlas.no_sun_pixels, 1);
    if (!bsp.bounce_lighting.empty())
        pack_layer(bsp.bounce_lighting, atlas.bounce_pixels, 2);

    return rects;
}

bool RefreshLightmapAtlas(LightmapAtlas& atlas, bool has_sun_pair)
{
    int requested = RequestedLightmaps();
    bool const bake = ShouldBakeShadows();
    // The CPU copy of NoSun is released on upload. Test the GPU texture.
    bool const retry = bake && !atlas.autobake_requested && !has_sun_pair;
    atlas.autobake_requested = bake;
    bool const rebake = g_rebake_rays > 0;
    // One attempt per bakemap: clear the request whatever the outcome.
    struct ClearRebake { ~ClearRebake() { g_rebake_rays = 0; } } clear_rebake;
    g_rebake_done = false;
    if ((atlas.requested_mode == requested && !retry && !rebake) || !atlas.pixel_count || atlas.source_path.empty())
        return false;
    // Retry only on the next change, never once per frame on an I/O failure.
    atlas.requested_mode = requested;
    CUtlBuffer file(0, 0, CUtlBuffer::READ_ONLY);
    if (!g_pFullFileSystem->ReadFile(atlas.source_path.c_str(), "GAME", file)
        || rtlight::Hash(file.Base(), file.TellPut()) != atlas.source_hash)
    {
        Warning("RenderNext lightmaps: BSP unavailable or changed, reload the map.\n");
        return false;
    }
    auto bytes = static_cast<uint8_t const*>(file.Base());
    size_t size = file.TellPut();
    dheader_t header;
    BspLoadData bsp;
    LightmapAtlas next;
    next.source_path = atlas.source_path;
    next.source_hash = atlas.source_hash;
    if (!LoadBspHeader(bytes, size, header)
        || !ReadLump(bytes, size, header.lumps[LUMP_FACES], bsp.faces)
        || !ReadLump(bytes, size, header.lumps[LUMP_TEXINFO], bsp.texinfo)
        || !LoadBspLightingLumps(bytes, size, header, bsp, next) || next.hdr != atlas.hdr)
        return false;
    // A failed bakemap keeps the lighting on screen instead of the BSP fallback.
    if (rebake && !g_rebake_done)
        return false;
    // Same BSP hash and same face lump guarantee identical UVs and descriptors.
    MirroredBuffer<FaceLightmap> temp;
    BuildLightmapAtlas(bsp, next, temp);
    if (next.width != atlas.width || next.height != atlas.height || next.pixels.size() != atlas.pixel_count)
        return false;
    atlas.pixels.swap(next.pixels);
    atlas.no_sun_pixels.swap(next.no_sun_pixels);
    atlas.bounce_pixels.swap(next.bounce_pixels);
    atlas.static_depths.swap(next.static_depths);
    atlas.leaf_ambient.swap(next.leaf_ambient);
    SetRuntimeRadii(atlas);
    return true;
}

// The leaf prefix through numleafbrushes is shared by versions 0 and 1.
// Read it before releasing the file; only the compact spatial index survives.
static std::vector<WorldPartition::Membership> BuildWorldPartition(uint8_t const* data, size_t size,
    dheader_t const& header, BspLoadData const& bsp, WorldPartition& partition)
{
    std::vector<darea_t> areas;
    std::vector<dareaportal_t> portals;
    std::vector<dnode_t> nodes;
    std::vector<uint16_t> references;
    auto const& lump = header.lumps[LUMP_LEAFS];
    size_t const stride = lump.version == 0 ? sizeof(dleaf_version_0_t) : sizeof(dleaf_t);
    if (!ReadLump(data, size, header.lumps[LUMP_AREAS], areas) || areas.size() <= 2
        || !ReadLump(data, size, header.lumps[LUMP_AREAPORTALS], portals)
        || !ReadLump(data, size, header.lumps[LUMP_NODES], nodes)
        || !ReadLump(data, size, header.lumps[LUMP_LEAFFACES], references)
        || (lump.version != 0 && lump.version != 1) || lump.fileofs <= 0 || lump.filelen <= 0
        || size_t(lump.fileofs) + size_t(lump.filelen) > size || lump.filelen % stride)
        return {};

    std::vector<dleaf_t> leaves(lump.filelen / stride);
    for (size_t i = 0; i < leaves.size(); ++i)
    {
        auto& leaf = leaves[i];
        std::memcpy(&leaf, data + lump.fileofs + i * stride, sizeof(leaf));
        if (leaf.numleaffaces && size_t(leaf.firstleafface) + leaf.numleaffaces > references.size())
            return {};
    }
    if (!partition.Build(areas, portals, nodes, bsp.planes, leaves, bsp.models[0].headnode, CONTENTS_SOLID))
        return {};

    std::vector<WorldPartition::Membership> faces(bsp.faces.size());
    for (size_t i = 0; i < leaves.size(); ++i)
    {
        auto const world = partition.LeafWorld(i);
        if (!world)
            continue;
        auto const& leaf = leaves[i];
        for (int j = 0; j < leaf.numleaffaces; ++j)
        {
            uint16_t face = references[leaf.firstleafface + j];
            if (face < faces.size())
                faces[face].Add(world);
        }
    }
    DevMsg("RenderNext: %u disconnected worlds from %u BSP areas.\n",
        unsigned(partition.Count()), unsigned(areas.size() - 1));
    return faces;
}

using ShadowBatches = std::vector<std::vector<uint32_t>>;

// VBSP removes invisible sides from the face lump. Reconstruct only solid
// world blockers for the depth pass. Never upload their editor materials.
void AppendInvisibleCasters(uint8_t const* data, size_t size, dheader_t const& header, BspLoadData const& bsp,
    std::vector<Vertex>& vertices, ShadowBatches& batches, WorldPartition const& partition)
{
    std::vector<dnode_t> nodes;
    std::vector<dbrush_t> brushes;
    std::vector<dbrushside_t> sides;
    std::vector<uint16_t> references;
    std::vector<uint8_t> leaves;
    if (!ReadLump(data,size,header.lumps[LUMP_BRUSHES],brushes) || brushes.empty()
        || !ReadLump(data,size,header.lumps[LUMP_BRUSHSIDES],sides)
        || !ReadLump(data,size,header.lumps[LUMP_LEAFBRUSHES],references)
        || !ReadLump(data,size,header.lumps[LUMP_NODES],nodes)
        || !ReadLump(data,size,header.lumps[LUMP_LEAFS],leaves))
        return;

    size_t stride = header.lumps[LUMP_LEAFS].version ? sizeof(dleaf_t) : sizeof(dleaf_version_0_t);
    std::vector<bool> used(brushes.size()), visited(nodes.size());
    std::vector<int> stack{bsp.models[0].headnode};
    while (!stack.empty())
    {
        int n = stack.back();
        stack.pop_back();
        if (n >= 0)
        {
            if (size_t(n) >= nodes.size() || visited[n]) continue;
            visited[n] = true;
            for (int child : nodes[n].children) stack.push_back(child);
            continue;
        }
        if (size_t(~n) >= leaves.size()/stride) continue;
        uint16_t range[2];
        std::memcpy(range, leaves.data()+size_t(~n)*stride+offsetof(dleaf_t, firstleafbrush), sizeof(range));
        if (size_t(range[0])+range[1] > references.size()) continue;
        for (int j = 0; j < range[1]; ++j)
        {
            auto index = references[range[0]+j];
            if (index < used.size()) used[index] = true;
        }
    }

    std::vector<Vector> poly, clipped;
    for (size_t id = 0; id < brushes.size(); ++id)
    {
        auto const& brush = brushes[id];
        if (!used[id] || !(brush.contents & MASK_OPAQUE) || brush.firstside < 0 || brush.numsides < 4
            || size_t(brush.firstside)+brush.numsides > sides.size()) continue;
        int end = brush.firstside+brush.numsides;
        // A sun ray that reaches a sky face sees the sun (VRAD's TestLine_DoesHitSky). The nodraw
        // outer sides of a sky brush would otherwise shadow the whole map in the sun's projection.
        bool sky = false;
        for (int i = brush.firstside; i < end && !sky; ++i)
            sky = sides[i].texinfo >= 0 && size_t(sides[i].texinfo) < bsp.texinfo.size()
                && (bsp.texinfo[sides[i].texinfo].flags & (SURF_SKY | SURF_SKY2D));
        if (sky) continue;

        // A solid leaf has no area. Use the whole brush's axial bounds (including
        // bevels) to find adjacent empty space, even for its outward nodraw sides.
        WorldPartition::Id world = 0;
        if (partition.Count())
        {
            Vector lo(-FLT_MAX,-FLT_MAX,-FLT_MAX), hi(FLT_MAX,FLT_MAX,FLT_MAX);
            unsigned axes = 0;
            for (int i = brush.firstside; i < end; ++i)
            {
                if (sides[i].planenum >= bsp.planes.size()) continue;
                auto const& p = bsp.planes[sides[i].planenum];
                for (int a = 0; a < 3; ++a)
                {
                    if (p.normal[a] == 1.f) { hi[a] = p.dist; axes |= 1u << a; }
                    if (p.normal[a] == -1.f) { lo[a] = -p.dist; axes |= 8u << a; }
                }
            }
            if (axes == 63)
                world = partition.ForBounds(lo.Base(), hi.Base());
        }
        auto& indices = batches[world];
        for (int i = brush.firstside; i < end; ++i)
        {
            auto const& side = sides[i];
            if (side.bevel || side.dispinfo > 0 || side.planenum >= bsp.planes.size()) continue;
            if (side.texinfo >= 0)
            {
                if (size_t(side.texinfo) >= bsp.texinfo.size()) continue;
                int flags = bsp.texinfo[side.texinfo].flags;
                if (!(flags & SURF_NODRAW) || (flags & (SURF_SKY | SURF_SKY2D | SURF_HINT | SURF_SKIP | SURF_TRIGGER)))
                    continue;
            }

            auto const& plane = bsp.planes[side.planenum];
            Vector n = plane.normal, c = n * plane.dist;
            Vector u = n.Cross(fabsf(n.z) < .9f ? Vector(0,0,1) : Vector(1,0,0)).Normalized() * 65536.f;
            Vector v = n.Cross(u);
            poly = {c-u-v,c+u-v,c+u+v,c-u+v};
            for (int j = brush.firstside; j < end && poly.size() >= 3; ++j)
            {
                if (j == i || sides[j].bevel) continue;
                if (sides[j].planenum >= bsp.planes.size()) { poly.clear(); break; }
                auto const& p = bsp.planes[sides[j].planenum];
                clipped.clear();
                Vector a = poly.back();
                float da = DotProduct(a,p.normal)-p.dist;
                for (Vector const& b : poly)
                {
                    float db = DotProduct(b,p.normal)-p.dist;
                    if ((da > 0) != (db > 0)) clipped.push_back(a+(b-a)*(da/(da-db)));
                    if (db <= 0) clipped.push_back(b);
                    a = b;
                    da = db;
                }
                poly.swap(clipped);
            }
            if (poly.size() < 3) continue;
            uint32_t first = uint32_t(vertices.size());
            for (auto const& p : poly) vertices.push_back({p,n,{0,0},{0,0}});
            for (uint32_t j = 2; j < poly.size(); ++j)
                indices.insert(indices.end(), {first,first+j-1,first+j});
        }
    }
}

struct BspGeometryBuilder
{
    BspLoadData const& bsp;
    std::vector<PackedLightmapRect> const& face_lightmap_rects;
    std::vector<Vertex>& out_vertices;
    std::vector<uint32_t>& out_indices;
    RenderScene& scene;
    gpu::DevicePtr const& device;
    gpu::CommandBuffer& cmd_buffer;
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts;
    SourceTextureManager& texture_manager;
    SourceMaterialManager& material_manager;
    LightmapAtlas const& lightmap_atlas;
    std::unordered_map<std::string, uint32_t> material_indices;

    // Triangles built for each world face (model 0), used to cut overlays and decals.
    struct FaceRange
    {
        uint32_t first_vertex = 0;
        uint32_t first_index = 0;
        uint32_t index_count = 0;
        uint32_t lightmap_index = 0;
    };
    std::vector<FaceRange> face_ranges;
    std::vector<WorldPartition::Membership> face_worlds;

    WorldPartition::Id FaceWorld(size_t index) const
    {
        return index < face_worlds.size() ? face_worlds[index].World() : 0;
    }

    // The engine divides surface texture coordinates by the material's mapping size
    // (gl_matsysiface.cpp, disp_mapload.cpp), not by the texdata size VBSP stored: materials
    // swapped since the map was compiled keep their own scale.
    std::unordered_map<int, std::pair<float, float>> uv_scales;
    void GetTextureUVScale(texinfo_t const& tex, float& out_u, float& out_v)
    {
        auto [it, inserted] = uv_scales.emplace(tex.texdata, std::pair<float, float>(1.0f, 1.0f));
        if (inserted)
        {
            dtexdata_t const& texdata = bsp.texdata[tex.texdata];
            int width = texdata.view_width;
            int height = texdata.view_height;
            char const* name = GetTexdataString(bsp.texdata_string_table, bsp.texdata_string_data, texdata.nameStringTableID);
            IMaterial* material = materials && name && name[0]
                ? materials->FindMaterial(name, TEXTURE_GROUP_WORLD, false) : nullptr;
            if (material && !material->IsErrorMaterial() && material->GetMappingWidth() > 0
                && material->GetMappingHeight() > 0)
            {
                width = material->GetMappingWidth();
                height = material->GetMappingHeight();
            }
            it->second.first = width > 0 ? 1.0f / static_cast<float>(width) : 1.0f;
            it->second.second = height > 0 ? 1.0f / static_cast<float>(height) : 1.0f;
        }
        out_u = it->second.first;
        out_v = it->second.second;
    }

    uint32_t GetTextureIndex(std::string const& material_name, dtexdata_t const& face_texdata)
    {
        (void)face_texdata;

        uint32_t texture_index = 0u;
        auto [it, inserted] = material_indices.emplace(material_name, 0u);
        if (inserted)
        {
            texture_index = material_manager.LoadMaterial(device, cmd_buffer, image_layouts, scene, texture_manager,
                material_name.c_str());
            it->second = texture_index;
        }
        else
        {
            texture_index = it->second;
        }

        return texture_index;
    }

    void BuildDisplacementGeometry(int fi, dface_t const& face, texinfo_t const& tex, uint32_t texture_index, uint32_t face_first_vertex)
    {
        if (face.dispinfo < 0 || face.dispinfo >= static_cast<int>(bsp.dispinfo.size()))
        {
            return;
        }

        ddispinfo_t const& face_dispinfo = bsp.dispinfo[face.dispinfo];
        int subdivision_count = 1 << face_dispinfo.power;
        int row_vertex_count = subdivision_count + 1;
        int disp_vertex_count = row_vertex_count * row_vertex_count;
        if (face_dispinfo.power < MIN_MAP_DISP_POWER || face_dispinfo.power > MAX_MAP_DISP_POWER)
        {
            return;
        }

        if (face_dispinfo.m_iDispVertStart < 0 || face_dispinfo.m_iDispVertStart + disp_vertex_count > static_cast<int>(bsp.dispverts.size()))
        {
            return;
        }

        Vector face_points[4];
        if (!GetFaceQuadPoints(face, bsp.surfedges, bsp.edges, bsp.vertexes, face_points))
        {
            return;
        }

        int start_corner = FindNearestQuadCorner(face_dispinfo.startPosition, face_points);
        Vector disp_points[4] = {
            face_points[start_corner],
            face_points[(start_corner + 1) % 4],
            face_points[(start_corner + 3) % 4],
            face_points[(start_corner + 2) % 4],
        };

        float uv_scale_u, uv_scale_v;
        GetTextureUVScale(tex, uv_scale_u, uv_scale_v);

        float disp_uv_corners[4][2];
        for (int point_index = 0; point_index < 4; ++point_index)
        {
            CalcUV(disp_points[point_index], tex, disp_uv_corners[point_index]);
            disp_uv_corners[point_index][0] *= uv_scale_u;
            disp_uv_corners[point_index][1] *= uv_scale_v;
        }

        PackedLightmapRect const& packed_rect = face_lightmap_rects[fi];
        int lightmap_width = face.m_LightmapTextureSizeInLuxels[0] + 1;
        int lightmap_height = face.m_LightmapTextureSizeInLuxels[1] + 1;

        struct DispVertexData
        {
            Vector position;
            Vector normal;
            float uv[2];
            float lightmap_uv[2];
            float blend_weight;
        };
        struct DispTriangle
        {
            int a;
            int b;
            int c;
        };

        std::vector<DispVertexData> disp_vertex_data(disp_vertex_count);
        std::vector<DispTriangle> disp_triangles;
        disp_triangles.reserve(subdivision_count * subdivision_count * 2);

        auto grid_index = [row_vertex_count](int x, int y)
        {
            return y * row_vertex_count + x;
        };

        auto normalize_lightmap_uv = [&](float const* face_lightmap_uv, float* out_lightmap_uv)
        {
            out_lightmap_uv[0] = 0.5f / static_cast<float>(lightmap_atlas.width);
            out_lightmap_uv[1] = 0.5f / static_cast<float>(lightmap_atlas.height);
            if (!packed_rect.valid)
            {
                return;
            }

            float s = std::clamp(face_lightmap_uv[0], 0.0f, static_cast<float>(lightmap_width - 1));
            float t = std::clamp(face_lightmap_uv[1], 0.0f, static_cast<float>(lightmap_height - 1));
            out_lightmap_uv[0] = (static_cast<float>(packed_rect.x + 1) + s + 0.5f) / static_cast<float>(lightmap_atlas.width);
            out_lightmap_uv[1] = (static_cast<float>(packed_rect.y + 1) + t + 0.5f) / static_cast<float>(lightmap_atlas.height);
        };

        for (int y = 0; y < row_vertex_count; ++y)
        {
            float t = subdivision_count > 0 ? static_cast<float>(y) / static_cast<float>(subdivision_count) : 0.0f;
            for (int x = 0; x < row_vertex_count; ++x)
            {
                float s = subdivision_count > 0 ? static_cast<float>(x) / static_cast<float>(subdivision_count) : 0.0f;
                int current_index = grid_index(x, y);
                int disp_vertex_index = face_dispinfo.m_iDispVertStart + current_index;

                Vector base_position = BilerpVector(disp_points[0], disp_points[1], disp_points[2], disp_points[3], s, t);
                CDispVert const& disp_vertex = bsp.dispverts[disp_vertex_index];
                disp_vertex_data[current_index].position = base_position + disp_vertex.m_vVector * disp_vertex.m_flDist;
                disp_vertex_data[current_index].blend_weight = std::clamp(disp_vertex.m_flAlpha / 255.0f, 0.0f, 1.0f);

                BilerpUV(disp_uv_corners[0], disp_uv_corners[1], disp_uv_corners[2], disp_uv_corners[3], s, t,
                    disp_vertex_data[current_index].uv);

                float face_lightmap_uv[2] = {
                    s * static_cast<float>(lightmap_width - 1),
                    t * static_cast<float>(lightmap_height - 1),
                };
                normalize_lightmap_uv(face_lightmap_uv, disp_vertex_data[current_index].lightmap_uv);
                disp_vertex_data[current_index].normal = Vector(0.0f, 0.0f, 0.0f);
            }
        }

        Vector base_surface_normal = (disp_points[1] - disp_points[0]).Cross(disp_points[2] - disp_points[0]);
        if (base_surface_normal.Dot(base_surface_normal) <= 0.0f)
        {
            return;
        }

        auto add_disp_triangle = [&](int a, int b, int c)
        {
            Vector triangle_normal = (disp_vertex_data[b].position - disp_vertex_data[a].position)
                .Cross(disp_vertex_data[c].position - disp_vertex_data[a].position);
            if (triangle_normal.Dot(base_surface_normal) < 0.0f)
            {
                std::swap(b, c);
                triangle_normal = (disp_vertex_data[b].position - disp_vertex_data[a].position)
                    .Cross(disp_vertex_data[c].position - disp_vertex_data[a].position);
            }

            if (triangle_normal.Dot(triangle_normal) <= 0.0f)
            {
                return;
            }

            disp_vertex_data[a].normal += triangle_normal;
            disp_vertex_data[b].normal += triangle_normal;
            disp_vertex_data[c].normal += triangle_normal;
            disp_triangles.push_back({a, b, c});
        };

        // Port of the engine's TesselateDisplacement (public/disp_tesselate.h) with every allowed
        // vertex active, which is how the engine renders displacements (no LOD): each quadtree node
        // fans around its center, and vertices that VBSP disallowed to match a coarser neighbor
        // are skipped so the edges have no T-junctions.
        auto is_active = [&](int x, int y)
        {
            int const bit = grid_index(x, y);
            return (face_dispinfo.m_AllowedVerts[bit >> 5] & (1ul << (bit & 31))) != 0;
        };
        struct WindingVert { int dx, dy; bool child; };
        static WindingVert const kWinding[] = {
            {1, -1, true}, {0, -1, false}, {-1, -1, true}, {-1, 0, false}, {-1, 1, true},
            {0, 1, false}, {1, 1, true}, {1, 0, false}, {1, -1, true},
        };
        int const power = face_dispinfo.power;
        std::function<void(int, int, int)> tesselate = [&](int node_x, int node_y, int level)
        {
            int const vert_inc = 1 << (power - level - 1);
            int const half = vert_inc >> 1;
            bool const has_children = level < power - 1;
            bool active_children[2][2] = {};
            if (has_children)
            {
                for (int cy = 0; cy < 2; ++cy)
                    for (int cx = 0; cx < 2; ++cx)
                    {
                        int const child_x = node_x + (cx ? half : -half);
                        int const child_y = node_y + (cy ? half : -half);
                        active_children[cy][cx] = is_active(child_x, child_y);
                        if (active_children[cy][cx])
                            tesselate(child_x, child_y, level + 1);
                    }
            }

            int const center = grid_index(node_x, node_y);
            int temp[2] = {};
            int cur = 0;
            for (WindingVert const& wv : kWinding)
            {
                if (wv.child && has_children && active_children[wv.dy > 0][wv.dx > 0])
                {
                    if (cur == 2)
                        add_disp_triangle(temp[0], temp[1], center);
                    cur = 0;
                    continue;
                }
                int const vx = node_x + wv.dx * vert_inc;
                int const vy = node_y + wv.dy * vert_inc;
                if (!is_active(vx, vy))
                    continue;
                temp[cur++] = grid_index(vx, vy);
                if (cur == 2)
                {
                    add_disp_triangle(temp[0], temp[1], center);
                    temp[0] = temp[1];
                    cur = 1;
                }
            }
        };
        tesselate(subdivision_count / 2, subdivision_count / 2, 0);

        for (DispVertexData& vertex_data : disp_vertex_data)
        {
            if (vertex_data.normal.Dot(vertex_data.normal) > 0.0f)
            {
                vertex_data.normal = vertex_data.normal.Normalized();
            }
            else
            {
                vertex_data.normal = base_surface_normal.Normalized();
            }

            // Flip normal. TODO: why is normal incorrect before this flip?
            vertex_data.normal *= -1.0f;
        }

        for (DispTriangle const& triangle : disp_triangles)
        {
            DispVertexData const& vertex0 = disp_vertex_data[triangle.a];
            DispVertexData const& vertex1 = disp_vertex_data[triangle.b];
            DispVertexData const& vertex2 = disp_vertex_data[triangle.c];
            uint32_t local_base_index = static_cast<uint32_t>(out_vertices.size() - face_first_vertex);
            out_vertices.push_back({vertex0.position, vertex0.normal, {vertex0.uv[0], vertex0.uv[1]},
                {vertex0.lightmap_uv[0], vertex0.lightmap_uv[1]}});
            out_vertices.push_back({vertex1.position, vertex1.normal, {vertex1.uv[0], vertex1.uv[1]},
                {vertex1.lightmap_uv[0], vertex1.lightmap_uv[1]}});
            out_vertices.push_back({vertex2.position, vertex2.normal, {vertex2.uv[0], vertex2.uv[1]},
                {vertex2.lightmap_uv[0], vertex2.lightmap_uv[1]}});
            out_vertices[out_vertices.size() - 3].blend_weight = vertex0.blend_weight;
            out_vertices[out_vertices.size() - 2].blend_weight = vertex1.blend_weight;
            out_vertices.back().blend_weight = vertex2.blend_weight;
            out_indices.push_back(local_base_index + 0);
            out_indices.push_back(local_base_index + 1);
            out_indices.push_back(local_base_index + 2);
        }
    }

    void BuildPolygonFaceGeometry(int fi, dface_t const& face, texinfo_t const& tex, uint32_t face_first_vertex)
    {
        float uv_scale_u, uv_scale_v;
        GetTextureUVScale(tex, uv_scale_u, uv_scale_v);

        const int first = face.firstedge;
        const int count = face.numedges;

        if (first < 0 || first + count > static_cast<int>(bsp.surfedges.size()))
        {
            return;
        }

        int32_t first_surfedge = bsp.surfedges[first];
        uint16_t first_index = bsp.edges[std::abs(first_surfedge)].v[(first_surfedge < 0)];

        // LightmappedGeneric and friends shade with the smoothed vertex normals vbsp wrote for the
        // face's smoothing groups; fall back to the flat normal where they are missing.
        auto vertex_normal = [&](int vertex, Vector const& fallback)
        {
            size_t const slot = static_cast<size_t>(bsp.face_first_vertnormal[fi]) + (vertex % count);
            if (slot >= bsp.vertnormalindices.size() || bsp.vertnormalindices[slot] >= bsp.vertnormals.size())
                return fallback;
            Vector normal = bsp.vertnormals[bsp.vertnormalindices[slot]];
            return normal.LengthSqr() > 0.0f ? normal : fallback;
        };

        for (int se_idx = 1; se_idx < count; ++se_idx)
        {
            int32_t surfedge = bsp.surfedges[first + se_idx];
            int32_t edge_vertex_idx = (surfedge < 0);
            uint16_t index0 = bsp.edges[std::abs(surfedge)].v[edge_vertex_idx];
            uint16_t index1 = bsp.edges[std::abs(surfedge)].v[1 - edge_vertex_idx];

            Vector v0 = bsp.vertexes[first_index].point;
            Vector v1 = bsp.vertexes[index0].point;
            Vector v2 = bsp.vertexes[index1].point;

            float uv0[2];
            CalcUV(v0, tex, &uv0[0]);
            uv0[0] *= uv_scale_u;
            uv0[1] *= uv_scale_v;
            float uv1[2];
            CalcUV(v1, tex, &uv1[0]);
            uv1[0] *= uv_scale_u;
            uv1[1] *= uv_scale_v;
            float uv2[2];
            CalcUV(v2, tex, &uv2[0]);
            uv2[0] *= uv_scale_u;
            uv2[1] *= uv_scale_v;

            float lightmap_uv0[2] = {0.5f / static_cast<float>(lightmap_atlas.width), 0.5f / static_cast<float>(lightmap_atlas.height)};
            float lightmap_uv1[2] = {lightmap_uv0[0], lightmap_uv0[1]};
            float lightmap_uv2[2] = {lightmap_uv0[0], lightmap_uv0[1]};

            PackedLightmapRect const& packed_rect = face_lightmap_rects[fi];
            if (packed_rect.valid)
            {
                int lightmap_width = face.m_LightmapTextureSizeInLuxels[0] + 1;
                int lightmap_height = face.m_LightmapTextureSizeInLuxels[1] + 1;
                float face_lightmap_uv0[2];
                float face_lightmap_uv1[2];
                float face_lightmap_uv2[2];
                CalcLightmapUV(v0, tex, face, &face_lightmap_uv0[0]);
                CalcLightmapUV(v1, tex, face, &face_lightmap_uv1[0]);
                CalcLightmapUV(v2, tex, face, &face_lightmap_uv2[0]);

                auto normalize_lightmap_uv = [&](float const* face_lightmap_uv, float* out_lightmap_uv)
                {
                    float s = std::clamp(face_lightmap_uv[0], 0.0f, static_cast<float>(lightmap_width - 1));
                    float t = std::clamp(face_lightmap_uv[1], 0.0f, static_cast<float>(lightmap_height - 1));
                    out_lightmap_uv[0] = (static_cast<float>(packed_rect.x + 1) + s + 0.5f) / static_cast<float>(lightmap_atlas.width);
                    out_lightmap_uv[1] = (static_cast<float>(packed_rect.y + 1) + t + 0.5f) / static_cast<float>(lightmap_atlas.height);
                };

                normalize_lightmap_uv(face_lightmap_uv0, lightmap_uv0);
                normalize_lightmap_uv(face_lightmap_uv1, lightmap_uv1);
                normalize_lightmap_uv(face_lightmap_uv2, lightmap_uv2);
            }

            Vector normal = (v2 - v0).Cross(v1 - v0).Normalized();

            uint32_t local_base_index = static_cast<uint32_t>(out_vertices.size() - face_first_vertex);
            out_vertices.push_back({v0, vertex_normal(0, normal), {uv0[0], uv0[1]}, {lightmap_uv0[0], lightmap_uv0[1]}});
            out_vertices.push_back({v1, vertex_normal(se_idx, normal), {uv1[0], uv1[1]}, {lightmap_uv1[0], lightmap_uv1[1]}});
            out_vertices.push_back({v2, vertex_normal(se_idx + 1, normal), {uv2[0], uv2[1]},
                {lightmap_uv2[0], lightmap_uv2[1]}});
            out_indices.push_back(local_base_index + 0);
            out_indices.push_back(local_base_index + 1);
            out_indices.push_back(local_base_index + 2);
        }
    }

    void BuildFaceGeometry(int fi, uint32_t face_first_vertex, uint32_t* out_material_index, bool is_world)
    {
        dface_t const& face = bsp.faces[fi];

        if (face.numedges < 3)
        {
            return;
        }

        if (face.texinfo < 0 || face.texinfo >= static_cast<int>(bsp.texinfo.size()))
        {
            return;
        }

        texinfo_t const& tex = bsp.texinfo[face.texinfo];
        if (tex.texdata < 0 || tex.texdata >= static_cast<int>(bsp.texdata.size()))
        {
            return;
        }

        dtexdata_t const& face_texdata = bsp.texdata[tex.texdata];
        char const* material_name_ptr =
            GetTexdataString(bsp.texdata_string_table, bsp.texdata_string_data, face_texdata.nameStringTableID);
        if (!material_name_ptr || material_name_ptr[0] == '\0')
        {
            return;
        }

        if (tex.flags & (SURF_SKY | SURF_NODRAW | SURF_HINT | SURF_SKIP | SURF_TRIGGER))
        {
            return;
        }

        std::string material_name = material_name_ptr;
        uint32_t texture_index = GetTextureIndex(material_name, face_texdata);
        Material const& material = scene.materials[texture_index];
        // The world's water surfaces are drawn as RenderInstance::kWater; brush entities keep theirs out.
        bool const water = (material.flags & Material::kWater) != 0;
        if (water ? !is_world || face.dispinfo != -1
            : (tex.flags & SURF_WARP) || (is_world && ((tex.flags & SURF_TRANS) || material.blend != Material::kOpaque)))
        {
            return;
        }
        if (out_material_index)
        {
            *out_material_index = texture_index;
        }

        size_t const first = out_vertices.size();
        if (face.dispinfo != -1)
            BuildDisplacementGeometry(fi, face, tex, texture_index, face_first_vertex);
        else
            BuildPolygonFaceGeometry(fi, face, tex, face_first_vertex);

        // Source TangentSpaceComputeBasis: keep the world basis independent
        // of the normal texture's sampling transform, including mirrored UVs.
        auto const& axes = tex.textureVecsTexelsPerWorldUnits;
        Vector const s(axes[0][0], axes[0][1], axes[0][2]);
        Vector const t(axes[1][0], axes[1][1], axes[1][2]);
        if (face.planenum >= bsp.planes.size())
            return;
        // The BSP plane already includes the face orientation.
        Vector const plane = bsp.planes[face.planenum].normal;
        float const handedness = plane.Dot(s.Cross(t)) > 0 ? 1.0f : -1.0f;
        for (size_t i = first; i < out_vertices.size(); ++i)
        {
            Vertex& v = out_vertices[i];
            Vector tangent = v.normal.Cross(t);
            if (VectorNormalize(tangent) > 1e-8f)
            {
                (tangent * -handedness).CopyToArray(v.tangent);
                v.tangent[3] = handedness;
            }
        }
    }

    template<typename TOnRangeBuilt>
    void BuildModelGeometry(dmodel_t const& model, bool is_world, TOnRangeBuilt&& on_range_built)
    {
        if (model.firstface < 0 || model.numfaces < 0 || model.firstface + model.numfaces > static_cast<int>(bsp.faces.size()))
        {
            return;
        }

        for (int face_offset = 0; face_offset < model.numfaces; ++face_offset)
        {
            uint32_t first_vertex = static_cast<uint32_t>(out_vertices.size());
            uint32_t first_index = static_cast<uint32_t>(out_indices.size());
            uint32_t material_index = 0;
            BuildFaceGeometry(model.firstface + face_offset, first_vertex, &material_index, is_world);
            uint32_t index_count = static_cast<uint32_t>(out_indices.size()) - first_index;
            if (index_count == 0)
            {
                continue;
            }

            uint32_t const lightmap_index = face_lightmap_rects[model.firstface + face_offset].lightmap_index;
            if (is_world)
            {
                face_ranges.resize(bsp.faces.size());
                face_ranges[model.firstface + face_offset] = {first_vertex, first_index, index_count, lightmap_index};
            }
            on_range_built(model.firstface + face_offset, first_vertex, first_index, index_count, material_index, lightmap_index);
        }
    }

    void BuildWorldGeometry(uint8_t const* data, size_t size, dheader_t const& header)
    {
        // Keep the single depth draw per world, including invisible casters.
        // Batch zero contains only unassigned or shared geometry.
        ShadowBatches batches(scene.partition.Count() + 1);
        uint32_t opaque_material = UINT32_MAX;
        BuildModelGeometry(bsp.models[0], true, [&](int face, uint32_t first_vertex, uint32_t first_index, uint32_t index_count, uint32_t material_index, uint32_t lightmap_index)
        {
            uint32_t id = AddRenderInstance(scene.instances, first_vertex, first_index, index_count, material_index, 0, lightmap_index);
            auto world = FaceWorld(face);
            if (scene.partition.Count() && bsp.faces[face].dispinfo != -1)
            {
                // VBSP emits displacements separately from LEAFFACES.
                Vector lo = out_vertices[first_vertex].pos, hi = lo;
                for (size_t j = first_vertex + 1; j < out_vertices.size(); ++j)
                {
                    lo = lo.Min(out_vertices[j].pos);
                    hi = hi.Max(out_vertices[j].pos);
                }
                world = scene.partition.ForBounds(lo.Base(), hi.Base());
                face_worlds[face].Add(world);
                world = FaceWorld(face);
            }
            scene.SetInstanceWorld(id, world);
            if (scene.materials[material_index].flags & Material::kWater)
            {
                scene.instances.Data()[id].is_visible = RenderInstance::kWater;
                return;
            }
            // VBSP gives $translucent brushes window contents, which VRAD lets light through
            // (MASK_OPAQUE): they stay out of the depth batch like alpha-tested faces.
            if (scene.materials[material_index].alpha_test || scene.materials[material_index].blend != Material::kOpaque)
                return;
            scene.instances.Data()[id].is_visible = RenderInstance::kColorOnly;
            opaque_material = material_index;
            for (uint32_t j = 0; j < index_count; ++j)
                batches[world].push_back(first_vertex + out_indices[first_index+j]);
        });
        AppendInvisibleCasters(data, size, header, bsp, out_vertices, batches, scene.partition);
        CollectSkyTriangles();
        for (WorldPartition::Id world = 0; world < batches.size(); ++world)
        {
            auto const& opaque = batches[world];
            if (opaque.empty())
                continue;
            if (opaque_material == UINT32_MAX)
                opaque_material = scene.materials.Append(Material{}).offset;
            uint32_t id = AddRenderInstance(scene.instances, 0, uint32_t(out_indices.size()),
                uint32_t(opaque.size()), opaque_material, 0, 0);
            scene.SetInstanceWorld(id, world);
            scene.instances.Data()[id].is_visible = RenderInstance::kShadowOnly;
            out_indices.insert(out_indices.end(),opaque.begin(),opaque.end());
        }
    }

    // Sky faces are not drawn, but ray traced sun visibility stops at them like VRAD's sky test.
    void CollectSkyTriangles()
    {
        dmodel_t const& world = bsp.models[0];
        if (world.firstface < 0 || size_t(world.firstface) + size_t(world.numfaces) > bsp.faces.size())
            return;
        std::vector<Vector> polygon;
        for (int i = world.firstface; i < world.firstface + world.numfaces; ++i)
        {
            dface_t const& face = bsp.faces[i];
            if (face.texinfo < 0 || size_t(face.texinfo) >= bsp.texinfo.size()
                || !(bsp.texinfo[face.texinfo].flags & (SURF_SKY | SURF_SKY2D)))
                continue;
            if (face.firstedge < 0 || size_t(face.firstedge) + size_t(face.numedges) > bsp.surfedges.size())
                continue;
            polygon.clear();
            for (int e = 0; e < face.numedges; ++e)
            {
                int32_t const surfedge = bsp.surfedges[face.firstedge + e];
                size_t const edge = size_t(surfedge >= 0 ? surfedge : -surfedge);
                if (edge >= bsp.edges.size())
                    break;
                uint16_t const vertex = bsp.edges[edge].v[surfedge >= 0 ? 0 : 1];
                if (vertex >= bsp.vertexes.size())
                    break;
                polygon.push_back(bsp.vertexes[vertex].point);
            }
            if (polygon.size() != size_t(face.numedges))
                continue;
            for (size_t v = 2; v < polygon.size(); ++v)
            {
                scene.sky_triangles.insert(scene.sky_triangles.end(), {polygon[0], polygon[v - 1], polygon[v]});
                scene.sky_worlds.push_back(FaceWorld(i));
            }
        }
    }

    // Port of the engine's overlay fragments: each listed face is projected into the overlay plane,
    // clipped to the overlay quad and textured by the quad's bilinear parameterization, whose
    // corners carry (U0,V0), (U0,V1), (U1,V1), (U1,V0).
    void BuildOverlays()
    {
        std::vector<uint32_t> order(bsp.overlays.size());
        for (uint32_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b)
        {
            return bsp.overlays[a].GetRenderOrder() < bsp.overlays[b].GetRenderOrder();
        });

        std::vector<DecalClipVertex> polygon;
        std::vector<DecalClipVertex> scratch;
        for (uint32_t overlay_index : order)
        {
            doverlay_t const& overlay = bsp.overlays[overlay_index];
            if (overlay.nTexInfo < 0 || overlay.nTexInfo >= static_cast<int>(bsp.texinfo.size()))
                continue;
            texinfo_t const& tex = bsp.texinfo[overlay.nTexInfo];
            if (tex.texdata < 0 || tex.texdata >= static_cast<int>(bsp.texdata.size()))
                continue;
            dtexdata_t const& texdata = bsp.texdata[tex.texdata];
            char const* material_name = GetTexdataString(bsp.texdata_string_table, bsp.texdata_string_data,
                texdata.nameStringTableID);
            if (!material_name || !material_name[0])
                continue;
            uint32_t const material_index = GetTextureIndex(material_name, texdata);

            Vector const basis_u(overlay.vecUVPoints[0].z, overlay.vecUVPoints[1].z, overlay.vecUVPoints[2].z);
            Vector const& basis_normal = overlay.vecBasisNormal;
            Vector basis_v = basis_normal.Cross(basis_u);
            if (overlay.vecUVPoints[3].z == 1.0f)
                basis_v = -basis_v;

            Vector2D quad[4];
            for (int i = 0; i < 4; ++i)
                quad[i].Init(overlay.vecUVPoints[i].x, overlay.vecUVPoints[i].y);
            float area = 0.0f;
            for (int i = 0; i < 4; ++i)
                area += quad[i].x * quad[(i + 1) % 4].y - quad[(i + 1) % 4].x * quad[i].y;
            if (std::fabs(area) < 1e-4f)
                continue;
            float const winding = area > 0.0f ? 1.0f : -1.0f;

            int const face_count = (std::min)(static_cast<int>(overlay.GetFaceCount()), OVERLAY_BSP_FACE_COUNT);
            for (int face_slot = 0; face_slot < face_count; ++face_slot)
            {
                int const face_index = overlay.aFaces[face_slot];
                if (face_index < 0 || face_index >= static_cast<int>(face_ranges.size()))
                    continue;
                FaceRange const& range = face_ranges[face_index];
                if (range.index_count == 0)
                    continue;

                uint32_t const first_vertex = static_cast<uint32_t>(out_vertices.size());
                uint32_t const first_index = static_cast<uint32_t>(out_indices.size());
                for (uint32_t tri = 0; tri + 2 < range.index_count; tri += 3)
                {
                    polygon.clear();
                    for (int corner = 0; corner < 3; ++corner)
                    {
                        DecalClipVertex v;
                        v.vertex = out_vertices[range.first_vertex + out_indices[range.first_index + tri + corner]];
                        Vector const offset = v.vertex.pos - overlay.vecOrigin;
                        v.x = DotProduct(offset, basis_u);
                        v.y = DotProduct(offset, basis_v);
                        polygon.push_back(v);
                    }
                    for (int edge = 0; edge < 4 && polygon.size() >= 3; ++edge)
                    {
                        Vector2D const& a = quad[edge];
                        Vector2D const& b = quad[(edge + 1) % 4];
                        float const nx = -(b.y - a.y) * winding;
                        float const ny = (b.x - a.x) * winding;
                        ClipDecalPolygon(polygon, nx, ny, -(nx * a.x + ny * a.y), scratch);
                    }
                    for (DecalClipVertex& v : polygon)
                    {
                        Vector2D const st = InverseBilinear(quad, Vector2D(v.x, v.y));
                        v.vertex.uv[0] = overlay.flU[0] + (overlay.flU[1] - overlay.flU[0]) * st.x;
                        v.vertex.uv[1] = overlay.flV[0] + (overlay.flV[1] - overlay.flV[0]) * st.y;
                        v.vertex.blend_weight = 0.0f;
                    }
                    EmitDecalPolygon(polygon, first_vertex, out_vertices, out_indices);
                }

                uint32_t const index_count = static_cast<uint32_t>(out_indices.size()) - first_index;
                if (index_count == 0)
                    continue;
                uint32_t instance = AddRenderInstance(scene.instances, first_vertex, first_index, index_count,
                    material_index, 0, range.lightmap_index);
                scene.SetInstanceWorld(instance, FaceWorld(face_index));
                scene.instances.Data()[instance].is_visible = RenderInstance::kDecal;
            }
        }
    }

    // Parameters (s, t) of p in the bilinear patch
    // P(s, t) = (1-s)(1-t) q0 + (1-s) t q1 + s t q2 + s (1-t) q3.
    static Vector2D InverseBilinear(Vector2D const quad[4], Vector2D const& p)
    {
        auto cross = [](Vector2D const& a, Vector2D const& b) { return a.x * b.y - a.y * b.x; };
        Vector2D const e = quad[3] - quad[0];
        Vector2D const f = quad[1] - quad[0];
        Vector2D const g = quad[0] - quad[3] + quad[2] - quad[1];
        Vector2D const h = p - quad[0];
        float const k2 = cross(g, f);
        float const k1 = cross(e, f) + cross(h, g);
        float const k0 = cross(h, e);
        auto solve_s = [&](float t)
        {
            float const dx = e.x + g.x * t;
            float const dy = e.y + g.y * t;
            return std::fabs(dx) > std::fabs(dy) ? (h.x - f.x * t) / dx : (h.y - f.y * t) / dy;
        };
        if (std::fabs(k2) < 1e-6f * (std::max)(std::fabs(k1), 1e-6f))
        {
            float const t = std::fabs(k1) > 1e-12f ? -k0 / k1 : 0.0f;
            return Vector2D(solve_s(t), t);
        }
        float const w = std::sqrt((std::max)(k1 * k1 - 4.0f * k0 * k2, 0.0f));
        float t = (-k1 - w) / (2.0f * k2);
        float s = solve_s(t);
        if (s < -1e-3f || s > 1.001f || t < -1e-3f || t > 1.001f)
        {
            t = (-k1 + w) / (2.0f * k2);
            s = solve_s(t);
        }
        return Vector2D(s, t);
    }

    void CollectDecalSurfaces(std::vector<DecalSurface>& out_surfaces) const
    {
        for (size_t face_index = 0; face_index < face_ranges.size(); ++face_index)
        {
            FaceRange const& range = face_ranges[face_index];
            if (range.index_count == 0)
                continue;
            dface_t const& face = bsp.faces[face_index];
            if (bsp.texinfo[face.texinfo].flags & SURF_NODECALS)
                continue;
            if (face.planenum >= bsp.planes.size())
                continue;
            DecalSurface surface;
            surface.world = FaceWorld(face_index);
            surface.first_vertex = range.first_vertex;
            surface.first_index = range.first_index;
            surface.index_count = range.index_count;
            surface.lightmap_index = range.lightmap_index;
            surface.normal = bsp.planes[face.planenum].normal;
            surface.plane_dist = bsp.planes[face.planenum].dist;
            surface.displacement = face.dispinfo != -1;
            surface.mins.Init(FLT_MAX, FLT_MAX, FLT_MAX);
            surface.maxs.Init(-FLT_MAX, -FLT_MAX, -FLT_MAX);
            for (uint32_t i = 0; i < range.index_count; ++i)
            {
                Vector const& p = out_vertices[range.first_vertex + out_indices[range.first_index + i]].pos;
                surface.mins = surface.mins.Min(p);
                surface.maxs = surface.maxs.Max(p);
            }
            out_surfaces.push_back(surface);
        }
    }

    void BuildBrushModelGeometry(int submodel_index, std::vector<BrushModelSourceRange>& out_brush_model_ranges)
    {
        // Use one base vertex for the entire brush. Its opaque ranges can
        // then be submitted as a single depth draw while color and RT keep
        // the per-face material, lightmap and triangle records.
        uint32_t base = uint32_t(out_vertices.size());
        BuildModelGeometry(bsp.models[submodel_index], false, [&](int, uint32_t first_vertex, uint32_t first_index, uint32_t index_count, uint32_t material_index, uint32_t lightmap_index)
        {
            for (uint32_t j = 0; j < index_count; ++j)
                out_indices[first_index + j] += first_vertex - base;
            out_brush_model_ranges.push_back({submodel_index, base, first_index, index_count, material_index, lightmap_index});
        });
    }
};

static void ReadStaticProps(uint8_t const* bsp_bytes, size_t bsp_size, dheader_t const& hdr,
    WorldPartition const& partition, std::vector<StaticPropInstance>& out_static_props)
{
    lump_t const& game_lump = hdr.lumps[LUMP_GAME_LUMP];
    if (game_lump.fileofs <= 0 || game_lump.filelen <= 0)
    {
        return;
    }
    if (static_cast<size_t>(game_lump.fileofs) + static_cast<size_t>(game_lump.filelen) > bsp_size)
    {
        return;
    }

    std::vector<uint8_t> game_lump_bytes(static_cast<size_t>(game_lump.filelen));
    std::memcpy(game_lump_bytes.data(), bsp_bytes + game_lump.fileofs, game_lump_bytes.size());

    if (game_lump_bytes.size() < sizeof(dgamelumpheader_t))
    {
        return;
    }

    dgamelumpheader_t const* game_lump_header = reinterpret_cast<dgamelumpheader_t const*>(game_lump_bytes.data());
    size_t directory_bytes = sizeof(dgamelumpheader_t) + static_cast<size_t>(game_lump_header->lumpCount) * sizeof(dgamelump_t);
    if (directory_bytes > game_lump_bytes.size())
    {
        return;
    }

    dgamelump_t const* game_lump_directory =
        reinterpret_cast<dgamelump_t const*>(game_lump_bytes.data() + sizeof(dgamelumpheader_t));

    dgamelump_t const* static_prop_lump_info = nullptr;
    for (int lump_index = 0; lump_index < game_lump_header->lumpCount; ++lump_index)
    {
        if (game_lump_directory[lump_index].id == GAMELUMP_STATIC_PROPS)
        {
            static_prop_lump_info = &game_lump_directory[lump_index];
            break;
        }
    }

    if (!static_prop_lump_info)
    {
        return;
    }

    if (static_prop_lump_info->version < 4 || static_prop_lump_info->version > GAMELUMP_STATIC_PROPS_VERSION)
    {
        return;
    }

    if (static_prop_lump_info->fileofs < 0 || static_prop_lump_info->filelen <= 0)
    {
        return;
    }

    if (static_cast<size_t>(static_prop_lump_info->fileofs) + static_cast<size_t>(static_prop_lump_info->filelen) > bsp_size)
    {
        return;
    }
    uint8_t const* cursor = bsp_bytes + static_prop_lump_info->fileofs;
    uint8_t const* end = cursor + static_prop_lump_info->filelen;

    auto read_int = [&](int& out_value) -> bool
    {
        if (size_t(end - cursor) < sizeof(int))
        {
            return false;
        }

        std::memcpy(&out_value, cursor, sizeof(int));
        cursor += sizeof(int);
        return true;
    };

    auto read_bytes = [&](void* out_data, size_t size) -> bool
    {
        if (size > size_t(end - cursor))
        {
            return false;
        }

        std::memcpy(out_data, cursor, size);
        cursor += size;
        return true;
    };

    int dict_count = 0;
    if (!read_int(dict_count) || dict_count < 0 || size_t(dict_count) > size_t(end - cursor) / sizeof(StaticPropDictLump_t))
    {
        return;
    }

    std::vector<StaticPropDictLump_t> dict_entries(static_cast<size_t>(dict_count));
    if (!dict_entries.empty() && !read_bytes(dict_entries.data(), dict_entries.size() * sizeof(StaticPropDictLump_t)))
    {
        return;
    }

    int leaf_count = 0;
    if (!read_int(leaf_count) || leaf_count < 0 || size_t(leaf_count) > size_t(end - cursor) / sizeof(StaticPropLeafLump_t))
    {
        return;
    }

    size_t leaf_bytes = static_cast<size_t>(leaf_count) * sizeof(StaticPropLeafLump_t);
    if (cursor + leaf_bytes > end)
    {
        return;
    }
    auto const* prop_leaves = cursor;
    cursor += leaf_bytes;

    int prop_count = 0;
    if (!read_int(prop_count) || prop_count < 0 || size_t(prop_count) > size_t(end - cursor) / sizeof(StaticPropLumpV4_t))
    {
        return;
    }

    out_static_props.reserve(static_cast<size_t>(prop_count));
    for (int prop_index = 0; prop_index < prop_count; ++prop_index)
    {
        StaticPropInstance instance;
        instance.index = prop_index;
        unsigned short prop_type = 0;

        auto unpack = [&](auto const& data)
        {
            prop_type = data.m_PropType;
            instance.origin = data.m_Origin;
            instance.angles = data.m_Angles;
            instance.skin = data.m_Skin;
            instance.flags = data.m_Flags;
            instance.lighting_origin = data.m_LightingOrigin;
            if (partition.Count() && int(data.m_FirstLeaf) + data.m_LeafCount <= leaf_count)
            {
                WorldPartition::Membership worlds;
                for (int j = 0; j < data.m_LeafCount; ++j)
                {
                    StaticPropLeafLump_t ref;
                    std::memcpy(&ref, prop_leaves + (data.m_FirstLeaf + j) * sizeof(ref), sizeof(ref));
                    worlds.Add(partition.LeafWorld(ref.m_Leaf));
                }
                instance.world = worlds.World();
            }
        };

        if (static_prop_lump_info->version == 4)
        {
            StaticPropLumpV4_t prop_data;
            if (!read_bytes(&prop_data, sizeof(prop_data)))
            {
                out_static_props.clear();
                return;
            }

            unpack(prop_data);
        }
        else if (static_prop_lump_info->version == 5)
        {
            StaticPropLumpV5_t prop_data;
            if (!read_bytes(&prop_data, sizeof(prop_data)))
            {
                out_static_props.clear();
                return;
            }

            unpack(prop_data);
        }
        else
        {
            StaticPropLump_t prop_data;
            if (!read_bytes(&prop_data, sizeof(prop_data)))
            {
                out_static_props.clear();
                return;
            }

            unpack(prop_data);
        }

        if (prop_type >= dict_entries.size())
        {
            continue;
        }

        char const* name = dict_entries[prop_type].m_Name;
        instance.model_name.assign(name, strnlen(name, STATIC_PROP_NAME_LENGTH));
        if (!instance.model_name.empty())
        {
            out_static_props.push_back(instance);
        }
    }
}

// infodecal entities without a name are applied by the server at spawn through StaticDecal,
// which never reaches the client dll. Named ones are fired later as temp entities.
static void ReadStaticDecals(uint8_t const* bsp_bytes, size_t bsp_size, dheader_t const& hdr,
    std::vector<BspStaticDecal>& out_decals)
{
    lump_t const& lump = hdr.lumps[LUMP_ENTITIES];
    if (lump.fileofs < 0 || lump.filelen <= 0 || size_t(lump.fileofs) + size_t(lump.filelen) > bsp_size)
        return;
    char const* cursor = reinterpret_cast<char const*>(bsp_bytes + lump.fileofs);
    char const* const end = cursor + lump.filelen;
    auto read_string = [&](std::string& out) -> bool
    {
        while (cursor < end && *cursor != '"')
            ++cursor;
        if (cursor >= end)
            return false;
        char const* start = ++cursor;
        while (cursor < end && *cursor != '"')
            ++cursor;
        out.assign(start, cursor);
        if (cursor < end)
            ++cursor;
        return true;
    };
    while (cursor < end)
    {
        while (cursor < end && *cursor != '{')
            ++cursor;
        if (cursor >= end)
            break;
        ++cursor;
        std::string classname, texture, targetname, origin, key, value;
        for (;;)
        {
            while (cursor < end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n'))
                ++cursor;
            if (cursor >= end || *cursor == '}')
                break;
            if (!read_string(key) || !read_string(value))
                break;
            if (!Q_stricmp(key.c_str(), "classname"))
                classname = value;
            else if (!Q_stricmp(key.c_str(), "texture"))
                texture = value;
            else if (!Q_stricmp(key.c_str(), "targetname"))
                targetname = value;
            else if (!Q_stricmp(key.c_str(), "origin"))
                origin = value;
        }
        if (cursor < end)
            ++cursor;
        if (Q_stricmp(classname.c_str(), "infodecal") || texture.empty() || !targetname.empty())
            continue;
        BspStaticDecal decal;
        decal.material_name = texture;
        if (sscanf(origin.c_str(), "%f %f %f", &decal.origin.x, &decal.origin.y, &decal.origin.z) != 3)
            continue;
        out_decals.push_back(decal);
    }
}

// VRAD's ParseLightEnvironment: SunSpreadAngle is the sun's angular extent in degrees.
static float ReadSunSpreadAngle(uint8_t const* bsp_bytes, size_t bsp_size, dheader_t const& hdr)
{
    lump_t const& lump = hdr.lumps[LUMP_ENTITIES];
    if (lump.fileofs < 0 || lump.filelen <= 0 || size_t(lump.fileofs) + size_t(lump.filelen) > bsp_size)
        return 0.0f;
    char const* cursor = reinterpret_cast<char const*>(bsp_bytes + lump.fileofs);
    char const* const end = cursor + lump.filelen;
    auto read_string = [&](std::string& out) -> bool
    {
        while (cursor < end && *cursor != '"')
            ++cursor;
        if (cursor >= end)
            return false;
        char const* start = ++cursor;
        while (cursor < end && *cursor != '"')
            ++cursor;
        out.assign(start, cursor);
        if (cursor < end)
            ++cursor;
        return true;
    };
    while (cursor < end)
    {
        while (cursor < end && *cursor != '{')
            ++cursor;
        if (cursor >= end)
            break;
        ++cursor;
        std::string classname, spread, key, value;
        for (;;)
        {
            while (cursor < end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n'))
                ++cursor;
            if (cursor >= end || *cursor == '}')
                break;
            if (!read_string(key) || !read_string(value))
                break;
            if (!Q_stricmp(key.c_str(), "classname"))
                classname = value;
            else if (!Q_stricmp(key.c_str(), "SunSpreadAngle"))
                spread = value;
        }
        if (cursor < end)
            ++cursor;
        if (!Q_stricmp(classname.c_str(), "light_environment") && !spread.empty())
            return (std::max)(0.0f, static_cast<float>(atof(spread.c_str())));
    }
    return 0.0f;
}

void LoadBsp(char const* filename, RenderScene& io_scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager, LightmapAtlas& out_lightmap_atlas,
    std::vector<BrushModelSourceRange>& out_brush_model_ranges, std::vector<StaticPropInstance>& out_static_props,
    BspDecalData& out_decal_data)
{
    out_decal_data = {};
    CUtlBuffer bsp_file_data(0, 0, CUtlBuffer::READ_ONLY);
    out_brush_model_ranges.clear();
    out_static_props.clear();
    out_lightmap_atlas = {};

    if (!ReadBspFileBytes(filename, bsp_file_data, out_lightmap_atlas.source_path))
        return;

    uint8_t const* bsp_bytes = static_cast<uint8_t const*>(bsp_file_data.Base());
    size_t bsp_size = static_cast<size_t>(bsp_file_data.TellPut());

    dheader_t hdr;
    if (!LoadBspHeader(bsp_bytes, bsp_size, hdr))
    {
        return;
    }

    io_scene.min_world_light = (hdr.version >= 20 ? 1.0f : 20.0f) / 256.0f;
    ReadStaticDecals(bsp_bytes, bsp_size, hdr, out_decal_data.static_decals);
    io_scene.sun_spread_angle = ReadSunSpreadAngle(bsp_bytes, bsp_size, hdr);
    BspLoadData bsp = {};
    if (!LoadBspGeometryLumps(bsp_bytes, bsp_size, hdr, bsp)) return;
    if (!LoadBspMaterialLumps(bsp_bytes, bsp_size, hdr, bsp)) return;
    if (!LoadBspDisplacementLumps(bsp_bytes, bsp_size, hdr, bsp)) return;
    if (bsp.models.empty()) return;
    out_lightmap_atlas.world_min = bsp.models[0].mins;
    out_lightmap_atlas.world_max = bsp.models[0].maxs;
    out_lightmap_atlas.source_hash = rtlight::Hash(bsp_bytes, bsp_size);
    if (!LoadBspLightingLumps(bsp_bytes, bsp_size, hdr, bsp, out_lightmap_atlas)) return;
    SetRuntimeRadii(out_lightmap_atlas);

    auto face_worlds = BuildWorldPartition(bsp_bytes, bsp_size, hdr, bsp, io_scene.partition);
    for (auto& light : out_lightmap_atlas.local_sources)
    {
        light.world = io_scene.partition.AtPoint(light.origin.Base());
        // Emissive faces may lie exactly on the solid side of the BSP split.
        if (!light.world && light.type == emit_surface)
        {
            Vector const sample = light.origin + light.direction * (1.f / 32.f);
            light.world = io_scene.partition.AtPoint(sample.Base());
        }
    }
    ReadStaticProps(bsp_bytes, bsp_size, hdr, io_scene.partition, out_static_props);

    // Keep only the metadata here. Studio models request the nearest baked probe on demand.
    std::vector<dcubemapsample_t> probes;
    if (ReadLump(bsp_bytes, bsp_size, hdr.lumps[LUMP_CUBEMAPS], probes))
    {
        std::string map_path(filename);
        std::replace(map_path.begin(), map_path.end(), '\\', '/');
        if (auto dot = map_path.rfind('.'); dot != std::string::npos)
            map_path.resize(dot);
        if (map_path.find('/') == std::string::npos)
            map_path = "maps/" + map_path;
        io_scene.default_cubemap = map_path + "/cubemapdefault";
        io_scene.reflection_probes.reserve(probes.size());
        for (auto const& probe : probes)
        {
            auto const& p = probe.origin;
            std::string name = map_path + "/c" + std::to_string(p[0]) + "_" + std::to_string(p[1]) + "_" + std::to_string(p[2]);
            io_scene.reflection_probes.push_back({Vector(float(p[0]), float(p[1]), float(p[2])), std::move(name)});
        }
    }

    // Keep only the lumps world geometry still reads and release the file before the lightmap
    // atlas is packed: together they do not fit the 32-bit address space on a large map.
    dheader_t caster_hdr = hdr;
    std::vector<uint8_t> caster_bytes(sizeof(dheader_t));
    for (int lump = 0; lump < HEADER_LUMPS; ++lump)
    {
        lump_t& l = caster_hdr.lumps[lump];
        bool const keep = lump == LUMP_BRUSHES || lump == LUMP_BRUSHSIDES || lump == LUMP_LEAFBRUSHES
            || lump == LUMP_NODES || lump == LUMP_LEAFS;
        if (!keep || l.fileofs <= 0 || l.filelen <= 0 || size_t(l.fileofs) + size_t(l.filelen) > bsp_size)
        {
            l.fileofs = l.filelen = 0;
            continue;
        }
        size_t const offset = caster_bytes.size();
        caster_bytes.insert(caster_bytes.end(), bsp_bytes + l.fileofs, bsp_bytes + l.fileofs + l.filelen);
        l.fileofs = int(offset);
    }
    bsp_file_data.Purge();
    bsp_bytes = nullptr;
    bsp_size = 0;

    std::vector<PackedLightmapRect> face_lightmap_rects = BuildLightmapAtlas(bsp, out_lightmap_atlas, io_scene.face_lightmaps,
        [&](int layer, std::vector<uint16_t>& pixels) { UploadLightmapLayerNow(device, image_layouts, io_scene, layer, pixels); });
    if (bsp.models.empty())
    {
        return;
    }

    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    BspGeometryBuilder geometry_builder{
        bsp,
        face_lightmap_rects,
        vertices,
        indices,
        io_scene,
        device,
        cmd_buffer,
        image_layouts,
        texture_manager,
        material_manager,
        out_lightmap_atlas,
        {},
        {},
        std::move(face_worlds)
    };

    geometry_builder.BuildWorldGeometry(caster_bytes.data(), caster_bytes.size(), caster_hdr);
    for (int submodel_index = 1; submodel_index < static_cast<int>(bsp.models.size()); ++submodel_index)
    {
        geometry_builder.BuildBrushModelGeometry(submodel_index, out_brush_model_ranges);
    }
    geometry_builder.BuildOverlays();
    geometry_builder.CollectDecalSurfaces(out_decal_data.surfaces);

    io_scene.vertices.Append(vertices);
    io_scene.indices.Append(indices);
}
