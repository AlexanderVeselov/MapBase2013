#include "cbase.h"
#include "imgui_source_panel.h"

#include "cdll_client_int.h"
#include "ienginevgui.h"
#include "igameuifuncs.h"
#include "inputsystem/iinputsystem.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imesh.h"
#include "materialsystem/itexture.h"
#include "mathlib/vmatrix.h"
#include "pixelwriter.h"
#include "tier0/platform.h"
#include "vgui/IInput.h"
#include "vgui/ISurface.h"
#include "vtf/vtf.h"

#include <imgui.h>

#include <cstdlib>
#include <filesystem>
#include <vector>

namespace
{
// An ImGui texture as a procedural Source texture and the unlit, vertex-colored material that draws
// with it. The regenerator copies ImGui's pixels whenever Source asks, also after a device reset.
struct SourceTexture final : ITextureRegenerator
{
    ImTextureData* data = nullptr;
    ITexture* texture = nullptr;
    IMaterial* material = nullptr;

    void RegenerateTextureBits(ITexture*, IVTFTexture* vtf, Rect_t*) override
    {
        if (!data)
            return;
        // Source picks the format it stores the texture in.
        CPixelWriter writer;
        writer.SetPixelMemory(vtf->Format(), vtf->ImageData(0, 0, 0), vtf->RowSizeInBytes(0));
        int const width = (std::min)(vtf->Width(), data->Width);
        int const height = (std::min)(vtf->Height(), data->Height);
        for (int y = 0; y < height; ++y)
        {
            writer.Seek(0, y);
            unsigned char const* source = static_cast<unsigned char const*>(data->GetPixelsAt(0, y));
            for (int x = 0; x < width; ++x)
            {
                if (data->Format == ImTextureFormat_RGBA32)
                    writer.WritePixel(source[4 * x], source[4 * x + 1], source[4 * x + 2], source[4 * x + 3]);
                else
                    writer.WritePixel(255, 255, 255, source[x]);
            }
        }
    }
    void Release() override {}
};
}

struct ImGuiSourcePanel::Renderer
{
    std::vector<std::unique_ptr<SourceTexture>> textures;
    int next_id = 0;

    ~Renderer()
    {
        for (auto& texture : textures)
            Destroy(*texture);
    }

    static void Destroy(SourceTexture& texture)
    {
        if (texture.material)
        {
            texture.material->DecrementReferenceCount();
            texture.material->DeleteIfUnreferenced();
        }
        if (texture.texture)
        {
            texture.texture->SetTextureRegenerator(nullptr);
            texture.texture->DecrementReferenceCount();
            texture.texture->DeleteIfUnreferenced();
        }
        texture = {};
    }

    void Update(ImTextureData& data)
    {
        if (data.Status == ImTextureStatus_WantCreate)
        {
            auto texture = std::make_unique<SourceTexture>();
            texture->data = &data;
            char name[64];
            Q_snprintf(name, sizeof(name), "__rn_imgui_texture_%d", next_id);
            texture->texture = materials->CreateProceduralTexture(name, TEXTURE_GROUP_VGUI, data.Width, data.Height,
                IMAGE_FORMAT_RGBA8888, TEXTUREFLAGS_NOMIP | TEXTUREFLAGS_NOLOD | TEXTUREFLAGS_PROCEDURAL
                    | TEXTUREFLAGS_SINGLECOPY | TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT);
            texture->texture->SetTextureRegenerator(texture.get());
            texture->texture->Download();

            KeyValues* values = new KeyValues("UnlitGeneric");
            values->SetString("$basetexture", name);
            values->SetInt("$vertexcolor", 1);
            values->SetInt("$vertexalpha", 1);
            values->SetInt("$translucent", 1);
            values->SetInt("$ignorez", 1);
            values->SetInt("$nocull", 1);
            values->SetInt("$nofog", 1);
            Q_snprintf(name, sizeof(name), "__rn_imgui_material_%d", next_id++);
            // Created with one reference, which Destroy releases.
            texture->material = materials->CreateMaterial(name, values);
            // Precache it now. Bound uncached, as in VGUI's paint, it draws nothing.
            texture->material->GetMappingWidth();

            data.SetTexID(ImTextureID(intptr_t(texture->material)));
            data.BackendUserData = texture.get();
            data.SetStatus(ImTextureStatus_OK);
            textures.push_back(std::move(texture));
        }
        else if (data.Status == ImTextureStatus_WantUpdates)
        {
            if (auto* texture = static_cast<SourceTexture*>(data.BackendUserData))
                texture->texture->Download();
            data.SetStatus(ImTextureStatus_OK);
        }
        else if (data.Status == ImTextureStatus_WantDestroy)
        {
            auto* texture = static_cast<SourceTexture*>(data.BackendUserData);
            for (size_t i = 0; i < textures.size(); ++i)
                if (textures[i].get() == texture)
                {
                    Destroy(*textures[i]);
                    textures.erase(textures.begin() + i);
                    break;
                }
            data.SetTexID(ImTextureID_Invalid);
            data.BackendUserData = nullptr;
            data.SetStatus(ImTextureStatus_Destroyed);
        }
    }

