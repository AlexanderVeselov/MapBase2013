#include "bsp.h"
#include "binary.h"
#include "bspflags.h"
#include <cctype>
#include <fstream>
#include <iostream>
#include <map>
#include <numbers>
#include <sstream>
#include <unordered_map>

namespace bake
{
namespace
{
using U16 = uint16_t;
using U32 = uint32_t;
using std::string;

string Normalize(string name)
{
    for (char& c : name)
        c = c == '\\' ? '/' : char(std::tolower(static_cast<unsigned char>(c)));
    return name;
}

bool Relative(string const& path)
{
    return !path.empty() && path.front() != '/' && path.find(':') == string::npos &&
        path.find("..") == string::npos;
}

string AssetName(string name, string const& ext)
{
    name = Normalize(name);
    if (!name.starts_with("materials/")) name = "materials/" + name;
    if (!name.ends_with(ext)) name += ext;
    Check(Relative(name), "Invalid material path");
    return name;
}

struct Key
{
    string name, value;
    std::vector<Key> children;
    Key const* Find(string const& key) const
    {
        for (auto const& item : children)
            if (item.name == key) return &item;
        return nullptr;
    }
    string Get(string const& key) const
    {
        auto item = Find(key);
        return item ? item->value : string{};
    }
};

// Read both VMTs and GameInfo.SearchPaths, preserving duplicate keys and order.
struct KeyValues
{
    std::string_view text;
    string Token()
    {
        for (;;)
        {
            while (!text.empty() && static_cast<unsigned char>(text.front()) <= 32)
                text.remove_prefix(1);
            if (!text.starts_with("//")) break;
            text.remove_prefix(std::min(text.size(), text.find('\n')));
        }
        Check(!text.empty(), "Unexpected end of KeyValues");
        if (text.front() == '"')
        {
            text.remove_prefix(1);
            auto end = text.find('"');
            Check(end != text.npos, "Unterminated VMT string");
            string token(text.substr(0,end));
            text.remove_prefix(end+1);
            return token;
        }
        size_t length = std::min(text.size(), text.find_first_of(" \t\r\n{}\""));
        if (!length) length = 1;
        string token(text.substr(0,length));
        text.remove_prefix(length);
        return token;
    }
    Key Parse(string name, int depth = 0)
    {
        Check(depth < 32, "KeyValues nesting limit");
        Key key{Normalize(name), Token()};
        if (key.value == "{")
        {
            for (;;)
            {
                string child = Token();
                if (child == "}") break;
                if (child.starts_with("[")) continue; // platform condition following a value
                key.children.push_back(Parse(child, depth+1));
            }
        }
        return key;
    }
};

Key ReadKeys(Bytes const& bytes)
{
    Check(!bytes.empty(), "Missing KeyValues file");
    KeyValues reader{{reinterpret_cast<char const*>(bytes.data()), bytes.size()}};
    if (reader.text.starts_with("\xef\xbb\xbf")) reader.text.remove_prefix(3);
    return reader.Parse(reader.Token());
}

Bytes ReadFile(fs::path const& path, size_t offset = 0, size_t length = SIZE_MAX)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    auto size = f.tellg();
    Check(size >= 0 && offset <= size_t(size), "Invalid resource offset");
    if (length == SIZE_MAX) length = size_t(size)-offset;
    Check(length <= size_t(size)-offset && length <= (512u<<20), "Invalid resource size");
    Bytes result(length);
    f.seekg(offset);
    Check(bool(f.read(reinterpret_cast<char*>(result.data()),length)), "Cannot read resource");
    return result;
}

string CString(View data, size_t& pos)
{
    Check(pos < data.size(), "Invalid string offset");
    auto start = reinterpret_cast<char const*>(data.data()+pos);
    auto end = static_cast<char const*>(std::memchr(start, 0, data.size()-pos));
    Check(end != nullptr, "Unterminated resource name");
    pos += end-start+1;
    return {start,end};
}

struct Archive
{
    fs::path file;
    size_t offset, length;
    Bytes preload;
};

struct Assets
{
    std::unordered_map<string, View> embedded;
    std::unordered_map<string, Archive> packed;
    std::vector<fs::path> folders;

