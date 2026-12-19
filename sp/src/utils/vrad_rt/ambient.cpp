// VRAD's per-leaf ambient lighting (utils/vrad/leaf_ambient_lighting.cpp): candidate sample
// positions in each leaf, a lighting cube at each, the best 16 kept and the rest compressed away.
#include "bsp.h"
#include "bspflags.h"

#include <cfloat>
#include <cstring>

namespace bake
{
namespace
{
struct Node { int plane, children[2]; uint8_t other[20]; };

struct Leaf
{
    int contents;
    int area, flags;
    Vec mins, maxs;
};

constexpr int kMaxSamples = 16;     // AddSampleToList
constexpr int kCandidates = 16;     // positions validated per sample on the GPU
constexpr int kAttempts = 1000;     // GenerateLeafSamplePosition
constexpr float kDistEpsilon = 0.03125f;  // DIST_EPSILON, coordsize.h

struct AmbientSample
{
    Vec pos;
    Vec cube[6];  // VRAD's units: lightmap values over 255
};

float Length(Vec v) { return std::sqrt(Dot(v, v)); }

// AddSampleToList: past the limit, the sample with the "closest" neighbour (10% distance, 90%
// colour difference) goes. VRAD never updates nearestNeighborTotal, so ties keep the first.
void AddSampleToList(std::vector<AmbientSample>& list, AmbientSample const& sample)
{
    list.push_back(sample);
    if (list.size() <= kMaxSamples)
        return;
    size_t nearestIndex = 0;
    float nearestDist = FLT_MAX;
    for (size_t i = 0; i < list.size(); ++i)
    {
        float closestDist = FLT_MAX;
        for (size_t j = 0; j < list.size(); ++j)
        {
            if (j == i) continue;
            float dist = Length(list[i].pos - list[j].pos);
            float maxDC = 0;
            for (int k = 0; k < 6; ++k)
            {
                Vec d = list[i].cube[k] - list[j].cube[k];
                maxDC = std::max({maxDC, std::abs(d.x), std::abs(d.y), std::abs(d.z)});
            }
            maxDC = maxDC < 1e-4f ? 0 : std::min(maxDC, 1.f);
            dist *= 0.1f + maxDC * 0.9f;
            if (dist < closestDist)
                closestDist = dist;
        }
        if (closestDist < nearestDist)
        {
            nearestDist = closestDist;
            nearestIndex = i;
        }
    }
    list[nearestIndex] = list.back();  // FastRemove
    list.pop_back();
}

// LinearToScreenGamma with MathLib_Init(2.2, 2.2, 0, 2): 255 * (i / 1023)^(1 / 2.2).
int LinearToScreenGamma(float f)
{
    static int const* table = [] {
        static int t[1024];
        for (int i = 0; i < 1024; ++i)
            t[i] = std::clamp(int(255 * std::pow(i / 1023.0, 1 / 2.2)), 0, 255);
        return t;
    }();
    return table[std::clamp(int(f * 1023), 0, 1023)];
}

// CompressAmbientSampleList: drop samples the others reconstruct within 3 gamma steps
// (Mod_LeafAmbientColorAtPos: inverse squared distance weights).
void CompressAmbientSampleList(std::vector<AmbientSample>& list)
{
    for (size_t i = 0; i < list.size(); ++i)
    {
        if (list.size() <= 1)
            continue;
        Vec test[6]{};
        float total = 0;
        for (size_t j = 0; j < list.size(); ++j)
        {
            if (j == i) continue;
            Vec d = list[j].pos - list[i].pos;
            float factor = 1.f / (Dot(d, d) + 1.f);
            total += factor;
            for (int k = 0; k < 6; ++k)
                test[k] = test[k] + list[j].cube[k] * factor;
        }
        int maxDelta = 0;
        for (int k = 0; k < 6; ++k)
        {
            Vec a = test[k] * (1.f / total), b = list[i].cube[k];
            maxDelta = std::max({maxDelta, std::abs(LinearToScreenGamma(a.x) - LinearToScreenGamma(b.x)),
                std::abs(LinearToScreenGamma(a.y) - LinearToScreenGamma(b.y)),
                std::abs(LinearToScreenGamma(a.z) - LinearToScreenGamma(b.z))});
        }
        if (maxDelta < 3)
        {
            list[i] = list.back();
            list.pop_back();
            --i;
        }
    }
}

float AABBDistance(Leaf const& a, Leaf const& b)
{
    float d[3];
    float const amin[3] = {a.mins.x, a.mins.y, a.mins.z}, amax[3] = {a.maxs.x, a.maxs.y, a.maxs.z};
    float const bmin[3] = {b.mins.x, b.mins.y, b.mins.z}, bmax[3] = {b.maxs.x, b.maxs.y, b.maxs.z};
    for (int i = 0; i < 3; ++i)
    {
        float greatestMin = std::max(amin[i], bmin[i]), leastMax = std::min(amax[i], bmax[i]);
        d[i] = greatestMin < leastMax ? 0 : leastMax - greatestMin;
    }
    return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
}

uint8_t Fixed8Fraction(float t, float lo, float hi)
{
    if (hi <= lo)
        return 0;
    float frac = std::clamp((t - lo) / (hi - lo), 0.f, 1.f) * 255.f;
    return uint8_t(frac + 0.5f);
}

uint32_t Hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
}  // namespace

struct LeafAmbient::Data
{
    std::vector<Leaf> leaves;
    std::vector<Plane> planes;
    std::vector<Node> nodes;
    int head = 0;
    std::vector<int> nodeParents, leafParents;
    // Per leaf: its sample slots; per slot, the range of its candidates.
    std::vector<uint32_t> firstSlot;
    std::vector<uint32_t> slotCandidates;  // first candidate of each slot, one past the end last
    std::vector<Vec> points;               // the chosen position of each slot
    std::vector<uint32_t> leafFlags;       // the sky flags of the samples in each leaf
};

LeafAmbient::LeafAmbient(Bsp const& bsp, Scene const& scene) : data(std::make_unique<Data>())
{
    auto& d = *data;
    auto raw = bsp.Read<uint8_t>(Leaves);
    size_t const stride = bsp.header.lumps[Leaves].version == 0 ? 56 : 32;
    d.planes = bsp.Read<Plane>(Planes);
    d.nodes = bsp.Read<Node>(Nodes);
    auto models = bsp.Read<Model>(Models);
    Check(!models.empty() && raw.size() % stride == 0, "Invalid BSP tree");
    d.head = models[0].head;
    for (size_t offset = 0; offset < raw.size(); offset += stride)
    {
        Leaf leaf;
        int16_t area, bounds[6];
        std::memcpy(&leaf.contents, raw.data() + offset, 4);
        std::memcpy(&area, raw.data() + offset + 6, 2);
        std::memcpy(bounds, raw.data() + offset + 8, sizeof(bounds));
        leaf.area = area & 511;
        leaf.flags = uint16_t(area) >> 9;
        leaf.mins = {float(bounds[0]), float(bounds[1]), float(bounds[2])};
        leaf.maxs = {float(bounds[3]), float(bounds[4]), float(bounds[5])};
        d.leaves.push_back(leaf);
    }
    Check(d.leaves.size() <= 65536, "Too many leaves for the leaf ambient index");

    // MakeParents from the world's head node. Leaves of other trees have no boundary planes.
    d.nodeParents.assign(d.nodes.size(), -1);
    d.leafParents.assign(d.leaves.size(), -1);
    std::vector<int> stack;
    if (d.head >= 0)
        stack.push_back(d.head);
    std::vector<bool> visited(d.nodes.size());
    while (!stack.empty())
    {
        int n = stack.back();
        stack.pop_back();
        Check(n >= 0 && size_t(n) < d.nodes.size() && !visited[n], "Invalid BSP tree");
        visited[n] = true;
        for (int child : d.nodes[n].children)
        {
            if (child >= 0)
            {
                d.nodeParents.at(child) = n;
                stack.push_back(child);
            }
            else
                d.leafParents.at(~child) = n;
        }
    }

    // The sky flags of the lightmap samples (BuildScene), from the leaf the sample is in.
    int skyArea = -1;
    if (scene.skyScale > 0)
    {
        int n = d.head;
        for (size_t depth = 0; n >= 0 && depth <= d.nodes.size(); ++depth)
        {
            auto const& plane = d.planes.at(d.nodes.at(n).plane);
            n = d.nodes[n].children[Dot(scene.skyOrigin, plane.normal) < plane.distance];
        }
        if (n < 0)
            skyArea = d.leaves.at(~n).area;
    }
    bool haveSkyFlags = false;
    for (auto const& leaf : d.leaves)
        haveSkyFlags |= (leaf.flags & 5) != 0;

    std::vector<Plane> boundary;
    d.leafFlags.assign(d.leaves.size(), 0);
    for (size_t i = 0; i < d.leaves.size(); ++i)
    {
        Leaf const& leaf = d.leaves[i];
        d.firstSlot.push_back(uint32_t(d.slotCandidates.size()));
        // Solid leaves borrow the samples of a neighbour.
        if (leaf.contents & CONTENTS_SOLID)
            continue;
        // GetLeafBoundaryPlanes: the planes pointing into the leaf.
        boundary.clear();
        int child = -int(i + 1);
        for (int n = d.leafParents[i]; n >= 0; child = n, n = d.nodeParents[n])
        {
            Plane p = d.planes.at(d.nodes[n].plane);
            if (d.nodes[n].children[0] != child)
                p = {p.normal * -1.f, -p.distance, p.type};
            boundary.push_back(p);
        }
        // ComputeAmbientForLeaf, with VRAD's ySize = zSize = xSize: one sample per 32 units of x,
        // cubed, at most 128.
        int x = std::max(int(leaf.maxs.x - leaf.mins.x) / 32, 1);
        int count = std::min(x * x * x, 128);
        Vec size = leaf.maxs - leaf.mins;
        uint32_t flags = 0;
        if (haveSkyFlags && leaf.area && !(leaf.flags & 5)) flags |= 2;
        if (leaf.area == skyArea) flags |= 4;
        d.leafFlags[i] = flags;
        uint32_t seed = Hash(uint32_t(i) * 0x9e3779b9u + 1);
        auto random = [&seed] { seed = Hash(seed + 0x632be5abu); return float(seed >> 8) * (1.f / 16777216.f); };
        for (int slot = 0; slot < count; ++slot)
        {
            d.slotCandidates.push_back(uint32_t(job.candidates.size()));
            int found = 0;
            for (int attempt = 0; attempt < kAttempts && found < kCandidates; ++attempt)
            {
                Vec p = leaf.mins + Vec{random() * size.x, random() * size.y, random() * size.z};
                bool inside = true;
                for (auto const& plane : boundary)
                    if (Dot(plane.normal, p) - plane.distance < kDistEpsilon)
                    {
                        inside = false;
                        break;
                    }
                if (!inside) continue;
                job.candidates.push_back({p, 0, leaf.mins, flags, leaf.maxs, 0});
                ++found;
            }
        }
    }
    d.firstSlot.push_back(uint32_t(d.slotCandidates.size()));
    d.slotCandidates.push_back(uint32_t(job.candidates.size()));

    job.select = [this](std::vector<Lighting> const& valid) {
        auto& d = *data;
        std::vector<Sample> sides;
        d.points.clear();
        for (size_t i = 0; i < d.leaves.size(); ++i)
            for (uint32_t slot = d.firstSlot[i]; slot < d.firstSlot[i + 1]; ++slot)
            {
                Leaf const& leaf = d.leaves[i];
                // Without a valid position, the centre of the leaf's bounds.
                Vec p = (leaf.mins + leaf.maxs) * .5f;
                uint32_t const flags = d.leafFlags[i];
                for (uint32_t c = d.slotCandidates[slot]; c < d.slotCandidates[slot + 1]; ++c)
                {
                    if (valid[c].local.x > 0)
                    {
                        p = job.candidates[c].position;
                        break;
                    }
                }
                d.points.push_back(p);
                static Vec const axes[6] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
                for (int s = 0; s < 6; ++s)
                    sides.push_back({p, Hash(uint32_t(sides.size()) ^ 0x5bd1e995u), axes[s], flags, axes[s], 0});
            }
        return sides;
    };
}

LeafAmbient::~LeafAmbient() = default;

std::vector<uint8_t> LeafAmbient::Encode() const
{
    auto const& d = *data;
    Check(job.sides.size() == d.points.size() * 6, "Missing leaf ambient lighting");
    uint32_t const leafCount = uint32_t(d.leaves.size());
    std::vector<uint16_t> index(size_t(leafCount) * 2);
    std::vector<uint8_t> samples;
    std::vector<AmbientSample> list;
    for (uint32_t i = 0; i < leafCount; ++i)
    {
        list.clear();
        for (uint32_t slot = d.firstSlot[i]; slot < d.firstSlot[i + 1]; ++slot)
        {
            AmbientSample s{d.points[slot]};
            for (int k = 0; k < 6; ++k)
                s.cube[k] = job.sides[slot * 6 + k].indirect * (1.f / 255);
            AddSampleToList(list, s);
        }
        CompressAmbientSampleList(list);
        if (list.empty())
            continue;
        size_t first = samples.size() / rtlight::ambientSampleBytes;
        Check(first + list.size() <= 65535, "Too many leaf ambient samples");
        index[i * 2] = uint16_t(list.size());
        index[i * 2 + 1] = uint16_t(first);
        Leaf const& leaf = d.leaves[i];
        for (auto const& s : list)
        {
            uint8_t out[rtlight::ambientSampleBytes]{};
            for (int k = 0; k < 6; ++k)
            {
                // VectorToColorRGBExp32 of VRAD's value, whose units are 255 times the lightmaps'.
                auto c = EncodeColor(s.cube[k]);
                std::memcpy(out + k * 4, c.data(), 4);
            }
            out[24] = Fixed8Fraction(s.pos.x, leaf.mins.x, leaf.maxs.x);
            out[25] = Fixed8Fraction(s.pos.y, leaf.mins.y, leaf.maxs.y);
            out[26] = Fixed8Fraction(s.pos.z, leaf.mins.z, leaf.maxs.z);
            samples.insert(samples.end(), out, out + sizeof(out));
        }
    }
    // NearestNeighborWithLight: a leaf without samples names the closest leaf with some among
    // those in its bounds grown by their size on each side.
    for (uint32_t i = 0; i < leafCount; ++i)
    {
        if (index[i * 2])
            continue;
        Leaf const& leaf = d.leaves[i];
        Vec size = leaf.maxs - leaf.mins;
        Vec lo = leaf.mins - size, hi = leaf.maxs + size;
        float bestDist = FLT_MAX;
        uint32_t best = i;
        std::vector<int> stack{d.head};
        while (!stack.empty())
        {
            int n = stack.back();
            stack.pop_back();
            if (n < 0)
            {
                uint32_t test = uint32_t(~n);
                if (test >= leafCount || !index[test * 2]) continue;
                float dist = AABBDistance(leaf, d.leaves[test]);
                if (dist < bestDist)
                {
                    bestDist = dist;
                    best = test;
                }
                continue;
            }
            auto const& plane = d.planes.at(d.nodes.at(n).plane);
            Vec const nrm = plane.normal;
            // The box's extreme distances from the plane.
            float center = Dot((lo + hi) * .5f, nrm) - plane.distance;
            Vec half = (hi - lo) * .5f;
            float radius = std::abs(nrm.x) * half.x + std::abs(nrm.y) * half.y + std::abs(nrm.z) * half.z;
            if (center - radius < 0) stack.push_back(d.nodes[n].children[1]);
            if (center + radius >= 0) stack.push_back(d.nodes[n].children[0]);
        }
        index[i * 2 + 1] = uint16_t(best);
    }
    std::vector<uint8_t> payload(4 + index.size() * 2);
    std::memcpy(payload.data(), &leafCount, 4);
    std::memcpy(payload.data() + 4, index.data(), index.size() * 2);
    payload.insert(payload.end(), samples.begin(), samples.end());
    return payload;
}
namespace
{
std::vector<AmbientProbe> DecodeSamples(Bsp const& bsp, std::span<uint8_t const> index,
    std::span<uint8_t const> samples)
{
    auto raw = bsp.Read<uint8_t>(Leaves);
    size_t const stride = bsp.header.lumps[Leaves].version == 0 ? 56 : 32;
    size_t const leaves = raw.size() / stride;
    Check(index.size() == leaves * 4 && samples.size() % rtlight::ambientSampleBytes == 0,
        "Invalid leaf ambient lighting");
    std::vector<AmbientProbe> probes;
    for (size_t i = 0; i < leaves; ++i)
    {
        uint16_t count, first;
        std::memcpy(&count, index.data() + i * 4, 2);
        std::memcpy(&first, index.data() + i * 4 + 2, 2);
        if (!count)
            continue;
        Check((size_t(first) + count) * rtlight::ambientSampleBytes <= samples.size(),
            "Invalid leaf ambient lighting");
        int16_t bounds[6];
        std::memcpy(bounds, raw.data() + i * stride + 8, sizeof(bounds));
        for (uint32_t k = first; k < uint32_t(first) + count; ++k)
        {
            uint8_t const* in = samples.data() + k * rtlight::ambientSampleBytes;
            AmbientProbe p;
            for (int side = 0; side < 6; ++side)
            {
                float scale = std::ldexp(1.f, int8_t(in[side * 4 + 3]));
                p.cube[side] = Vec{float(in[side * 4]), float(in[side * 4 + 1]), float(in[side * 4 + 2])} * scale;
            }
            float f[3];
            for (int a = 0; a < 3; ++a)
                f[a] = bounds[a] + in[24 + a] / 255.f * float(bounds[a + 3] - bounds[a]);
            p.position = {f[0], f[1], f[2]};
            probes.push_back(p);
        }
    }
    return probes;
}
}  // namespace

std::vector<AmbientProbe> DecodeLeafAmbient(Bsp const& bsp, std::span<uint8_t const> payload)
{
    uint32_t leaves = 0;
    Check(payload.size() >= 4, "Invalid leaf ambient lighting");
    std::memcpy(&leaves, payload.data(), 4);
    Check(payload.size() >= 4 + size_t(leaves) * 4, "Invalid leaf ambient lighting");
    return DecodeSamples(bsp, payload.subspan(4, size_t(leaves) * 4), payload.subspan(4 + size_t(leaves) * 4));
}

std::vector<AmbientProbe> BspLeafAmbient(Bsp const& bsp)
{
    auto index = bsp.Read<uint8_t>(bsp.hdr ? LeafAmbientIndexHdr : LeafAmbientIndex);
    auto samples = bsp.Read<uint8_t>(bsp.hdr ? LeafAmbientLightingHdr : LeafAmbientLighting);
    if (index.empty())
        return {};  // version 0 leaves keep a single cube each, not read here
    return DecodeSamples(bsp, index, samples);
}
}  // namespace bake
