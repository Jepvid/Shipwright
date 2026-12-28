#include "DualScreenHud.h"

#include <algorithm>
#include <cassert>
#include <memory>
#include <optional>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <fast/Fast3dWindow.h>
#include <fast/interpreter.h>
#include <fast/resource/type/Texture.h>
#include <libultraship/bridge/consolevariablebridge.h>
#include <ship/Context.h>

#include "soh/cvar_prefixes.h"
#include "soh/frame_interpolation.h"
#include "soh/ResourceManagerHelpers.h"
#include "soh/Enhancements/cosmetics/cosmeticsTypes.h"
#include "soh/Enhancements/game-interactor/GameInteractor.h"

extern "C" {
#include "z64.h"
#include "macros.h"
#include "functions.h"
#include "variables.h"
extern PlayState* gPlayState;
void Interface_DrawEnemyHealthBar(TargetContext* targetCtx, PlayState* play);
void Interface_DrawLineupTick(PlayState* play);
float OTRGetAspectRatio();
}

#define CVAR_DUAL_SCREEN_HUD_VALUE CVarGetInteger(CVAR_WINDOW("DualScreenHud"), 0)
#define CVAR_DUAL_SCREEN_HUD_POSITION_VALUE \
    CVarGetInteger(CVAR_SETTING("DualScreenHudPosition"), DUAL_SCREEN_HUD_SEPARATE_WINDOW)

static constexpr float HUD_ASPECT_RATIO = 4.0f / 3.0f;

// Part of the game window the HUD takes up at first in single window mode
static constexpr float HUD_DOCKED_HEIGHT = 0.5f;
static constexpr float HUD_DOCKED_WIDTH = 0.35f;

// Area the minimap is enlarged into, in 320x240 HUD coordinates
static constexpr float MINIMAP_AREA_CENTER_X = 160.0f;
static constexpr float MINIMAP_AREA_CENTER_Y = 127.0f;
static constexpr float MINIMAP_AREA_WIDTH = 168.0f;
static constexpr float MINIMAP_AREA_HEIGHT = 150.0f;
static constexpr float MINIMAP_PADDING = 6.0f;

typedef struct HudPlacement {
    const char* posType;
    const char* posX;
    const char* posY;
    const char* useMargins;
    int32_t x;
    int32_t y;
} HudPlacement;

// Converts pause page coordinates on the game side to HUD coordinates
typedef struct GameToHudTransform {
    float x;
    float y;
    float scale;
} GameToHudTransform;

typedef struct SavedCVar {
    const char* name;
    std::optional<int32_t> value;
} SavedCVar;

#define HUD_PLACEMENT(element, x, y)                                                                               \
    {                                                                                                              \
        CVAR_COSMETIC("HUD." element ".PosType"), CVAR_COSMETIC("HUD." element ".PosX"),                           \
            CVAR_COSMETIC("HUD." element ".PosY"), CVAR_COSMETIC("HUD." element ".UseMargins"), x, y,              \
    }

static constexpr HudPlacement HUD_LAYOUT[] = {
    // Left column
    HUD_PLACEMENT("Rupees", 10, 14),
    HUD_PLACEMENT("SmallKey", 10, 34),
    HUD_PLACEMENT("StartButton", 28, 80),
    HUD_PLACEMENT("VisualSoA", 26, 130),
    // Above the minimap, heart positions are relative to (100, 36)
    HUD_PLACEMENT("HeartsCount", 15, -20),
    HUD_PLACEMENT("MagicBar", 104, 32),
    // Below the minimap, archery score positions are relative to (28, 0)
    HUD_PLACEMENT("Timers", 130, 205),
    HUD_PLACEMENT("Carrots", 112, 223),
    HUD_PLACEMENT("ArcheryScore", 101, 223),
    // Left and right of the hearts, A button positions are relative to (8, 8)
    HUD_PLACEMENT("AButton", 60, 5),
    HUD_PLACEMENT("BButton", 222, 14),
    // Right column
    HUD_PLACEMENT("CUpButton", 287, 14),
    HUD_PLACEMENT("CLeftButton", 282, 40),
    HUD_PLACEMENT("CDownButton", 282, 78),
    HUD_PLACEMENT("CRightButton", 282, 116),
    HUD_PLACEMENT("Dpad", 279, 160),
};