    void MountPak(View zip)
    {
        if (zip.size() < 22) return;
        size_t end = zip.size()-22;
        while (end && Field<U32>(zip,end) != 0x06054b50)
            --end;
        Check(Field<U32>(zip,end) == 0x06054b50, "Missing ZIP directory");
        size_t pos = Field<U32>(zip,end+16);
        for (int i = 0; i < Field<U16>(zip,end+10); ++i)
        {
            Check(Field<U32>(zip,pos) == 0x02014b50, "Invalid ZIP directory");
            size_t length = Field<U32>(zip,pos+20), local = Field<U32>(zip,pos+42);
            auto nameBytes = Slice(zip,pos+46,Field<U16>(zip,pos+28));
            auto name = Normalize(string(nameBytes.begin(),nameBytes.end()));
            U16 method = Field<U16>(zip,pos+10);
            pos += 46+name.size()+Field<U16>(zip,pos+30)+Field<U16>(zip,pos+32);
            if (!name.ends_with(".vmt") && !name.ends_with(".vtf")) continue;
            if (method != 0)
            {
                std::cerr << "Skipping compressed BSP asset " << name << "\n";
                continue;
            }
            Check(Field<U32>(zip,local) == 0x04034b50, "Invalid ZIP entry");
            local += 30+Field<U16>(zip,local+26)+Field<U16>(zip,local+28);
            embedded.emplace(name, Slice(zip,local,length));
        }
    }

    void MountVpk(fs::path const& file)
    {
        auto header = ReadFile(file,0,12);
        if (header.empty()) return;
        U32 version = Field<U32>(header,4);
        Check(Field<U32>(header,0) == 0x55aa1234 && (version == 1 || version == 2), "Invalid VPK");
        size_t start = version == 1 ? 12 : 28;
        auto tree = ReadFile(file,start,Field<U32>(header,8));
        size_t pos = 0;
        for (;;)
        {
            string ext = Normalize(CString(tree,pos));
            if (ext.empty()) return;
            for (;;)
            {
                string folder = CString(tree,pos);
                if (folder.empty()) break;
                for (;;)
                {
                    string stem = CString(tree,pos);
                    if (stem.empty()) break;
                    auto record = Slice(tree,pos,18);
                    U16 index = Field<U16>(record,6);
                    auto preload = Slice(tree,pos+18,Field<U16>(record,4));
                    pos += 18 + preload.size();
                    if (ext != "vmt" && ext != "vtf") continue;
                    auto path = file;
                    size_t offset = Field<U32>(record,8);
                    if (index == 0x7fff)
                        offset += start + tree.size();
                    else
                    {
                        char suffix[20];
                        std::snprintf(suffix,sizeof(suffix),"_%03u.vpk",unsigned(index));
                        auto base = file.stem().string();
                        if (base.ends_with("_dir")) base.resize(base.size()-4);
                        path = file.parent_path() / (base+suffix);
                    }
                    packed.try_emplace(Normalize(folder+"/"+stem)+"."+ext,
                        Archive{path,offset,Field<U32>(record,12),Bytes(preload.begin(),preload.end())});
                }
            }
        }
    }

    void MountPackages(fs::path const& root, bool subfolders)
    {
        if (!fs::is_directory(root)) return;
        std::vector<fs::path> paths;
        for (auto const& f : fs::directory_iterator(root))
            paths.push_back(f.path());
        std::sort(paths.begin(),paths.end());
        for (auto const& path : paths)
        {
            if (subfolders && fs::is_directory(path)) folders.push_back(path);
            else if (Normalize(path.filename().string()).ends_with("_dir.vpk")) MountVpk(path);
        }
    }

    void Mount(fs::path const& root)
    {
        folders.push_back(root);
        auto info = ReadFile(root/"gameinfo.txt");
        if (info.empty())
        {
            MountPackages(root,false);
            return;
        }
        auto game = ReadKeys(info);
        auto system = game.Find("filesystem");
        auto paths = system ? system->Find("searchpaths") : nullptr;
        if (!paths) return;
        for (auto const& entry : paths->children)
        {
            if (entry.name != "game" && !entry.name.starts_with("game+")) continue;
            string path = Normalize(entry.value);
            fs::path parent = root.parent_path();
            if (path.starts_with("|gameinfo_path|"))
            {
                path.erase(0,sizeof("|gameinfo_path|")-1);
                parent = root;
            }
            else if (path.starts_with("|all_source_engine_paths|"))
                path.erase(0,sizeof("|all_source_engine_paths|")-1);
            // A standalone SourceMod may mount retail content from another
            // Steam library. Only gameinfo search roots may be absolute.
            if (!Relative(path) && !fs::path(path).is_absolute()) continue;
            if (path.ends_with("/*"))
                MountPackages(parent/path.substr(0,path.size()-2),true);
            else if (path.ends_with(".vpk"))
            {
                if (!path.ends_with("_dir.vpk"))
                    path.insert(path.size()-4,"_dir");
                MountVpk(parent/path);
            }
            else if (parent/path != root) folders.push_back(parent/path);
        }
    }

