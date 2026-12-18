#include "lightmap_baker.h"
#include "rt_lightmaps.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <share.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "tier0/dbg.h"

namespace
{
namespace fs = std::filesystem;

// Resolve only the installed tool next to this client.dll. No map-provided
// names, search paths or shell expansion participate in launching a process.
fs::path BakerPath()
{
    HMODULE client = nullptr;
    wchar_t path[MAX_PATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&BakerPath), &client))
        throw std::runtime_error("Cannot locate client module");
    DWORD n = GetModuleFileNameW(client, path, MAX_PATH);
    if (!n || n >= MAX_PATH)
        throw std::runtime_error("Cannot resolve client path");
    return fs::path(path).parent_path() / "vrad_rt" / "vrad_rt.exe";
}

// Only parse the compiler's progress records. Material warnings may precede
// them and a concurrent write can leave the last record incomplete.
void ReportBakeProgress(fs::path const& log, unsigned seconds)
{
    unsigned percent = 0, done = 0, total = 0;
    if (auto* file = _wfsopen(log.c_str(), L"rb", _SH_DENYNO))
    {
        std::fseek(file, 0, SEEK_END);
        long length = std::ftell(file);
        std::fseek(file, length > 1024 ? length - 1024 : 0, SEEK_SET);
        char line[256];
        while (std::fgets(line, sizeof(line), file))
        {
            unsigned p, n, count;
            char separator;
            if (std::sscanf(line, "DXR: %u%% (%u/%u%c", &p, &n, &count, &separator) == 4 &&
                separator == ' ' && count && n <= count && p <= 100)
            {
                percent = p;
                done = n;
                total = count;
            }
        }
        std::fclose(file);
    }
    if (total)
        Msg("RenderNext lightmaps: DXR %u%% (%u/%u samples, %u s)\n", percent, done, total, seconds);
    else
        Msg("RenderNext lightmaps: waiting for vrad_rt (%u s)...\n", seconds);
}

void RunBaker(fs::path const& game, fs::path const& input, bool hdr, unsigned rays)
{
    auto exe = BakerPath();
    auto log = fs::path(input).replace_extension(".log");
    std::wstring args = L"\"" + exe.wstring() + L"\" bake \"" + input.filename().wstring()
        + L"\" --game \"" + game.wstring() + L"\" --layout " + (hdr ? L"hdr" : L"ldr")
        + L" --rays " + std::to_wstring(rays) + L" --sidecar none --log \"" + log.filename().wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
            input.parent_path().c_str(), &startup, &process))
        throw std::system_error(GetLastError(), std::system_category(), "Cannot start bin/vrad_rt/vrad_rt.exe");
    CloseHandle(process.hThread);

    // Stay synchronous during level loading. Pump paint messages without
    // running input, console commands or another engine frame recursively.
    DWORD wait;
    ULONGLONG started = GetTickCount64();
    ULONGLONG next_notice = 5000;
    while ((wait = WaitForSingleObjectEx(process.hProcess, 100, FALSE)) == WAIT_TIMEOUT)
    {
        MSG msg;
        if (PeekMessageW(&msg, nullptr, WM_PAINT, WM_PAINT, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                PostQuitMessage(int(msg.wParam));
                break;
            }
            DispatchMessageW(&msg);
        }
        auto elapsed = GetTickCount64() - started;
        if (elapsed >= next_notice)
        {
            ReportBakeProgress(log, unsigned(elapsed / 1000));
            next_notice = elapsed + 5000;
        }
        if (elapsed > 30 * 60 * 1000)
            break;
    }
    DWORD code = 1;
    if (wait != WAIT_OBJECT_0)
    {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObjectEx(process.hProcess, 5000, FALSE);
    }
    else
        GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    if (wait != WAIT_OBJECT_0)
        throw std::runtime_error("Cancelled, timed out or failed waiting for vrad_rt");
    if (code != 0)
        throw std::runtime_error("vrad_rt failed (" + std::to_string(code) + "), see "
            + log.string());
}

struct BakeFiles
{
    fs::path input;
    fs::path full, no_sun, bounce, depth, ambient;

    BakeFiles(fs::path const& base, bool hdr)
        : input(base.string() + ".bsp"),
          full(base.string() + rtlight::Suffix(rtlight::Mode::Full, hdr)),
          no_sun(base.string() + rtlight::Suffix(rtlight::Mode::NoSun, hdr)),
          bounce(base.string() + rtlight::Suffix(rtlight::Mode::BounceSky, hdr)),
          depth(base.string() + rtlight::Suffix(rtlight::Mode::Depth, hdr)),
          ambient(base.string() + rtlight::Suffix(rtlight::Mode::Ambient, hdr)) {}
};
}

bool LoadOrBakeShadowLightmaps(char const* game_dir, uint64_t hash, bool hdr, void const* bsp, size_t bsp_size,
    size_t bytes, void* full, void* no_sun, bool allow_bake, unsigned rays,
    void* bounce, std::vector<uint32_t>& depths, uint32_t leaf_count, std::vector<uint8_t>& ambient, bool rebake)
