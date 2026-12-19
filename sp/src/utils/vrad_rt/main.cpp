#include "bsp.h"
#include "view.h"
#include <charconv>
#include <cstdio>
#include <iostream>

namespace bake
{
unsigned Integer(std::string const& text, unsigned lo, unsigned hi)
{
    unsigned v;
    auto end = text.data() + text.size();
    auto r = std::from_chars(text.data(), end, v);
    Check(r.ec == std::errc{} && r.ptr == end && v >= lo && v <= hi, "Invalid number or out of range");
    return v;
}

Options Parse(int argc, char** argv)
{
    std::string command = argc >= 2 ? argv[1] : "";
    Check(argc >= 3 && (command == "bake" || command == "view"), "Expected bake or view <map.bsp>");
    Options opts;
    opts.view = command == "view";
    opts.input = argv[2];
    for (int i = 3; i < argc; ++i)
    {
        std::string key = argv[i];
        Check(++i < argc, "Missing option value");
        std::string value = argv[i];
        if (key == "--out")
            opts.output = value;
        else if (key == "--dir")
            opts.directory = value;
        else if (key == "--log")
        {
            Check(fs::path(value).extension() == ".log", "Expected a .log file");
            Check(std::freopen(value.c_str(), "w", stderr) != nullptr, "Cannot open error log");
        }
        else if (key == "--layout")
        {
            Check(value == "ldr" || value == "hdr", "Expected --layout ldr or hdr");
            opts.layers = value == "hdr" ? Options::Layers::Hdr : Options::Layers::Ldr;
        }
        else if (key == "--game")
        {
            opts.game = fs::absolute(value);
            Check(fs::is_directory(opts.game), "Expected a directory for --game");
        }
        else if (key == "--bounces")
            opts.bounces = Integer(value, 0, 64);
        else if (key == "--rays")
            opts.rays = Integer(value, 1, 1024);
        else if (key == "--cache-cell")
            opts.cacheCell = float(Integer(value, 0, 256));
        else if (key == "--size" && opts.view)
        {
            auto x = value.find('x');
            Check(x != std::string::npos, "Expected --size <width>x<height>");
            opts.width = Integer(value.substr(0, x), 64, 7680);
            opts.height = Integer(value.substr(x + 1), 64, 4320);
        }
        else if (key == "--seed")
            opts.seed = Integer(value, 0, 1u << 30);
        else if (key == "--cache-mode")
        {
            Check(value == "direct" || value == "full", "Expected --cache-mode direct or full");
            opts.cacheFull = value == "full";
        }
        else if (key == "--sky-rays")
            opts.skyRays = Integer(value, 1, 1024);
        else if (key == "--bsp-mode")
        {
            if (value == "full")
                opts.bspMode = Mode::Full;
            else if (value == "indirect")
                opts.bspMode = Mode::Indirect;
            else if (value == "noenv")
                opts.bspMode = Mode::NoEnvironmentDirect;
            else
                throw std::runtime_error("Invalid --bsp-mode");
        }
        else if (key == "--sidecar")
        {
            opts.indirectFile = value == "indirect" || value == "both";
            opts.noEnvFile = value == "noenv" || value == "both";
            Check(opts.indirectFile || opts.noEnvFile || value == "none", "Invalid --sidecar");
        }
        else
            throw std::runtime_error("Unknown flag: " + key);
    }
    Check(opts.input.extension() == ".bsp", "Expected an input .bsp");
    if (opts.view)
    {
        Check(opts.output.empty() && opts.directory.empty(), "view writes no files");
        opts.external = true;
        return opts;
    }
    opts.external = opts.output.empty();
    if (opts.external)
    {
        Check(opts.bspMode == Mode::Full, "--bsp-mode requires --out <new.bsp>");
        opts.output = opts.directory.empty() ? opts.input : opts.directory / opts.input.filename();
        return opts;
    }
    Check(opts.directory.empty(), "--dir and --out are mutually exclusive");
    Check(opts.layers == Options::Layers::All, "--layout is for external lightmaps only");
    Check(opts.output.extension() == ".bsp", "Output must end in .bsp");
    Check(!fs::exists(opts.output) || !fs::equivalent(opts.input, opts.output),
        "Use an output distinct from the input BSP");
    return opts;
}
// Gather each luxel like VRAD's BuildLuxelRadial: from the samples of its face and of the face's
// smoothing neighbours (PairEdges), so both sides of a shared edge see the same light. Each sample
// spreads over the luxels within an L1 distance of two in this face's lightmap space, weight
// 2 - distance: on the face's own grid that is the radius-squared-two kernel (2 for the luxel,
// 1 for its four neighbours). Neighbour samples are projected along the lightmap axes. Bump planes
// are only mixed with the same plane of another bumped face; unbumped faces take plane 0.
// Displacements keep their own grid.
void Gather(Bsp const& bsp, Layout const& layout, Scene const& scene, std::vector<Lighting>& result)
{
    auto textures = bsp.Read<Texture>(TexInfo);
    std::vector<int> chartOf(bsp.faces.size(), -1);
    for (size_t c = 0; c < layout.charts.size(); ++c)
        chartOf.at(layout.charts[c].face) = int(c);
    std::vector<Lighting> source = result;
    std::vector<Lighting> sum;
    std::vector<float> weight;
    auto add = [](Lighting& to, Lighting const& v, float k) {
        to.local = to.local + v.local * k;
        to.environment = to.environment + v.environment * k;
        to.sky = to.sky + v.sky * k;
        to.indirect = to.indirect + v.indirect * k;
        to.far = to.far + v.far * k;
    };
    for (auto const& chart : layout.charts)
    {
        auto const& face = bsp.faces[chart.face];
        auto const& tex = textures.at(face.texture);
        int w = face.size[0] + 1, h = face.size[1] + 1;
        bool const disp = face.displacement >= 0;
        for (unsigned plane = 0; plane < chart.directions; ++plane)
        {
            size_t const first = chart.first + plane * chart.count;
            sum.assign(chart.count, Lighting{});
            weight.assign(chart.count, 0.f);
            auto splat = [&](float cx, float cy, Lighting const& v) {
                int x0 = std::max(0, int(std::ceil(cx - 2))), x1 = std::min(w - 1, int(std::floor(cx + 2)));
                int y0 = std::max(0, int(std::ceil(cy - 2))), y1 = std::min(h - 1, int(std::floor(cy + 2)));
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x)
                    {
                        float k = 2 - std::abs(x - cx) - std::abs(y - cy);
                        if (k <= 0) continue;
                        add(sum[y * w + x], v, k);
                        weight[y * w + x] += k;
                    }
            };
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    if (!(scene.samples[first + y * w + x].flags & 8))
                        splat(float(x), float(y), source[first + y * w + x]);
            if (!disp && chart.face < layout.neighbors.size())
            {
                for (uint32_t n : layout.neighbors[chart.face])
                {
                    if (chartOf[n] < 0 || bsp.faces[n].displacement >= 0) continue;
                    auto const& other = layout.charts[chartOf[n]];
                    // A bumped face takes only the matching plane of a bumped neighbour.
                    if (chart.directions > 1 && other.directions != chart.directions) continue;
                    size_t const otherFirst = other.first + (chart.directions > 1 ? plane : 0) * other.count;
                    for (size_t k = 0; k < other.count; ++k)
                    {
                        auto const& s = scene.samples[otherFirst + k];
                        if (s.flags & 8) continue;
                        float cx = Dot(s.position, tex.lm[0].dir) + tex.lm[0].offset - face.mins[0];
                        float cy = Dot(s.position, tex.lm[1].dir) + tex.lm[1].offset - face.mins[1];
                        if (cx <= -2 || cy <= -2 || cx >= w + 1 || cy >= h + 1) continue;
                        splat(cx, cy, source[otherFirst + k]);
                    }
                }
            }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    int idx = y * w + x;
                    Lighting value = sum[idx];
                    float total = weight[idx];
                    // Bilinear sampling can touch a diagonal neighbour outside the polygon.
                    if (!total)
                    {
                        for (int dy : {-1, 1})
                            for (int dx : {-1, 1})
                                if (x + dx >= 0 && x + dx < w && y + dy >= 0 && y + dy < h
                                    && !(scene.samples[first + idx + dy * w + dx].flags & 8))
                                {
                                    add(value, source[first + idx + dy * w + dx], 1);
                                    total += 1;
                                }
                    }
                    float k = total > 0 ? 1.f / total : 0;
                    result[first + idx] = {};
                    add(result[first + idx], value, k);
                }
        }
    }
}