    void Draw(ImDrawData const& draw_data)
    {
        if (draw_data.Textures)
            for (ImTextureData* texture : *draw_data.Textures)
                if (texture->Status != ImTextureStatus_OK)
                    Update(*texture);

        float const width = draw_data.DisplaySize.x;
        float const height = draw_data.DisplaySize.y;
        if (width <= 0.0f || height <= 0.0f || draw_data.TotalVtxCount == 0)
            return;

        // VGUI's paint state already maps screen pixels to clip space.
        CMatRenderContextPtr context(materials);
        ImVec2 const origin = draw_data.DisplayPos;
        for (ImDrawList const* list : draw_data.CmdLists)
        {
            for (ImDrawCmd const& command : list->CmdBuffer)
            {
                if (command.UserCallback)
                {
                    if (command.UserCallback != ImDrawCallback_ResetRenderState)
                        command.UserCallback(list, &command);
                    continue;
                }
                int const left = (std::max)(0, int(command.ClipRect.x - origin.x));
                int const top = (std::max)(0, int(command.ClipRect.y - origin.y));
                int const right = (std::min)(int(width), int(command.ClipRect.z - origin.x + 0.999f));
                int const bottom = (std::min)(int(height), int(command.ClipRect.w - origin.y + 0.999f));
                auto* material = reinterpret_cast<IMaterial*>(intptr_t(command.GetTexID()));
                if (right <= left || bottom <= top || !material || command.ElemCount == 0)
                    continue;
                context->SetScissorRect(left, top, right, bottom, true);

                // Unindexed triangles in chunks the dynamic buffer holds.
                int const max_vertices = (std::min)(context->GetMaxVerticesToRender(material), 30000) / 3 * 3;
                ImDrawIdx const* indices = list->IdxBuffer.Data + command.IdxOffset;
                ImDrawVert const* vertices = list->VtxBuffer.Data + command.VtxOffset;
                for (unsigned first = 0; first < command.ElemCount && max_vertices > 0; first += max_vertices)
                {
                    int const count = int((std::min)(command.ElemCount - first, unsigned(max_vertices)));
                    IMesh* mesh = context->GetDynamicMesh(false, nullptr, nullptr, material);
                    CMeshBuilder builder;
                    builder.Begin(mesh, MATERIAL_TRIANGLES, count / 3);
                    for (int i = 0; i < count; ++i)
                    {
                        ImDrawVert const& vertex = vertices[indices[first + i]];
                        builder.Position3f(vertex.pos.x - origin.x, vertex.pos.y - origin.y, 0.0f);
                        builder.Color4ub(vertex.col & 0xFF, (vertex.col >> 8) & 0xFF, (vertex.col >> 16) & 0xFF,
                            vertex.col >> 24);
                        builder.TexCoord2f(0, vertex.uv.x, vertex.uv.y);
                        builder.AdvanceVertex();
                    }
                    builder.End();
                    mesh->Draw();
                }
            }
        }
        context->SetScissorRect(0, 0, int(width), int(height), false);
    }
};