try
{
    if (!game_dir || !*game_dir || !bytes)
        return false;
    fs::path game = fs::absolute(game_dir).lexically_normal();
    if (game.filename().empty()) game = game.parent_path();
    auto cache = game / "rendernext" / "lightmaps" / "v11";
    auto key = std::to_string(hash) + "_r" + std::to_string(rays);
    BakeFiles cached(cache / key, hdr);
    auto load = [&](fs::path const& path, rtlight::Mode mode, void* target)
    {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in || in.tellg() != std::streamoff(sizeof(rtlight::Header) + bytes))
            return false;
        std::vector<char> data(sizeof(rtlight::Header) + bytes);
        in.seekg(0);
        return in.read(data.data(), data.size()) &&
            rtlight::Load(data.data(), data.size(), rtlight::FileMode(mode, hdr), hash, target, bytes);
    };
    auto loadSet = [&](BakeFiles const& files)
    {
        std::vector<uint8_t> leaf_ambient;
        {
            std::ifstream in(files.ambient, std::ios::binary | std::ios::ate);
            if (!in || in.tellg() <= 0 || in.tellg() > rtlight::maxAmbientBytes) return false;
            std::vector<char> data(static_cast<size_t>(in.tellg()));
            in.seekg(0);
            if (!in.read(data.data(), data.size())
                || !rtlight::LoadAmbient(data.data(), data.size(), hdr, hash, leaf_count, leaf_ambient))
                return false;
        }
        if (!load(files.no_sun, rtlight::Mode::NoSun, no_sun)) return false;
        if (!load(files.bounce, rtlight::Mode::BounceSky, bounce)) return false;
        std::ifstream in(files.depth, std::ios::binary | std::ios::ate);
        if (!in || in.tellg() <= 0 || in.tellg() > rtlight::maxDepthBytes) return false;
        std::vector<char> data(static_cast<size_t>(in.tellg()));
        in.seekg(0);
        std::vector<uint32_t> checked;
        if (!in.read(data.data(), data.size())
            || !rtlight::LoadDepth(data.data(), data.size(), hdr, hash, bounce, bytes, checked)
            || !load(files.full, rtlight::Mode::Full, full)) return false;
        depths.swap(checked);
        ambient.swap(leaf_ambient);
        return true;
    };
    if (!rebake && loadSet(cached))
    {
        Msg("RenderNext lightmaps: cached %s shadow layers %s\n", hdr ? "HDR" : "LDR", key.c_str());
        return true;
    }
    if (!allow_bake)
        return false;

    fs::create_directories(cache);
    // Snapshot the exact bytes Source resolved, including maps mounted from
    // packages. Never pass the original BSP or manual sidecars to the writer.
    BakeFiles job(cache / (key + "-" + std::to_string(GetCurrentProcessId())), hdr);
    struct Cleanup
    {
        BakeFiles const& files;
        ~Cleanup()
        {
            std::error_code ec;
            fs::remove(files.input, ec);
            fs::remove(files.full, ec);
            fs::remove(files.no_sun, ec);
            fs::remove(files.bounce, ec);
            fs::remove(files.depth, ec);
            fs::remove(files.ambient, ec);
        }
    } cleanup{job};
    std::ofstream out(job.input, std::ios::binary);
    out.write(static_cast<char const*>(bsp), bsp_size);
    out.close();
    if (!out)
        throw std::runtime_error("Cannot write BSP snapshot");
    ULONGLONG start = GetTickCount64();
    Msg("RenderNext lightmaps: starting vrad_rt (%s), waiting for DXR bake...\n", hdr ? "HDR" : "LDR");
    RunBaker(game, job.input, hdr, rays);
    if (!loadSet(job))
        throw std::runtime_error("Invalid vrad_rt output");
    // rename replaces the files of an earlier bake with the same key.
    std::error_code ec;
    fs::rename(job.ambient, cached.ambient, ec);
    if (!ec) fs::rename(job.depth, cached.depth, ec);
    if (!ec) fs::rename(job.bounce, cached.bounce, ec);
    if (!ec) fs::rename(job.no_sun, cached.no_sun, ec);
    if (!ec) fs::rename(job.full, cached.full, ec);
    if (ec)
        Warning("RenderNext lightmaps: failed to cache shadow layers, using result for this session.\n");
    fs::remove(fs::path(job.input).replace_extension(".log"), ec);
    Msg("RenderNext lightmaps: validated %s shadow layers %s in %.1f s\n", hdr ? "HDR" : "LDR", key.c_str(),
        (GetTickCount64() - start) / 1000.0);
    return true;
}
catch (std::exception const& error)
{
    Warning("RenderNext lightmaps: %s. Keeping baked light.\n", error.what());
    return false;
}