void Bake(Bsp& bsp, Options const& options, MaterialLibrary const& materials)
{
    Scene scene{materials};
    auto layout = BuildScene(bsp, scene, options.external);
    std::cout << (bsp.hdr ? "HDR" : "LDR") << " DXR: " << scene.surfaces.size() << " triangles, "
              << scene.lights.size() << " lights, " << scene.samples.size() << " samples, "
              << options.bounces << " diffuse bounce(s)\n";
    std::vector<uint32_t> depths;
    // The leaf ambient lighting is the light of the bounce: it needs the paths.
    std::unique_ptr<LeafAmbient> ambient;
    if (options.external && options.bounces && options.rays && bsp.header.lumps[Leaves].length)
        ambient = std::make_unique<LeafAmbient>(bsp, scene);
    auto result = Trace(scene, options, depths, ambient ? &ambient->job : nullptr);
    if (bsp.header.lumps[Brushes].length)
        Gather(bsp, layout, scene, result);
    std::vector<uint8_t> leafAmbient;
    if (ambient)
        leafAmbient = ambient->Encode();
    Export(bsp, layout, scene.lights, result, options, depths, ambient ? &leafAmbient : nullptr);
}
// Fly through the scene of a bake: its surfaces, materials, lights and light cache, with the
// luxel's own direct light and paths at every pixel (view.hlsl). HDR when the map has it.
void View(Bsp& bsp, Options const& options, MaterialLibrary const& materials)
{
    auto const& lumps = bsp.header.lumps;
    bool hdr = options.layers == Options::Layers::Hdr
        || (options.layers == Options::Layers::All && lumps[HdrLightData].length);
    if (hdr)
    {
        auto faces = bsp.Read<Face>(HdrFaces);
        Check(faces.size() == bsp.faces.size() && lumps[HdrFaces].version <= 1, "Invalid HDR faces");
        bsp.faces.swap(faces);
        bsp.hdr = true;
    }
    Scene scene{materials};
    BuildScene(bsp, scene, options.external);
    std::cout << (bsp.hdr ? "HDR" : "LDR") << " view: " << scene.surfaces.size() << " triangles, "
              << scene.lights.size() << " lights, light cache from " << scene.samples.size() << " samples\n";
    auto entities = bsp.Read<char>(Entities);
    std::string text(entities.begin(), entities.end());
    ViewCamera camera;
    if (FindPlayerStart(text, camera.origin, camera.yaw))
        camera.origin.z += 64;  // eye height
    else if (!scene.vertices.empty())
    {
        Vec lo = scene.vertices[0], hi = lo;
        for (auto const& v : scene.vertices)
        {
            lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
            hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
        }
        camera.origin = (lo + hi) * 0.5f;
    }
    // Only the direct light and its cache are traced up front, without the shadow depth cubes.
    Options trace = options;
    trace.external = false;
    std::vector<uint32_t> depths;
    // The leaf ambient samples, shown as spheres: this bake's, traced before the viewer opens,
    // and those VRAD stored in the BSP.
    std::unique_ptr<LeafAmbient> ambient;
    if (options.bounces && options.rays && lumps[Leaves].length)
        ambient = std::make_unique<LeafAmbient>(bsp, scene);
    ViewHook hook = [&](ViewContext const& context) {
        std::vector<std::vector<AmbientProbe>> probes(2);
        if (ambient)
            probes[0] = DecodeLeafAmbient(bsp, ambient->Encode());
        probes[1] = BspLeafAmbient(bsp);
        std::cout << "Leaf ambient samples: " << probes[0].size() << " traced, " << probes[1].size()
                  << " in the BSP\n";
        RunViewer(context, scene, options, camera, probes, {"vrad_rt", "BSP (VRAD)"});
    };
    Trace(scene, trace, depths, ambient ? &ambient->job : nullptr, &hook);
}
}  // namespace bake

