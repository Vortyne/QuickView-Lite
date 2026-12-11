#pragma once
// App-wide configuration, input bindings and view/animation state.
#include "pch.h"
#include <string>
#include <cwchar>
#include <type_traits>
#include <vector>
#include <memory>
#include <algorithm>
#include <array>
#include <string_view>
#include <d2d1.h>
#include "ImageTypes.h"

extern HCURSOR g_currentCursor;

// Dihedral transform used to honour EXIF orientation.
// Convention: Horizontal Flip (FlipH) FIRST, then Clockwise Rotation (Rotation).
struct Transform2D {
    int Rotation = 0;   // 0, 90, 180, 270 CW
    bool FlipH = false; // Horizontal Flip applied BEFORE Rotation

    static constexpr Transform2D FromExif(int exifOrientation) {
        switch (exifOrientation) {
            case 1: return { 0,   false };
            case 2: return { 0,   true  };
            case 3: return { 180, false };
            case 4: return { 180, true  };
            case 5: return { 270, true  };
            case 6: return { 90,  false };
            case 7: return { 90,  true  };
            case 8: return { 270, false };
            default: return { 0,  false };
        }
    }
};

struct ImageDisplayMetrics {
    float imgDrawX = 0.0f;
    float imgDrawY = 0.0f;
    float totalScale = 1.0f;
    float visualW = 0.0f;
    float visualH = 0.0f;
    float winW = 0.0f;
    float winH = 0.0f;
    float effWinH = 0.0f;
    bool valid = false;
};

