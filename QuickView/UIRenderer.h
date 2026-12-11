#pragma once
#include "pch.h"
#include <string>
#include <cwchar>
#include <vector>
#include <unordered_map>
#include "CompositionEngine.h"
#include "ImageLoader.h"
#include "EditState.h"
#include "ImageEngine.h"

namespace GeekIcons {
    struct VectorIcon;
}
#include "OSDState.h"
#include "ThemePalette.h"
#include <dwrite.h>

// ============================================================================
// UIRenderer - two-layer UI renderer
// ============================================================================
//   Static Layer:  window controls, bottom info bar, welcome screen
//   Dynamic Layer: OSD, decode progress
// ============================================================================

enum class UIHitResult {
    None,
    WelcomeOpenFile,
    WelcomeOpenFolder
};

// Window Controls Hit Test Result
enum class WindowControlHit { None, Close, Maximize, Minimize };

struct HitTestResult {
    UIHitResult type = UIHitResult::None;
};

class UIRenderer {
public:
    UIRenderer() = default;
    ~UIRenderer() = default;

    HRESULT Initialize(CompositionEngine* compEngine, IDWriteFactory* dwriteFactory);

    // Resource release (Device Loss recovery)
    void DiscardDeviceResources() {
        m_roundStrokeStyle.Reset();
    }

    // ===== Layered Rendering Control =====
    void MarkStaticDirty() { m_isStaticDirty = true; }
    void MarkDynamicDirty() { m_isDynamicDirty = true; m_dynamicFullDirty = true; }
    void MarkDirty() { MarkDynamicDirty(); }


    // Fine-grained dirty flags (used for Dirty Rects optimization)
    void MarkOSDDirty() { m_isDynamicDirty = true; m_osdDirty = true; }

    bool RenderAll(HWND hwnd, float deltaTime);

    // ===== State Injection =====
    void UpdateMetadata(const CImageLoader::ImageMetadata& metadata, const std::wstring& imagePath);
    void UpdateViewState(const ViewState& viewState);
    void UpdateAnimationState(const AnimationPlaybackState& animState);
    void UpdateHoverState(POINT mousePos);

    HitTestResult HitTest(float x, float y);
    float GetUIScale() const { return m_uiScale; }
    POINT GetLastMousePos() const { return m_lastMousePos; }

    void SetOSD(const std::wstring& text, float opacity, D2D1_COLOR_F color = D2D1::ColorF(D2D1::ColorF::White), OSDPosition pos = OSDPosition::Bottom, float progress = -1.0f);
    void SetTelemetry(const ImageEngine::TelemetrySnapshot& s) { m_telemetry = s; MarkDynamicDirty(); }
    void SetRuntimeConfig(const RuntimeConfig& cfg) { m_runtime = cfg; MarkStaticDirty(); }

    void SetWindowControlHover(int hoverIndex) { m_winCtrlHover = hoverIndex; MarkStaticDirty(); }
    void SetControlsVisible(bool visible) { m_showControls = visible; MarkStaticDirty(); }

    void SetFullscreenState(bool isFullscreen) { m_isFullscreen = isFullscreen; }
    void SetUIScale(float scale);
    void ResetTextFormats(); // re-create fonts (e.g. after the info bar size changes)

    // In-app settings panel (floating, centred, modal over the viewer).
    enum class SettingId { None, Panel, Close, LightTheme, ShowInfoBar, DockInfoBar, InfoBarFont, InfoBarAlign,
                           Playback, ResizeWindow, MaximizeFullscreen, SingleWindow, IncludeWebm, IncludeMp4, ConfirmDelete, WindowSize, WheelStep,
                           DefaultViewer, EditIni, About, Help, TabVisual, TabBehaviour, LinkProject, LinkUpstream, ReportBug };
    struct SettingsHit { SettingId id = SettingId::None; int dir = 0; }; // dir: -1 / +1 on stepper arrows
    void SetSettingsOpen(bool open) { m_settingsOpen = open; m_keyHelpOpen = false; m_aboutOpen = false; m_settingsHover = {}; }
    // Keyboard shortcuts page, opened from the settings panel's "?" button.
    void SetKeyHelpOpen(bool open) { m_keyHelpOpen = open && m_settingsOpen; m_aboutOpen = false; m_settingsHover = {}; }
    bool IsKeyHelpOpen() const { return m_keyHelpOpen; }
    // About page, opened from the settings panel's "About" button.
    void SetAboutOpen(bool open) { m_aboutOpen = open && m_settingsOpen; m_keyHelpOpen = false; m_settingsHover = {}; }
    bool IsSettingsSubPageOpen() const { return m_keyHelpOpen || m_aboutOpen; }
    void CloseSettingsSubPage() { m_keyHelpOpen = false; m_aboutOpen = false; m_settingsHover = {}; }
    // Settings tabs: 0 Visual, 1 Behaviour (kept while the app runs).
    void SetSettingsTab(int tab) { m_settingsTab = tab; m_settingsHover = {}; }
    static const wchar_t* AboutLinkUrl(SettingId id); // the About page's links
    bool IsSettingsOpen() const { return m_settingsOpen; }
    // Returns true when the hover target changed (caller repaints).
    bool SetSettingsHover(SettingsHit h) {
        const bool changed = h.id != m_settingsHover.id || h.dir != m_settingsHover.dir;
        m_settingsHover = h;
        return changed;
    }
    SettingsHit HitTestSettings(float x, float y) const;

