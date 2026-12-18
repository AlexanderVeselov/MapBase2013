#pragma once

#include "vgui_controls/Panel.h"

#include <memory>

struct ImGuiContext;

// A full-screen VGUI popup that runs a Dear ImGui context: VGUI's input events feed ImGui, and
// Paint draws its frame with Source's material system, in VGUI's order over the 3D view.
// Holding the right mouse button outside ImGui hands the mouse and keyboard back to the game, to
// look and move, until it is released.
class ImGuiSourcePanel : public vgui::Panel
{
    DECLARE_CLASS_SIMPLE(ImGuiSourcePanel, vgui::Panel);

public:
    explicit ImGuiSourcePanel(char const* name);
    ~ImGuiSourcePanel() override;

    void Open();
    void Close();
    bool IsOpen() { return IsVisible(); }

protected:
    // Builds this frame's ImGui windows, between ImGui::NewFrame and ImGui::Render.
    virtual void BuildFrame() = 0;
    // A left click that ImGui did not take, at screen position x, y.
    virtual void OnViewClick(int x, int y) { (void)x; (void)y; }
    // The binding that closes the panel, also when ImGui has the keyboard.
    virtual char const* ToggleCommand() const = 0;

    void Paint() override;
    void OnThink() override;
    void OnCursorMoved(int x, int y) override;
    void OnMousePressed(vgui::MouseCode code) override;
    void OnMouseDoublePressed(vgui::MouseCode code) override;
    void OnMouseReleased(vgui::MouseCode code) override;
    void OnMouseWheeled(int delta) override;
    void OnKeyCodePressed(vgui::KeyCode code) override;
    void OnKeyCodeReleased(vgui::KeyCode code) override;
    void OnKeyTyped(wchar_t unichar) override;

private:
    struct Renderer;

    void MakeCurrent() const;
    void SetLooking(bool looking);
    void KeyEvent(vgui::KeyCode code, bool down);

    ImGuiContext* context_ = nullptr;
    std::unique_ptr<Renderer> renderer_;
    double last_time_ = 0.0;
    // The right mouse button gave the mouse and keyboard to the game.
    bool looking_ = false;
};

// The VGUI scheme colors (platform/resource/SourceSchemeBase.res) as an ImGui style, with Tahoma.
void ApplySourceSchemeStyle();