int main(int argc, char** argv)
try
{
    using namespace bake;
    if (argc == 1 || std::string(argv[1]) == "--help")
    {
        std::cout << "vrad_rt view map.bsp [--game mod-folder] [--layout ldr|hdr] [--bounces 0..64] [--rays 1..1024] [--sky-rays 1..1024] [--cache-cell 0..256] [--size 1280x720]\n"
                  << "             Fly through the scene the bake traces, each pixel lit like a luxel there.\n"
                  << "vrad_rt bake map.bsp [--dir folder | --out new.bsp] [--bounces 0..64] [--rays 1..1024] [--sky-rays 1..1024] [--cache-cell 0..256] [--cache-mode direct|full] [--seed n]\n"
                  << "             Default: external RTLM files for each existing LDR/HDR layout. --out creates a new LDR BSP.\n"
                  << "             [--game mod-folder] [--layout ldr|hdr] [--log errors.log] [--bsp-mode full|indirect|noenv] [--sidecar both|indirect|noenv|none]\n";
        return argc == 1 ? 1 : 0;
    }
    auto options = Parse(argc, argv);
    Bsp bsp(options.input);
    auto materials = LoadMaterials(bsp, options);
    if (options.view)
    {
        View(bsp, options, materials);
        return 0;
    }
    if (!options.bounces && (options.indirectFile || options.bspMode == Mode::Indirect))
        std::cout << "With zero bounces the indirect-only layer is black.\n";
    auto const& lumps = bsp.header.lumps;
    if (!options.external)
    {
        Check(!lumps[HdrLightData].length && !lumps[HdrFaces].length && !lumps[HdrWorldLights].length,
            "HDR BSP requires external output (omit --out)");
        Bake(bsp, options, materials);
        return 0;
    }
    bool ldr = options.layers != Options::Layers::Hdr && lumps[LightData].length;
    bool hdr = options.layers != Options::Layers::Ldr && lumps[HdrLightData].length;
    Check(ldr || hdr,
        "External files need an existing lightmap layout. Use --out new.bsp for unlit maps");
    if (!options.directory.empty())
        fs::create_directories(options.directory);
    if (ldr)
        Bake(bsp, options, materials);
    if (hdr)
    {
        auto faces = bsp.Read<Face>(HdrFaces);
        Check(faces.size() == bsp.faces.size() && lumps[HdrFaces].version <= 1, "Invalid HDR faces");
        bsp.faces.swap(faces);
        bsp.hdr = true;
        Bake(bsp, options, materials);
    }
    return 0;
}
catch (std::exception const& e)
{
    std::cerr << "vrad_rt: " << e.what() << "\n";
    return 1;
}