namespace
{
ImGuiKey ToImGuiKey(vgui::KeyCode code)
{
    if (code >= KEY_A && code <= KEY_Z)
        return ImGuiKey(ImGuiKey_A + (code - KEY_A));
    if (code >= KEY_0 && code <= KEY_9)
        return ImGuiKey(ImGuiKey_0 + (code - KEY_0));
    if (code >= KEY_F1 && code <= KEY_F12)
        return ImGuiKey(ImGuiKey_F1 + (code - KEY_F1));
    if (code >= KEY_PAD_0 && code <= KEY_PAD_9)
        return ImGuiKey(ImGuiKey_Keypad0 + (code - KEY_PAD_0));
    switch (code)
    {
    case KEY_TAB: return ImGuiKey_Tab;
    case KEY_LEFT: return ImGuiKey_LeftArrow;
    case KEY_RIGHT: return ImGuiKey_RightArrow;
    case KEY_UP: return ImGuiKey_UpArrow;
    case KEY_DOWN: return ImGuiKey_DownArrow;
    case KEY_PAGEUP: return ImGuiKey_PageUp;
    case KEY_PAGEDOWN: return ImGuiKey_PageDown;
    case KEY_HOME: return ImGuiKey_Home;
    case KEY_END: return ImGuiKey_End;
    case KEY_INSERT: return ImGuiKey_Insert;
    case KEY_DELETE: return ImGuiKey_Delete;
    case KEY_BACKSPACE: return ImGuiKey_Backspace;
    case KEY_SPACE: return ImGuiKey_Space;
    case KEY_ENTER: return ImGuiKey_Enter;
    case KEY_PAD_ENTER: return ImGuiKey_KeypadEnter;
    case KEY_ESCAPE: return ImGuiKey_Escape;
    case KEY_PAD_DECIMAL: return ImGuiKey_KeypadDecimal;
    case KEY_PAD_MINUS: return ImGuiKey_KeypadSubtract;
    case KEY_PAD_PLUS: return ImGuiKey_KeypadAdd;
    case KEY_MINUS: return ImGuiKey_Minus;
    case KEY_EQUAL: return ImGuiKey_Equal;
    case KEY_PERIOD: return ImGuiKey_Period;
    case KEY_COMMA: return ImGuiKey_Comma;
    case KEY_LCONTROL: return ImGuiKey_LeftCtrl;
    case KEY_RCONTROL: return ImGuiKey_RightCtrl;
    case KEY_LSHIFT: return ImGuiKey_LeftShift;
    case KEY_RSHIFT: return ImGuiKey_RightShift;
    case KEY_LALT: return ImGuiKey_LeftAlt;
    case KEY_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

int ToImGuiButton(vgui::MouseCode code)
{
    switch (code)
    {
    case MOUSE_LEFT: return ImGuiMouseButton_Left;
    case MOUSE_RIGHT: return ImGuiMouseButton_Right;
    case MOUSE_MIDDLE: return ImGuiMouseButton_Middle;
    default: return -1;
    }
}

ImVec4 SchemeColor(int r, int g, int b, int a)
{
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}
}

void ApplySourceSchemeStyle()
{
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();
    // VGUI draws square, thin-bordered controls; Frame.ClientInsetX/Y pad the client area.
    style.WindowRounding = style.ChildRounding = style.FrameRounding = style.PopupRounding = 0.0f;
    style.ScrollbarRounding = style.GrabRounding = style.TabRounding = 0.0f;
    style.WindowBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.WindowPadding = ImVec2(8.0f, 6.0f);
    style.FramePadding = ImVec2(6.0f, 3.0f);
    style.ItemSpacing = ImVec2(8.0f, 5.0f);
    style.ScrollbarSize = 14.0f;
    style.GrabMinSize = 10.0f;
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);

    ImVec4 const white = SchemeColor(255, 255, 255, 255);
    ImVec4 const off_white = SchemeColor(221, 221, 221, 255);
    ImVec4 const orange = SchemeColor(255, 155, 0, 255);
    ImVec4 const transparent_black = SchemeColor(0, 0, 0, 128);
    ImVec4 const blank = SchemeColor(0, 0, 0, 0);
    ImVec4 const border_bright = SchemeColor(200, 200, 200, 196);
    ImVec4 const border_dark = SchemeColor(40, 40, 40, 196);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = off_white;                                  // Label.TextColor
    colors[ImGuiCol_TextDisabled] = SchemeColor(117, 117, 117, 255);    // Label.DisabledFgColor1
    colors[ImGuiCol_WindowBg] = SchemeColor(160, 160, 160, 255);        // Frame.BgColor, opaque
    colors[ImGuiCol_ChildBg] = blank;
    colors[ImGuiCol_PopupBg] = SchemeColor(112, 112, 112, 240);         // Menu.BgColor over a frame, opaque
    colors[ImGuiCol_Border] = border_bright;                            // Border.Bright
    colors[ImGuiCol_BorderShadow] = border_dark;                        // Border.Dark
    colors[ImGuiCol_FrameBg] = transparent_black;                       // TextEntry.BgColor
    colors[ImGuiCol_FrameBgHovered] = SchemeColor(0, 0, 0, 160);
    colors[ImGuiCol_FrameBgActive] = SchemeColor(0, 0, 0, 192);
    colors[ImGuiCol_TitleBg] = blank;                                   // FrameTitleBar.BgColor
    colors[ImGuiCol_TitleBgActive] = blank;
    colors[ImGuiCol_TitleBgCollapsed] = SchemeColor(160, 160, 160, 128);
    colors[ImGuiCol_MenuBarBg] = blank;
    colors[ImGuiCol_ScrollbarBg] = transparent_black;
    colors[ImGuiCol_ScrollbarGrab] = SchemeColor(255, 255, 255, 64);    // ScrollBarSlider.BgColor
    colors[ImGuiCol_ScrollbarGrabHovered] = SchemeColor(255, 255, 255, 96);
    colors[ImGuiCol_ScrollbarGrabActive] = SchemeColor(255, 255, 255, 128);
    colors[ImGuiCol_CheckMark] = white;                                 // CheckButton.Check
    colors[ImGuiCol_SliderGrab] = SchemeColor(108, 108, 108, 255);      // Slider.NobColor
    colors[ImGuiCol_SliderGrabActive] = SchemeColor(150, 150, 150, 255);
    colors[ImGuiCol_Button] = blank;                                    // Button.BgColor
    colors[ImGuiCol_ButtonHovered] = SchemeColor(255, 255, 255, 24);
    colors[ImGuiCol_ButtonActive] = SchemeColor(0, 0, 0, 96);
    colors[ImGuiCol_Header] = orange;                                   // ListPanel.SelectedBgColor
    colors[ImGuiCol_HeaderHovered] = SchemeColor(255, 155, 0, 128);     // ListPanel.SelectedOutOfFocusBgColor
    colors[ImGuiCol_HeaderActive] = orange;
    colors[ImGuiCol_Separator] = border_dark;
    colors[ImGuiCol_SeparatorHovered] = border_bright;
    colors[ImGuiCol_SeparatorActive] = white;
    colors[ImGuiCol_ResizeGrip] = SchemeColor(200, 200, 200, 64);       // FrameGrip.Color1
    colors[ImGuiCol_ResizeGripHovered] = border_bright;
    colors[ImGuiCol_ResizeGripActive] = white;
    colors[ImGuiCol_TextSelectedBg] = SchemeColor(255, 155, 0, 128);    // TextEntry.OutOfFocusSelectedBgColor
    colors[ImGuiCol_NavCursor] = orange;
    colors[ImGuiCol_Tab] = blank;
    colors[ImGuiCol_TabHovered] = SchemeColor(255, 255, 255, 24);
    colors[ImGuiCol_TabSelected] = transparent_black;
    colors[ImGuiCol_TableHeaderBg] = transparent_black;
    colors[ImGuiCol_TableBorderStrong] = border_dark;
    colors[ImGuiCol_TableBorderLight] = border_dark;
    colors[ImGuiCol_PlotHistogram] = white;                             // ProgressBar.FgColor
    colors[ImGuiCol_ModalWindowDimBg] = transparent_black;
}

ImGuiSourcePanel::ImGuiSourcePanel(char const* name)
    : BaseClass(nullptr, name), renderer_(std::make_unique<Renderer>())
{
    SetParent(enginevgui->GetPanel(PANEL_CLIENTDLL));
    SetPaintBackgroundEnabled(false);
    SetPaintBorderEnabled(false);
    SetVisible(false);
    MakePopup(false, false);

    ImGuiContext* previous = ImGui::GetCurrentContext();
    context_ = ImGui::CreateContext();
    ImGui::SetCurrentContext(context_);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendPlatformName = "source_vgui";
    io.BackendRendererName = "source_materialsystem";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    // VGUI's Default font.
    char const* windows = getenv("WINDIR");
    std::filesystem::path const tahoma = std::filesystem::path(windows ? windows : "C:\\Windows") / "Fonts" / "tahoma.ttf";
    std::error_code error;
    if (std::filesystem::exists(tahoma, error))
        io.Fonts->AddFontFromFileTTF(tahoma.string().c_str(), 14.0f);
    if (io.Fonts->Fonts.empty())
        io.Fonts->AddFontDefault();
    ApplySourceSchemeStyle();
    ImGui::SetCurrentContext(previous);
}

ImGuiSourcePanel::~ImGuiSourcePanel()
{
    renderer_.reset();
    if (context_)
        ImGui::DestroyContext(context_);
}

void ImGuiSourcePanel::MakeCurrent() const
{
    ImGui::SetCurrentContext(context_);
}

void ImGuiSourcePanel::Open()
{
    int width, height;
    vgui::surface()->GetScreenSize(width, height);
    SetBounds(0, 0, width, height);
    SetVisible(true);
    SetLooking(false);
    MoveToFront();
    RequestFocus();
    last_time_ = Plat_FloatTime();
}

void ImGuiSourcePanel::Close()
{
    SetLooking(false);
    SetVisible(false);
    MakeCurrent();
    ImGui::GetIO().AddFocusEvent(false);
}

void ImGuiSourcePanel::SetLooking(bool looking)
{
    looking_ = looking;
    SetMouseInputEnabled(!looking);
    SetKeyBoardInputEnabled(!looking);
    if (!looking)
        RequestFocus();
    MakeCurrent();
    // Keys pressed while the game had the keyboard are not reported to ImGui.
    ImGui::GetIO().AddFocusEvent(!looking);
}

void ImGuiSourcePanel::OnThink()
{
    BaseClass::OnThink();
    if (looking_ && !inputsystem->IsButtonDown(MOUSE_RIGHT))
        SetLooking(false);
    int width, height, current_width, current_height;
    vgui::surface()->GetScreenSize(width, height);
    GetSize(current_width, current_height);
    if (width != current_width || height != current_height)
        SetBounds(0, 0, width, height);
}

void ImGuiSourcePanel::Paint()
{
    MakeCurrent();
    ImGuiIO& io = ImGui::GetIO();
    int width, height;
    GetSize(width, height);
    io.DisplaySize = ImVec2(float(width), float(height));
    double const now = Plat_FloatTime();
    io.DeltaTime = float((std::max)(now - last_time_, 1e-4));
    last_time_ = now;
    if (looking_)
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);