    // In-app rename box (floating, centred, modal). Editing logic lives in main.cpp.
    enum class RenameHit { None, Panel, Field, Ok, Cancel };
    struct RenameBox {
        bool open = false;
        std::wstring text;
        size_t caret = 0, anchor = 0; // selection is between anchor and caret
        std::wstring error;
        RenameHit hover = RenameHit::None;
    };
    RenameBox& Rename() { return m_rename; }
    bool IsRenameOpen() const { return m_rename.open; }
    RenameHit HitTestRename(float x, float y) const;
    size_t RenameCaretFromX(float x) const; // text position under client x in the field
    void OnResize(UINT width, UINT height);

    WindowControlHit HitTestWindowControls(float x, float y);
    float GetWindowControlsWidth() const;

    bool Render(HWND hwnd, float deltaTime) { return RenderAll(hwnd, deltaTime); }

    bool NeedsDecodeProgressTimer() const noexcept { return m_decodeNeedsAnimTimer; }
    bool RenderDecodeProgressOnly(HWND hwnd, const ImageEngine::TelemetrySnapshot& telemetry);

    // Width the window needs so the info bar shows in full (0 when hidden).
    float GetInfoBarRequiredWidth();

    // Playback controls for animated images (prev / play-pause / next + seek bar).
    // Audio (the sound-track icon) is not clickable, so it sorts below Bar.
    enum class PlaybackHit { None, Audio, Bar, Prev, PlayPause, Next, Track };
    struct PlaybackLayout {
        bool visible = false;
        D2D1_RECT_F bar{}, prev{}, play{}, next{}, track{}, counter{};
        D2D1_RECT_F audio{}; // sound-track icon (videos with audio only)
    };
    PlaybackLayout GetPlaybackLayout() const;
    // Top edge of whatever sits at the bottom of the window (docked frame,
    // floating info bar, playback controls); m_height when nothing does.
    float BottomChromeTop() const;
    // "12 / 90"; sizeTemplate gives the zero-filled text used to size its slot.
    std::wstring FrameCounterText(bool sizeTemplate) const;
    PlaybackHit HitTestPlayback(float x, float y) const;
    // Hover over the sound-track icon shows its note. Returns true when it changed.
    bool SetAudioIconHover(bool hover) { const bool c = hover != m_audioHover; m_audioHover = hover; return c; }
    // 0..1 position along the seek track for client x.
    float PlaybackTrackFraction(float x) const;

    float MeasureTextWidth(std::wstring_view text, IDWriteTextFormat* format = nullptr) const;
    float MeasureTextHeight(std::wstring_view text, IDWriteTextFormat* format = nullptr, float maxWidth = 2000.0f);
    std::wstring MakeMiddleEllipsis(float maxWidth, std::wstring_view text, IDWriteTextFormat* format = nullptr);
    std::wstring MakeEndEllipsis(float maxWidth, std::wstring_view text, IDWriteTextFormat* format = nullptr);

private:
    void RenderStaticLayer(ID2D1DeviceContext* dc, HWND hwnd);
    void RenderDynamicLayer(ID2D1DeviceContext* dc, HWND hwnd);

