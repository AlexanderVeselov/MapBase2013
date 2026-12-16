#include "dx9_interop.h"
#include "../source_adapter/source_occlusion_query.h"

#include "d3d12_api.hpp"
#include "d3d12_device.hpp"
#include "d3d12_image.hpp"

#include <d3d9.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace
{
using Microsoft::WRL::ComPtr;

struct SharedImage
{
    ComPtr<IDirect3DTexture9> texture;
    gpu::ImagePtr image;
};

struct SharedFrame
{
    SharedImage color;
    SharedImage depth;
    SharedImage background;
    ComPtr<IDirect3DQuery9> finished;
    ComPtr<IDirect3DQuery9> background_copied;
    bool pending = false;
};

// The shared images of one render-target size. The main view and the water reflection
// composite into targets of different sizes every frame.
struct SharedTarget
{
    std::array<SharedFrame, 2> frames;
    size_t next_frame = 0;
    UINT width = 0;
    UINT height = 0;
    uint64_t last_use = 0;
};

struct InteropState
{
    ComPtr<IDirect3DDevice9Ex> device;
    ComPtr<ID3D11Device> allocator;
    ComPtr<IDirect3DVertexShader9> vertex_shader;
    ComPtr<IDirect3DPixelShader9> pixel_shader;
    ComPtr<IDirect3DVertexDeclaration9> declaration;
    ComPtr<IDirect3DStateBlock9> saved_state;
    std::vector<SharedTarget> targets;
    // The target of the last PrepareDX9Frame, which CompositeDX9Frame draws.
    size_t current = 0;
    uint64_t use_counter = 0;
};

constexpr size_t kMaxSharedTargets = 4;

InteropState interop;

void Check(HRESULT result, char const* operation)
{
    if (FAILED(result))
    {
        char message[160];
        std::snprintf(message, sizeof(message), "%s failed (0x%08lX)", operation, static_cast<unsigned long>(result));
        throw std::runtime_error(message);
    }
}

// ShaderApi030 on Windows returns an IDirect3DQuery9 as its opaque query handle.
// Keep this backend assumption local. A different handle representation may fault
// even on QueryInterface, before it can return E_NOINTERFACE.
HRESULT QueryNativeOcclusionQuery(void* handle, IDirect3DQuery9** result)
{
    __try
    {
        return static_cast<IUnknown*>(handle)->QueryInterface(IID_PPV_ARGS(result));
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return E_NOINTERFACE;
    }
}

IDirect3DDevice9Ex* GetSourceDevice()
{
    // The material system calls ReleaseDX9Interop before resetting its resources.
    if (interop.device)
        return interop.device.Get();

    auto source_query = CreateSourceOcclusionQuery();
    if (!source_query)
        return nullptr;

    ComPtr<IDirect3DQuery9> query;
    Check(QueryNativeOcclusionQuery(source_query.get(), query.GetAddressOf()), "Query Source IDirect3DQuery9");
    if (query->GetType() != D3DQUERYTYPE_OCCLUSION)
        throw std::runtime_error("Unexpected Source DX9 query type");

    ComPtr<IDirect3DDevice9> owner;
    Check(query->GetDevice(&owner), "Get Source DX9 query device");
    Check(owner.As(&interop.device), "Query Source IDirect3DDevice9Ex");
    return interop.device.Get();
}

LUID GetAdapterLuid(IDirect3DDevice9Ex& device)
{
    D3DDEVICE_CREATION_PARAMETERS parameters = {};
    Check(device.GetCreationParameters(&parameters), "GetCreationParameters");
    ComPtr<IDirect3D9> d3d;
    Check(device.GetDirect3D(&d3d), "GetDirect3D");
    ComPtr<IDirect3D9Ex> d3d_ex;
    Check(d3d.As(&d3d_ex), "QueryInterface(IDirect3D9Ex)");
    LUID luid = {};
    Check(d3d_ex->GetAdapterLUID(parameters.AdapterOrdinal, &luid), "GetAdapterLUID");
    return luid;
}

SharedImage CreateSharedImage(gpu::D3D12Device& device, UINT width, UINT height)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    // DX9 opens both images as color render-target textures, including packed depth.
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    ComPtr<ID3D11Texture2D> texture;
    Check(interop.allocator->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D for interop");
    ComPtr<IDXGIResource> dxgi_resource;
    Check(texture.As(&dxgi_resource), "QueryInterface(IDXGIResource)");
    HANDLE handle = nullptr;
    Check(dxgi_resource->GetSharedHandle(&handle), "GetSharedHandle");

    SharedImage shared;
    Check(interop.device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
        D3DPOOL_DEFAULT, &shared.texture, &handle), "DX9 open shared texture");

    ComPtr<ID3D12Resource> resource;
    Check(device.GetD3D12Device()->OpenSharedHandle(handle, IID_PPV_ARGS(&resource)), "DX12 open shared texture");
    if (!(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        throw std::runtime_error("Shared texture cannot be used as a DX12 UAV");

    shared.image = std::make_shared<gpu::D3D12Image>(device, resource.Get(), width, height,
        gpu::ImageFormat::kBGRA8_UNorm, 1, 1, gpu::ImageFlags::kStorage | gpu::ImageFlags::kShaderResource);
    return shared;
}

struct CompositeVertex
{
    float x, y;
    float u, v;
};

void InitializeCompositor()
{
    char const* vertex_source = R"(
        float4 pixelOffset : register(c0);
        struct Output { float4 position : POSITION; float2 uv : TEXCOORD0; };
        Output main(float2 position : POSITION, float2 uv : TEXCOORD0)
        {
            Output output;
            output.position = float4(position + pixelOffset.xy, 0, 1);
            output.uv = uv;
            return output;
        }
    )";

    char const* pixel_source = R"(
        sampler2D sceneColor : register(s0);
        sampler2D packedDepth : register(s1);
        struct Output { float4 color : COLOR0; float depth : DEPTH; };
        Output main(float2 uv : TEXCOORD0)
        {
            Output output;
            output.color = tex2D(sceneColor, uv);
            float4 packed = tex2D(packedDepth, uv);
            output.depth = saturate(dot(packed, float4(1, 1.0 / 255, 1.0 / 65025, 1.0 / 16581375)));
            return output;
        }
    )";

    ComPtr<ID3DBlob> vertex_code, pixel_code;
    Check(D3DCompile(vertex_source, std::strlen(vertex_source), nullptr, nullptr, nullptr, "main", "vs_3_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vertex_code, nullptr), "Compile DX9 composite vertex shader");
    Check(D3DCompile(pixel_source, std::strlen(pixel_source), nullptr, nullptr, nullptr, "main", "ps_3_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &pixel_code, nullptr), "Compile DX9 composite pixel shader");
    Check(interop.device->CreateVertexShader(static_cast<DWORD const*>(vertex_code->GetBufferPointer()),
        &interop.vertex_shader), "Create DX9 composite vertex shader");
    Check(interop.device->CreatePixelShader(static_cast<DWORD const*>(pixel_code->GetBufferPointer()),
        &interop.pixel_shader), "Create DX9 composite pixel shader");

    D3DVERTEXELEMENT9 elements[] = {
        {0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
        {0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
        D3DDECL_END()
    };
    Check(interop.device->CreateVertexDeclaration(elements, &interop.declaration), "Create DX9 composite declaration");
    Check(interop.device->CreateStateBlock(D3DSBT_ALL, &interop.saved_state), "Create DX9 state block");
}

void WaitForDX9(SharedFrame& frame)
{
    if (!frame.pending)
        return;

    // The DX9 query is after its reads of both shared textures. Only wait when reusing their slot.
    ULONGLONG start = GetTickCount64();
    HRESULT result;
    while ((result = frame.finished->GetData(nullptr, 0, D3DGETDATA_FLUSH)) == S_FALSE)
    {
        if (GetTickCount64() - start >= 1000)
            throw std::runtime_error("Timed out waiting for the DX9 composite");
        Sleep(1);
    }
    Check(result, "Wait for DX9 composite");
    frame.pending = false;
}
}

gpu::DevicePtr CreateD3D12DeviceForD3D9Adapter(gpu::Api& api)
{
    auto* source_device = GetSourceDevice();
    if (!source_device)
        throw std::runtime_error("Cannot create Source DX9 occlusion query");

    auto& d3d12_api = static_cast<gpu::D3D12Api&>(api);
    ComPtr<IDXGIAdapter1> adapter;
    Check(d3d12_api.GetDXGIFactory()->EnumAdapterByLuid(GetAdapterLuid(*source_device), IID_PPV_ARGS(&adapter)),
        "Find Source adapter by LUID");
    auto device = std::make_unique<gpu::D3D12Device>(d3d12_api, adapter.Get());
    D3D12_FEATURE_DATA_FORMAT_SUPPORT format = {DXGI_FORMAT_B8G8R8A8_UNORM};
    Check(device->GetD3D12Device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)),
        "Check BGRA8 UAV support");
    if (!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
        throw std::runtime_error("The Source adapter does not support BGRA8 UAV writes");
    return device;
}

bool PrepareDX9Frame(gpu::Device& device, gpu::ImagePtr& color, gpu::ImagePtr& depth, gpu::ImagePtr* background)
{
    auto* source_device = GetSourceDevice();
    if (!source_device)
        return false;

    ComPtr<IDirect3DSurface9> target, depth_stencil;
    if (FAILED(source_device->GetRenderTarget(0, &target)) || FAILED(source_device->GetDepthStencilSurface(&depth_stencil)))
        return false;

    D3DSURFACE_DESC target_desc = {};
    D3DVIEWPORT9 viewport = {};
    Check(target->GetDesc(&target_desc), "Get Source render-target description");
    Check(source_device->GetViewport(&viewport), "Get Source viewport");
    if ((target_desc.Format != D3DFMT_A8R8G8B8 && target_desc.Format != D3DFMT_X8R8G8B8)
        || viewport.Width == 0 || viewport.Height == 0 || viewport.MinZ != 0.0f || viewport.MaxZ != 1.0f)
        return false;

    auto& d3d12_device = static_cast<gpu::D3D12Device&>(device);
    if (!interop.allocator)
    {
        LUID luid = GetAdapterLuid(*source_device);
        LUID d3d12_luid = d3d12_device.GetD3D12Device()->GetAdapterLuid();
        if (luid.HighPart != d3d12_luid.HighPart || luid.LowPart != d3d12_luid.LowPart)
            throw std::runtime_error("Source switched graphics adapters");

        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create interop DXGI factory");
        ComPtr<IDXGIAdapter1> adapter;
        Check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), "Find DX11 interop adapter");
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        Check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
            &interop.allocator, nullptr, nullptr), "Create DX11 texture allocator");
        InitializeCompositor();
    }

    size_t current = interop.targets.size();
    for (size_t i = 0; i < interop.targets.size(); ++i)
    {
        if (interop.targets[i].width == viewport.Width && interop.targets[i].height == viewport.Height)
            current = i;
    }
    if (current == interop.targets.size())
    {
        if (interop.targets.size() == kMaxSharedTargets)
        {
            // Replace the least recently used size, after DX9 has finished reading it.
            current = 0;
            for (size_t i = 1; i < interop.targets.size(); ++i)
            {
                if (interop.targets[i].last_use < interop.targets[current].last_use)
                    current = i;
            }
            for (auto& frame : interop.targets[current].frames)
                WaitForDX9(frame);
        }
        else
        {
            interop.targets.emplace_back();
        }

        SharedTarget target;
        for (auto& frame : target.frames)
        {
            frame.color = CreateSharedImage(d3d12_device, viewport.Width, viewport.Height);
            frame.depth = CreateSharedImage(d3d12_device, viewport.Width, viewport.Height);
            frame.background = CreateSharedImage(d3d12_device, viewport.Width, viewport.Height);
            Check(source_device->CreateQuery(D3DQUERYTYPE_EVENT, &frame.finished), "Create DX9 completion query");
            Check(source_device->CreateQuery(D3DQUERYTYPE_EVENT, &frame.background_copied),
                "Create DX9 background query");
        }
        target.width = viewport.Width;
        target.height = viewport.Height;
        interop.targets[current] = std::move(target);
    }
    interop.current = current;
    SharedTarget& shared = interop.targets[current];
    shared.last_use = ++interop.use_counter;

    auto& frame = shared.frames[shared.next_frame];
    WaitForDX9(frame);
    color = frame.color.image;
    depth = frame.depth.image;
    if (background)
    {
        // DX12 reads the copy right after this: wait until DX9 has made it.
        ComPtr<IDirect3DSurface9> surface;
        Check(frame.background.texture->GetSurfaceLevel(0, &surface), "Get DX9 background surface");
        RECT const source_rect = {static_cast<LONG>(viewport.X), static_cast<LONG>(viewport.Y),
            static_cast<LONG>(viewport.X + viewport.Width), static_cast<LONG>(viewport.Y + viewport.Height)};
        Check(source_device->StretchRect(target.Get(), &source_rect, surface.Get(), nullptr, D3DTEXF_NONE),
            "Copy Source background");
        Check(frame.background_copied->Issue(D3DISSUE_END), "Issue DX9 background query");
        ULONGLONG const start = GetTickCount64();
        HRESULT result;
        while ((result = frame.background_copied->GetData(nullptr, 0, D3DGETDATA_FLUSH)) == S_FALSE)
        {
            if (GetTickCount64() - start >= 1000)
                throw std::runtime_error("Timed out waiting for the DX9 background copy");
            Sleep(0);
        }
        Check(result, "Wait for the DX9 background copy");
        *background = frame.background.image;
    }
    return true;
}