static int sHudFramebuffer = -1;
static bool sIsHudRedirected = false;
static float sMainAspectRatio = HUD_ASPECT_RATIO;
static std::optional<float> sPauseUpdateAspectRatio;
static std::vector<SavedCVar> sSavedCVars;
static std::optional<ImRect> sMinimapRect;
static ImRect sHudImageRect;
static bool sIsEquipAnimationInHudCoords = false;

static Vp sFullscreenViewport = { {
    { SCREEN_WIDTH * 2, SCREEN_HEIGHT * 2, 0x01FF, 0 },
    { SCREEN_WIDTH * 2, SCREEN_HEIGHT * 2, 0x01FF, 0 },
} };

static std::shared_ptr<Fast::Interpreter> GetInterpreter() {
    auto window = std::dynamic_pointer_cast<Fast::Fast3dWindow>(Ship::Context::GetRawInstance()->GetWindow());
    return window->GetInterpreterWeak().lock();
}

// Sets the aspect ratio HUD elements are laid out for
static void SetAspectRatio(float aspectRatio) {
    if (auto interpreter = GetInterpreter()) {
        interpreter->mCurDimensions.aspect_ratio = aspectRatio;
    } else {
        assert(false && "Lost reference to Fast::Interpreter");
    }
}

static void TargetHudWindow(Gfx** gfxP) {
    Gfx* gfx = *gfxP;
    gsSPSetFB(gfx++, sHudFramebuffer);
    gDPSetScissor(gfx++, G_SC_NON_INTERLACE, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    gSPViewport(gfx++, &sFullscreenViewport);
    *gfxP = gfx;
}

static void TargetMainWindow(Gfx** gfxP) {
    Gfx* gfx = *gfxP;
    gsSPResetFB(gfx++);
    gDPSetScissor(gfx++, G_SC_NON_INTERLACE, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    gSPViewport(gfx++, &sFullscreenViewport);
    *gfxP = gfx;
}

static void ClearHudWindow(Gfx** gfxP) {
    Gfx* gfx = *gfxP;
    gDPPipeSync(gfx++);
    gDPSetCycleType(gfx++, G_CYC_FILL);
    gDPSetRenderMode(gfx++, G_RM_NOOP, G_RM_NOOP2);
    gDPSetFillColor(gfx++, (GPACK_RGBA5551(0, 0, 0, 1) << 16) | GPACK_RGBA5551(0, 0, 0, 1));
    gDPFillRectangle(gfx++, 0, 0, SCREEN_WIDTH - 1, SCREEN_HEIGHT - 1);
    gDPPipeSync(gfx++);
    gDPSetCycleType(gfx++, G_CYC_1CYCLE);
    *gfxP = gfx;
}

static void OverrideCVar(const char* name, int32_t value) {
    std::optional<int32_t> savedValue;
    if (CVarGet(name) != nullptr) {
        savedValue = CVarGetInteger(name, 0);
    }
    sSavedCVars.push_back({ name, savedValue });
    CVarSetInteger(name, value);
}

static void PlaceHudElement(const HudPlacement& placement, int32_t x, int32_t y) {
    if (CVarGetInteger(placement.posType, ORIGINAL_LOCATION) == HIDDEN) {
        return;
    }
    OverrideCVar(placement.posType, ANCHOR_LEFT);
    OverrideCVar(placement.posX, x);
    OverrideCVar(placement.posY, y);
    OverrideCVar(placement.useMargins, 0);
}

// Gets the vanilla position and size of the current minimap
static std::optional<ImRect> GetVanillaMinimapRect(PlayState* play) {
    if (play->sceneNum >= SCENE_HYRULE_FIELD && play->sceneNum <= SCENE_OUTSIDE_GANONS_CASTLE) {
        const float x = R_OW_MINIMAP_X;
        const float y = R_OW_MINIMAP_Y;
        return ImRect(x, y, x + gMapData->owMinimapWidth[gSaveContext.mapIndex],
                      y + gMapData->owMinimapHeight[gSaveContext.mapIndex]);
    }
    if (play->sceneNum >= SCENE_DEKU_TREE && play->sceneNum <= SCENE_ICE_CAVERN) {
        const float x = R_DGN_MINIMAP_X;
        const float y = R_DGN_MINIMAP_Y;
        return ImRect(x, y, x + 96.0f, y + 85.0f);
    }
    return std::nullopt;
}

static bool IsTexelVisible(const Fast::Texture& texture, uint32_t index) {
    if (texture.Flags & TEX_FLAG_LOAD_AS_RAW) {
        return texture.ImageData[index * 4 + 3] != 0;
    }
    const uint8_t texel = (texture.ImageData[index / 2] >> (index % 2 == 0 ? 4 : 0)) & 0xF;
    return texture.Type == Fast::TextureType::GrayscaleAlpha4bpp ? (texel & 1) != 0 : texel != 0;
}

// Gets the center of the visible part of a minimap texture, as a fraction of the texture size
static ImVec2 GetVisibleCenter(const Fast::Texture& texture) {
    const uint32_t texelCount = texture.Width * texture.Height;
    const bool isRaw = texture.Flags & TEX_FLAG_LOAD_AS_RAW;
    const bool isSupported = texture.Type == Fast::TextureType::Grayscale4bpp ||
                             texture.Type == Fast::TextureType::GrayscaleAlpha4bpp ||
                             (isRaw && texture.Type == Fast::TextureType::RGBA32bpp);
    if (!isSupported || texture.ImageDataSize < (isRaw ? texelCount * 4 : texelCount / 2)) {
        return ImVec2(0.5f, 0.5f);
    }

    int32_t minX = texture.Width;
    int32_t minY = texture.Height;
    int32_t maxX = -1;
    int32_t maxY = -1;
    for (int32_t y = 0; y < texture.Height; y++) {
        for (int32_t x = 0; x < texture.Width; x++) {
            if (IsTexelVisible(texture, y * texture.Width + x)) {
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
            }
        }
    }
    if (maxX < 0) {
        return ImVec2(0.5f, 0.5f);
    }
    return ImVec2((minX + maxX + 1) / 2.0f / texture.Width, (minY + maxY + 1) / 2.0f / texture.Height);
}

static ImVec2 GetMinimapVisibleCenter(PlayState* play) {
    static std::weak_ptr<Fast::Texture> cachedTexture;
    static ImVec2 cachedCenter;

    const char* name = play->interfaceCtx.mapSegmentName[0];
    if (name == nullptr) {
        return ImVec2(0.5f, 0.5f);
    }
    const auto texture = std::dynamic_pointer_cast<Fast::Texture>(ResourceMgr_GetResourceByNameHandlingMQ(name));
    if (texture == nullptr) {
        return ImVec2(0.5f, 0.5f);
    }
    if (cachedTexture.lock() != texture) {
        cachedTexture = texture;
        cachedCenter = GetVisibleCenter(*texture);
    }
    const bool isMirrored = CVarGetInteger(CVAR_ENHANCEMENT("MirroredWorld"), 0);
    return ImVec2(isMirrored ? 1.0f - cachedCenter.x : cachedCenter.x, cachedCenter.y);
}

// Checks for the pause states that draw the pause pages, excluding game over and the debug editor
static bool IsPauseMenuDrawn(PlayState* play) {
    const PauseContext& pauseCtx = play->pauseCtx;
    return pauseCtx.debugState == 0 && ((pauseCtx.state >= 4 && pauseCtx.state <= 7) || pauseCtx.state == 0x12);
}

// The pause menu stays on the game side in single window mode
static bool IsPauseMenuRedirected(PlayState* play) {
    return CVAR_DUAL_SCREEN_HUD_VALUE && CVAR_DUAL_SCREEN_HUD_POSITION_VALUE == DUAL_SCREEN_HUD_SEPARATE_WINDOW &&
           IsPauseMenuDrawn(play);
}

static void RestoreHudLayout() {
    for (const SavedCVar& saved : sSavedCVars) {
        if (saved.value.has_value()) {
            CVarSetInteger(saved.name, *saved.value);
        } else {
            CVarClear(saved.name);
        }
    }
    sSavedCVars.clear();
}

// Temporarily replaces the HUD placement settings with the layout of the HUD window
static void ApplyHudLayout(PlayState* play) {
    RestoreHudLayout();
    for (const HudPlacement& placement : HUD_LAYOUT) {
        PlaceHudElement(placement, placement.x, placement.y);
    }
    OverrideCVar(CVAR_COSMETIC("HUD.Hearts.UseMargins"), 0);
    OverrideCVar(CVAR_COSMETIC("HUD.Hearts.LineLength"), 10);
    OverrideCVar(CVAR_ENHANCEMENT("FixDungeonMinimapIcon"), 1);

    // The minimap isn't drawn while the pause pages are
    sMinimapRect = IsPauseMenuDrawn(play) ? std::nullopt : GetVanillaMinimapRect(play);
    if (sMinimapRect.has_value()) {
        // Minimap positions are relative to the vanilla position
        static constexpr HudPlacement minimap = HUD_PLACEMENT("Minimap", 0, 0);
        const ImVec2 size = sMinimapRect->GetSize();
        const ImVec2 visibleCenter = GetMinimapVisibleCenter(play);
        const float centerX = sMinimapRect->Min.x + size.x * visibleCenter.x;
        const float centerY = sMinimapRect->Min.y + size.y * visibleCenter.y;
        const int32_t offsetX = static_cast<int32_t>(MINIMAP_AREA_CENTER_X - centerX);
        const int32_t offsetY = static_cast<int32_t>(MINIMAP_AREA_CENTER_Y - centerY);
        PlaceHudElement(minimap, offsetX, offsetY);
        sMinimapRect = ImRect(centerX + offsetX - size.x / 2.0f, centerY + offsetY - size.y / 2.0f,
                              centerX + offsetX + size.x / 2.0f, centerY + offsetY + size.y / 2.0f);
    }
}

static void CreateHudFramebuffer() {
    if (sHudFramebuffer == -1) {
        sHudFramebuffer = gfx_create_framebuffer(SCREEN_WIDTH, SCREEN_HEIGHT, SCREEN_WIDTH, SCREEN_HEIGHT, true, true);
    }
}

static void BeginHudWindowDraw(PlayState* play) {
    CreateHudFramebuffer();

    sMainAspectRatio = OTRGetAspectRatio();
    SetAspectRatio(HUD_ASPECT_RATIO);
    ApplyHudLayout(play);

    OPEN_DISPS(play->state.gfxCtx);
    TargetHudWindow(&OVERLAY_DISP);
    CLOSE_DISPS(play->state.gfxCtx);
}

static void EndHudWindowDraw(PlayState* play) {
    OPEN_DISPS(play->state.gfxCtx);
    TargetMainWindow(&OVERLAY_DISP);
    CLOSE_DISPS(play->state.gfxCtx);

    RestoreHudLayout();
    SetAspectRatio(sMainAspectRatio);
}

void DualScreenHud_BeginDraw() {
    if (CVAR_DUAL_SCREEN_HUD_VALUE) {
        BeginHudWindowDraw(gPlayState);
    }
}

void DualScreenHud_EndDraw() {
    if (CVAR_DUAL_SCREEN_HUD_VALUE) {
        EndHudWindowDraw(gPlayState);
    }
}

static void DrawPauseMenuOnHudWindow(PlayState* play) {
    CreateHudFramebuffer();

    OPEN_DISPS(play->state.gfxCtx);
    TargetHudWindow(&POLY_OPA_DISP);
    KaleidoScopeCall_Draw(play);
    TargetMainWindow(&POLY_OPA_DISP);
    CLOSE_DISPS(play->state.gfxCtx);
}

static void DrawHudOnHudWindow(PlayState* play) {
    CreateHudFramebuffer();

    // WORK_DISP runs before everything else that draws on the HUD window
    OPEN_DISPS(play->state.gfxCtx);
    TargetHudWindow(&WORK_DISP);
    ClearHudWindow(&WORK_DISP);
    TargetMainWindow(&WORK_DISP);
    CLOSE_DISPS(play->state.gfxCtx);

    BeginHudWindowDraw(play);
    Interface_Draw(play);
    EndHudWindowDraw(play);
}

// Draws a part of the HUD that has to line up with the 3D scene
static void DrawOnMainWindow(PlayState* play, void (*draw)(PlayState*)) {
    OPEN_DISPS(play->state.gfxCtx);
    SetAspectRatio(sMainAspectRatio);
    TargetMainWindow(&OVERLAY_DISP);
    draw(play);
    TargetHudWindow(&OVERLAY_DISP);
    SetAspectRatio(HUD_ASPECT_RATIO);
    CLOSE_DISPS(play->state.gfxCtx);
}

static std::optional<GameToHudTransform> GetGameToHudTransform() {
    const ImGuiWindow* gameWindow = ImGui::FindWindowByName("Main Game");
    const auto interpreter = GetInterpreter();
    if (gameWindow == nullptr || interpreter == nullptr || sHudImageRect.GetHeight() <= 0.0f) {
        return std::nullopt;
    }

    const float aspectRatio =
        static_cast<float>(interpreter->mCurDimensions.width) / static_cast<float>(interpreter->mCurDimensions.height);
    const float gameScale = std::min(gameWindow->Size.y, gameWindow->Size.x / aspectRatio) / SCREEN_HEIGHT;
    const float hudScale = sHudImageRect.GetHeight() / SCREEN_HEIGHT;
    if (gameScale <= 0.0f) {
        return std::nullopt;
    }
    const ImVec2 gameCenter = gameWindow->Rect().GetCenter();
    const ImVec2 hudCenter = sHudImageRect.GetCenter();
    return GameToHudTransform{ (gameCenter.x - hudCenter.x) / hudScale, (hudCenter.y - gameCenter.y) / hudScale,
                               gameScale / hudScale };
}

// Switches the equip animation to HUD coordinates once it starts to move from the pause page to the button
static void UpdateEquipAnimation(PlayState* play) {
    PauseContext* pauseCtx = &play->pauseCtx;
    if (pauseCtx->state != 6 || pauseCtx->unk_1E4 != 3) {
        sIsEquipAnimationInHudCoords = false;
        return;
    }
    // Items from 0xBF are the magic arrow effect, which stays on the pause page
    if (sIsEquipAnimationInHudCoords || !CVAR_DUAL_SCREEN_HUD_VALUE || IsPauseMenuRedirected(play) ||
        pauseCtx->equipTargetItem >= 0xBF) {
        return;
    }
    const auto transform = GetGameToHudTransform();
    if (!transform.has_value()) {
        return;
    }

    pauseCtx->equipAnimX = static_cast<s16>(pauseCtx->equipAnimX * transform->scale + transform->x * 10.0f);
    pauseCtx->equipAnimY = static_cast<s16>(pauseCtx->equipAnimY * transform->scale + transform->y * 10.0f);
    // WREG(90) is the icon size and WREG(87) how much it shrinks on the way
    const s16 finalSize = WREG(90) - WREG(87);
    WREG(90) = static_cast<s16>(WREG(90) * transform->scale);
    WREG(87) = WREG(90) - finalSize;
    sIsEquipAnimationInHudCoords = true;
}

static void DrawEquipIcon(PlayState* play, float x, float y, float size) {
    const PauseContext& pauseCtx = play->pauseCtx;
    const int32_t left = static_cast<int32_t>((x + SCREEN_WIDTH / 2) * 4.0f);
    const int32_t top = static_cast<int32_t>((SCREEN_HEIGHT / 2 - y) * 4.0f);
    const int32_t sizeFixed = static_cast<int32_t>(size * 4.0f);
    const int32_t textureStep = static_cast<int32_t>(32.0f / size * (1 << 10));

    OPEN_DISPS(play->state.gfxCtx);
    Gfx_SetupDL_39Overlay(play->state.gfxCtx);
    gDPSetCombineMode(OVERLAY_DISP++, G_CC_MODULATERGBA_PRIM, G_CC_MODULATERGBA_PRIM);
    gDPSetPrimColor(OVERLAY_DISP++, 0, 0, 255, 255, 255, pauseCtx.equipAnimAlpha);
    gDPLoadTextureBlock(OVERLAY_DISP++, gItemIcons[pauseCtx.equipTargetItem], G_IM_FMT_RGBA, G_IM_SIZ_32b, 32, 32, 0,
                        G_TX_NOMIRROR | G_TX_WRAP, G_TX_NOMIRROR | G_TX_WRAP, G_TX_NOMASK, G_TX_NOMASK, G_TX_NOLOD,
                        G_TX_NOLOD);
    gSPWideTextureRectangle(OVERLAY_DISP++, left, top, left + sizeFixed, top + sizeFixed, G_TX_RENDERTILE, 0, 0,
                            textureStep, textureStep);
    CLOSE_DISPS(play->state.gfxCtx);
}

// Draws the moving equip icon on both sides, each side cuts off the part that is outside of it
static void DrawEquipAnimation(PlayState* play) {
    const float x = play->pauseCtx.equipAnimX / 10.0f;
    const float y = play->pauseCtx.equipAnimY / 10.0f;
    const float size = WREG(90) / 10.0f;
    DrawEquipIcon(play, x, y, size);

    const auto transform = GetGameToHudTransform();
    if (transform.has_value()) {
        OPEN_DISPS(play->state.gfxCtx);
        TargetMainWindow(&OVERLAY_DISP);
        DrawEquipIcon(play, (x - transform->x) / transform->scale, (y - transform->y) / transform->scale,
                      size / transform->scale);
        TargetHudWindow(&OVERLAY_DISP);
        CLOSE_DISPS(play->state.gfxCtx);
    }
}

// Draws the minimap part of the HUD texture again, scaled up to fill the minimap area
static void DrawEnlargedMinimap(ImTextureID texture, const ImVec2& origin, float scale) {
    ImRect source = *sMinimapRect;
    source.Expand(MINIMAP_PADDING);
    const float zoom =
        std::max(1.0f, std::min(MINIMAP_AREA_WIDTH / source.GetWidth(), MINIMAP_AREA_HEIGHT / source.GetHeight()));

    const ImVec2 center(origin.x + MINIMAP_AREA_CENTER_X * scale, origin.y + MINIMAP_AREA_CENTER_Y * scale);
    const ImVec2 halfSize(source.GetWidth() * zoom * scale / 2.0f, source.GetHeight() * zoom * scale / 2.0f);
    ImGui::GetWindowDrawList()->AddImage(texture, ImVec2(center.x - halfSize.x, center.y - halfSize.y),
                                         ImVec2(center.x + halfSize.x, center.y + halfSize.y),
                                         ImVec2(source.Min.x / SCREEN_WIDTH, source.Min.y / SCREEN_HEIGHT),
                                         ImVec2(source.Max.x / SCREEN_WIDTH, source.Max.y / SCREEN_HEIGHT));
}

static void DrawHudTexture() {
    if (gPlayState == nullptr || !sIsHudRedirected) {
        return;
    }

    const ImVec2 available = ImGui::GetContentRegionAvail();
    const ImVec2 size(std::min(available.x, available.y * HUD_ASPECT_RATIO),
                      std::min(available.y, available.x / HUD_ASPECT_RATIO));
    const ImVec2 cursor = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(cursor.x + (available.x - size.x) / 2.0f, cursor.y + (available.y - size.y) / 2.0f));

    const auto interpreter = GetInterpreter();
    if (!interpreter) {
        assert(false && "Lost reference to Fast::Interpreter");
        return;
    }
    void* texture = interpreter->GetCurrentRenderingAPI()->GetFramebufferTextureId(sHudFramebuffer);
    ImGui::Image(reinterpret_cast<ImTextureID>(texture), size);
    sHudImageRect = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());

    if (sMinimapRect.has_value()) {
        DrawEnlargedMinimap(reinterpret_cast<ImTextureID>(texture), ImGui::GetItemRectMin(), size.x / SCREEN_WIDTH);
    }
}