    void DrawInfoBar(ID2D1DeviceContext* dc);
    void DrawPlaybackBar(ID2D1DeviceContext* dc);
    void DrawAudioNote(ID2D1DeviceContext* dc, const D2D1_RECT_F& icon);
    void DrawSettingsPanel(ID2D1DeviceContext* dc);
    struct SettingsRowRect {
        SettingId id; int kind; const wchar_t* label; bool sub; D2D1_RECT_F row; D2D1_RECT_F left; D2D1_RECT_F right;
    };
    struct SettingsGeometry {
        float k = 1.0f; // shrink factor when the window is small
        D2D1_RECT_F panel{}, close{}, help{}, bug{}, tabVisual{}, tabBehaviour{}, btnDefault{}, btnIni{}, btnAbout{};
        float tabLine = 0.0f; // bottom edge of the tab strip
        std::vector<SettingsRowRect> rows;
    };
    SettingsGeometry GetSettingsGeometry() const;
    bool m_settingsOpen = false;
    bool m_keyHelpOpen = false;
    bool m_aboutOpen = false;
    int m_settingsTab = 0;
    void DrawAboutPage(ID2D1DeviceContext* dc);
    struct AboutGeometry { float k = 1.0f; D2D1_RECT_F panel{}, close{}, linkProject{}, linkUpstream{}; };
    AboutGeometry GetAboutGeometry() const;
    bool m_audioHover = false;
    void DrawKeyboardHelp(ID2D1DeviceContext* dc);
    struct KeyHelpGeometry { float k = 1.0f; D2D1_RECT_F panel{}, close{}; };
    KeyHelpGeometry GetKeyHelpGeometry() const;
    void DrawRenamePanel(ID2D1DeviceContext* dc);
    struct RenameGeometry { float k = 1.0f; D2D1_RECT_F panel{}, field{}, note{}, ok{}, cancel{}; };
    RenameGeometry GetRenameGeometry() const;
    ComPtr<IDWriteTextLayout> MakeRenameLayout(float u) const;
    RenameBox m_rename;
    float m_renameScrollX = 0.0f; // horizontal scroll of the field text
    SettingsHit m_settingsHover;
    // Info bar: line 1 is the file name, line 2 the properties, each in a
    // slot sized from a typical-value template so the text does not jitter.
    struct InfoProp { std::wstring text; std::wstring sizeTemplate; };
    std::wstring InfoBarFileName() const;
    std::vector<InfoProp> BuildInfoProps() const;
    // Slot widths for props; returns the total width of line 2 (slots + separators).
    float LayoutInfoProps(const std::vector<InfoProp>& props, std::vector<float>& slotW) const;
    void DrawOSD(ID2D1DeviceContext* dc, HWND hwnd);
    void DrawWindowControls(ID2D1DeviceContext* dc, HWND hwnd);
    void DrawWin10WindowBorder(ID2D1DeviceContext* dc, HWND hwnd);
    void DrawDecodingStatus(ID2D1DeviceContext* dc, HWND hwnd);
    void DrawWelcomeScreen(ID2D1DeviceContext* dc);
    void DrawWelcomeButton(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, const wchar_t* text, const GeekIcons::VectorIcon& icon, int hoverState);

    void EnsureTextFormats();
    RECT CalculateOSDDirtyRect();
    RECT CalculateDecodeProgressDirtyRect(HWND hwnd) const noexcept;

private:
    CompositionEngine* m_compEngine = nullptr;
    IDWriteFactory* m_dwriteFactory = nullptr;

    CImageLoader::ImageMetadata m_metadata;
    std::wstring m_imagePath;
    ViewState m_viewState;
    AnimationPlaybackState m_animState;
    POINT m_lastMousePos = {};

    // OSD
    std::wstring m_osdText;
    float m_osdOpacity = 0.0f;
    D2D1_COLOR_F m_osdColor = D2D1::ColorF(D2D1::ColorF::White);
    OSDPosition m_osdPos = OSDPosition::Bottom;
    float m_osdProgress = -1.0f;
    D2D1_RECT_F m_lastOSDRect = {};

    ImageEngine::TelemetrySnapshot m_telemetry;
    RuntimeConfig m_runtime;

    // Window controls
    int m_winCtrlHover = -1;
    bool m_showControls = true;
    bool m_isFullscreen = false;
    D2D1_RECT_F m_winCloseRect = {};
    D2D1_RECT_F m_winMaxRect = {};
    D2D1_RECT_F m_winMinRect = {};

    // Welcome screen
    D2D1_RECT_F m_welcomeOpenFileRect = {};
    D2D1_RECT_F m_welcomeOpenFolderRect = {};
    int m_hoverWelcomeBtn = 0; // 0: None, 1: Open File, 2: Open Folder

    // Dirty flags
    bool m_isStaticDirty = true;
    bool m_isDynamicDirty = true;
    bool m_osdDirty = false;
    bool m_dynamicFullDirty = true;

    UINT m_width = 0;
    UINT m_height = 0;
    float m_uiScale = 1.0f;

    // Decode progress line
    float m_decodeScanPhase = 0.0f;
    float m_decodeDisplayedProgress = 0.0f;
    bool m_decodeWasActive = false;
    DWORD m_decodeFinishTime = 0;
    DWORD m_decodeStartTime = 0; // when the current load began (bar waits before showing)
    bool m_decodePending = false; // load running but not shown yet
    uint64_t m_decodeLastScanTickMs = 0;
    bool m_decodeNeedsAnimTimer = false;

    ComPtr<ID2D1StrokeStyle> m_roundStrokeStyle;

    ComPtr<ID2D1SolidColorBrush> m_whiteBrush;
    ComPtr<ID2D1SolidColorBrush> m_blackBrush;
    ComPtr<ID2D1SolidColorBrush> m_accentBrush;

    ComPtr<IDWriteTextFormat> m_osdFormat;
    ComPtr<IDWriteTextFormat> m_panelFormat;  // info bar text
    ComPtr<IDWriteTextFormat> m_welcomeTitleFormat;
    ComPtr<IDWriteTextFormat> m_welcomeSubtitleFormat;
    ComPtr<IDWriteTextFormat> m_welcomeBtnFormat;

};