    Bytes Read(string const& name) const
    {
        if (auto it = embedded.find(name); it != embedded.end())
            return {it->second.begin(),it->second.end()};
        for (auto const& folder : folders)
        {
            auto bytes = ReadFile(folder/name);
            if (!bytes.empty()) return bytes;
        }
        auto it = packed.find(name);
        if (it == packed.end()) return {};
        auto const& entry = it->second;
        Bytes bytes = entry.preload;
        if (entry.length)
        {
            auto rest = ReadFile(entry.file,entry.offset,entry.length);
            Check(!rest.empty(), "Missing VPK chunk");
            bytes.insert(bytes.end(),rest.begin(),rest.end());
        }
        return bytes;
    }

    Key MaterialKeys(string const& name, int depth = 0) const
    {
        Check(depth < 12, "VMT include cycle");
        auto key = ReadKeys(Read(AssetName(name,".vmt")));
        if (key.name != "patch") return key;
        auto base = MaterialKeys(key.Get("include"),depth+1);
        for (auto& block : key.children)
            if (block.name == "insert" || block.name == "replace")
                for (auto& value : block.children)
                {
                    auto it = std::find_if(base.children.begin(),base.children.end(),
                        [&](Key const& k){ return k.name == value.name; });
                    if (block.name == "replace" && it != base.children.end()) *it = value;
                    if (block.name == "insert" && it == base.children.end()) base.children.push_back(value);
                }
        return base;
    }
};

Vec Tint(string text)
{
    if (text.empty()) return {1,1,1};
    float scale = text.find('{') == string::npos ? 1.f : 1.f/255.f;
    for (char& c : text)
        if (c == '[' || c == ']' || c == '{' || c == '}' || c == ',') c = ' ';
    std::istringstream in(text);
    Vec v;
    Check(bool(in >> v.x), "Invalid material color");
    if (!(in >> v.y >> v.z)) v.y = v.z = v.x;
    return v*scale;
}

void Transform(Layer& layer, string const& text)
{
    if (text.empty()) return;
    float x=.5f, y=.5f, sx=1, sy=1, angle=0, tx=0, ty=0;
    std::istringstream input(Normalize(text));
    for (string key; input >> key;)
    {
        if (key == "center") input >> x >> y;
        else if (key == "scale") input >> sx >> sy;
        else if (key == "rotate") input >> angle;
        else if (key == "translate") input >> tx >> ty;
        else throw std::runtime_error("Invalid texture transform");
        Check(bool(input), "Invalid texture transform parameters");
    }
    angle *= std::numbers::pi_v<float>/180;
    float c = std::cos(angle), s = std::sin(angle);
    layer.u = {c*sx,-s*sy,tx+x-c*sx*x+s*sy*y};
    layer.v = {s*sx, c*sy,ty+y-s*sx*x-c*sy*y};
}
SurfaceRole Role(int flags, string const& name)
{
    if ((flags & (SURF_SKY | SURF_SKY2D)) || name == "tools/toolsskybox" || name == "tools/toolsskybox2d")
        return SurfaceRole::Sky;
    // Hint and skip also carry SURF_NODRAW. Test them before solid blockers.
    if ((flags & (SURF_HINT | SURF_SKIP | SURF_TRIGGER)) ||
        name == "tools/toolshint" || name == "tools/toolsskip" || name == "tools/toolstrigger" ||
        name == "tools/toolsclip" || name == "tools/toolsplayerclip" || name == "tools/toolsnpcclip" ||
        name == "tools/toolsorigin" || name == "tools/toolsareaportal" || name == "tools/toolsblock_los" ||
        name == "tools/toolsblockbullets" || name == "tools/toolsinvisibleladder")
        return SurfaceRole::Ignore;
    if ((flags & SURF_NODRAW) || name.starts_with("tools/"))
        return SurfaceRole::Blocker;
    return SurfaceRole::Diffuse;
}
}  // namespace