void DualScreenHudWindow::DrawAfterGame() {
    if (!IsVisible()) {
        return;
    }
    DrawElement();
    // Sync up the IsVisible flag if it was changed by ImGui
    SyncVisibilityConsoleVariable();
}

static ImGuiDir GetDockSide(int32_t position) {
    switch (position) {
        case DUAL_SCREEN_HUD_BOTTOM:
            return ImGuiDir_Down;
        case DUAL_SCREEN_HUD_TOP:
            return ImGuiDir_Up;
        case DUAL_SCREEN_HUD_LEFT:
            return ImGuiDir_Left;
        case DUAL_SCREEN_HUD_RIGHT:
            return ImGuiDir_Right;
        default:
            return ImGuiDir_None;
    }
}

// Gets the side of the split the window is currently docked to
static ImGuiDir GetCurrentDockSide(const ImGuiDockNode* node) {
    const ImGuiDockNode* parent = node->ParentNode;
    if (parent == nullptr) {
        return ImGuiDir_None;
    }
    const bool isFirst = parent->ChildNodes[0] == node;
    if (parent->SplitAxis == ImGuiAxis_X) {
        return isFirst ? ImGuiDir_Left : ImGuiDir_Right;
    }
    return isFirst ? ImGuiDir_Up : ImGuiDir_Down;
}

