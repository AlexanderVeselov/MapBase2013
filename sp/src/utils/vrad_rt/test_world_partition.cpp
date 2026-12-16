#include "scene/world_partition.h"

namespace
{
struct Area { int numareaportals, firstareaportal; };
struct Portal { uint16_t otherarea; };
struct Node { int planenum, children[2]; };
struct Plane { float normal[3], dist; };
struct Leaf { int contents, area; };
}

int main()
{
    // At z >= 10 the sky model occupies the same XY footprint as the
    // main world. Below it, areas 1, 2 and 3 form a chain across two portals.
    std::vector<Area> areas{{}, {1,0}, {2,1}, {1,3}, {}, {}};
    std::vector<Portal> portals{{2}, {1}, {3}, {2}};
    std::vector<Plane> planes{{{0,0,1},10}, {{1,0,0},0}, {{0,1,0},0},
        {{0,0,1},-20}, {{0,0,1},-10}};
    std::vector<Node> nodes{{1, {~1,1}}, {2, {~2,~3}}, {0, {~4,3}},
        {3, {4,~5}}, {4, {0,~0}}};
    std::vector<Leaf> leaves{{1,0}, {0,1}, {0,2}, {0,3}, {0,4}, {0,5}, {0,4}};
    WorldPartition partition;
    auto build = [&] { return partition.Build(areas, portals, nodes, planes, leaves, 2, 1); };
    if (!build() || partition.Count() != 3)
        return 1;
    auto point = [&](float x, float y, float z)
    {
        float p[] = {x,y,z};
        return partition.AtPoint(p);
    };
    auto main = point(2,2,0), sky = point(2,2,10), room = point(2,2,-25);
    if (!main || !sky || !room || main == sky || main == room || sky == room
        || point(-2,2,0) != main || point(-2,-2,0) != main)
        return 2;
    if (point(2,2,-15) || partition.LeafWorld(6) || partition.LeafWorld(1000))
        return 3;
    auto box = [&](float z0, float z1)
    {
        float lo[] = {-4,-4,z0}, hi[] = {4,4,z1};
        return partition.ForBounds(lo,hi);
    };
    if (box(-3,3) != main || box(-18,-10) != main || box(-19,-11) != 0
        || box(11,14) != sky || box(8,12) != 0 || box(-22,-20) != room)
        return 4;
    WorldPartition::Membership face;
    face.Add(0);
    face.Add(main);
    face.Add(main);
    if (face.World() != main)
        return 5;
    face.Add(sky);
    face.Add(main);
    if (face.World() || !WorldPartition::Matches(main, face.World())
        || !WorldPartition::Matches(0, sky) || !WorldPartition::Matches(main, main)
        || WorldPartition::Matches(main, room) || WorldPartition::Matches(main, sky))
        return 6;

    // Mirrored or sloped planes need the projected box radius in both directions.
    planes[0] = {{-.6f,0,.8f},8};
    if (!build() || box(8,9) != 0 || box(15,18) != sky || box(0,2) != main)
        return 10;

    // A bad table, damaged tree or unpartitioned level must disable filtering.
    portals[0].otherarea = 99;
    if (build() || point(2,2,0) || box(-3,3))
        return 7;
    portals[0].otherarea = 2;
    nodes[0].children[1] = 2;
    if (build())
        return 8;
    nodes[0].children[1] = 1;
    leaves[4].area = leaves[5].area = 1;
    if (build() || partition.Count() || point(2,2,0))
        return 9;
    return 0;
}