void CompositeDX9Frame(bool preserve_background, bool replay_debug)
{
    if (interop.current >= interop.targets.size())
        return;
    SharedTarget& target = interop.targets[interop.current];
    size_t index = replay_debug ? (target.next_frame + target.frames.size() - 1) % target.frames.size() : target.next_frame;
    auto& frame = target.frames[index];
    if (replay_debug && (!interop.device || !frame.pending))
        return;
    auto& device = *interop.device.Get();
    Check(interop.saved_state->Capture(), "Capture Source render state");

    try
    {
        Check(device.SetVertexDeclaration(interop.declaration.Get()), "Set composite declaration");
        Check(device.SetVertexShader(interop.vertex_shader.Get()), "Set composite vertex shader");
        Check(device.SetPixelShader(interop.pixel_shader.Get()), "Set composite pixel shader");
        Check(device.SetTexture(0, frame.color.texture.Get()), "Bind composite color");
        Check(device.SetTexture(1, frame.depth.texture.Get()), "Bind composite depth");

        for (DWORD sampler = 0; sampler < 2; ++sampler)
        {
            Check(device.SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_POINT), "Set min filter");
            Check(device.SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_POINT), "Set mag filter");
            Check(device.SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE), "Disable mip filter");
            Check(device.SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP), "Clamp U");
            Check(device.SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP), "Clamp V");
            Check(device.SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, preserve_background && sampler == 0), "Set composite sRGB read");
        }

        struct RenderState { D3DRENDERSTATETYPE type; DWORD value; };
        RenderState const states[] = {
            {D3DRS_ZENABLE, static_cast<DWORD>(!replay_debug)}, {D3DRS_ZWRITEENABLE, static_cast<DWORD>(!replay_debug)}, {D3DRS_ZFUNC, D3DCMP_ALWAYS},
            // Transparent fragments over the native sky have accumulated premultiplied color.
            {D3DRS_ALPHABLENDENABLE, static_cast<DWORD>(preserve_background)},
            {D3DRS_SRCBLEND, D3DBLEND_ONE}, {D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA},
            {D3DRS_BLENDOP, D3DBLENDOP_ADD}, {D3DRS_SEPARATEALPHABLENDENABLE, FALSE},
            {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE},
            {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_CLIPPLANEENABLE, 0},
            {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_FOGENABLE, FALSE}, {D3DRS_DITHERENABLE, FALSE},
            {D3DRS_SRGBWRITEENABLE, static_cast<DWORD>(preserve_background)}, {D3DRS_COLORWRITEENABLE, 0xf}, {D3DRS_MULTISAMPLEMASK, 0xffffffff}
        };
        for (auto const& state : states)
            Check(device.SetRenderState(state.type, state.value), "Set DX9 composite render state");

        // DX9 evaluates at integer pixel centers. Offset the triangle by half a pixel.
        float const pixel_offset[] = {-1.0f / target.width, 1.0f / target.height, 0, 0};
        Check(device.SetVertexShaderConstantF(0, pixel_offset, 1), "Set DX9 pixel-center offset");
        CompositeVertex const triangle[] = {{-1, 1, 0, 0}, {3, 1, 2, 0}, {-1, -3, 0, 2}};
        Check(device.DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(CompositeVertex)), "Composite Source color and depth");
    }
    catch (...)
    {
        interop.saved_state->Apply();
        throw;
    }

    Check(interop.saved_state->Apply(), "Restore Source render state");
    Check(frame.finished->Issue(D3DISSUE_END), "Signal DX9 composite completion");
    frame.pending = true;
    // Signal after the last read of this image, including a diagnostic replay.
    if (!replay_debug)
        target.next_frame = (target.next_frame + 1) % target.frames.size();
}

void ReleaseDX9Interop()
{
    interop = InteropState{};
}