// Docks the HUD window to a side of the game at the start of the next frame
static void DockToGame(ImGuiWindow* hudWindow, ImGuiDir side) {
    ImGuiWindow* gameWindow = ImGui::FindWindowByName("Main Game");
    if (gameWindow == nullptr || gameWindow->DockNode == nullptr) {
        return;
    }

    // The ratio is the size of the left or top part
    const float hudRatio = side == ImGuiDir_Left || side == ImGuiDir_Right ? HUD_DOCKED_WIDTH : HUD_DOCKED_HEIGHT;
    const float splitRatio = side == ImGuiDir_Left || side == ImGuiDir_Up ? hudRatio : 1.0f - hudRatio;
    ImGui::DockContextQueueDock(ImGui::GetCurrentContext(), gameWindow, gameWindow->DockNode, hudWindow, side,
                                splitRatio, false);
}

void DualScreenHudWindow::DrawElement() {
    const ImGuiDir side = GetDockSide(CVAR_DUAL_SCREEN_HUD_POSITION_VALUE);
    const ImGuiWindow* previousWindow = ImGui::FindWindowByName(GetName().c_str());
    const ImGuiDockNode* dockNode = previousWindow != nullptr ? previousWindow->DockNode : nullptr;

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoFocusOnAppearing;
    if (side == ImGuiDir_None || (dockNode != nullptr && GetCurrentDockSide(dockNode) != side)) {
        // Undocks the window if it is docked
        flags |= ImGuiWindowFlags_NoDocking;
    }

    const ImGuiIO& io = ImGui::GetIO();
    if (side != ImGuiDir_None) {
        ImGuiWindowClass windowClass;
        windowClass.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar;
        ImGui::SetNextWindowClass(&windowClass);
    } else if ((io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) &&
               (io.BackendFlags & ImGuiBackendFlags_PlatformHasViewports)) {
        // Always use a separate OS window with native decorations
        ImGuiWindowClass windowClass;
        windowClass.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
        windowClass.ViewportFlagsOverrideClear = ImGuiViewportFlags_NoDecoration | ImGuiViewportFlags_NoTaskBarIcon;
        ImGui::SetNextWindowClass(&windowClass);
        flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize;
    }

    ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_FirstUseEver);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    if (ImGui::Begin(GetName().c_str(), &mIsVisible, flags)) {
        DrawHudTexture();
    }
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    if (side != ImGuiDir_None && window->DockId == 0) {
        DockToGame(window, side);
    }
}

