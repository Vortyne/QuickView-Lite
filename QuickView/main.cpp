#include "pch.h"
#include "AsyncJob.h"
#include "CoroutineTypes.h"
#include "CompositionEngine.h"
#include "QuickView.h"
#include "RenderEngine.h"
#include "ImageLoader.h"
#include "IcoDecoder.h"
#include "ImageEngine.h"
#include "MappedFile.h"
#include "BootPreloader.h"
#include "UIRenderer.h"
#include "AppContext.h"
#include "StringUtils.h"
#include "ColorMath.h"
using namespace ColorMath;

#include "TileManager.h"
#include "ToolProcessProtocol.h"
#include "InputController.h"  // Warp mode: skip decodes while a nav key is held
#include "EditState.h"
#include "ThemePalette.h"
#include "FileAssociationManager.h"
#include "PaneContext.h"
#include "AppStrings.h"
#include "ContextMenu.h"
#include "GeekContextMenu.h"
#include "FileNavigator.h"
#include "SupportedExtensions.h"
#include "OSDState.h"
#include "SystemInfo.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <commdlg.h>
#include <commctrl.h>
#include <cwctype>
#include <wrl/client.h>
#include <d2d1_2.h>
#include <d2d1_1.h>
#include <d2d1_3.h>
#include <d2d1helper.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dwrite.h>
#include <wincodec.h>
#include <dwmapi.h>
#include <ShellScalingApi.h>
#include <psapi.h>

#include <algorithm>
#include <vector>
#include <string_view>
#include <cstdlib>
#include <limits>
#include <cmath>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>

#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")

#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace Microsoft::WRL;

// Function Prototypes
void SyncDCompState(HWND hwnd, float winW, float winH, bool animate);

// --- Globals ---

#define WM_ENGINE_EVENT  (WM_APP + 3)
#define WM_DEFERRED_BOOT_HYDRATE (WM_APP + 25)
#define WM_BOOT_FRAME_READY      (WM_APP + 26)
constexpr UINT WM_DEFERRED_EXPLORER_SYNC = WM_APP + 27;
constexpr UINT WM_FIT_INFO_BAR = WM_APP + 28; // widen the window so the info bar fits
constexpr UINT WM_MAX_TO_FULLSCREEN = WM_APP + 29; // MaximizeIsFullscreen: turn a maximize into fullscreen
constexpr UINT WM_RESTORE_DOCK = WM_APP + 30; // back to the docked (snapped) rect after maximize/fullscreen
static bool g_windowSizeRestored = false; // started at the saved size (ResizeWindowOnBrowseZoom=0)
constexpr ULONG_PTR kOpenPathCopyDataId = 0x51564C4F; // WM_COPYDATA: "open this path" (SingleWindow)
constexpr UINT_PTR TIMER_ID_STARTUP_SHOW = 992;
constexpr UINT_PTR TIMER_ID_RESTORE_DWM_TRANSITIONS = 993;

bool g_isBootingWithImage = false;
bool g_waitingBootFrame = false;
static bool g_needsInitialPresentationReset = true;
static bool g_startupDwmTransitionSuppressed = true;

static const wchar_t* g_szClassName = L"QuickViewLiteClass";
static const wchar_t* g_szWindowTitle = L"QuickView Lite";

void HandleAnimFrameStep(HWND hwnd, bool forward); // [v10.5] fwd decl
static void SeekAnimationToFrame(HWND hwnd, uint32_t target);
void RequestRepaint(QuickView::PaintLayer layer);
static std::unique_ptr<CRenderEngine> g_renderEngine;

// Minimal globals for D3D fallback path
ComPtr<ID3D11DeviceContext> g_d3dContext;
static std::unique_ptr<CImageLoader> g_imageLoader;
std::unique_ptr<ImageEngine> g_imageEngine;
ImageEngine* g_pImageEngine = nullptr; // [v3.1] Global Accessor for UIRenderer
CompositionEngine* g_compEngine = nullptr; // [Fix] Raw pointer to avoid unique_ptr include hell
static std::unique_ptr<UIRenderer> g_uiRenderer;  // Independent UI layer renderer
static InputController g_inputController;  // Quantum Stream: Input state machine
CRenderEngine* g_pRenderEngine = nullptr; // Global raw alias for linker compatibility
CImageLoader* g_pImageLoader = nullptr; // Global raw alias for linker compatibility

static WINDOWPLACEMENT g_savedWindowPlacement = { sizeof(WINDOWPLACEMENT), 0, 0, {0,0}, {0,0}, {0,0,0,0} };
int g_initialCmdShow = SW_SHOW;

static bool IsStartupMaximizePending(HWND hwnd) {
    return hwnd && !IsWindowVisible(hwnd) && !g_isFullScreen &&
           (g_initialCmdShow == SW_MAXIMIZE || g_initialCmdShow == SW_SHOWMAXIMIZED);
}

// Height of the docked info bar frame in physical pixels (0 when it overlays).
extern float g_uiScale;
extern AppConfig g_config;
int GetInfoBarRowHeight() {
    // Two lines: file name, then the properties.
    return (int)std::lround(40.0f * (g_config.InfoBarFontSize / 12.0f) * g_uiScale);
}

// Playback controls row: only for animated images, and only when enabled in the INI.
int GetPlaybackBarHeight() {
    if (!g_config.ShowPlaybackControls) return 0;
    const auto& res = GetPaneContext(PaneSlot::Primary).resource;
    if (!res.animator || !res.animator->IsAnimated()) return 0;
    // Docked: a full-width seek bar on top with the buttons centred below it.
    return (int)std::lround((g_config.InfoBarDocked ? 44.0f : 30.0f) * g_uiScale);
}

// Total height of the docked bottom frame (info row + playback row).
int GetDockedInfoBarHeight() {
    if (!g_config.InfoBarDocked) return 0;
    return (g_config.ShowInfoBar ? GetInfoBarRowHeight() : 0) + GetPlaybackBarHeight();
}

static RECT GetFullClientRect(HWND hwnd);

// Image viewport: the client area minus the docked info bar. All image layout
// (fit, zoom, pan, centring) uses this, so nothing is placed under the bar.
static RECT GetEffectiveClientRect(HWND hwnd) {
    RECT rc = GetFullClientRect(hwnd);
    const int dock = GetDockedInfoBarHeight();
    if (dock > 0 && rc.bottom - rc.top > dock + 1) rc.bottom -= dock;
    return rc;
}

static RECT GetFullClientRect(HWND hwnd) {
    RECT rc{};
    if (IsStartupMaximizePending(hwnd)) {
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            rc.left = 0;
            rc.top = 0;
            rc.right = mi.rcWork.right - mi.rcWork.left;
            rc.bottom = mi.rcWork.bottom - mi.rcWork.top;
            return rc;
        }
    }
    GetClientRect(hwnd, &rc);
    return rc;
}

static void ClampMaximizedClientRect(const RECT& proposedRect, RECT& outClientRect) {
    HMONITOR hMon = MonitorFromRect(&proposedRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return;
    }

    RECT target = mi.rcWork;
    // Query each flush monitor edge directly so both Windows auto-hide taskbars
    // and third-party auto-hide AppBar docks remain reachable on mouse edge hover.
    auto hasAutoHideBar = [&](UINT edge) -> bool {
        APPBARDATA barData{};
        barData.cbSize = sizeof(barData);
        barData.uEdge = edge;
        barData.rc = mi.rcMonitor;
        return SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &barData) != 0;
    };
    constexpr LONG kAutoHideInset = 2;
    if (target.left == mi.rcMonitor.left && hasAutoHideBar(ABE_LEFT)) {
        target.left += kAutoHideInset;
    }
    if (target.top == mi.rcMonitor.top && hasAutoHideBar(ABE_TOP)) {
        target.top += kAutoHideInset;
    }
    if (target.right == mi.rcMonitor.right && hasAutoHideBar(ABE_RIGHT)) {
        target.right -= kAutoHideInset;
    }
    if (target.bottom == mi.rcMonitor.bottom && hasAutoHideBar(ABE_BOTTOM)) {
        target.bottom -= kAutoHideInset;
    }

    outClientRect.left = (std::max)(outClientRect.left, target.left);
    outClientRect.top = (std::max)(outClientRect.top, target.top);
    outClientRect.right = (std::min)(outClientRect.right, target.right);
    outClientRect.bottom = (std::min)(outClientRect.bottom, target.bottom);
}

std::mutex g_animatorMutex;


namespace {
enum class PreferredAppMode {
    Default,
    AllowDark,
    ForceDark,
    ForceLight,
    Max
};

using SetPreferredAppModeFn = PreferredAppMode(WINAPI*)(PreferredAppMode);
using FlushMenuThemesFn = void (WINAPI*)();

SetPreferredAppModeFn LoadSetPreferredAppMode() {
    static const auto fn = []() -> SetPreferredAppModeFn {
        HMODULE module = LoadLibraryW(L"uxtheme.dll");
        if (!module) return nullptr;
        return reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(module, MAKEINTRESOURCEA(135)));
    }();
    return fn;
}

FlushMenuThemesFn LoadFlushMenuThemes() {
    static const auto fn = []() -> FlushMenuThemesFn {
        HMODULE module = LoadLibraryW(L"uxtheme.dll");
        if (!module) return nullptr;
        return reinterpret_cast<FlushMenuThemesFn>(GetProcAddress(module, MAKEINTRESOURCEA(136)));
    }();
    return fn;
}
}

PaneContext g_panes[2];
FileNavigator& g_navigator = g_panes[0].navigator;
std::wstring& g_imagePath = g_panes[0].path;
std::wstring GetCurrentActiveImagePath() {
    return g_imagePath;
}
CImageLoader::ImageMetadata& g_currentMetadata = g_panes[0].metadata;
ViewState& g_viewState = g_panes[0].view;
static bool g_isImageDirty = true; // Feature: Conditional Image Repaint (DComp Optimization)
static bool g_isBlurry = false; // For Motion Blur (Ghost)

// [v10.5] Animation Control
bool g_animPlaying = true;
OSDState g_osd; // Removed static, explicitly Global
bool g_pendingRegistryCheck = false;
static const UINT_PTR TIMER_ID_REGISTRY_CHECK = 990;

static ULONGLONG g_toolbarHideDeadlineMs = 0; // 0 = no pending hide; >0 = target tick to start hide
static bool g_toolbarTimerActive = false;
AppConfig g_config;
RuntimeConfig g_runtime;
static bool RecycleFiles(const std::vector<std::wstring>& paths);

bool g_preserveViewStateOnNextLoad = false;
ViewState g_preservedViewState;
float g_uiScale = 1.0f;
extern HWND g_mainHwnd;

static float GetMinWindowWidth() {
    float minW = 3.0f * 38.0f * g_uiScale; // window controls
    if (g_config.WindowMinSize > minW) minW = g_config.WindowMinSize;
    if (g_imagePath.empty()) minW = (std::max)(minW, 460.0f * g_uiScale); // welcome screen
    // Room for the whole info bar; it only truncates when wider than the monitor.
    // With ResizeWindowOnBrowseZoom=0 the user owns the window size, so the bar truncates instead.
    if (g_uiRenderer && g_mainHwnd && g_config.ResizeWindowOnBrowseZoom) {
        float barW = g_uiRenderer->GetInfoBarRequiredWidth();
        if (barW > minW) {
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(MonitorFromWindow(g_mainHwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                barW = (std::min)(barW, static_cast<float>(mi.rcWork.right - mi.rcWork.left));
            }
            minW = (std::max)(minW, barW);
        }
    }
    return minW;
}

static float GetMinWindowHeight() {
    float minH = 3.0f * 38.0f * g_uiScale;
    if (g_config.WindowMinSize > minH) minH = g_config.WindowMinSize;
    if (g_imagePath.empty()) minH = (std::max)(minH, 380.0f * g_uiScale);
    return minH;
}

bool g_isLeftPaneDecoding = false; // read by UIRenderer decode status

std::atomic<bool> g_isPhase2Debouncing{false}; // Suppress IsIdle logic during phase 2 delay
bool g_isNavigatingToTitan = false; // Is the currently loading image a Titan image?
static std::atomic<uint64_t> g_currentNavToken = 0; // [Phase 3] Navigation Token (deprecated)
std::atomic<ImageID> g_currentImageId{0}; // [ImageID] Stable path hash for event filtering
static int g_imageQualityLevel = 0;         // [v3.1] 0: Void, 1: Wiki/Scout, 2: Truth/Heavy
static bool g_isImageScaled = false;         // True if current image was decoded at reduced resolution
static constexpr UINT_PTR IDT_INTERACTION = 1001; // Interaction debounce for HQ redraw/surface upgrade

static constexpr UINT_PTR IDT_SMOOTH_ZOOM = 1003; // Drive transform-only smooth zoom animation
static constexpr UINT_PTR IDT_FRAME_REPEAT = 1004; // Frame-step button held down: keep stepping


// Phase 2: Queue Drop Debounce (single-slot sliding window)
struct Phase2PendingNavTask {
    HWND hwnd = nullptr;
    std::wstring path;
    uintmax_t fileSize = 0;
    int navigatorIndex = -1;
    uint64_t navToken = 0;
    ImageID imageId = 0;
    QuickView::BrowseDirection dir = QuickView::BrowseDirection::IDLE;
    ULONGLONG enqueueTick = 0;
    uint64_t serial = 0;
};
static std::mutex g_phase2NavMutex;
static Phase2PendingNavTask g_phase2PendingNavTask{};
static bool g_phase2HasPendingNavTask = false;
static std::atomic<uint64_t> g_phase2NavSerial{0};
static std::atomic<bool> g_phase2NavLoopRunning{false};
static std::atomic<uint64_t> g_phase2DroppedNavTasks{0};
// Titan scheduling reseed flag:
// Phase2 may advance imageId before QueueDispatch actually swaps content.
// For same-size/same-zoom switches, vp/zoom deltas can be zero and suppress
// first tile scheduling. This flag forces one scheduling pass on next paint.
std::atomic<bool> g_forceTitanTileReseed{false};
// Increments when NavigateTo/UpdateView are actually dispatched to ImageEngine.
// This allows OnPaint Titan scheduler to detect real content switch points even
// when global imageId was updated earlier by Phase2 staging.
static std::atomic<uint64_t> g_titanDispatchSerial{0};

D2D1_POINT_2F g_lastFitOffset = {}; // Center offset of image on screen
float g_lastFitScale = 1.0f;



static constexpr UINT g_maxBitmapSurfaceSize = 8192; // Max dimension for bitmap surface upgrades

// === DComp Ping-Pong State ===
static D2D1_SIZE_F g_lastSurfaceSize = {0, 0}; // Track DComp Surface size for UpdateLayout


// Indicates a programmatic resize initiated by zoom/overlay logic.
// When true, WM_SIZE should not reset GetPaneContext(PaneSlot::Primary).view.Zoom which would cancel
// the intended zoom change. Cleared by WM_SIZE after handling.
bool g_programmaticResize = false;
bool g_deferProgrammaticZoomResizeSync = false;

// RAII guard: suppresses re-entrant DComp commits during programmatic window resizes
struct ProgrammaticResizeScope {
    ProgrammaticResizeScope() noexcept {
        g_programmaticResize = true;
        g_deferProgrammaticZoomResizeSync = true;
    }
    ~ProgrammaticResizeScope() noexcept {
        g_programmaticResize = false;
        g_deferProgrammaticZoomResizeSync = false;
    }
    ProgrammaticResizeScope(const ProgrammaticResizeScope&) = delete;
    ProgrammaticResizeScope& operator=(const ProgrammaticResizeScope&) = delete;
};


void SyncDCompState(HWND hwnd, float w, float h, bool animate = false);





static UINT GetSvgSurfaceSizeLimit();
static D2D1_MATRIX_3X2_F CombineWithCurrentTransform(ID2D1DeviceContext* ctx, const D2D1_MATRIX_3X2_F& transform);

void MarkCompareDirty();



void AdjustWindowToImage(HWND hwnd);
static RECT GetWindowExpansionBounds(HWND hwnd);
static RECT ExpandWindowRectToTargetWithinBounds(const RECT& currentRect, int targetW, int targetH, const RECT& bounds, const POINT* anchorScreenPt = nullptr);


static D2D1_SIZE_F GetUncroppedLogicalImageSize();
static D2D1_SIZE_F GetLogicalImageSize();
D2D1_SIZE_F GetVisualImageSize();
VisualState GetVisualState();
bool GetPrimaryImageDisplayMetrics(HWND hwnd, ImageDisplayMetrics& out);
static inline bool IsSmallImageForUpscaleGuard(float imgW, float imgH, bool isVector) {
    return ShouldGuardSmallImageUpscale(imgW, imgH, isVector, g_uiScale);
}

static inline std::wstring StripMenuShortcut(const wchar_t* label) {
    if (!label) return L"";
    std::wstring_view sv(label);
    const size_t tab = sv.find(L'\t');
    return std::wstring(tab == std::wstring_view::npos ? sv : sv.substr(0, tab));
}

static inline std::wstring FormatOnlyExtLabel(const std::wstring& ext) {
    wchar_t buf[64]{};
    const wchar_t* fmt = AppStrings::g.Dialog_Format_OnlyExt ? AppStrings::g.Dialog_Format_OnlyExt : L"%ls only";
    swprintf_s(buf, fmt, ext.c_str());
    return buf;
}

float ComputeBaseFitScaleForVisual(const VisualState& vs, float winW, float winH);
void SetLockWindowSize(HWND hwnd, bool locked);


void ApplyFullScreenZoomMode(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource ||
        (!g_isFullScreen && !IsZoomed(hwnd) && !IsStartupMaximizePending(hwnd))) {
        return;
    }

    // 1. Obtain true intrinsic visual dimensions (imgW, imgH) unpolluted by DComp surface size
    float imgW = 0.0f;
    float imgH = 0.0f;
    VisualState vs = GetVisualState();

    if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && GetPaneContext(PaneSlot::Primary).metadata.Height > 0) {
        imgW = (float)(vs.IsRotated90 ? GetPaneContext(PaneSlot::Primary).metadata.Height : GetPaneContext(PaneSlot::Primary).metadata.Width);
        imgH = (float)(vs.IsRotated90 ? GetPaneContext(PaneSlot::Primary).metadata.Width : GetPaneContext(PaneSlot::Primary).metadata.Height);
    } else if (GetPaneContext(PaneSlot::Primary).resource) {
        D2D1_SIZE_F sz = GetPaneContext(PaneSlot::Primary).resource.GetSize();
        imgW = vs.IsRotated90 ? sz.height : sz.width;
        imgH = vs.IsRotated90 ? sz.width : sz.height;
    }
    if (imgW <= 0.0f || imgH <= 0.0f) return;

    // 2. Get effective window client dimensions
    RECT rc = GetEffectiveClientRect(hwnd);
    float winW = (float)rc.right;
    float winH = (float)rc.bottom;
    if (winW <= 0.0f || winH <= 0.0f) return;

    // 3. Compute base fit scale from true intrinsic size (incorporating < 200px small image protection)
    VisualState vsIntrinsic = vs;
    vsIntrinsic.VisualSize = D2D1::SizeF(imgW, imgH);
    float baseFit = ComputeBaseFitScaleForVisual(vsIntrinsic, winW, winH);
    if (baseFit <= 0.0001f) baseFit = 1.0f;

    // 4. Determine target scale factor based on FullScreenZoomMode configuration
    // 100% when the image fits the screen, otherwise fit
    float targetScale = 1.0f;
    if (imgW > winW || imgH > winH) {
        targetScale = std::min(winW / imgW, winH / imgH);
    }

    // 5. Calculate final Zoom value (baseFit * Zoom = targetScale) & reset pan offsets
    GetPaneContext(PaneSlot::Primary).view.Zoom = targetScale / baseFit;
    GetPaneContext(PaneSlot::Primary).view.PanX = 0;
    GetPaneContext(PaneSlot::Primary).view.PanY = 0;
}
static bool g_isAutoLocked = false;






// [Interpolation] Get best interpolation mode
// Scaling=Nearest forces nearest neighbour; Auto picks it for pixel art.
static bool IsEffectivelyPixelArtMode(float totalScale, float origW, float origH, double entropy = 8.0, bool hasEntropy = false) {
    switch (g_config.Scaling) {
        case ScalingMode::Nearest: return true;
        case ScalingMode::Linear:
        case ScalingMode::HighQualityCubic: return false;
        case ScalingMode::Auto:
        default:
            return ColorMath::IsEffectivelyPixelArtMode(totalScale, origW, origH, 0, 0, 0, entropy, hasEntropy);
    }
}


static D2D1_INTERPOLATION_MODE GetOptimalD2DInterpolationMode(float totalScale, float origW, float origH, double entropy = 8.0, bool hasEntropy = false) {
    if (IsEffectivelyPixelArtMode(totalScale, origW, origH, entropy, hasEntropy)) {
        return D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    }

    if (g_config.Scaling == ScalingMode::Linear) return D2D1_INTERPOLATION_MODE_LINEAR;
    return D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
}

static DCOMPOSITION_BITMAP_INTERPOLATION_MODE GetOptimalDCompInterpolationMode(float totalScale, float origW, float origH, double entropy = 8.0, bool hasEntropy = false) {
    if (IsEffectivelyPixelArtMode(totalScale, origW, origH, entropy, hasEntropy)) {
        return DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    }

    // DComp lacks cubic, fallback to linear for dynamic interactive track
    return DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR;
}

bool GetCurrentPixelArtState(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return false;

    D2D1_SIZE_F visualSize = GetVisualImageSize();
    float imgW = visualSize.width;
    float imgH = visualSize.height;
    if (imgW <= 0 || imgH <= 0) return false;

    RECT rc = GetEffectiveClientRect(hwnd);
    float winW = (float)(rc.right - rc.left);
    float winH = (float)(rc.bottom - rc.top);
    if (winW <= 0 || winH <= 0) return false;

    float fitScale = std::min(winW / imgW, winH / imgH);
    const auto& res = GetPaneContext(PaneSlot::Primary).resource;
    const bool isVector = (res.isSvg || res.isWebView);
    if (IsSmallImageForUpscaleGuard(imgW, imgH, isVector) && fitScale > 1.0f) {
        fitScale = 1.0f;
    }

    float totalScale = fitScale * GetPaneContext(PaneSlot::Primary).view.Zoom;

    // Also resolve origW/origH
    float origW = imgW;
    float origH = imgH;
    if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && GetPaneContext(PaneSlot::Primary).metadata.Height > 0) {
        origW = (float)GetPaneContext(PaneSlot::Primary).metadata.Width;
        origH = (float)GetPaneContext(PaneSlot::Primary).metadata.Height;
    }

    return IsEffectivelyPixelArtMode(totalScale, origW, origH);
}



// True while the user is interactively resizing/moving the window (WM_ENTERSIZEMOVE/WM_EXITSIZEMOVE)
bool g_isInSizeMove = false;
static float s_resizeInitialAbsoluteScale = 1.0f;
static float s_resizeInitialWinW = 0.0f;
static float s_resizeInitialWinH = 0.0f;
static bool s_maintainAbsoluteScale = false;
static bool s_resizeStartedWithBorders = false;
static bool s_resizeSnapLocked = false;        // Currently snapped to 100% during border resize
static float s_resizeSnapTarget = 1.0f;        // True 100% scale (accounts for downscaled surfaces)
static float s_resizePrevTotalScale = 0.0f;

static bool OpenPathOrDirectory(HWND hwnd, const std::wstring& path, bool clearThumbCache = true);
static std::wstring PickFolder(HWND hwnd, const std::wstring& initialPath = L"");
static void ZoomAtCursor(HWND hwnd, float wheelNotches, POINT screenPt);
static void SetFullscreenMode(HWND hwnd, bool enter, bool restoreMaximized);
bool IsTelemetryNeeded();
static void RequestCloseWindow(HWND hwnd);

static void ApplyUIScale(float scale) {
    if (scale < 0.75f) scale = 0.75f;
    if (scale > 4.0f) scale = 4.0f;
    g_uiScale = scale;

    if (g_uiRenderer) {
        g_uiRenderer->SetUIScale(g_uiScale);
    }
}

static float ResolveUIScale(UINT dpi) {
    return (float)dpi / 96.0f;
}

struct AppIconLoadResult {
    HICON icon = nullptr;
    bool owned = false;
};

static AppIconLoadResult LoadAppIconForPixelSize(HINSTANCE hInst, int px) noexcept {
    const int targetPx = (std::max)(px, 16);
    HICON hIcon = nullptr;
    if (SUCCEEDED(LoadIconWithScaleDown(hInst, MAKEINTRESOURCEW(1), targetPx, targetPx, &hIcon)) && hIcon) {
        return { hIcon, true };
    }
    hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, targetPx, targetPx, LR_DEFAULTCOLOR));
    if (hIcon) {
        return { hIcon, true };
    }
    return { LoadIconW(hInst, MAKEINTRESOURCEW(1)), false };
}

static AppIconLoadResult s_windowIconBig{};
static AppIconLoadResult s_windowIconSmall{};
static UINT s_windowIconDpi = 0;

static void UpdateWindowIconsForDpi(HWND hwnd, UINT dpi) {
    if (!hwnd) return;
    if (dpi == 0) dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = GetDpiForSystem();
    if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;
    if (dpi == s_windowIconDpi && s_windowIconBig.icon && s_windowIconSmall.icon) {
        return;
    }

    HINSTANCE hInst = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
    if (!hInst) hInst = GetModuleHandleW(nullptr);

    // Match Windows 10/11 default taskbar (24px @ 96 DPI) and Win10 small taskbar (16px @ 96 DPI).
    const int bigPx = MulDiv(24, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
    const int smallPx = MulDiv(16, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);

    const AppIconLoadResult newBig = LoadAppIconForPixelSize(hInst, bigPx);
    const AppIconLoadResult newSmall = LoadAppIconForPixelSize(hInst, smallPx);

    if (newBig.icon) {
        const AppIconLoadResult oldBig = s_windowIconBig;
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(newBig.icon));
        s_windowIconBig = newBig;
        if (oldBig.owned && oldBig.icon && oldBig.icon != newBig.icon) {
            DestroyIcon(oldBig.icon);
        }
    }
    if (newSmall.icon) {
        const AppIconLoadResult oldSmall = s_windowIconSmall;
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(newSmall.icon));
        s_windowIconSmall = newSmall;
        if (oldSmall.owned && oldSmall.icon && oldSmall.icon != newSmall.icon) {
            DestroyIcon(oldSmall.icon);
        }
    }
    s_windowIconDpi = dpi;
}

static void DestroyWindowIcons(HWND hwnd) {
    if (hwnd) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, 0);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, 0);
    }
    if (s_windowIconBig.owned && s_windowIconBig.icon) {
        DestroyIcon(s_windowIconBig.icon);
    }
    if (s_windowIconSmall.owned && s_windowIconSmall.icon) {
        DestroyIcon(s_windowIconSmall.icon);
    }
    s_windowIconBig = {};
    s_windowIconSmall = {};
    s_windowIconDpi = 0;
}

static void RefreshWindowDpi(HWND hwnd, UINT dpiHint = 0) {
    UINT dpi = dpiHint;
    if (dpi == 0 && hwnd) {
        dpi = GetDpiForWindow(hwnd);
    }
    if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;
    ApplyUIScale(ResolveUIScale(dpi));
    if (hwnd) {
        UpdateWindowIconsForDpi(hwnd, dpi);
    }
}

// [DComp] Render bitmap to DComp Pending Surface and trigger cross-fade
bool RenderImageToDComp(HWND hwnd, ImageResource& res, bool isFastUpgrade, bool allowDownsampling, float downsampleScale); // fwd decl
bool RenderImageToDComp(HWND hwnd, ImageResource& res, bool isFastUpgrade = false); // fwd decl
static float GetCurrentRealScale(HWND hwnd); // fwd decl
static bool FileExists(LPCWSTR path); // fwd decl

// Helper: Copy text to clipboard
static bool CopyToClipboard(HWND hwnd, const std::wstring& text) {
    if (!OpenClipboard(hwnd)) return false;
    EmptyClipboard();
    size_t size = (text.length() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (hMem) {
        memcpy(GlobalLock(hMem), text.c_str(), size);
        GlobalUnlock(hMem);
        SetClipboardData(CF_UNICODETEXT, hMem);
    }
    CloseClipboard();
    return hMem != nullptr;
}





bool CheckWritePermission(const std::wstring& path) {
    std::wstring dir = path;
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        size_t lastSlash = path.find_last_of(L"\\/");
        if (lastSlash != std::wstring::npos) {
            dir = path.substr(0, lastSlash);
        }
    }
    if (dir.empty()) return true;

    std::wstring testFile = dir + L"\\qv_write_test.tmp";
    HANDLE hFile = CreateFileW(testFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    CloseHandle(hFile);
    return true;
}

static std::wstring ResolveAppDataIniPath(bool isPackaged) {
    wchar_t appDataPath[MAX_PATH * 2]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appDataPath))) {
        std::wstring configDir = std::wstring(appDataPath) + L"\\QuickViewLite";
        SystemInfo::EnsureDirectoryRecursive(configDir);
        return configDir + L"\\QuickViewLite.ini";
    }
    if (isPackaged) {
        std::wstring localAppData = SystemInfo::GetLocalAppDataDir();
        if (!localAppData.empty()) {
            std::wstring configDir = localAppData + L"\\QuickViewLite";
            SystemInfo::EnsureDirectoryRecursive(configDir);
            return configDir + L"\\QuickViewLite.ini";
        }
    }
    return {};
}

std::wstring GetConfigPath() {
    const bool isPackaged = SystemInfo::IsPackagedApp();
    std::wstring portablePath;
    if (!isPackaged) {
        wchar_t exePath[MAX_PATH * 2]{};
        DWORD exeLen = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
        std::wstring exeDir = (exeLen > 0 && exeLen < std::size(exePath)) ? std::wstring(exePath, exeLen) : std::wstring{};
        size_t lastSlash = exeDir.find_last_of(L"\\/");
        if (lastSlash != std::wstring::npos) exeDir = exeDir.substr(0, lastSlash);

        portablePath = exeDir + L"\\QuickViewLite.ini";

        // 1. If Portable INI exists, use it.
        if (GetFileAttributesW(portablePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return portablePath;
        }
    }

    // 2. Default to AppData (always enforced for packaged MSIX / Store apps)
    std::wstring appDataIni = ResolveAppDataIniPath(isPackaged);
    if (!appDataIni.empty()) {
        return appDataIni;
    }

    return portablePath.empty() ? L"QuickViewLite.ini" : portablePath; // Fallback
}



// --- Forward Declarations ---
LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
void OnPaint(HWND hwnd);
void OnResize(HWND hwnd, UINT width, UINT height);
FireAndForget LoadImageAsync(HWND hwnd, std::wstring path, bool showOSD = true, QuickView::BrowseDirection dir = QuickView::BrowseDirection::IDLE);
void RefreshImageDisplay(HWND hwnd);
void ReloadCurrentImage(HWND hwnd);
void Navigate(HWND hwnd, int direction);
void NavigateEdge(HWND hwnd, bool toLast);
void ProcessEngineEvents(HWND hwnd);
void ReleaseImageResources();
void PerformSmartZoom(HWND hwnd, float newTotalScale, const POINT* centerPt, bool forceWindowLock, bool animateDisplay = false);
static void RestoreCurrentExifOrientation();
static void HandleExifPreRotation(const EngineEvent& evt);





extern HWND g_mainHwnd;











static float ComputeZoomStep(float wheelDelta) {
    float factor = 1.0f + (g_config.WheelZoomSpeed / 100.0f);
    const float unit = (wheelDelta >= 0.0f) ? factor : (1.0f / factor);
    const float count = (std::max)(1.0f, fabsf(wheelDelta));
    return powf(unit, count);
}

float ComputeZoomMultiplier(float delta, bool fineInterval) {
    float step = fineInterval ? 0.01f : (g_config.WheelZoomSpeed / 100.0f);
    if (delta > 0.0f) return 1.0f + step * delta;
    return 1.0f / (1.0f + step * fabsf(delta));
}














// No user rotation/flip in Lite: the effective orientation is the EXIF one.
static inline int GetEffectiveExifOrientation(int baseExif) {
    return (baseExif >= 1 && baseExif <= 8) ? baseExif : 1;
}

// Helper: Check if panning makes sense (image exceeds window OR window exceeds screen)
bool CanPan(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return false;

    RECT rc = GetEffectiveClientRect(hwnd);
    float windowW = (float)(rc.right - rc.left);
    float windowH = (float)(rc.bottom - rc.top);
    
    D2D1_SIZE_F imgSize = GetPaneContext(PaneSlot::Primary).resource.GetSize();
    float fitScale = std::min(windowW / imgSize.width, windowH / imgSize.height);
    float scaledW = imgSize.width * fitScale * GetPaneContext(PaneSlot::Primary).view.Zoom;
    float scaledH = imgSize.height * fitScale * GetPaneContext(PaneSlot::Primary).view.Zoom;
    
    // Condition 0: Always allow pan if zoomed in
    if (GetPaneContext(PaneSlot::Primary).view.Zoom > 1.01f) return true;

    // Condition 1: Image exceeds window bounds
    if (scaledW > windowW + 1.0f || scaledH > windowH + 1.0f) {
        return true;
    }
    
    // Condition 2: Window exceeds screen bounds (locked window mode or zoomed beyond screen)
    // Get screen work area (excludes taskbar)
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    if (GetMonitorInfo(hMon, &mi)) {
        RECT windowRect; GetWindowRect(hwnd, &windowRect);
        int winW = windowRect.right - windowRect.left;
        int winH = windowRect.bottom - windowRect.top;
        int screenW = mi.rcWork.right - mi.rcWork.left;
        int screenH = mi.rcWork.bottom - mi.rcWork.top;
        
        // If window is larger than screen work area in either dimension
        if (winW > screenW || winH > screenH) {
            return true;
        }
    }
    
    return false;
}


static UINT GetMaxBitmapSurfaceSize() {
    if (g_compEngine && g_compEngine->IsInitialized()) {
        return g_compEngine->GetMaxStandardSurfaceSize();
    }
    return g_maxBitmapSurfaceSize;
}

static bool IsActiveTitanBitmapView(const CImageLoader::ImageMetadata& meta) {
    if (g_imageEngine && g_imageEngine->IsTitanModeEnabled()) {
        return true;
    }
    if (meta.Width > 0 && meta.Height > 0 && !meta.Format.empty()) {
        std::wstring fmtUpper = meta.Format;
        std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
        if (QuickView::IsTitanSupportedFormat(fmtUpper) &&
            QuickView::ShouldTriggerTitanByDimensions(meta.Width, meta.Height, GetMaxBitmapSurfaceSize())) {
            return true;
        }
    }
    return false;
}



static D2D1_SIZE_U ComputeDesiredBitmapSurfaceSize(UINT winW, UINT winH, const ImageResource& res, bool allowDownsampling = false, float downsampleScale = 1.0f) {
    if (!res.bitmap || res.isSvg) return D2D1::SizeU(0, 0);
    if (winW == 0 || winH == 0) return D2D1::SizeU(0, 0);
    if (IsActiveTitanBitmapView(GetPaneContext(PaneSlot::Primary).metadata)) return D2D1::SizeU(0, 0);

    // Physical (pre-Flip*Rotate) dimensions so surface aspect ratio matches VisualState::PhysicalSize
    const D2D1_SIZE_F physSize = GetVisualState().PhysicalSize;
    float originalW = physSize.width;
    float originalH = physSize.height;
    if (originalW <= 0.0f || originalH <= 0.0f) {
        D2D1_SIZE_F bmpSize = res.GetSize();
        originalW = bmpSize.width;
        originalH = bmpSize.height;
    }
    if (originalW <= 0.0f || originalH <= 0.0f) return D2D1::SizeU(0, 0);

    // [Surface Pool Architecture with Adaptive Downsampling]
    // For standard images within GPU surface limits, allocate up to 1:1 native resolution
    // within a total pixel budget so tall/panoramic images are not shrunk to screen bounds.
    // For downsampling under Auto (0) or HQ Cubic (3), allocate the target viewport scale to enable true D2D bicubic anti-aliasing.
    float desiredScale = 1.0f;
    if (res.srScale > 1.01f) {
        desiredScale = res.srScale;
    } else if (allowDownsampling && downsampleScale > 0.001f && downsampleScale < 0.999f) {
        desiredScale = downsampleScale;
    }

    const ColorMath::SurfaceSize2D bounded = ColorMath::ComputeBoundedBitmapSurfaceSize(
        originalW, originalH, desiredScale, GetMaxBitmapSurfaceSize(), QuickView::kStandardSurfacePixelBudget);
    return D2D1::SizeU(bounded.width, bounded.height);
}

static bool ShouldUpgradeBitmapSurface(const D2D1_SIZE_U& desired) {
    if (desired.width == 0 || desired.height == 0) return false;
    if (g_lastSurfaceSize.width <= 0.0f || g_lastSurfaceSize.height <= 0.0f) return true;
    const float curW = g_lastSurfaceSize.width;
    const float curH = g_lastSurfaceSize.height;
    return (std::abs(static_cast<int>(desired.width) - static_cast<int>(curW)) > 4 ||
            std::abs(static_cast<int>(desired.height) - static_cast<int>(curH)) > 4);
}

static void ComputeBitmapSurfaceDownsampleArgs(HWND hwnd, bool* outAllowDownsampling, float* outDownsampleScale) {
    float realScale = GetCurrentRealScale(hwnd);
    D2D1_SIZE_F visualSize = GetVisualImageSize();
    const auto& primaryPane = GetPaneContext(PaneSlot::Primary);
    const auto& meta = primaryPane.metadata;
    bool isPixelArt = IsEffectivelyPixelArtMode(realScale, visualSize.width, visualSize.height, meta.Entropy, meta.HasEntropy);
    const bool isHdrSurface =
        (GetImageResourceSurfaceFormat(primaryPane.resource) == DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        meta.hdrMetadata.isHdr ||
        meta.hdrMetadata.hasGainMap ||
        meta.colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr ||
        meta.colorInfo.IsScRgb() ||
        meta.colorInfo.IsSceneLinear();
    // Auto (0) or HQ Cubic (3) enables downsampling refinement when zoomed below 100%
    // Skip surface-level 8-bit bitmap downsampling on HDR FP16 surfaces to avoid SDR clipping.
    *outAllowDownsampling = (realScale < 0.999f) &&
        (g_config.Scaling == ScalingMode::Auto || g_config.Scaling == ScalingMode::HighQualityCubic) &&
        !isPixelArt && !isHdrSurface;
    *outDownsampleScale = realScale;
}

static void TryUpgradeBitmapSurface(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource || GetPaneContext(PaneSlot::Primary).resource.isSvg || GetPaneContext(PaneSlot::Primary).resource.isWebView) return;
    if (g_isLoading) return;
    if (IsActiveTitanBitmapView(GetPaneContext(PaneSlot::Primary).metadata)) return;

    RECT rc = GetEffectiveClientRect(hwnd);
    if (rc.right <= 0 || rc.bottom <= 0) return;

    bool allowDownsampling = false;
    float realScale = 1.0f;
    ComputeBitmapSurfaceDownsampleArgs(hwnd, &allowDownsampling, &realScale);

    D2D1_SIZE_U desired = ComputeDesiredBitmapSurfaceSize((UINT)rc.right, (UINT)rc.bottom, GetPaneContext(PaneSlot::Primary).resource, allowDownsampling, realScale);
    if (!ShouldUpgradeBitmapSurface(desired)) return;

    RenderImageToDComp(hwnd, GetPaneContext(PaneSlot::Primary).resource, true, allowDownsampling, realScale);
}

// [DComp] Render content (Bitmap or SVG) to DComp Pending Surface
// For SVG: Uses Direct2D Native path with real-time transform (Lossless Zoom)
// For Bitmap: Uses existing logic
bool RenderImageToDComp(HWND hwnd, ImageResource& res, bool isFastUpgrade, bool allowDownsampling, float downsampleScale);

bool RenderImageToDComp(HWND hwnd, ImageResource& res, bool isFastUpgrade) {
    return RenderImageToDComp(hwnd, res, isFastUpgrade, false, 1.0f);
}

bool RenderImageToDComp(HWND hwnd, ImageResource& res, [[maybe_unused]] bool isFastUpgrade, bool allowDownsampling, float downsampleScale) {
    if (!g_compEngine || !g_compEngine->IsInitialized()) return false;

    RECT rc = GetEffectiveClientRect(hwnd);
    UINT winW = rc.right; UINT winH = rc.bottom;
    const auto& meta = GetPaneContext(PaneSlot::Primary).metadata;

    // Empty resource: clear the surface
    if (!res) {
        ID2D1DeviceContext* ctx = g_compEngine->BeginPendingUpdate(winW > 0 ? winW : 1, winH > 0 ? winH : 1, false, 0, 0, false, DXGI_FORMAT_B8G8R8A8_UNORM, meta.hasAlpha);
        if (!ctx) return false;
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        g_compEngine->EndPendingUpdate();
        g_compEngine->SwapLayers();
        return true;
    }

    if (winW == 0 || winH == 0 || !res.bitmap) return false;

    UINT surfW = winW;
    UINT surfH = winH;

    // [Titan] Giant images: the surface holds a screen-sized base layer; tiles stream on top.
    bool isTitan = false;
    UINT fullWidth = 0;
    UINT fullHeight = 0;
    if (IsActiveTitanBitmapView(meta)) {
        isTitan = true;
        fullWidth = meta.Width;
        fullHeight = meta.Height;

        const D2D1_SIZE_F titanPhys = GetVisualState().PhysicalSize;
        const float aspectW = (titanPhys.width > 0.0f) ? titanPhys.width : (float)fullWidth;
        const float aspectH = (titanPhys.height > 0.0f) ? titanPhys.height : (float)fullHeight;
        if (aspectW > 0.0f && aspectH > 0.0f) {
            const float fullAspect = aspectW / aspectH;
            const float winAspect = (float)winW / (float)winH;
            if (fullAspect > winAspect) {
                surfW = winW;
                surfH = (UINT)(winW / fullAspect);
            } else {
                surfW = (UINT)(winH * fullAspect);
                surfH = winH;
            }
            if (surfW == 0) surfW = 1;
            if (surfH == 0) surfH = 1;
        }
    } else {
        const D2D1_SIZE_U desired = ComputeDesiredBitmapSurfaceSize(winW, winH, res, allowDownsampling, downsampleScale);
        if (desired.width > 0 && desired.height > 0) {
            surfW = desired.width;
            surfH = desired.height;
        }
    }

    const DXGI_FORMAT imageSurfaceFormat = GetImageResourceSurfaceFormat(res);
    ID2D1DeviceContext* ctx = g_compEngine->BeginPendingUpdate(surfW, surfH, isTitan, fullWidth, fullHeight, false, imageSurfaceFormat, meta.hasAlpha);
    if (!ctx) return false;
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));

    const D2D1_SIZE_F bmpSize = res.GetSize();
    const D2D1_SIZE_F uncropPhys = GetUncroppedLogicalImageSize();
    const float imgW = (uncropPhys.width > 0.0f) ? uncropPhys.width : bmpSize.width;
    const float imgH = (uncropPhys.height > 0.0f) ? uncropPhys.height : bmpSize.height;
    const float bmpScaleX = bmpSize.width / (std::max)(1.0f, imgW);
    const float bmpScaleY = bmpSize.height / (std::max)(1.0f, imgH);

    float scaleCalcW = imgW;
    float scaleCalcH = imgH;
    if (isTitan && (imgW < (float)fullWidth || imgH < (float)fullHeight)) {
        scaleCalcW = (float)fullWidth;
        scaleCalcH = (float)fullHeight;
    }
    const float scale = std::min((float)surfW / scaleCalcW, (float)surfH / scaleCalcH);
    g_lastFitScale = scale;

    const D2D1_RECT_F srcRect = D2D1::RectF(0.0f, 0.0f, imgW * bmpScaleX, imgH * bmpScaleY);
    const float drawScale = std::min((float)surfW / imgW, (float)surfH / imgH);
    const float drawW = imgW * drawScale;
    const float drawH = imgH * drawScale;
    const float x = std::round((surfW - drawW) / 2.0f);
    const float y = std::round((surfH - drawH) / 2.0f);
    const D2D1_RECT_F destRect = D2D1::RectF(x, y, x + drawW, y + drawH);

    // Interpolation follows the on-screen magnification, not the surface ratio
    const float absoluteScale = GetCurrentRealScale(hwnd);
    const D2D1_INTERPOLATION_MODE interpMode = GetOptimalD2DInterpolationMode(absoluteScale, imgW, imgH, meta.Entropy, meta.HasEntropy);
    const bool isPixelArt = IsEffectivelyPixelArtMode(absoluteScale, imgW, imgH, meta.Entropy, meta.HasEntropy);
    const bool isHdrFloatSurface = (imageSurfaceFormat == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool hasMetrics = meta.HasSharpness && meta.HasEntropy;

    bool drawn = false;
    // [HQ Cubic Downsampling] D2D bicubic prefilter plus a light adaptive unsharp mask
    // to keep text edges crisp when the image is shown below 100%.
    const bool isDownscaleHqCubic = !isHdrFloatSurface && (drawScale < 0.999f) && !isPixelArt &&
        (g_config.Scaling == ScalingMode::Auto || g_config.Scaling == ScalingMode::HighQualityCubic);
    if (isDownscaleHqCubic) {
        ComPtr<ID2D1Effect> cropEffect;
        ComPtr<ID2D1Effect> scaleEffect;
        if (SUCCEEDED(ctx->CreateEffect(CLSID_D2D1Crop, &cropEffect)) &&
            SUCCEEDED(ctx->CreateEffect(CLSID_D2D1Scale, &scaleEffect))) {
            cropEffect->SetInput(0, res.bitmap.Get());
            cropEffect->SetValue(D2D1_CROP_PROP_RECT, srcRect);

            const float sx = (destRect.right - destRect.left) / (srcRect.right - srcRect.left);
            const float sy = (destRect.bottom - destRect.top) / (srcRect.bottom - srcRect.top);
            scaleEffect->SetInputEffect(0, cropEffect.Get());
            scaleEffect->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(sx, sy));
            scaleEffect->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);

            const D2D1_POINT_2F targetOffset = D2D1::Point2F(std::round(destRect.left - srcRect.left * sx),
                                                             std::round(destRect.top - srcRect.top * sy));

            float downscaleSharpness = std::clamp(1.0f - std::min(sx, sy), 0.0f, 0.65f);
            if (hasMetrics && meta.Sharpness >= 800.0 && meta.Entropy >= 7.3) {
                downscaleSharpness *= 0.35f; // grainy / high-ISO content
            }

            ComPtr<ID2D1Effect> sharpenEffect;
            if (downscaleSharpness > 0.05f && SUCCEEDED(ctx->CreateEffect(CLSID_D2D1Sharpen, &sharpenEffect))) {
                sharpenEffect->SetInputEffect(0, scaleEffect.Get());
                sharpenEffect->SetValue(D2D1_SHARPEN_PROP_SHARPNESS, downscaleSharpness);
                sharpenEffect->SetValue(D2D1_SHARPEN_PROP_THRESHOLD, 0.025f);
                ctx->DrawImage(sharpenEffect.Get(), &targetOffset);
            } else {
                ctx->DrawImage(scaleEffect.Get(), &targetOffset);
            }
            drawn = true;
        }
    }
    if (!drawn) {
        const D2D1_INTERPOLATION_MODE drawMode =
            (isHdrFloatSurface && interpMode == D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC)
                ? D2D1_INTERPOLATION_MODE_LINEAR
                : interpMode;
        ctx->DrawBitmap(res.bitmap.Get(), &destRect, 1.0f, drawMode, &srcRect);
    }

    g_lastFitOffset = D2D1::Point2F((surfW - imgW * scale) / 2.0f, (surfH - imgH * scale) / 2.0f);

    g_compEngine->EndPendingUpdate();
    g_lastSurfaceSize = D2D1::SizeF((float)surfW, (float)surfH);

    // Instant GPU layer swap
    g_compEngine->SwapLayers();
    if (g_compEngine->IsInitialized()) {
        SyncDCompState(hwnd, (float)winW, (float)winH);
    }
    return true;
}

// --- Helper Functions ---

bool FileExists(LPCWSTR path) {
    DWORD dwAttrib = GetFileAttributesW(path);
    return (dwAttrib != INVALID_FILE_ATTRIBUTES && !(dwAttrib & FILE_ATTRIBUTE_DIRECTORY));
}


void ReleaseImageResources() {
    GetPaneContext(PaneSlot::Primary).resource.Reset();
    Sleep(50);
}
namespace {
static float MeasureStringWidth(const wchar_t* text, float fontSize, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL) {
    if (!text || !*text) return 0.0f;

    struct CacheEntry { wchar_t t[32]; float s; DWRITE_FONT_WEIGHT w; float width; };
    static CacheEntry s_cache[16];
    static int s_cacheHead = 0;
    static int s_cacheSize = 0;

    for (int i = 0; i < s_cacheSize; ++i) {
        if (s_cache[i].s == fontSize && s_cache[i].w == weight && wcscmp(s_cache[i].t, text) == 0) return s_cache[i].width;
    }

    static ComPtr<IDWriteFactory> pDW;
    static ComPtr<IDWriteTextFormat> pFmt;
    static float s_lastSize = 0.0f;
    static DWRITE_FONT_WEIGHT s_lastWeight = DWRITE_FONT_WEIGHT_NORMAL;
    if (s_lastSize != fontSize || s_lastWeight != weight) {
        s_lastSize = fontSize;
        s_lastWeight = weight;
        pFmt.Reset();
    }
    if (!pDW) DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(pDW.GetAddressOf()));
    if (pDW && !pFmt) {
        pDW->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize, L"zh-CN", &pFmt);
    }
    
    float width = (float)wcslen(text) * fontSize * 0.6f;
    if (pDW && pFmt) {
        ComPtr<IDWriteTextLayout> pLayout;
        if (SUCCEEDED(pDW->CreateTextLayout(text, (UINT32)wcslen(text), pFmt.Get(), 3000.0f, 200.0f, &pLayout))) {
            DWRITE_TEXT_METRICS metrics = {};
            pLayout->GetMetrics(&metrics);
            width = metrics.widthIncludingTrailingWhitespace;
        }
    }
    
    if (wcslen(text) < 32) {
        int idx = (s_cacheSize < 16) ? s_cacheSize++ : s_cacheHead;
        wcscpy_s(s_cache[idx].t, 32, text);
        s_cache[idx].s = fontSize;
        s_cache[idx].w = weight;
        s_cache[idx].width = width;
        if (s_cacheSize >= 16) s_cacheHead = (s_cacheHead + 1) % 16;
    }
    return width;
}
}


// --- Draw Functions ---

// --- Window Controls ---
// [Refactored] Hit testing moved to UIRenderer::HitTestWindowControls
// Hover state tracked as index: -1=None, 0=Close, 1=Max, 2=Min
static int g_winCtrlHoverState = -1;
static int g_winCtrlPressedState = -1;

static int HitTestWindowControlButton(POINT pt) {
    if (!g_uiRenderer) return -1;

    WindowControlHit hit = g_uiRenderer->HitTestWindowControls((float)pt.x, (float)pt.y);
    switch (hit) {
        case WindowControlHit::Close:    return 0;
        case WindowControlHit::Maximize: return 1;
        case WindowControlHit::Minimize: return 2;
        default:                         return -1;
    }
}

static bool ExecuteWindowControlButton(HWND hwnd, int buttonIndex) {
    switch (buttonIndex) {
        case 0:
            SendMessage(hwnd, WM_CLOSE, 0, 0);
            return true;
        case 1: {
            // [Fix] Exit Fullscreen if active, else toggle Maximize
            if (g_isFullScreen) {
                SendMessage(hwnd, WM_COMMAND, IDM_FULLSCREEN, 0);
            } else {
                {
                    if (g_config.MaximizeIsFullscreen) {
                        SetFullscreenMode(hwnd, true, false);
                        return true;
                    }
                    // Standard Windows Maximize
                    bool wasZoomed = IsZoomed(hwnd);
                    ShowWindow(hwnd, wasZoomed ? SW_RESTORE : SW_MAXIMIZE);
                    // Reset view state if restoring
                    if (wasZoomed) {
                        GetPaneContext(PaneSlot::Primary).view.Reset();
                        RestoreCurrentExifOrientation();
                    }
                }
            }
            return true;
        }
        case 2:
            PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
            return true;
        default:
            return false;
    }
}

// Unified Repaint Request System

using QuickView::PaintLayer;
using QuickView::HasLayer;

// Global window handle for RequestRepaint (set in wWinMain)
HWND g_mainHwnd = nullptr;
HIMC g_defaultIMC = nullptr;

void RequestRepaint(PaintLayer layer) {
  if (g_uiRenderer) {
    if (HasLayer(layer, PaintLayer::Static)) {
      g_uiRenderer->MarkStaticDirty();
    }
    if (HasLayer(layer, PaintLayer::Dynamic)) {
      g_uiRenderer->MarkDynamicDirty();
    }
    if (HasLayer(layer, PaintLayer::Image)) {
      g_isImageDirty = true;
    }
  }

  if (g_mainHwnd) {
    ::InvalidateRect(g_mainHwnd, nullptr, FALSE);
  }
}

void SyncDecodeProgressTimer(HWND hwnd) {
  if (!hwnd) return;
  static bool s_decodeProgressTimerRunning = false;
  const bool menuOpen = QuickView::UI::Menu::GeekContextMenu::IsMenuOpen();
  const bool wantTimer = !menuOpen &&
      (g_isLoading || g_isLeftPaneDecoding || (g_uiRenderer && g_uiRenderer->NeedsDecodeProgressTimer()));
  if (wantTimer && !s_decodeProgressTimerRunning) {
      SetTimer(hwnd, 995, 33, nullptr);
      s_decodeProgressTimerRunning = true;
  } else if (!wantTimer && s_decodeProgressTimerRunning) {
      KillTimer(hwnd, 995);
      s_decodeProgressTimerRunning = false;
  }
}


// SDR-only output: track the display's SDR state (used for uploads) and
// repaint when it changes.
static void RefreshDisplayColorPipeline(HWND hwnd, bool requestFullRepaint) {
    if (!g_compEngine) return;
    const bool changed = g_compEngine->RefreshDisplayColorState(false);
    if (g_renderEngine) {
        g_renderEngine->SetDisplayColorState(g_compEngine->GetDisplayColorState());
    }
    if (changed && GetPaneContext(PaneSlot::Primary).resource) {
        RefreshImageDisplay(hwnd);
    }
    if (requestFullRepaint || changed) {
        RequestRepaint(PaintLayer::All);
    }
}









static std::wstring FormatDisplayTitleName(const std::wstring& path, const CImageLoader::ImageMetadata& /*meta*/) {
    const size_t slashPos = path.find_last_of(L"\\/");
    return (slashPos == std::wstring::npos) ? path : path.substr(slashPos + 1);
}







// Open a file, or the first image of a folder.
static bool OpenPathOrDirectory(HWND hwnd, const std::wstring& path, bool /*clearThumbCache*/) {
    if (path.empty()) return false;

    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    auto& pane = GetPaneContext(PaneSlot::Primary);

    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        pane.navigator.Initialize(path, hwnd);
        if (pane.navigator.Count() == 0) {
            g_osd.Show(hwnd, AppStrings::g.OSD_FolderEmpty, false);
            return false;
        }
        pane.view.Reset();
        LoadImageAsync(hwnd, pane.navigator.First());
        RequestRepaint(PaintLayer::All);
        return true;
    }

    pane.view.Reset();
    if (!pane.navigator.TrySelectExisting(path)) {
        pane.navigator.Initialize(path, hwnd, true);
    }
    LoadImageAsync(hwnd, pane.navigator.GetResolvedPath(path));
    RequestRepaint(PaintLayer::All);
    return true;
}

static std::wstring PickFolder(HWND hwnd, const std::wstring& initialPath) {
    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (FAILED(hr) || !dialog) return L"";

    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options))) return L"";
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);

    if (!initialPath.empty()) {
        std::wstring candidate = initialPath;
        if (!QuickView::IsExistingDirectory(candidate.c_str())) {
            candidate = std::wstring(QuickView::ParentPathView(candidate));
        }
        if (!candidate.empty() && QuickView::PathExists(candidate.c_str())) {
            ComPtr<IShellItem> folderItem;
            if (SUCCEEDED(SHCreateItemFromParsingName(candidate.c_str(), nullptr, IID_PPV_ARGS(&folderItem)))) {
                dialog->SetDefaultFolder(folderItem.Get());
                dialog->SetFolder(folderItem.Get());
            }
        }
    }

    hr = dialog->Show(hwnd);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return L"";
    if (FAILED(hr)) return L"";

    ComPtr<IShellItem> result;
    if (FAILED(dialog->GetResult(&result)) || !result) return L"";

    PWSTR rawPath = nullptr;
    if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) || !rawPath) return L"";

    std::wstring folderPath(rawPath);
    CoTaskMemFree(rawPath);
    return folderPath;
}




// Shortcuts (keep backward compatibility)
#define MarkStaticLayerDirty() RequestRepaint(PaintLayer::Static)
#define MarkDynamicLayerDirty() RequestRepaint(PaintLayer::Dynamic)
#define MarkAllUILayersDirty() RequestRepaint(PaintLayer::Static | PaintLayer::Dynamic)

// Window Controls visibility state (used by WM_MOUSEMOVE for auto-hide logic)
static bool g_showControls = true;

// --- Helpers for Zoom Consistency [Unification] ---

static D2D1_SIZE_F GetUncroppedLogicalImageSize() {
    const auto& primaryPane = GetPaneContext(PaneSlot::Primary);
    if (primaryPane.metadata.Width > 0 && primaryPane.metadata.Height > 0) {
        return D2D1::SizeF((float)primaryPane.metadata.Width, (float)primaryPane.metadata.Height);
    }

    if (g_lastSurfaceSize.width > 0.0f && g_lastSurfaceSize.height > 0.0f) {
        return g_lastSurfaceSize;
    }

    if (!primaryPane.resource) return D2D1::SizeF(0, 0);
    return primaryPane.resource.GetSize();
}

static D2D1_SIZE_F GetLogicalImageSize() {
    return GetVisualState().PhysicalSize;
}

// [Fix] Robust Visual Size Calculation
// Returns the true visual (rotated/flipped/cropped) dimensions from GetVisualState.
D2D1_SIZE_F GetVisualImageSize() {
    return GetVisualState().VisualSize;
}

float ComputeBaseFitScaleForVisual(const VisualState& vs, float winW, float winH) {
    if (vs.VisualSize.width <= 0.0f || vs.VisualSize.height <= 0.0f || winW <= 0.0f || winH <= 0.0f) {
        return 1.0f;
    }

    // "Fit" never upscales: an image smaller than the window stays at 100%.
    float baseFit = std::min(winW / vs.VisualSize.width, winH / vs.VisualSize.height);
    if (baseFit > 1.0f) baseFit = 1.0f;

    return baseFit;
}

static float ComputeEffectiveBaseFitScale(const VisualState& vs, float winW, float winH) {
    return ComputeBaseFitScaleForVisual(vs, winW, (std::max)(1.0f, winH));
}























// Sharpness/entropy metrics feed the pixel-art and downscale heuristics.
bool IsTelemetryNeeded() {
    return g_config.Scaling == ScalingMode::Auto || g_config.Scaling == ScalingMode::HighQualityCubic;
}




static float GetCurrentRealScale(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return 1.0f;
    VisualState vs = GetVisualState();
    D2D1_SIZE_F visualSize = vs.VisualSize;
    if (visualSize.width <= 0.0f || visualSize.height <= 0.0f) return 1.0f;

    float originalW = visualSize.width;
    if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && GetPaneContext(PaneSlot::Primary).metadata.Height > 0) {
        float rawW = (float)GetPaneContext(PaneSlot::Primary).metadata.Width;
        float rawH = (float)GetPaneContext(PaneSlot::Primary).metadata.Height;
        originalW = vs.IsRotated90 ? rawH : rawW;
    }

    RECT rcClient = GetEffectiveClientRect(hwnd);
    float winW = (float)(rcClient.right - rcClient.left);
    float winH = (float)(rcClient.bottom - rcClient.top);

    float fitScale = ComputeBaseFitScaleForVisual(vs, winW, std::max(1.0f, winH));
    float totalScale = fitScale * GetPaneContext(PaneSlot::Primary).view.Zoom;
    return totalScale * (visualSize.width / originalW); // Real pixel scale
}






// Compute the Zoom value needed to make the image fill the current window.
// Accounts for the baseFit cap on small images (<200px).
// For large images: rawFit == cappedFit, returns 1.0 (no change).
// For small images: rawFit > cappedFit, returns rawFit/cappedFit (image fills window).
static float ComputeFitZoom(HWND hwnd) {
    D2D1_SIZE_F effSize = GetVisualImageSize();
    if (effSize.width <= 0 || effSize.height <= 0) return 1.0f;
    RECT rc = GetEffectiveClientRect(hwnd);
    float fW = (float)rc.right;
    float fH = (float)rc.bottom;
    float effH = fH;
    if (fW <= 0 || effH < 1.0f) return 1.0f;
    float rawFit = std::min(fW / effSize.width, effH / effSize.height);
    VisualState vs = GetVisualState();
    float cappedFit = ComputeBaseFitScaleForVisual(vs, fW, effH);
    return (cappedFit > 0.0001f) ? rawFit / cappedFit : 1.0f;
}

static void PerformZoom100(HWND hwnd, bool allowResizeWindow = true) {
    if (GetPaneContext(PaneSlot::Primary).resource) {
        VisualState vs = GetVisualState();
        float originalW = vs.VisualSize.width;
        float originalH = vs.VisualSize.height;

        if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && GetPaneContext(PaneSlot::Primary).metadata.Height > 0) {
            float rawW = (float)GetPaneContext(PaneSlot::Primary).metadata.Width;
            float rawH = (float)GetPaneContext(PaneSlot::Primary).metadata.Height;
            originalW = vs.IsRotated90 ? rawH : rawW;
            originalH = vs.IsRotated90 ? rawW : rawH;
        }
        
        if (originalW <= 0.0f || originalH <= 0.0f) return;

        VisualState targetVs = vs;
        targetVs.VisualSize = D2D1::SizeF(originalW, originalH);
            
        // Logic to resize window to wrap image at 100% if allowed
        if (allowResizeWindow && !IsZoomed(hwnd) && !g_isFullScreen) {
                 int targetW = (int)originalW; // Target TRUE pixel width
                 int targetH = (int)originalH;
                 
                 RECT bounds = GetWindowExpansionBounds(hwnd);
                 int maxW = (bounds.right - bounds.left);
                 int maxH = (bounds.bottom - bounds.top);
                 
                 // [Bug #19] Smart 3-State Toggle: If target exceeds screen, clip to screen bounds
                 // This ensures the window still expands on the axis that HAS room, rather than doing nothing.
                 if (targetW > maxW) targetW = maxW;
                 if (targetH > maxH) targetH = maxH;
                 
                 if (targetW < 400) targetW = 400; 
                 if (targetH < 300) targetH = 300;
                 
                 RECT rcWin; GetWindowRect(hwnd, &rcWin);
                 RECT targetRect = ExpandWindowRectToTargetWithinBounds(rcWin, targetW, targetH, bounds);
                 {
                     ProgrammaticResizeScope resizeScope;
                     SetWindowPos(hwnd, nullptr, targetRect.left, targetRect.top,
                                  targetRect.right - targetRect.left, targetRect.bottom - targetRect.top,
                                  SWP_NOZORDER | SWP_NOACTIVATE);
                 }
                 
                 RECT rcNew = GetEffectiveClientRect(hwnd);
                 float effWinH = std::max(1.0f, (float)rcNew.bottom);
                 
                 float targetBaseFit = ComputeBaseFitScaleForVisual(targetVs, (float)rcNew.right, effWinH);
                 if (targetBaseFit > 0) GetPaneContext(PaneSlot::Primary).view.Zoom = 1.0f / targetBaseFit;
            } else {
                RECT rc = GetEffectiveClientRect(hwnd);
                float effWinH = std::max(1.0f, (float)rc.bottom);
                
                float targetBaseFit = ComputeBaseFitScaleForVisual(targetVs, (float)rc.right, effWinH);
                if (targetBaseFit > 0) GetPaneContext(PaneSlot::Primary).view.Zoom = 1.0f / targetBaseFit;
            }

            GetPaneContext(PaneSlot::Primary).view.PanX = 0;
            GetPaneContext(PaneSlot::Primary).view.PanY = 0;
            {
                RECT rcFinal = GetEffectiveClientRect(hwnd);
                if (rcFinal.right > 0) {
                    SyncDCompState(hwnd, (float)rcFinal.right, (float)rcFinal.bottom);
                }
            }
            g_osd.Show(hwnd, AppStrings::g.OSD_Zoom100, false, false, D2D1::ColorF(0.4f, 1.0f, 0.4f));
    }
    TryUpgradeBitmapSurface(hwnd);
    RequestRepaint(PaintLayer::All);
    GetPaneContext(PaneSlot::Primary).view.IsInteracting = true;
    SetTimer(hwnd, IDT_INTERACTION, 150, nullptr);
}

// Forward Declaration
static VisualState GetVisualState();

static float ComputeFitScaleForCurrentVisual(HWND hwnd, D2D1_SIZE_F visualSize) {
    RECT rc = GetEffectiveClientRect(hwnd);
    const float winW = (float)rc.right;
    const float winH = (std::max)(1.0f, (float)rc.bottom);
    float fitScale = (std::min)(winW / visualSize.width, winH / visualSize.height);
    if (fitScale > 1.0f) fitScale = 1.0f; // never upscale small images
    return fitScale;
}

static float GetCurrentTotalScale(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return GetPaneContext(PaneSlot::Primary).view.Zoom;

    D2D1_SIZE_F visualSize = GetVisualImageSize();
    if (visualSize.width <= 0 || visualSize.height <= 0) return GetPaneContext(PaneSlot::Primary).view.Zoom;

    return ComputeFitScaleForCurrentVisual(hwnd, visualSize) * GetPaneContext(PaneSlot::Primary).view.Zoom;
}

static float ClampTotalScale(HWND hwnd, float newTotalScale) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return newTotalScale;

    D2D1_SIZE_F visualSize = GetVisualImageSize();
    if (visualSize.width <= 0 || visualSize.height <= 0) return newTotalScale;

    const float fitScale = ComputeFitScaleForCurrentVisual(hwnd, visualSize);

    float minScale = 0.1f * fitScale;
    float maxScale = std::max(50.0f * fitScale, 50.0f);

    if (newTotalScale < minScale) newTotalScale = minScale;
    if (newTotalScale > maxScale) newTotalScale = maxScale;
    return newTotalScale;
}

// [Shared] Unified Zoom Calculation
// Handles robust size retrieval, fit scale, small image protection, and magnetic snap
static float CalculateTargetZoom(HWND hwnd, float delta, bool isFineInterval = false) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return GetPaneContext(PaneSlot::Primary).view.Zoom;

    D2D1_SIZE_F visualSize = GetVisualImageSize();
    float imageWidth = visualSize.width;
    if (imageWidth <= 0) return GetPaneContext(PaneSlot::Primary).view.Zoom;

    float currentTotalScale = GetCurrentTotalScale(hwnd);


    // 5. Calculate Zoom Factor
    // Mouse: Delta is usually +/- 1.0 (after div 120). Factor WheelZoomSpeed (default 10%)
    // Keyboard: Delta is +/- 1.0. 
    // Fine Interval (Ctrl): 1%
    float step = isFineInterval ? 0.01f : (g_config.WheelZoomSpeed / 100.0f);
    
    // Support non-integer delta (e.g. precision touchpad)
    // Formula: Scale * (1 + step * delta) 
    // But legacy logic used division for zoom out: 1.0 / 1.1 = 0.90909
    // To keep exact behavior:
    float multiplier = 1.0f;
    if (delta > 0) multiplier = (1.0f + step * delta);
    else multiplier = 1.0f / (1.0f + step * abs(delta));
    
    float newTotalScale = currentTotalScale * multiplier;

    // 6. [Logic] Magnetic Snap to 100% with Zero-Flicker Hysteresis Resistance
    float snapTarget = 1.0f;
    // Calculate true 100% scale relative to current surface
    if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && imageWidth > 0) {
        VisualState vsSnap = GetVisualState();
        float origW = (float)(vsSnap.IsRotated90 ? GetPaneContext(PaneSlot::Primary).metadata.Height : GetPaneContext(PaneSlot::Primary).metadata.Width);
        if (origW > 0) snapTarget = origW / imageWidth;
    }

    // [Refinement] Disable Snap if Fine Interval is requested (allows precise 1% control)
    if (!isFineInterval) {
        const float curDist = std::abs(currentTotalScale - snapTarget);
        const float newDist = std::abs(newTotalScale - snapTarget);
        const bool isAlreadyAt100 = (curDist < 0.001f);
        if (!isAlreadyAt100) {
            const bool crossedTarget = (currentTotalScale < snapTarget && newTotalScale > snapTarget) ||
                                       (currentTotalScale > snapTarget && newTotalScale < snapTarget);
            const bool approachingWell = (newDist < curDist) && (newDist < 0.025f * snapTarget);
            if (crossedTarget || approachingWell) {
                newTotalScale = snapTarget;
            }
        }
    }
    
    return ClampTotalScale(hwnd, newTotalScale);
}

static void ShowZoomOsd(HWND hwnd, float newTotalScale) {
    D2D1_SIZE_F visualSize = GetVisualImageSize();
    float osdScale = newTotalScale;
    if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && GetPaneContext(PaneSlot::Primary).metadata.Height > 0) {
        VisualState vs = GetVisualState();
        float originalDim = (float)(vs.IsRotated90 ? GetPaneContext(PaneSlot::Primary).metadata.Height : GetPaneContext(PaneSlot::Primary).metadata.Width);
        if (originalDim > 0) {
            osdScale = newTotalScale * (visualSize.width / originalDim);
        }
    }

    int percent = (int)(std::round(osdScale * 100.0f));
    bool is100 = (abs(osdScale - 1.0f) < 0.001f);

    wchar_t zoomBuf[32];
    swprintf_s(zoomBuf, L"%s%d%%", AppStrings::g.OSD_ZoomPrefix, percent);
    D2D1_COLOR_F color = is100 ? D2D1::ColorF(0.4f, 1.0f, 0.4f)
                               : D2D1::ColorF(D2D1::ColorF::White);
    g_osd.Show(hwnd, zoomBuf, false, false, color);
}

static void PerformZoomFit(HWND hwnd, float maxScreenPct = 1.0f, bool allowResizeWindow = true) {
    if (GetPaneContext(PaneSlot::Primary).resource) {
        if (!allowResizeWindow) {
            GetPaneContext(PaneSlot::Primary).view.Zoom = ComputeFitZoom(hwnd);
            GetPaneContext(PaneSlot::Primary).view.PanX = 0;
            GetPaneContext(PaneSlot::Primary).view.PanY = 0;
            g_osd.Show(hwnd, AppStrings::g.OSD_ZoomFitWindow, false, false, D2D1::ColorF(D2D1::ColorF::White));
            RequestRepaint(PaintLayer::All);
            GetPaneContext(PaneSlot::Primary).view.IsInteracting = true;
            SetTimer(hwnd, IDT_INTERACTION, 150, nullptr);
            return;
        }

        // [Requirement] If maximized or fullscreen, just reset zoom/pan without resizing window
        if (IsZoomed(hwnd) || g_isFullScreen) {
            GetPaneContext(PaneSlot::Primary).view.Zoom = ComputeFitZoom(hwnd);
            GetPaneContext(PaneSlot::Primary).view.PanX = 0;
            GetPaneContext(PaneSlot::Primary).view.PanY = 0;
            g_osd.Show(hwnd, AppStrings::g.OSD_ZoomFit, false, false, D2D1::ColorF(D2D1::ColorF::White));
            TryUpgradeBitmapSurface(hwnd);
            RequestRepaint(PaintLayer::All);
            return;
        }

        // [Existing Logic 0]
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);
        int fullScreenW = mi.rcWork.right - mi.rcWork.left;
        int fullScreenH = mi.rcWork.bottom - mi.rcWork.top;
        
        int screenW = (int)(fullScreenW * maxScreenPct);
        int screenH = (int)(fullScreenH * maxScreenPct);
        
        RECT rcWin, rcClient;
        GetWindowRect(hwnd, &rcWin);
        GetClientRect(hwnd, &rcClient);
        int borderW = (rcWin.right - rcWin.left) - (rcClient.right - rcClient.left);
        int borderH = (rcWin.bottom - rcWin.top) - (rcClient.bottom - rcClient.top);
        
        int maxClientW = screenW - borderW;
        int maxClientH = screenH - borderH;
        
        // [Inlined] Rotation/Effective Size
        // [Fix] Use Robust Visual Size
        D2D1_SIZE_F effSize = GetVisualImageSize();
        float imgPixW = effSize.width;
        float imgPixH = effSize.height;
        
        if (imgPixW > 0 && imgPixH > 0) {
             float ratioW = (float)maxClientW / imgPixW;
             float ratioH = (float)maxClientH / imgPixH;
             float scale = std::min(ratioW, ratioH);
             
             int targetClientW = (int)(imgPixW * scale);
             int targetClientH = (int)(imgPixH * scale);
             
             int targetWinW = targetClientW + borderW;
             int targetWinH = targetClientH + borderH;
             
             int x = mi.rcWork.left + (fullScreenW - targetWinW) / 2;
             int y = mi.rcWork.top + (fullScreenH - targetWinH) / 2;
             
             {
                 ProgrammaticResizeScope resizeScope;
                 SetWindowPos(hwnd, nullptr, x, y, targetWinW, targetWinH, SWP_NOZORDER | SWP_NOACTIVATE);
             }
        }
        
        GetPaneContext(PaneSlot::Primary).view.Zoom = ComputeFitZoom(hwnd); 
        {
            RECT rcFinal = GetEffectiveClientRect(hwnd);
            if (rcFinal.right > 0) {
                SyncDCompState(hwnd, (float)rcFinal.right, (float)rcFinal.bottom);
            }
        }
        g_osd.Show(hwnd, AppStrings::g.OSD_ZoomFit, false, false, D2D1::ColorF(D2D1::ColorF::White));
        RequestRepaint(PaintLayer::All);
        GetPaneContext(PaneSlot::Primary).view.IsInteracting = true;
        SetTimer(hwnd, IDT_INTERACTION, 150, nullptr);
    }
}














#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFE
#endif
#ifndef DWMWA_COLOR_DEFAULT
#define DWMWA_COLOR_DEFAULT 0xFFFFFFFF
#endif

// --- Persistence ---
struct DwmFrameAttributeCache {
    HWND hwnd = nullptr;
    DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DEFAULT;
    COLORREF captionColor = 0;
    COLORREF borderColor = 0;
    bool valid = false;
};
struct Win10WindowBorderState {
    HWND hwnd = nullptr;
    uint32_t colorRef = DWMWA_COLOR_DEFAULT;
    bool isActive = false;
    bool visible = false;
    bool valid = false;
};
static DwmFrameAttributeCache s_dwmFrameCache;
static Win10WindowBorderState s_win10BorderState;

static void ResetWindowDwmFrameCache(HWND hwnd) {
    if (s_dwmFrameCache.hwnd == hwnd) {
        s_dwmFrameCache = {};
    }
    if (s_win10BorderState.hwnd == hwnd) {
        s_win10BorderState = {};
    }
}

uint32_t GetWin10WindowBorderState(HWND hwnd, bool* outVisible, bool* outActive) noexcept {
    if (hwnd && s_win10BorderState.valid && s_win10BorderState.hwnd == hwnd) {
        if (outVisible) *outVisible = s_win10BorderState.visible;
        if (outActive) *outActive = s_win10BorderState.isActive;
        return s_win10BorderState.colorRef;
    }

    const bool isActive = hwnd && (GetForegroundWindow() == hwnd || GetActiveWindow() == hwnd);
    const bool suppress = !hwnd || g_isFullScreen || (IsZoomed(hwnd) != 0);
    const uint32_t colorRef = QuickView::UI::Theme::ResolveEffectiveWindowBorderColor(g_isFullScreen);
    const bool visible = !suppress && (colorRef != DWMWA_COLOR_NONE);
    if (outVisible) *outVisible = visible;
    if (outActive) *outActive = isActive;
    return colorRef;
}

void SyncWindowDwmFrameAttributes(HWND hwnd, int activeOverride = -1) {
    if (!hwnd) return;

    // Suppress rounded corners in fullscreen and maximized states; fullscreen must
    // also explicitly disable the Win11 DWM border so WM_SIZE(SIZE_RESTORED) or
    // theme refreshes cannot restore a 1px border around the screen edge.
    const bool suppressCorners = g_isFullScreen || (IsZoomed(hwnd) != 0);
    const bool isActiveWindow = (activeOverride >= 0)
        ? (activeOverride != 0)
        : (GetForegroundWindow() == hwnd || GetActiveWindow() == hwnd);
    const COLORREF targetBorder = static_cast<COLORREF>(QuickView::UI::Theme::ResolveEffectiveWindowBorderColor(g_isFullScreen));

    if (!SystemInfo::IsWindows11OrGreater()) {
        // Windows 10 does not support DWMWA_BORDER_COLOR; maintain cached state for D2D 1px border rendering.
        const bool targetVisible = !suppressCorners && (targetBorder != DWMWA_COLOR_NONE);
        const bool stateChanged = !s_win10BorderState.valid ||
            s_win10BorderState.hwnd != hwnd ||
            s_win10BorderState.colorRef != static_cast<uint32_t>(targetBorder) ||
            s_win10BorderState.isActive != isActiveWindow ||
            s_win10BorderState.visible != targetVisible;

        s_win10BorderState.hwnd = hwnd;
        s_win10BorderState.colorRef = static_cast<uint32_t>(targetBorder);
        s_win10BorderState.isActive = isActiveWindow;
        s_win10BorderState.visible = targetVisible;
        s_win10BorderState.valid = true;

        if (stateChanged && g_uiRenderer) {
            RequestRepaint(PaintLayer::Static);
        }
        return;
    }

    const DWM_WINDOW_CORNER_PREFERENCE targetCorner =
        !suppressCorners ? DWMWCP_ROUND : DWMWCP_DONOTROUND;

    // Keep caption color disabled so Windows 11 never bleeds a default caption
    // tint into transparent DComp surfaces.
    COLORREF targetCaption = DWMWA_COLOR_NONE;

    const bool cacheHit = s_dwmFrameCache.valid && s_dwmFrameCache.hwnd == hwnd;
    if (!cacheHit || s_dwmFrameCache.corner != targetCorner) {
        DWM_WINDOW_CORNER_PREFERENCE pref = targetCorner;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
    }
    if (!cacheHit || s_dwmFrameCache.captionColor != targetCaption) {
        DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &targetCaption, sizeof(targetCaption));
    }
    if (!cacheHit || s_dwmFrameCache.borderColor != targetBorder) {
        DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &targetBorder, sizeof(targetBorder));
    }

    s_dwmFrameCache.hwnd = hwnd;
    s_dwmFrameCache.corner = targetCorner;
    s_dwmFrameCache.captionColor = targetCaption;
    s_dwmFrameCache.borderColor = targetBorder;
    s_dwmFrameCache.valid = true;
}

#ifndef DWMWA_TRANSITIONS_FORCEDISABLED
#define DWMWA_TRANSITIONS_FORCEDISABLED 3
#endif

void SyncWindowDwmTransitions(HWND hwnd) {
    if (!hwnd) return;

    struct DwmTransitionCache {
        HWND hwnd = nullptr;
        bool disabled = false;
        bool valid = false;
    };
    static DwmTransitionCache s_dwmTransitionCache;

    // Suppress DWM open/show transitions on initial boot.
    const bool disableTransitions = g_startupDwmTransitionSuppressed;
    const bool cacheHit = s_dwmTransitionCache.valid && s_dwmTransitionCache.hwnd == hwnd;
    if (!cacheHit || s_dwmTransitionCache.disabled != disableTransitions) {
        BOOL disable = disableTransitions ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
        s_dwmTransitionCache.hwnd = hwnd;
        s_dwmTransitionCache.disabled = disableTransitions;
        s_dwmTransitionCache.valid = true;
    }
}

bool IsLightThemeActive() {
    return QuickView::UI::Theme::ResolveEffectiveLightTheme();
}

void ApplyWindowTheme(HWND hwnd) {
    if (!hwnd) return;
    QuickView::UI::Theme::SetTheme(g_config.LightTheme);

    const bool useLightTheme = IsLightThemeActive();
    const BOOL useDarkFrame = useLightTheme ? FALSE : TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDarkFrame, sizeof(useDarkFrame));

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#define DWMSBT_DISABLE 1
#define DWMSBT_MAINWINDOW 2
#define DWMSBT_TRANSIENTWINDOW 3
#define DWMSBT_TABBEDWINDOW 4
#endif

    {
        int backdropType = DWMSBT_DISABLE;
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdropType, sizeof(backdropType));
    }

    SyncWindowDwmFrameAttributes(hwnd);
    SyncWindowDwmTransitions(hwnd);

    if (const auto setPreferredAppMode = LoadSetPreferredAppMode()) {
        setPreferredAppMode(useLightTheme ? PreferredAppMode::ForceLight : PreferredAppMode::ForceDark);
    }
    if (const auto flushMenuThemes = LoadFlushMenuThemes()) {
        flushMenuThemes();
    }

    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void SetFullscreenMode(HWND hwnd, bool enter, bool restoreMaximized = false) {
    if (!hwnd) return;
    DWORD dwStyle = static_cast<DWORD>(GetWindowLong(hwnd, GWL_STYLE));

    if (!enter) {
        if (!g_isFullScreen) return;
        // Set flag BEFORE SetWindowPos/SetWindowPlacement so WM_SIZE sees the updated state.
        g_isFullScreen = false;

        SetWindowLong(hwnd, GWL_STYLE, dwStyle | WS_OVERLAPPEDWINDOW);
        bool needsFrameFlush = true;
        if (g_savedWindowPlacement.length == sizeof(WINDOWPLACEMENT)) {
            if (g_savedWindowPlacement.showCmd == SW_HIDE ||
                g_savedWindowPlacement.showCmd == SW_SHOWMINIMIZED ||
                (g_config.MaximizeIsFullscreen && g_savedWindowPlacement.showCmd == SW_SHOWMAXIMIZED)) {
                g_savedWindowPlacement.showCmd = SW_SHOWNORMAL; // MaximizeIsFullscreen: back to window mode
            }
            SetWindowPlacement(hwnd, &g_savedWindowPlacement);
            // SW_SHOWMAXIMIZED transitions style/bounds and emits WM_NCCALCSIZE/WM_SIZE directly.
            needsFrameFlush = (g_savedWindowPlacement.showCmd != SW_SHOWMAXIMIZED);
        }
        if (needsFrameFlush) {
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
        SyncWindowDwmFrameAttributes(hwnd);
        return;
    }

    RECT targetRect{};
    {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfo(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            targetRect = mi.rcMonitor;
        }
    }

    if (IsRectEmpty(&targetRect)) return;

    if (!g_isFullScreen) {
        g_savedWindowPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(hwnd, &g_savedWindowPlacement);
        // When entering fullscreen synchronously on a hidden startup window,
        // GetWindowPlacement returns SW_HIDE; normalize it so exiting fullscreen
        // later restores a visible window instead of hiding it.
        if (!IsWindowVisible(hwnd) ||
            g_savedWindowPlacement.showCmd == SW_HIDE ||
            g_savedWindowPlacement.showCmd == SW_SHOWMINIMIZED) {
            const bool shouldRestoreMaximized = restoreMaximized ||
                (g_initialCmdShow == SW_MAXIMIZE || g_initialCmdShow == SW_SHOWMAXIMIZED);
            g_savedWindowPlacement.showCmd = shouldRestoreMaximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        }
    }

    // Set flag BEFORE SetWindowPos so WM_SIZE sees the updated state.
    g_isFullScreen = true;

    // Strip WS_MAXIMIZE and WS_MINIMIZE so IsZoomed/IsIconic never linger in fullscreen.
    SetWindowLong(hwnd, GWL_STYLE, dwStyle & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE | WS_MINIMIZE));
    SetWindowPos(hwnd, HWND_TOP,
                 targetRect.left, targetRect.top,
                 targetRect.right - targetRect.left,
                 targetRect.bottom - targetRect.top,
                 SWP_NOOWNERZORDER | SWP_FRAMECHANGED);

    // Apply AFTER SetWindowPos to guarantee DWM attributes persist.
    SyncWindowDwmFrameAttributes(hwnd);
}






namespace {
struct IniSectionBuilder {
    std::wstring buf;

    IniSectionBuilder() {
        buf.reserve(4096);
    }

    void Clear() noexcept {
        buf.clear();
    }

    void AddString(std::wstring_view key, std::wstring_view val) {
        buf.append(key);
        buf.push_back(L'=');
        buf.append(val);
        buf.push_back(L'\0');
    }

    void AddInt(std::wstring_view key, int value) {
        wchar_t num[32];
        _itow_s(value, num, 10);
        AddString(key, num);
    }

    void AddBool(std::wstring_view key, bool value) {
        AddString(key, value ? L"1" : L"0");
    }

    void AddFloat(std::wstring_view key, float value) {
        if (std::isnan(value) || std::isinf(value)) {
            value = 0.0f;
        }
        wchar_t num[64];
        static _locale_t c_locale = _create_locale(LC_ALL, "C");
        _swprintf_s_l(num, 64, L"%.6f", c_locale, value);
        size_t len = wcslen(num);
        while (len > 0 && num[len - 1] == L'0') {
            num[--len] = L'\0';
        }
        if (len > 0 && num[len - 1] == L'.') {
            num[--len] = L'\0';
        }
        AddString(key, std::wstring_view(num, len));
    }

    void Flush(const wchar_t* section, const wchar_t* iniPath) {
        buf.push_back(L'\0');
        if (buf.size() == 1) {
            buf.push_back(L'\0');
        }
        WritePrivateProfileSectionW(section, buf.data(), iniPath);
        buf.clear();
    }
};

SRWLOCK s_iniPersistenceLock = SRWLOCK_INIT;
SRWLOCK s_configSnapshotLock = SRWLOCK_INIT;
AppConfig s_pendingConfigSnapshot;
uint64_t s_configSaveRequestedGen = 0;
uint64_t s_configSaveCompletedGen = 0;
bool s_configSaveWorkerRunning = false;
std::atomic<int> s_activeConfigWorkers{0};
std::mutex s_configExitMtx;
std::condition_variable s_configExitCv;

std::wstring ResolveSaveIniPath() {
    // Portable when an INI already sits next to the exe; otherwise %AppData%.
    std::wstring current = GetConfigPath();
    if (!current.empty()) return current;
    std::wstring appDataIni = ResolveAppDataIniPath(SystemInfo::IsPackagedApp());
    return appDataIni.empty() ? L"QuickViewLite.ini" : appDataIni;
}

const wchar_t* ScalingModeToString(ScalingMode m) {
    switch (m) {
    case ScalingMode::Linear: return L"Linear";
    case ScalingMode::Nearest: return L"Nearest";
    case ScalingMode::HighQualityCubic: return L"Cubic";
    default: return L"Auto";
    }
}

ScalingMode ScalingModeFromString(const wchar_t* s) {
    if (_wcsicmp(s, L"Linear") == 0 || _wcsicmp(s, L"Bilinear") == 0) return ScalingMode::Linear;
    if (_wcsicmp(s, L"Nearest") == 0 || _wcsicmp(s, L"NearestNeighbor") == 0 || _wcsicmp(s, L"Pixel") == 0) return ScalingMode::Nearest;
    if (_wcsicmp(s, L"Cubic") == 0 || _wcsicmp(s, L"HighQualityCubic") == 0) return ScalingMode::HighQualityCubic;
    return ScalingMode::Auto;
}

void FlushConfigSnapshotToDiskLocked(const AppConfig& cfg) {
    const std::wstring iniPath = ResolveSaveIniPath();
    const wchar_t* pIni = iniPath.c_str();
    IniSectionBuilder sec;

    // [View] (preserve LastWindow* geometry keys written during WM_CLOSE)
    static constexpr const wchar_t* kLastWindowKeys[] = {
        L"LastWindowWasFullscreen",
        L"LastWindowWasMaximized",
        L"LastWindowW",
        L"LastWindowH",
        L"LastWindowX",
        L"LastWindowY"
    };
    wchar_t lastWinVals[6][32] = {};
    for (size_t i = 0; i < 6; ++i) {
        GetPrivateProfileStringW(L"View", kLastWindowKeys[i], L"", lastWinVals[i], 32, pIni);
    }

    sec.AddString(L"Theme", cfg.LightTheme ? L"Light" : L"Dark");
    sec.AddString(L"Scaling", ScalingModeToString(cfg.Scaling));
    sec.AddBool(L"ShowInfoBar", cfg.ShowInfoBar);
    sec.AddFloat(L"InfoBarFontSize", cfg.InfoBarFontSize);
    sec.AddBool(L"InfoBarDocked", cfg.InfoBarDocked);
    sec.AddString(L"InfoBarAlign", cfg.InfoBarAlign == 0 ? L"Left" : cfg.InfoBarAlign == 2 ? L"Right" : L"Center");
    sec.AddBool(L"ShowPlaybackControls", cfg.ShowPlaybackControls);
    sec.AddBool(L"ResizeWindowOnBrowseZoom", cfg.ResizeWindowOnBrowseZoom);
    sec.AddBool(L"IncludeWebm", cfg.IncludeWebm);
    sec.AddBool(L"IncludeMp4", cfg.IncludeMp4);
    sec.AddBool(L"SingleWindow", cfg.SingleWindow);
    sec.AddBool(L"MaximizeIsFullscreen", cfg.MaximizeIsFullscreen);
    sec.AddBool(L"DeleteWithoutConfirm", cfg.DeleteWithoutConfirm);
    sec.AddFloat(L"WindowMinSize", cfg.WindowMinSize);
    sec.AddFloat(L"WindowMaxSizePercent", cfg.WindowMaxSizePercent);
    sec.AddFloat(L"WheelZoomSpeed", cfg.WheelZoomSpeed);
    for (size_t i = 0; i < 6; ++i) {
        if (lastWinVals[i][0] != L'\0') {
            sec.AddString(kLastWindowKeys[i], lastWinVals[i]);
        }
    }
    sec.Flush(L"View", pIni);

    // [Registry]
    sec.AddString(L"RegPath", cfg.LastRegisteredPath);
    sec.AddString(L"FileAssocExts", cfg.FileAssocExts);
    sec.Flush(L"Registry", pIni);
}

void FlushLatestPendingConfigLocked() {
    for (;;) {
        AppConfig cfgCopy;
        uint64_t targetGen = 0;

        AcquireSRWLockExclusive(&s_configSnapshotLock);
        if (s_configSaveRequestedGen <= s_configSaveCompletedGen) {
            ReleaseSRWLockExclusive(&s_configSnapshotLock);
            return;
        }
        targetGen = s_configSaveRequestedGen;
        cfgCopy = s_pendingConfigSnapshot;
        ReleaseSRWLockExclusive(&s_configSnapshotLock);

        FlushConfigSnapshotToDiskLocked(cfgCopy);

        AcquireSRWLockExclusive(&s_configSnapshotLock);
        if (s_configSaveCompletedGen < targetGen) {
            s_configSaveCompletedGen = targetGen;
        }
        ReleaseSRWLockExclusive(&s_configSnapshotLock);
    }
}

void DrainPendingConfigSaves() {
    struct WorkerGuard {
        ~WorkerGuard() {
            if (s_activeConfigWorkers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(s_configExitMtx);
                s_configExitCv.notify_all();
            }
        }
    } workerGuard;

    for (;;) {
        AcquireSRWLockExclusive(&s_iniPersistenceLock);
        FlushLatestPendingConfigLocked();

        AcquireSRWLockExclusive(&s_configSnapshotLock);
        const bool caughtUp = (s_configSaveRequestedGen <= s_configSaveCompletedGen);
        if (caughtUp) {
            s_configSaveWorkerRunning = false;
        }
        ReleaseSRWLockExclusive(&s_configSnapshotLock);
        ReleaseSRWLockExclusive(&s_iniPersistenceLock);

        if (caughtUp) return;
    }
}
} // namespace

// Saves happen on the thread pool so the UI thread never blocks on disk I/O.
void SaveConfig() {
    bool shouldSpawnWorker = false;
    AcquireSRWLockExclusive(&s_configSnapshotLock);
    s_pendingConfigSnapshot = g_config;
    ++s_configSaveRequestedGen;
    if (!s_configSaveWorkerRunning) {
        s_configSaveWorkerRunning = true;
        s_activeConfigWorkers.fetch_add(1, std::memory_order_acq_rel);
        shouldSpawnWorker = true;
    }
    ReleaseSRWLockExclusive(&s_configSnapshotLock);

    if (shouldSpawnWorker) {
        QuickView::PostThreadPool([]() {
            DrainPendingConfigSaves();
        });
    }
}

void SaveConfigSync() {
    AcquireSRWLockExclusive(&s_configSnapshotLock);
    s_pendingConfigSnapshot = g_config;
    ++s_configSaveRequestedGen;
    ReleaseSRWLockExclusive(&s_configSnapshotLock);

    AcquireSRWLockExclusive(&s_iniPersistenceLock);
    FlushLatestPendingConfigLocked();
    ReleaseSRWLockExclusive(&s_iniPersistenceLock);
}

static void WaitForPendingConfigSaves() {
    SaveConfigSync();
    std::unique_lock<std::mutex> lk(s_configExitMtx);
    s_configExitCv.wait(lk, []() {
        return s_activeConfigWorkers.load(std::memory_order_acquire) == 0;
    });
}

namespace {
    static float ReadIniFloat(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, const wchar_t* defStr) {
        wchar_t buf[64]{};
        GetPrivateProfileStringW(sec, key, defStr, buf, 64, ini);
        static _locale_t c_locale = _create_locale(LC_ALL, "C");
        return static_cast<float>(_wcstof_l(buf, nullptr, c_locale));
    }
    static std::wstring ReadIniString(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, const wchar_t* defVal, DWORD maxChars = 512) {
        std::wstring buf(maxChars, L'\0');
        const DWORD len = GetPrivateProfileStringW(sec, key, defVal, buf.data(), maxChars, ini);
        buf.resize(len);
        return buf;
    }
} // namespace

void LoadConfig() {
    std::wstring iniPathW = GetConfigPath();
    const wchar_t* ini = iniPathW.c_str();

    if (!iniPathW.empty() && GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES) {
        const std::wstring theme = ReadIniString(ini, L"View", L"Theme", L"Dark", 32);
        g_config.LightTheme = (_wcsicmp(theme.c_str(), L"Light") == 0 || _wcsicmp(theme.c_str(), L"Lite") == 0);
        const std::wstring scaling = ReadIniString(ini, L"View", L"Scaling", L"Auto", 32);
        g_config.Scaling = ScalingModeFromString(scaling.c_str());
        g_config.ShowInfoBar = GetPrivateProfileIntW(L"View", L"ShowInfoBar", 1, ini) != 0;
        g_config.InfoBarDocked = GetPrivateProfileIntW(L"View", L"InfoBarDocked", 0, ini) != 0;
        {
            const std::wstring align = ReadIniString(ini, L"View", L"InfoBarAlign", L"Center", 16);
            g_config.InfoBarAlign = _wcsicmp(align.c_str(), L"Left") == 0 ? 0 : _wcsicmp(align.c_str(), L"Right") == 0 ? 2 : 1;
        }
        g_config.ShowPlaybackControls = GetPrivateProfileIntW(L"View", L"ShowPlaybackControls", 1, ini) != 0;
        g_config.ResizeWindowOnBrowseZoom = GetPrivateProfileIntW(L"View", L"ResizeWindowOnBrowseZoom",
            GetPrivateProfileIntW(L"View", L"ResizeWindowOnFileChange", 0, ini), ini) != 0; // old key name as fallback
        g_config.IncludeWebm = GetPrivateProfileIntW(L"View", L"IncludeWebm", 0, ini) != 0;
        g_config.IncludeMp4 = GetPrivateProfileIntW(L"View", L"IncludeMp4", 0, ini) != 0;
        g_config.SingleWindow = GetPrivateProfileIntW(L"View", L"SingleWindow", 0, ini) != 0;
        g_config.MaximizeIsFullscreen = GetPrivateProfileIntW(L"View", L"MaximizeIsFullscreen", 0, ini) != 0;
        g_config.InfoBarFontSize = std::clamp(ReadIniFloat(ini, L"View", L"InfoBarFontSize", L"12"), 6.0f, 48.0f);
        g_config.DeleteWithoutConfirm = GetPrivateProfileIntW(L"View", L"DeleteWithoutConfirm", 0, ini) != 0;
        g_config.WindowMinSize = std::clamp(ReadIniFloat(ini, L"View", L"WindowMinSize", L"0"), 0.0f, 4000.0f);
        g_config.WindowMaxSizePercent = std::clamp(ReadIniFloat(ini, L"View", L"WindowMaxSizePercent", L"80"), 20.0f, 100.0f);
        g_config.WheelZoomSpeed = std::clamp(ReadIniFloat(ini, L"View", L"WheelZoomSpeed", L"10"), 1.0f, 100.0f);
        g_config.LastRegisteredPath = ReadIniString(ini, L"Registry", L"RegPath", L"", MAX_PATH * 2);
        g_config.FileAssocExts = ReadIniString(ini, L"Registry", L"FileAssocExts", L"", 2048);
    }
    QuickView::UI::Theme::SetTheme(g_config.LightTheme);
    QuickView::g_browseOptions = { g_config.IncludeWebm, g_config.IncludeMp4 };
}

// Single truth for visual state: EXIF orientation only (no user edits in Lite).
VisualState GetVisualState() {
    VisualState vs = {};
    const auto& primaryPane = GetPaneContext(PaneSlot::Primary);

    // Map EXIF 1-8 to rotation (CW) and physical flip (applied before rotation).
    int rot = 0;
    bool flipX = false;
    switch (GetEffectiveExifOrientation(primaryPane.view.ExifOrientation)) {
        case 2: rot = 0;   flipX = true;  break; // Flip Horizontal
        case 3: rot = 180; flipX = false; break; // Rotate 180
        case 4: rot = 180; flipX = true;  break; // Flip Vertical
        case 5: rot = 270; flipX = true;  break; // Transpose
        case 6: rot = 90;  flipX = false; break; // Rotate 90 CW
        case 7: rot = 90;  flipX = true;  break; // Transverse
        case 8: rot = 270; flipX = false; break; // Rotate 270 CW
        default: break;
    }

    vs.TotalRotation = (float)rot;
    vs.IsRotated90 = (rot == 90 || rot == 270);
    vs.FlipX = flipX ? -1.0f : 1.0f;
    vs.FlipY = 1.0f;

    vs.PhysicalSize = GetUncroppedLogicalImageSize();
    vs.VisualSize = vs.IsRotated90 ? D2D1::SizeF(vs.PhysicalSize.height, vs.PhysicalSize.width) : vs.PhysicalSize;
    return vs;
}

static void ClampPanePanBounds(ViewState& view, float scaledW, float scaledH, float vpW, float vpH) {
    if (vpW <= 0.0f || vpH <= 0.0f) return;

    const float maxPanX = (std::max)(0.0f, (scaledW - vpW) * 0.5f);
    const float maxPanY = (std::max)(0.0f, (scaledH - vpH) * 0.5f);

    view.PanX = (maxPanX <= 0.5f) ? 0.0f : std::clamp(view.PanX, -maxPanX, maxPanX);
    view.PanY = (maxPanY <= 0.5f) ? 0.0f : std::clamp(view.PanY, -maxPanY, maxPanY);
}

static void ClampPanForViewport(const VisualState& vs, float winW, float winH, float targetZoom) {
    if (vs.VisualSize.width <= 0.0f || vs.VisualSize.height <= 0.0f) return;
    ClampPanePanBounds(GetPaneContext(PaneSlot::Primary).view, vs.VisualSize.width * targetZoom, vs.VisualSize.height * targetZoom, winW, winH);
}

// Clamp the primary pane's pan to a viewport of the given size.
void ClampPanForSlot(PaneSlot /*slot*/, float vpW, float vpH) {
    const VisualState vs = GetVisualState();
    if (vs.VisualSize.width <= 0.0f || vs.VisualSize.height <= 0.0f) return;
    const float fitScale = ComputeBaseFitScaleForVisual(vs, vpW, vpH);
    auto& pane = GetPaneContext(PaneSlot::Primary);
    const float totalZoom = fitScale * (std::max)(0.02f, pane.view.Zoom);
    ClampPanePanBounds(pane.view, vs.VisualSize.width * totalZoom, vs.VisualSize.height * totalZoom, vpW, vpH);
}

D2D1_SIZE_F GetEffectiveImageSize() {
    return GetVisualState().VisualSize;
}

// Current zoom relative to the image's original resolution (info bar / OSD).
int GetCurrentZoomPercent() {
    const auto& pane = GetPaneContext(PaneSlot::Primary);
    if (!pane.resource || pane.metadata.Width <= 0) return 100;

    const VisualState vs = GetVisualState();
    const D2D1_SIZE_F effSize = vs.VisualSize;
    if (effSize.width <= 0) return 100;

    RECT rc = GetEffectiveClientRect(g_mainHwnd);
    const float winW = (float)rc.right;
    const float winH = (float)rc.bottom;
    if (winW <= 0 || winH <= 0) return 100;

    float totalScale = ComputeBaseFitScaleForVisual(vs, winW, winH) * pane.view.Zoom;
    const float originalDim = (float)(vs.IsRotated90 ? pane.metadata.Height : pane.metadata.Width);
    if (originalDim > 0) {
        totalScale *= (effSize.width / originalDim);
    }
    return (int)std::round(totalScale * 100.0f);
}





void AdjustWindowToImage(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return;

    if (g_isFullScreen || IsZoomed(hwnd) || IsStartupMaximizePending(hwnd)) return; // [Fix] Don't resize if in Fullscreen or Maximized mode

    // ResizeWindowOnBrowseZoom=0: the window is sized for the first image only
    // (it may be adjusted twice while that image loads); after that only the user sizes it.
    {
        static std::wstring s_sizedFor;
        static bool s_sizeLocked = false;
        if (!g_config.ResizeWindowOnBrowseZoom) {
            const std::wstring& current = GetPaneContext(PaneSlot::Primary).path;
            if (s_sizeLocked || g_windowSizeRestored) return; // reopened at the user's last size
            if (!s_sizedFor.empty() && _wcsicmp(current.c_str(), s_sizedFor.c_str()) != 0) {
                s_sizeLocked = true;
                return;
            }
            s_sizedFor = current;
        } else {
            s_sizedFor.clear();
            s_sizeLocked = false;
        }
    }

    // [Fix] Use Centralized First-Principles Dimension Logic
    D2D1_SIZE_F effSize = GetEffectiveImageSize();
    float imgWidth = effSize.width;
    float imgHeight = effSize.height;

    // [Phase 1 Fix] Prefer metadata dimensions to prevent small-to-large jump.
    // Guard against EXIF pre-rotation path where metadata orientation can lag one step behind
    // the already-rendered visual surface orientation.
    if (GetPaneContext(PaneSlot::Primary).metadata.Width > 0 && GetPaneContext(PaneSlot::Primary).metadata.Height > 0) {
        float metaW = (float)GetPaneContext(PaneSlot::Primary).metadata.Width;
        float metaH = (float)GetPaneContext(PaneSlot::Primary).metadata.Height;

        // First apply current logical rotation state (legacy behavior).
        VisualState vsMeta = GetVisualState();
        if (vsMeta.IsRotated90) {
            std::swap(metaW, metaH);
        }

        // Then reconcile with current visual aspect ratio from surface metrics.
        // If swapped metadata matches visual AR better, use swapped orientation.
        if (imgWidth > 0.0f && imgHeight > 0.0f && metaW > 0.0f && metaH > 0.0f) {
            float visualAR = imgWidth / imgHeight;
            float metaAR = metaW / metaH;
            float swappedMetaAR = metaH / metaW;
            float directErr = std::fabs(metaAR - visualAR);
            float swappedErr = std::fabs(swappedMetaAR - visualAR);
            if (swappedErr + 0.001f < directErr) {
                std::swap(metaW, metaH);
            }
        }

        imgWidth = metaW;
        imgHeight = metaH;
    }
    
    if (imgWidth <= 0 || imgHeight <= 0) return;
    
    // [Fix] Do not auto-resize the window to absurdly small dimensions (e.g., 1x1 fake base or 4x4 skeleton)
    // if we haven't even finished loading the real image or if we're looking at a Titan Fake Base.
    if (imgWidth <= 16 && imgHeight <= 16) return;
    
    // VisualState vs = GetVisualState(); // Refresh VS (Rotation state)
    
    // [First Principles] Map 1 Image Pixel into 1 Window Logical Unit directly.
    // DComp will handle the scaling to physical pixels.
    int windowW = static_cast<int>(imgWidth);
    int windowH = static_cast<int>(imgHeight);
    
    const RECT bounds = GetWindowExpansionBounds(hwnd);
    float maxSizePercent = g_config.WindowMaxSizePercent / 100.0f;
    const int maxWinW = (int)((bounds.right - bounds.left) * maxSizePercent);
    const int dockH = GetDockedInfoBarHeight();
    const int maxWinH = (std::max)(1, (int)((bounds.bottom - bounds.top) * maxSizePercent) - dockH);
    
    // Scale down if Window is too big for screen
    if (windowW > maxWinW || windowH > maxWinH) {
        float ratio = std::min((float)maxWinW / windowW, (float)maxWinH / windowH);
        windowW = (int)(windowW * ratio);
        windowH = (int)(windowH * ratio);
    }
    
    // Minimum size for UI controls. Clamp each axis independently instead of scaling up by aspect ratio
    // so thin strip images keep natural window proportions and display at 100% scale.
    int minW = (int)std::lround(GetMinWindowWidth());
    int minH = (int)std::lround(GetMinWindowHeight());
    if (windowW < minW) windowW = minW;
    if (windowH < minH) windowH = minH;
    windowH += dockH; // the docked bar sits below the image

    
    // [Revert] Empirical Border Calculation removed as per request
    // Window Size = Content Size (let OS handle borders)
    
    // Center logic
    RECT rcWindow; GetWindowRect(hwnd, &rcWindow);
    RECT targetRect = ExpandWindowRectToTargetWithinBounds(rcWindow, windowW, windowH, bounds);
    int newLeft = targetRect.left;
    int newTop = targetRect.top;
    windowW = targetRect.right - targetRect.left;
    windowH = targetRect.bottom - targetRect.top;


    // [v9.7] Fix: Use SetWindowPlacement to set dimensions.
    // This handles Maximize/Snap states gracefully.
    WINDOWPLACEMENT wp{}; wp.length = sizeof(wp);
    if (GetWindowPlacement(hwnd, &wp)) {
        wp.flags = 0;
        // Preserve minimized state if the user minimized the window before async image decode finished.
        wp.showCmd = IsIconic(hwnd)
            ? SW_SHOWMINNOACTIVE
            : (IsWindowVisible(hwnd) ? SW_SHOWNORMAL : SW_HIDE);
        
        // [Fix] Convert Screen Coordinates (newLeft/newTop) to Workspace Coordinates
        // rcNormalPosition expects coordinates relative to the primary monitor's work area.
        int offsetLeft = 0;
        int offsetTop = 0;
        if ((GetWindowLongPtr(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
            MONITORINFO pmi{}; pmi.cbSize = sizeof(pmi);
            if (GetMonitorInfoW(MonitorFromWindow(nullptr, MONITOR_DEFAULTTOPRIMARY), &pmi)) {
                offsetLeft = pmi.rcWork.left - pmi.rcMonitor.left;
                offsetTop = pmi.rcWork.top - pmi.rcMonitor.top;
            }
        }
        
        wp.rcNormalPosition.left = newLeft - offsetLeft;
        wp.rcNormalPosition.top = newTop - offsetTop;
        wp.rcNormalPosition.right = wp.rcNormalPosition.left + windowW;
        wp.rcNormalPosition.bottom = wp.rcNormalPosition.top + windowH;
        
        SetWindowPlacement(hwnd, &wp);
    } else if (!IsIconic(hwnd)) {
        if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        SetWindowPos(hwnd, nullptr, newLeft, newTop, windowW, windowH, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}


// Re-upload the current image from the decode cache (e.g. after a display/DPI change).
void RefreshImageDisplay(HWND hwnd) {
    if (!g_pImageEngine || !g_renderEngine) return;

    bool needsRepaint = false;
    auto& pane = GetPaneContext(PaneSlot::Primary);
    if (!pane.path.empty()) {
        auto frame = g_pImageEngine->GetCachedImage(pane.path);
        if (frame && frame->IsValid()) {
            ComPtr<ID2D1Bitmap> bitmap;
            if (SUCCEEDED(g_renderEngine->UploadRawFrameToGPU(*frame, &bitmap))) {
                pane.resource.bitmap = bitmap;
                g_isImageDirty = false;
                if (g_pImageEngine->IsTitanModeEnabled()) {
                    g_pImageEngine->InvalidateGpuTiles();
                    g_forceTitanTileReseed.store(true, std::memory_order_release);
                }
                needsRepaint = true;
            }
        }
    }

    if (needsRepaint) {
        extern bool RenderImageToDComp(HWND hwnd, ImageResource & res, bool isFastUpgrade);
        RenderImageToDComp(hwnd, pane.resource, true);
        RequestRepaint(PaintLayer::Image | PaintLayer::Static);
    } else {
        void ReloadCurrentImage(HWND hwnd);
        ReloadCurrentImage(hwnd);
    }
}

void ReloadCurrentImage(HWND hwnd) {
    const std::wstring path = GetPaneContext(PaneSlot::Primary).path;
    if (path.empty()) return;
    GetPaneContext(PaneSlot::Primary).resource.Reset();
    LoadImageAsync(hwnd, path.c_str(), false);
}

static RECT GetWindowExpansionBounds(HWND hwnd) {
    RECT bounds = { 0, 0, 0, 0 };
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        bounds = mi.rcWork;
    }
    return bounds;
}

static RECT ExpandWindowRectToTargetWithinBounds(const RECT& currentRect, int targetW, int targetH, const RECT& bounds, const POINT* anchorScreenPt) {
    RECT result = currentRect;
    const int boundsW = bounds.right - bounds.left;
    const int boundsH = bounds.bottom - bounds.top;
    const int currentW = currentRect.right - currentRect.left;
    const int currentH = currentRect.bottom - currentRect.top;

    float anchorFracX = 0.5f;
    float anchorFracY = 0.5f;
    if (anchorScreenPt && currentW > 0 && currentH > 0) {
        anchorFracX = ((float)anchorScreenPt->x - (float)currentRect.left) / (float)currentW;
        anchorFracY = ((float)anchorScreenPt->y - (float)currentRect.top) / (float)currentH;
        anchorFracX = (std::clamp)(anchorFracX, 0.0f, 1.0f);
        anchorFracY = (std::clamp)(anchorFracY, 0.0f, 1.0f);
    }

    if (boundsW <= 0 || boundsH <= 0) {
        int leftBias = (int)std::lround((double)(targetW - currentW) * anchorFracX);
        int topBias = (int)std::lround((double)(targetH - currentH) * anchorFracY);
        result.left = currentRect.left - leftBias;
        result.top = currentRect.top - topBias;
        result.right = result.left + targetW;
        result.bottom = result.top + targetH;
        return result;
    }

    targetW = (std::min)(targetW, boundsW);
    targetH = (std::min)(targetH, boundsH);

    auto resizeAxis = [](int currentStart, int currentEnd, int targetSize, int boundStart, int boundEnd, float anchorFrac, int& outStart, int& outEnd) {
        const int currentSize = currentEnd - currentStart;
        const int boundSize = boundEnd - boundStart;
        targetSize = (std::min)(targetSize, boundSize);

        if (targetSize <= currentSize) {
            int shrink = currentSize - targetSize;
            int shrinkNeg = (int)std::lround((double)shrink * anchorFrac);
            outStart = currentStart + shrinkNeg;
            outEnd = outStart + targetSize;
        } else {
            const int grow = targetSize - currentSize;

            auto distributeGrowth = [](int desiredNeg, int desiredPos, int availNeg, int availPos, int totalGrow, int& growNeg, int& growPos) {
                growNeg = (std::min)(desiredNeg, availNeg);
                growPos = (std::min)(desiredPos, availPos);

                int remaining = totalGrow - growNeg - growPos;
                int spareNeg = availNeg - growNeg;
                int sparePos = availPos - growPos;

                if (remaining > 0) {
                    if (sparePos >= spareNeg) {
                        int addPos = (std::min)(sparePos, remaining);
                        growPos += addPos;
                        remaining -= addPos;

                        int addNeg = (std::min)(spareNeg, remaining);
                        growNeg += addNeg;
                    } else {
                        int addNeg = (std::min)(spareNeg, remaining);
                        growNeg += addNeg;
                        remaining -= addNeg;

                        int addPos = (std::min)(sparePos, remaining);
                        growPos += addPos;
                    }
                }
            };

            const int availNeg = (std::max)(0, currentStart - boundStart);
            const int availPos = (std::max)(0, boundEnd - currentEnd);
            int desiredNeg = (int)std::lround((double)grow * anchorFrac);
            desiredNeg = (std::clamp)(desiredNeg, 0, grow);
            const int desiredPos = grow - desiredNeg;

            int growNeg = 0;
            int growPos = 0;
            distributeGrowth(desiredNeg, desiredPos, availNeg, availPos, grow, growNeg, growPos);

            outStart = currentStart - growNeg;
            outEnd = currentEnd + growPos;
        }

        if (outStart < boundStart) {
            outEnd += boundStart - outStart;
            outStart = boundStart;
        }
        if (outEnd > boundEnd) {
            outStart -= outEnd - boundEnd;
            outEnd = boundEnd;
        }
    };

    int left = 0;
    int right = 0;
    int top = 0;
    int bottom = 0;
    resizeAxis((int)currentRect.left, (int)currentRect.right, targetW, (int)bounds.left, (int)bounds.right, anchorFracX, left, right);
    resizeAxis((int)currentRect.top, (int)currentRect.bottom, targetH, (int)bounds.top, (int)bounds.bottom, anchorFracY, top, bottom);
    result.left = left;
    result.right = right;
    result.top = top;
    result.bottom = bottom;

    return result;
}

static D2D1_COLOR_F ResolveCanvasColor() {
    return g_config.LightTheme ? D2D1::ColorF(0.94f, 0.94f, 0.94f) : D2D1::ColorF(0.10f, 0.10f, 0.10f);
}

// Centralized DComp synchronization: zoom/pan/centering based on visual (rotated) dimensions.
void SyncDCompState([[maybe_unused]] HWND hwnd, float winW, float winH, [[maybe_unused]] bool animate) {
    if (!g_compEngine || !g_compEngine->IsInitialized()) return;
    // Callers may pass the full client height; the image lives above the docked bar.
    if (hwnd && GetDockedInfoBarHeight() > 0) {
        winH = (std::min)(winH, (float)GetEffectiveClientRect(hwnd).bottom);
    }
    // Reject transient layout sizes (sleep-restore, DPI change) and minimized windows.
    if (winW <= 16.0f || winH <= 16.0f || (hwnd && ::IsIconic(hwnd))) return;

    g_compEngine->UpdateBackground(winW, winH, ResolveCanvasColor());

    auto& pane = GetPaneContext(PaneSlot::Primary);
    if (!pane.resource) return;
    VisualState vs = GetVisualState();
    if (vs.VisualSize.width <= 0 || vs.VisualSize.height <= 0) return;

    const float baseFit = ComputeEffectiveBaseFitScale(vs, winW, winH);
    float targetZoom = baseFit * pane.view.Zoom;

    // Maintain absolute scale during interactive resize only when client size actually changed.
    const bool sizeChangedInSession =
        (fabsf(winW - s_resizeInitialWinW) > 0.5f) ||
        (fabsf(winH - s_resizeInitialWinH) > 0.5f);
    if (g_isInSizeMove && s_maintainAbsoluteScale && sizeChangedInSession && baseFit > 0.0001f) {
        float newZoom = s_resizeInitialAbsoluteScale / baseFit;
        if (s_resizeStartedWithBorders && newZoom > 1.0f) {
            newZoom = 1.0f;
        }
        pane.view.Zoom = newZoom;
        targetZoom = baseFit * pane.view.Zoom;
    }

    ClampPanForViewport(vs, winW, winH, targetZoom);
    g_compEngine->UpdateTransformMatrix(vs, winW, winH, targetZoom, pane.view.PanX, pane.view.PanY);

    float origW = vs.VisualSize.width;
    float origH = vs.VisualSize.height;
    if (pane.metadata.Width > 0 && pane.metadata.Height > 0) {
        origW = (float)(vs.IsRotated90 ? pane.metadata.Height : pane.metadata.Width);
        origH = (float)(vs.IsRotated90 ? pane.metadata.Width : pane.metadata.Height);
    }
    g_compEngine->SetImageInterpolationMode(GetOptimalDCompInterpolationMode(targetZoom, origW, origH));
}






static bool TryReadArgValue(int argc, LPWSTR* argv, const wchar_t* name, std::wstring* out) {
    if (!out) return false;
    for (int i = 1; i + 1 < argc; ++i) {
        if (_wcsicmp(argv[i], name) == 0) {
            *out = argv[i + 1] ? argv[i + 1] : L"";
            return !out->empty();
        }
    }
    return false;
}

static bool TryReadPositiveIntArg(int argc, LPWSTR* argv, const wchar_t* name, int* outValue) {
    if (!outValue) return false;
    std::wstring value;
    if (!TryReadArgValue(argc, argv, name, &value)) return false;

    wchar_t* end = nullptr;
    long parsed = wcstol(value.c_str(), &end, 10);
    if (!end || *end != L'\0' || parsed <= 0 || parsed > std::numeric_limits<int>::max()) return false;

    *outValue = static_cast<int>(parsed);
    return true;
}



// [Fix JXL Titan] SEH-safe wrapper for FullDecodeFromMemory.
// Wrapper function to handle the default std::function constructor (avoid C2712)
static HRESULT InternalFullDecodeWrapper(const uint8_t* data, size_t size, QuickView::RawImageFrame* outFrame) {
    return CImageLoader::FullDecodeFromMemory(data, size, outFrame);
}

// Function with NO C++ objects that have destructors (C2712 constraint).
static HRESULT SafeFullDecodeFromMemory(const uint8_t* data, size_t size, QuickView::RawImageFrame* outFrame) {
    __try {
        return InternalFullDecodeWrapper(data, size, outFrame);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
               ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return E_OUTOFMEMORY;
    }
}

// [Phase 3] Generic decode worker subprocess entry point.
// Launched by HeavyLanePool::LaunchDecodeWorker for Titan Base Layer decode.
// Args: --decode-worker --input <path> --out-map <name> --target-w N --target-h N
static int RunDecodeWorker(int argc, LPWSTR* argv) {
    using namespace QuickView::ToolProcess;
    
    // [Phase 4.1] COM initialization is required for WIC operations (JXL fallback/Color)
    struct ScopedCoInit {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~ScopedCoInit() {
            if (SUCCEEDED(hr)) {
                CoUninitialize();
            }
        }
    } coInit;

    std::wstring inputPath;
    std::wstring mapName;
    int targetW = 0;
    int targetH = 0;
    
    // [Fix JXL Titan] Parse --full-decode flag for FullDecodeAndCacheLOD path
    bool fullDecode = false;
    bool noFakeBase = false;
    bool preserveFloat = false;
    float hdrHeadroom = -1.0f;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && _wcsicmp(argv[i], L"--full-decode") == 0) {
            fullDecode = true;
        } else if (argv[i] && _wcsicmp(argv[i], L"--no-fake-base") == 0) {
            noFakeBase = true;
        } else if (argv[i] && _wcsicmp(argv[i], L"--preserve-float") == 0) {
            preserveFloat = true;
        } else if (argv[i] && _wcsicmp(argv[i], L"--hdr-headroom") == 0 && i + 1 < argc && argv[i + 1]) {
            wchar_t* endPtr = nullptr;
            const float parsed = wcstof(argv[++i], &endPtr);
            if (endPtr && endPtr != argv[i]) {
                hdrHeadroom = parsed;
            }
        }
    }
    if (hdrHeadroom > 0.01f) {
        preserveFloat = true;
    }

    if (!TryReadArgValue(argc, argv, L"--input", &inputPath) ||
        !TryReadArgValue(argc, argv, L"--out-map", &mapName) ||
        !TryReadPositiveIntArg(argc, argv, L"--target-w", &targetW) ||
        !TryReadPositiveIntArg(argc, argv, L"--target-h", &targetH)) {
        return 2;
    }

    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, mapName.c_str());
    if (!hMap) return 2;

    uint8_t* view = static_cast<uint8_t*>(MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
    if (!view) {
        CloseHandle(hMap);
        return 2;
    }

    auto* header = reinterpret_cast<DecodeResultHeader*>(view);
    const uint64_t pixels64 = static_cast<uint64_t>(targetW) * static_cast<uint64_t>(targetH);
    const uint64_t minPixelCap = pixels64 * 4ull;
    const uint64_t maxPixelCap = pixels64 * 16ull;
    const auto expectedLayout = ComputeDecodeMapLayout(header->pixelCapacity, header->iccCapacity);
    if (pixels64 == 0 ||
        header->pixelCapacity < minPixelCap ||
        header->pixelCapacity > maxPixelCap ||
        expectedLayout.totalMapBytes == 0 ||
        header->magic != kDecodeWorkerMagic ||
        header->version != kDecodeWorkerVersion ||
        header->pixelOffset != expectedLayout.pixelOffset ||
        header->pixelCapacity != expectedLayout.pixelCapacity ||
        header->iccOffset != expectedLayout.iccOffset ||
        header->iccCapacity != expectedLayout.iccCapacity) {
        UnmapViewOfFile(view);
        CloseHandle(hMap);
        return 2;
    }
    header->hr = static_cast<int32_t>(E_FAIL);

    HRESULT hr = E_FAIL;
    do {
        // Minimal loader instance with WIC factory (no D2D/DComp needed)
        CImageLoader loader;
        Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&wicFactory))) && wicFactory) {
            loader.Initialize(wicFactory.Get());
        }

        QuickView::RawImageFrame rawFrame;
        std::wstring loaderName;
        CImageLoader::ImageMetadata meta;

        // [Fix JXL Titan] Full-decode mode: use static FullDecodeFromMemory (libjxl/Wuffs/TJ direct).
        // This guarantees full-resolution output for Master Cache construction.
        // FullDecodeFromMemory is a static function - no CImageLoader::Initialize() needed.
        if (fullDecode) {
            QuickView::MappedFile mmf(inputPath.c_str());
            if (mmf.IsValid()) {
                hr = SafeFullDecodeFromMemory(mmf.data(), mmf.size(), &rawFrame);
            }
            // Fallback: LoadToFrame with 0,0 (full-res, no scaling)
            if (FAILED(hr)) {
                hr = loader.LoadToFrame(inputPath.c_str(), &rawFrame, nullptr, 0, 0, &loaderName, {}, &meta);
            }
        } else {
            // [Fix] Base layer: Use LoadToFrame (returns 1:8 DC preview or 1x1 Fake Base instantly for massive JXL)
            // If --no-fake-base is specified (e.g. for LOD requests), it guarantees real decoding is not bypassed.
            // DO NOT pass a restricted QuantumArena here, as format fallbacks may need full-resolution heap memory before scaling.
            hr = loader.LoadToFrame(inputPath.c_str(), &rawFrame, nullptr, targetW, targetH, &loaderName, {}, &meta, !noFakeBase, false, hdrHeadroom, QuickView::ColorPrimaries::SRGB, nullptr, preserveFloat);
        }
        if (FAILED(hr) || !rawFrame.IsValid()) {
            // [HEIC] Signal parent if HEVC component is missing
            if (hr == WINCODEC_ERR_COMPONENTNOTFOUND) {
                header->hr = static_cast<int32_t>(WINCODEC_ERR_COMPONENTNOTFOUND);
            }
            if (SUCCEEDED(hr)) hr = E_FAIL;
            break;
        }

        const uint64_t bpp = rawFrame.GetBytesPerPixel();
        const uint64_t payloadBytes = static_cast<uint64_t>(rawFrame.stride) * static_cast<uint64_t>(rawFrame.height);
        const uint64_t packedRowBytes = static_cast<uint64_t>(rawFrame.width) * bpp;
        const uint64_t packedBytes = packedRowBytes * static_cast<uint64_t>(rawFrame.height);
        if (bpp == 0 || rawFrame.width <= 0 || rawFrame.height <= 0 || rawFrame.stride <= 0 ||
            static_cast<uint64_t>(rawFrame.stride) < packedRowBytes ||
            payloadBytes == 0 || packedBytes == 0) {
            hr = E_FAIL;
            break;
        }
        const bool usePackedCopy = (payloadBytes > header->pixelCapacity);
        const uint64_t committedPayloadBytes = usePackedCopy ? packedBytes : payloadBytes;
        const uint32_t committedStride = usePackedCopy
            ? static_cast<uint32_t>(packedRowBytes)
            : static_cast<uint32_t>(rawFrame.stride);
        if (committedPayloadBytes > header->pixelCapacity) {
            hr = E_FAIL;
            break;
        }

        void* committedPixels = VirtualAlloc(
            view + header->pixelOffset,
            static_cast<SIZE_T>(committedPayloadBytes),
            MEM_COMMIT,
            PAGE_READWRITE);
        if (!committedPixels) {
            hr = E_OUTOFMEMORY;
            break;
        }
        if (!usePackedCopy) {
            memcpy(committedPixels, rawFrame.pixels, static_cast<size_t>(committedPayloadBytes));
        } else {
            uint8_t* dstBytes = static_cast<uint8_t*>(committedPixels);
            for (int y = 0; y < rawFrame.height; ++y) {
                memcpy(dstBytes + static_cast<size_t>(y) * static_cast<size_t>(packedRowBytes),
                       rawFrame.pixels + static_cast<size_t>(y) * static_cast<size_t>(rawFrame.stride),
                       static_cast<size_t>(packedRowBytes));
            }
        }

        const uint8_t* effectiveIccPtr =
            !rawFrame.iccProfile.empty() ? rawFrame.iccProfile.data() : meta.iccProfileData.data();
        const size_t effectiveIccSize =
            !rawFrame.iccProfile.empty() ? rawFrame.iccProfile.size() : meta.iccProfileData.size();
        uint32_t writtenIccBytes = 0;
        if (effectiveIccPtr && effectiveIccSize > 0 && effectiveIccSize <= header->iccCapacity) {
            void* committedIcc = VirtualAlloc(
                view + header->iccOffset,
                effectiveIccSize,
                MEM_COMMIT,
                PAGE_READWRITE);
            if (committedIcc) {
                memcpy(committedIcc, effectiveIccPtr, effectiveIccSize);
                writtenIccBytes = static_cast<uint32_t>(effectiveIccSize);
            }
        }

        QuickView::PixelColorInfo effectiveColor = rawFrame.colorInfo;
        QuickView::MergeColorInfo(effectiveColor, meta.colorInfo);
        const QuickView::HdrStaticMetadata& effectiveHdr =
            rawFrame.hdrMetadata.isValid ? rawFrame.hdrMetadata : meta.hdrMetadata;
        const UINT origW = (meta.Width > 0) ? meta.Width
                           : (rawFrame.srcWidth > 0 ? static_cast<UINT>(rawFrame.srcWidth) : static_cast<UINT>(rawFrame.width));
        const UINT origH = (meta.Height > 0) ? meta.Height
                           : (rawFrame.srcHeight > 0 ? static_cast<UINT>(rawFrame.srcHeight) : static_cast<UINT>(rawFrame.height));
        const int effectiveOrientation =
            (rawFrame.exifOrientation >= 1 && rawFrame.exifOrientation <= 8) ? rawFrame.exifOrientation
            : ((meta.ExifOrientation >= 1 && meta.ExifOrientation <= 8) ? meta.ExifOrientation : 1);

        header->width            = static_cast<uint32_t>(rawFrame.width);
        header->height           = static_cast<uint32_t>(rawFrame.height);
        header->stride           = committedStride;
        header->originalWidth    = static_cast<uint32_t>(origW);
        header->originalHeight   = static_cast<uint32_t>(origH);
        header->exifOrientation  = static_cast<uint32_t>(effectiveOrientation);

        header->pixelFormat      = static_cast<uint8_t>(rawFrame.format);
        header->colorDataSpace   = static_cast<uint8_t>(effectiveColor.dataSpace);
        header->colorTransfer    = static_cast<uint8_t>(effectiveColor.transfer);
        header->colorPrimaries   = static_cast<uint8_t>(effectiveColor.primaries);
        header->nominalBitDepth  = effectiveColor.nominalBitDepth;
        header->hasEmbeddedIcc   = (effectiveColor.hasEmbeddedIcc || writtenIccBytes > 0) ? 1 : 0;
        header->hdrFlags         = PackHdrFlags(
            effectiveHdr.isValid, effectiveHdr.isHdr, effectiveHdr.isSceneLinear,
            effectiveHdr.hasNitsMetadata, effectiveHdr.hasGainMap, effectiveHdr.gainMapApplied);
        header->hdrTransfer      = static_cast<uint8_t>(effectiveHdr.transfer);
        header->hdrPrimaries     = static_cast<uint8_t>(effectiveHdr.primaries);
        header->maxCLLNits               = effectiveHdr.maxCLLNits;
        header->maxFALLNits              = effectiveHdr.maxFALLNits;
        header->masteringMinNits         = effectiveHdr.masteringMinNits;
        header->masteringMaxNits         = effectiveHdr.masteringMaxNits;
        header->gainMapBaseHeadroom      = effectiveHdr.gainMapBaseHeadroom;
        header->gainMapAlternateHeadroom = effectiveHdr.gainMapAlternateHeadroom;
        header->gainMapAppliedHeadroom   = effectiveHdr.gainMapAppliedHeadroom;

        header->payloadBytes     = committedPayloadBytes;
        header->iccBytes         = writtenIccBytes;
        const uint32_t outPages  = (meta.PageCount > 1) ? meta.PageCount : rawFrame.pageCount;
        header->pageCount        = (outPages > 1) ? outPages : 1u;
        header->currentPage      = (meta.PageCount > 1) ? meta.CurrentPage : rawFrame.currentPage;
        header->isIcoOverview    = (meta.IsIcoOverview || rawFrame.isIcoOverview) ? 1u : 0u;
        hr = S_OK;
    } while (false);

    header->hr = static_cast<int32_t>(hr);
    UnmapViewOfFile(view);
    CloseHandle(hMap);
    
    return SUCCEEDED(hr) ? 0 : 2;
}


static bool TryRunToolProcessFromCommandLine(int argc, LPWSTR* argv, int* outExitCode) {
    if (!outExitCode || !argv) return false;

    enum class ToolMode { None, DecodeWorker, Uninstall };
    ToolMode mode = ToolMode::None;

    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        if (_wcsicmp(argv[i], L"--decode-worker") == 0) { mode = ToolMode::DecodeWorker; break; }
        if (_wcsicmp(argv[i], L"--uninstall") == 0)     { mode = ToolMode::Uninstall; break; }
    }

    if (mode == ToolMode::None) {
        return false;
    }

    switch (mode) {
        case ToolMode::DecodeWorker: *outExitCode = RunDecodeWorker(argc, argv); break;
        case ToolMode::Uninstall:
            QuickView::UnregisterAllAssociations();
            *outExitCode = 0;
            break;
        default:                     *outExitCode = 2; break;
    }
    return true;
}

// [Phase 0] Lightweight INI read - only the SingleInstance flag.
// Called BEFORE COM/D2D/Config initialization.


// [Phase 0] Master flag - true if this process runs the pipe server.
static bool g_isMasterProcess = false;
static bool g_isExitingWithPrintJobs = false;

// [Focus Management] Track whether the app was cleanly launched from Desktop with no subsequent window switches.
static bool g_restoreDesktopOnCleanExit = false;
static bool g_hasBeenForeground = false;

static HWND GetTopLevelWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return nullptr;
    HWND hRoot = GetAncestor(hwnd, GA_ROOTOWNER);
    if (!hRoot) hRoot = GetAncestor(hwnd, GA_ROOT);
    return hRoot ? hRoot : hwnd;
}

static bool IsDesktopWindowHWND(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    HWND hShell = GetShellWindow();
    if (hwnd == hShell) return true;

    HWND hRoot = GetTopLevelWindow(hwnd);
    if (hRoot == hShell) return true;

    HWND checkWindows[] = { hwnd, hRoot };
    for (HWND h : checkWindows) {
        if (!h || !IsWindow(h)) continue;
        wchar_t className[64] = {0};
        GetClassNameW(h, className, 64);
        if (wcscmp(className, L"Progman") == 0 || wcscmp(className, L"WorkerW") == 0 ||
            wcscmp(className, L"SHELLDLL_DefView") == 0 || wcscmp(className, L"SysListView32") == 0 ||
            wcscmp(className, L"DirectUIHWND") == 0) {
            return true;
        }
    }
    return false;
}

static HWND GetDesktopListViewHWND(HWND* pTopDesktopOut = nullptr) {
    HWND hProgman = FindWindowW(L"Progman", nullptr);
    HWND hDefView = FindWindowExW(hProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    HWND hTop = hProgman;

    if (!hDefView) {
        HWND hWorkerW = nullptr;
        while ((hWorkerW = FindWindowExW(nullptr, hWorkerW, L"WorkerW", nullptr)) != nullptr) {
            hDefView = FindWindowExW(hWorkerW, nullptr, L"SHELLDLL_DefView", nullptr);
            if (hDefView) {
                hTop = hWorkerW;
                break;
            }
        }
    }

    if (pTopDesktopOut) *pTopDesktopOut = hTop;

    if (hDefView) {
        HWND hListView = FindWindowExW(hDefView, nullptr, L"SysListView32", nullptr);
        if (hListView) return hListView;
        HWND hDirectUI = FindWindowExW(hDefView, nullptr, L"DirectUIHWND", nullptr);
        if (hDirectUI) return hDirectUI;
        return hDefView;
    }
    return hProgman;
}

// Dedicated focus restore for Desktop launch to prevent intermediate background windows from stealing focus
static void RestoreDesktopFocus() {
    HWND hShell = GetShellWindow();
    HWND hProgman = FindWindowW(L"Progman", nullptr);
    HWND hTarget = hShell ? hShell : hProgman;
    HWND hTopDesktop = nullptr;
    HWND hListView = GetDesktopListViewHWND(&hTopDesktop);

    DWORD currentThread = GetCurrentThreadId();

    if (hTarget && IsWindow(hTarget)) {
        DWORD targetPid = 0;
        DWORD targetThread = GetWindowThreadProcessId(hTarget, &targetPid);
        if (targetPid != 0) {
            AllowSetForegroundWindow(targetPid);
        }

        if (targetThread != 0 && targetThread != currentThread) {
            AttachThreadInput(currentThread, targetThread, TRUE);
            SetForegroundWindow(hTarget);
            BringWindowToTop(hTarget);
            AttachThreadInput(currentThread, targetThread, FALSE);
        } else {
            SetForegroundWindow(hTarget);
            BringWindowToTop(hTarget);
        }
    }

    if (hTopDesktop && IsWindow(hTopDesktop) && hTopDesktop != hTarget) {
        DWORD topPid = 0;
        DWORD topThread = GetWindowThreadProcessId(hTopDesktop, &topPid);
        if (topPid != 0) {
            AllowSetForegroundWindow(topPid);
        }
        if (topThread != 0 && topThread != currentThread) {
            AttachThreadInput(currentThread, topThread, TRUE);
            SetForegroundWindow(hTopDesktop);
            BringWindowToTop(hTopDesktop);
            AttachThreadInput(currentThread, topThread, FALSE);
        } else {
            SetForegroundWindow(hTopDesktop);
            BringWindowToTop(hTopDesktop);
        }
    }

    if (hListView && IsWindow(hListView)) {
        DWORD listThread = GetWindowThreadProcessId(hListView, nullptr);
        if (listThread != 0 && listThread != currentThread) {
            AttachThreadInput(currentThread, listThread, TRUE);
            SetFocus(hListView);
            AttachThreadInput(currentThread, listThread, FALSE);
        } else {
            SetFocus(hListView);
        }
    }
}

static void HandoverFocusOnClose(HWND hwnd) {
    // 1. Check if QuickView is currently foreground BEFORE hiding
    HWND hCurrentFg = GetForegroundWindow();
    HWND hMyRoot = GetTopLevelWindow(hwnd);
    const bool isForeground = (hCurrentFg && GetTopLevelWindow(hCurrentFg) == hMyRoot);

    if (!isForeground) {
        // User is active in another app (or closing from taskbar in background).
        // Hide window silently and never touch system foreground.
        ShowWindow(hwnd, SW_HIDE);
        g_restoreDesktopOnCleanExit = false;
        return;
    }

    if (g_restoreDesktopOnCleanExit) {
        // First hide window, then immediately restore Desktop focus
        ShowWindow(hwnd, SW_HIDE);
        RestoreDesktopFocus();
    } else {
        // Standard hide, let Windows User32 manage Z-Order handover naturally
        ShowWindow(hwnd, SW_HIDE);
    }

    g_restoreDesktopOnCleanExit = false;
}

// Helper to force window to foreground and take focus
static void ForceForegroundWindow(HWND hwnd) {
    if (!hwnd) return;
    
    HWND hForeground = GetForegroundWindow();
    DWORD idThreadForeground = GetWindowThreadProcessId(hForeground, NULL);
    DWORD idThreadCurrent = GetCurrentThreadId();
    
    if (idThreadCurrent != idThreadForeground && idThreadForeground != 0) {
        AttachThreadInput(idThreadCurrent, idThreadForeground, TRUE);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        AttachThreadInput(idThreadCurrent, idThreadForeground, FALSE);
    } else {
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
    }
}

HCURSOR g_currentCursor = nullptr;

static void ShowInitialWindow(HWND hwnd) {
    SyncWindowDwmTransitions(hwnd);
    const int showMode = g_isFullScreen ? SW_SHOWNORMAL : g_initialCmdShow;
    ShowWindow(hwnd, showMode);
    UpdateWindow(hwnd);
    ForceForegroundWindow(hwnd);
    // Re-enable runtime DWM transitions after DWM finishes initial window presentation.
    SetTimer(hwnd, TIMER_ID_RESTORE_DWM_TRANSITIONS, 50, nullptr);
}

static InitialWindowMetrics CalculateInitialWindowMetrics(int imgWidth, int imgHeight, float initScale, const RECT& workArea) {
    return ComputeInitialWindowMetrics(
        imgWidth, imgHeight, initScale, workArea,
        g_config.WindowMaxSizePercent, g_config.WindowMinSize);
}






static HRESULT UploadFrameForSlot(HWND /*hwnd*/, PaneSlot /*slot*/, const QuickView::RawImageFrame& frame, ID2D1Bitmap** outBitmap) {
    if (!g_renderEngine || !outBitmap) return E_POINTER;
    return g_renderEngine->UploadRawFrameToGPU(frame, outBitmap);
}

// Frame deadlines are kept on a running clock so WM_TIMER's ~15.6 ms granularity
// does not slow playback down (a 33 ms frame would otherwise take ~47 ms).
static double g_animNextDueMs = 0.0;

static double AnimNowMs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

static uint32_t EffectiveFrameDelayMs(uint32_t delayMs) {
    // GIF/APNG/AVIF/JXL apply the browser rule (tiny delays -> 100 ms) in their
    // decoders; videos keep their real rate, even above 100 fps.
    return delayMs == 0 ? 100u : delayMs;
}

// Arms IDT_ANIMATION for the frame now on screen. restart=true starts a new
// deadline chain (play, seek, new image); otherwise the next deadline follows the last.
static void ScheduleNextAnimationFrame(HWND hwnd, uint32_t delayMs, bool restart) {
    const double now = AnimNowMs();
    const double delay = static_cast<double>(EffectiveFrameDelayMs(delayMs));
    if (restart || g_animNextDueMs <= 0.0 || now - g_animNextDueMs > 250.0) {
        g_animNextDueMs = now + delay; // fresh start, or too far behind to catch up
    } else {
        g_animNextDueMs += delay;
    }
    const double wait = g_animNextDueMs - now;
    SetTimer(hwnd, IDT_ANIMATION, (wait < 1.0) ? USER_TIMER_MINIMUM : static_cast<UINT>(wait), NULL);
}

void SyncAnimationPlaybackTimers(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const auto& primaryRes = GetPaneContext(PaneSlot::Primary).resource;
    if (g_animPlaying && primaryRes.animator && primaryRes.animator->IsAnimated()) {
        ScheduleNextAnimationFrame(hwnd, primaryRes.frameMeta.delayMs, true);
    } else {
        KillTimer(hwnd, IDT_ANIMATION);
    }
}

static void SyncAnimationPlaybackTimer(HWND hwnd, const ImageResource& resource) {
    if (resource.animator) {
        g_animPlaying = true;
    }
    SyncAnimationPlaybackTimers(hwnd);
}

static bool TryPresentBootPreloadedFrame(HWND hwnd, const std::wstring& initialImagePath) {
    if (initialImagePath.empty() || !g_renderEngine || !g_compEngine) return false;

    CImageLoader::ImageMetadata preloadedMeta;
    std::wstring preloadedLoaderName;
    std::shared_ptr<QuickView::MappedFile> preloadedMmf;
    
    // Take preloaded frame with zero wait (if already completed)
    auto preloadedFrame = QuickView::BootPreloader::Instance().TakeFrame(
        &preloadedMeta, &preloadedLoaderName, &preloadedMmf, 0);

    if (!preloadedFrame || !preloadedFrame->IsValid()) {
        return false;
    }

    {
        const UINT srcW = (preloadedMeta.Width > 0) ? preloadedMeta.Width
            : (preloadedFrame->srcWidth > 0 ? static_cast<UINT>(preloadedFrame->srcWidth) : static_cast<UINT>(preloadedFrame->width));
        const UINT srcH = (preloadedMeta.Height > 0) ? preloadedMeta.Height
            : (preloadedFrame->srcHeight > 0 ? static_cast<UINT>(preloadedFrame->srcHeight) : static_cast<UINT>(preloadedFrame->height));
        std::wstring fmtUpper = !preloadedMeta.Format.empty() ? preloadedMeta.Format : preloadedFrame->sourceFormat;
        std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
        if (QuickView::IsTitanSupportedFormat(fmtUpper) &&
            QuickView::ShouldTriggerTitanByDimensions(srcW, srcH, GetMaxBitmapSurfaceSize())) {
            return false;
        }
    }

    auto& primaryPane = GetPaneContext(PaneSlot::Primary);
    primaryPane.resource.Reset();

    {
        ComPtr<ID2D1Bitmap> bootBitmap;
        if (FAILED(g_renderEngine->UploadRawFrameToGPU(*preloadedFrame, &bootBitmap)) || !bootBitmap) {
            return false;
        }
        primaryPane.resource.bitmap = bootBitmap;
        if (preloadedFrame->auxLayer) {
            primaryPane.resource.blendOp = preloadedFrame->blendOp;
            primaryPane.resource.shaderPayload = preloadedFrame->shaderPayload;
            primaryPane.resource.auxLayer = preloadedFrame->auxLayer->Clone();
        }
        primaryPane.resource.animator = preloadedFrame->animator;
        primaryPane.resource.frameMeta = preloadedFrame->frameMeta;
    }

    primaryPane.path = initialImagePath;
    primaryPane.metadata = preloadedMeta;
    primaryPane.metadata.LoaderName = preloadedLoaderName;
    if (primaryPane.metadata.Width == 0) primaryPane.metadata.Width = preloadedFrame->width;
    if (primaryPane.metadata.Height == 0) primaryPane.metadata.Height = preloadedFrame->height;
    int frameExif = preloadedFrame->exifOrientation;
    if (frameExif <= 1 && preloadedMeta.ExifOrientation > 1) {
        frameExif = preloadedMeta.ExifOrientation;
    }
    primaryPane.metadata.ExifOrientation = frameExif;
    preloadedFrame->exifOrientation = frameExif;
    primaryPane.view.ExifOrientation = frameExif;
    primaryPane.currentFrame = preloadedFrame;

    // [Detect Pre-Rotation]
    EngineEvent bootEvt;
    bootEvt.rawFrame = preloadedFrame;
    bootEvt.metadata = primaryPane.metadata;
    HandleExifPreRotation(bootEvt);

    const ImageID bootId = FileNavigator::PathToImageID(initialImagePath);
    primaryPane.metadata.OwnerImageId = bootId;
    g_currentImageId.store(bootId);
    if (g_imageEngine) {
        g_imageEngine->AdoptBootFrame(initialImagePath, bootId, preloadedFrame, (std::max)(primaryPane.navigator.Index(), 0));
    }

    // [Presentation Pipeline Alignment]
    // Suppress premature WM_SIZE OnPaint/Commit while adjusting geometry
    g_deferProgrammaticZoomResizeSync = true;
    AdjustWindowToImage(hwnd);

    if (g_isFullScreen || IsZoomed(hwnd) || IsStartupMaximizePending(hwnd)) {
        ApplyFullScreenZoomMode(hwnd);
    }
    g_deferProgrammaticZoomResizeSync = false;

    // Update DComp Visual using the correct, up-to-date window dimensions
    RenderImageToDComp(hwnd, primaryPane.resource, false);

    RECT rcClient = GetEffectiveClientRect(hwnd);
    SyncDCompState(hwnd, (float)rcClient.right, (float)rcClient.bottom, false);
    SyncAnimationPlaybackTimer(hwnd, primaryPane.resource);
    if (g_uiRenderer) {
        g_uiRenderer->Render(hwnd, 0.016f);
    }
    g_compEngine->Commit();

    wchar_t titleBuf[2048];
    std::wstring titleName = FormatDisplayTitleName(initialImagePath, primaryPane.metadata);
    swprintf_s(titleBuf, L"%s - %s", titleName.c_str(), g_szWindowTitle);
    SetWindowTextW(hwnd, titleBuf);

    g_imagePath = initialImagePath;
    g_waitingBootFrame = false;
    g_needsInitialPresentationReset = false;
    g_isBlurry = false;
    g_imageQualityLevel = 2;
    g_isLoading = false;
    KillTimer(hwnd, TIMER_ID_STARTUP_SHOW);

    if (!IsWindowVisible(hwnd)) {
        ShowInitialWindow(hwnd);
    } else {
        RequestRepaint(PaintLayer::All);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    g_currentCursor = LoadCursor(nullptr, IDC_ARROW);
    SetCursor(g_currentCursor);

    g_isBootingWithImage = false;
    PostMessageW(hwnd, WM_DEFERRED_BOOT_HYDRATE, 0, 0);
    return true;
}

static bool g_bootHydrated = false;
static void EnsureBootHydrated(HWND hwnd) {
    if (g_bootHydrated) return;
    g_bootHydrated = true;

    GetPaneContext(PaneSlot::Primary).navigator.HydrateBootNavigator();
    (void)hwnd;
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, [[maybe_unused]] LPWSTR lpCmdLine, int nCmdShow) {
    // === Priority 0: Fast headless tool-process dispatch before any GUI/HWND probing ===
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    int toolExitCode = 0;
    if (argv && TryRunToolProcessFromCommandLine(argc, argv, &toolExitCode)) {
        LocalFree(argv);
        return toolExitCode;
    }

    MSG earlyMsg{};
    PeekMessageW(&earlyMsg, nullptr, 0, 0, PM_NOREMOVE);

    // Early capture of foreground window state (to hand focus back to the desktop on close).
    {
        HWND hEarlyFg = GetForegroundWindow();
        g_restoreDesktopOnCleanExit = !hEarlyFg || IsDesktopWindowHWND(hEarlyFg) || (hEarlyFg == GetShellWindow());
    }

    // Load config before BootPreloader::Start so it sees the settled g_config.
    LoadConfig();

    std::wstring initialImagePath = argv ? QuickView::ReconstructPathFromArgs(argc, argv) : std::wstring{};

    // SingleWindow: hand the file to the window that is already open and quit.
    // The mutex closes the gap when Explorer launches several files at once:
    // later launches wait for the first one's window instead of opening their own.
    if (g_config.SingleWindow) {
        static HANDLE s_singleWindowMutex = CreateMutexW(nullptr, FALSE, L"Local\\QuickViewLite.SingleWindow");
        const bool another = s_singleWindowMutex && GetLastError() == ERROR_ALREADY_EXISTS;
        HWND other = FindWindowW(g_szClassName, nullptr);
        for (int i = 0; !other && another && i < 60; ++i) { // up to ~3 s for its window
            Sleep(50);
            other = FindWindowW(g_szClassName, nullptr);
        }
        if (other) {
            std::wstring fullPath = initialImagePath;
            if (!fullPath.empty()) {
                wchar_t buf[32768];
                const DWORD n = GetFullPathNameW(fullPath.c_str(), 32768, buf, nullptr);
                if (n > 0 && n < 32768) fullPath.assign(buf, n);
            }
            COPYDATASTRUCT cds{};
            cds.dwData = kOpenPathCopyDataId;
            cds.cbData = static_cast<DWORD>((fullPath.size() + 1) * sizeof(wchar_t));
            cds.lpData = const_cast<wchar_t*>(fullPath.c_str());
            DWORD_PTR handled = 0;
            if (SendMessageTimeoutW(other, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                    SMTO_ABORTIFHUNG, 5000, &handled) && handled) {
                if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
                SetForegroundWindow(other);
                if (argv) LocalFree(argv);
                return 0;
            }
        }
    }
    bool hasInitialImage = false;
    if (!initialImagePath.empty()) {
        if (!QuickView::IsExistingDirectory(initialImagePath.c_str())) {
            hasInitialImage = true;
            g_imagePath = initialImagePath;
            // [Boot Architecture] Kick off overlapped decoding pipeline before DX/window init
            QuickView::BootPreloader::Instance().Start(initialImagePath);
        }
    }
    g_isBootingWithImage = hasInitialImage;

    AppStrings::Init();

    [[maybe_unused]] HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    UINT primaryDpi = GetDpiForSystem();
    if (primaryDpi == 0) primaryDpi = USER_DEFAULT_SCREEN_DPI;
    const int initBigPx = MulDiv(24, static_cast<int>(primaryDpi), USER_DEFAULT_SCREEN_DPI);
    const int initSmallPx = MulDiv(16, static_cast<int>(primaryDpi), USER_DEFAULT_SCREEN_DPI);

    WNDCLASSEXW wcex = {};
    wcex.cbSize = sizeof(WNDCLASSEXW);
    wcex.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = hInstance;
    wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wcex.hbrBackground = nullptr;
    wcex.lpszClassName = g_szClassName;
    wcex.hIcon = LoadAppIconForPixelSize(hInstance, initBigPx).icon;
    wcex.hIconSm = LoadAppIconForPixelSize(hInstance, initSmallPx).icon;
    
    RegisterClassExW(&wcex);
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);

    float initScale = ResolveUIScale(primaryDpi);
    if (initScale < 0.75f) initScale = 0.75f;
    if (initScale > 4.0f) initScale = 4.0f;
    g_uiScale = initScale;

    POINT ptCursor;
    GetCursorPos(&ptCursor);
    HMONITOR hMonCursor = MonitorFromPoint(ptCursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO miWork{}; miWork.cbSize = sizeof(miWork);
    RECT workArea = { 0, 0, screenW, screenH };
    if (GetMonitorInfoW(hMonCursor, &miWork)) {
        workArea = miWork.rcWork;
    }

    int peekW = 0, peekH = 0;
    if (hasInitialImage) {
        CImageLoader::ImageHeaderInfo info{};
        // Query preloader header first (typically < 1ms from MMF), with sync fallback
        if (!QuickView::BootPreloader::Instance().GetHeader(info, 20)) {
            CImageLoader preLoader;
            info = preLoader.PeekHeader(initialImagePath.c_str());
            if (info.width <= 0 || info.height <= 0 || info.format == L"Unknown") {
                CImageLoader::ImageInfo fastInfo{};
                if (SUCCEEDED(preLoader.GetImageInfoFast(initialImagePath.c_str(), &fastInfo))) {
                    if (info.width <= 0 && fastInfo.width > 0) info.width = (int)fastInfo.width;
                    if (info.height <= 0 && fastInfo.height > 0) info.height = (int)fastInfo.height;
                    if (info.exifOrientation <= 1 && fastInfo.exifOrientation > 1) info.exifOrientation = fastInfo.exifOrientation;
                }
            }
        }
        peekW = info.width;
        peekH = info.height;
        if ((info.exifOrientation == 5 || info.exifOrientation == 6 || info.exifOrientation == 7 || info.exifOrientation == 8)) {
            std::swap(peekW, peekH);
        }
    }

    int defaultW = (int)std::lround(800.0f * initScale);
    int defaultH = (int)std::lround(600.0f * initScale);
    if (defaultW > (int)(screenW * 0.9f)) defaultW = (int)(screenW * 0.9f);
    if (defaultH > (int)(screenH * 0.9f)) defaultH = (int)(screenH * 0.9f);

    int winW = defaultW;
    int winH = defaultH;
    int xPos = (screenW - winW) / 2;
    int yPos = (screenH - winH) / 2;

    if (hasInitialImage && peekW > 0 && peekH > 0) {
        InitialWindowMetrics metrics = CalculateInitialWindowMetrics(peekW, peekH, initScale, workArea);
        winW = metrics.width;
        winH = metrics.height;
        xPos = metrics.x;
        yPos = metrics.y;
    } else if (hasInitialImage) {
        float defaultMin = 4.0f * 38.0f * initScale;
        float minLimit = (std::max)(defaultMin, g_config.WindowMinSize);
        int fallbackSize = (int)std::lround(minLimit);
        winW = fallbackSize;
        winH = fallbackSize;
        xPos = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
        yPos = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;
    }

    bool startFullscreen = false;
    bool startMaximized = false;

    // Restore last window size and position
    {
        std::wstring iniPath = GetConfigPath();

        startFullscreen = GetPrivateProfileIntW(L"View", L"LastWindowWasFullscreen", 0, iniPath.c_str()) != 0;
        startMaximized = GetPrivateProfileIntW(L"View", L"LastWindowWasMaximized", 0, iniPath.c_str()) != 0;

        int savedW = GetPrivateProfileIntW(L"View", L"LastWindowW", 0, iniPath.c_str());
        int savedH = GetPrivateProfileIntW(L"View", L"LastWindowH", 0, iniPath.c_str());
        int savedX = GetPrivateProfileIntW(L"View", L"LastWindowX", -10000, iniPath.c_str());
        int savedY = GetPrivateProfileIntW(L"View", L"LastWindowY", -10000, iniPath.c_str());

        // The saved size/position applies to the welcome screen; an opened image gets a
        // window fitted to it, unless ResizeWindowOnBrowseZoom=0, where the window always
        // reopens at the size the user left it. Maximized/fullscreen state is remembered either way.
        const bool useSaved = !hasInitialImage || !g_config.ResizeWindowOnBrowseZoom;
        if (useSaved && savedW > 0 && savedH > 0) {
            winW = savedW;
            winH = savedH;
            if (hasInitialImage) g_windowSizeRestored = true;
        }

        if (useSaved && savedW > 0 && savedH > 0 && savedX != -10000 && savedY != -10000) {
            // Basic sanity check to ensure window is on screen
            RECT testRect = { savedX, savedY, savedX + savedW, savedY + savedH };
            HMONITOR hMon = MonitorFromRect(&testRect, MONITOR_DEFAULTTONULL);
            if (hMon != NULL) {
                xPos = savedX;
                yPos = savedY;
            }
        }
    }

    if (g_config.MaximizeIsFullscreen && startMaximized) { // no plain maximized state
        startFullscreen = true;
        startMaximized = false;
    }

    HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, g_szClassName, g_szWindowTitle, WS_OVERLAPPEDWINDOW, xPos, yPos, winW, winH, nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) return 0;

    g_defaultIMC = ImmAssociateContext(hwnd, nullptr);

    g_initialCmdShow = (nCmdShow == SW_HIDE || nCmdShow == 0) ? SW_SHOWNORMAL : nCmdShow;
    const bool rememberMaximized = startMaximized;
    if (rememberMaximized && g_initialCmdShow != SW_SHOWMAXIMIZED) {
        g_initialCmdShow = SW_MAXIMIZE;
    }

    const bool shouldStartFullscreen = startFullscreen;
    if (shouldStartFullscreen) {
        // Apply fullscreen synchronously before ShowWindow to avoid a windowed
        // flash and the BootPreloader vs PostMessage(IDM_FULLSCREEN) race.
        SetFullscreenMode(hwnd, true, rememberMaximized);
    }

    RefreshWindowDpi(hwnd);

    // Set global hwnd for RequestRepaint system
    g_mainHwnd = hwnd;
    
    // Note: LoadConfig was already called early for SingleInstance check
    // Just sync runtime state

    g_renderEngine = std::make_unique<CRenderEngine>();
    g_pRenderEngine = g_renderEngine.get();
    if (FAILED(g_renderEngine->Initialize(hwnd))) {
        g_renderEngine.reset();
        DestroyWindow(hwnd);
        UnregisterClassW(g_szClassName, hInstance);
        CoUninitialize();
        if (argv) LocalFree(argv);
        return 0;
    }
    g_imageLoader = std::make_unique<CImageLoader>(); g_imageLoader->Initialize(g_renderEngine->GetWICFactory());
    g_pImageLoader = g_imageLoader.get();
    g_imageEngine = std::make_unique<ImageEngine>(g_imageLoader.get());
    g_pImageEngine = g_imageEngine.get(); // [v3.1] Init Global Accessor
    g_imageEngine->SetWindow(hwnd);
    g_imageEngine->SetNavigator(&GetPaneContext(PaneSlot::Primary).navigator); // [Phase 3] Enable prefetch
    
    // [Prefetch System] Auto policy sized from the hardware profile.
    {
        ImageEngine::PrefetchPolicy policy;
        EngineConfig autoCfg = EngineConfig::FromHardware(SystemInfo::Cached());
        policy.enablePrefetch = true;
        policy.maxCacheMemory = autoCfg.maxCacheMemory;
        policy.lookAheadCount = autoCfg.prefetchLookAhead;
        g_imageEngine->SetPrefetchPolicy(policy);
    }

    // --- [v10.5] Fast-Lane Boot Integration ---
    if (!initialImagePath.empty()) {
      g_imagePath = initialImagePath;
      if (!QuickView::IsExistingDirectory(initialImagePath.c_str())) {
        // [Fast Seed] Skip synchronous Explorer COM enumeration & directory watcher thread during boot!
        GetPaneContext(PaneSlot::Primary).navigator.InitializeForBoot(initialImagePath, hwnd);
      }
    }

    // Initialize DirectComposition (Visual Ping-Pong Architecture)
    // g_compEngine = std::make_unique<CompositionEngine>();
    g_compEngine = new CompositionEngine();
    if (FAILED(g_compEngine->Initialize(hwnd, g_renderEngine->GetD3DDevice(), g_renderEngine->GetD2DDevice()))) {
        delete g_compEngine;
        g_compEngine = nullptr;
        g_imageEngine.reset();
        g_imageLoader.reset();
        g_renderEngine.reset();
        DestroyWindow(hwnd);
        UnregisterClassW(g_szClassName, hInstance);
        CoUninitialize();
        if (argv) LocalFree(argv);
        return 0;
    }

    RefreshDisplayColorPipeline(hwnd, false);
    if (g_imageEngine) {
        g_imageEngine->SetMaxStandardSurfaceSize(g_compEngine->GetMaxStandardSurfaceSize());
    }
    // Pure DComp architecture: Surfaces are managed by CompositionEngine
    
    // Initialize UI Renderer (renders to independent DComp Surface)
    g_uiRenderer = std::make_unique<UIRenderer>();
    g_uiRenderer->Initialize(g_compEngine, g_renderEngine->GetDWriteFactory());
    g_uiRenderer->SetUIScale(g_uiScale);
    
    // Init Gallery / Deferred Hydration
    if (!g_isBootingWithImage) {
        EnsureBootHydrated(hwnd);
    }
    ApplyUIScale(g_uiScale);
    DragAcceptFiles(hwnd, TRUE);
    
    if (g_isBootingWithImage) {
        SetTimer(hwnd, TIMER_ID_STARTUP_SHOW, 1500, nullptr); // Safe 1500ms failsafe timeout for huge/RAW images
    } else {
        ShowInitialWindow(hwnd);
    }
    
    // Initialize Toolbar layout with window size (fixes initial rendering issue)
    {
        // Force initial render of all UI layers only when no initial image
        if (!g_isBootingWithImage) {
            RequestRepaint(PaintLayer::All);
        }
    }

    bool bootFramePresented = false;
    if (g_isBootingWithImage && !initialImagePath.empty()) {
        QuickView::BootPreloader::Instance().SetNotifyHwnd(hwnd);
        // Instant presentation check: if frame is already decoded, present now
        bootFramePresented = TryPresentBootPreloadedFrame(hwnd, initialImagePath);
    }

    if (!initialImagePath.empty()) {
      if (QuickView::IsExistingDirectory(initialImagePath.c_str())) {
        // Directory: Open it now that UI is fully initialized
        EnsureBootHydrated(hwnd);
        OpenPathOrDirectory(hwnd, initialImagePath);
      } else if (!bootFramePresented) {
        // Fallback ONLY when BootPreloader has failed or is Titan candidate
        if (QuickView::BootPreloader::Instance().IsTitan() ||
            (QuickView::BootPreloader::Instance().IsFrameReady() && !bootFramePresented)) {
            g_waitingBootFrame = false;
            QuickView::BootPreloader::Instance().Cancel();
            if (OpenPathOrDirectory(hwnd, initialImagePath)) {
                PostMessageW(hwnd, WM_ENGINE_EVENT, 0, 0);
            }
        } else {
            // BootPreloader is actively decoding in background; allow WM_BOOT_FRAME_READY
            // even if TIMER_ID_STARTUP_SHOW reveals the window first on slow drives/RAWs.
            g_waitingBootFrame = true;
        }
      }
    } else {
        // No file specified - stay on welcome screen and request repaint
        RequestRepaint(PaintLayer::All);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    
    WaitForPendingConfigSaves();

    // Release COM-dependent globals before CoUninitialize, in reverse dependency order.
    g_uiRenderer.reset();
    if (g_compEngine) { delete g_compEngine; g_compEngine = nullptr; } // Holds DComp device
    g_imageEngine.reset();
    g_imageLoader.reset(); // Holds WIC factory
    g_renderEngine.reset(); // Holds D2D/D3D device
    
    CoUninitialize();
    return (int)msg.wParam;
}







bool GetPrimaryImageDisplayMetrics(HWND hwnd, ImageDisplayMetrics& out) {
    out = {};
    const auto& pane = GetPaneContext(PaneSlot::Primary);
    if (!hwnd || !pane.resource) return false;

    RECT rc{};
    rc = GetEffectiveClientRect(hwnd);
    if (rc.right <= 0 || rc.bottom <= 0) return false;

    const float winW = static_cast<float>(rc.right - rc.left);
    const float winH = static_cast<float>(rc.bottom - rc.top);

    const VisualState vs = GetVisualState();
    if (vs.VisualSize.width <= 0.0f || vs.VisualSize.height <= 0.0f) return false;

    const float baseFit = ComputeEffectiveBaseFitScale(vs, winW, winH);
    const float targetZoom = baseFit * (std::max)(0.02f, pane.view.Zoom);

    const float scaledW = vs.VisualSize.width * targetZoom;
    const float scaledH = vs.VisualSize.height * targetZoom;
    const float maxPanX = (std::max)(0.0f, (scaledW - winW) * 0.5f);
    const float maxPanY = (std::max)(0.0f, (scaledH - winH) * 0.5f);
    const float panX = (maxPanX <= 0.5f) ? 0.0f : std::clamp(pane.view.PanX, -maxPanX, maxPanX);
    const float panY = (maxPanY <= 0.5f) ? 0.0f : std::clamp(pane.view.PanY, -maxPanY, maxPanY);

    float imgDrawX = winW * 0.5f + panX - vs.VisualSize.width * 0.5f * targetZoom;
    float imgDrawY = winH * 0.5f + panY - vs.VisualSize.height * 0.5f * targetZoom;
    if (fabsf(targetZoom - 1.0f) < 0.001f) {
        imgDrawX = std::round(imgDrawX);
        imgDrawY = std::round(imgDrawY);
    }

    out.imgDrawX = imgDrawX;
    out.imgDrawY = imgDrawY;
    out.totalScale = (std::max)(0.0001f, targetZoom);
    out.visualW = vs.VisualSize.width;
    out.visualH = vs.VisualSize.height;
    out.winW = winW;
    out.winH = winH;
    out.effWinH = winH;
    out.valid = true;
    return true;
}

bool ScreenToImageSpace(HWND hwnd, int screenX, int screenY, float& imgX, float& imgY, PaneSlot /*slot*/) {
    ImageDisplayMetrics m{};
    if (!GetPrimaryImageDisplayMetrics(hwnd, m)) return false;
    imgX = (static_cast<float>(screenX) - m.imgDrawX) / m.totalScale;
    imgY = (static_cast<float>(screenY) - m.imgDrawY) / m.totalScale;
    return true;
}

// Space: toggle between "fit to window" and 100%. The window is never
// resized; only the user sizes it. An image that already fits the window at
// 100% stays at 100% (fit never upscales).
// Q: 100%.  E: fit to window; an image that fits at 100% stays at 100% (as Space does).
static void SetZoom100OrFit(HWND hwnd, bool fit) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return;
    if (fit) {
        const D2D1_SIZE_F img = GetVisualImageSize();
        const RECT rc = GetEffectiveClientRect(hwnd);
        const bool fitsAt100 = img.width > 0 && img.height > 0 &&
                               img.width <= (float)rc.right && img.height <= (float)rc.bottom;
        if (!fitsAt100) {
            PerformZoomFit(hwnd, 1.0f, /*allowResizeWindow=*/false);
            return;
        }
    }
    PerformZoom100(hwnd, /*allowResizeWindow=*/false);
}

static void ToggleZoom100Fit(HWND hwnd) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return;
    const D2D1_SIZE_F img = GetVisualImageSize();
    RECT rc{};
    rc = GetEffectiveClientRect(hwnd);
    const bool fitsAt100 = img.width > 0 && img.height > 0 &&
                           img.width <= (float)rc.right && img.height <= (float)rc.bottom;
    const bool at100 = fabsf(GetCurrentRealScale(hwnd) - 1.0f) < 0.001f;
    if (at100 && !fitsAt100) {
        PerformZoomFit(hwnd, 1.0f, /*allowResizeWindow=*/false);
    } else {
        PerformZoom100(hwnd, /*allowResizeWindow=*/false);
    }
}

// --------------------------------------------------------------------------
// Clipboard: copy the current image as CF_DIBV5 (straight alpha) + PNG.
// --------------------------------------------------------------------------
static bool BuildBgraCopy(const QuickView::RawImageFrame& f, std::vector<uint8_t>& out, int& w, int& h) {
    if (!f.pixels || f.width <= 0 || f.height <= 0) return false;
    if (f.format != QuickView::PixelFormat::BGRA8888 &&
        f.format != QuickView::PixelFormat::BGRX8888 &&
        f.format != QuickView::PixelFormat::RGBA8888) {
        return false;
    }
    w = f.width;
    h = f.height;
    out.resize(static_cast<size_t>(w) * h * 4);
    const bool swapRB = (f.format == QuickView::PixelFormat::RGBA8888);
    const bool opaque = (f.format == QuickView::PixelFormat::BGRX8888);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = f.pixels + static_cast<size_t>(y) * f.stride;
        uint8_t* dst = out.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            uint8_t b = src[x * 4 + 0], g = src[x * 4 + 1], r = src[x * 4 + 2], a = src[x * 4 + 3];
            if (swapRB) std::swap(b, r);
            if (opaque) a = 255;
            // Frames are premultiplied for D2D; clipboard consumers expect straight alpha.
            if (a != 0 && a != 255) {
                b = static_cast<uint8_t>((std::min)(255, (b * 255 + a / 2) / a));
                g = static_cast<uint8_t>((std::min)(255, (g * 255 + a / 2) / a));
                r = static_cast<uint8_t>((std::min)(255, (r * 255 + a / 2) / a));
            }
            dst[x * 4 + 0] = b; dst[x * 4 + 1] = g; dst[x * 4 + 2] = r; dst[x * 4 + 3] = a;
        }
    }
    return true;
}

static HGLOBAL EncodePngToHGlobal(const std::vector<uint8_t>& bgra, int w, int h) {
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return nullptr;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, FALSE, &stream))) return nullptr;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return nullptr;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return nullptr;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return nullptr;
    if (FAILED(frame->Initialize(nullptr))) return nullptr;
    frame->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);
    if (FAILED(frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()), const_cast<BYTE*>(bgra.data())))) return nullptr;
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return nullptr;
    HGLOBAL hg = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &hg))) return nullptr;
    return hg;
}

static void CopyCurrentImageToClipboard(HWND hwnd) {
    auto& pane = GetPaneContext(PaneSlot::Primary);
    if (pane.path.empty()) return;

    // Prefer the displayed frame when it is the full-resolution decode; otherwise decode
    // the file at full size (Titan/preview frames are downscaled).
    std::shared_ptr<QuickView::RawImageFrame> frame = pane.currentFrame;
    const bool frameIsFull = frame && frame->IsValid() &&
        (pane.metadata.Width == 0 || frame->width >= (int)pane.metadata.Width) &&
        (pane.metadata.Height == 0 || frame->height >= (int)pane.metadata.Height);
    QuickView::RawImageFrame fullFrame;
    const QuickView::RawImageFrame* src = frameIsFull ? frame.get() : nullptr;
    if (!src && g_imageLoader) {
        if (SUCCEEDED(g_imageLoader->LoadToFrame(pane.path.c_str(), &fullFrame, nullptr, 0, 0, nullptr, {}, nullptr,
                                                 false, false, -1.0f, QuickView::ColorPrimaries::SRGB, nullptr, false))) {
            src = &fullFrame;
        }
    }
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
    if (!src || !BuildBgraCopy(*src, bgra, w, h)) return;

    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();

    const size_t pixelBytes = bgra.size();
    HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPV5HEADER) + pixelBytes);
    if (hDib) {
        auto* hdr = static_cast<BITMAPV5HEADER*>(GlobalLock(hDib));
        ZeroMemory(hdr, sizeof(BITMAPV5HEADER));
        hdr->bV5Size = sizeof(BITMAPV5HEADER);
        hdr->bV5Width = w;
        hdr->bV5Height = -h; // top-down
        hdr->bV5Planes = 1;
        hdr->bV5BitCount = 32;
        hdr->bV5Compression = BI_BITFIELDS;
        hdr->bV5RedMask = 0x00FF0000;
        hdr->bV5GreenMask = 0x0000FF00;
        hdr->bV5BlueMask = 0x000000FF;
        hdr->bV5AlphaMask = 0xFF000000;
        hdr->bV5CSType = LCS_sRGB;
        hdr->bV5Intent = LCS_GM_IMAGES;
        hdr->bV5SizeImage = static_cast<DWORD>(pixelBytes);
        memcpy(reinterpret_cast<uint8_t*>(hdr) + sizeof(BITMAPV5HEADER), bgra.data(), pixelBytes);
        GlobalUnlock(hDib);
        if (!SetClipboardData(CF_DIBV5, hDib)) GlobalFree(hDib);
    }
    if (HGLOBAL hPng = EncodePngToHGlobal(bgra, w, h)) {
        static const UINT cfPng = RegisterClipboardFormatW(L"PNG");
        if (!SetClipboardData(cfPng, hPng)) GlobalFree(hPng);
    }
    CloseClipboard();
    g_osd.Show(hwnd, AppStrings::g.OSD_PixelsCopied, false);
}

// --------------------------------------------------------------------------
// File actions
// --------------------------------------------------------------------------
static void UpdateWindowTitleForPath(HWND hwnd, const std::wstring& path) {
    if (path.empty()) {
        SetWindowTextW(hwnd, g_szWindowTitle);
        return;
    }
    std::wstring title = FormatDisplayTitleName(path, GetPaneContext(PaneSlot::Primary).metadata);
    title += L" - ";
    title += g_szWindowTitle;
    SetWindowTextW(hwnd, title.c_str());
}

static void DeleteCurrentFile(HWND hwnd) {
    auto& pane = GetPaneContext(PaneSlot::Primary);
    auto& nav = pane.navigator;
    const std::wstring victim = pane.path;
    if (victim.empty()) return;

    if (!g_config.DeleteWithoutConfirm) {
        const size_t slash = victim.find_last_of(L"\\/");
        const std::wstring name = (slash == std::wstring::npos) ? victim : victim.substr(slash + 1);
        const std::wstring prompt = L"Move \"" + name + L"\" to the Recycle Bin?";
        if (MessageBoxW(hwnd, prompt.c_str(), L"Delete image",
                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1) != IDYES) {
            return;
        }
    }

    std::wstring nextPath = nav.PeekNext();
    if (nextPath == victim) nextPath = nav.PeekPrevious();
    if (nextPath == victim) nextPath.clear();

    ReleaseImageResources(); // unlock the file before recycling
    if (!RecycleFiles({ victim })) {
        ReloadCurrentImage(hwnd);
        return;
    }
    g_osd.Show(hwnd, AppStrings::g.OSD_MovedToRecycleBin, false);

    pane.view.Reset();
    pane.resource.Reset();
    if (!nextPath.empty()) {
        nav.Initialize(nextPath, hwnd);
        LoadImageAsync(hwnd, nav.GetResolvedPath(nextPath).c_str());
    } else {
        nav.Initialize(L"", hwnd); // folder emptied: back to the welcome screen
        pane.Reset();
        g_imagePath.clear();
        UpdateWindowTitleForPath(hwnd, L"");
    }
    RequestRepaint(PaintLayer::All);
}

static void ShowInExplorer(const std::wstring& path) {
    if (path.empty()) return;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (pidl) {
        const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
        if (SUCCEEDED(hr)) return;
    }
    std::wstring cmd = L"/select,\"" + path + L"\"";
    ShellExecuteW(nullptr, nullptr, L"explorer.exe", cmd.c_str(), nullptr, SW_SHOWNORMAL);
}

static void OpenWithDialog(HWND hwnd, const std::wstring& path) {
    if (path.empty()) return;
    OPENASINFO oai = {};
    oai.pcszFile = path.c_str();
    oai.oaifInFlags = OAIF_ALLOW_REGISTRATION | OAIF_EXEC;
    const HRESULT hr = SHOpenWithDialog(hwnd, &oai);
    if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        std::wstring args = L"shell32.dll,OpenAs_RunDLL " + path;
        ShellExecuteW(hwnd, nullptr, L"rundll32.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    }
}

static void ShowFileProperties(HWND hwnd, const std::wstring& path) {
    if (path.empty()) return;
    if (!SHObjectProperties(hwnd, SHOP_FILEPATH, path.c_str(), nullptr)) {
        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.fMask = SEE_MASK_INVOKEIDLIST;
        sei.hwnd = hwnd;
        sei.lpVerb = L"properties";
        sei.lpFile = path.c_str();
        sei.nShow = SW_SHOW;
        ShellExecuteExW(&sei);
    }
}

static std::wstring LiteAssocCsv() {
    std::wstring csv;
    for (const auto& ext : QuickView::SUPPORTED_EXTENSIONS) {
        if (!csv.empty()) csv.push_back(L',');
        csv.append(ext);
    }
    return csv;
}

static void SetAsDefaultViewer(HWND hwnd) {
    const std::wstring exePath = QuickView::GetCurrentExecutablePath();
    const std::wstring csv = LiteAssocCsv();
    QuickView::FileAssocOptions opts;
    opts.selectedExtsCsv = csv;
    opts.contextMenuLabel = L"Open with QuickView Lite";
    QuickView::SyncFileAssociations(opts, exePath);
    g_config.LastRegisteredPath = exePath;
    g_config.FileAssocExts = csv;
    SaveConfig();
    // Windows only lets the user confirm the default app; open the Default Apps page for it.
    QuickView::OpenSystemDefaultAppsSettings();
    (void)hwnd;
}

// Re-registers associations when the exe moved since the user set QuickView Lite as default.
static void RepairAssociationsIfMoved() {
    if (g_config.LastRegisteredPath.empty() || g_config.FileAssocExts.empty()) return;
    const std::wstring exePath = QuickView::GetCurrentExecutablePath();
    QuickView::FileAssocOptions opts;
    opts.selectedExtsCsv = g_config.FileAssocExts;
    opts.contextMenuLabel = L"Open with QuickView Lite";
    if (_wcsicmp(exePath.c_str(), g_config.LastRegisteredPath.c_str()) != 0 ||
        QuickView::IsFileAssociationSyncNeeded(opts, exePath)) {
        if (QuickView::SyncFileAssociations(opts, exePath)) {
            g_config.LastRegisteredPath = exePath;
            SaveConfig();
        }
    }
}

static std::wstring PickImageFile(HWND hwnd) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) || !dialog) return L"";
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);

    std::wstring spec;
    for (const auto& ext : QuickView::SUPPORTED_EXTENSIONS) {
        if (!spec.empty()) spec.push_back(L';');
        spec += L"*";
        spec += ext;
    }
    COMDLG_FILTERSPEC filters[] = { { L"Images", spec.c_str() }, { L"All files", L"*.*" } };
    dialog->SetFileTypes(2, filters);

    // Start in the current image's folder.
    const std::wstring& current = GetPaneContext(PaneSlot::Primary).path;
    const size_t slash = current.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(current.substr(0, slash).c_str(), nullptr, IID_PPV_ARGS(&folder))) && folder) {
            dialog->SetFolder(folder.Get());
        }
    }

    if (FAILED(dialog->Show(hwnd))) return L"";
    ComPtr<IShellItem> result;
    if (FAILED(dialog->GetResult(&result)) || !result) return L"";
    PWSTR rawPath = nullptr;
    if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) || !rawPath) return L"";
    std::wstring path(rawPath);
    CoTaskMemFree(rawPath);
    return path;
}

static void SetScalingMode(HWND hwnd, ScalingMode mode) {
    const bool changed = (g_config.Scaling != mode);
    g_config.Scaling = mode;
    if (changed) SaveConfig();
    const wchar_t* label = L"Scaling 1: Auto";
    switch (mode) {
        case ScalingMode::Linear: label = L"Scaling 2: Smooth (linear)"; break;
        case ScalingMode::Nearest: label = L"Scaling 3: Pixel art (nearest neighbour)"; break;
        case ScalingMode::HighQualityCubic: label = L"Scaling 4: High quality (cubic)"; break;
        default: break;
    }
    g_osd.Show(hwnd, label, false);
    if (GetPaneContext(PaneSlot::Primary).resource) {
        RenderImageToDComp(hwnd, GetPaneContext(PaneSlot::Primary).resource, true);
    }
    RequestRepaint(PaintLayer::All);
}

// Re-lays out the image after the bottom bar changes size (info bar shown or
// hidden, docked or floating, playback row on or off, text size).
static void RelayoutAfterBarChange(HWND hwnd) {
    const RECT rc = GetEffectiveClientRect(hwnd);
    SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
    RequestRepaint(PaintLayer::All);
}

// Called by the Settings window after it changes g_config: save, then re-apply
// whatever the change can affect (theme, info bar font, bottom frame layout).
void OnSettingsChanged(HWND hwnd, bool themeOrFontChanged) {
    SaveConfig();
    if (themeOrFontChanged) {
        ApplyWindowTheme(hwnd);
        if (g_uiRenderer) g_uiRenderer->ResetTextFormats();
    }
    RelayoutAfterBarChange(hwnd);
}

static void OpenSettingsFile(HWND hwnd) {
    SaveConfigSync(); // make sure the file exists and is current
    const std::wstring ini = GetConfigPath();
    if (!ini.empty()) {
        ShellExecuteW(hwnd, L"open", L"notepad.exe", (L"\"" + ini + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    }
}

static void ToggleAnimationPlayback(HWND hwnd) {
    const auto& res = GetPaneContext(PaneSlot::Primary).resource;
    if (!res.animator || !res.animator->IsAnimated()) return;
    g_animPlaying = !g_animPlaying;
    SyncAnimationPlaybackTimers(hwnd);
    g_osd.Show(hwnd, g_animPlaying ? AppStrings::g.OSD_AnimPlaying : AppStrings::g.OSD_AnimPaused, false);
    RequestRepaint(PaintLayer::Static);
}

// ---------------------------------------------------------------- rename box
static bool IsRenameOpen() { return g_uiRenderer && g_uiRenderer->IsRenameOpen(); }
static bool IsModalPanelOpen() {
    return g_uiRenderer && (g_uiRenderer->IsSettingsOpen() || g_uiRenderer->IsRenameOpen());
}

static constexpr const wchar_t* kBadNameChars = L"\\/:*?\"<>|";
static constexpr const wchar_t* kBadNameMessage = L"A file name can't contain  \\ / : * ? \" < > |";
static bool s_renameDragging = false;

static void CloseRenameBox() {
    if (!g_uiRenderer) return;
    g_uiRenderer->Rename() = {};
    s_renameDragging = false;
    RequestRepaint(PaintLayer::Static);
}

static void OpenRenameBox(HWND hwnd) {
    const std::wstring path = GetPaneContext(PaneSlot::Primary).path;
    if (!g_uiRenderer || path.empty()) return;
    (void)hwnd;
    g_uiRenderer->SetSettingsOpen(false);
    auto& rb = g_uiRenderer->Rename();
    rb = {};
    rb.open = true;
    const size_t slash = path.find_last_of(L"\\/");
    rb.text = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    // Select the name but not the extension, like Explorer.
    const size_t dot = rb.text.find_last_of(L'.');
    rb.anchor = 0;
    rb.caret = (dot == std::wstring::npos || dot == 0) ? rb.text.size() : dot;
    RequestRepaint(PaintLayer::Static);
}

static size_t RenameCharStep(const std::wstring& t, size_t pos, int dir) {
    if (dir < 0) {
        if (pos == 0) return 0;
        --pos;
        if (pos > 0 && IS_LOW_SURROGATE(t[pos]) && IS_HIGH_SURROGATE(t[pos - 1])) --pos;
        return pos;
    }
    if (pos >= t.size()) return t.size();
    ++pos;
    if (pos < t.size() && IS_LOW_SURROGATE(t[pos]) && IS_HIGH_SURROGATE(t[pos - 1])) ++pos;
    return pos;
}

static size_t RenameWordStep(const std::wstring& t, size_t pos, int dir) {
    auto word = [&](size_t i) { return iswalnum(t[i]) != 0; };
    if (dir < 0) {
        while (pos > 0 && !word(pos - 1)) --pos;
        while (pos > 0 && word(pos - 1)) --pos;
    } else {
        while (pos < t.size() && word(pos)) ++pos;
        while (pos < t.size() && !word(pos)) ++pos;
    }
    return pos;
}

static bool RenameHasSelection(const UIRenderer::RenameBox& rb) { return rb.anchor != rb.caret; }

static void RenameDeleteSelection(UIRenderer::RenameBox& rb) {
    const size_t a = (std::min)(rb.anchor, rb.caret), b = (std::max)(rb.anchor, rb.caret);
    rb.text.erase(a, b - a);
    rb.caret = rb.anchor = a;
}

static void RenameInsert(UIRenderer::RenameBox& rb, const std::wstring& s) {
    std::wstring clean;
    bool rejected = false;
    for (wchar_t c : s) {
        if (c < 0x20 || c == 0x7F) continue;
        if (wcschr(kBadNameChars, c)) { rejected = true; continue; }
        clean += c;
    }
    rb.error = rejected ? kBadNameMessage : L"";
    if (clean.empty()) return;
    RenameDeleteSelection(rb);
    rb.text.insert(rb.caret, clean);
    rb.caret += clean.size();
    rb.anchor = rb.caret;
}

static std::wstring ReadClipboardText(HWND hwnd) {
    std::wstring out;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(hwnd)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            out = p;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    // A pasted path or multi-line text: keep only the first line.
    const size_t nl = out.find_first_of(L"\r\n");
    if (nl != std::wstring::npos) out.resize(nl);
    return out;
}

static std::wstring SystemErrorText(DWORD err) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring s = buf ? buf : L"";
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ' || s.back() == L'.')) s.pop_back();
    return s.empty() ? L"error " + std::to_wstring(err) : s;
}

static bool IsReservedDeviceName(const std::wstring& name) {
    std::wstring base = name.substr(0, name.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (auto& c : base) c = (wchar_t)towupper(c);
    static const wchar_t* kNames[] = { L"CON", L"PRN", L"AUX", L"NUL" };
    for (const wchar_t* n : kNames) if (base == n) return true;
    if (base.size() == 4 && (base.compare(0, 3, L"COM") == 0 || base.compare(0, 3, L"LPT") == 0) &&
        base[3] >= L'1' && base[3] <= L'9') return true;
    return false;
}

static void CommitRename(HWND hwnd) {
    if (!IsRenameOpen()) return;
    auto& pane = GetPaneContext(PaneSlot::Primary);
    auto& rb = g_uiRenderer->Rename();
    auto fail = [&](const std::wstring& msg) { rb.error = msg; RequestRepaint(PaintLayer::Static); };

    // Windows drops leading spaces and trailing spaces/dots; do it up front so the checks are honest.
    std::wstring name = rb.text;
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    const size_t lead = name.find_first_not_of(L' ');
    name = (lead == std::wstring::npos) ? std::wstring() : name.substr(lead);

    const std::wstring oldPath = pane.path;
    if (oldPath.empty()) { CloseRenameBox(); return; }
    const size_t slash = oldPath.find_last_of(L"\\/");
    const std::wstring dir = (slash == std::wstring::npos) ? std::wstring() : oldPath.substr(0, slash + 1);
    const std::wstring oldName = (slash == std::wstring::npos) ? oldPath : oldPath.substr(slash + 1);

    if (name.empty()) { fail(L"Type a name."); return; }
    if (name.find_first_of(kBadNameChars) != std::wstring::npos) { fail(kBadNameMessage); return; }
    if (IsReservedDeviceName(name)) { fail(L"That name is reserved by Windows."); return; }
    if (name == oldName) { CloseRenameBox(); return; }

    const std::wstring newPath = dir + name;
    const bool caseOnly = _wcsicmp(name.c_str(), oldName.c_str()) == 0;
    if (!caseOnly && GetFileAttributesW(newPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        fail(L"A file with that name already exists.");
        return;
    }

    BOOL ok = MoveFileExW(oldPath.c_str(), newPath.c_str(), 0);
    DWORD err = ok ? 0 : GetLastError();
    bool released = false;
    if (!ok && (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_LOCK_VIOLATION)) {
        ReleaseImageResources(); // our own decoder may still hold the file
        released = true;
        ok = MoveFileExW(oldPath.c_str(), newPath.c_str(), 0);
        err = ok ? 0 : GetLastError();
    }
    if (!ok) {
        if (released) ReloadCurrentImage(hwnd);
        fail(L"Couldn't rename: " + SystemErrorText(err));
        return;
    }

    CloseRenameBox();
    pane.view.Reset();
    pane.resource.Reset();
    auto& nav = pane.navigator;
    nav.RenameCurrent(oldPath, newPath); // same spot in the list: no re-sort
    LoadImageAsync(hwnd, nav.GetResolvedPath(newPath).c_str());
    g_osd.Show(hwnd, L"Renamed", false);
    RequestRepaint(PaintLayer::All);
}

// Keys while the rename box is open. Everything is consumed.
static void HandleRenameKey(HWND hwnd, UINT vk) {
    auto& rb = g_uiRenderer->Rename();
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const size_t lo = (std::min)(rb.anchor, rb.caret), hi = (std::max)(rb.anchor, rb.caret);
    switch (vk) {
        case VK_ESCAPE: CloseRenameBox(); return;
        case VK_RETURN:
        case VK_TAB: CommitRename(hwnd); return;
        case VK_LEFT:
        case VK_RIGHT: {
            const int dir = (vk == VK_LEFT) ? -1 : 1;
            if (!shift && RenameHasSelection(rb)) rb.caret = (dir < 0) ? lo : hi;
            else rb.caret = ctrl ? RenameWordStep(rb.text, rb.caret, dir) : RenameCharStep(rb.text, rb.caret, dir);
            if (!shift) rb.anchor = rb.caret;
            break;
        }
        case VK_HOME:
        case VK_END:
            rb.caret = (vk == VK_HOME) ? 0 : rb.text.size();
            if (!shift) rb.anchor = rb.caret;
            break;
        case VK_BACK:
        case VK_DELETE: {
            if (!RenameHasSelection(rb)) {
                const int dir = (vk == VK_BACK) ? -1 : 1;
                rb.anchor = ctrl ? RenameWordStep(rb.text, rb.caret, dir) : RenameCharStep(rb.text, rb.caret, dir);
            }
            RenameDeleteSelection(rb);
            rb.error.clear();
            break;
        }
        case 'A':
            if (!ctrl) return;
            rb.anchor = 0;
            rb.caret = rb.text.size();
            break;
        case 'C':
        case 'X':
            if (!ctrl || !RenameHasSelection(rb)) return;
            CopyToClipboard(hwnd, rb.text.substr(lo, hi - lo));
            if (vk == 'X') RenameDeleteSelection(rb);
            break;
        case 'V':
            if (!ctrl) return;
            RenameInsert(rb, ReadClipboardText(hwnd));
            break;
        default:
            return; // typed characters arrive as WM_CHAR
    }
    RequestRepaint(PaintLayer::Static);
}

// Mouse while the rename box is open. Returns true (input is consumed).
static bool HandleRenameMouse(HWND hwnd, UINT message, POINT pt) {
    auto& rb = g_uiRenderer->Rename();
    using R = UIRenderer::RenameHit;
    const R hit = g_uiRenderer->HitTestRename((float)pt.x, (float)pt.y);
    switch (message) {
        case WM_MOUSEMOVE: {
            bool repaint = false;
            if (s_renameDragging) {
                const size_t c = g_uiRenderer->RenameCaretFromX((float)pt.x);
                if (c != rb.caret) { rb.caret = c; repaint = true; }
            }
            if (hit != rb.hover) { rb.hover = hit; repaint = true; }
            g_currentCursor = LoadCursor(nullptr, (hit == R::Field || s_renameDragging) ? IDC_IBEAM
                                                  : (hit == R::Ok || hit == R::Cancel) ? IDC_HAND : IDC_ARROW);
            SetCursor(g_currentCursor);
            if (repaint) RequestRepaint(PaintLayer::Static);
            return true;
        }
        case WM_LBUTTONDOWN:
            if (hit == R::Field) {
                rb.caret = g_uiRenderer->RenameCaretFromX((float)pt.x);
                if (!(GetKeyState(VK_SHIFT) & 0x8000)) rb.anchor = rb.caret;
                s_renameDragging = true;
                SetCapture(hwnd);
                RequestRepaint(PaintLayer::Static);
            } else if (hit == R::Ok) {
                CommitRename(hwnd);
            } else if (hit == R::Cancel) {
                CloseRenameBox();
            }
            return true;
        case WM_LBUTTONDBLCLK:
            if (hit == R::Field) {
                rb.anchor = 0;
                rb.caret = rb.text.size();
                RequestRepaint(PaintLayer::Static);
            }
            return true;
        default:
            return true;
    }
}

// ---------------------------------------------------------------- settings panel
static void SetAsDefaultViewer(HWND hwnd);

static void OpenSettingsPanel(HWND hwnd, bool open) {
    if (!g_uiRenderer) return;
    g_uiRenderer->SetSettingsOpen(open);
    RequestRepaint(PaintLayer::Static);
    (void)hwnd;
}

// The keyboard shortcuts page sits on top of Settings; closing it goes back there.
static void CloseSettingsSubPage() {
    if (!g_uiRenderer) return;
    g_uiRenderer->CloseSettingsSubPage();
    RequestRepaint(PaintLayer::Static);
}

static void ShowKeyboardHelp(bool open) {
    if (!g_uiRenderer) return;
    g_uiRenderer->SetKeyHelpOpen(open);
    RequestRepaint(PaintLayer::Static);
}

template <size_t N>
static float StepInList(float current, const float (&values)[N], int dir) {
    size_t idx = 0;
    float best = 1e9f;
    for (size_t i = 0; i < N; ++i) {
        const float d = fabsf(values[i] - current);
        if (d < best) { best = d; idx = i; }
    }
    idx = (idx + N + (dir < 0 ? N - 1 : 1)) % N;
    return values[idx];
}

static void ApplySettingsPanelClick(HWND hwnd, UIRenderer::SettingsHit hit) {
    using S = UIRenderer::SettingId;
    static constexpr float kFontSizes[] = { 10, 11, 12, 14, 16, 18, 20, 24 };
    static constexpr float kWindowSizes[] = { 50, 60, 70, 80, 90, 100 };
    static constexpr float kWheelSteps[] = { 5, 10, 15, 20, 25, 50 };
    const int dir = hit.dir == 0 ? 1 : hit.dir;
    bool themeOrFont = false;
    switch (hit.id) {
        case S::Close:
            if (g_uiRenderer->IsSettingsSubPageOpen()) CloseSettingsSubPage(); // back to Settings
            else OpenSettingsPanel(hwnd, false);
            return;
        case S::Help: ShowKeyboardHelp(true); return;
        case S::ReportBug:
            if (MessageBoxW(hwnd, L"Open a new issue on GitHub to report a bug?\n\nThis opens your web browser.",
                            L"Report a bug", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1) == IDOK) {
                ShellExecuteW(hwnd, L"open", L"https://github.com/Vortyne/QuickView-Lite/issues/new", nullptr, nullptr, SW_SHOWNORMAL);
            }
            return;
        case S::About:
            g_uiRenderer->SetAboutOpen(true);
            RequestRepaint(PaintLayer::Static);
            return;
        case S::LinkProject:
        case S::LinkUpstream:
            if (const wchar_t* url = UIRenderer::AboutLinkUrl(hit.id)) ShellExecuteW(hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
            return;
        case S::TabVisual:
        case S::TabBehaviour:
            g_uiRenderer->SetSettingsTab(hit.id == S::TabVisual ? 0 : 1);
            RequestRepaint(PaintLayer::Static);
            return;
        case S::InfoBarAlign:
            g_config.InfoBarAlign = hit.dir > 0 ? hit.dir - 1 : (g_config.InfoBarAlign + 1) % 3;
            break;
        case S::LightTheme: {
            const bool want = hit.dir < 0 ? false : hit.dir > 0 ? true : !g_config.LightTheme;
            if (want == g_config.LightTheme) return; // clicked the side already chosen
            g_config.LightTheme = want;
            themeOrFont = true;
            break;
        }
        case S::ShowInfoBar: g_config.ShowInfoBar = !g_config.ShowInfoBar; break;
        case S::DockInfoBar: g_config.InfoBarDocked = !g_config.InfoBarDocked; break;
        case S::Playback: g_config.ShowPlaybackControls = !g_config.ShowPlaybackControls; break;
        case S::ResizeWindow: g_config.ResizeWindowOnBrowseZoom = !g_config.ResizeWindowOnBrowseZoom; break;
        case S::SingleWindow: g_config.SingleWindow = !g_config.SingleWindow; break;
        case S::MaximizeFullscreen:
            g_config.MaximizeIsFullscreen = !g_config.MaximizeIsFullscreen;
            if (g_config.MaximizeIsFullscreen && IsZoomed(hwnd) && !g_isFullScreen) SetFullscreenMode(hwnd, true);
            break;
        case S::IncludeWebm:
        case S::IncludeMp4: {
            bool& flag = (hit.id == S::IncludeWebm) ? g_config.IncludeWebm : g_config.IncludeMp4;
            flag = !flag;
            QuickView::g_browseOptions = { g_config.IncludeWebm, g_config.IncludeMp4 };
            // Rebuild the folder list so the change shows in navigation right away.
            auto& pane = GetPaneContext(PaneSlot::Primary);
            if (!pane.path.empty()) pane.navigator.Initialize(pane.path, hwnd);
            break;
        }
        case S::ConfirmDelete: g_config.DeleteWithoutConfirm = !g_config.DeleteWithoutConfirm; break;
        case S::InfoBarFont:
            g_config.InfoBarFontSize = StepInList(g_config.InfoBarFontSize, kFontSizes, dir);
            themeOrFont = true;
            break;
        case S::WindowSize: g_config.WindowMaxSizePercent = StepInList(g_config.WindowMaxSizePercent, kWindowSizes, dir); break;
        case S::WheelStep: g_config.WheelZoomSpeed = StepInList(g_config.WheelZoomSpeed, kWheelSteps, dir); break;
        case S::DefaultViewer: SetAsDefaultViewer(hwnd); return;
        case S::EditIni: OpenSettingsFile(hwnd); return;
        default: return;
    }
    OnSettingsChanged(hwnd, themeOrFont);
}

// Routes mouse input while the panel is open. Returns true when consumed.
static bool HandleSettingsPanelMouse(HWND hwnd, UINT message, POINT pt) {
    if (IsRenameOpen()) return HandleRenameMouse(hwnd, message, pt);
    if (!g_uiRenderer || !g_uiRenderer->IsSettingsOpen()) return false;
    const auto hit = g_uiRenderer->HitTestSettings((float)pt.x, (float)pt.y);
    using S = UIRenderer::SettingId;
    switch (message) {
        case WM_MOUSEMOVE:
            if (g_uiRenderer->SetSettingsHover(hit)) RequestRepaint(PaintLayer::Static);
            g_currentCursor = LoadCursor(nullptr, (hit.id != S::None && hit.id != S::Panel) ? IDC_HAND : IDC_ARROW);
            SetCursor(g_currentCursor);
            return true;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: // fast repeated clicks on a stepper
            if (hit.id == S::None) { // click outside closes (the shortcuts page first)
                if (g_uiRenderer->IsSettingsSubPageOpen()) CloseSettingsSubPage();
                else OpenSettingsPanel(hwnd, false);
            }
            else ApplySettingsPanelClick(hwnd, hit);
            return true;
        default:
            return true; // everything else is blocked while the panel is open
    }
}

static LRESULT HandleWmCommand(HWND hwnd, WPARAM wParam, LPARAM /*lParam*/) {
    const std::wstring path = GetPaneContext(PaneSlot::Primary).path;
    switch (LOWORD(wParam)) {
        case IDM_OPEN_WITH:          OpenWithDialog(hwnd, path); break;
        case IDM_SHOW_IN_EXPLORER:   ShowInExplorer(path); break;
        case IDM_COPY_PATH:
            if (!path.empty() && CopyToClipboard(hwnd, path)) {
                g_osd.Show(hwnd, AppStrings::g.OSD_PathCopied, false);
            }
            break;
        case IDM_PROPERTIES:         ShowFileProperties(hwnd, path); break;
        case IDM_COPY_IMAGE:         CopyCurrentImageToClipboard(hwnd); break;
        case IDM_DELETE:             DeleteCurrentFile(hwnd); break;
        case IDM_SCALE_AUTO:         SetScalingMode(hwnd, ScalingMode::Auto); break;
        case IDM_SCALE_LINEAR:       SetScalingMode(hwnd, ScalingMode::Linear); break;
        case IDM_SCALE_NEAREST:      SetScalingMode(hwnd, ScalingMode::Nearest); break;
        case IDM_SCALE_CUBIC:        SetScalingMode(hwnd, ScalingMode::HighQualityCubic); break;
        case IDM_FULLSCREEN:
            SetFullscreenMode(hwnd, !g_isFullScreen);
            RequestRepaint(PaintLayer::All);
            break;
        case IDM_SET_DEFAULT_VIEWER: SetAsDefaultViewer(hwnd); break;
        case IDM_SETTINGS:           OpenSettingsPanel(hwnd, true); break;
        case IDM_SET_EDIT_INI:       OpenSettingsFile(hwnd); break;
        case IDM_RENAME:             OpenRenameBox(hwnd); break;
        case IDM_OPEN_FILE: {
            const std::wstring file = PickImageFile(hwnd);
            if (!file.empty()) OpenPathOrDirectory(hwnd, file);
            break;
        }
        case IDM_EXIT:               PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
        default: break;
    }
    return 0;
}

static void ExecuteHotkeyAction(HWND hwnd, HotkeyAction action) {
    switch (action) {
        case HotkeyAction::NavNext:          Navigate(hwnd, 1); break;
        case HotkeyAction::NavPrev:          Navigate(hwnd, -1); break;
        case HotkeyAction::NavFirst:         NavigateEdge(hwnd, false); break;
        case HotkeyAction::NavLast:          NavigateEdge(hwnd, true); break;
        case HotkeyAction::ZoomToggle:       ToggleZoom100Fit(hwnd); break;
        case HotkeyAction::Zoom100:          SetZoom100OrFit(hwnd, false); break;
        case HotkeyAction::ZoomFit:          SetZoom100OrFit(hwnd, true); break;
        case HotkeyAction::ZoomIn:
        case HotkeyAction::ZoomOut: {
            RECT rc; GetClientRect(hwnd, &rc);
            POINT center = { rc.right / 2, rc.bottom / 2 };
            ClientToScreen(hwnd, &center);
            ZoomAtCursor(hwnd, action == HotkeyAction::ZoomIn ? 1.0f : -1.0f, center);
            break;
        }
        case HotkeyAction::OpenFile:         HandleWmCommand(hwnd, IDM_OPEN_FILE, 0); break;
        case HotkeyAction::ToggleAnimation:  ToggleAnimationPlayback(hwnd); break;
        case HotkeyAction::AnimNextFrame:    HandleAnimFrameStep(hwnd, true); break;
        case HotkeyAction::AnimPrevFrame:    HandleAnimFrameStep(hwnd, false); break;
        case HotkeyAction::ToggleFullscreen: HandleWmCommand(hwnd, IDM_FULLSCREEN, 0); break;
        case HotkeyAction::DeleteFile:       HandleWmCommand(hwnd, IDM_DELETE, 0); break;
        case HotkeyAction::Rename: {
            HandleWmCommand(hwnd, IDM_RENAME, 0);
            // Drop the "r" this key press already queued, or it would land in the box.
            MSG m;
            while (PeekMessageW(&m, hwnd, WM_CHAR, WM_CHAR, PM_REMOVE)) {}
            break;
        }
        case HotkeyAction::CopyPixels:       HandleWmCommand(hwnd, IDM_COPY_IMAGE, 0); break;
        case HotkeyAction::CopyPath:         HandleWmCommand(hwnd, IDM_COPY_PATH, 0); break;
        case HotkeyAction::Properties:       HandleWmCommand(hwnd, IDM_PROPERTIES, 0); break;
        case HotkeyAction::Exit:
            PostMessageW(hwnd, WM_CLOSE, 0, 0); // also from fullscreen (F11 leaves fullscreen)
            break;
        default: break;
    }
}

static void PanBy(HWND hwnd, float dx, float dy) {
    auto& view = GetPaneContext(PaneSlot::Primary).view;
    view.PanX += dx;
    view.PanY += dy;
    RECT rc = GetEffectiveClientRect(hwnd);
    SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
    RequestRepaint(PaintLayer::Dynamic);
}

static void ZoomAtCursor(HWND hwnd, float wheelNotches, POINT screenPt) {
    if (!GetPaneContext(PaneSlot::Primary).resource) return;
    GetPaneContext(PaneSlot::Primary).view.IsInteracting = true;
    SetTimer(hwnd, IDT_INTERACTION, 150, nullptr);
    const float newTotalScale = CalculateTargetZoom(hwnd, wheelNotches, false);
    PerformSmartZoom(hwnd, newTotalScale, &screenPt, false, true);
}

// Guards minimized windows against immediate un-minimize on taskbar click activation bounce,
// while preserving fallback restore when Shell activates an iconic window without SC_RESTORE.
struct WindowMinimizeGuard {
    static constexpr ULONGLONG kMinimizeBounceSuppressionMs = 500;
    ULONGLONG lastMinimizeTick = 0;
    bool isMinimized = false;
    bool restorePostedSinceMinimize = false;
    bool explorerSyncPosted = false;

    void OnMinimizeStarted() {
        isMinimized = true;
        lastMinimizeTick = GetTickCount64();
        restorePostedSinceMinimize = false;
    }

    void OnRestored() {
        isMinimized = false;
        restorePostedSinceMinimize = false;
    }

    bool TryConsumeMinimizedActivateRestore(HWND hwnd) {
        if (!IsIconic(hwnd)) {
            OnRestored();
            return false;
        }
        if (!isMinimized) {
            OnMinimizeStarted();
            return false;
        }
        if (restorePostedSinceMinimize) {
            return false;
        }
        if (GetTickCount64() - lastMinimizeTick < kMinimizeBounceSuppressionMs) {
            return false;
        }
        restorePostedSinceMinimize = true;
        return true;
    }
};
static WindowMinimizeGuard s_windowMinimizeGuard;

// Left button: click/drag state machine. A drag pans when the image overflows
// the window; otherwise it moves the window.
enum class LeftDragMode { None, Pending, Pan, Scrub, HoldStep };
static bool s_holdStepForward = true;
static constexpr UINT kFrameRepeatDelayMs = 400; // before a held step button starts repeating
static constexpr UINT kFrameRepeatRateMs = 60;   // while it repeats
static LeftDragMode s_leftDrag = LeftDragMode::None;
static bool s_scrubWasPlaying = false;

static void ScrubToClientX(HWND hwnd, int x) {
    if (!g_uiRenderer) return;
    const auto& res = GetPaneContext(PaneSlot::Primary).resource;
    if (!res.animator) return;
    const uint32_t total = res.animator->GetTotalFrames();
    if (total <= 1) return;
    const float frac = g_uiRenderer->PlaybackTrackFraction((float)x);
    const uint32_t target = (std::min)(total - 1, (uint32_t)std::lround(frac * (float)(total - 1)));
    if (target != res.frameMeta.index) SeekAnimationToFrame(hwnd, target);
}

// Returns true when the click was on the playback controls.
static bool HandlePlaybackClick(HWND hwnd, POINT pt) {
    if (!g_uiRenderer) return false;
    using H = UIRenderer::PlaybackHit;
    const H hit = g_uiRenderer->HitTestPlayback((float)pt.x, (float)pt.y);
    switch (hit) {
        case H::None: return false;
        case H::Prev:
        case H::Next:
            s_holdStepForward = (hit == H::Next);
            HandleAnimFrameStep(hwnd, s_holdStepForward);
            s_leftDrag = LeftDragMode::HoldStep;
            SetCapture(hwnd);
            SetTimer(hwnd, IDT_FRAME_REPEAT, kFrameRepeatDelayMs, nullptr);
            return true;
        case H::PlayPause: ToggleAnimationPlayback(hwnd); return true;
        case H::Track:
            // Hold playback while scrubbing; it resumes on release.
            s_scrubWasPlaying = g_animPlaying;
            if (g_animPlaying) { g_animPlaying = false; KillTimer(hwnd, IDT_ANIMATION); }
            s_leftDrag = LeftDragMode::Scrub;
            SetCapture(hwnd);
            ScrubToClientX(hwnd, pt.x);
            return true;
        default: return true; // bar background: swallow (no pan / window drag)
    }
}

static void EndScrub(HWND hwnd) {
    if (s_leftDrag == LeftDragMode::HoldStep) {
        KillTimer(hwnd, IDT_FRAME_REPEAT);
        s_leftDrag = LeftDragMode::None;
        return;
    }
    if (s_leftDrag != LeftDragMode::Scrub) return;
    s_leftDrag = LeftDragMode::None;
    if (s_scrubWasPlaying) {
        g_animPlaying = true;
        SyncAnimationPlaybackTimers(hwnd);
    }
    s_scrubWasPlaying = false;
    RequestRepaint(PaintLayer::Static);
}
static POINT s_leftDownPt = {};
static bool s_mouseTracking = false;

static void BeginWindowDrag(HWND hwnd) {
    if (g_isFullScreen || IsZoomed(hwnd)) return;
    ReleaseCapture();
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
}

// Windows keeps the pre-snap size as a docked window's "normal" placement, so leaving
// maximize or fullscreen would undock it. Remember the docked rect and go back to it.
struct DockMemory {
    RECT rect{};          // last plain-window rect (screen coordinates)
    bool docked = false;  // rect differs from the placement's normal rect: snapped/arranged
    bool wasBig = false;  // maximized or fullscreen at the last position change
    bool pending = false; // WM_RESTORE_DOCK posted, not yet handled
};
static DockMemory s_dock;

static bool IsWindowArranged(HWND hwnd, const RECT& windowRect) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return false;
    RECT normal = wp.rcNormalPosition; // workspace coordinates
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromRect(&normal, MONITOR_DEFAULTTONEAREST), &mi)) {
        OffsetRect(&normal, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
    }
    return !EqualRect(&normal, &windowRect);
}

static void TrackDockOnPositionChange(HWND hwnd) {
    if (IsIconic(hwnd) || !IsWindowVisible(hwnd)) return;
    const bool big = IsZoomed(hwnd) || g_isFullScreen;
    if (!big && s_dock.wasBig) {
        // Just left maximize/fullscreen. A drag out of maximize keeps where the user drops it.
        if (s_dock.docked && !g_isInSizeMove && !s_dock.pending) {
            s_dock.pending = true;
            PostMessageW(hwnd, WM_RESTORE_DOCK, 0, 0);
        }
    } else if (!big && !s_dock.pending) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            s_dock.rect = rc;
            s_dock.docked = IsWindowArranged(hwnd, rc);
        }
    }
    s_dock.wasBig = big;
}

static void RestoreDockedRect(HWND hwnd) {
    s_dock.pending = false;
    if (!s_dock.docked || g_isInSizeMove || IsIconic(hwnd) || IsZoomed(hwnd) || g_isFullScreen) return;
    RECT now{};
    GetWindowRect(hwnd, &now);
    // Only on the same monitor: a maximized window moved to another screen restores there.
    if (MonitorFromRect(&s_dock.rect, MONITOR_DEFAULTTONULL) != MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) return;
    if (EqualRect(&now, &s_dock.rect)) return;
    const RECT r = s_dock.rect;
    SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static void SaveLastWindowPlacement(HWND hwnd) {
    if (IsIconic(hwnd)) return;
    AcquireSRWLockExclusive(&s_iniPersistenceLock);
    const std::wstring iniPath = ResolveSaveIniPath();
    const wchar_t* ini = iniPath.c_str();

    const bool maximized = g_isFullScreen
        ? (g_savedWindowPlacement.showCmd == SW_SHOWMAXIMIZED)
        : (IsZoomed(hwnd) != 0);
    WritePrivateProfileStringW(L"View", L"LastWindowWasFullscreen", g_isFullScreen ? L"1" : L"0", ini);
    WritePrivateProfileStringW(L"View", L"LastWindowWasMaximized", maximized ? L"1" : L"0", ini);

    auto writeWindowBounds = [&](int x, int y, int w, int h) {
        wchar_t buf[32];
        swprintf_s(buf, L"%d", w); WritePrivateProfileStringW(L"View", L"LastWindowW", buf, ini);
        swprintf_s(buf, L"%d", h); WritePrivateProfileStringW(L"View", L"LastWindowH", buf, ini);
        swprintf_s(buf, L"%d", x); WritePrivateProfileStringW(L"View", L"LastWindowX", buf, ini);
        swprintf_s(buf, L"%d", y); WritePrivateProfileStringW(L"View", L"LastWindowY", buf, ini);
    };
    auto writeNormalPlacementBounds = [&](const WINDOWPLACEMENT& wp, HMONITOR hMon) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            const int w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
            const int h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
            const int x = wp.rcNormalPosition.left + (mi.rcWork.left - mi.rcMonitor.left);
            const int y = wp.rcNormalPosition.top + (mi.rcWork.top - mi.rcMonitor.top);
            writeWindowBounds(x, y, w, h);
        }
    };

    if (g_isFullScreen) {
        if (g_savedWindowPlacement.length == sizeof(WINDOWPLACEMENT)) {
            HMONITOR hMon = MonitorFromRect(&g_savedWindowPlacement.rcNormalPosition, MONITOR_DEFAULTTONEAREST);
            writeNormalPlacementBounds(g_savedWindowPlacement, hMon);
        }
    } else if (maximized) {
        WINDOWPLACEMENT wp = {};
        wp.length = sizeof(WINDOWPLACEMENT);
        if (GetWindowPlacement(hwnd, &wp)) {
            writeNormalPlacementBounds(wp, MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY));
        }
    } else {
        RECT rc;
        if (GetWindowRect(hwnd, &rc)) {
            writeWindowBounds(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
        }
    }
    ReleaseSRWLockExclusive(&s_iniPersistenceLock);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT) {
        SetCursor(g_currentCursor ? g_currentCursor : LoadCursor(nullptr, IDC_ARROW));
        return TRUE;
    }

    switch (message) {
    case WM_ACTIVATE:
        SyncWindowDwmFrameAttributes(hwnd, (LOWORD(wParam) != WA_INACTIVE) ? 1 : 0);
        if (LOWORD(wParam) != WA_INACTIVE) {
            g_hasBeenForeground = true;
            if (IsIconic(hwnd)) {
                if (s_windowMinimizeGuard.TryConsumeMinimizedActivateRestore(hwnd)) {
                    PostMessageW(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
                }
            } else {
                s_windowMinimizeGuard.OnRestored();
                if (!s_windowMinimizeGuard.explorerSyncPosted) {
                    // Defer cross-process Explorer COM sync out of WM_ACTIVATE (STA re-entrancy).
                    s_windowMinimizeGuard.explorerSyncPosted = true;
                    PostMessageW(hwnd, WM_DEFERRED_EXPLORER_SYNC, 0, 0);
                }
            }
        } else if (g_hasBeenForeground) {
            // User switched away -> do not hand focus back to the desktop on close.
            g_restoreDesktopOnCleanExit = false;
        }
        break;

    case WM_CREATE: {
        if (!g_config.LastRegisteredPath.empty()) {
            SetTimer(hwnd, TIMER_ID_REGISTRY_CHECK, 1000, nullptr);
        }
        MARGINS margins = { 0, 0, 0, 1 };
        DwmExtendFrameIntoClientArea(hwnd, &margins);
        ApplyWindowTheme(hwnd);
        return 0;
    }

    case WM_ENTERSIZEMOVE: {
        g_isInSizeMove = true;
        // Maintain absolute scale during resize if a manual zoom is active.
        if (GetPaneContext(PaneSlot::Primary).resource) {
            VisualState vs = GetVisualState();
            if (vs.VisualSize.width > 0 && vs.VisualSize.height > 0) {
                RECT rc = GetEffectiveClientRect(hwnd);
                const float winW = (float)rc.right;
                const float winH = (float)rc.bottom;
                const float baseFit = ComputeEffectiveBaseFitScale(vs, winW, winH);
                const float zoom = GetPaneContext(PaneSlot::Primary).view.Zoom;

                s_resizeInitialWinW = winW;
                s_resizeInitialWinH = winH;
                s_resizeInitialAbsoluteScale = baseFit * zoom;
                s_maintainAbsoluteScale = (fabsf(zoom - 1.0f) > 0.001f);
                s_resizeStartedWithBorders = (zoom < 0.999f);

                // [Border Snap] 100% snap state
                s_resizeSnapLocked = false;
                s_resizePrevTotalScale = s_resizeInitialAbsoluteScale;
                s_resizeSnapTarget = 1.0f;
                const auto& meta = GetPaneContext(PaneSlot::Primary).metadata;
                if (meta.Width > 0) {
                    const float origW = (float)(vs.IsRotated90 ? meta.Height : meta.Width);
                    if (origW > 0) s_resizeSnapTarget = origW / vs.VisualSize.width;
                }
            }
        } else {
            s_maintainAbsoluteScale = false;
        }
        return 0;
    }

    case WM_EXITSIZEMOVE: {
        if (g_compEngine && g_compEngine->IsInitialized()) {
            RECT rc = GetEffectiveClientRect(hwnd);
            // Sync once more while g_isInSizeMove is true to finalize absolute scale.
            SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
            g_isInSizeMove = false;
            if (!g_isLoading) {
                TryUpgradeBitmapSurface(hwnd);
                SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
            }
            g_compEngine->Commit();
        } else {
            g_isInSizeMove = false;
        }
        s_maintainAbsoluteScale = false;
        s_resizeSnapLocked = false;
        return 0;
    }

    case WM_DISPLAYCHANGE:
        QuickView::DisplayColorInfo::InvalidateHardwareCache();
        RefreshDisplayColorPipeline(hwnd, true);
        RequestRepaint(PaintLayer::All);
        break;

    case WM_NCCALCSIZE:
        if (wParam && !IsIconic(hwnd)) {
            if (IsZoomed(hwnd)) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                // Clamp maximized client bounds to the work area so the off-screen
                // thick-frame overhang does not spill onto the taskbar.
                ClampMaximizedClientRect(params->rgrc[0], params->rgrc[0]);
            }
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1; // DComp draws everything

    case WM_APP + 1: {
        auto handle = std::coroutine_handle<>::from_address((void*)lParam);
        handle.resume();
        return 0;
    }

    case WM_APP + 4: // WM_DEFERRED_REPAINT
        if (!QuickView::UI::Menu::GeekContextMenu::IsMenuOpen()) {
            ::InvalidateRect(hwnd, nullptr, FALSE);
            SyncDecodeProgressTimer(hwnd);
        }
        return 0;

    case WM_ENGINE_EVENT:
        ProcessEngineEvents(hwnd);
        return 0;

    case WM_DEFERRED_BOOT_HYDRATE:
        EnsureBootHydrated(hwnd);
        return 0;

    case WM_FIT_INFO_BAR: {
        if (g_isFullScreen || IsZoomed(hwnd) || IsIconic(hwnd) || !g_config.ResizeWindowOnBrowseZoom) return 0;
        RECT rcClient{}, rcWindow{};
        GetClientRect(hwnd, &rcClient);
        GetWindowRect(hwnd, &rcWindow);
        const int needW = (int)std::ceil(GetMinWindowWidth());
        if (rcClient.right >= needW) return 0;
        const RECT bounds = GetWindowExpansionBounds(hwnd);
        const RECT target = ExpandWindowRectToTargetWithinBounds(rcWindow, needW, rcClient.bottom, bounds);
        SetWindowPos(hwnd, nullptr, target.left, target.top, target.right - target.left, target.bottom - target.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_NAVIGATOR_DIR_CHANGED: {
        // The folder scan / Explorer bind finished, or the folder changed on disk.
        auto& nav = GetPaneContext(PaneSlot::Primary).navigator;
        const size_t oldCount = nav.Count();
        const int oldIndex = nav.Index();
        if (wParam == NAVIGATOR_EXPLORER_REFRESH) {
            nav.RefreshExplorerCount();
        } else {
            nav.ApplyPendingScanResult();
        }
        if (nav.Count() != oldCount || nav.Index() != oldIndex) {
            RequestRepaint(PaintLayer::Static | PaintLayer::Dynamic);
            if (g_pImageEngine && nav.Index() >= 0) {
                g_pImageEngine->UpdateView(nav.Index(), QuickView::BrowseDirection::IDLE);
            }
        }
        return 0;
    }

    case WM_DEFERRED_EXPLORER_SYNC:
        s_windowMinimizeGuard.explorerSyncPosted = false;
        if (!IsIconic(hwnd) && GetActiveWindow() == hwnd) {
            GetPaneContext(PaneSlot::Primary).navigator.SyncWithExplorer();
        }
        return 0;

    case WM_BOOT_FRAME_READY: {
        if (g_waitingBootFrame) {
            g_waitingBootFrame = false;
            std::wstring targetPath = g_imagePath;
            if (targetPath.empty()) {
                targetPath = QuickView::BootPreloader::Instance().GetPath();
            }
            if (!targetPath.empty() && !TryPresentBootPreloadedFrame(hwnd, targetPath)) {
                // Presentation failed or image is Titan: fall back to the standard pipeline.
                QuickView::BootPreloader::Instance().Cancel();
                if (OpenPathOrDirectory(hwnd, targetPath)) {
                    PostMessageW(hwnd, WM_ENGINE_EVENT, 0, 0);
                }
            }
        }
        return 0;
    }

    case WM_TIMER: {
        if (wParam == IDT_FRAME_REPEAT) {
            if (s_leftDrag == LeftDragMode::HoldStep && (GetKeyState(VK_LBUTTON) & 0x8000)) {
                HandleAnimFrameStep(hwnd, s_holdStepForward);
                SetTimer(hwnd, IDT_FRAME_REPEAT, kFrameRepeatRateMs, nullptr);
            } else {
                KillTimer(hwnd, IDT_FRAME_REPEAT);
                if (s_leftDrag == LeftDragMode::HoldStep) s_leftDrag = LeftDragMode::None;
            }
            return 0;
        }
        if (wParam == TIMER_ID_STARTUP_SHOW) {
            KillTimer(hwnd, TIMER_ID_STARTUP_SHOW);
            if (!IsWindowVisible(hwnd)) {
                // Commit the themed background so the window never reveals a blank OS surface.
                RECT rc = GetEffectiveClientRect(hwnd);
                if (g_compEngine && g_compEngine->IsInitialized()) {
                    SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
                }
                if (g_uiRenderer) g_uiRenderer->Render(hwnd, 0.016f);
                if (g_compEngine) g_compEngine->Commit();
                ShowInitialWindow(hwnd);
            }
            if (g_isBootingWithImage) {
                g_isBootingWithImage = false;
                EnsureBootHydrated(hwnd);
            }
            return 0;
        }
        if (wParam == TIMER_ID_RESTORE_DWM_TRANSITIONS) {
            KillTimer(hwnd, TIMER_ID_RESTORE_DWM_TRANSITIONS);
            g_startupDwmTransitionSuppressed = false;
            SyncWindowDwmTransitions(hwnd);
            return 0;
        }
        if (wParam == TIMER_ID_REGISTRY_CHECK) {
            KillTimer(hwnd, TIMER_ID_REGISTRY_CHECK);
            RepairAssociationsIfMoved();
            return 0;
        }
        if (wParam == IDT_ANIMATION) {
            auto& primaryPane = GetPaneContext(PaneSlot::Primary);
            if (!g_animPlaying || !primaryPane.resource.animator) {
                KillTimer(hwnd, IDT_ANIMATION);
                return 0;
            }
            std::shared_ptr<QuickView::RawImageFrame> nextFrame;
            {
                std::lock_guard<std::mutex> lock(g_animatorMutex);
                nextFrame = primaryPane.resource.animator->GetNextFrame();
                if (!nextFrame || !nextFrame->pixels) {
                    nextFrame = primaryPane.resource.animator->SeekToFrame(0); // loop
                }
            }
            if (nextFrame && nextFrame->pixels) {
                ComPtr<ID2D1Bitmap> newBitmap;
                if (SUCCEEDED(UploadFrameForSlot(hwnd, PaneSlot::Primary, *nextFrame, &newBitmap)) && newBitmap) {
                    primaryPane.resource.bitmap = newBitmap;
                    primaryPane.resource.frameMeta = nextFrame->frameMeta;
                    ScheduleNextAnimationFrame(hwnd, primaryPane.resource.frameMeta.delayMs, false);
                    // Update the surface now; the DComp commit happens in OnPaint.
                    RenderImageToDComp(hwnd, primaryPane.resource, true);
                    RequestRepaint(PaintLayer::Image | PaintLayer::Static);
                }
            } else {
                KillTimer(hwnd, IDT_ANIMATION);
                g_animPlaying = false;
            }
            return 0;
        }
        if (wParam == IDT_INTERACTION) {
            KillTimer(hwnd, IDT_INTERACTION);
            GetPaneContext(PaneSlot::Primary).view.IsInteracting = false;
            TryUpgradeBitmapSurface(hwnd);
            RECT rcIdle = GetEffectiveClientRect(hwnd);
            if (rcIdle.right > 0) {
                SyncDCompState(hwnd, (float)rcIdle.right, (float)rcIdle.bottom, false);
            }
            RequestRepaint(PaintLayer::Image); // HQ interpolation redraw
            return 0;
        }
        if (wParam == 994) { // OSD fade heartbeat
            RequestRepaint(PaintLayer::Dynamic);
            if (!g_osd.IsVisible()) KillTimer(hwnd, 994);
            return 0;
        }
        if (wParam == 995) { // decode progress line
            if (QuickView::UI::Menu::GeekContextMenu::IsMenuOpen()) {
                SyncDecodeProgressTimer(hwnd);
                return 0;
            }
            if (g_uiRenderer && g_imageEngine) {
                const auto s = g_imageEngine->GetTelemetry(false);
                if (!g_uiRenderer->RenderDecodeProgressOnly(hwnd, s)) {
                    RequestRepaint(PaintLayer::Dynamic);
                }
            }
            SyncDecodeProgressTimer(hwnd);
            return 0;
        }
        return 0;
    }

    case WM_GETMINMAXINFO: {
        LRESULT res = DefWindowProcW(hwnd, message, wParam, lParam);
        MINMAXINFO* pMMI = reinterpret_cast<MINMAXINFO*>(lParam);
        pMMI->ptMinTrackSize.x = (int)std::lround(GetMinWindowWidth());
        pMMI->ptMinTrackSize.y = (int)std::lround(GetMinWindowHeight());
        return res;
    }

    case WM_NCHITTEST: {
        if (g_isFullScreen || IsZoomed(hwnd)) return HTCLIENT;
        LRESULT hit = DefWindowProcW(hwnd, message, wParam, lParam);
        if (hit != HTCLIENT) return hit;

        POINT pt = { (short)LOWORD(lParam), (short)HIWORD(lParam) };
        RECT rc; GetWindowRect(hwnd, &rc);
        const int border = 8;
        // The window buttons sit flush in the top-right corner: over them, a click is a
        // button press rather than a resize, except in the corner square itself.
        {
            POINT cp = pt;
            ScreenToClient(hwnd, &cp);
            const bool inCorner = pt.y < rc.top + border && pt.x > rc.right - border;
            if (!inCorner && HitTestWindowControlButton(cp) != -1) return HTCLIENT;
        }
        if (pt.y < rc.top + border) {
            if (pt.x < rc.left + border) return HTTOPLEFT;
            if (pt.x > rc.right - border) return HTTOPRIGHT;
            return HTTOP;
        }
        if (pt.y > rc.bottom - border) {
            if (pt.x < rc.left + border) return HTBOTTOMLEFT;
            if (pt.x > rc.right - border) return HTBOTTOMRIGHT;
            return HTBOTTOM;
        }
        if (pt.x < rc.left + border) return HTLEFT;
        if (pt.x > rc.right - border) return HTRIGHT;
        return HTCLIENT;
    }

    case WM_SIZING: {
        // [Border Snap] Snap the window rect to 100% image scale during edge drag.
        if (!GetPaneContext(PaneSlot::Primary).resource) break;
        if (s_maintainAbsoluteScale) break;

        RECT* pRect = (RECT*)lParam;
        RECT rcWin, rcClient;
        GetWindowRect(hwnd, &rcWin);
        GetClientRect(hwnd, &rcClient);
        const int borderW = (rcWin.right - rcWin.left) - rcClient.right;
        const int borderH = (rcWin.bottom - rcWin.top) - rcClient.bottom;
        const int proposedClientW = (pRect->right - pRect->left) - borderW;
        const int proposedClientH = (pRect->bottom - pRect->top) - borderH;
        if (proposedClientW <= 0 || proposedClientH <= 0) break;

        VisualState vs = GetVisualState();
        if (vs.VisualSize.width <= 0 || vs.VisualSize.height <= 0) break;

        const float scaleW = (float)proposedClientW / vs.VisualSize.width;
        const float scaleH = (float)proposedClientH / vs.VisualSize.height;
        const float proposedTotalScale = std::min(scaleW, scaleH);
        const bool widthConstrains = (scaleW <= scaleH);

        const float SNAP_THRESHOLD = 0.05f * s_resizeSnapTarget;
        const float ESCAPE_THRESHOLD = 0.08f * s_resizeSnapTarget;

        if (s_resizeSnapLocked && fabsf(proposedTotalScale - s_resizeSnapTarget) > ESCAPE_THRESHOLD) {
            s_resizeSnapLocked = false;
        }
        if (!s_resizeSnapLocked) {
            const bool crossed =
                (s_resizePrevTotalScale < s_resizeSnapTarget && proposedTotalScale > s_resizeSnapTarget) ||
                (s_resizePrevTotalScale > s_resizeSnapTarget && proposedTotalScale < s_resizeSnapTarget);
            if (crossed || fabsf(proposedTotalScale - s_resizeSnapTarget) < SNAP_THRESHOLD) {
                s_resizeSnapLocked = true;
            }
        }

        if (s_resizeSnapLocked) {
            const bool dragAffectsW = (wParam == WMSZ_LEFT || wParam == WMSZ_RIGHT ||
                                       wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT ||
                                       wParam == WMSZ_BOTTOMLEFT || wParam == WMSZ_BOTTOMRIGHT);
            const bool dragAffectsH = (wParam == WMSZ_TOP || wParam == WMSZ_BOTTOM ||
                                       wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT ||
                                       wParam == WMSZ_BOTTOMLEFT || wParam == WMSZ_BOTTOMRIGHT);
            bool snapped = false;
            if (widthConstrains && dragAffectsW) {
                const int targetWinW = (int)(vs.VisualSize.width * s_resizeSnapTarget) + borderW;
                if (wParam == WMSZ_LEFT || wParam == WMSZ_TOPLEFT || wParam == WMSZ_BOTTOMLEFT)
                    pRect->left = pRect->right - targetWinW;
                else
                    pRect->right = pRect->left + targetWinW;
                snapped = true;
            } else if (!widthConstrains && dragAffectsH) {
                const int targetWinH = (int)(vs.VisualSize.height * s_resizeSnapTarget) + borderH;
                if (wParam == WMSZ_TOP || wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT)
                    pRect->top = pRect->bottom - targetWinH;
                else
                    pRect->bottom = pRect->top + targetWinH;
                snapped = true;
            }
            if (!snapped) s_resizeSnapLocked = false;
        }

        s_resizePrevTotalScale = s_resizeSnapLocked ? s_resizeSnapTarget : proposedTotalScale;
        return TRUE;
    }

    case WM_SIZE: {
        static bool s_wasMinimized = false;
        static bool s_wasMaximized = false;
        if (wParam == SIZE_MAXIMIZED || wParam == SIZE_RESTORED) {
            SyncWindowDwmFrameAttributes(hwnd);
        }
        if (wParam == SIZE_MAXIMIZED && g_config.MaximizeIsFullscreen && !g_isFullScreen) {
            PostMessageW(hwnd, WM_MAX_TO_FULLSCREEN, 0, 0);
        }
        if (wParam == SIZE_MINIMIZED) {
            s_wasMinimized = true;
            s_windowMinimizeGuard.OnMinimizeStarted();
            return 0;
        }

        s_windowMinimizeGuard.OnRestored();
        OnResize(hwnd, LOWORD(lParam), HIWORD(lParam));
        const bool deferZoomResizeSync = g_deferProgrammaticZoomResizeSync;

        // Windows 10 DComp restore: force a redraw after being minimized.
        bool forceCommit = false;
        if (s_wasMinimized) {
            RequestRepaint(PaintLayer::All);
            forceCommit = true;
            s_wasMinimized = false;
        }

        const bool isMaximized = IsZoomed(hwnd) || g_isFullScreen;
        if (!isMaximized && s_wasMaximized) {
            RequestRepaint(PaintLayer::All);
        } else if (isMaximized && !s_wasMaximized) {
            ApplyFullScreenZoomMode(hwnd);
            // A 100% view on a larger viewport may need a bigger backing surface right away.
            if (!g_isLoading) TryUpgradeBitmapSurface(hwnd);
        }
        s_wasMaximized = isMaximized;

        if (!deferZoomResizeSync) {
            g_programmaticResize = false;
            RECT rc = GetEffectiveClientRect(hwnd);
            SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
        }

        if (g_isInSizeMove && GetPaneContext(PaneSlot::Primary).resource) {
            ShowZoomOsd(hwnd, GetCurrentTotalScale(hwnd));
        }

        // Fit stage: screen dimensions drive decode-to-scale.
        g_runtime.screenWidth = LOWORD(lParam);
        g_runtime.screenHeight = HIWORD(lParam);
        if (g_imageEngine) g_imageEngine->UpdateConfig(g_runtime);

        // Paint synchronously so the resized frame is presented atomically (no blank flicker).
        // Programmatic zoom resizes commit themselves after SetWindowPos.
        if (!deferZoomResizeSync) {
            if (LOWORD(lParam) > 0 && HIWORD(lParam) > 0) {
                OnPaint(hwnd);
            } else if (forceCommit && g_compEngine) {
                g_compEngine->Commit();
            }
        }
        return 0;
    }

    case WM_DPICHANGED: {
        QuickView::DisplayColorInfo::InvalidateHardwareCache();
        RefreshWindowDpi(hwnd, LOWORD(wParam));
        RECT* pNewRect = (RECT*)lParam;
        SetWindowPos(hwnd, nullptr, pNewRect->left, pNewRect->top,
                     pNewRect->right - pNewRect->left, pNewRect->bottom - pNewRect->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        RefreshDisplayColorPipeline(hwnd, false);
        RequestRepaint(PaintLayer::Static);
        return 0;
    }

    case WM_CLOSE:
        SaveLastWindowPlacement(hwnd);
        HandoverFocusOnClose(hwnd);
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        ResetWindowDwmFrameCache(hwnd);
        DestroyWindowIcons(hwnd);
        PostQuitMessage(0);
        return 0;

    case WM_PAINT:
        OnPaint(hwnd);
        return 0;

    // ---------------------------------------------------------------- mouse
    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (IsModalPanelOpen()) {
            const int ctrlHover = HitTestWindowControlButton(pt);
            if (ctrlHover != g_winCtrlHoverState) {
                g_winCtrlHoverState = ctrlHover;
                g_uiRenderer->SetWindowControlHover(ctrlHover);
                RequestRepaint(PaintLayer::Static);
            }
            if (ctrlHover == -1) {
                HandleSettingsPanelMouse(hwnd, message, pt);
                return 0;
            }
        }
        if (!s_mouseTracking) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            s_mouseTracking = true;
            if (g_uiRenderer) g_uiRenderer->SetControlsVisible(true);
        }

        if (s_leftDrag == LeftDragMode::Pending && (wParam & MK_LBUTTON)) {
            const int dragCx = GetSystemMetrics(SM_CXDRAG);
            const int dragCy = GetSystemMetrics(SM_CYDRAG);
            if (abs(pt.x - s_leftDownPt.x) > dragCx || abs(pt.y - s_leftDownPt.y) > dragCy) {
                if (CanPan(hwnd)) {
                    s_leftDrag = LeftDragMode::Pan;
                    auto& view = GetPaneContext(PaneSlot::Primary).view;
                    view.IsDragging = true;
                    view.IsInteracting = true;
                    view.LastMousePos = s_leftDownPt;
                    g_currentCursor = LoadCursor(nullptr, IDC_SIZEALL);
                    SetCursor(g_currentCursor);
                } else {
                    s_leftDrag = LeftDragMode::None;
                    BeginWindowDrag(hwnd);
                    return 0;
                }
            }
        }

        if (s_leftDrag == LeftDragMode::Scrub) {
            ScrubToClientX(hwnd, pt.x);
            return 0;
        }

        if (s_leftDrag == LeftDragMode::Pan) {
            auto& view = GetPaneContext(PaneSlot::Primary).view;
            const float dx = (float)(pt.x - view.LastMousePos.x);
            const float dy = (float)(pt.y - view.LastMousePos.y);
            view.LastMousePos = pt;
            PanBy(hwnd, dx, dy);
            return 0;
        }

        // Hover feedback for window controls and the welcome buttons.
        const int ctrlHover = HitTestWindowControlButton(pt);
        if (ctrlHover != g_winCtrlHoverState) {
            g_winCtrlHoverState = ctrlHover;
            if (g_uiRenderer) g_uiRenderer->SetWindowControlHover(ctrlHover);
            RequestRepaint(PaintLayer::Static);
        }
        if (g_uiRenderer) {
            g_uiRenderer->UpdateHoverState(pt);
            const auto hit = g_uiRenderer->HitTest((float)pt.x, (float)pt.y);
            const auto playHit = g_uiRenderer->HitTestPlayback((float)pt.x, (float)pt.y);
            const bool overPlayback = playHit > UIRenderer::PlaybackHit::Bar;
            if (g_uiRenderer->SetAudioIconHover(playHit == UIRenderer::PlaybackHit::Audio)) RequestRepaint(PaintLayer::Static);
            g_currentCursor = LoadCursor(nullptr, (hit.type != UIHitResult::None || overPlayback) ? IDC_HAND : IDC_ARROW);
        }
        SetCursor(g_currentCursor);
        return 0;
    }

    case WM_MOUSELEAVE:
        s_mouseTracking = false;
        g_winCtrlHoverState = -1;
        if (g_uiRenderer) {
            g_uiRenderer->SetWindowControlHover(-1);
            g_uiRenderer->SetControlsVisible(false);
            g_uiRenderer->UpdateHoverState(POINT{ -1, -1 });
            g_uiRenderer->SetAudioIconHover(false);
        }
        RequestRepaint(PaintLayer::Static);
        return 0;

    case WM_LBUTTONDOWN: {
        EnsureBootHydrated(hwnd);
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int ctrl = HitTestWindowControlButton(pt);
        if (ctrl != -1) {
            g_winCtrlPressedState = ctrl;
            SetCapture(hwnd);
            return 0;
        }
        if (HandleSettingsPanelMouse(hwnd, message, pt)) return 0;
        if (g_uiRenderer) {
            const auto hit = g_uiRenderer->HitTest((float)pt.x, (float)pt.y);
            if (hit.type == UIHitResult::WelcomeOpenFile) {
                const std::wstring file = PickImageFile(hwnd);
                if (!file.empty()) OpenPathOrDirectory(hwnd, file);
                return 0;
            }
            if (hit.type == UIHitResult::WelcomeOpenFolder) {
                const std::wstring folder = PickFolder(hwnd, L"");
                if (!folder.empty()) OpenPathOrDirectory(hwnd, folder);
                return 0;
            }
        }
        if (HandlePlaybackClick(hwnd, pt)) return 0;
        s_leftDrag = LeftDragMode::Pending;
        s_leftDownPt = pt;
        SetCapture(hwnd);
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (s_renameDragging) {
            s_renameDragging = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (g_winCtrlPressedState != -1) {
            const int pressed = g_winCtrlPressedState;
            g_winCtrlPressedState = -1;
            ReleaseCapture();
            if (HitTestWindowControlButton(pt) == pressed) {
                ExecuteWindowControlButton(hwnd, pressed);
            }
            return 0;
        }
        if (s_leftDrag == LeftDragMode::Scrub || s_leftDrag == LeftDragMode::HoldStep) {
            EndScrub(hwnd);
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (s_leftDrag == LeftDragMode::Pan) {
            auto& view = GetPaneContext(PaneSlot::Primary).view;
            view.IsDragging = false;
            SetTimer(hwnd, IDT_INTERACTION, 150, nullptr);
            g_currentCursor = LoadCursor(nullptr, IDC_ARROW);
            SetCursor(g_currentCursor);
        }
        s_leftDrag = LeftDragMode::None;
        if (GetCapture() == hwnd) ReleaseCapture();
        return 0;
    }

    case WM_CAPTURECHANGED:
        EndScrub(hwnd);
        if (s_leftDrag == LeftDragMode::Pan) {
            GetPaneContext(PaneSlot::Primary).view.IsDragging = false;
            SetTimer(hwnd, IDT_INTERACTION, 150, nullptr);
            g_currentCursor = LoadCursor(nullptr, IDC_ARROW);
        }
        s_leftDrag = LeftDragMode::None;
        g_winCtrlPressedState = -1;
        return 0;

    case WM_LBUTTONDBLCLK: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (HitTestWindowControlButton(pt) != -1) return 0;
        if (HandleSettingsPanelMouse(hwnd, message, pt)) return 0;
        if (HandlePlaybackClick(hwnd, pt)) return 0;
        if (GetPaneContext(PaneSlot::Primary).resource) {
            HandleWmCommand(hwnd, IDM_FULLSCREEN, 0);
        }
        return 0;
    }

    case WM_MBUTTONDOWN:
        if (IsModalPanelOpen()) return 0;
        BeginWindowDrag(hwnd);
        return 0;

    case WM_RBUTTONUP: {
        if (IsModalPanelOpen()) return 0;
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &pt);
        ShowContextMenu(hwnd, pt, !GetPaneContext(PaneSlot::Primary).path.empty(), g_isFullScreen);
        return 0;
    }

    case WM_XBUTTONUP:
        if (IsModalPanelOpen()) return TRUE;
        Navigate(hwnd, (GET_XBUTTON_WPARAM(wParam) == XBUTTON1) ? -1 : 1);
        return TRUE;

    case WM_MOUSEWHEEL: {
        if (IsModalPanelOpen()) return 0;
        EnsureBootHydrated(hwnd);
        const float notches = (float)GET_WHEEL_DELTA_WPARAM(wParam) / (float)WHEEL_DELTA;
        if (notches == 0.0f) return 0;
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ZoomAtCursor(hwnd, notches, pt);
        return 0;
    }

    case WM_MOUSEHWHEEL: {
        if (IsModalPanelOpen()) return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta != 0) Navigate(hwnd, delta > 0 ? 1 : -1);
        return 0;
    }

    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        wchar_t path[MAX_PATH * 2] = {};
        const bool hasFile = (DragQueryFileW(hDrop, 0, path, (UINT)std::size(path)) > 0);
        DragFinish(hDrop);
        if (hasFile) {
            OpenPathOrDirectory(hwnd, path);
            ForceForegroundWindow(hwnd);
        }
        return 0;
    }

    // ------------------------------------------------------------- keyboard
    case WM_CHAR:
        if (IsRenameOpen()) {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch >= 0x20 && ch != 0x7F) {
                RenameInsert(g_uiRenderer->Rename(), std::wstring(1, ch));
                RequestRepaint(PaintLayer::Static);
            }
            return 0;
        }
        break;

    case WM_SYSKEYDOWN:
    case WM_KEYDOWN: {
        EnsureBootHydrated(hwnd);
        const UINT vk = static_cast<UINT>(wParam);
        if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU) break;
        if (IsRenameOpen()) {
            if (message == WM_SYSKEYDOWN) break; // keep Alt+F4
            HandleRenameKey(hwnd, vk);
            return 0;
        }
        if (g_uiRenderer && g_uiRenderer->IsSettingsOpen()) {
            if (vk == VK_ESCAPE) {
                if (g_uiRenderer->IsSettingsSubPageOpen()) CloseSettingsSubPage();
                else OpenSettingsPanel(hwnd, false);
            }
            if (message == WM_SYSKEYDOWN) break; // keep Alt+F4
            return 0;
        }

        uint8_t mods = 0;
        if (GetKeyState(VK_CONTROL) & 0x8000) mods |= 1;
        if (GetKeyState(VK_SHIFT) & 0x8000) mods |= 2;
        if (GetKeyState(VK_MENU) & 0x8000) mods |= 4;

        const HotkeyAction action = FindHotkeyAction(KeyCombo{ static_cast<uint16_t>(vk), mods });
        if (action != HotkeyAction::None) {
            ExecuteHotkeyAction(hwnd, action);
            return 0;
        }

        if (mods == 0) {
            if (vk == 'A' || vk == 'D') {
                Navigate(hwnd, vk == 'A' ? -1 : 1);
                return 0;
            }
            const auto& animRes = GetPaneContext(PaneSlot::Primary).resource;
            if ((vk == 'Z' || vk == 'X' || vk == 'C') && animRes.animator && animRes.animator->IsAnimated()) {
                const bool isRepeat = (lParam & (1 << 30)) != 0;
                if (vk == 'X') {
                    if (!isRepeat) ToggleAnimationPlayback(hwnd);
                } else {
                    HandleAnimFrameStep(hwnd, vk == 'C'); // key auto-repeat keeps stepping while held
                }
                return 0;
            }
            // 1-4 (top row or numpad): Auto, Linear, Nearest neighbour, Cubic.
            if ((vk >= '1' && vk <= '4') || (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD4)) {
                static constexpr ScalingMode kModes[] = {
                    ScalingMode::Auto, ScalingMode::Linear, ScalingMode::Nearest, ScalingMode::HighQualityCubic };
                SetScalingMode(hwnd, kModes[(vk >= VK_NUMPAD1) ? vk - VK_NUMPAD1 : vk - '1']);
                return 0;
            }
            if (vk == 'I') { // toggle the bottom info bar (persisted)
                g_config.ShowInfoBar = !g_config.ShowInfoBar;
                SaveConfig();
                if (g_config.InfoBarDocked) {
                    // The image viewport grows/shrinks with the docked bar.
                    const RECT rc = GetEffectiveClientRect(hwnd);
                    SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
                    RequestRepaint(PaintLayer::All);
                } else {
                    RequestRepaint(PaintLayer::Static);
                }
                return 0;
            }
            if (vk == VK_ADD || vk == VK_OEM_PLUS || vk == VK_SUBTRACT || vk == VK_OEM_MINUS) {
                RECT rc; GetClientRect(hwnd, &rc);
                POINT center = { rc.right / 2, rc.bottom / 2 };
                ClientToScreen(hwnd, &center);
                ZoomAtCursor(hwnd, (vk == VK_ADD || vk == VK_OEM_PLUS) ? 1.0f : -1.0f, center);
                return 0;
            }
        }
        if (message == WM_SYSKEYDOWN) break; // keep Alt+F4 / Alt+Space
        return 0;
    }

    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_MINIMIZE) {
            s_windowMinimizeGuard.OnMinimizeStarted();
        }
        if ((wParam & 0xFFF0) == SC_MAXIMIZE && g_config.MaximizeIsFullscreen) {
            SetFullscreenMode(hwnd, true);
            return 0;
        }
        break;

    case WM_WINDOWPOSCHANGED:
        TrackDockOnPositionChange(hwnd);
        break; // DefWindowProc still sends WM_SIZE / WM_MOVE

    case WM_RESTORE_DOCK:
        RestoreDockedRect(hwnd);
        return 0;

    case WM_MAX_TO_FULLSCREEN:
        if (g_config.MaximizeIsFullscreen && IsZoomed(hwnd) && !g_isFullScreen) SetFullscreenMode(hwnd, true);
        return 0;

    case WM_COMMAND:
        return HandleWmCommand(hwnd, wParam, lParam);

    case WM_COPYDATA: { // SingleWindow: a second launch hands over its file
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (!cds || cds->dwData != kOpenPathCopyDataId) break;
        std::wstring path;
        if (cds->lpData && cds->cbData >= sizeof(wchar_t)) {
            path.assign(static_cast<const wchar_t*>(cds->lpData), cds->cbData / sizeof(wchar_t));
            while (!path.empty() && path.back() == L'\0') path.pop_back();
        }
        EnsureBootHydrated(hwnd);
        if (IsRenameOpen()) CloseRenameBox();
        if (g_uiRenderer && g_uiRenderer->IsSettingsOpen()) OpenSettingsPanel(hwnd, false);
        if (!path.empty()) OpenPathOrDirectory(hwnd, path);
        return TRUE;
    }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void OnResize(HWND hwnd, UINT width, UINT height) {
    if (g_compEngine) {
        // Re-create UI layer backing stores at the new size (no premature Commit).
        g_compEngine->ResizeSurfaces(width, height);
        if (!g_deferProgrammaticZoomResizeSync) {
            SyncDCompState(hwnd, (float)width, (float)height);
        }
    }
    if (g_uiRenderer) g_uiRenderer->OnResize(width, height);
}


// [Fix] Helper: Detect if Decoder already applied Exif Rotation (Pre-Rotation)
// If dimensions are swapped (matches Meta.H x Meta.W), we must neutralize Exif to avoid Double Rotation.
static void HandleExifPreRotation(const EngineEvent& evt) {
    if (!evt.rawFrame) return;

    // Only Exif 5-8 involve swapping dimensions (90/270/Transpose/Transverse)
    int exif = evt.metadata.ExifOrientation;
    if (exif < 5 || exif > 8) return;

    // Manual Difference Check (Safe abs)
    // If Frame.W matches Meta.H (approx), it means it's Swapped/Rotated.
    int wDiff = (int)evt.rawFrame->width - (int)evt.metadata.Height;
    int hDiff = (int)evt.rawFrame->height - (int)evt.metadata.Width;
    
    if (wDiff < 0) wDiff = -wDiff;
    if (hDiff < 0) hDiff = -hDiff;

    bool isFrameSwapped = (wDiff < 5) && (hDiff < 5);

    if (isFrameSwapped) {
        // Neutralize view: Bitmap surface is already Visual. Preserve true metadata.ExifOrientation.
        GetPaneContext(PaneSlot::Primary).view.ExifOrientation = 1;
    }
}

static void RestoreCurrentExifOrientation() {
    int exif = GetPaneContext(PaneSlot::Primary).metadata.ExifOrientation;
    if (exif >= 1 && exif <= 8) {
        GetPaneContext(PaneSlot::Primary).view.ExifOrientation = exif;
    }
}

void ProcessEngineEvents(HWND hwnd) {
    if (!g_imageEngine) return;

    bool needsRepaint = false;
    auto events = g_imageEngine->PollState();
    for (auto& evt : events) {
        switch (evt.type) {
            default: break;
        case EventType::PreviewReady:
        case EventType::FullReady: {
            if (!g_renderEngine) break;
            
            // ============================================================
            // [Pane Architecture] Route event to correct PaneContext
            // ============================================================
            const PaneSlot targetSlot = evt.targetSlot;
            auto& pane = GetPaneContext(targetSlot);
            
            // [generationId] Stale event filter — discard if pane has moved on
            if (evt.generationId != 0 && evt.generationId != pane.generationId) {
                break;
            }
            
            
            // === PRIMARY PANE: Full handler (existing logic) ===
            // [ImageID] Validate using stable path hash
            ImageID currentId = g_currentImageId.load();
            if (evt.imageId != currentId) {
                wchar_t idLog[128];
                swprintf_s(idLog, L"[Main] ID Mismatch: Evt=%llu Cur=%llu\n", evt.imageId, currentId);
                break;
            }

            bool isPreview = (evt.type == EventType::PreviewReady);

            // [Texture Promotion]
            // - If we are at Level 2 (Full), ignore Level 1 (Preview).
            if (g_imageQualityLevel >= 2 && isPreview) break;

            // [Fix] A genuine RAW full decode may replace a resident frame
            // that is not one (e.g. an embedded preview applied as final
            // before a pending full decode completes) -- it is always an
            // upgrade for the same image.
            const bool rawFullUpgrade = evt.metadata.IsRawFullDecode &&
                !GetPaneContext(PaneSlot::Primary).metadata.IsRawFullDecode;
            const auto& curPrimary = GetPaneContext(PaneSlot::Primary);
            const bool incomingHasGainMap =
                (evt.rawFrame && (evt.rawFrame->auxLayer != nullptr || evt.rawFrame->hdrMetadata.gainMapApplied)) ||
                evt.metadata.hdrMetadata.gainMapApplied;
            const bool currentHasGainMap =
                (curPrimary.resource.auxLayer != nullptr) ||
                (curPrimary.currentFrame && (curPrimary.currentFrame->auxLayer != nullptr || curPrimary.currentFrame->hdrMetadata.gainMapApplied)) ||
                curPrimary.metadata.hdrMetadata.gainMapApplied;
            const bool gainMapUpgrade = incomingHasGainMap && !currentHasGainMap;

            // - If we are at Level 2 (Full), ignore another Level 2 (no upgrade path).
            if (g_imageQualityLevel >= 2 && !isPreview && !rawFullUpgrade && !gainMapUpgrade) break;

            ComPtr<ID2D1Bitmap> bitmap;
            HRESULT hr = E_FAIL;
            
            // Unified Path: RawImageFrame -> GPU
            bool resourceReady = false;
            
            if (evt.rawFrame && evt.rawFrame->IsValid()) {
                {
                    // === Bitmap Path ===
                    hr = g_renderEngine->UploadRawFrameToGPU(*evt.rawFrame, &bitmap);
                    if (FAILED(hr)) {
                        wchar_t buf[128]; swprintf_s(buf, L"[Main] Upload Failed: HR=0x%X\n", hr);
                    } else {
                         GetPaneContext(PaneSlot::Primary).resource.Reset();
                         GetPaneContext(PaneSlot::Primary).resource.bitmap = bitmap;
                         g_isImageDirty = false; // [v10.3.1] Force refresh consumed, preventing redundant OnPaint cycle
                         
                         // [v10.3.1] Restore AuxLayer from frame if present
                         if (evt.rawFrame && evt.rawFrame->auxLayer) {
                             GetPaneContext(PaneSlot::Primary).resource.blendOp = evt.rawFrame->blendOp;
                             GetPaneContext(PaneSlot::Primary).resource.shaderPayload = evt.rawFrame->shaderPayload;
                             GetPaneContext(PaneSlot::Primary).resource.auxLayer = evt.rawFrame->auxLayer->Clone();
                         }
                         
                         // [v10.5] Animation State
                         if (evt.rawFrame) {
                             GetPaneContext(PaneSlot::Primary).resource.animator = evt.rawFrame->animator;
                             GetPaneContext(PaneSlot::Primary).resource.frameMeta = evt.rawFrame->frameMeta;
                             GetPaneContext(PaneSlot::Primary).currentFrame = evt.rawFrame;
                         }

                         resourceReady = true;
                    }
                }
            } 
            
            if (resourceReady) {
                // Apply State
                // GetPaneContext(PaneSlot::Primary).resource is already populated

                g_isBlurry = isPreview;
                g_imageQualityLevel = isPreview ? 1 : 2;
                GetPaneContext(PaneSlot::Primary).path = evt.filePath;

                
                // Metadata
                // [v5.4 Fix] Race Condition: Prevent FullReady (Basic) from overwriting Async EXIF
                // If Async Metadata (lazy) arrived FIRST, we must preserve it!
                auto finalMetadata = evt.metadata; // Create mutable copy
                finalMetadata.OwnerImageId = evt.imageId;
                
                
                // [Fix] For SVG frames, explicitly set Format and dimensions
                if (GetPaneContext(PaneSlot::Primary).resource.bitmap) {
                    // [Fix] Robust Dimensions: If Metadata is missing or partial (e.g. 100x0), use actual Bitmap size
                    // This ensures Info Panel always matches what user sees.
                    D2D1_SIZE_U pixelSize = GetPaneContext(PaneSlot::Primary).resource.bitmap->GetPixelSize();
                    if (finalMetadata.Width == 0 || finalMetadata.Height == 0) {
                        finalMetadata.Width = pixelSize.width;
                        finalMetadata.Height = pixelSize.height;
                    }
                }
                
                // [v5.5] Robust Metadata Merge (First Principles)
                // Only merge existing pane metadata when it belongs to the SAME image (OwnerImageId match).
                const auto& prevMeta = GetPaneContext(PaneSlot::Primary).metadata;
                const bool isSameImageMeta = (prevMeta.OwnerImageId == evt.imageId && evt.imageId != 0);
                if (isSameImageMeta) {
                    // 1. Dimensions: Decoder knows best, but protect full dimensions from smaller previews.
                    bool acceptDimUpdate = (finalMetadata.Width >= prevMeta.Width && finalMetadata.Width > 16);
                    if (!acceptDimUpdate && prevMeta.Width > 0 && prevMeta.Height > 0) {
                        finalMetadata.Width = prevMeta.Width;
                        finalMetadata.Height = prevMeta.Height;
                    }

                    // 2. File Stats
                    if (finalMetadata.FileSize == 0 && prevMeta.FileSize > 0) {
                        finalMetadata.FileSize = prevMeta.FileSize;
                    }
                    if ((finalMetadata.CreationTime.dwLowDateTime == 0 && finalMetadata.CreationTime.dwHighDateTime == 0) &&
                        (prevMeta.CreationTime.dwLowDateTime != 0 || prevMeta.CreationTime.dwHighDateTime != 0)) {
                        finalMetadata.CreationTime = prevMeta.CreationTime;
                    }
                    if ((finalMetadata.LastWriteTime.dwLowDateTime == 0 && finalMetadata.LastWriteTime.dwHighDateTime == 0) &&
                        (prevMeta.LastWriteTime.dwLowDateTime != 0 || prevMeta.LastWriteTime.dwHighDateTime != 0)) {
                        finalMetadata.LastWriteTime = prevMeta.LastWriteTime;
                    }

                    // 3. Color Space & Format
                    if (finalMetadata.ColorSpace.empty() && !prevMeta.ColorSpace.empty()) {
                        finalMetadata.ColorSpace = prevMeta.ColorSpace;
                    }
                    if (finalMetadata.Format.empty() && !prevMeta.Format.empty()) {
                        finalMetadata.Format = prevMeta.Format;
                    }
                    if (finalMetadata.FormatDetails.empty() && !prevMeta.FormatDetails.empty()) {
                        finalMetadata.FormatDetails = prevMeta.FormatDetails;
                    }

                    // 4. GPS
                    if (!finalMetadata.HasGPS && prevMeta.HasGPS) {
                         finalMetadata.HasGPS = true;
                         finalMetadata.Latitude = prevMeta.Latitude;
                         finalMetadata.Longitude = prevMeta.Longitude;
                         finalMetadata.Altitude = prevMeta.Altitude;
                    }

                    // 5. Camera & Exposure Info
                    if (finalMetadata.Make.empty() && !prevMeta.Make.empty()) finalMetadata.Make = prevMeta.Make;
                    if (finalMetadata.Model.empty() && !prevMeta.Model.empty()) finalMetadata.Model = prevMeta.Model;
                    if (finalMetadata.Lens.empty() && !prevMeta.Lens.empty()) finalMetadata.Lens = prevMeta.Lens;
                    if (finalMetadata.Software.empty() && !prevMeta.Software.empty()) finalMetadata.Software = prevMeta.Software;
                    if (finalMetadata.Date.empty() && !prevMeta.Date.empty()) finalMetadata.Date = prevMeta.Date;
                    if (finalMetadata.ISO.empty() && !prevMeta.ISO.empty()) finalMetadata.ISO = prevMeta.ISO;
                    if (finalMetadata.Aperture.empty() && !prevMeta.Aperture.empty()) finalMetadata.Aperture = prevMeta.Aperture;
                    if (finalMetadata.Shutter.empty() && !prevMeta.Shutter.empty()) finalMetadata.Shutter = prevMeta.Shutter;
                    if (finalMetadata.Focal.empty() && !prevMeta.Focal.empty()) finalMetadata.Focal = prevMeta.Focal;
                    if (finalMetadata.Focal35mm.empty() && !prevMeta.Focal35mm.empty()) finalMetadata.Focal35mm = prevMeta.Focal35mm;
                    if (finalMetadata.ExposureBias.empty() && !prevMeta.ExposureBias.empty()) finalMetadata.ExposureBias = prevMeta.ExposureBias;
                    if (finalMetadata.Flash.empty() && !prevMeta.Flash.empty()) finalMetadata.Flash = prevMeta.Flash;
                    if (finalMetadata.MeteringMode.empty() && !prevMeta.MeteringMode.empty()) finalMetadata.MeteringMode = prevMeta.MeteringMode;
                    if (finalMetadata.ExposureProgram.empty() && !prevMeta.ExposureProgram.empty()) finalMetadata.ExposureProgram = prevMeta.ExposureProgram;
                    if (finalMetadata.WhiteBalance.empty() && !prevMeta.WhiteBalance.empty()) finalMetadata.WhiteBalance = prevMeta.WhiteBalance;
                    if (!finalMetadata.HasEmbeddedColorProfile.has_value() && prevMeta.HasEmbeddedColorProfile.has_value()) {
                        finalMetadata.HasEmbeddedColorProfile = prevMeta.HasEmbeddedColorProfile;
                    }

                    // 6. HDR / Pixel Workspace & ICC
                    if (finalMetadata.colorInfo.dataSpace == QuickView::PixelDataSpace::Unknown &&
                        prevMeta.colorInfo.dataSpace != QuickView::PixelDataSpace::Unknown) {
                        finalMetadata.colorInfo = prevMeta.colorInfo;
                    }
                    if (!finalMetadata.hdrMetadata.isValid &&
                        !finalMetadata.hdrMetadata.hasGainMap &&
                        (prevMeta.hdrMetadata.isValid || prevMeta.hdrMetadata.hasGainMap)) {
                        finalMetadata.hdrMetadata = prevMeta.hdrMetadata;
                    }
                    if (finalMetadata.iccProfileData.empty() && !prevMeta.iccProfileData.empty()) {
                        finalMetadata.iccProfileData.assign(
                            prevMeta.iccProfileData.begin(),
                            prevMeta.iccProfileData.end());
                    }

                    // 7. Preserve same-image async metadata & telemetry (histogram/sharpness/entropy/multipage)
                    if (finalMetadata.PageCount <= 1 && prevMeta.PageCount > 1) {
                        finalMetadata.PageCount = prevMeta.PageCount;
                        finalMetadata.CurrentPage = prevMeta.CurrentPage;
                        finalMetadata.IsIcoOverview = prevMeta.IsIcoOverview;
                    }
                    if (finalMetadata.IcoFrameSummary.empty() && !prevMeta.IcoFrameSummary.empty()) {
                        finalMetadata.IcoFrameSummary = prevMeta.IcoFrameSummary;
                    }
                    if (prevMeta.IsFullMetadataLoaded) finalMetadata.IsFullMetadataLoaded = true;
                    if (finalMetadata.LoaderName.empty() && !prevMeta.LoaderName.empty()) finalMetadata.LoaderName = prevMeta.LoaderName;
                    if (finalMetadata.HistL.empty() && !prevMeta.HistL.empty()) {
                        finalMetadata.HistR = prevMeta.HistR;
                        finalMetadata.HistG = prevMeta.HistG;
                        finalMetadata.HistB = prevMeta.HistB;
                        finalMetadata.HistL = prevMeta.HistL;
                        finalMetadata.HistMapRange = prevMeta.HistMapRange;
                    }
                    if (!finalMetadata.HasSharpness && prevMeta.HasSharpness) {
                        finalMetadata.HasSharpness = true;
                        finalMetadata.Sharpness = prevMeta.Sharpness;
                    }
                    if (!finalMetadata.HasEntropy && prevMeta.HasEntropy) {
                        finalMetadata.HasEntropy = true;
                        finalMetadata.Entropy = prevMeta.Entropy;
                    }
                    if (finalMetadata.MeasuredPeakNits < 0.0f && prevMeta.MeasuredPeakNits >= 0.0f) {
                        finalMetadata.MeasuredPeakNits = prevMeta.MeasuredPeakNits;
                    }
                }

                // ICC Profile Data from current event frame
                if (finalMetadata.iccProfileData.empty() && evt.rawFrame && !evt.rawFrame->iccProfile.empty()) {
                    finalMetadata.iccProfileData.assign(
                        evt.rawFrame->iccProfile.begin(),
                        evt.rawFrame->iccProfile.end());
                }
                if (finalMetadata.ColorSpace.empty() && !finalMetadata.iccProfileData.empty()) {
                    finalMetadata.ColorSpace = CImageLoader::ParseICCProfileName(
                        finalMetadata.iccProfileData.data(), finalMetadata.iccProfileData.size());
                }

                // Metadata - Full Copy (Propagate EXIF/Histograms/LoaderName)
                GetPaneContext(PaneSlot::Primary).metadata = finalMetadata;

                // Force one Titan scheduling pass after content swap.
                // This prevents "same size, same zoom" switches from skipping
                // initial tile dispatch under Phase2 queue-drop flow.
                if (IsActiveTitanBitmapView(GetPaneContext(PaneSlot::Primary).metadata)) {
                    g_forceTitanTileReseed.store(true, std::memory_order_release);
                }
                

                // [Atomic View Transition] Reset interaction and edit state on first presentation of a navigation
                // (never re-reset during Phase1 -> Preview -> Full quality upgrades of the same image).
                const bool isFirstPresentationReset = g_needsInitialPresentationReset && !g_preserveViewStateOnNextLoad;
                if (isFirstPresentationReset) {
                    auto& primaryPane = GetPaneContext(PaneSlot::Primary);
                    primaryPane.view.Reset();
                    g_needsInitialPresentationReset = false;
                }

                // Apply EXIF orientation (dedicated decoders do not auto-rotate).
                GetPaneContext(PaneSlot::Primary).view.ExifOrientation = evt.metadata.ExifOrientation;
                
                // JXL Logic (Trigger Heavy if Preview)
                if (isPreview && evt.metadata.Format == L"JXL") {
                     g_imageEngine->TriggerPendingJxlHeavy();
                }
                
                // [Detect Pre-Rotation]
                HandleExifPreRotation(evt);

                // UI Text Logic
                wchar_t titleBuf[2048];
                if (isPreview) {
                    const std::wstring dispName = FormatDisplayTitleName(evt.filePath, GetPaneContext(PaneSlot::Primary).metadata);
                    swprintf_s(titleBuf, L"Loading... %s - %s", dispName.c_str(), g_szWindowTitle);
                } else {
                     std::wstring titleName = FormatDisplayTitleName(evt.filePath, GetPaneContext(PaneSlot::Primary).metadata);
                     swprintf_s(titleBuf, L"%s - %s", titleName.c_str(), g_szWindowTitle);

                     g_isImageScaled = evt.isScaled;
                }
                SetWindowTextW(hwnd, titleBuf);

                {
                    // [Strategy] Visual Continuity for Soft-Refresh (e.g. Color Space/RAW Switch)
                    // When the user toggles a rendering parameter, we want the image to appear to 
                    // stay exactly where it was. AdjustWindowToImage() would reset the window 
                    // size and trigger a 'Fit' zoom, which is counter-productive here.
                    if (g_preserveViewStateOnNextLoad) {
                        // Restore exact zoom and pan values before SyncDCompState() calculates the final matrix
                        GetPaneContext(PaneSlot::Primary).view.Zoom = g_preservedViewState.Zoom;
                        GetPaneContext(PaneSlot::Primary).view.PanX = g_preservedViewState.PanX;
                        GetPaneContext(PaneSlot::Primary).view.PanY = g_preservedViewState.PanY;
                        
                        // [Fix] Ensure any other interaction flags that might have been reset are also restored
                        GetPaneContext(PaneSlot::Primary).view.ExifOrientation = g_preservedViewState.ExifOrientation;

                        g_preserveViewStateOnNextLoad = false; // One-time consume
                    } else {
                        const auto& curPrimary = GetPaneContext(PaneSlot::Primary);
                        const bool userInteractedDuringLoad =
                            !isFirstPresentationReset &&
                            (fabsf(curPrimary.view.Zoom - 1.0f) > 0.001f ||
                             fabsf(curPrimary.view.PanX) > 0.5f ||
                             fabsf(curPrimary.view.PanY) > 0.5f);
                        if (!userInteractedDuringLoad) {
                            // Standard Loading Path: Auto-size window to image before presentation
                            // Suppress premature WM_SIZE OnPaint/Commit while adjusting geometry
                            g_deferProgrammaticZoomResizeSync = true;
                            AdjustWindowToImage(hwnd);

                            // [Feature] Apply Fullscreen Zoom Mode if active (usually resets to 1.0 or Fit)
                            if (g_isFullScreen || IsZoomed(hwnd) || IsStartupMaximizePending(hwnd)) {
                                ApplyFullScreenZoomMode(hwnd);
                            }
                            g_deferProgrammaticZoomResizeSync = false;
                        }
                    }

                    // Update DComp Visual using the final target surface budget in a single pass
                    // to avoid allocating a full-size surface and immediately replacing it below.
                    bool allowDownsampling = false;
                    float downsampleScale = 1.0f;
                    if (!isPreview &&
                        !IsActiveTitanBitmapView(GetPaneContext(PaneSlot::Primary).metadata)) {
                        ComputeBitmapSurfaceDownsampleArgs(hwnd, &allowDownsampling, &downsampleScale);
                    }
                    RenderImageToDComp(hwnd, GetPaneContext(PaneSlot::Primary).resource, false, allowDownsampling, downsampleScale);

                    // [Fix] Explicitly Sync DComp State immediately after Window Adjustment
                    // This covers the case where the Window Size DOES NOT CHANGE (e.g. Locked or Maximized),
                    // so WM_SIZE is never fired, leaving the DComp Transform Matrix stale (using old image AR).
                    // This fixes the "Initial Clipping/Jump" issue.
                    if (g_compEngine && g_compEngine->IsInitialized()) {
                        RECT rc = GetEffectiveClientRect(hwnd);
                        SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom);
                    }
                }

                if (!IsWindowVisible(hwnd)) {
                    if (g_uiRenderer) {
                        g_uiRenderer->Render(hwnd, 0.016f);
                    }
                    if (g_compEngine) {
                        g_compEngine->Commit();
                    }
                    ShowInitialWindow(hwnd);
                    g_currentCursor = LoadCursor(nullptr, IDC_ARROW);
                    SetCursor(g_currentCursor);
                    KillTimer(hwnd, TIMER_ID_STARTUP_SHOW);
                }
                if (g_isBootingWithImage) {
                    g_isBootingWithImage = false;
                    PostMessageW(hwnd, WM_DEFERRED_BOOT_HYDRATE, 0, 0);
                }

                // Cleanup
                g_isLoading = false;
                // Initial fullscreen/maximized auto-fit can raise the desired backing-surface
                // size without any user interaction. Upgrade immediately for non-preview frames.
                if (!isPreview) {
                    TryUpgradeBitmapSurface(hwnd);
                }
                SyncDecodeProgressTimer(hwnd);
                
                // [v10.5] Start Animation Timer (also cover animated frames arriving with preview flag)
                const auto& primaryResource = GetPaneContext(PaneSlot::Primary).resource;
                if (!isPreview || primaryResource.animator) {
                    SyncAnimationPlaybackTimer(hwnd, primaryResource);
                }

                
                // Cursor Update
                POINT pt;
                if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                    PostMessage(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
                }


                needsRepaint = true;
                
                wchar_t debugBuf[256];
                swprintf_s(debugBuf, L"[Main] Displayed: %s (Blurry=%d, Scaled=%d)\n", 
                    isPreview ? L"Preview" : L"Full", g_isBlurry, g_isImageScaled);
            }
            break;
        }

        case EventType::LoadError: {
            const PaneSlot targetSlot = evt.targetSlot;
            auto& pane = GetPaneContext(targetSlot);
            
            if (evt.generationId != 0 && evt.generationId != pane.generationId) {
                break;
            }
            
            
            if (evt.imageId != g_currentImageId.load()) break;
            g_isLoading = false;
            needsRepaint = true;
            break;
        }

        case EventType::MetadataReady: {
            // [v5.3] Async Aux Metadata handling (Split Strategy)
            if (evt.imageId == g_currentImageId.load()) {
                 auto& primaryMeta = GetPaneContext(PaneSlot::Primary).metadata;
                 if (primaryMeta.OwnerImageId != evt.imageId) {
                     // Do not carry previous image dimensions/orientation into the new OwnerImageId before frame decode arrives.
                     primaryMeta = {};
                     primaryMeta.OwnerImageId = evt.imageId;
                 }

                 // Merge logic: Only overwrite fields that are present in aux data
                 if (!evt.metadata.Date.empty()) primaryMeta.Date = evt.metadata.Date;
                 // [Fix] Copy Make!
                 if (!evt.metadata.Make.empty()) GetPaneContext(PaneSlot::Primary).metadata.Make = evt.metadata.Make;
                 if (!evt.metadata.Model.empty()) GetPaneContext(PaneSlot::Primary).metadata.Model = evt.metadata.Model;
                 if (!evt.metadata.Lens.empty()) GetPaneContext(PaneSlot::Primary).metadata.Lens = evt.metadata.Lens;
                 

                 
                 if (!evt.metadata.ISO.empty()) GetPaneContext(PaneSlot::Primary).metadata.ISO = evt.metadata.ISO;
                 if (!evt.metadata.Shutter.empty()) GetPaneContext(PaneSlot::Primary).metadata.Shutter = evt.metadata.Shutter;
                 if (!evt.metadata.Aperture.empty()) GetPaneContext(PaneSlot::Primary).metadata.Aperture = evt.metadata.Aperture;
                 if (!evt.metadata.Focal.empty()) GetPaneContext(PaneSlot::Primary).metadata.Focal = evt.metadata.Focal;
                 if (!evt.metadata.Focal35mm.empty()) GetPaneContext(PaneSlot::Primary).metadata.Focal35mm = evt.metadata.Focal35mm;
                 if (!evt.metadata.ExposureBias.empty()) GetPaneContext(PaneSlot::Primary).metadata.ExposureBias = evt.metadata.ExposureBias;
                 if (!evt.metadata.Flash.empty()) GetPaneContext(PaneSlot::Primary).metadata.Flash = evt.metadata.Flash;
                 if (!evt.metadata.Software.empty()) GetPaneContext(PaneSlot::Primary).metadata.Software = evt.metadata.Software;
                 
                 // [v5.5] New Indicators
                 if (!evt.metadata.Flash.empty()) GetPaneContext(PaneSlot::Primary).metadata.Flash = evt.metadata.Flash;
                 if (!evt.metadata.WhiteBalance.empty()) GetPaneContext(PaneSlot::Primary).metadata.WhiteBalance = evt.metadata.WhiteBalance;
                 if (!evt.metadata.MeteringMode.empty()) GetPaneContext(PaneSlot::Primary).metadata.MeteringMode = evt.metadata.MeteringMode;
                 if (!evt.metadata.ExposureProgram.empty()) GetPaneContext(PaneSlot::Primary).metadata.ExposureProgram = evt.metadata.ExposureProgram;
                 if (evt.metadata.HasEmbeddedColorProfile.has_value()) primaryMeta.HasEmbeddedColorProfile = evt.metadata.HasEmbeddedColorProfile;
                 if (!evt.metadata.iccProfileData.empty()) primaryMeta.iccProfileData = evt.metadata.iccProfileData;
                 const bool existingHasNativeHdr =
                     primaryMeta.colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr ||
                     primaryMeta.colorInfo.IsSceneLinear() ||
                     primaryMeta.hdrMetadata.isHdr ||
                     primaryMeta.hdrMetadata.hasGainMap ||
                     primaryMeta.hdrMetadata.transfer == QuickView::TransferFunction::PQ ||
                     primaryMeta.hdrMetadata.transfer == QuickView::TransferFunction::HLG;
                 const bool incomingHasHdr =
                     evt.metadata.colorInfo.dataSpace == QuickView::PixelDataSpace::EncodedHdr ||
                     evt.metadata.colorInfo.IsSceneLinear() ||
                     evt.metadata.hdrMetadata.isHdr ||
                     evt.metadata.hdrMetadata.hasGainMap ||
                     evt.metadata.hdrMetadata.transfer == QuickView::TransferFunction::PQ ||
                     evt.metadata.hdrMetadata.transfer == QuickView::TransferFunction::HLG;
                 if (evt.metadata.colorInfo.dataSpace != QuickView::PixelDataSpace::Unknown &&
                     (!existingHasNativeHdr || incomingHasHdr)) {
                     primaryMeta.colorInfo = evt.metadata.colorInfo;
                 }
                 if ((evt.metadata.hdrMetadata.isValid || evt.metadata.hdrMetadata.hasGainMap) &&
                     (!existingHasNativeHdr || incomingHasHdr)) {
                     primaryMeta.hdrMetadata = evt.metadata.hdrMetadata;
                 }
                 
                 // [v6.3] Propagate Format Details & Format
                 if (!evt.metadata.FormatDetails.empty()) GetPaneContext(PaneSlot::Primary).metadata.FormatDetails = evt.metadata.FormatDetails;
                 if (!evt.metadata.Format.empty()) GetPaneContext(PaneSlot::Primary).metadata.Format = evt.metadata.Format;
                 bool multiPageUpdated = false;
                 if (evt.metadata.PageCount > primaryMeta.PageCount) {
                     primaryMeta.PageCount = evt.metadata.PageCount;
                     primaryMeta.CurrentPage = evt.metadata.CurrentPage;
                     primaryMeta.IsIcoOverview = evt.metadata.IsIcoOverview;
                     multiPageUpdated = true;
                 }
                 if (primaryMeta.IcoFrameSummary.empty() && !evt.metadata.IcoFrameSummary.empty()) {
                     primaryMeta.IcoFrameSummary = evt.metadata.IcoFrameSummary;
                     multiPageUpdated = true;
                 }
                 
                 // GPS (Atomic update)
                 if (evt.metadata.HasGPS) {
                     GetPaneContext(PaneSlot::Primary).metadata.HasGPS = true;
                     GetPaneContext(PaneSlot::Primary).metadata.Latitude = evt.metadata.Latitude;
                     GetPaneContext(PaneSlot::Primary).metadata.Longitude = evt.metadata.Longitude;
                     GetPaneContext(PaneSlot::Primary).metadata.Altitude = evt.metadata.Altitude;
                 }
                 
                 // File Attributes
                 if (evt.metadata.FileSize > 0) GetPaneContext(PaneSlot::Primary).metadata.FileSize = evt.metadata.FileSize;
                 // [v5.8] Dimensions (if generic/RAW metadata has them)
                 if (evt.metadata.Width >= GetPaneContext(PaneSlot::Primary).metadata.Width && evt.metadata.Height > 0) {
                     GetPaneContext(PaneSlot::Primary).metadata.Width = evt.metadata.Width;
                     GetPaneContext(PaneSlot::Primary).metadata.Height = evt.metadata.Height;
                     
                     // [Fix] Only access rawFrame if it exists (MetadataReady may not have it)
                     if (evt.rawFrame) {
                         // [Fix] Infinite Loop Strategy: "No Improvement" Breaker
                         float currentWidth = GetPaneContext(PaneSlot::Primary).resource.bitmap ? GetPaneContext(PaneSlot::Primary).resource.GetSize().width : 0.0f;
                         bool noImprovement = ((int)currentWidth > 0 && abs((int)evt.rawFrame->width - (int)currentWidth) < 10);
                         
                         // HitLimit: Hardware Constraint (4096 or 16384) OR Just "Big Enough" (> 3000)
                         bool hitLimit = (evt.rawFrame->width >= 3500 || evt.rawFrame->height >= 3500); 
                         
                         // Stop loop if dimensions match or we hit limit
                         bool dimensionsMatch = (static_cast<UINT>(evt.rawFrame->width) >= evt.metadata.Width);
                         
                         g_isImageScaled = (!dimensionsMatch && !hitLimit && !noImprovement);
                         
                         wchar_t buf[256];
                         swprintf_s(buf, L"[Main] Merged Dim: Frame=%dx%d Meta=%dx%d | HitLimit=%d Match=%d NoImp=%d -> Scaled=%d\n", 
                             evt.rawFrame->width, evt.rawFrame->height, evt.metadata.Width, evt.metadata.Height, 
                             hitLimit, dimensionsMatch, noImprovement, g_isImageScaled);
                     }
                 }
                 if (evt.metadata.CreationTime.dwLowDateTime != 0) GetPaneContext(PaneSlot::Primary).metadata.CreationTime = evt.metadata.CreationTime;
                 if (evt.metadata.LastWriteTime.dwLowDateTime != 0) GetPaneContext(PaneSlot::Primary).metadata.LastWriteTime = evt.metadata.LastWriteTime;

                 GetPaneContext(PaneSlot::Primary).metadata.IsFullMetadataLoaded = true;

                 (void)multiPageUpdated;
                 
                 // Refresh UI layers
                 RequestRepaint(PaintLayer::Static | PaintLayer::Dynamic);
            }
            }
            break;

    case EventType::TileReady:
        if (evt.imageId == g_currentImageId.load() && evt.tileCoord.has_value() && evt.rawFrame) {
            
            // [Debug] Log Tile Arrival

            if (g_imageEngine) {
                // [Infinity Engine] TileManager already updated by ImageEngine::PollState
                // Just trigger repaint
                needsRepaint = true;
            }
        } else {
        }
        break;


         }
    }

    if (g_imageEngine->IsIdle() && !g_isPhase2Debouncing.load(std::memory_order_acquire)) {
        if (g_isLoading) {  // Was loading, now finished
            g_isLoading = false;
            SyncDecodeProgressTimer(hwnd);
            // Force cursor update immediately
            POINT pt;
            if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                PostMessage(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
        }
    }
    
    if (needsRepaint) {
        RequestRepaint(PaintLayer::Image);  // [Fix7] TileReady only needs Image layer, not Gallery/Static/Dynamic
    }
}

namespace {

constexpr DWORD kPhase1WicBudgetMs = 50;
constexpr int kPhase1ShellRequestEdge = 1024;
constexpr DWORD kPhase2DebounceWindowMs = 75;
constexpr DWORD kPhase2WaitSliceMs = 8;

static bool TryReadPhase1DimensionsFromHeader(const std::wstring& path, UINT* width, UINT* height) {
    if (!width || !height || !g_imageLoader) return false;
    CImageLoader::ImageInfo info{};
    if (FAILED(g_imageLoader->GetImageInfoFast(path.c_str(), &info))) return false;
    if (info.width <= 0 || info.height <= 0) return false;
    *width = static_cast<UINT>(info.width);
    *height = static_cast<UINT>(info.height);
    return true;
}

static std::shared_ptr<QuickView::RawImageFrame> MakePhase1SkeletonFrame() {
    auto frame = std::make_shared<QuickView::RawImageFrame>();
    // 4x4 transparent skeleton (must be > 4 to pass dimension fallback check in ApplyPhase1PlaceholderFrame)
    constexpr int kSkeletonEdge = 4;
    constexpr int kSkeletonStride = kSkeletonEdge * 4;
    constexpr int kSkeletonBytes = kSkeletonStride * kSkeletonEdge;
    uint8_t* pixels = static_cast<uint8_t*>(std::calloc(1, kSkeletonBytes));
    if (!pixels) return nullptr;

    frame->pixels = pixels;
    frame->width = kSkeletonEdge;
    frame->height = kSkeletonEdge;
    frame->stride = kSkeletonStride;
    frame->format = QuickView::PixelFormat::BGRA8888;
    frame->quality = QuickView::DecodeQuality::Preview;
    frame->memoryDeleter = QuickView::MemoryDeleter::FromFree();
    return frame;
}

static bool CopyWicSourceToRawFrame(IWICBitmapSource* source, std::shared_ptr<QuickView::RawImageFrame>* outFrame) {
    if (!source || !outFrame || !g_renderEngine) return false;
    IWICImagingFactory* factory = g_renderEngine->GetWICFactory();
    if (!factory) return false;

    ComPtr<IWICBitmapSource> sourceToCopy = source;
    WICPixelFormatGUID srcFormat = {};
    if (SUCCEEDED(source->GetPixelFormat(&srcFormat)) &&
        !IsEqualGUID(srcFormat, GUID_WICPixelFormat32bppPBGRA)) {
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) || !converter) return false;
        HRESULT hr = converter->Initialize(
            source,
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0f,
            WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) return false;
        sourceToCopy = converter;
    }

    UINT w = 0;
    UINT h = 0;
    if (FAILED(sourceToCopy->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    if (w > static_cast<UINT>(std::numeric_limits<int>::max()) ||
        h > static_cast<UINT>(std::numeric_limits<int>::max())) {
        return false;
    }

    const UINT stride = w * 4;
    const size_t byteCount = static_cast<size_t>(stride) * static_cast<size_t>(h);
    if (byteCount == 0 || byteCount > static_cast<size_t>(std::numeric_limits<UINT>::max())) return false;

    uint8_t* pixels = static_cast<uint8_t*>(std::malloc(byteCount));
    if (!pixels) return false;

    HRESULT hrCopy = sourceToCopy->CopyPixels(nullptr, stride, static_cast<UINT>(byteCount), pixels);
    if (FAILED(hrCopy)) {
        std::free(pixels);
        return false;
    }

    auto frame = std::make_shared<QuickView::RawImageFrame>();
    frame->pixels = pixels;
    frame->width = static_cast<int>(w);
    frame->height = static_cast<int>(h);
    frame->stride = static_cast<int>(stride);
    frame->format = QuickView::PixelFormat::BGRA8888;
    frame->quality = QuickView::DecodeQuality::Preview;
    frame->memoryDeleter = QuickView::MemoryDeleter::FromFree();
    *outFrame = std::move(frame);
    return true;
}

// Multi-level Shell thumbnail extraction helper.
// Tries GetImage with the given flags; on success converts HBITMAP -> RawImageFrame.
static bool TryShellGetImage(IShellItemImageFactory* factory, SIZE size, SIIGBF flags,
                             std::shared_ptr<QuickView::RawImageFrame>* outFrame) {
    HBITMAP hBitmap = nullptr;
    HRESULT hr = factory->GetImage(size, flags, &hBitmap);
    if (FAILED(hr) || !hBitmap) return false;

    IWICImagingFactory* wicFactory = g_renderEngine->GetWICFactory();
    if (!wicFactory) { DeleteObject(hBitmap); return false; }

    ComPtr<IWICBitmap> wicBitmap;
    hr = wicFactory->CreateBitmapFromHBITMAP(hBitmap, nullptr, WICBitmapUsePremultipliedAlpha, &wicBitmap);
    DeleteObject(hBitmap);
    if (FAILED(hr) || !wicBitmap) return false;

    return CopyWicSourceToRawFrame(wicBitmap.Get(), outFrame);
}

static bool TryBuildPhase1ShellCachedFrame(const std::wstring& path, std::shared_ptr<QuickView::RawImageFrame>* outFrame) {
    if (!outFrame || !g_renderEngine) return false;
    ComPtr<IShellItemImageFactory> imageFactory;
    HRESULT hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&imageFactory));
    if (FAILED(hr) || !imageFactory) return false;

    // Level 1: 1024px cache-only thumbnail (no icon fallback)
    SIZE large = { kPhase1ShellRequestEdge, kPhase1ShellRequestEdge };
    if (TryShellGetImage(imageFactory.Get(), large,
            static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY), outFrame))
        return true;

    // Level 2: 256px cache-only thumbnail (Explorer default cache size)
    SIZE fallbackSize = { 256, 256 };
    if (TryShellGetImage(imageFactory.Get(), fallbackSize,
            static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY), outFrame))
        return true;

    return false;
}

static bool TryBuildPhase1WicEmbeddedFrame(const std::wstring& path, std::shared_ptr<QuickView::RawImageFrame>* outFrame) {
    if (!outFrame || !g_renderEngine) return false;
    IWICImagingFactory* factory = g_renderEngine->GetWICFactory();
    if (!factory) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = factory->CreateDecoderFromFilename(
        path.c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (FAILED(hr) || !decoder) return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) return false;

    ComPtr<IWICBitmapSource> thumb;
    hr = frame->GetThumbnail(&thumb);
    if (FAILED(hr) || !thumb) return false;

    return CopyWicSourceToRawFrame(thumb.Get(), outFrame);
}



static bool ApplyPhase1PlaceholderFrame(
    HWND hwnd,
    const std::wstring& path,
    ImageID imageId,
    const std::shared_ptr<QuickView::RawImageFrame>& frame,
    UINT sourceW,
    UINT sourceH,
    const wchar_t* loaderName) {
    if (!frame || !frame->IsValid() || !g_renderEngine) return false;
    if (imageId != g_currentImageId.load() || !g_isLoading) return false;

    ComPtr<ID2D1Bitmap> bitmap;
    if (FAILED(g_renderEngine->UploadRawFrameToGPU(*frame, &bitmap)) || !bitmap) return false;

    GetPaneContext(PaneSlot::Primary).resource.Reset();
    GetPaneContext(PaneSlot::Primary).resource.bitmap = bitmap;
    if (g_needsInitialPresentationReset && !g_preserveViewStateOnNextLoad) {
        GetPaneContext(PaneSlot::Primary).view.Reset();
        g_needsInitialPresentationReset = false;
    }
    g_isBlurry = true;
    g_isImageScaled = true;
    g_imageQualityLevel = std::max(g_imageQualityLevel, 1);

    if (sourceW > 0 && sourceH > 0) {
        GetPaneContext(PaneSlot::Primary).metadata.Width = sourceW;
        GetPaneContext(PaneSlot::Primary).metadata.Height = sourceH;
    } else if (frame->width > 4 && frame->height > 4) {
        // Only fallback to frame dimensions if it's a real thumbnail (not a 1x1 transparent skeleton).
        // This prevents the window from rapidly shrinking to 1x1 before the real decode finishes.
        if (GetPaneContext(PaneSlot::Primary).metadata.Width == 0 || GetPaneContext(PaneSlot::Primary).metadata.Height == 0) {
            GetPaneContext(PaneSlot::Primary).metadata.Width = static_cast<UINT>(frame->width);
            GetPaneContext(PaneSlot::Primary).metadata.Height = static_cast<UINT>(frame->height);
        }
    }

    if (loaderName && *loaderName) {
        GetPaneContext(PaneSlot::Primary).metadata.LoaderName = loaderName;
    }

    wchar_t titleBuf[2048];
    const std::wstring& physicalName = path;
    const size_t namePos = physicalName.find_last_of(L"\\/");
    const wchar_t* name = (namePos == std::wstring::npos) ? physicalName.c_str() : physicalName.c_str() + namePos + 1;
    swprintf_s(titleBuf, L"Loading... %s - %s", name, g_szWindowTitle);
    SetWindowTextW(hwnd, titleBuf);

    RenderImageToDComp(hwnd, GetPaneContext(PaneSlot::Primary).resource, false);
    if (g_compEngine && g_compEngine->IsInitialized()) {
        RECT rc = GetEffectiveClientRect(hwnd);
        SyncDCompState(hwnd, static_cast<float>(rc.right), static_cast<float>(rc.bottom));
        g_compEngine->Commit();
    }
    
    // [Fix] Immediately adjust window size to target dimensions during Phase 1
    // to prevent small-to-large jump when the base layer finishes decoding.
    AdjustWindowToImage(hwnd);

    RequestRepaint(PaintLayer::Image);
    return true;
}

static FireAndForget LoadPhase1WicFallbackAsync(
    HWND hwnd,
    std::wstring path,
    ImageID imageId,
    UINT sourceW,
    UINT sourceH,
    DWORD startTick) {
    co_await ResumeBackground{};

    if (GetTickCount() - startTick > kPhase1WicBudgetMs) co_return;

    std::shared_ptr<QuickView::RawImageFrame> wicFrame;
    if (!TryBuildPhase1WicEmbeddedFrame(path, &wicFrame)) co_return;

    if (GetTickCount() - startTick > kPhase1WicBudgetMs) co_return;

    co_await ResumeMainThread(hwnd);
    if (imageId != g_currentImageId.load() || !g_isLoading) co_return;

    ApplyPhase1PlaceholderFrame(hwnd, path, imageId, wicFrame, sourceW, sourceH, L"WIC Embedded Thumbnail");
}

static void PrimePhase1Placeholder(HWND hwnd, const std::wstring& path, ImageID imageId) {
    // Non-Titan decoding is lightning fast (<100ms); avoid reading header sync on UI thread entirely!
    if (!g_isNavigatingToTitan) {
        return;
    }

    UINT sourceW = 0;
    UINT sourceH = 0;
    TryReadPhase1DimensionsFromHeader(path, &sourceW, &sourceH);

    // Shell thumbnail: multi-level cache-only extraction (no disk decode, safe for UI thread)
    std::shared_ptr<QuickView::RawImageFrame> shellFrame;
    if (TryBuildPhase1ShellCachedFrame(path, &shellFrame)) {
        if (ApplyPhase1PlaceholderFrame(hwnd, path, imageId, shellFrame, sourceW, sourceH, L"Shell Cache Thumbnail")) {
            return;
        }
    }

    // Skeleton fallback (4x4 transparent)
    auto skeleton = MakePhase1SkeletonFrame();
    if (skeleton) {
        ApplyPhase1PlaceholderFrame(hwnd, path, imageId, skeleton, sourceW, sourceH, L"Skeleton");
    }

    // WIC async fallback: startTick AFTER Shell path to give WIC its own full 50ms budget
    const DWORD wicStartTick = GetTickCount();
    LoadPhase1WicFallbackAsync(hwnd, path, imageId, sourceW, sourceH, wicStartTick);
}

static bool ShouldUsePhase2TitanDebounce(const std::wstring& path, uintmax_t fileSize) {
    if (path.empty() || !g_imageLoader) return false;
    // Fast path: small-to-medium files are never Titan images (>50MP or >8192px).
    // Skipping header peek for everyday files keeps the UI thread 100% free of sync disk I/O!
    if (fileSize > 0 && fileSize < 24ull * 1024ull * 1024ull) {
        return false;
    }

    CImageLoader::ImageHeaderInfo info = g_imageLoader->PeekHeader(path.c_str());

    // Keep this fallback chain aligned with ImageEngine::DispatchImageLoad.
    if (info.width <= 0 || info.height <= 0 || info.format == L"Unknown") {
        CImageLoader::ImageInfo fastInfo{};
        if (SUCCEEDED(g_imageLoader->GetImageInfoFast(path.c_str(), &fastInfo))) {
            if (info.width <= 0 && fastInfo.width > 0) info.width = (int)fastInfo.width;
            if (info.height <= 0 && fastInfo.height > 0) info.height = (int)fastInfo.height;
            if (info.format == L"Unknown" && !fastInfo.format.empty()) info.format = fastInfo.format;
            if (info.fileSize == 0 && fastInfo.fileSize > 0) info.fileSize = fastInfo.fileSize;
        }
        if (info.width <= 0 || info.height <= 0) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(g_imageLoader->GetImageSize(path.c_str(), &w, &h))) {
                info.width = (int)w;
                info.height = (int)h;
            }
        }
    }

    std::wstring fmtUpper = info.format;
    std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);

    const bool isSupportedFormat = QuickView::IsTitanSupportedFormat(fmtUpper);
    const bool dimTrigger = (info.width > 0 && info.height > 0) &&
        QuickView::ShouldTriggerTitanByDimensions(
            static_cast<uint32_t>(info.width), static_cast<uint32_t>(info.height),
            GetMaxBitmapSurfaceSize());
    const bool unknownDims = (info.width <= 0 || info.height <= 0);
    const uintmax_t observedFileSize = (info.fileSize > 0) ? info.fileSize : fileSize;
    const bool fallbackFileTrigger = unknownDims && observedFileSize >= (32ull * 1024ull * 1024ull);

    return (dimTrigger || fallbackFileTrigger) && isSupportedFormat;
}

static void DispatchNavigationToEngine(
    const std::wstring& path,
    uintmax_t fileSize,
    uint64_t navToken,
    int navigatorIndex,
    QuickView::BrowseDirection dir,
    PaneSlot targetSlot = PaneSlot::Primary,
    uint64_t generationId = 0) {
    if (g_imageEngine) g_imageEngine->NavigateTo(path, fileSize, navToken, targetSlot, generationId);
    if (navigatorIndex != -1) {
        g_imageEngine->UpdateView(navigatorIndex, dir);
    }

    g_titanDispatchSerial.fetch_add(1, std::memory_order_acq_rel);
    g_forceTitanTileReseed.store(true, std::memory_order_release);
}

static FireAndForget RunPhase2DispatchLoop() {
    co_await ResumeBackground{};

    for (;;) {
        Phase2PendingNavTask task;
        {
            std::lock_guard<std::mutex> lock(g_phase2NavMutex);
            if (!g_phase2HasPendingNavTask) {
                g_phase2NavLoopRunning.store(false);
                co_return;
            }
            task = g_phase2PendingNavTask;
        }

        const ULONGLONG now = GetTickCount64();
        const ULONGLONG ageMs = (now >= task.enqueueTick) ? (now - task.enqueueTick) : 0;
        if (ageMs < kPhase2DebounceWindowMs) {
            DWORD waitMs = static_cast<DWORD>(kPhase2DebounceWindowMs - ageMs);
            waitMs = (std::min)(waitMs, kPhase2WaitSliceMs);
            Sleep(waitMs);
            continue;
        }

        bool claimed = false;
        {
            std::lock_guard<std::mutex> lock(g_phase2NavMutex);
            if (g_phase2HasPendingNavTask && g_phase2PendingNavTask.serial == task.serial) {
                g_phase2HasPendingNavTask = false;
                claimed = true;
            }
        }
        if (!claimed) {
            continue;
        }

        if (!IsWindow(task.hwnd)) {
            co_await ResumeBackground{};
            continue;
        }

        co_await ResumeMainThread(task.hwnd);

        if (!g_imageEngine || task.path.empty()) {
            co_await ResumeBackground{};
            continue;
        }

        if (task.imageId != g_currentImageId.load() ||
            task.navToken != g_currentNavToken.load() ||
            GetPaneContext(PaneSlot::Primary).path != task.path) {
            g_isPhase2Debouncing.store(false, std::memory_order_release);
            co_await ResumeBackground{};
            continue;
        }


        DispatchNavigationToEngine(
            task.path,
            task.fileSize,
            task.navToken,
            task.navigatorIndex,
            task.dir);

        g_isPhase2Debouncing.store(false, std::memory_order_release);

        co_await ResumeBackground{};
    }
}

static void EnqueuePhase2NavigationTask(
    HWND hwnd,
    const std::wstring& path,
    uintmax_t fileSize,
    int navigatorIndex,
    uint64_t navToken,
    ImageID imageId,
    QuickView::BrowseDirection dir) {
    if (path.empty()) return;

    Phase2PendingNavTask task{};
    task.hwnd = hwnd;
    task.path = path;
    task.fileSize = fileSize;
    task.navigatorIndex = navigatorIndex;
    task.navToken = navToken;
    task.imageId = imageId;
    task.dir = dir;
    task.serial = ++g_phase2NavSerial;

    bool dropped = false;
    [[maybe_unused]] uint64_t droppedSerial = 0;
    ImageID droppedId = 0;
    {
        std::lock_guard<std::mutex> lock(g_phase2NavMutex);
        if (g_phase2HasPendingNavTask) {
            dropped = true;
            droppedSerial = g_phase2PendingNavTask.serial;
            droppedId = g_phase2PendingNavTask.imageId;
        }
        g_phase2PendingNavTask = std::move(task);
        g_phase2HasPendingNavTask = true;
    }

    if (dropped) {
        g_phase2DroppedNavTasks.fetch_add(1);
    }


    g_isPhase2Debouncing.store(true, std::memory_order_release);

    if (!g_phase2NavLoopRunning.exchange(true)) {
        RunPhase2DispatchLoop();
    }
}

} // namespace

// [v8.16] Added BrowseDirection to prevent resetting direction to IDLE
void StartNavigation(HWND hwnd, std::wstring path, [[maybe_unused]] bool showOSD, QuickView::BrowseDirection dir) {

    if (!g_imageEngine || path.empty()) return;
    g_waitingBootFrame = false;
    g_needsInitialPresentationReset = !g_preserveViewStateOnNextLoad;
    g_isLoading = true; // [Fix] Start loading state machine
    SyncDecodeProgressTimer(hwnd);

    // [Phase 3] Increment token FIRST (deprecated, kept for backward compatibility)
    uint64_t myToken = ++g_currentNavToken;
    
    // [ImageID] Compute stable hash from path - this is the new primary identifier
    ImageID myImageId = ComputePathHash(path);
    g_currentImageId.store(myImageId);
    
    // Only reset metadata when loading a NEW file (keep dims to avoid a window-size jump).
    if (GetPaneContext(PaneSlot::Primary).path != path) {
        auto& primaryMeta = GetPaneContext(PaneSlot::Primary).metadata;
        const UINT keepW = primaryMeta.Width;
        const UINT keepH = primaryMeta.Height;
        const int keepExif = primaryMeta.ExifOrientation;
        const bool keepAlpha = primaryMeta.hasAlpha;
        primaryMeta = {};
        primaryMeta.Width = keepW;
        primaryMeta.Height = keepH;
        primaryMeta.ExifOrientation = keepExif;
        primaryMeta.hasAlpha = keepAlpha;
        primaryMeta.OwnerImageId = 0;
    }
    
    GetPaneContext(PaneSlot::Primary).path = path; // Set target path immediately for UI consistency
    
 // [Fix] Reliable Titan Detection
    // Use the robust Phase 2 logic (which checks exact dimensions + file size) 
    // to determine if we should show the Titan decode progress bar.
    int idx = GetPaneContext(PaneSlot::Primary).navigator.FindIndex(path);
    uintmax_t fileSize = 0;
    if (idx != -1) {
        fileSize = GetPaneContext(PaneSlot::Primary).navigator.GetFileSize(idx);
    }
    const bool isTitanNav = ShouldUsePhase2TitanDebounce(path, fileSize);
    g_isNavigatingToTitan = isTitanNav;
    
    g_isBlurry = true; // Reset for new image
    g_imageQualityLevel = 0; // [v3.1] Reset Quality Level
    // [Visual Continuity] Keep old image's view orientation and metadata intact during background decode
    // to prevent rotation flicker/snapping before the new image arrives.

    // Phase 1: zero-latency placeholder chain
    // Cancel stale heavy work for Primary pane BEFORE Phase 1 to free CPU for placeholder rendering.
    g_imageEngine->CancelHeavyForSlot(PaneSlot::Primary);
    
    // [Fix] Invalidate TileManager immediately so stale tiles aren't drawn into new Titan surfaces!
    // If we only wait for Phase 2 DispatchImageLoad, 75ms of frames will draw old tiles on the new placeholder.
    if (g_imageEngine && g_imageEngine->GetTileManager()) {
        g_imageEngine->GetTileManager()->InvalidateAll();
    }

    // 1) Shell cache only (THUMBNAILONLY|INCACHEONLY)
    // 2) Immediate transparent 4x4 skeleton (never block UI)
    // 3) Async WIC embedded thumbnail upgrade (<= budget)
    PrimePhase1Placeholder(hwnd, path, myImageId);
    
    
    // Phase 2 Kick: queue-drop debounce (Titan only)
    if (isTitanNav) {
        EnqueuePhase2NavigationTask(hwnd, path, fileSize, idx, myToken, myImageId, dir);
    } else {
        DispatchNavigationToEngine(path, fileSize, myToken, idx, dir);
    }
}






FireAndForget LoadImageAsync(HWND hwnd, std::wstring path, bool showOSD, QuickView::BrowseDirection dir) {
    if (path.empty()) co_return;
    
    // Switch to UI thread if needed (though usually called from UI)
    // auto scheduler = co_await winrt::apartment_context(); // [Fix] winrt namespace not found, assume UI thread

    // [v4.1] Centralized Navigation Logic
    StartNavigation(hwnd, path, showOSD, dir);
    
    co_return; 
}




void NavigateEdge(HWND hwnd, bool toLast) {
    auto& nav = GetPaneContext(PaneSlot::Primary).navigator;
    if (nav.Count() <= 0) return;
    const std::wstring path = toLast ? nav.Last() : nav.First();
    if (!path.empty()) {
        LoadImageAsync(hwnd, path, true, toLast ? QuickView::BrowseDirection::FORWARD : QuickView::BrowseDirection::BACKWARD);
    }
}

// Folder navigation always loops and follows the Explorer sort order.
// View state is reset atomically in ProcessEngineEvents when the new image is
// presented, so the resident image does not snap while the next one decodes.
void Navigate(HWND hwnd, int direction) {
    auto& nav = GetPaneContext(PaneSlot::Primary).navigator;
    if (nav.Count() <= 0) return;

    const std::wstring path = (direction > 0) ? nav.Next() : nav.Previous();
    if (path.empty()) return;

    if (nav.HitEnd() && nav.Count() > 1) {
        wchar_t buf[64];
        swprintf_s(buf, L"Loop: %d / %zu", nav.Index() + 1, nav.Count());
        g_osd.Show(hwnd, buf, false);
    }
    LoadImageAsync(hwnd, path, true, (direction > 0) ? QuickView::BrowseDirection::FORWARD : QuickView::BrowseDirection::BACKWARD);
}

void OnPaint(HWND hwnd) {
    static LARGE_INTEGER lastTick = {};
    static LARGE_INTEGER freq = {};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = 0.016f; // Default
    if (lastTick.QuadPart > 0) {
        dt = (float)((double)(now.QuadPart - lastTick.QuadPart) / freq.QuadPart);
        if (dt > 0.2f) dt = 0.016f; // Cap spike (e.g. after long pause)
    }
    lastTick = now;

    ValidateRect(hwnd, nullptr); // Validate early so deferred Repaint requests survive
    if (!g_renderEngine) return;
    
    // [MIGRATED] Hover tracking moved to UIRenderer::UpdateHoverState
    
    const bool imageWasDirty = g_isImageDirty;
    if (g_isImageDirty) {
        g_isImageDirty = false; // Reset dirty flag BEFORE drawing (Consume flag)
    }
    
    // --- Performance Metrics Update ---
    // [Performance] Unguarded metric block removed. 
    // Metrics are now computed lazily in the Debug HUD block below.
    // ----------------------------------

    auto context = g_renderEngine->GetDeviceContext();
    if (context) {
        // === DIMENSION CALCULATIONS ===
        RECT rcClient = GetEffectiveClientRect(hwnd);
        float winPixelsW = (float)(rcClient.right - rcClient.left);
        float winPixelsH = (float)(rcClient.bottom - rcClient.top);
        
        float dpiX, dpiY;
        context->GetDpi(&dpiX, &dpiY);
        if (dpiX == 0) dpiX = 96.0f;
        if (dpiY == 0) dpiY = 96.0f;
        
        float logicW = winPixelsW * 96.0f / dpiX;
        float logicH = winPixelsH * 96.0f / dpiY;

        {
            // Canvas and image rendering live entirely in the DirectComposition visual tree.
            SyncDCompState(hwnd, winPixelsW, winPixelsH);

            // [Fix] Snapshot metadata to avoid dangling .c_str() if coroutine resets GetPaneContext(PaneSlot::Primary).metadata mid-paint.
            const auto titanMeta = GetPaneContext(PaneSlot::Primary).metadata; // Value copy - safe from concurrent reset

            // [Infinity Engine] Cascade Rendering Path
            bool isTitan = g_imageEngine && g_imageEngine->IsTitanModeEnabled() &&
                           !GetPaneContext(PaneSlot::Primary).path.empty() &&
                           titanMeta.Width > 0 && titanMeta.Height > 0;
            if (isTitan) {
                 // 1. Calculate Dimensions
                 float imgFullW = (float)titanMeta.Width;
                 float imgFullH = (float)titanMeta.Height;

                 // 2. Calculate Absolute Scale
                 float fitScale = std::min(logicW / imgFullW, logicH / imgFullH);
                 float absoluteZoom = fitScale * GetPaneContext(PaneSlot::Primary).view.Zoom; 
                 float invZoom = 1.0f / absoluteZoom;
                 
                 // Centers
                 float sCW = logicW / 2.0f;
                 float sCH = logicH / 2.0f;
                 float iCW = imgFullW / 2.0f;
                 float iCH = imgFullH / 2.0f;
                 
                 // Viewport Top-Left in Image Space
                 float viewL = (0.0f - sCW - GetPaneContext(PaneSlot::Primary).view.PanX) * invZoom + iCW;
                 float viewT = (0.0f - sCH - GetPaneContext(PaneSlot::Primary).view.PanY) * invZoom + iCH;
                 float viewW = logicW * invZoom;
                 float viewH = logicH * invZoom;
                 
                 QuickView::RegionRect vp = { (int)viewL, (int)viewT, (int)viewW, (int)viewH };
                 
                 // Calculate Base Preview Ratio (Preview / Original)
                 float baseRatio = 0.0f;
                 float previewW = GetPaneContext(PaneSlot::Primary).resource.GetSize().width;
                 float previewH = GetPaneContext(PaneSlot::Primary).resource.GetSize().height;
                 if (titanMeta.Width > 0 && titanMeta.Height > 0) {
                     float ratioW = previewW / (float)titanMeta.Width;
                     float ratioH = previewH / (float)titanMeta.Height;
                     baseRatio = std::min(ratioW, ratioH);
                     if (baseRatio > 1.0f) baseRatio = 1.0f;
                 }

                 // [No-DC JXL Guard] For fake/tiny placeholder bases, force tile scheduling immediately.
                 std::wstring fmtUpper = titanMeta.Format;
                 std::transform(fmtUpper.begin(), fmtUpper.end(), fmtUpper.begin(), ::towupper);
                 bool isJxlLike = (fmtUpper.contains(L"JXL") || fmtUpper.contains(L"JPEG XL"));
                 if (!isJxlLike && !GetPaneContext(PaneSlot::Primary).path.empty()) {
                     std::wstring pathLower = GetPaneContext(PaneSlot::Primary).path;
                     std::transform(pathLower.begin(), pathLower.end(), pathLower.begin(), ::towlower);
                     if (pathLower.ends_with(L".jxl")) isJxlLike = true;
                 }

                 constexpr float kVirtualNoDcRatio = 0.125f; // 1:8
                 bool fakeBase = (titanMeta.LoaderName.contains(L"Fake Base"));
                 bool tinyPreview = (previewW <= 2.0f || previewH <= 2.0f);
                 bool weakPreview = (previewW <= 16.0f || previewH <= 16.0f); // Expanded threshold for 4x4 or 8x8

                 if (fakeBase || tinyPreview) {
                     // Placeholder base (or missing base): force tiles on first frame.
                     baseRatio = 0.0f;
                 } else if (weakPreview || baseRatio < 0.001f) {
                     // Expanded safety net: if ratio is mathematically destroyed (< 0.1%),
                     // treat it as a weak shell/fallback and force reasonable tile layering limit (LOD3/4)
                     baseRatio = kVirtualNoDcRatio;
                 }

                 // Update Manager (Scheduling) - Guarded to prevent loop
                 // Defer consuming reseed latches until !g_isLoading so transition/Phase 1
                 // repaints never swallow the pending initial tile scheduling pass.
                 static QuickView::RegionRect lastVP = { -1, -1, -1, -1 };
                 static float lastAbsZoom = 0;
                 static ImageID lastTileImageId = 0;
                 static uint64_t lastDispatchSerial = 0;

                 // [Performance] Block TileManager from evaluating tiles until Base Layer finishes loading (!g_isLoading)
                 // This prevents the Phase1 thumbnail from triggering a flood of deep zoom tile
                 // decodes that starve the Base Layer threads.
                 if (!g_isLoading) {
                     ImageID curTileImageId = g_currentImageId.load();
                     bool imageChanged = (curTileImageId != lastTileImageId);
                     uint64_t curDispatchSerial = g_titanDispatchSerial.load(std::memory_order_acquire);
                     bool dispatchChanged = (curDispatchSerial != lastDispatchSerial);
                     bool forceReseed = g_forceTitanTileReseed.exchange(false, std::memory_order_acq_rel);
                     if (imageChanged) {
                         lastAbsZoom = -1.0f;
                         lastTileImageId = curTileImageId;
                     }
                     if (dispatchChanged) {
                         lastDispatchSerial = curDispatchSerial;
                     }

                     if (imageChanged || dispatchChanged || forceReseed || vp.x != lastVP.x || vp.y != lastVP.y || vp.w != lastVP.w || vp.h != lastVP.h || absoluteZoom != lastAbsZoom) {
                         if (imageChanged || dispatchChanged || forceReseed) {
                         }
                         g_imageEngine->UpdateTileViewport(vp, absoluteZoom, titanMeta.Width, titanMeta.Height, baseRatio, 0.0f, 0.0f);
                         lastVP = vp;
                         lastAbsZoom = absoluteZoom;
                     }
                 }
                 
                 // [Pure DComp] Render Titan View directly to DComp Surface
                 // [Fix] Pass visible rectangle for Culling (Image Space)
                 D2D1_RECT_F visibleRect = D2D1::RectF(viewL, viewT, viewL + viewW, viewT + viewH);
                 
                 HRESULT hrTile = g_compEngine->UpdateVirtualTiles(
                     g_imageEngine->GetTileManager().get(),
                     false,
                     &visibleRect
                 );
                 // [Throttle] Deferred tiles exist - request next frame to continue uploading
                 // Yield when context menu is open so DComp tile uploads never compete with menu presentation.
                 if (hrTile == S_FALSE && !QuickView::UI::Menu::GeekContextMenu::IsMenuOpen()) {
                     // [Fix] Do not use RequestRepaint (which relies on InvalidateRect).
                     // InvalidateRect might be cleared by ValidateRect if OnPaint hasn't returned.
                     // Force a new message into the queue to guarantee the loop continues.
                     PostMessageW(hwnd, WM_APP + 4, 0, 0); // WM_DEFERRED_REPAINT
                 }
            }
        }
        context->SetTransform(D2D1::Matrix3x2F::Identity());
        
        // === Input State Decay ===
        // Check if Warp state should expire (e.g. user stopped scrolling)
        if (g_inputController.Update()) {
            RequestRepaint(PaintLayer::Image); // State changed (Warp -> Static), redraw
        }

        RECT rect; GetClientRect(hwnd, &rect);

    }
    
    // Render UI to independent DComp Surface
    if (g_uiRenderer) {
        // Telemetry drives the decode progress line.
        if (g_imageEngine) {
            g_uiRenderer->SetTelemetry(g_imageEngine->GetTelemetry(false));
        }

        g_uiRenderer->SetWindowControlHover(g_winCtrlHoverState);
        g_uiRenderer->SetControlsVisible(g_showControls);
        g_uiRenderer->SetFullscreenState(g_isFullScreen);

        if (g_osd.IsVisible()) {
            std::wstring activeMsg;
            float activeProg = -1.0f;
            D2D1_COLOR_F activeColor = D2D1::ColorF(D2D1::ColorF::White);
            OSDPosition activePos = OSDPosition::Bottom;
            g_osd.GetActiveState(activeMsg, activeProg, activeColor, activePos);
            g_uiRenderer->SetOSD(activeMsg, 1.0f, activeColor, activePos, activeProg);
        } else {
            g_uiRenderer->SetOSD(L"", 0);
        }

        RECT rc; GetClientRect(hwnd, &rc);
        if (rc.right > 0 && rc.bottom > 0) {
            g_uiRenderer->OnResize((UINT)rc.right, (UINT)rc.bottom);
        }

        AnimationPlaybackState animState;
        auto& primaryRes = GetPaneContext(PaneSlot::Primary).resource;
        if (primaryRes.animator) {
            animState.IsAnimated = true;
            animState.IsPlaying = g_animPlaying;
            animState.TotalFrames = primaryRes.animator->GetTotalFrames();
            animState.HasAudio = primaryRes.animator->HasAudio();
            animState.CurrentFrameIndex = primaryRes.frameMeta.index;
        }
        g_uiRenderer->UpdateAnimationState(animState);

        // The info bar may need more room than the window was fitted with
        // (metadata and frame count arrive after the first fit).
        static bool s_fitInfoBarPosted = false;
        if (!s_fitInfoBarPosted && g_config.ShowInfoBar && g_config.ResizeWindowOnBrowseZoom && !g_isFullScreen && !IsZoomed(hwnd) && !IsIconic(hwnd) &&
            rc.right > 0 && (float)rc.right + 0.5f < GetMinWindowWidth()) {
            s_fitInfoBarPosted = true;
            PostMessageW(hwnd, WM_FIT_INFO_BAR, 0, 0);
        } else if ((float)rc.right + 0.5f >= GetMinWindowWidth()) {
            s_fitInfoBarPosted = false;
        }

        g_uiRenderer->Render(hwnd, dt);
        SyncDecodeProgressTimer(hwnd);
    }
    
    // Commit DirectComposition (Required for UI layer visibility)
    if (g_compEngine) g_compEngine->Commit();
}

void PerformSmartZoom(HWND hwnd, float newTotalScale, const POINT* centerPt, bool forceWindowLock, bool animateDisplay) {
    (void)animateDisplay;
    float currentTotalScale = GetCurrentTotalScale(hwnd);
    if (fabsf(newTotalScale - currentTotalScale) < 0.0001f) {
        return;
    }

    // Basic Eligibility Check
    // [Fix] Decouple "Ctrl Key" from "Force Lock". Accept explicit parameter.
    // Mouse Wheel passes 'isCtrl' (True). Keyboard Zoom passes 'False'.
    bool canResizeConfig = !IsZoomed(hwnd) && !g_isFullScreen && !forceWindowLock &&
                           g_config.ResizeWindowOnBrowseZoom; // off: zoom stays inside the window
    
    // Get Image Dimensions
    VisualState vs = GetVisualState();
    D2D1_SIZE_F effSize = GetVisualImageSize();
    float imgW = effSize.width;
    float imgH = effSize.height;
    
    if (imgW <= 0 || imgH <= 0) return;

    RECT rcCurrentClient{}; 
    rcCurrentClient = GetEffectiveClientRect(hwnd);
    const float currentWinW = (float)rcCurrentClient.right;
    const float currentWinH = (float)rcCurrentClient.bottom;
    const float currentGalleryH = 0.0f;
    float effCurrentWinH = currentWinH;
    if (effCurrentWinH < 1.0f) effCurrentWinH = 1.0f;

    // [Fix] Do not trigger auto-lock resize if we're just looking at the skeleton
    if (g_isLoading && imgW <= 16 && imgH <= 16) {
        canResizeConfig = false;
    }
    
    if (canResizeConfig) {
         // --- Precise Geometric Window-Resize Zoom Path ---
         RECT bounds = GetWindowExpansionBounds(hwnd);

         // 1. Get exact old client center in screen coordinates
         RECT rcWin{};
         GetWindowRect(hwnd, &rcWin);
         POINT ptOldClientOrigin = { rcCurrentClient.left, rcCurrentClient.top };
         ClientToScreen(hwnd, &ptOldClientOrigin);

         // [Asymmetric Screen Growth Expansion]
         // Allow window to grow to the full dimensions of the monitor workspace,
         // naturally utilizing all remaining screen space (top, bottom, left, right).
         int maxW = (bounds.right - bounds.left);
         int maxH = (bounds.bottom - bounds.top);
         
         const float galleryH = 0.0f;
         int targetW = (int)std::lround(vs.VisualSize.width * newTotalScale);
         int targetH = (int)std::lround(vs.VisualSize.height * newTotalScale + galleryH);
         

         // [Independent Axis Bounds Clamping]
         // Clamp each axis independently to monitor workspace dimensions.
         // This ensures narrow tall images expand horizontally when vertical space is exhausted,
         // and wide panoramic images expand vertically when horizontal space is exhausted.
         if (targetW > maxW) targetW = maxW;
         if (targetH > maxH) targetH = maxH;

         if (targetW < (int)std::lround(GetMinWindowWidth())) targetW = (int)std::lround(GetMinWindowWidth());
         if (targetH < (int)std::lround(GetMinWindowHeight())) targetH = (int)std::lround(GetMinWindowHeight());

         // 2. Compute target window outer rect
         const POINT* windowAnchor = centerPt;
         RECT targetRect = ExpandWindowRectToTargetWithinBounds(rcWin, targetW, targetH, bounds, windowAnchor);

         // [Zero-Flicker Geometry Guarantee]
         // Re-align targetW/targetH with actual targetRect physical dimensions after boundary containment,
         // ensuring SetWindowPos, SyncDCompState, and OnPaint all operate on 100% identical pixel dimensions.
         targetW = targetRect.right - targetRect.left;
         targetH = targetRect.bottom - targetRect.top;

         float effFinalWinH = (float)targetH - galleryH;
         if (effFinalWinH < 1.0f) effFinalWinH = 1.0f;
         float baseFit_next = ComputeBaseFitScaleForVisual(vs, (float)targetW, effFinalWinH);
         float targetZoomState = (baseFit_next > 0.0001f) ? (newTotalScale / baseFit_next) : 1.0f;

         // 3. Compute client border offsets
         const int borderLeft = ptOldClientOrigin.x - rcWin.left;
         const int borderTop = ptOldClientOrigin.y - rcWin.top;

         // Real screen positions of old and new client content centers
         const float oldCenterScreenX = (float)ptOldClientOrigin.x + currentWinW * 0.5f;
         const float oldCenterScreenY = (float)ptOldClientOrigin.y + effCurrentWinH * 0.5f;
         const float newCenterScreenX = (float)(targetRect.left + borderLeft) + (float)targetW * 0.5f;
         const float newCenterScreenY = (float)(targetRect.top + borderTop) + effFinalWinH * 0.5f;

         const float scaleRatio = (currentTotalScale > 0.0001f) ? (newTotalScale / currentTotalScale) : 1.0f;
         const float startPanX = GetPaneContext(PaneSlot::Primary).view.PanX;
         const float startPanY = GetPaneContext(PaneSlot::Primary).view.PanY;
         float targetPanX = 0.0f;
         float targetPanY = 0.0f;

         const float scaledW = vs.VisualSize.width * newTotalScale;
         const float scaledH = vs.VisualSize.height * newTotalScale;
         const float maxPanX = (std::max)(0.0f, (scaledW - (float)targetW) * 0.5f);
         const float maxPanY = (std::max)(0.0f, (scaledH - effFinalWinH) * 0.5f);

         if (maxPanX <= 0.5f && maxPanY <= 0.5f) {
             // [Pure Window Resize Zoom]
             // The outer window boundaries already accurately scale and anchor to mouse/center.
             // Keep content strictly centered inside viewport to prevent conflicting internal shifts and jitter.
             targetPanX = 0.0f;
             targetPanY = 0.0f;
         } else {
             // [Overflow Zoom]
             // Window size is clamped by screen or max limits. Engage internal viewport translation.
             if (windowAnchor) {
                 const float dx_old = (float)windowAnchor->x - oldCenterScreenX;
                 const float dy_old = (float)windowAnchor->y - oldCenterScreenY;
                 const float dx_new = (float)windowAnchor->x - newCenterScreenX;
                 const float dy_new = (float)windowAnchor->y - newCenterScreenY;

                 targetPanX = startPanX * scaleRatio + (dx_new - scaleRatio * dx_old);
                 targetPanY = startPanY * scaleRatio + (dy_new - scaleRatio * dy_old);
             } else {
                 const float deltaCenterX = newCenterScreenX - oldCenterScreenX;
                 const float deltaCenterY = newCenterScreenY - oldCenterScreenY;
                 targetPanX = startPanX * scaleRatio - deltaCenterX;
                 targetPanY = startPanY * scaleRatio - deltaCenterY;
             }

             if (maxPanX <= 0.5f) {
                 targetPanX = 0.0f;
             } else {
                 targetPanX = (std::clamp)(targetPanX, -maxPanX, maxPanX);
             }

             if (maxPanY <= 0.5f) {
                 targetPanY = 0.0f;
             } else {
                 targetPanY = (std::clamp)(targetPanY, -maxPanY, maxPanY);
             }
         }

         // Direct Mode - Snap to target immediately with atomic DComp barrier
         GetPaneContext(PaneSlot::Primary).view.Zoom = targetZoomState;
         GetPaneContext(PaneSlot::Primary).view.PanX = targetPanX;
         GetPaneContext(PaneSlot::Primary).view.PanY = targetPanY;

         const bool windowRectChanged = (targetRect.left != rcWin.left || 
                                         targetRect.top != rcWin.top || 
                                         targetRect.right != rcWin.right || 
                                         targetRect.bottom != rcWin.bottom);
         if (windowRectChanged) {
             // [VSync Pre-Alignment Barrier] Align to the start of a fresh DWM VSync cycle
             // before moving the window, guaranteeing SetWindowPos, SyncDCompState, and OnPaint
             // all execute cleanly within the SAME VBlank frame window.
             DwmFlush();
             ProgrammaticResizeScope resizeScope;
             SetWindowPos(hwnd, nullptr, targetRect.left, targetRect.top, 
                          targetRect.right - targetRect.left, targetRect.bottom - targetRect.top, 
                          SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW);
         }

         SyncDCompState(hwnd, (float)targetW, (float)targetH, false);

         // [Atomic UI Presentation] Synchronously render OSD and UI in the exact same frame,
         // eliminating OSD stretching or lag during mouse wheel scrolling.
         ShowZoomOsd(hwnd, newTotalScale);
         OnPaint(hwnd);

         if (g_compEngine) g_compEngine->Commit();
    } else {
         // --- Standard Zoom Path (Locked Window) ---
         float winW = currentWinW;
         float winH = currentWinH;
         float galleryH = currentGalleryH;
         float effWinH = effCurrentWinH;
         
         const float baseFit = ComputeBaseFitScaleForVisual(vs, winW, effWinH);
         if (baseFit <= 0.0001f) return;
         
         float oldZoom = GetPaneContext(PaneSlot::Primary).view.Zoom;
         if (oldZoom < 0.0001f) oldZoom = 0.0001f;
         float newZoom = newTotalScale / baseFit;
         
         // Apply Zoom Ratio to Pan respecting MouseAnchoredWindowZoom config
         const POINT* viewportAnchor = centerPt;
         if (viewportAnchor) {
             float zoomRatio = newZoom / oldZoom;
             POINT pt = *viewportAnchor;
             ScreenToClient(hwnd, &pt);
             
             float mouseX = (float)pt.x;
             float mouseY = (float)pt.y;
             float winCenterX = winW / 2.0f;
             float winCenterY = winH / 2.0f + galleryH / 2.0f;
             
             float dx = mouseX - winCenterX;
             float dy = mouseY - winCenterY;
             
             GetPaneContext(PaneSlot::Primary).view.PanX = GetPaneContext(PaneSlot::Primary).view.PanX * zoomRatio + dx * (1.0f - zoomRatio);
             GetPaneContext(PaneSlot::Primary).view.PanY = GetPaneContext(PaneSlot::Primary).view.PanY * zoomRatio + dy * (1.0f - zoomRatio);
         } else {
             // Center Zoom (for Keyboard or when MouseAnchoredWindowZoom is disabled)
             float zoomRatio = newZoom / oldZoom;
             GetPaneContext(PaneSlot::Primary).view.PanX *= zoomRatio;
             GetPaneContext(PaneSlot::Primary).view.PanY *= zoomRatio;
         }

         // [Zero-Jitter Viewport Clamping]
         // When zoomed out to fit or smaller, strictly snap to center (Pan = 0).
         const float scaledW = vs.VisualSize.width * newTotalScale;
         const float scaledH = vs.VisualSize.height * newTotalScale;
         const float maxPanX = (std::max)(0.0f, (scaledW - winW) * 0.5f);
         const float maxPanY = (std::max)(0.0f, (scaledH - effWinH) * 0.5f);

         if (maxPanX <= 0.5f) {
             GetPaneContext(PaneSlot::Primary).view.PanX = 0.0f;
         } else {
             GetPaneContext(PaneSlot::Primary).view.PanX = (std::clamp)(GetPaneContext(PaneSlot::Primary).view.PanX, -maxPanX, maxPanX);
         }

         if (maxPanY <= 0.5f) {
             GetPaneContext(PaneSlot::Primary).view.PanY = 0.0f;
         } else {
             GetPaneContext(PaneSlot::Primary).view.PanY = (std::clamp)(GetPaneContext(PaneSlot::Primary).view.PanY, -maxPanY, maxPanY);
         }
         
         GetPaneContext(PaneSlot::Primary).view.Zoom = newZoom;

         if (g_compEngine && g_compEngine->IsInitialized()) {
              SyncDCompState(hwnd, winW, winH, false);
              ShowZoomOsd(hwnd, newTotalScale);
              OnPaint(hwnd);
              g_compEngine->Commit();
         } else {
             ShowZoomOsd(hwnd, newTotalScale);
         }
    }

}



// [v10.5] Animation Frame Stepping Helper
// Shows frame `target` of the current animation. Playback state is left as is;
// a playing animation continues from the new frame.
static void SeekAnimationToFrame(HWND hwnd, uint32_t target);

void HandleAnimFrameStep(HWND hwnd, bool forward) {
    if (!GetPaneContext(PaneSlot::Primary).resource.animator) return;

    // Pause if playing
    if (g_animPlaying) {
        g_animPlaying = false;
        KillTimer(hwnd, IDT_ANIMATION);
        g_osd.Show(hwnd, AppStrings::g.OSD_AnimPaused, true);
    }

    uint32_t total = GetPaneContext(PaneSlot::Primary).resource.animator->GetTotalFrames();
    if (total <= 1) return;

    uint32_t current = GetPaneContext(PaneSlot::Primary).resource.frameMeta.index;
    uint32_t target = 0;
    if (forward) {
        target = (current + 1) % total;
    } else {
        target = (current > 0) ? current - 1 : total - 1;
    }
    SeekAnimationToFrame(hwnd, target);
}

static void SeekAnimationToFrame(HWND hwnd, uint32_t target) {
    if (!GetPaneContext(PaneSlot::Primary).resource.animator) return;
    std::shared_ptr<QuickView::RawImageFrame> nextFrame;
    {
        extern std::mutex g_animatorMutex;
        std::lock_guard<std::mutex> lock(g_animatorMutex);
        nextFrame = GetPaneContext(PaneSlot::Primary).resource.animator->SeekToFrame(target);
    }
    if (nextFrame && nextFrame->pixels) {
        ComPtr<ID2D1Bitmap> newBitmap;
        if (SUCCEEDED(g_renderEngine->UploadRawFrameToGPU(*nextFrame, &newBitmap))) {
            GetPaneContext(PaneSlot::Primary).resource.bitmap = newBitmap;
            GetPaneContext(PaneSlot::Primary).resource.frameMeta = nextFrame->frameMeta;
            RenderImageToDComp(hwnd, GetPaneContext(PaneSlot::Primary).resource, true);
            if (g_compEngine) {
                RECT rc = GetEffectiveClientRect(hwnd);
                SyncDCompState(hwnd, (float)rc.right, (float)rc.bottom, false);
                g_compEngine->Commit();
            }
            RequestRepaint(PaintLayer::Image | PaintLayer::Dynamic | PaintLayer::Static);
            if (g_animPlaying) SyncAnimationPlaybackTimers(hwnd); // continue from here
        }
    }
}
















// [RAW+JPEG Pairing] Recycle one or more files in a single Shell operation
// (double-null-terminated path list). Returns true on success.
static bool RecycleFiles(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    std::wstring buf;
    for (const auto& p : paths) { buf.append(p); buf.push_back(L'\0'); }
    buf.push_back(L'\0'); // final double-null terminator
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    op.pFrom = buf.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
    return SHFileOperationW(&op) == 0;
}