MaterialLibrary LoadMaterials(Bsp const& bsp, Options const& options)
{
    MaterialLibrary lib;
    auto materials = bsp.Read<Material>(TexData);
    auto strings = bsp.Read<uint8_t>(StringData);
    auto table = bsp.Read<int>(StringTable);
    Assets files;
    if (!table.empty())
    {
        auto root = fs::absolute(options.input).parent_path();
        if (Normalize(root.filename().string()) == "maps") root = root.parent_path();
        if (!options.game.empty()) root = options.game;
        files.Mount(root);
        auto const& pak = bsp.header.lumps[PakFile];
        if (pak.length) files.MountPak(Slice(bsp.bytes,pak.offset,pak.length));
    }
    std::vector<string> names(materials.size());
    if (!table.empty())
        for (size_t i = 0; i < materials.size(); ++i)
        {
            size_t pos = table.at(materials[i].name);
            names[i] = Normalize(CString(strings,pos));
        }
    std::vector<bool> needed(materials.size());
    for (auto const& tex : bsp.Read<Texture>(TexInfo))
    {
        auto& binding = lib.bindings.emplace_back();
        binding.role = Role(tex.flags, tex.data < 0 ? string{} : names.at(tex.data));
        if (binding.role != SurfaceRole::Diffuse) continue;
        if (tex.data < 0)
        {
            binding.role = SurfaceRole::Blocker;
            continue;
        }
        needed.at(tex.data) = true;
        binding.material = uint32_t(tex.data)+1;
    }
    std::map<string,U32> cache;
    auto texture = [&](string const& name) -> U32 {
        if (name.empty()) return 0;
        auto path = AssetName(name,".vtf");
        auto [it, fresh] = cache.try_emplace(path,0);
        if (fresh)
        {
            auto bytes = files.Read(path);
            if (bytes.empty()) throw std::runtime_error("Missing " + path);
            it->second = DecodeTexture(bytes,lib.pixels);
        }
        return it->second;
    };
    int cutouts = 0, blends = 0, resolved = 0, errors = 0;
    for (size_t i = 0; i < materials.size(); ++i)
    {
        auto& dst = lib.entries.emplace_back();
        if (!needed[i]) continue;
        dst.tint = materials[i].reflectivity;
        if (table.empty()) continue;
        auto const& name = names[i];
        try
        {
            auto key = files.MaterialKeys(name);
            ShadingMaterial m;
            m.base.texture = texture(key.Get("$basetexture"));
            if (!m.base.texture)
            {
                std::cout << "No $basetexture: " << name << "\n";
                continue;
            }
            Transform(m.base,key.Get("$basetexturetransform"));
            Vec a = Tint(key.Get("$color")), b = Tint(key.Get("$color2"));
            m.tint = {a.x*b.x,a.y*b.y,a.z*b.z};
            if (key.name.find("vertexlitgeneric") != string::npos || key.name.find("unlitgeneric") != string::npos)
            {
                auto linear = [](float v) { return v > 1 ? v : std::pow(std::max(v,0.f),2.2f); };
                m.tint = {linear(m.tint.x),linear(m.tint.y),linear(m.tint.z)};
            }
            if (std::atoi(key.Get("$alphatest").c_str()) != 0)
            {
                auto ref = key.Get("$alphatestreference");
                m.cutoff = ref.empty() ? .5f : std::clamp(std::stof(ref),0.f,1.f);
                Check(std::isfinite(m.cutoff), "Invalid alpha reference");
                if (m.cutoff == 0) m.cutoff = .5f;
                ++cutouts;
            }
            dst = m;
            ++resolved;
            if (key.name.find("worldvertextransition") != string::npos)
            {
                Layer second = m.base;
                second.texture = texture(key.Get("$basetexture2"));
                Transform(second,key.Get("$basetexturetransform2"));
                if (second.texture)
                {
                    dst.second = second;
                    ++blends;
                    dst.blendMask = texture(key.Get("$blendmodulatetexture"));
                }
            }
        }
        catch (std::exception const& e)
        {
            if (++errors <= 10) std::cerr << "Material " << name << ": " << e.what() << "\n";
        }
    }
    size_t diffuse = std::count(needed.begin(),needed.end(),true);
    std::cout << "Materials: " << resolved << "/" << diffuse << " textured, "
              << diffuse-resolved << " BSP fallbacks, " << materials.size()-diffuse << " excluded, "
              << cutouts << " alpha-tested, "
              << blends << " transitions, " << errors << " errors, "
              << lib.pixels.size()*4/(1024*1024) << " MiB\n";
    return lib;
}
}  // namespace bake
