#pragma once

// Identical topology for RenderNext and the offline ray-tracing scene.
template<class Bits, class Emit>
void TessellateSourceDisplacement(int power, Bits const& allowed, Emit add_disp_triangle)
{
    int const subdivision_count = 1 << power;
    auto grid_index = [=](int x, int y) { return y * (subdivision_count + 1) + x; };
    // Port of the engine's TesselateDisplacement (public/disp_tesselate.h) with every allowed
    // vertex active, which is how the engine renders displacements (no LOD): each quadtree node
    // fans around its center, and vertices that VBSP disallowed to match a coarser neighbor
    // are skipped so the edges have no T-junctions.
    auto is_active = [&](int x, int y)
    {
        int const bit = grid_index(x, y);
        return (allowed[bit >> 5] & (1ul << (bit & 31))) != 0;
    };
    struct WindingVert { int dx, dy; bool child; };
    static WindingVert const kWinding[] = {
        {1, -1, true}, {0, -1, false}, {-1, -1, true}, {-1, 0, false}, {-1, 1, true},
        {0, 1, false}, {1, 1, true}, {1, 0, false}, {1, -1, true},
    };

    auto tesselate = [&](auto const& self, int node_x, int node_y, int level) -> void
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
                        self(self, child_x, child_y, level + 1);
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
    tesselate(tesselate, subdivision_count / 2, subdivision_count / 2, 0);
}
