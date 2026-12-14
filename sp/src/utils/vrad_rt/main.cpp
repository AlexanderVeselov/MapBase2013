#include "bsp.h"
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
    Check(argc >= 3 && std::string(argv[1]) == "bake", "Expected bake <map.bsp>");
    Options opts;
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
// VRAD's radius-squared-two gathering kernel on a regular luxel grid.
// Never combine unrelated faces or different bump planes.
void Gather(Bsp const& bsp, Layout const& layout, Scene const& scene, std::vector<Lighting>& result)
{
    std::vector<Lighting> tmp;
    for (auto const& chart : layout.charts)
    {
        auto const& face = bsp.faces[chart.face];
        int w = face.size[0] + 1, h = face.size[1] + 1;
        for (unsigned plane = 0; plane < chart.directions; ++plane)
        {
            auto start = result.begin() + chart.first + plane * chart.count;
            tmp.assign(start, start + chart.count);
            for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                int idx = y*w+x;
                Lighting sum{};
                float weight = 0;
                auto add = [&](int p, float k) {
                    if (scene.samples[chart.first + p].flags & 8) return;
                    sum.local = sum.local + tmp[p].local * k;
                    sum.environment = sum.environment + tmp[p].environment * k;
                    sum.sky = sum.sky + tmp[p].sky * k;
                    sum.indirect = sum.indirect + tmp[p].indirect * k;
                    weight += k;
                };
                add(idx,2);
                if (x > 0) add(idx-1,1);
                if (x+1 < w) add(idx+1,1);
                if (y > 0) add(idx-w,1);
                if (y+1 < h) add(idx+w,1);
                // Bilinear sampling can touch a diagonal neighbour outside the polygon.
                if (!weight)
                {
                    for (int dy : {-1,1})
                        for (int dx : {-1,1})
                            if (x+dx >= 0 && x+dx < w && y+dy >= 0 && y+dy < h)
                                add(idx + dy*w + dx,1);
                }
                float k = weight > 0 ? 1.f / weight : 0;
                start[idx] = {sum.local*k, sum.environment*k, sum.indirect*k, sum.sky*k};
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
    auto result = Trace(scene, options);
    if (bsp.header.lumps[Brushes].length)
        Gather(bsp, layout, scene, result);
    Export(bsp, layout, scene.lights, result, options);
}
}  // namespace bake

int main(int argc, char** argv)
try
{
    using namespace bake;
    if (argc == 1 || std::string(argv[1]) == "--help")
    {
        std::cout << "vrad_rt bake map.bsp [--dir folder | --out new.bsp] [--bounces 0..64] [--rays 1..1024] [--sky-rays 1..1024] [--cache-cell 0..256]\n"
                  << "             Default: external RTLM files for each existing LDR/HDR layout. --out creates a new LDR BSP.\n"
                  << "             [--game mod-folder] [--layout ldr|hdr] [--log errors.log] [--bsp-mode full|indirect|noenv] [--sidecar both|indirect|noenv|none]\n";
        return argc == 1 ? 1 : 0;
    }
    auto options = Parse(argc, argv);
    Bsp bsp(options.input);
    auto materials = LoadMaterials(bsp, options);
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