struct InitialWindowMetrics {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

inline float ComputeSmallImageUpscaleGuardThreshold(float uiScale) {
    const float safeScale = (uiScale > 0.0f) ? uiScale : 1.0f;
    return (std::max)(200.0f, 4.0f * 38.0f * safeScale);
}

inline bool ShouldGuardSmallImageUpscale(float imgW, float imgH, bool isVector, float uiScale) {
    const float threshold = ComputeSmallImageUpscaleGuardThreshold(uiScale);
    return !isVector && imgW < threshold && imgH < threshold;
}

inline InitialWindowMetrics ComputeInitialWindowMetrics(
    int imgWidth, int imgHeight, float initScale, const RECT& workArea,
    float windowMaxSizePercent, float windowMinSize) {
    InitialWindowMetrics metrics;

    float maxSizePercent = windowMaxSizePercent / 100.0f;
    if (maxSizePercent <= 0.0f) maxSizePercent = 0.9f;
    const int boundsW = workArea.right - workArea.left;
    const int boundsH = workArea.bottom - workArea.top;
    const int maxWinW = (std::max)(100, static_cast<int>(boundsW * maxSizePercent));
    const int maxWinH = (std::max)(100, static_cast<int>(boundsH * maxSizePercent));

    int windowW = (std::max)(1, imgWidth);
    int windowH = (std::max)(1, imgHeight);

    if (windowW > maxWinW || windowH > maxWinH) {
        const float ratio = (std::min)(
            static_cast<float>(maxWinW) / static_cast<float>(windowW),
            static_cast<float>(maxWinH) / static_cast<float>(windowH));
        windowW = (std::max)(1, static_cast<int>(windowW * ratio));
        windowH = (std::max)(1, static_cast<int>(windowH * ratio));
    }

    const float defaultMin = 4.0f * 38.0f * initScale;
    const float minLimit = (std::max)(defaultMin, windowMinSize);
    const int minW = static_cast<int>(std::lround(minLimit));
    const int minH = static_cast<int>(std::lround(minLimit));

    // Clamp each axis independently so thin strip images keep natural proportions.
    if (windowW < minW) windowW = minW;
    if (windowH < minH) windowH = minH;

    windowW = (std::min)(windowW, boundsW);
    windowH = (std::min)(windowH, boundsH);

    metrics.width = windowW;
    metrics.height = windowH;
    metrics.x = workArea.left + (boundsW - windowW) / 2;
    metrics.y = workArea.top + (boundsH - windowH) / 2;
    return metrics;
}

// ============================================================================
// Mouse bindings (fixed)
// ============================================================================
namespace MouseModMask {
    constexpr uint8_t None  = 0;
    constexpr uint8_t Ctrl  = 1 << 0;
    constexpr uint8_t Shift = 1 << 1;
    constexpr uint8_t Alt   = 1 << 2;
}

enum class MouseTrigger : uint8_t {
    LeftDrag = 0,
    MiddleDrag,
    LeftDblClick,
    RightClick,
    XButton1Click,   // Mouse Back (Button 4)
    XButton2Click,   // Mouse Forward (Button 5)
    VerticalWheel,
    HorizontalWheel,
    Count
};

enum class MouseActionTarget : int {
    None = 0,
    WindowDrag,          // Drag Window
    PanImage,            // Pan Image
    Zoom,                // Zoom around cursor
    ContextMenu,         // Show Context Menu
    Navigate,            // Navigate Next/Prev (wheel)
    NavNext,             // Next Image
    NavPrev,             // Previous Image
    ToggleFullscreen,    // Toggle Fullscreen
    Count
};

// Unmodified mouse bindings. Modifiers are ignored.
inline MouseActionTarget GetMouseAction(MouseTrigger trigger) noexcept {
    switch (trigger) {
        case MouseTrigger::LeftDrag:        return MouseActionTarget::PanImage;
        case MouseTrigger::MiddleDrag:      return MouseActionTarget::WindowDrag;
        case MouseTrigger::LeftDblClick:    return MouseActionTarget::ToggleFullscreen;
        case MouseTrigger::RightClick:      return MouseActionTarget::ContextMenu;
        case MouseTrigger::XButton1Click:   return MouseActionTarget::NavPrev;
        case MouseTrigger::XButton2Click:   return MouseActionTarget::NavNext;
        case MouseTrigger::VerticalWheel:   return MouseActionTarget::Zoom;
        case MouseTrigger::HorizontalWheel: return MouseActionTarget::Navigate;
        default:                            return MouseActionTarget::None;
    }
}

// ============================================================================
// Keyboard bindings (fixed)
// ============================================================================
enum class HotkeyAction : uint8_t {
    None = 0,
    NavNext,           // Next Image
    NavPrev,           // Previous Image
    NavFirst,          // First Image
    NavLast,           // Last Image
    ZoomToggle,        // 100% <-> Fit
    Zoom100,           // 100%
    ZoomFit,           // Fit to window (images that fit stay at 100%)
    ZoomIn,            // one zoom step (key repeat keeps zooming)
    ZoomOut,
    OpenFile,          // Open file dialog
    ToggleAnimation,   // Play/Pause Animation
    AnimNextFrame,     // Animation Next Frame
    AnimPrevFrame,     // Animation Previous Frame
    ToggleFullscreen,  // Toggle Fullscreen
    DeleteFile,        // Move to Recycle Bin
    CopyPixels,        // Copy image to clipboard
    CopyPath,          // Copy path to clipboard
    Properties,        // Windows file properties
    Rename,            // Rename the current file (in-app box)
    Exit,              // Close Window
    Count              // Sentinel
};

struct KeyCombo {
    uint16_t virtualKey = 0;
    uint8_t modifiers = 0; // Bit 0: Ctrl, Bit 1: Shift, Bit 2: Alt

