#pragma once

#include <ship/window/gui/GuiWindow.h>

// Everything drawn between these goes to the HUD window, they do nothing if it is closed
void DualScreenHud_BeginDraw();
void DualScreenHud_EndDraw();

typedef enum DualScreenHudPosition {
    DUAL_SCREEN_HUD_SEPARATE_WINDOW,
    DUAL_SCREEN_HUD_BOTTOM,
    DUAL_SCREEN_HUD_TOP,
    DUAL_SCREEN_HUD_LEFT,
    DUAL_SCREEN_HUD_RIGHT,
} DualScreenHudPosition;

class DualScreenHudWindow final : public Ship::GuiWindow {
  public:
    using GuiWindow::GuiWindow;

    void InitElement() override;
    void DrawElement() override;
    void Draw() override{};
    void UpdateElement() override{};

  private:
    void DrawAfterGame();
};
