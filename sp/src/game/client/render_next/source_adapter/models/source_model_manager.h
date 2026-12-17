#pragma once

#include "../../core/render_types.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class SourceMaterialManager;
class SourceTextureManager;
struct RenderScene;
struct StaticPropInstance;

// Appends Source's model lighting at a point as a six-axis ambient cube; returns its offset.
uint32_t AppendAmbientCube(Vector const& world_position, bool ambient_boost, RenderScene& io_scene);

struct dworldlight_t;
struct mstudiomesh_t;
struct studiohdr_t;

// Six ambient cube faces (first w = local light count, second w = baked sun visibility),
// then four float4 per local light; returns its offset.
uint32_t AppendLightingBlock(Vector const (&cube)[6], dworldlight_t const* const* lights, Vector const* colors,
    int count, RenderScene& io_scene, bool sun_visible, bool tag_local_ids = true);

// Per-entity state that studiorender applies when it draws a model.
struct StudioModelPose
{
    // Bone palette slot of the model's first eyeball constants, in bodypart, model and eyeball order.
    uint32_t eyeball_offset = RenderInstance::kNoEyeball;
    // Flex weights per flexdesc from IClientRenderable::SetupWeights, after the eyelid FACS.
    float const* flex_weights = nullptr;
    float const* flex_delayed_weights = nullptr;
    int flex_count = 0;
    // Identifies the entity: its flexed meshes are reused by the other views of the frame.
    void const* key = nullptr;
};

class SourceModelManager
{
public:
    void Reset();

    // Flexed meshes are rebuilt every frame at the end of the vertex buffer. Call before the
    // first model of each view; the first view of a new frame releases the previous frame's.
    void BeginFrameVertices(RenderScene& io_scene);

    // True only when DX12 takes over color rendering.
    bool LoadModel(char const* model_name, int skin, int body, matrix3x4_t const& model_to_world, Vector const* lighting_origin, RenderScene& io_scene,
        uint32_t bone_offset, uint32_t bone_count,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager, float const* modulation = nullptr, StaticPropInstance const* prop = nullptr,
        StudioModelPose const* pose = nullptr);

    // Load the geometry and textures of every studio model in the precache table,
    // as Source does at level load, so entities that spawn later do not hitch.
    void PreloadPrecachedModels(RenderScene& io_scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

private:
    // A mesh's vertex animations (mstudioflex_t, mstudiovertanim_t), decoded at load.
    struct MeshFlex
    {
        struct Flex
        {
            int flexdesc;
            int flexpair; // the left side's flexdesc of a stereo flex, 0 for none
            float target[4];
            uint32_t first; // in deltas
            uint32_t count;
        };
        struct Delta
        {
            uint16_t index; // mesh vertex
            uint8_t speed;  // 255 uses the weight only, 0 only the delayed weight
            uint8_t side;   // 0 uses the flexdesc weight only, 255 only the flexpair weight
            float position[3];
            float normal[3];
        };
        std::vector<Flex> flexes;
        std::vector<Delta> deltas;
        // The hardware vertices of each mesh vertex: those of mesh vertex i are
        // hardware[first_hardware[i] .. first_hardware[i + 1]).
        std::vector<uint32_t> first_hardware;
        std::vector<uint32_t> hardware;
        uint32_t vertex_count = 0;
    };

    struct ModelMeshRange
    {
        RenderInstance instance;
        int bodygroup_base;
        int bodygroup_count;
        int bodygroup_model;
        uint32_t checksum;
        uint32_t lod;
        std::vector<uint32_t> group_sizes;
        bool ambient_boost; // STUDIOHDR_FLAGS_AMBIENT_BOOST
        bool uses_bumpmapping; // STUDIOHDR_FLAGS_USES_BUMPMAPPING
        // An eyeball mesh (materialtype 1): its eyeball in bodypart, model and eyeball order.
        uint32_t eyeball = RenderInstance::kNoEyeball;
        std::shared_ptr<MeshFlex const> flex;
    };

    bool AppendInstanceRanges(std::vector<ModelMeshRange> const& cached_instances, int body,
        matrix3x4_t const& model_to_world, Vector const* lighting_origin, uint32_t bone_offset,
        uint32_t bone_count, RenderScene& io_scene, float const* modulation, StaticPropInstance const* prop,
        StudioModelPose const* pose);

    bool AppendLoadedModelGeometry(char const* model_name, int skin, RenderScene& io_scene,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager, std::vector<ModelMeshRange>& out_cached_instances);

    // The vertex offset of the mesh flexed by the pose, or its resident vertices when no flex is active.
    uint32_t FlexVertices(ModelMeshRange const& range, StudioModelPose const& pose, RenderScene& io_scene);
    static std::shared_ptr<MeshFlex const> LoadMeshFlex(studiohdr_t const& studio_hdr, mstudiomesh_t const& mesh,
        std::vector<int> const& mesh_indices_of_vertices);

private:
    std::unordered_map<std::string, uint32_t> material_indices_;
    int vertex_frame_ = -1;
    uint32_t flexed_first_ = 0; // the frame's flexed vertices, while they end the vertex buffer
    uint32_t flexed_end_ = 0;
    std::map<std::pair<void const*, MeshFlex const*>, uint32_t> flexed_offsets_;
    std::vector<Vertex> flex_scratch_;
    std::unordered_map<std::string, std::vector<ModelMeshRange>> model_instances_by_key_;
};