    bool IsEmpty() const noexcept { return virtualKey == 0; }
    bool operator==(const KeyCombo& other) const noexcept {
        return virtualKey == other.virtualKey && modifiers == other.modifiers;
    }
};

struct HotkeyRule {
    HotkeyAction action = HotkeyAction::None;
    KeyCombo combo = { 0, 0 };
};

inline constexpr HotkeyRule kHotkeyRules[] = {
    { HotkeyAction::Exit,             { VK_ESCAPE, 0 } },
    { HotkeyAction::Exit,             { 'W', 1 /* Ctrl */ } },

    { HotkeyAction::NavNext,          { VK_RIGHT, 0 } },
    { HotkeyAction::NavNext,          { VK_NEXT, 0 /* PageDown */ } },
    { HotkeyAction::NavPrev,          { VK_LEFT, 0 } },
    { HotkeyAction::NavPrev,          { VK_PRIOR, 0 /* PageUp */ } },
    { HotkeyAction::NavFirst,         { VK_HOME, 0 } },
    { HotkeyAction::NavLast,          { VK_END, 0 } },

    { HotkeyAction::ZoomToggle,       { VK_SPACE, 0 } },
    { HotkeyAction::Zoom100,          { 'Q', 0 } },
    { HotkeyAction::ZoomFit,          { 'E', 0 } },
    { HotkeyAction::ZoomIn,           { 'W', 0 } },
    { HotkeyAction::ZoomOut,          { 'S', 0 } },
    { HotkeyAction::ZoomIn,           { VK_UP, 0 } },
    { HotkeyAction::ZoomOut,          { VK_DOWN, 0 } },
    { HotkeyAction::OpenFile,         { 'O', 1 /* Ctrl */ } },


    { HotkeyAction::ToggleFullscreen, { VK_F11, 0 } },

    { HotkeyAction::DeleteFile,       { VK_DELETE, 0 } },
    { HotkeyAction::CopyPixels,       { 'C', 1 /* Ctrl */ } },
    { HotkeyAction::CopyPath,         { 'C', 3 /* Ctrl+Shift */ } },
    { HotkeyAction::Properties,       { VK_RETURN, 4 /* Alt */ } },
    { HotkeyAction::Rename,           { 'R', 0 } },
};

[[nodiscard]] inline HotkeyAction FindHotkeyAction(const KeyCombo& pressed) noexcept {
    for (const auto& rule : kHotkeyRules) {
        if (rule.combo == pressed) return rule.action;
    }
    return HotkeyAction::None;
}

// Shortcut label for menus, e.g. "Ctrl+Shift+C". Empty when unbound.
inline std::wstring GetHotkeyLabel(HotkeyAction action) {
    for (const auto& rule : kHotkeyRules) {
        if (rule.action != action) continue;
        std::wstring s;
        if (rule.combo.modifiers & 1) s += L"Ctrl+";
        if (rule.combo.modifiers & 2) s += L"Shift+";
        if (rule.combo.modifiers & 4) s += L"Alt+";
        const uint16_t vk = rule.combo.virtualKey;
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) s += static_cast<wchar_t>(vk);
        else if (vk >= VK_F1 && vk <= VK_F12) s += L"F" + std::to_wstring(vk - VK_F1 + 1);
        else switch (vk) {
            case VK_DELETE: s += L"Del"; break;
            case VK_RETURN: s += L"Enter"; break;
            case VK_SPACE: s += L"Space"; break;
            case VK_ESCAPE: s += L"Esc"; break;
            default: break;
        }
        return s;
    }
    return {};
}

// ============================================================================
// Persistent settings
// ============================================================================
enum class ScalingMode : int {
    Auto = 0,      // Smooth, with nearest-neighbour for detected pixel art
    Linear = 1,
    Nearest = 2,
    HighQualityCubic = 3,
};

struct AppConfig {
    ScalingMode Scaling = ScalingMode::Auto;
    bool LightTheme = false;            // INI [View] Theme=Dark|Light
    bool ShowInfoBar = true;            // bottom info bar (toggle: I)
    float InfoBarFontSize = 12.0f;      // info bar text size in points (at 100% DPI)
    bool InfoBarDocked = false;         // info bar as a solid bottom frame below the image
    int InfoBarAlign = 1;               // floating info bar: 0 left, 1 centre, 2 right
    bool ResizeWindowOnBrowseZoom = false; // window follows each image and zoom level (not in fullscreen/maximized)
    bool IncludeWebm = false;           // folder lists include .webm (silent loops)
    bool MaximizeIsFullscreen = false;  // maximize means fullscreen; there is no plain maximized state
    bool SingleWindow = false;          // a second launch hands its file to the open window
    bool IncludeMp4 = false;            // folder lists include .mp4 (silent loops)
    bool ShowPlaybackControls = true;   // prev / play-pause / next + seek bar for animated images
    bool DeleteWithoutConfirm = false;  // Delete key skips the confirmation prompt