    ImGui::NewFrame();
    BuildFrame();
    ImGui::Render();
    renderer_->Draw(*ImGui::GetDrawData());
}

void ImGuiSourcePanel::OnCursorMoved(int x, int y)
{
    MakeCurrent();
    ImGui::GetIO().AddMousePosEvent(float(x), float(y));
}

void ImGuiSourcePanel::OnMousePressed(vgui::MouseCode code)
{
    MakeCurrent();
    ImGuiIO& io = ImGui::GetIO();
    if (code == MOUSE_RIGHT && !io.WantCaptureMouse)
    {
        SetLooking(true);
        return;
    }
    int const button = ToImGuiButton(code);
    if (button < 0)
        return;
    vgui::input()->SetMouseCapture(GetVPanel());
    io.AddMouseButtonEvent(button, true);
    if (code == MOUSE_LEFT && !io.WantCaptureMouse)
    {
        int x, y;
        vgui::input()->GetCursorPos(x, y);
        OnViewClick(x, y);
    }
}

void ImGuiSourcePanel::OnMouseDoublePressed(vgui::MouseCode code)
{
    OnMousePressed(code);
}

void ImGuiSourcePanel::OnMouseReleased(vgui::MouseCode code)
{
    MakeCurrent();
    vgui::input()->SetMouseCapture(0);
    int const button = ToImGuiButton(code);
    if (button >= 0)
        ImGui::GetIO().AddMouseButtonEvent(button, false);
}

