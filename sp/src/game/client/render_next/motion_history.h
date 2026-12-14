#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

// The dynamic draw list and bone palettes are compacted every frame. Keep the
// last rendered pose by entity slot, validating the serial and pose layout.
template<class Transform, class Bone>
class MotionHistory
{
public:
    struct Key
    {
        uint32_t handle;
        void const* model;
        uint32_t parent;
        uint8_t attachment;
        uint8_t interpolation_frame;
    };

    void BeginFrame()
    {
        ++frame_;
    }

    // On entry the outputs hold the current pose, also the fallback when the
    // previous frame has no corresponding surface.
    void Update(uint32_t index, Key key, Transform& transform, Bone* bones, uint32_t count)
    {
        if (index >= slots_.size())
            slots_.resize(index + 1);
        Slot& slot = slots_[index];
        bool const continuous = slot.frame + 1 == frame_ && key.handle != UINT32_MAX
            && slot.key.handle == key.handle && slot.key.model == key.model
            && slot.key.parent == key.parent && slot.key.attachment == key.attachment
            && slot.key.interpolation_frame == key.interpolation_frame && slot.bones.size() == count;
        if (continuous)
        {
            std::swap(slot.transform, transform);
            if (count)
                std::swap_ranges(bones, bones + count, slot.bones.begin());
        }
        else
        {
            slot.transform = transform;
            slot.bones.clear();
            if (count)
                slot.bones.assign(bones, bones + count);
        }
        slot.key = key;
        slot.frame = frame_;
    }

private:
    struct Slot
    {
        Key key{};
        uint64_t frame = 0;
        Transform transform{};
        std::vector<Bone> bones;
    };
    uint64_t frame_ = 1;
    std::vector<Slot> slots_;
};