    // Window sizing (fixed behaviour: the window adapts to each image, and its
    // last size/position is restored at startup)
    float WindowMinSize = 0.0f;         // 0 = auto
    float WindowMaxSizePercent = 80.0f; // relative to the monitor work area
    float WheelZoomSpeed = 10.0f;       // percent per wheel notch

    // File association bookkeeping
    std::wstring LastRegisteredPath;
    std::wstring FileAssocExts;
};

/// <summary>
/// View State (Zoom, Pan, Interaction)
/// </summary>
struct ViewState {
    float Zoom = 1.0f;
    float PanX = 0.0f;
    float PanY = 0.0f;
    bool IsDragging = false;
    bool IsInteracting = false;      // True during drag/zoom/resize for dynamic interpolation
    bool IsMiddleDragWindow = false; // True when middle button is dragging window
    POINT LastMousePos = { 0, 0 };
    POINT DragStartPos = { 0, 0 };   // For click vs drag detection
    DWORD DragStartTime = 0;         // For click vs drag detection
    POINT WindowDragStart = { 0, 0 }; // Window position at drag start
    POINT CursorDragStart = { 0, 0 }; // Cursor screen position at drag start
    int ExifOrientation = 1;         // EXIF Orientation (1-8, 1=Normal)
    bool IsPendingFullscreenExitDrag = false;

    void Reset() {
        Zoom = 1.0f;
        PanX = 0.0f;
        PanY = 0.0f;
        IsDragging = false;
        IsInteracting = false;
        IsMiddleDragWindow = false;
        ExifOrientation = 1;
        IsPendingFullscreenExitDrag = false;
    }
};

// Animation state
struct AnimationPlaybackState {
    bool IsAnimated = false;
    bool IsPlaying = true;
    bool HasAudio = false;          // video with a sound track (shown, never played)
    bool InspectorMode = false;     // Paused and stepping frame by frame

    uint32_t CurrentFrameIndex = 0;
    uint32_t TotalFrames = 1;
    uint32_t CurrentFrameDelayTime = 0;
    QuickView::FrameDisposalMode CurrentDisposal = QuickView::FrameDisposalMode::Keep;

    // Image-to-screen transform
    float FitScale = 1.0f;
    float FitOffsetX = 0.0f;
    float FitOffsetY = 0.0f;

    float ImageWidth = 0.0f;
    float ImageHeight = 0.0f;
    float WindowWidth = 0.0f;
    float WindowHeight = 0.0f;

    void Reset() {
        IsAnimated = false;
        IsPlaying = true;
        InspectorMode = false;
        TotalFrames = 1;
        CurrentFrameIndex = 0;
        CurrentFrameDelayTime = 0;
        CurrentDisposal = QuickView::FrameDisposalMode::Keep;
        FitScale = 1.0f;
        FitOffsetX = FitOffsetY = 0.0f;
        ImageWidth = ImageHeight = WindowWidth = WindowHeight = 0.0f;
    }
};
extern AnimationPlaybackState g_animationState;

// Timer IDs
inline constexpr UINT_PTR IDT_ANIMATION = 105;

// Runtime State (Reset on Restart)
struct RuntimeConfig {
    // Decoder pipeline switches
    bool EnableScout = true;
    bool EnableHeavy = true;

    // Fit-stage decode target (0 = full decode)
    int screenWidth = 0;
    int screenHeight = 0;
};

extern RuntimeConfig g_runtime;
std::wstring GetConfigPath();
void SaveConfig();
void LoadConfig();
