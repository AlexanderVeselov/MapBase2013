#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// A component is a set of BSP areas connected with every areaportal open.
// Zero means unknown/shared: a camera in solid or an unassigned surface must
// never make a part of the level disappear.
class WorldPartition
{
public:
    using Id = uint16_t;

    struct Membership
    {
        void Add(Id world)
        {
            if (!id)
                id = world;
            else if (world && id != world)
                id = UINT16_MAX;
        }
        Id World() const { return id == UINT16_MAX ? 0 : id; }
        bool Mixed() const { return id == UINT16_MAX; }
    private:
        Id id = 0;
    };

    static bool Matches(Id view, Id world) { return !view || !world || view == world; }

    // Consume the decoded BSP tables once. Keep only the world tree's split
    // planes and leaf IDs, independent of the file buffer and visibility lump.
    template<class Area, class Portal, class Node, class Plane, class Leaf>
    bool Build(std::vector<Area> const& areas, std::vector<Portal> const& portals,
        std::vector<Node> const& nodes, std::vector<Plane> const& planes,
        std::vector<Leaf> const& leaves, int root, int solid)
    {
        *this = {};
        if (areas.size() <= 2 || areas.size() > 512 || leaves.empty())
            return false;
        std::vector<Id> parent(areas.size());
        for (Id i = 1; i < areas.size(); ++i)
            parent[i] = i;
        auto find = [&](Id i)
        {
            while (parent[i] != i)
            {
                parent[i] = parent[parent[i]];
                i = parent[i];
            }
            return i;
        };
        for (Id i = 1; i < areas.size(); ++i)
        {
            auto const& area = areas[i];
            if (area.numareaportals < 0 || (area.numareaportals && (area.firstareaportal < 0
                || size_t(area.firstareaportal) + size_t(area.numareaportals) > portals.size())))
                return false;
            for (int j = 0; j < area.numareaportals; ++j)
            {
                Id other = portals[area.firstareaportal + j].otherarea;
                if (!other || other >= parent.size())
                    return false;
                parent[find(other)] = find(i);
            }
        }

        // Validate the reachable tree before using it for unbounded per-frame
        // point queries. Submodels have their own roots and move independently.
        std::vector<Split> splits(nodes.size());
        std::vector<bool> visited(nodes.size());
        std::vector<Id> worlds(leaves.size()), ids(areas.size());
        Id count = 0;
        std::vector<int> stack{root};
        while (!stack.empty())
        {
            int n = stack.back();
            stack.pop_back();
            if (n < 0)
            {
                if (size_t(~n) >= leaves.size())
                    return false;
                auto const& leaf = leaves[~n];
                if ((leaf.contents & solid) || !leaf.area)
                    continue;
                unsigned area = unsigned(leaf.area) & 511u;
                if (area >= areas.size())
                    return false;
                Id& id = ids[find(Id(area))];
                if (!id)
                    id = ++count;
                worlds[~n] = id;
                continue;
            }
            if (size_t(n) >= nodes.size() || visited[n])
                return false;
            visited[n] = true;
            auto const& node = nodes[n];
            if (size_t(node.planenum) >= planes.size())
                return false;
            auto const& plane = planes[node.planenum];
            splits[n] = {{plane.normal[0], plane.normal[1], plane.normal[2]}, plane.dist,
                {node.children[0], node.children[1]}};
            stack.push_back(node.children[0]);
            stack.push_back(node.children[1]);
        }
        if (count < 2)
            return false;
        root_ = root;
        count_ = count;
        splits_.swap(splits);
        worlds_.swap(worlds);
        return true;
    }

    Id Count() const { return count_; }
    Id LeafWorld(size_t i) const { return i < worlds_.size() ? worlds_[i] : 0; }

    Id AtPoint(float const* point) const
    {
        if (!count_)
            return 0;
        int n = root_;
        while (n >= 0)
        {
            auto const& s = splits_[n];
            float d = point[0]*s.normal[0] + point[1]*s.normal[1] + point[2]*s.normal[2];
            n = s.children[d < s.dist];
        }
        return worlds_[~n];
    }

    // Include touching leaves: a displacement or a brush face can sit
    // exactly on the plane separating empty space from a solid leaf.
    Id ForBounds(float const* lo, float const* hi) const
    {
        if (!count_)
            return 0;
        float center[3], extent[3];
        for (int i = 0; i < 3; ++i)
        {
            if (!(lo[i] <= hi[i]))
                return 0;
            center[i] = (lo[i] + hi[i]) * .5f;
            extent[i] = (hi[i] - lo[i]) * .5f + .5f;
        }
        Membership result;
        constexpr int capacity = 128;
        int stack[capacity];
        stack[0] = root_;
        int top = 1;
        while (top)
        {
            int n = stack[--top];
            if (n < 0)
            {
                result.Add(worlds_[~n]);
                if (result.Mixed())
                    return 0;
                continue;
            }
            auto const& s = splits_[n];
            float d = -s.dist, radius = 0;
            for (int i = 0; i < 3; ++i)
            {
                d += center[i] * s.normal[i];
                radius += extent[i] * std::fabs(s.normal[i]);
            }
            if (top + 2 > capacity)
                return 0;
            if (d >= -radius)
                stack[top++] = s.children[0];
            if (d <= radius)
                stack[top++] = s.children[1];
        }
        return result.World();
    }

private:
    struct Split
    {
        float normal[3], dist;
        int children[2];
    };
    int root_ = -1;
    Id count_ = 0;
    std::vector<Split> splits_;
    std::vector<Id> worlds_;
};