void ImGuiSourcePanel::OnMouseWheeled(int delta)
{
    MakeCurrent();
    ImGui::GetIO().AddMouseWheelEvent(0.0f, float(delta));
}

void ImGuiSourcePanel::KeyEvent(vgui::KeyCode code, bool down)
{
    MakeCurrent();
    ImGuiIO& io = ImGui::GetIO();
    vgui::IInput* input = vgui::input();
    io.AddKeyEvent(ImGuiMod_Ctrl, input->IsKeyDown(KEY_LCONTROL) || input->IsKeyDown(KEY_RCONTROL));
    io.AddKeyEvent(ImGuiMod_Shift, input->IsKeyDown(KEY_LSHIFT) || input->IsKeyDown(KEY_RSHIFT));
    io.AddKeyEvent(ImGuiMod_Alt, input->IsKeyDown(KEY_LALT) || input->IsKeyDown(KEY_RALT));
    ImGuiKey const key = ToImGuiKey(code);
    if (key != ImGuiKey_None)
        io.AddKeyEvent(key, down);
}

void ImGuiSourcePanel::OnKeyCodePressed(vgui::KeyCode code)
{
    MakeCurrent();
    bool const typing = ImGui::GetIO().WantTextInput;
    if ((gameuifuncs && gameuifuncs->GetButtonCodeForBind(ToggleCommand()) == code && !typing)
        || (code == KEY_ESCAPE && !typing))
    {
        Close();
        return;
    }
    KeyEvent(code, true);
}

void ImGuiSourcePanel::OnKeyCodeReleased(vgui::KeyCode code)
{
    KeyEvent(code, false);
}

void ImGuiSourcePanel::OnKeyTyped(wchar_t unichar)
{
    MakeCurrent();
    if (unichar >= 32)
        ImGui::GetIO().AddInputCharacterUTF16(ImWchar16(unichar));
}