void DualScreenHudWindow::InitElement() {
    // The framebuffer texture can be recreated after regular windows are drawn
    ImGuiContextHook hook;
    hook.Type = ImGuiContextHookType_EndFramePre;
    hook.UserData = this;
    hook.Callback = [](ImGuiContext*, ImGuiContextHook* self) {
        static_cast<DualScreenHudWindow*>(self->UserData)->DrawAfterGame();
    };
    ImGui::AddContextHook(ImGui::GetCurrentContext(), &hook);

    REGISTER_VB_SHOULD(VB_DRAW_HUD, {
        PlayState* play = va_arg(args, PlayState*);
        // The game over fade is part of the HUD and has to cover the main window
        sIsHudRedirected = CVAR_DUAL_SCREEN_HUD_VALUE && *should && play->interfaceCtx.unk_244 == 0;
        if (sIsHudRedirected) {
            *should = false;
            DrawHudOnHudWindow(play);
        }
    });

    REGISTER_VB_SHOULD(VB_DRAW_PAUSE_MENU, {
        PlayState* play = va_arg(args, PlayState*);
        if (*should && IsPauseMenuRedirected(play)) {
            *should = false;
            DrawPauseMenuOnHudWindow(play);
        }
    });

    // The equip animation gets its target from the HUD placement during the pause menu update
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnKaleidoUpdate>([] {
        const PauseContext& pauseCtx = gPlayState->pauseCtx;
        if (CVAR_DUAL_SCREEN_HUD_VALUE && pauseCtx.debugState == 0 && pauseCtx.state == 6 && pauseCtx.unk_1E4 == 3) {
            sPauseUpdateAspectRatio = OTRGetAspectRatio();
            SetAspectRatio(HUD_ASPECT_RATIO);
            ApplyHudLayout(gPlayState);
        }
    });
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnKaleidoscopeUpdate>([](int16_t inDungeonScene) {
        if (sPauseUpdateAspectRatio.has_value()) {
            SetAspectRatio(*sPauseUpdateAspectRatio);
            sPauseUpdateAspectRatio.reset();
            RestoreHudLayout();
        }
        UpdateEquipAnimation(gPlayState);
    });

    REGISTER_VB_SHOULD(VB_DRAW_EQUIP_ANIMATION, {
        PlayState* play = va_arg(args, PlayState*);
        if (*should && sIsHudRedirected && !IsPauseMenuRedirected(play)) {
            if (sIsEquipAnimationInHudCoords) {
                *should = false;
                DrawEquipAnimation(play);
            } else {
                // Nothing else on the HUD is drawn after this while paused
                OPEN_DISPS(play->state.gfxCtx);
                TargetMainWindow(&OVERLAY_DISP);
                CLOSE_DISPS(play->state.gfxCtx);
            }
        }
    });

    REGISTER_VB_SHOULD(VB_DRAW_ATTENTION_RETICLE, {
        PlayState* play = va_arg(args, PlayState*);
        if (*should && sIsHudRedirected) {
            *should = false;
            DrawOnMainWindow(play, [](PlayState* play) { Attention_Draw(&play->actorCtx.targetCtx, play); });
        }
    });

    REGISTER_VB_SHOULD(VB_DRAW_ENEMY_HEALTH_BAR, {
        PlayState* play = va_arg(args, PlayState*);
        if (*should && sIsHudRedirected) {
            *should = false;
            DrawOnMainWindow(play,
                             [](PlayState* play) { Interface_DrawEnemyHealthBar(&play->actorCtx.targetCtx, play); });
        }
    });

    REGISTER_VB_SHOULD(VB_DRAW_LINEUP_TICK, {
        PlayState* play = va_arg(args, PlayState*);
        if (*should && sIsHudRedirected) {
            *should = false;
            DrawOnMainWindow(play, Interface_DrawLineupTick);
        }
    });
}
