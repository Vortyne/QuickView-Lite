#include "UIRenderer.h"
#include "StringUtils.h"
#include "AppStrings.h"
#include <Shlwapi.h>
#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "version.lib")
#include <algorithm>
#include <cmath>
#include <vector>

#include "ImageEngine.h"
#include "GeekIconRenderer.h"
#include "AppContext.h"
#include "PaneContext.h"
#include "FileNavigator.h"

extern ImageEngine* g_pImageEngine;
extern FileNavigator& g_navigator;
extern RuntimeConfig g_runtime;
extern bool g_isLeftPaneDecoding;
extern bool g_isNavigatingToTitan;
extern ViewState& g_viewState;
extern CImageLoader::ImageMetadata& g_currentMetadata;
extern std::wstring& g_imagePath;
extern AppConfig g_config;
extern int GetCurrentZoomPercent();
extern int GetDockedInfoBarHeight();
extern int GetPlaybackBarHeight();
extern int GetInfoBarRowHeight();

static void GetMaximizedWindowPaddings(HWND hwnd, bool isFullscreen, float& outPadX, float& outPadY) {
    outPadX = 0.0f;
    outPadY = 0.0f;
    if (!hwnd || isFullscreen || !IsZoomed(hwnd)) return;

    // Measure actual client-area overflow past the monitor work area.
    // When WM_NCCALCSIZE clamps maximized bounds to rcWork, this resolves to 0.
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!hMon) return;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    POINT ptClientOrigin{ 0, 0 };
    if (GetMonitorInfoW(hMon, &mi) && ClientToScreen(hwnd, &ptClientOrigin)) {
        outPadX = static_cast<float>((std::max)(0L, mi.rcWork.left - ptClientOrigin.x));
        outPadY = static_cast<float>((std::max)(0L, mi.rcWork.top - ptClientOrigin.y));
    }
}

static bool IsLightThemeActive() {
    return QuickView::UI::Theme::ResolveEffectiveLightTheme();
}

static bool PointInRect(float x, float y, const D2D1_RECT_F& rect) {
    return x >= rect.left && x <= rect.right && y >= rect.top && y <= rect.bottom;
}

namespace {
static int ClampToInt(float value, int low, int high) {
    if (high < low) return low;
    const int rounded = static_cast<int>(std::lround(value));
    return (std::clamp)(rounded, low, high);
}

[[maybe_unused]] static void DrawTextWithFourWayShadow(
    ID2D1DeviceContext* dc,
    const wchar_t* text,
    UINT32 length,
    IDWriteTextFormat* format,
    const D2D1_RECT_F& rect,
    ID2D1Brush* textBrush,
    ID2D1Brush* shadowBrush,
    float shadowOffset)
{
    if (!dc || !text || !format || !textBrush) return;
    if (shadowBrush && shadowOffset > 0.0f) {
        dc->DrawText(text, length, format, D2D1::RectF(rect.left - shadowOffset, rect.top, rect.right - shadowOffset, rect.bottom), shadowBrush);
        dc->DrawText(text, length, format, D2D1::RectF(rect.left + shadowOffset, rect.top, rect.right + shadowOffset, rect.bottom), shadowBrush);
        dc->DrawText(text, length, format, D2D1::RectF(rect.left, rect.top - shadowOffset, rect.right, rect.bottom - shadowOffset), shadowBrush);
        dc->DrawText(text, length, format, D2D1::RectF(rect.left, rect.top + shadowOffset, rect.right, rect.bottom + shadowOffset), shadowBrush);
    }
    dc->DrawText(text, length, format, rect, textBrush);
}
}

// ============================================================================
// UIRenderer Implementation - 3-Layer Architecture
// ============================================================================

HRESULT UIRenderer::Initialize(CompositionEngine* compEngine, IDWriteFactory* dwriteFactory) {
    if (!compEngine || !dwriteFactory) return E_INVALIDARG;
    
    m_compEngine = compEngine;
    m_dwriteFactory = dwriteFactory;
    
    // Mark all layers dirty for initial render
    m_isStaticDirty = true;
    m_isDynamicDirty = true;
    
    return S_OK;
}

void UIRenderer::ResetTextFormats() {
    m_osdFormat.Reset();
    m_panelFormat.Reset();
    m_welcomeTitleFormat.Reset();
    m_welcomeSubtitleFormat.Reset();
    m_welcomeBtnFormat.Reset();
}

void UIRenderer::SetUIScale(float scale) {
    if (scale < 0.75f) scale = 0.75f;
    if (scale > 4.0f) scale = 4.0f;
    if (fabsf(m_uiScale - scale) < 0.001f) return;

    m_uiScale = scale;
    m_osdFormat.Reset();
    m_panelFormat.Reset();
    m_welcomeTitleFormat.Reset();
    m_welcomeSubtitleFormat.Reset();
    m_welcomeBtnFormat.Reset();
    MarkStaticDirty();
    MarkDynamicDirty();
}


// ============================================================================
// State Injection Methods (Decoupling from main.cpp globals)
// ============================================================================

void UIRenderer::UpdateMetadata(const CImageLoader::ImageMetadata& metadata, const std::wstring& imagePath) {
    m_metadata = metadata;
    m_imagePath = imagePath;
    g_imagePath = imagePath;
    MarkStaticDirty();
}

void UIRenderer::UpdateViewState(const ViewState& viewState) {
    m_viewState = viewState;
}

void UIRenderer::UpdateHoverState(POINT mousePos) {
    m_lastMousePos = mousePos;
    if (!g_imagePath.empty()) return;

    const int oldHover = m_hoverWelcomeBtn;
    if (PointInRect((float)mousePos.x, (float)mousePos.y, m_welcomeOpenFileRect)) {
        m_hoverWelcomeBtn = 1;
    } else if (PointInRect((float)mousePos.x, (float)mousePos.y, m_welcomeOpenFolderRect)) {
        m_hoverWelcomeBtn = 2;
    } else {
        m_hoverWelcomeBtn = 0;
    }
    if (m_hoverWelcomeBtn != oldHover) {
        MarkStaticDirty();
        extern void RequestRepaint(QuickView::PaintLayer layer);
        RequestRepaint(QuickView::PaintLayer::Static);
    }
}

void UIRenderer::UpdateAnimationState(const AnimationPlaybackState& animState) {
    bool dirty = false;
    if (m_animState.IsAnimated != animState.IsAnimated) dirty = true;
    if (m_animState.IsPlaying != animState.IsPlaying) dirty = true;
    if (m_animState.CurrentFrameIndex != animState.CurrentFrameIndex) dirty = true;
    
    m_animState = animState;
    if (dirty) {
        MarkStaticDirty();  // Toolbar buttons might change
        MarkDynamicDirty(); // Scrubber and UI might change
    }
}

// ============================================================================
// Hit Testing
// ============================================================================

HitTestResult UIRenderer::HitTest(float x, float y) {
    HitTestResult result;
    if (g_imagePath.empty()) {
        if (PointInRect(x, y, m_welcomeOpenFileRect)) {
            result.type = UIHitResult::WelcomeOpenFile;
        } else if (PointInRect(x, y, m_welcomeOpenFolderRect)) {
            result.type = UIHitResult::WelcomeOpenFolder;
        }
    }
    return result;
}

// ============================================================================
// Text Measurement Helpers
// ============================================================================

float UIRenderer::MeasureTextWidth(std::wstring_view text, IDWriteTextFormat* format) const {
    IDWriteTextFormat* useFormat = format ? format : m_panelFormat.Get();
    if (text.empty() || !useFormat || !m_dwriteFactory) return 0.0f;
    
    ComPtr<IDWriteTextLayout> layout;
    m_dwriteFactory->CreateTextLayout(
        text.data(), (UINT32)text.length(),
        useFormat, 2000.0f, 100.0f, &layout
    );
    
    if (!layout) return 0.0f;
    
    DWRITE_TEXT_METRICS metrics;
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        return metrics.widthIncludingTrailingWhitespace;
    }
    return 0.0f;
}

float UIRenderer::MeasureTextHeight(std::wstring_view text, IDWriteTextFormat* format, float maxWidth) {
    IDWriteTextFormat* useFormat = format ? format : m_panelFormat.Get();
    if (text.empty() || !useFormat || !m_dwriteFactory) return 0.0f;
    
    ComPtr<IDWriteTextLayout> layout;
    m_dwriteFactory->CreateTextLayout(
        text.data(), (UINT32)text.length(),
        useFormat, maxWidth, 1000.0f, &layout
    );
    
    if (!layout) return 0.0f;
    
    DWRITE_TEXT_METRICS metrics;
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        return metrics.height;
    }
    return 0.0f;
}

std::wstring UIRenderer::MakeMiddleEllipsis(float maxWidth, std::wstring_view text, IDWriteTextFormat* format) {
    if (text.empty()) return std::wstring(text);
    
    // Quick check full text
    float fullWidth = MeasureTextWidth(text, format);
    if (fullWidth <= maxWidth) return std::wstring(text);
    
    float ellipsisWidth = MeasureTextWidth(L"...", format);
    float availWidth = maxWidth - ellipsisWidth;
    if (availWidth <= 0) return L"...";
    
    // Binary Search for Maximum 'Keep Characters'
    size_t minLen = 2; // At least 1 char on each side
    size_t maxLen = text.length() - 1; 
    std::wstring bestResult = std::wstring(text.substr(0, 1)) + L"..." + std::wstring(text.substr(text.length() - 1)); // Baseline fallback
    
    while (minLen <= maxLen) {
        size_t mid = minLen + (maxLen - minLen) / 2;
        size_t keepEnd = mid / 2;
        size_t keepStart = mid - keepEnd;
        
        std::wstring candidate = std::wstring(text.substr(0, keepStart)) + L"..." + std::wstring(text.substr(text.length() - keepEnd));
        float w = MeasureTextWidth(candidate, format);
        
        if (w <= maxWidth) {
            bestResult = candidate;
            minLen = mid + 1; // Try more chars
        } else {
            maxLen = mid - 1; // Too long, try fewer
        }
    }
    
    return bestResult;
}

std::wstring UIRenderer::MakeEndEllipsis(float maxWidth, std::wstring_view text, IDWriteTextFormat* format) {
    if (text.empty()) return std::wstring(text);
    
    float fullWidth = MeasureTextWidth(text, format);
    if (fullWidth <= maxWidth) return std::wstring(text);
    
    float ellipsisWidth = MeasureTextWidth(L"...", format);
    float availWidth = maxWidth - ellipsisWidth;
    if (availWidth <= 0) return L"...";
    
    // Binary search for optimal length
    size_t lo = 0, hi = text.length();
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        float w = MeasureTextWidth(text.substr(0, mid), format);
        if (w <= availWidth) lo = mid;
        else hi = mid - 1;
    }
    
    return std::wstring(text.substr(0, lo)) + L"...";
}

void UIRenderer::SetOSD(const std::wstring& text, float opacity, D2D1_COLOR_F color, OSDPosition pos, float progress) {
    m_osdText = text;
    m_osdOpacity = opacity;
    m_osdColor = color;
    m_osdPos = pos;
    m_osdProgress = progress;
    MarkOSDDirty();
}


RECT UIRenderer::CalculateOSDDirtyRect() {
    const float s = m_uiScale;
    float paddingH = 30.0f * s; (void)paddingH;
    float paddingV = 15.0f * s; (void)paddingV;
    float maxOSDWidth = 800.0f * s;  // Estimated max
    float maxOSDHeight = 80.0f * s;  // Estimated max
    
    // Conservative coverage
    float toastW = std::min(maxOSDWidth, (float)m_width * 0.8f);
    float toastH = maxOSDHeight;
    
    float x = (m_width - toastW) / 2.0f;
    float y = 0.0f;
    
    if (m_osdPos == OSDPosition::Top) {
        y = 60.0f * s; // Top offset
    } else if (m_osdPos == OSDPosition::TopRight) {
        x = m_width - toastW - 20.0f * s;
        y = 55.0f * s;
    } else {
        // Same anchor as DrawOSD: above the bottom bars and playback controls.
        y = (std::min)((float)m_height - toastH - 100.0f * s, BottomChromeTop() - toastH - 16.0f * s);
    }
    
    // Expand margin
    const float MARGIN = 10.0f * s;
    x = std::max(0.0f, x - MARGIN);
    y = std::max(0.0f, y - MARGIN);
    float right = std::min((float)m_width, x + toastW + MARGIN * 2);
    float bottom = std::min((float)m_height, y + toastH + MARGIN * 2);
    
    // Merge with previous frame rect (to clear old position)
    if (m_lastOSDRect.right > 0) {
        x = std::min(x, m_lastOSDRect.left);
        y = std::min(y, m_lastOSDRect.top);
        right = std::max(right, m_lastOSDRect.right);
        bottom = std::max(bottom, m_lastOSDRect.bottom);
    }
    
    // Save current rect
    m_lastOSDRect = D2D1::RectF(x, y, right, bottom);
    
    return RECT{ (LONG)x, (LONG)y, (LONG)right, (LONG)bottom };
}

void UIRenderer::EnsureTextFormats() {
    if (!m_dwriteFactory) return;
    const float s = m_uiScale;
    
    if (!m_osdFormat) {
        m_dwriteFactory->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f * s, AppStrings::g.CurrentLocale, &m_osdFormat
        );
        if (m_osdFormat) {
            m_osdFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_osdFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    }
    
    if (!m_panelFormat) {
        m_dwriteFactory->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            g_config.InfoBarFontSize * s, AppStrings::g.CurrentLocale, &m_panelFormat
        );
        if (m_panelFormat) {
            m_panelFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            m_panelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    if (!m_welcomeTitleFormat) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 24.0f * s,
          AppStrings::g.CurrentLocale, &m_welcomeTitleFormat);
      if (m_welcomeTitleFormat) {
        m_welcomeTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_welcomeTitleFormat->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }

    if (!m_welcomeSubtitleFormat) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f * s,
          AppStrings::g.CurrentLocale, &m_welcomeSubtitleFormat);
      if (m_welcomeSubtitleFormat) {
        m_welcomeSubtitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_welcomeSubtitleFormat->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }

    if (!m_welcomeBtnFormat) {
      m_dwriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f * s,
          AppStrings::g.CurrentLocale, &m_welcomeBtnFormat);
      if (m_welcomeBtnFormat) {
        m_welcomeBtnFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        m_welcomeBtnFormat->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
      }
    }
}

void UIRenderer::OnResize(UINT width, UINT height) {
    if (width == m_width && height == m_height) return;

    m_width = width;
    m_height = height;

    if (m_compEngine && width > 0 && height > 0) {
        m_compEngine->Resize(width, height);
    }

    MarkStaticDirty();
    MarkDynamicDirty();
}
// ============================================================================
// Main Render Entry Point
// ============================================================================

bool UIRenderer::RenderAll(HWND hwnd, float /*deltaTime*/) {
    if (!m_compEngine || !m_compEngine->IsInitialized()) return false;

    bool rendered = false;
    EnsureTextFormats();

    // ===== Static Layer (Low-frequency updates) =====
    if (m_isStaticDirty) {
        ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Static, nullptr);
        if (dc) {
            RenderStaticLayer(dc, hwnd);
            m_compEngine->EndLayerUpdate(UILayer::Static);
            m_isStaticDirty = false;
            rendered = true;
        }
    }

    // ===== Dynamic Layer (Topmost, High Freq) =====
    if (m_isDynamicDirty) {
        // Only the OSD changed: update just its rect.
        const bool useOSDDirtyRect = m_osdDirty && !m_dynamicFullDirty;

        if (useOSDDirtyRect && m_osdOpacity > 0.01f) {
            RECT osdRect = CalculateOSDDirtyRect();
            ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Dynamic, &osdRect);
            if (dc) {
                ComPtr<ID2D1SolidColorBrush> whiteBrush;
                dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);
                m_whiteBrush = whiteBrush;
                DrawOSD(dc, hwnd);
                m_compEngine->EndLayerUpdate(UILayer::Dynamic);
                rendered = true;
            }
        } else {
            ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Dynamic, nullptr);
            if (dc) {
                RenderDynamicLayer(dc, hwnd);
                m_compEngine->EndLayerUpdate(UILayer::Dynamic);
                rendered = true;
            }
        }

        m_isDynamicDirty = false;
        m_osdDirty = false;
        m_dynamicFullDirty = false;
    }

    return rendered;
}

// ============================================================================
// Static Layer: Toolbar, Window Controls, Info Panel, Settings
// ============================================================================

void UIRenderer::RenderStaticLayer(ID2D1DeviceContext* dc, HWND hwnd) {
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));

    const auto& themePal = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> whiteBrush, blackBrush, accentBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.6f), &blackBrush);
    dc->CreateSolidColorBrush(themePal.accentFill, &accentBrush);
    m_whiteBrush = whiteBrush;
    m_blackBrush = blackBrush;
    m_accentBrush = accentBrush;

    if (g_imagePath.empty()) {
        extern bool g_isBootingWithImage;
        if (!g_isBootingWithImage) {
            DrawWelcomeScreen(dc);
            DrawSettingsPanel(dc);
            DrawWindowControls(dc, hwnd);
            DrawWin10WindowBorder(dc, hwnd);
        }
        return;
    }

    if (g_config.ShowInfoBar) {
        DrawInfoBar(dc);
    }
    DrawPlaybackBar(dc);
    DrawSettingsPanel(dc);
    DrawRenamePanel(dc);

    // Window controls always drawn last (topmost)
    DrawWindowControls(dc, hwnd);
    DrawWin10WindowBorder(dc, hwnd);
}

// ============================================================================
// Bottom info bar
// ============================================================================
// One line, centred at the bottom: position, file name, dimensions, size,
// zoom (and frame counter for animations). Only the file name is shortened,
// and only when the whole line would not fit in the window.

static std::wstring FormatBytesShort(uint64_t bytes) {
    wchar_t buf[32];
    constexpr double kb = 1024.0, mb = kb * 1024.0, gb = mb * 1024.0;
    if (bytes >= (uint64_t)gb)      swprintf_s(buf, L"%.2f GB", bytes / gb);
    else if (bytes >= (uint64_t)mb) swprintf_s(buf, L"%.2f MB", bytes / mb);
    else if (bytes >= (uint64_t)kb) swprintf_s(buf, L"%.1f KB", bytes / kb);
    else                            swprintf_s(buf, L"%llu B", (unsigned long long)bytes);
    return buf;
}

// Text pieces of the info bar: "i / n · " + file name + " · W × H · size · zoom · frame".
// forMeasure widens the parts that change while viewing (zoom, frame counter,
// paused tag) to their widest form, so a window sized from it never truncates.
static constexpr const wchar_t* kInfoSep = L"   ·   ";

std::wstring UIRenderer::InfoBarFileName() const {
    return g_imagePath.substr(g_imagePath.find_last_of(L"\\/") + 1);
}

std::vector<UIRenderer::InfoProp> UIRenderer::BuildInfoProps() const {
    std::vector<InfoProp> props;
    auto zeros = [](size_t n) { return std::wstring((std::max<size_t>)(n, 1), L'0'); };
    wchar_t buf[128];

    if (g_navigator.Count() > 0) {
        const size_t count = g_navigator.Count();
        const size_t index = static_cast<size_t>(g_navigator.Index() + 1);
        const size_t d = std::to_wstring(count).size();
        props.push_back({ std::to_wstring(index) + L" / " + std::to_wstring(count), zeros(d) + L" / " + zeros(d) });
    }
    if (g_currentMetadata.Width > 0 && g_currentMetadata.Height > 0) {
        swprintf_s(buf, L"%u × %u", g_currentMetadata.Width, g_currentMetadata.Height);
        props.push_back({ buf, L"0000 × 0000" });
    }
    if (g_currentMetadata.FileSize > 0) {
        props.push_back({ FormatBytesShort(g_currentMetadata.FileSize), L"000.0 KB" });
    }
    props.push_back({ std::to_wstring(GetCurrentZoomPercent()) + L"%", L"000%" });
    return props;
}

float UIRenderer::LayoutInfoProps(const std::vector<InfoProp>& props, std::vector<float>& slotW) const {
    slotW.clear();
    float total = 0.0f;
    const float sepW = MeasureTextWidth(kInfoSep, m_panelFormat.Get());
    for (size_t i = 0; i < props.size(); ++i) {
        // Typical values fit the template's slot; an unusually long one widens it.
        const float w = (std::max)(MeasureTextWidth(props[i].sizeTemplate, m_panelFormat.Get()),
                                   MeasureTextWidth(props[i].text, m_panelFormat.Get()));
        slotW.push_back(std::ceil(w));
        total += slotW.back() + (i > 0 ? sepW : 0.0f);
    }
    return total;
}

float UIRenderer::GetInfoBarRequiredWidth() {
    if (!g_config.ShowInfoBar || g_imagePath.empty()) return 0.0f;
    EnsureTextFormats();
    if (!m_panelFormat) return 0.0f;
    std::vector<float> slotW;
    const float propsW = LayoutInfoProps(BuildInfoProps(), slotW);
    const float nameW = MeasureTextWidth(InfoBarFileName(), m_panelFormat.Get());
    const float s = m_uiScale;
    const float fs = g_config.InfoBarFontSize / 12.0f;
    return std::ceil((std::max)(propsW, nameW) + 2.0f * (12.0f * fs * s + 8.0f * s) + 2.0f); // padX + margin each side
}

// ============================================================================
// Playback controls (animated images)
// ============================================================================
float UIRenderer::BottomChromeTop() const {
    float top = (float)m_height;
    if (g_imagePath.empty()) return top;
    if (g_config.InfoBarDocked) {
        return top - (float)GetDockedInfoBarHeight();
    }
    if (g_config.ShowInfoBar) {
        top = (float)m_height - (float)GetInfoBarRowHeight() - 8.0f * m_uiScale;
    }
    const PlaybackLayout L = GetPlaybackLayout();
    if (L.visible) top = (std::min)(top, L.bar.top);
    return top;
}

UIRenderer::PlaybackLayout UIRenderer::GetPlaybackLayout() const {
    PlaybackLayout L;
    const float rowH = (float)GetPlaybackBarHeight();
    if (rowH <= 0.0f || g_imagePath.empty() || m_width == 0 || m_height == 0) return L;
    const float s = m_uiScale;
    // Frame counter slot, sized from the total's digit count so it never jitters.
    const std::wstring counterTemplate = FrameCounterText(true);
    const float counterW = std::ceil(m_panelFormat ? MeasureTextWidth(counterTemplate, m_panelFormat.Get())
                                                   : 7.5f * (g_config.InfoBarFontSize / 12.0f) * s * (float)counterTemplate.size());

    if (g_config.InfoBarDocked) {
        // Its own row in the bottom frame, directly above the info row.
        const float top = (float)m_height - (float)GetDockedInfoBarHeight();
        L.bar = D2D1::RectF(0.0f, top, (float)m_width, top + rowH);
    } else {
        // Floating pill above the floating info bar.
        const float margin = 8.0f * s;
        const float infoH = g_config.ShowInfoBar ? (float)GetInfoBarRowHeight() + 6.0f * s : 0.0f;
        const float w = (std::min)((float)m_width - 2.0f * margin, 560.0f * s);
        const float left = std::round(((float)m_width - w) * 0.5f);
        const float bottom = (float)m_height - margin - infoH;
        L.bar = D2D1::RectF(left, bottom - rowH, left + w, bottom);
    }

    if (g_config.InfoBarDocked) {
        // Buttons centred on top, seek bar across the full width underneath.
        const float trackH = 14.0f * s;
        L.track = D2D1::RectF(L.bar.left + 14.0f * s, L.bar.bottom - trackH - 2.0f * s, L.bar.right - 14.0f * s, L.bar.bottom - 2.0f * s);
        const float btnTop = L.bar.top + 2.0f * s;
        const float btn = (std::max)(16.0f * s, L.track.top + 2.0f * s - btnTop);
        const float cx = std::round((L.bar.left + L.bar.right) * 0.5f);
        L.play = D2D1::RectF(cx - btn * 0.5f, btnTop, cx + btn * 0.5f, btnTop + btn);
        L.prev = D2D1::RectF(L.play.left - btn - 6.0f * s, btnTop, L.play.left - 6.0f * s, btnTop + btn);
        L.next = D2D1::RectF(L.play.right + 6.0f * s, btnTop, L.play.right + 6.0f * s + btn, btnTop + btn);
        // Counter on the button row, right-aligned with the end of the seek bar.
        L.counter = D2D1::RectF(L.track.right - counterW, btnTop, L.track.right, btnTop + btn);
        if (L.counter.left < L.next.right + 8.0f * s) L.counter = D2D1_RECT_F{};
        if (m_animState.HasAudio) {
            L.audio = D2D1::RectF(L.track.left, btnTop, L.track.left + btn, btnTop + btn);
            if (L.audio.right > L.prev.left - 8.0f * s) L.audio = D2D1_RECT_F{};
        }
        L.visible = (L.track.right - L.track.left) > 20.0f * s;
        return L;
    }

    const float btn = rowH;
    float x = L.bar.left + 6.0f * s;
    L.prev = D2D1::RectF(x, L.bar.top, x + btn, L.bar.bottom); x += btn;
    L.play = D2D1::RectF(x, L.bar.top, x + btn, L.bar.bottom); x += btn;
    L.next = D2D1::RectF(x, L.bar.top, x + btn, L.bar.bottom); x += btn + 10.0f * s;
    float trackRight = L.bar.right - 14.0f * s;
    if (m_animState.HasAudio && trackRight - btn - x >= 80.0f * s) {
        L.audio = D2D1::RectF(L.bar.right - 4.0f * s - btn, L.bar.top, L.bar.right - 4.0f * s, L.bar.bottom);
        trackRight = L.audio.left - 4.0f * s;
    }
    if (trackRight - counterW - 12.0f * s - x >= 60.0f * s) {
        L.counter = D2D1::RectF(trackRight - counterW, L.bar.top, trackRight, L.bar.bottom);
        trackRight = L.counter.left - 12.0f * s;
    }
    if (trackRight - x < 20.0f * s) return L; // too narrow to be usable
    L.track = D2D1::RectF(x, L.bar.top, trackRight, L.bar.bottom);
    L.visible = true;
    return L;
}

static bool PtIn(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

UIRenderer::PlaybackHit UIRenderer::HitTestPlayback(float x, float y) const {
    const PlaybackLayout L = GetPlaybackLayout();
    if (!L.visible || !PtIn(L.bar, x, y)) return PlaybackHit::None;
    if (PtIn(L.prev, x, y)) return PlaybackHit::Prev;
    if (PtIn(L.play, x, y)) return PlaybackHit::PlayPause;
    if (PtIn(L.next, x, y)) return PlaybackHit::Next;
    if (PtIn(L.audio, x, y)) return PlaybackHit::Audio;
    // Generous grab area: the whole row height around the thin track.
    if (x >= L.track.left - 6.0f * m_uiScale && x <= L.track.right + 6.0f * m_uiScale &&
        y >= L.track.top - 2.0f * m_uiScale && y <= L.track.bottom + 2.0f * m_uiScale) return PlaybackHit::Track;
    return PlaybackHit::Bar;
}

float UIRenderer::PlaybackTrackFraction(float x) const {
    const PlaybackLayout L = GetPlaybackLayout();
    const float w = L.track.right - L.track.left;
    if (w <= 1.0f) return 0.0f;
    return (std::clamp)((x - L.track.left) / w, 0.0f, 1.0f);
}

void UIRenderer::DrawPlaybackBar(ID2D1DeviceContext* dc) {
    const PlaybackLayout L = GetPlaybackLayout();
    if (!L.visible) return;
    const float s = m_uiScale;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();

    ComPtr<ID2D1SolidColorBrush> bg, fg, trackBg, trackFg;
    if (g_config.InfoBarDocked) {
        dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.90f, 0.90f, 0.91f, 1.0f)
                                        : D2D1::ColorF(0.06f, 0.06f, 0.07f, 1.0f), &bg);
    } else {
        dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.97f, 0.97f, 0.98f, 0.88f)
                                        : D2D1::ColorF(0.08f, 0.08f, 0.10f, 0.80f), &bg);
    }
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.10f, 0.10f, 0.12f, 1.0f)
                                    : D2D1::ColorF(0.92f, 0.92f, 0.94f, 1.0f), &fg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.18f) : D2D1::ColorF(1, 1, 1, 0.22f), &trackBg);
    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    D2D1_COLOR_F accent = tp.accentText; accent.a = 1.0f;
    dc->CreateSolidColorBrush(accent, &trackFg);
    if (!bg || !fg || !trackBg || !trackFg) return;

    if (g_config.InfoBarDocked) {
        dc->FillRectangle(L.bar, bg.Get());
        if (!g_config.ShowInfoBar) {
            ComPtr<ID2D1SolidColorBrush> edge;
            dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.10f) : D2D1::ColorF(1, 1, 1, 0.08f), &edge);
            if (edge) dc->FillRectangle(D2D1::RectF(L.bar.left, L.bar.top, L.bar.right, L.bar.top + 1.0f), edge.Get());
        }
    } else {
        dc->FillRoundedRectangle(D2D1::RoundedRect(L.bar, 8.0f * s, 8.0f * s), bg.Get());
    }

    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    auto fillPoly = [&](std::initializer_list<D2D1_POINT_2F> pts) {
        if (!factory) return;
        ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(factory->CreatePathGeometry(&geo))) return;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(&sink))) return;
        auto it = pts.begin();
        sink->BeginFigure(*it, D2D1_FIGURE_BEGIN_FILLED);
        for (++it; it != pts.end(); ++it) sink->AddLine(*it);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        dc->FillGeometry(geo.Get(), fg.Get());
    };

    const float ic = 6.0f * s; // icon half-size
    auto center = [](const D2D1_RECT_F& r) {
        return D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
    };
    // Previous frame: bar + left triangle.
    {
        const auto c = center(L.prev);
        dc->FillRectangle(D2D1::RectF(c.x - ic, c.y - ic, c.x - ic + 2.0f * s, c.y + ic), fg.Get());
        fillPoly({ D2D1::Point2F(c.x + ic, c.y - ic), D2D1::Point2F(c.x + ic, c.y + ic), D2D1::Point2F(c.x - ic + 3.0f * s, c.y) });
    }
    // Play / pause.
    {
        const auto c = center(L.play);
        if (m_animState.IsPlaying) {
            const float bw = 3.5f * s;
            dc->FillRectangle(D2D1::RectF(c.x - ic + 1.0f * s, c.y - ic, c.x - ic + 1.0f * s + bw, c.y + ic), fg.Get());
            dc->FillRectangle(D2D1::RectF(c.x + ic - 1.0f * s - bw, c.y - ic, c.x + ic - 1.0f * s, c.y + ic), fg.Get());
        } else {
            fillPoly({ D2D1::Point2F(c.x - ic + 1.0f * s, c.y - ic - 1.0f * s), D2D1::Point2F(c.x - ic + 1.0f * s, c.y + ic + 1.0f * s),
                       D2D1::Point2F(c.x + ic + 1.0f * s, c.y) });
        }
    }
    // Next frame: right triangle + bar.
    {
        const auto c = center(L.next);
        fillPoly({ D2D1::Point2F(c.x - ic, c.y - ic), D2D1::Point2F(c.x - ic, c.y + ic), D2D1::Point2F(c.x + ic - 3.0f * s, c.y) });
        dc->FillRectangle(D2D1::RectF(c.x + ic - 2.0f * s, c.y - ic, c.x + ic, c.y + ic), fg.Get());
    }

    // Seek track with progress and thumb.
    const float cy = (L.track.top + L.track.bottom) * 0.5f;
    const float th = 4.0f * s;
    const D2D1_RECT_F trackR = D2D1::RectF(L.track.left, cy - th * 0.5f, L.track.right, cy + th * 0.5f);
    dc->FillRoundedRectangle(D2D1::RoundedRect(trackR, th * 0.5f, th * 0.5f), trackBg.Get());
    const uint32_t total = m_animState.TotalFrames;
    if (total > 1) {
        const float frac = (std::min)(1.0f, (float)m_animState.CurrentFrameIndex / (float)(total - 1));
        const float px = L.track.left + frac * (L.track.right - L.track.left);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackR.left, trackR.top, px, trackR.bottom), th * 0.5f, th * 0.5f), trackFg.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, cy), 6.0f * s, 6.0f * s), trackFg.Get());
    }

    // Frame counter, right-aligned in its fixed slot.
    if (m_panelFormat && L.counter.right > L.counter.left) {
        const std::wstring text = FrameCounterText(false);
        const float w = MeasureTextWidth(text, m_panelFormat.Get());
        const float x = std::round(L.counter.right - w);
        dc->DrawText(text.c_str(), (UINT32)text.size(), m_panelFormat.Get(),
                     D2D1::RectF(x, L.counter.top, x + w + 1.0f, L.counter.bottom), fg.Get());
    }

    // Sound-track icon: a speaker with two waves. Videos always play silently.
    if (L.audio.right > L.audio.left) {
        const auto c = center(L.audio);
        const float k = 1.15f * s;
        fillPoly({ D2D1::Point2F(c.x - 7.0f * k, c.y - 2.5f * k), D2D1::Point2F(c.x - 4.0f * k, c.y - 2.5f * k),
                   D2D1::Point2F(c.x + 0.5f * k, c.y - 6.5f * k), D2D1::Point2F(c.x + 0.5f * k, c.y + 6.5f * k),
                   D2D1::Point2F(c.x - 4.0f * k, c.y + 2.5f * k), D2D1::Point2F(c.x - 7.0f * k, c.y + 2.5f * k) });
        if (factory) {
            for (const float r : { 3.5f * k, 7.0f * k }) {
                ComPtr<ID2D1PathGeometry> arc;
                ComPtr<ID2D1GeometrySink> sink;
                if (FAILED(factory->CreatePathGeometry(&arc)) || FAILED(arc->Open(&sink))) break;
                const float a = 0.80f; // half-angle of each wave, radians
                const float ox = c.x + 1.0f * k;
                sink->BeginFigure(D2D1::Point2F(ox + r * std::cos(a), c.y - r * std::sin(a)), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(ox + r * std::cos(a), c.y + r * std::sin(a)), D2D1::SizeF(r, r), 0.0f,
                                              D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                dc->DrawGeometry(arc.Get(), fg.Get(), 1.5f * s);
            }
        }
        if (m_audioHover) DrawAudioNote(dc, L.audio);
    }
}

// The note shown while the pointer is over the sound-track icon.
void UIRenderer::DrawAudioNote(ID2D1DeviceContext* dc, const D2D1_RECT_F& icon) {
    if (!m_dwriteFactory) return;
    const float s = m_uiScale;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();
    static constexpr wchar_t kNote[] = L"This video has sound. QuickView Lite plays videos without sound.";
    ComPtr<IDWriteTextFormat> fmt;
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 12.5f * s, L"", &fmt);
    if (!fmt) return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const UINT32 len = (UINT32)(std::size(kNote) - 1);
    const float tw = std::ceil(MeasureTextWidth(std::wstring_view(kNote, len), fmt.Get()));
    const float padX = 10.0f * s, h = 28.0f * s, margin = 6.0f * s;
    const float w = tw + 2.0f * padX;
    const float cx = (icon.left + icon.right) * 0.5f;
    const float left = std::round((std::clamp)(cx - w * 0.5f, margin, (std::max)(margin, (float)m_width - margin - w)));
    const float top = std::round((std::max)(margin, icon.top - 6.0f * s - h));
    const D2D1_RECT_F r = D2D1::RectF(left, top, left + w, top + h);

    ComPtr<ID2D1SolidColorBrush> bg, border, text;
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(1, 1, 1, 0.97f) : D2D1::ColorF(0.16f, 0.16f, 0.18f, 0.97f), &bg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.16f) : D2D1::ColorF(1, 1, 1, 0.14f), &border);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f) : D2D1::ColorF(0.93f, 0.93f, 0.95f, 1.0f), &text);
    if (!bg || !border || !text) return;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 6.0f * s, 6.0f * s);
    dc->FillRoundedRectangle(rr, bg.Get());
    dc->DrawRoundedRectangle(rr, border.Get(), 1.0f);
    dc->DrawText(kNote, len, fmt.Get(), D2D1::RectF(r.left + padX, r.top, r.right - padX, r.bottom), text.Get());
}

std::wstring UIRenderer::FrameCounterText(bool sizeTemplate) const {
    const uint32_t total = m_animState.TotalFrames;
    if (sizeTemplate) {
        const size_t d = (std::max<size_t>)(total > 0 ? std::to_wstring(total).size() : 4, 2);
        return std::wstring(d, L'0') + L" / " + std::wstring(d, L'0');
    }
    const uint32_t frame = m_animState.CurrentFrameIndex + 1;
    return total > 0 ? std::to_wstring(frame) + L" / " + std::to_wstring(total) : std::to_wstring(frame);
}

// ============================================================================
// Settings panel
// ============================================================================
namespace {
enum RowKind : int { KSwitch = 0, KStepper, KTheme, KChoice3 };
struct SettingRowDef {
    UIRenderer::SettingId id;
    const wchar_t* label;
    int kind;
    int tab;          // 0 Visual, 1 Behaviour
    bool sub = false; // belongs to the row above: indented, shown only while that one is on
};
using SID = UIRenderer::SettingId;
constexpr SettingRowDef kSettingRows[] = {
    // Visual
    { SID::LightTheme,    L"Theme", KTheme, 0 },
    { SID::ShowInfoBar,   L"Show info bar  (I)", KSwitch, 0 },
    { SID::DockInfoBar,   L"Info bar below the image", KSwitch, 0 },
    { SID::InfoBarFont,   L"Info bar text size", KStepper, 0 },
    { SID::InfoBarAlign,  L"Info bar position", KChoice3, 0 },
    { SID::Playback,      L"Playback controls (animations)", KSwitch, 0 },
    // Behaviour
    { SID::ResizeWindow,  L"Resize window on browse / zoom", KSwitch, 1 },
    { SID::WindowSize,    L"Max window size", KStepper, 1, true },
    { SID::SingleWindow,  L"Only one window at a time", KSwitch, 1 },
    { SID::IncludeWebm,   L"Browse .webm files", KSwitch, 1 },
    { SID::IncludeMp4,    L"Browse .mp4 files", KSwitch, 1 },
    { SID::ConfirmDelete, L"Ask before deleting", KSwitch, 1 },
    { SID::MaximizeFullscreen, L"Maximize goes full screen", KSwitch, 1 },
    { SID::WheelStep,     L"Mouse wheel zoom step", KStepper, 1 },
};
// Rows on the longer tab: the panel keeps one height whichever tab is shown.
constexpr size_t RowsOnTab(int tab) {
    size_t n = 0;
    for (const auto& d : kSettingRows) if (d.tab == tab) ++n;
    return n;
}
constexpr size_t kRowsPerTab = (RowsOnTab(0) > RowsOnTab(1)) ? RowsOnTab(0) : RowsOnTab(1);

bool SettingIsOn(UIRenderer::SettingId id) {
    using S = UIRenderer::SettingId;
    switch (id) {
        case S::LightTheme:    return g_config.LightTheme;
        case S::ShowInfoBar:   return g_config.ShowInfoBar;
        case S::DockInfoBar:   return g_config.InfoBarDocked;
        case S::Playback:      return g_config.ShowPlaybackControls;
        case S::ResizeWindow:  return g_config.ResizeWindowOnBrowseZoom;
        case S::MaximizeFullscreen: return g_config.MaximizeIsFullscreen;
        case S::SingleWindow:  return g_config.SingleWindow;
        case S::IncludeWebm:   return g_config.IncludeWebm;
        case S::IncludeMp4:    return g_config.IncludeMp4;
        case S::ConfirmDelete: return !g_config.DeleteWithoutConfirm;
        default:               return false;
    }
}

std::wstring SettingValueText(UIRenderer::SettingId id) {
    using S = UIRenderer::SettingId;
    wchar_t buf[48] = {};
    switch (id) {
        case S::InfoBarFont: swprintf_s(buf, L"%g pt", g_config.InfoBarFontSize); return buf;
        case S::WindowSize:  swprintf_s(buf, L"%g%% of screen", g_config.WindowMaxSizePercent); return buf;
        case S::WheelStep:   swprintf_s(buf, L"%g%%", g_config.WheelZoomSpeed); return buf;
        case S::InfoBarAlign: return g_config.InfoBarAlign == 0 ? L"Left" : g_config.InfoBarAlign == 2 ? L"Right" : L"Center";
        default:             return L"";
    }
}

bool InRect(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// "1.0" from the exe's version resource.
const std::wstring& AppVersionText() {
    static std::wstring s_version = [] {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeW(exe, &handle);
        if (size == 0) return std::wstring();
        std::vector<BYTE> data(size);
        if (!GetFileVersionInfoW(exe, 0, size, data.data())) return std::wstring();
        VS_FIXEDFILEINFO* info = nullptr;
        UINT len = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return std::wstring();
        // Major.minor always; the last two parts only when set ("1.0", "1.2.3").
        const unsigned parts[4] = { HIWORD(info->dwProductVersionMS), LOWORD(info->dwProductVersionMS),
                                    HIWORD(info->dwProductVersionLS), LOWORD(info->dwProductVersionLS) };
        int shown = 4;
        while (shown > 2 && parts[shown - 1] == 0) --shown;
        std::wstring v;
        for (int i = 0; i < shown; ++i) {
            if (i) v += L'.';
            v += std::to_wstring(parts[i]);
        }
        return v;
    }();
    return s_version;
}
} // namespace

const wchar_t* UIRenderer::AboutLinkUrl(SettingId id) {
    if (id == SettingId::LinkProject) return L"https://github.com/Vortyne/QuickView-Lite";
    if (id == SettingId::LinkUpstream) return L"https://github.com/justnullname/QuickView";
    return nullptr;
}

// Sub-options are dimmed and inert while they do not apply.
static bool SettingRowEnabled(UIRenderer::SettingId id) {
    if (id == UIRenderer::SettingId::WindowSize) return g_config.ResizeWindowOnBrowseZoom;
    if (id == UIRenderer::SettingId::InfoBarAlign) return g_config.ShowInfoBar && !g_config.InfoBarDocked; // floating bar only
    return true;
}

UIRenderer::SettingsGeometry UIRenderer::GetSettingsGeometry() const {
    SettingsGeometry g;
    const float s = m_uiScale;
    const float headerH = 48.0f, tabH = 44.0f, rowH = 34.0f, footerH = 60.0f, pad = 20.0f;
    const float fullH = (headerH + tabH + rowH * kRowsPerTab + footerH + 8.0f) * s;
    const float fullW = 440.0f * s;
    g.k = (std::min)(1.0f, (std::min)(((float)m_height - 16.0f) / fullH, ((float)m_width - 16.0f) / fullW));
    g.k = (std::max)(g.k, 0.45f);
    const float u = s * g.k; // one design unit in pixels

    const float w = 440.0f * u, h = fullH * g.k;
    const float left = std::round(((float)m_width - w) * 0.5f);
    const float top = std::round(((float)m_height - h) * 0.5f);
    g.panel = D2D1::RectF(left, top, left + w, top + h);
    g.close = D2D1::RectF(g.panel.right - 44.0f * u, top + 8.0f * u, g.panel.right - 12.0f * u, top + 40.0f * u);
    g.help = D2D1::RectF(g.close.left - 36.0f * u, g.close.top, g.close.left - 4.0f * u, g.close.bottom);
    g.bug = D2D1::RectF(g.help.left - 36.0f * u, g.close.top, g.help.left - 4.0f * u, g.close.bottom);

    // Tab strip under the title.
    const float tabTop = top + headerH * u;
    g.tabVisual = D2D1::RectF(left + pad * u, tabTop, left + pad * u + 100.0f * u, tabTop + 34.0f * u);
    g.tabBehaviour = D2D1::RectF(g.tabVisual.right + 4.0f * u, tabTop, g.tabVisual.right + 4.0f * u + 110.0f * u, tabTop + 34.0f * u);
    g.tabLine = tabTop + 34.0f * u;

    float y = top + (headerH + tabH) * u;
    for (const auto& def : kSettingRows) {
        if (def.tab != m_settingsTab) continue;
        SettingsRowRect r{};
        r.id = def.id;
        r.kind = def.kind;
        r.label = def.label;
        r.sub = def.sub;
        r.row = D2D1::RectF(left + 8.0f * u, y, g.panel.right - 8.0f * u, y + rowH * u);
        const float cy = y + rowH * u * 0.5f;
        const float right = g.panel.right - pad * u;
        if (def.kind == KStepper) {
            const float sw = 150.0f * u;
            r.left = D2D1::RectF(right - sw, cy - 13.0f * u, right - sw + 26.0f * u, cy + 13.0f * u);
            r.right = D2D1::RectF(right - 26.0f * u, cy - 13.0f * u, right, cy + 13.0f * u);
        } else if (def.kind == KChoice3) {
            // Three-stop slider, its value written to the left of it.
            r.right = D2D1::RectF(right - 96.0f * u, cy - 12.0f * u, right, cy + 12.0f * u);
            r.left = D2D1::RectF(r.right.left - 70.0f * u, y, r.right.left - 10.0f * u, y + rowH * u);
        } else {
            r.right = D2D1::RectF(right - 40.0f * u, cy - 11.0f * u, right, cy + 11.0f * u); // switch
        }
        g.rows.push_back(r);
        y += rowH * u;
    }
    const float by = top + (headerH + tabH + rowH * kRowsPerTab) * u + 16.0f * u;
    const float bx = left + pad * u, bh = 32.0f * u, gap = 10.0f * u;
    g.btnDefault = D2D1::RectF(bx, by, bx + 166.0f * u, by + bh);
    g.btnIni = D2D1::RectF(g.btnDefault.right + gap, by, g.btnDefault.right + gap + 118.0f * u, by + bh);
    g.btnAbout = D2D1::RectF(g.btnIni.right + gap, by, g.panel.right - pad * u, by + bh);
    return g;
}

// x position (0..2) of a three-stop slider's stops.
static float Choice3StopX(const D2D1_RECT_F& track, int stop, float u) {
    const float x0 = track.left + 10.0f * u, x1 = track.right - 10.0f * u;
    return x0 + (x1 - x0) * 0.5f * (float)stop;
}

// Theme row: "Dark" [switch] "Light", right-aligned in the row.
struct ThemeSwitchParts { D2D1_RECT_F dark, sw, light; };
static ThemeSwitchParts GetThemeSwitchParts(const D2D1_RECT_F& row, const D2D1_RECT_F& baseSwitch, float u) {
    ThemeSwitchParts p;
    const float labelW = 40.0f * u, gap = 8.0f * u;
    const float swW = baseSwitch.right - baseSwitch.left;
    p.light = D2D1::RectF(baseSwitch.right - labelW, row.top, baseSwitch.right, row.bottom);
    p.sw = D2D1::RectF(p.light.left - gap - swW, baseSwitch.top, p.light.left - gap, baseSwitch.bottom);
    p.dark = D2D1::RectF(p.sw.left - gap - labelW, row.top, p.sw.left - gap, row.bottom);
    return p;
}

UIRenderer::AboutGeometry UIRenderer::GetAboutGeometry() const {
    AboutGeometry g;
    const float s = m_uiScale;
    const float fullW = 440.0f * s, fullH = 318.0f * s;
    g.k = (std::min)(1.0f, (std::min)(((float)m_height - 16.0f) / fullH, ((float)m_width - 16.0f) / fullW));
    g.k = (std::max)(g.k, 0.45f);
    const float u = s * g.k;
    const float w = 440.0f * u, h = 318.0f * u;
    const float left = std::round(((float)m_width - w) * 0.5f);
    const float top = std::round(((float)m_height - h) * 0.5f);
    g.panel = D2D1::RectF(left, top, left + w, top + h);
    g.close = D2D1::RectF(g.panel.right - 44.0f * u, top + 8.0f * u, g.panel.right - 12.0f * u, top + 40.0f * u);
    const float valueX = left + 134.0f * u;
    g.linkUpstream = D2D1::RectF(valueX - 4.0f * u, top + 168.0f * u, g.panel.right - 20.0f * u, top + 192.0f * u);
    g.linkProject = D2D1::RectF(valueX - 4.0f * u, top + 194.0f * u, g.panel.right - 20.0f * u, top + 218.0f * u);
    return g;
}

UIRenderer::SettingsHit UIRenderer::HitTestSettings(float x, float y) const {
    SettingsHit hit;
    if (!m_settingsOpen) return hit;
    if (m_keyHelpOpen) {
        const KeyHelpGeometry kg = GetKeyHelpGeometry();
        if (!InRect(kg.panel, x, y)) return hit;
        hit.id = InRect(kg.close, x, y) ? SettingId::Close : SettingId::Panel;
        return hit;
    }
    if (m_aboutOpen) {
        const AboutGeometry ag = GetAboutGeometry();
        if (!InRect(ag.panel, x, y)) return hit;
        hit.id = InRect(ag.close, x, y) ? SettingId::Close
               : InRect(ag.linkUpstream, x, y) ? SettingId::LinkUpstream
               : InRect(ag.linkProject, x, y) ? SettingId::LinkProject
               : SettingId::Panel;
        return hit;
    }
    const SettingsGeometry g = GetSettingsGeometry();
    if (!InRect(g.panel, x, y)) return hit; // outside: None
    hit.id = SettingId::Panel;
    if (InRect(g.close, x, y)) { hit.id = SettingId::Close; return hit; }
    if (InRect(g.help, x, y)) { hit.id = SettingId::Help; return hit; }
    if (InRect(g.bug, x, y)) { hit.id = SettingId::ReportBug; return hit; }
    if (InRect(g.tabVisual, x, y)) { hit.id = SettingId::TabVisual; return hit; }
    if (InRect(g.tabBehaviour, x, y)) { hit.id = SettingId::TabBehaviour; return hit; }
    if (InRect(g.btnDefault, x, y)) { hit.id = SettingId::DefaultViewer; return hit; }
    if (InRect(g.btnIni, x, y)) { hit.id = SettingId::EditIni; return hit; }
    if (InRect(g.btnAbout, x, y)) { hit.id = SettingId::About; return hit; }
    const float u = m_uiScale * g.k;
    for (const auto& r : g.rows) {
        if (!InRect(r.row, x, y)) continue;
        if (!SettingRowEnabled(r.id)) return hit; // dimmed: a click does nothing
        hit.id = r.id;
        if (r.kind == KTheme) {
            // "Dark" picks dark, "Light" picks light, anywhere else toggles.
            const ThemeSwitchParts p = GetThemeSwitchParts(r.row, r.right, u);
            hit.dir = InRect(p.dark, x, y) ? -1 : InRect(p.light, x, y) ? +1 : 0;
        } else if (r.kind == KChoice3) {
            // On the slider: the nearest stop (dir 1..3). Elsewhere on the row: next stop (dir 0).
            if (InRect(r.right, x, y)) {
                int best = 0;
                float bestD = 1e9f;
                for (int stop = 0; stop < 3; ++stop) {
                    const float d = fabsf(x - Choice3StopX(r.right, stop, u));
                    if (d < bestD) { bestD = d; best = stop; }
                }
                hit.dir = best + 1;
            }
        } else if (r.kind == KStepper) {
            // Left arrow steps back; anywhere else on the row steps forward.
            hit.dir = InRect(r.left, x, y) ? -1 : +1;
        }
        return hit;
    }
    return hit;
}

void UIRenderer::DrawSettingsPanel(ID2D1DeviceContext* dc) {
    if (!m_settingsOpen || !m_dwriteFactory) return;
    if (m_keyHelpOpen) { DrawKeyboardHelp(dc); return; }
    if (m_aboutOpen) { DrawAboutPage(dc); return; }
    const SettingsGeometry g = GetSettingsGeometry();
    const float u = m_uiScale * g.k;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();
    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    D2D1_COLOR_F accent = tp.accentText; accent.a = 1.0f;

    ComPtr<ID2D1SolidColorBrush> dim, panelBg, border, text, sub, hover, accentB, offTrack, knob;
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, light ? 0.30f : 0.45f), &dim);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.975f, 0.975f, 0.98f, 1.0f) : D2D1::ColorF(0.13f, 0.13f, 0.145f, 1.0f), &panelBg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.14f) : D2D1::ColorF(1, 1, 1, 0.12f), &border);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f) : D2D1::ColorF(0.93f, 0.93f, 0.95f, 1.0f), &text);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.70f, 0.70f, 0.74f, 1.0f), &sub);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.06f) : D2D1::ColorF(1, 1, 1, 0.07f), &hover);
    dc->CreateSolidColorBrush(accent, &accentB);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.22f) : D2D1::ColorF(1, 1, 1, 0.25f), &offTrack);
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &knob);
    if (!dim || !panelBg || !border || !text || !sub || !hover || !accentB || !offTrack || !knob) return;

    ComPtr<IDWriteTextFormat> titleFmt, rowFmt, smallFmt, tabFmt;
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 17.0f * u, L"", &titleFmt);
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 13.5f * u, L"", &rowFmt);
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 13.0f * u, L"", &smallFmt);
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 13.5f * u, L"", &tabFmt);
    if (!titleFmt || !rowFmt || !smallFmt || !tabFmt) return;
    for (IDWriteTextFormat* f : { titleFmt.Get(), rowFmt.Get(), smallFmt.Get(), tabFmt.Get() }) {
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tabFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

    // Dim the viewer, then the panel.
    dc->FillRectangle(D2D1::RectF(0, 0, (float)m_width, (float)m_height), dim.Get());
    const D2D1_ROUNDED_RECT pr = D2D1::RoundedRect(g.panel, 10.0f * u, 10.0f * u);
    dc->FillRoundedRectangle(pr, panelBg.Get());
    dc->DrawRoundedRectangle(pr, border.Get(), 1.0f);

    const float pad = 20.0f * u;
    dc->DrawText(L"Settings", 8, titleFmt.Get(),
                 D2D1::RectF(g.panel.left + pad, g.panel.top, g.panel.right - 60.0f * u, g.panel.top + 48.0f * u), text.Get());

    // Close (x)
    if (m_settingsHover.id == SettingId::Close) dc->FillRoundedRectangle(D2D1::RoundedRect(g.close, 6.0f * u, 6.0f * u), hover.Get());
    {
        const float cx = (g.close.left + g.close.right) * 0.5f, cy = (g.close.top + g.close.bottom) * 0.5f, r = 5.5f * u;
        dc->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r), text.Get(), 1.5f * u);
        dc->DrawLine(D2D1::Point2F(cx - r, cy + r), D2D1::Point2F(cx + r, cy - r), text.Get(), 1.5f * u);
    }
    // Keyboard shortcuts (?)
    if (m_settingsHover.id == SettingId::Help) dc->FillRoundedRectangle(D2D1::RoundedRect(g.help, 6.0f * u, 6.0f * u), hover.Get());
    {
        const float cx = (g.help.left + g.help.right) * 0.5f, cy = (g.help.top + g.help.bottom) * 0.5f, r = 9.0f * u;
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), text.Get(), 1.4f * u);
        ComPtr<IDWriteTextFormat> qFmt;
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, 13.0f * u, L"", &qFmt);
        if (qFmt) {
            qFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            qFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            dc->DrawText(L"?", 1, qFmt.Get(), D2D1::RectF(cx - r, cy - r - 0.5f * u, cx + r, cy + r - 0.5f * u), text.Get());
        }
    }

    // Report a bug (a small beetle: head, body with a centre line, six legs, two feelers)
    if (m_settingsHover.id == SettingId::ReportBug) dc->FillRoundedRectangle(D2D1::RoundedRect(g.bug, 6.0f * u, 6.0f * u), hover.Get());
    {
        const float cx = (g.bug.left + g.bug.right) * 0.5f, cy = (g.bug.top + g.bug.bottom) * 0.5f + 1.0f * u;
        const float sw = 1.4f * u;
        auto P = [&](float x, float y) { return D2D1::Point2F(cx + x * u, cy + y * u); };
        dc->DrawEllipse(D2D1::Ellipse(P(0, 1.5f), 4.8f * u, 6.0f * u), text.Get(), sw);
        dc->DrawEllipse(D2D1::Ellipse(P(0, -6.3f), 2.5f * u, 2.1f * u), text.Get(), sw);
        dc->DrawLine(P(0, -4.5f), P(0, 7.5f), text.Get(), sw * 0.8f);
        for (float side : { -1.0f, 1.0f }) {
            dc->DrawLine(P(side * 4.4f, -1.5f), P(side * 8.3f, -3.8f), text.Get(), sw);
            dc->DrawLine(P(side * 4.8f, 2.0f), P(side * 8.8f, 2.0f), text.Get(), sw);
            dc->DrawLine(P(side * 4.0f, 5.5f), P(side * 7.8f, 8.3f), text.Get(), sw);
            dc->DrawLine(P(side * 1.4f, -8.0f), P(side * 3.4f, -10.6f), text.Get(), sw);
        }
    }

    // Tabs: Visual | Behaviour, the current one underlined in the accent colour.
    dc->FillRectangle(D2D1::RectF(g.panel.left + pad, g.tabLine - 1.0f, g.panel.right - pad, g.tabLine), border.Get());
    auto tab = [&](const D2D1_RECT_F& t, const wchar_t* label, SettingId id, int index) {
        const bool active = m_settingsTab == index;
        if (!active && m_settingsHover.id == id)
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(t.left, t.top, t.right, t.bottom - 4.0f * u), 6.0f * u, 6.0f * u), hover.Get());
        dc->DrawText(label, (UINT32)wcslen(label), tabFmt.Get(), D2D1::RectF(t.left, t.top, t.right, t.bottom - 3.0f * u),
                     active ? text.Get() : sub.Get());
        if (active) {
            const float lw = 2.5f * u;
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(t.left + 10.0f * u, g.tabLine - lw, t.right - 10.0f * u, g.tabLine),
                                                       lw * 0.5f, lw * 0.5f), accentB.Get());
        }
    };
    tab(g.tabVisual, L"Visual", SettingId::TabVisual, 0);
    tab(g.tabBehaviour, L"Behaviour", SettingId::TabBehaviour, 1);

    for (size_t i = 0; i < g.rows.size(); ++i) {
        const auto& r = g.rows[i];
        const float rowOpacity = SettingRowEnabled(r.id) ? 1.0f : 0.38f; // dimmed sub-option
        text->SetOpacity(rowOpacity);
        sub->SetOpacity(rowOpacity);
        accentB->SetOpacity(rowOpacity);
        if (m_settingsHover.id == r.id) dc->FillRoundedRectangle(D2D1::RoundedRect(r.row, 6.0f * u, 6.0f * u), hover.Get());
        const wchar_t* label = r.label;
        const float indent = r.sub ? 20.0f * u : 0.0f; // sub-option of the row above
        dc->DrawText(label, (UINT32)wcslen(label), rowFmt.Get(),
                     D2D1::RectF(r.row.left + 12.0f * u + indent, r.row.top, r.row.right - 160.0f * u, r.row.bottom), text.Get());
        if (r.kind == KStepper) {
            // < value >
            const std::wstring v = SettingValueText(r.id);
            dc->DrawText(v.c_str(), (UINT32)v.size(), smallFmt.Get(),
                         D2D1::RectF(r.left.right, r.row.top, r.right.left, r.row.bottom), text.Get());
            for (int side = 0; side < 2; ++side) {
                const D2D1_RECT_F a = side == 0 ? r.left : r.right;
                const bool hot = m_settingsHover.id == r.id && m_settingsHover.dir == (side == 0 ? -1 : 1);
                if (hot) dc->FillRoundedRectangle(D2D1::RoundedRect(a, 5.0f * u, 5.0f * u), hover.Get());
                const float cx = (a.left + a.right) * 0.5f, cy = (a.top + a.bottom) * 0.5f, k = 4.0f * u;
                const float dx = side == 0 ? k * 0.6f : -k * 0.6f;
                dc->DrawLine(D2D1::Point2F(cx + dx, cy - k), D2D1::Point2F(cx - dx, cy), hot ? accentB.Get() : sub.Get(), 1.8f * u);
                dc->DrawLine(D2D1::Point2F(cx - dx, cy), D2D1::Point2F(cx + dx, cy + k), hot ? accentB.Get() : sub.Get(), 1.8f * u);
            }
        } else if (r.kind == KChoice3) {
            // Value, then a slider with three stops: Left, Center, Right.
            const std::wstring v = SettingValueText(r.id);
            ComPtr<IDWriteTextFormat> valFmt;
            m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, 13.0f * u, L"", &valFmt);
            if (valFmt) {
                valFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                valFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                valFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                dc->DrawText(v.c_str(), (UINT32)v.size(), valFmt.Get(), r.left, text.Get());
            }
            const float cy = (r.right.top + r.right.bottom) * 0.5f;
            const float x0 = Choice3StopX(r.right, 0, u), x2 = Choice3StopX(r.right, 2, u);
            const float th = 2.0f * u;
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, cy - th, x2, cy + th), th, th), offTrack.Get());
            const int cur = (std::clamp)(g_config.InfoBarAlign, 0, 2);
            for (int stop = 0; stop < 3; ++stop) {
                const float sx = Choice3StopX(r.right, stop, u);
                const bool hot = m_settingsHover.id == r.id && m_settingsHover.dir == stop + 1 && stop != cur;
                if (hot) dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, cy), 10.0f * u, 10.0f * u), hover.Get());
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, cy), 4.0f * u, 4.0f * u), hot ? accentB.Get() : offTrack.Get());
            }
            const float kx = Choice3StopX(r.right, cur, u);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cy), 8.0f * u, 8.0f * u), accentB.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cy), 3.0f * u, 3.0f * u), knob.Get());
        } else if (r.kind == KTheme) {
            // Dark [switch] Light: the knob sits on the side of the current theme.
            const bool isLight = SettingIsOn(r.id);
            const ThemeSwitchParts p = GetThemeSwitchParts(r.row, r.right, u);
            ComPtr<IDWriteTextFormat> sideFmt;
            m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, 13.0f * u, L"", &sideFmt);
            if (sideFmt) {
                sideFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                sideFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                sideFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                dc->DrawText(L"Dark", 4, sideFmt.Get(), p.dark, isLight ? sub.Get() : text.Get());
                sideFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                dc->DrawText(L"Light", 5, sideFmt.Get(), p.light, isLight ? text.Get() : sub.Get());
            }
            const D2D1_RECT_F sw = p.sw;
            const float hh = (sw.bottom - sw.top) * 0.5f;
            dc->FillRoundedRectangle(D2D1::RoundedRect(sw, hh, hh), offTrack.Get()); // neither side is "off"
            const float kx = isLight ? sw.right - hh : sw.left + hh;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, (sw.top + sw.bottom) * 0.5f), hh - 3.0f * u, hh - 3.0f * u), knob.Get());
        } else {
            // On/off switch
            const bool on = SettingIsOn(r.id);
            const D2D1_RECT_F sw = r.right;
            const float hh = (sw.bottom - sw.top) * 0.5f;
            dc->FillRoundedRectangle(D2D1::RoundedRect(sw, hh, hh), on ? accentB.Get() : offTrack.Get());
            const float kx = on ? sw.right - hh : sw.left + hh;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, (sw.top + sw.bottom) * 0.5f), hh - 3.0f * u, hh - 3.0f * u), knob.Get());
        }
    }

    text->SetOpacity(1.0f);
    sub->SetOpacity(1.0f);
    accentB->SetOpacity(1.0f);

    // Footer buttons
    auto button = [&](const D2D1_RECT_F& b, const wchar_t* label, SettingId id) {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(b, 6.0f * u, 6.0f * u);
        dc->FillRoundedRectangle(rr, m_settingsHover.id == id ? hover.Get() : panelBg.Get());
        dc->DrawRoundedRectangle(rr, border.Get(), 1.0f);
        dc->DrawText(label, (UINT32)wcslen(label), smallFmt.Get(), b, text.Get());
    };
    button(g.btnDefault, L"Set as default viewer", SettingId::DefaultViewer);
    button(g.btnIni, L"Settings file", SettingId::EditIni);
    button(g.btnAbout, L"About", SettingId::About);
}

// ============================================================================
// About page ("About" in the settings panel)
// ============================================================================
void UIRenderer::DrawAboutPage(ID2D1DeviceContext* dc) {
    const AboutGeometry g = GetAboutGeometry();
    const float u = m_uiScale * g.k;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();
    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    D2D1_COLOR_F accent = tp.accentText; accent.a = 1.0f;

    ComPtr<ID2D1SolidColorBrush> dim, panelBg, border, text, sub, hover, accentB;
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, light ? 0.30f : 0.45f), &dim);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.975f, 0.975f, 0.98f, 1.0f) : D2D1::ColorF(0.13f, 0.13f, 0.145f, 1.0f), &panelBg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.14f) : D2D1::ColorF(1, 1, 1, 0.12f), &border);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f) : D2D1::ColorF(0.93f, 0.93f, 0.95f, 1.0f), &text);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.70f, 0.70f, 0.74f, 1.0f), &sub);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.06f) : D2D1::ColorF(1, 1, 1, 0.07f), &hover);
    dc->CreateSolidColorBrush(accent, &accentB);
    if (!dim || !panelBg || !border || !text || !sub || !hover || !accentB) return;

    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, bool wrap) {
        ComPtr<IDWriteTextFormat> f;
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, size * u, L"", &f);
        if (f) {
            f->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return f;
    };
    ComPtr<IDWriteTextFormat> titleFmt = makeFmt(22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, false);
    ComPtr<IDWriteTextFormat> bodyFmt = makeFmt(13.5f, DWRITE_FONT_WEIGHT_NORMAL, false);
    ComPtr<IDWriteTextFormat> wrapFmt = makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, true);
    if (!titleFmt || !bodyFmt || !wrapFmt) return;

    dc->FillRectangle(D2D1::RectF(0, 0, (float)m_width, (float)m_height), dim.Get());
    const D2D1_ROUNDED_RECT pr = D2D1::RoundedRect(g.panel, 10.0f * u, 10.0f * u);
    dc->FillRoundedRectangle(pr, panelBg.Get());
    dc->DrawRoundedRectangle(pr, border.Get(), 1.0f);

    if (m_settingsHover.id == SettingId::Close) dc->FillRoundedRectangle(D2D1::RoundedRect(g.close, 6.0f * u, 6.0f * u), hover.Get());
    {
        const float cx = (g.close.left + g.close.right) * 0.5f, cy = (g.close.top + g.close.bottom) * 0.5f, r = 5.5f * u;
        dc->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r), text.Get(), 1.5f * u);
        dc->DrawLine(D2D1::Point2F(cx - r, cy + r), D2D1::Point2F(cx + r, cy - r), text.Get(), 1.5f * u);
    }

    const float left = g.panel.left + 24.0f * u, right = g.panel.right - 24.0f * u, top = g.panel.top;
    auto line = [&](const wchar_t* s, IDWriteTextFormat* f, ID2D1Brush* b, float x, float y0, float y1) {
        dc->DrawText(s, (UINT32)wcslen(s), f, D2D1::RectF(x, top + y0 * u, right, top + y1 * u), b);
    };
    line(L"QuickView Lite", titleFmt.Get(), text.Get(), left, 20.0f, 56.0f);
    const std::wstring version = AppVersionText().empty() ? std::wstring() : L"Version " + AppVersionText();
    if (!version.empty()) line(version.c_str(), bodyFmt.Get(), sub.Get(), left, 54.0f, 76.0f);
    line(L"A fast, basic image viewer for Windows 10 and 11.", bodyFmt.Get(), text.Get(), left, 96.0f, 118.0f);
    line(L"Made for plain viewing with keyboard and mouse.", bodyFmt.Get(), text.Get(), left, 118.0f, 140.0f);

    // Label / value rows; the two links open in the browser.
    const float valueX = g.panel.left + 134.0f * u;
    line(L"Based on", bodyFmt.Get(), sub.Get(), left, 168.0f, 192.0f);
    line(L"Project page", bodyFmt.Get(), sub.Get(), left, 194.0f, 218.0f);
    line(L"License", bodyFmt.Get(), sub.Get(), left, 220.0f, 244.0f);
    auto link = [&](const D2D1_RECT_F& r, const wchar_t* label, SettingId id) {
        const bool hot = m_settingsHover.id == id;
        if (hot) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f * u, 5.0f * u), hover.Get());
        dc->DrawText(label, (UINT32)wcslen(label), bodyFmt.Get(), D2D1::RectF(valueX, r.top, r.right, r.bottom), accentB.Get());
        if (hot) {
            const float w = MeasureTextWidth(label, bodyFmt.Get());
            const float uy = (r.top + r.bottom) * 0.5f + 8.0f * u;
            dc->FillRectangle(D2D1::RectF(valueX, uy, valueX + w, uy + 1.0f * u), accentB.Get());
        }
    };
    link(g.linkUpstream, L"QuickView by justnullname", SettingId::LinkUpstream);
    link(g.linkProject, L"github.com/Vortyne/QuickView-Lite", SettingId::LinkProject);
    line(L"GNU GPL v3", bodyFmt.Get(), text.Get(), valueX, 220.0f, 244.0f);

    dc->FillRectangle(D2D1::RectF(left, top + 258.0f * u, right, top + 258.0f * u + 1.0f), border.Get());
    const wchar_t* libs = L"Decoding by libjpeg-turbo, Wuffs, libwebp, libavif, dav1d, libjxl, libvpx and the Windows Imaging Component.";
    dc->DrawText(libs, (UINT32)wcslen(libs), wrapFmt.Get(),
                 D2D1::RectF(left, top + 268.0f * u, right, g.panel.bottom - 10.0f * u), sub.Get());
}

// ============================================================================
// Keyboard shortcuts page ("?" in the settings panel)
// ============================================================================
namespace {
enum KeyCat : int { KNone = 0, KBrowse, KZoom, KAnim, KFile, KView, KMod, KCatCount };

struct KeyCap {
    const wchar_t* cap;    // nullptr = empty space
    float w;               // width in key units
    KeyCat cat;
    const wchar_t* action; // short label shown on the key
};

constexpr float kKeyPitch = 52.0f; // one key unit, design px
constexpr float kNavX = 15.4f;     // left edge of the navigation cluster, in key units

constexpr KeyCap kRowF[] = {
    { L"Esc", 1, KView, L"Close" }, { nullptr, 1, KNone, nullptr },
    { L"F1", 1, KNone, nullptr }, { L"F2", 1, KNone, nullptr }, { L"F3", 1, KNone, nullptr }, { L"F4", 1, KNone, nullptr },
    { nullptr, 0.5f, KNone, nullptr },
    { L"F5", 1, KNone, nullptr }, { L"F6", 1, KNone, nullptr }, { L"F7", 1, KNone, nullptr }, { L"F8", 1, KNone, nullptr },
    { nullptr, 0.5f, KNone, nullptr },
    { L"F9", 1, KNone, nullptr }, { L"F10", 1, KNone, nullptr }, { L"F11", 1, KView, L"Full screen" }, { L"F12", 1, KNone, nullptr },
};
constexpr KeyCap kRow1[] = {
    { L"`", 1, KNone, nullptr },
    { L"1", 1, KView, L"Auto" }, { L"2", 1, KView, L"Smooth" }, { L"3", 1, KView, L"Pixel art" }, { L"4", 1, KView, L"High quality" },
    { L"5", 1, KNone, nullptr }, { L"6", 1, KNone, nullptr }, { L"7", 1, KNone, nullptr }, { L"8", 1, KNone, nullptr },
    { L"9", 1, KNone, nullptr }, { L"0", 1, KNone, nullptr },
    { L"−", 1, KZoom, L"Zoom out" }, { L"+", 1, KZoom, L"Zoom in" }, { L"Backspace", 2, KNone, nullptr },
};
constexpr KeyCap kRow2[] = {
    { L"Tab", 1.5f, KNone, nullptr },
    { L"Q", 1, KZoom, L"100%" }, { L"W", 1, KZoom, L"Zoom in" }, { L"E", 1, KZoom, L"Fit" }, { L"R", 1, KFile, L"Rename" },
    { L"T", 1, KNone, nullptr }, { L"Y", 1, KNone, nullptr }, { L"U", 1, KNone, nullptr }, { L"I", 1, KView, L"Info bar" },
    { L"O", 1, KFile, L"Open (Ctrl)" }, { L"P", 1, KNone, nullptr },
    { L"[", 1, KNone, nullptr }, { L"]", 1, KNone, nullptr }, { L"\\", 1.5f, KNone, nullptr },
};
constexpr KeyCap kRow3[] = {
    { L"Caps", 1.75f, KNone, nullptr },
    { L"A", 1, KBrowse, L"Previous" }, { L"S", 1, KZoom, L"Zoom out" }, { L"D", 1, KBrowse, L"Next" },
    { L"F", 1, KNone, nullptr }, { L"G", 1, KNone, nullptr }, { L"H", 1, KNone, nullptr }, { L"J", 1, KNone, nullptr },
    { L"K", 1, KNone, nullptr }, { L"L", 1, KNone, nullptr }, { L";", 1, KNone, nullptr }, { L"'", 1, KNone, nullptr },
    { L"Enter", 2.25f, KFile, L"Properties (Alt)" },
};
constexpr KeyCap kRow4[] = {
    { L"Shift", 2.25f, KNone, nullptr },
    { L"Z", 1, KAnim, L"Previous frame" }, { L"X", 1, KAnim, L"Play / pause" }, { L"C", 1, KAnim, L"Next frame" },
    { L"V", 1, KNone, nullptr }, { L"B", 1, KNone, nullptr }, { L"N", 1, KNone, nullptr }, { L"M", 1, KNone, nullptr },
    { L",", 1, KNone, nullptr }, { L".", 1, KNone, nullptr }, { L"/", 1, KNone, nullptr },
    { L"Shift", 2.75f, KNone, nullptr },
};
constexpr KeyCap kRow5[] = {
    { L"Ctrl", 1.25f, KNone, nullptr }, { L"Win", 1.25f, KNone, nullptr }, { L"Alt", 1.25f, KNone, nullptr },
    { L"Space", 6.25f, KZoom, L"Fit ↔ 100%" },
    { L"Alt", 1.25f, KNone, nullptr }, { L"Win", 1.25f, KNone, nullptr }, { L"Menu", 1.25f, KNone, nullptr },
    { L"Ctrl", 1.25f, KNone, nullptr },
};
constexpr KeyCap kNavF[]  = { { L"PrtSc", 1, KNone, nullptr }, { L"ScrLk", 1, KNone, nullptr }, { L"Pause", 1, KNone, nullptr } };
constexpr KeyCap kNav1[]  = { { L"Ins", 1, KNone, nullptr }, { L"Home", 1, KBrowse, L"First" }, { L"PgUp", 1, KBrowse, L"Previous" } };
constexpr KeyCap kNav2[]  = { { L"Del", 1, KFile, L"Delete" }, { L"End", 1, KBrowse, L"Last" }, { L"PgDn", 1, KBrowse, L"Next" } };
constexpr KeyCap kNav4[]  = { { nullptr, 1, KNone, nullptr }, { L"↑", 1, KZoom, L"Zoom in" } };
constexpr KeyCap kNav5[]  = { { L"←", 1, KBrowse, L"Previous" }, { L"↓", 1, KZoom, L"Zoom out" }, { L"→", 1, KBrowse, L"Next" } };

D2D1_COLOR_F KeyCatColor(int cat) {
    switch (cat) {
        case KBrowse: return D2D1::ColorF(0.26f, 0.56f, 1.00f, 1.0f);
        case KZoom:   return D2D1::ColorF(0.20f, 0.74f, 0.42f, 1.0f);
        case KAnim:   return D2D1::ColorF(1.00f, 0.58f, 0.12f, 1.0f);
        case KFile:   return D2D1::ColorF(0.68f, 0.44f, 1.00f, 1.0f);
        case KView:   return D2D1::ColorF(0.96f, 0.34f, 0.50f, 1.0f);
        case KMod:    return D2D1::ColorF(0.86f, 0.74f, 0.16f, 1.0f);
        default:      return D2D1::ColorF(0.5f, 0.5f, 0.5f, 1.0f);
    }
}
constexpr const wchar_t* kKeyCatNames[KCatCount] = { L"", L"Browse", L"Zoom", L"Animation", L"File", L"View", L"With Ctrl / Alt" };
} // namespace

UIRenderer::KeyHelpGeometry UIRenderer::GetKeyHelpGeometry() const {
    KeyHelpGeometry g;
    const float s = m_uiScale;
    const float fullW = 1010.0f * s, fullH = 566.0f * s;
    g.k = (std::min)(1.0f, (std::min)(((float)m_width - 16.0f) / fullW, ((float)m_height - 16.0f) / fullH));
    g.k = (std::max)(g.k, 0.35f);
    const float u = s * g.k;
    const float w = 1010.0f * u, h = 566.0f * u;
    const float left = std::round(((float)m_width - w) * 0.5f);
    const float top = std::round(((float)m_height - h) * 0.5f);
    g.panel = D2D1::RectF(left, top, left + w, top + h);
    g.close = D2D1::RectF(g.panel.right - 44.0f * u, top + 8.0f * u, g.panel.right - 12.0f * u, top + 40.0f * u);
    return g;
}

void UIRenderer::DrawKeyboardHelp(ID2D1DeviceContext* dc) {
    const KeyHelpGeometry g = GetKeyHelpGeometry();
    const float u = m_uiScale * g.k;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();

    ComPtr<ID2D1SolidColorBrush> dim, panelBg, border, text, sub, hover, keyBg, keyBorder, fill;
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, light ? 0.30f : 0.45f), &dim);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.975f, 0.975f, 0.98f, 1.0f) : D2D1::ColorF(0.13f, 0.13f, 0.145f, 1.0f), &panelBg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.14f) : D2D1::ColorF(1, 1, 1, 0.12f), &border);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f) : D2D1::ColorF(0.93f, 0.93f, 0.95f, 1.0f), &text);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.70f, 0.70f, 0.74f, 1.0f), &sub);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.06f) : D2D1::ColorF(1, 1, 1, 0.07f), &hover);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0.18f, 0.18f, 0.20f, 1.0f), &keyBg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.16f) : D2D1::ColorF(1, 1, 1, 0.10f), &keyBorder);
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &fill);
    if (!dim || !panelBg || !border || !text || !sub || !hover || !keyBg || !keyBorder || !fill) return;

    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align, bool wrap) {
        ComPtr<IDWriteTextFormat> f;
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, size * u, L"", &f);
        if (f) {
            f->SetTextAlignment(align);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return f;
    };
    ComPtr<IDWriteTextFormat> titleFmt = makeFmt(17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    ComPtr<IDWriteTextFormat> capFmt = makeFmt(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    ComPtr<IDWriteTextFormat> idleFmt = makeFmt(11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    ComPtr<IDWriteTextFormat> actFmt = makeFmt(10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    ComPtr<IDWriteTextFormat> headFmt = makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    ComPtr<IDWriteTextFormat> lineFmt = makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    ComPtr<IDWriteTextFormat> legendFmt = makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    if (!titleFmt || !capFmt || !idleFmt || !actFmt || !headFmt || !lineFmt || !legendFmt) return;
    actFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    dc->FillRectangle(D2D1::RectF(0, 0, (float)m_width, (float)m_height), dim.Get());
    const D2D1_ROUNDED_RECT pr = D2D1::RoundedRect(g.panel, 10.0f * u, 10.0f * u);
    dc->FillRoundedRectangle(pr, panelBg.Get());
    dc->DrawRoundedRectangle(pr, border.Get(), 1.0f);

    const float pad = 28.0f * u;
    dc->DrawText(L"Keyboard shortcuts", 18, titleFmt.Get(),
                 D2D1::RectF(g.panel.left + pad, g.panel.top, g.panel.left + 260.0f * u, g.panel.top + 52.0f * u), text.Get());

    // Close (x): back to Settings
    if (m_settingsHover.id == SettingId::Close) dc->FillRoundedRectangle(D2D1::RoundedRect(g.close, 6.0f * u, 6.0f * u), hover.Get());
    {
        const float cx = (g.close.left + g.close.right) * 0.5f, cy = (g.close.top + g.close.bottom) * 0.5f, r = 5.5f * u;
        dc->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r), text.Get(), 1.5f * u);
        dc->DrawLine(D2D1::Point2F(cx - r, cy + r), D2D1::Point2F(cx + r, cy - r), text.Get(), 1.5f * u);
    }

    // Colour legend along the header
    {
        float x = g.panel.left + 250.0f * u;
        const float cy = g.panel.top + 26.0f * u;
        for (int c = KBrowse; c < KMod; ++c) { // modifiers are drawn as plain keys
            fill->SetColor(KeyCatColor(c));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, cy - 6.0f * u, x + 12.0f * u, cy + 6.0f * u), 3.0f * u, 3.0f * u), fill.Get());
            const wchar_t* name = kKeyCatNames[c];
            const float tw = MeasureTextWidth(name, legendFmt.Get());
            dc->DrawText(name, (UINT32)wcslen(name), legendFmt.Get(),
                         D2D1::RectF(x + 18.0f * u, cy - 10.0f * u, x + 18.0f * u + tw + 4.0f * u, cy + 10.0f * u), sub.Get());
            x += 18.0f * u + tw + 22.0f * u;
        }
    }

    // The keyboard
    const float P = kKeyPitch * u, gap = 4.0f * u;
    const float kbLeft = g.panel.left + (1010.0f * u - (kNavX + 3.0f) * P) * 0.5f;
    const float kbTop = g.panel.top + 56.0f * u;
    auto drawKey = [&](const KeyCap& kc, float x, float y) {
        if (!kc.cap) return;
        const D2D1_RECT_F r = D2D1::RectF(x + gap * 0.5f, y + gap * 0.5f, x + kc.w * P - gap * 0.5f, y + P - gap * 0.5f);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 5.0f * u, 5.0f * u);
        const UINT32 capLen = (UINT32)wcslen(kc.cap);
        if (kc.cat == KNone) {
            dc->FillRoundedRectangle(rr, keyBg.Get());
            dc->DrawRoundedRectangle(rr, keyBorder.Get(), 1.0f);
            sub->SetOpacity(0.45f);
            dc->DrawText(kc.cap, capLen, idleFmt.Get(), r, sub.Get());
            sub->SetOpacity(1.0f);
            return;
        }
        D2D1_COLOR_F c = KeyCatColor(kc.cat);
        c.a = light ? 0.22f : 0.30f;
        fill->SetColor(c);
        dc->FillRoundedRectangle(rr, fill.Get());
        c.a = 1.0f;
        fill->SetColor(c);
        dc->DrawRoundedRectangle(rr, fill.Get(), 1.6f * u);
        dc->DrawText(kc.cap, capLen, capFmt.Get(),
                     kc.action ? D2D1::RectF(r.left, r.top + 2.0f * u, r.right, r.top + 20.0f * u) : r, text.Get());
        if (kc.action) {
            dc->DrawText(kc.action, (UINT32)wcslen(kc.action), actFmt.Get(),
                         D2D1::RectF(r.left + 2.0f * u, r.top + 19.0f * u, r.right - 2.0f * u, r.bottom - 1.0f * u), text.Get());
        }
    };
    auto drawRow = [&](const KeyCap* keys, size_t n, float xUnits, float yUnits) {
        float x = kbLeft + xUnits * P;
        const float y = kbTop + yUnits * P;
        for (size_t i = 0; i < n; ++i) {
            drawKey(keys[i], x, y);
            x += keys[i].w * P;
        }
    };
    constexpr float kRowGap = 0.3f; // space under the function row
    drawRow(kRowF, std::size(kRowF), 0, 0);
    drawRow(kRow1, std::size(kRow1), 0, 1 + kRowGap);
    drawRow(kRow2, std::size(kRow2), 0, 2 + kRowGap);
    drawRow(kRow3, std::size(kRow3), 0, 3 + kRowGap);
    drawRow(kRow4, std::size(kRow4), 0, 4 + kRowGap);
    drawRow(kRow5, std::size(kRow5), 0, 5 + kRowGap);
    drawRow(kNavF, std::size(kNavF), kNavX, 0);
    drawRow(kNav1, std::size(kNav1), kNavX, 1 + kRowGap);
    drawRow(kNav2, std::size(kNav2), kNavX, 2 + kRowGap);
    drawRow(kNav4, std::size(kNav4), kNavX, 4 + kRowGap);
    drawRow(kNav5, std::size(kNav5), kNavX, 5 + kRowGap);

    // Below the keyboard: combos, mouse, notes
    struct Line { const wchar_t* key; const wchar_t* what; };
    static constexpr Line kCombos[] = {
        { L"Ctrl+O", L"Open a file" }, { L"Ctrl+C", L"Copy image" }, { L"Ctrl+Shift+C", L"Copy path" },
        { L"Ctrl+W", L"Close" }, { L"Alt+Enter", L"Properties" },
    };
    static constexpr Line kMouse[] = {
        { L"Wheel", L"Zoom" }, { L"Drag", L"Pan, or move the window" }, { L"Double-click", L"Full screen" },
        { L"Middle-drag", L"Move the window" }, { L"Side buttons, tilt", L"Previous / next" },
    };
    static constexpr Line kNotes[] = {
        { L"Hold", L"Zoom and frame keys repeat" }, { L"Numpad 1-4", L"Scaling too" },
        { L"Z X C", L"Animations only" }, { L"Right-click", L"Menu and Settings" },
    };
    const float secTop = kbTop + (6.0f + kRowGap) * P + 18.0f * u;
    const float colW = (1010.0f * u - 2.0f * pad) / 3.0f;
    const float lineH = 21.0f * u;
    auto drawColumn = [&](int col, const wchar_t* head, const Line* lines, size_t n, float keyW) {
        const float x = g.panel.left + pad + col * colW;
        dc->DrawText(head, (UINT32)wcslen(head), headFmt.Get(), D2D1::RectF(x, secTop, x + colW, secTop + lineH), text.Get());
        for (size_t i = 0; i < n; ++i) {
            const float y = secTop + lineH * (float)(i + 1) + 2.0f * u;
            dc->DrawText(lines[i].key, (UINT32)wcslen(lines[i].key), headFmt.Get(),
                         D2D1::RectF(x, y, x + keyW, y + lineH), text.Get());
            dc->DrawText(lines[i].what, (UINT32)wcslen(lines[i].what), lineFmt.Get(),
                         D2D1::RectF(x + keyW, y, x + colW - 8.0f * u, y + lineH), sub.Get());
        }
    };
    drawColumn(0, L"With Ctrl / Alt", kCombos, std::size(kCombos), 104.0f * u);
    drawColumn(1, L"Mouse", kMouse, std::size(kMouse), 120.0f * u);
    drawColumn(2, L"Notes", kNotes, std::size(kNotes), 90.0f * u);
}

// ============================================================================
// Rename box
// ============================================================================
UIRenderer::RenameGeometry UIRenderer::GetRenameGeometry() const {
    RenameGeometry g;
    const float s = m_uiScale;
    const float fullW = 440.0f * s, fullH = 176.0f * s;
    g.k = (std::min)(1.0f, (std::min)(((float)m_width - 16.0f) / fullW, ((float)m_height - 16.0f) / fullH));
    g.k = (std::max)(g.k, 0.45f);
    const float u = s * g.k;
    const float w = 440.0f * u, h = 176.0f * u, pad = 20.0f * u;
    const float left = std::round(((float)m_width - w) * 0.5f);
    // Near the bottom, just above the info bar / playback controls.
    const float top = std::round((std::max)(8.0f, BottomChromeTop() - h - 24.0f * u));
    g.panel = D2D1::RectF(left, top, left + w, top + h);
    g.field =D2D1::RectF(left + pad, top + 56.0f * u, left + w - pad, top + 90.0f * u);
    g.note = D2D1::RectF(left + pad, top + 94.0f * u, left + w - pad, top + 116.0f * u);
    const float bw = 96.0f * u, by = top + 126.0f * u, bh = 34.0f * u;
    g.cancel = D2D1::RectF(left + w - pad - bw, by, left + w - pad, by + bh);
    g.ok = D2D1::RectF(g.cancel.left - 8.0f * u - bw, by, g.cancel.left - 8.0f * u, by + bh);
    return g;
}

ComPtr<IDWriteTextLayout> UIRenderer::MakeRenameLayout(float u) const {
    ComPtr<IDWriteTextLayout> layout;
    if (!m_dwriteFactory) return layout;
    ComPtr<IDWriteTextFormat> fmt;
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 14.0f * u, L"", &fmt);
    if (!fmt) return layout;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const RenameGeometry g = GetRenameGeometry();
    m_dwriteFactory->CreateTextLayout(m_rename.text.c_str(), (UINT32)m_rename.text.size(), fmt.Get(),
                                      100000.0f, g.field.bottom - g.field.top, &layout);
    return layout;
}

UIRenderer::RenameHit UIRenderer::HitTestRename(float x, float y) const {
    if (!m_rename.open) return RenameHit::None;
    const RenameGeometry g = GetRenameGeometry();
    if (!InRect(g.panel, x, y)) return RenameHit::None;
    if (InRect(g.field, x, y)) return RenameHit::Field;
    if (InRect(g.ok, x, y)) return RenameHit::Ok;
    if (InRect(g.cancel, x, y)) return RenameHit::Cancel;
    return RenameHit::Panel;
}

size_t UIRenderer::RenameCaretFromX(float x) const {
    const RenameGeometry g = GetRenameGeometry();
    const float u = m_uiScale * g.k;
    ComPtr<IDWriteTextLayout> layout = MakeRenameLayout(u);
    if (!layout) return m_rename.text.size();
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    const float lx = x - (g.field.left + 8.0f * u) + m_renameScrollX;
    layout->HitTestPoint(lx, (g.field.bottom - g.field.top) * 0.5f, &trailing, &inside, &m);
    const size_t pos = m.textPosition + (trailing ? m.length : 0);
    return (std::min)(pos, m_rename.text.size());
}

void UIRenderer::DrawRenamePanel(ID2D1DeviceContext* dc) {
    if (!m_rename.open || !m_dwriteFactory) return;
    const RenameGeometry g = GetRenameGeometry();
    const float u = m_uiScale * g.k;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();
    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    D2D1_COLOR_F accent = tp.accentText; accent.a = 1.0f;
    D2D1_COLOR_F selColor = accent; selColor.a = 0.30f;

    ComPtr<ID2D1SolidColorBrush> dim, panelBg, border, text, sub, hover, accentB, fieldBg, sel, errB, white;
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, light ? 0.30f : 0.45f), &dim);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.975f, 0.975f, 0.98f, 1.0f) : D2D1::ColorF(0.13f, 0.13f, 0.145f, 1.0f), &panelBg);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.14f) : D2D1::ColorF(1, 1, 1, 0.12f), &border);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f) : D2D1::ColorF(0.93f, 0.93f, 0.95f, 1.0f), &text);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.35f, 0.35f, 0.40f, 1.0f) : D2D1::ColorF(0.70f, 0.70f, 0.74f, 1.0f), &sub);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.06f) : D2D1::ColorF(1, 1, 1, 0.07f), &hover);
    dc->CreateSolidColorBrush(accent, &accentB);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0.08f, 0.08f, 0.09f, 1.0f), &fieldBg);
    dc->CreateSolidColorBrush(selColor, &sel);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.75f, 0.12f, 0.12f, 1.0f) : D2D1::ColorF(1.0f, 0.50f, 0.50f, 1.0f), &errB);
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white);
    if (!dim || !panelBg || !border || !text || !sub || !hover || !accentB || !fieldBg || !sel || !errB || !white) return;

    ComPtr<IDWriteTextFormat> titleFmt, smallFmt, btnFmt;
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 17.0f * u, L"", &titleFmt);
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 12.5f * u, L"", &smallFmt);
    m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, 13.0f * u, L"", &btnFmt);
    if (!titleFmt || !smallFmt || !btnFmt) return;
    for (IDWriteTextFormat* f : { titleFmt.Get(), smallFmt.Get(), btnFmt.Get() }) {
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    btnFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

    // No backdrop: the image stays fully visible around the box.
    const D2D1_ROUNDED_RECT pr = D2D1::RoundedRect(g.panel, 10.0f * u, 10.0f * u);
    dc->FillRoundedRectangle(pr, panelBg.Get());
    dc->DrawRoundedRectangle(pr, border.Get(), 1.0f);
    dc->DrawText(L"Rename", 6, titleFmt.Get(),
                 D2D1::RectF(g.panel.left + 20.0f * u, g.panel.top + 12.0f * u, g.panel.right - 20.0f * u, g.panel.top + 48.0f * u), text.Get());

    // Text field.
    const D2D1_ROUNDED_RECT fr = D2D1::RoundedRect(g.field, 5.0f * u, 5.0f * u);
    dc->FillRoundedRectangle(fr, fieldBg.Get());
    dc->DrawRoundedRectangle(fr, accentB.Get(), 1.5f * u);

    const float padX = 8.0f * u;
    const float innerW = (g.field.right - g.field.left) - 2.0f * padX;
    ComPtr<IDWriteTextLayout> layout = MakeRenameLayout(u);
    if (layout) {
        auto posX = [&](size_t pos) {
            float x = 0, y = 0;
            DWRITE_HIT_TEST_METRICS m{};
            layout->HitTestTextPosition((UINT32)pos, FALSE, &x, &y, &m);
            return x;
        };
        DWRITE_TEXT_METRICS tm{};
        layout->GetMetrics(&tm);
        const float caretX = posX(m_rename.caret);
        // Keep the caret in view; never scroll past the end of the text.
        if (caretX - m_renameScrollX > innerW) m_renameScrollX = caretX - innerW;
        if (caretX - m_renameScrollX < 0.0f) m_renameScrollX = caretX;
        m_renameScrollX = (std::max)(0.0f, (std::min)(m_renameScrollX, (std::max)(0.0f, tm.widthIncludingTrailingWhitespace - innerW)));
        if (caretX - m_renameScrollX > innerW) m_renameScrollX = caretX - innerW;

        const float ox = g.field.left + padX - m_renameScrollX;
        dc->PushAxisAlignedClip(D2D1::RectF(g.field.left + 2.0f * u, g.field.top, g.field.right - 2.0f * u, g.field.bottom),
                                D2D1_ANTIALIAS_MODE_ALIASED);
        const float lineTop = g.field.top + 7.0f * u, lineBottom = g.field.bottom - 7.0f * u;
        if (m_rename.anchor != m_rename.caret) {
            const float a = posX((std::min)(m_rename.anchor, m_rename.caret));
            const float b = posX((std::max)(m_rename.anchor, m_rename.caret));
            dc->FillRectangle(D2D1::RectF(ox + a, lineTop, ox + b, lineBottom), sel.Get());
        }
        dc->DrawTextLayout(D2D1::Point2F(ox, g.field.top), layout.Get(), text.Get());
        const float cx = std::round(ox + caretX);
        dc->FillRectangle(D2D1::RectF(cx, lineTop, cx + (std::max)(1.0f, 1.5f * u), lineBottom), text.Get());
        dc->PopAxisAlignedClip();
    }

    // Error, or the key hint.
    if (!m_rename.error.empty()) {
        dc->DrawText(m_rename.error.c_str(), (UINT32)m_rename.error.size(), smallFmt.Get(), g.note, errB.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    } else {
        static constexpr const wchar_t* kHint = L"Enter or Tab to rename  \u00b7  Esc to cancel";
        dc->DrawText(kHint, (UINT32)wcslen(kHint), smallFmt.Get(), g.note, sub.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // Buttons.
    {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(g.ok, 6.0f * u, 6.0f * u);
        dc->FillRoundedRectangle(rr, accentB.Get());
        if (m_rename.hover == RenameHit::Ok) dc->FillRoundedRectangle(rr, hover.Get());
        dc->DrawText(L"OK", 2, btnFmt.Get(), g.ok, white.Get());
    }
    {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(g.cancel, 6.0f * u, 6.0f * u);
        dc->FillRoundedRectangle(rr, m_rename.hover == RenameHit::Cancel ? hover.Get() : panelBg.Get());
        dc->DrawRoundedRectangle(rr, border.Get(), 1.0f);
        dc->DrawText(L"Cancel", 6, btnFmt.Get(), g.cancel, text.Get());
    }
}

void UIRenderer::DrawInfoBar(ID2D1DeviceContext* dc) {
    if (g_imagePath.empty() || !m_panelFormat) return;
    const float s = m_uiScale;
    const float fs = g_config.InfoBarFontSize / 12.0f; // bar grows with its text
    const float padX = 12.0f * fs * s;
    const float margin = 8.0f * s;
    const float rowH = (float)GetInfoBarRowHeight();
    const float lineH = rowH * 0.5f - 2.0f * fs * s;
    const float maxTextW = (std::max)(0.0f, (float)m_width - 2.0f * (margin + padX));

    const std::vector<InfoProp> props = BuildInfoProps();
    std::vector<float> slotW;
    const float propsW = LayoutInfoProps(props, slotW);
    std::wstring name = InfoBarFileName();
    float nameW = MeasureTextWidth(name, m_panelFormat.Get());
    if (nameW > maxTextW) {
        name = MakeMiddleEllipsis(maxTextW, name, m_panelFormat.Get());
        nameW = (std::min)(MeasureTextWidth(name, m_panelFormat.Get()), maxTextW);
    }
    const float contentW = (std::min)((std::max)(propsW, nameW), maxTextW);

    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();
    ComPtr<ID2D1SolidColorBrush> textBrush, subBrush;
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.10f, 0.10f, 0.12f, 1.0f)
                                    : D2D1::ColorF(0.92f, 0.92f, 0.94f, 1.0f), &textBrush);
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.30f, 0.30f, 0.34f, 1.0f)
                                    : D2D1::ColorF(0.72f, 0.72f, 0.76f, 1.0f), &subBrush);
    if (!textBrush || !subBrush) return;

    float top = 0.0f;
    float barLeft = 0.0f; // floating pill's left edge
    if (g_config.InfoBarDocked) {
        // Solid bottom frame: the image viewport ends above it (see GetDockedInfoBarHeight).
        top = (float)m_height - rowH;
        const float edgeTop = (float)m_height - (float)GetDockedInfoBarHeight();
        ComPtr<ID2D1SolidColorBrush> frameBrush, edgeBrush;
        dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.90f, 0.90f, 0.91f, 1.0f)
                                        : D2D1::ColorF(0.06f, 0.06f, 0.07f, 1.0f), &frameBrush);
        dc->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 0.10f) : D2D1::ColorF(1, 1, 1, 0.08f), &edgeBrush);
        if (!frameBrush || !edgeBrush) return;
        dc->FillRectangle(D2D1::RectF(0.0f, top, (float)m_width, (float)m_height), frameBrush.Get());
        dc->FillRectangle(D2D1::RectF(0.0f, edgeTop, (float)m_width, edgeTop + 1.0f), edgeBrush.Get());
    } else {
        top = (float)m_height - rowH - margin;
        const float barW = contentW + 2.0f * padX;
        const float left = barLeft = (g_config.InfoBarAlign == 0) ? margin
            : (g_config.InfoBarAlign == 2) ? std::round((float)m_width - margin - barW)
            : std::round(((float)m_width - barW) * 0.5f);
        ComPtr<ID2D1SolidColorBrush> bgBrush;
        dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.97f, 0.97f, 0.98f, 0.82f)
                                        : D2D1::ColorF(0.08f, 0.08f, 0.10f, 0.72f), &bgBrush);
        if (!bgBrush) return;
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, top, left + barW, top + rowH), 6.0f * s, 6.0f * s), bgBrush.Get());
    }

    const float line1Top = top + 2.0f * fs * s;
    const float line2Top = line1Top + lineH;

    // Floating bar on the left/right: both lines hug that side of the pill.
    // Otherwise (centred, or docked) they are centred in the window.
    const int align = g_config.InfoBarDocked ? 1 : g_config.InfoBarAlign;
    auto lineX = [&](float w) {
        if (align == 0) return std::round(barLeft + padX);
        if (align == 2) return std::round(barLeft + padX + contentW - w);
        return std::round(((float)m_width - w) * 0.5f);
    };

    // Line 1: file name.
    {
        const float x = lineX(nameW);
        dc->DrawText(name.c_str(), (UINT32)name.size(), m_panelFormat.Get(),
                     D2D1::RectF(x, line1Top, x + nameW + 1.0f, line1Top + lineH), textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // Line 2: properties, each centred in its fixed slot.
    const float sepW = MeasureTextWidth(kInfoSep, m_panelFormat.Get());
    float x = lineX((std::min)(propsW, contentW));
    for (size_t i = 0; i < props.size(); ++i) {
        if (i > 0) {
            dc->DrawText(kInfoSep, (UINT32)wcslen(kInfoSep), m_panelFormat.Get(),
                         D2D1::RectF(x, line2Top, x + sepW + 1.0f, line2Top + lineH), subBrush.Get());
            x += sepW;
        }
        const float w = MeasureTextWidth(props[i].text, m_panelFormat.Get());
        const float tx = std::round(x + (slotW[i] - w) * 0.5f);
        dc->DrawText(props[i].text.c_str(), (UINT32)props[i].text.size(), m_panelFormat.Get(),
                     D2D1::RectF(tx, line2Top, tx + w + 1.0f, line2Top + lineH), subBrush.Get());
        x += slotW[i];
    }
}

// ============================================================================
// Dynamic Layer: OSD, decode progress
// ============================================================================

void UIRenderer::RenderDynamicLayer(ID2D1DeviceContext* dc, HWND hwnd) {
    const auto& themePal = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> whiteBrush, blackBrush, accentBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &whiteBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.6f), &blackBrush);
    dc->CreateSolidColorBrush(themePal.accentFill, &accentBrush);
    m_whiteBrush = whiteBrush;
    m_blackBrush = blackBrush;
    m_accentBrush = accentBrush;

    DrawOSD(dc, hwnd);
    DrawDecodingStatus(dc, hwnd);
}

// ============================================================================
// Gallery Layer: Gallery Overlay
// ============================================================================


// ============================================================================
// Drawing Functions
// ============================================================================

void UIRenderer::DrawOSD(ID2D1DeviceContext* dc, HWND hwnd) {
    if (m_osdOpacity <= 0.01f || m_osdText.empty()) return;
    const float s = m_uiScale;
    const bool light = QuickView::UI::Theme::ResolveEffectiveLightTheme();

    ComPtr<ID2D1SolidColorBrush> bgBrush, textBrush;
    const float osdAlpha = 0.85f * m_osdOpacity;
    dc->CreateSolidColorBrush(light ? D2D1::ColorF(0.95f, 0.95f, 0.97f, osdAlpha)
                                    : D2D1::ColorF(0.08f, 0.08f, 0.10f, osdAlpha), &bgBrush);

    // Light theme: flip light text (the default white) to dark grey.
    D2D1_COLOR_F textColor = m_osdColor;
    if (light) {
        const float luminance = m_osdColor.r * 0.299f + m_osdColor.g * 0.587f + m_osdColor.b * 0.114f;
        if (luminance > 0.6f) textColor = D2D1::ColorF(0.12f, 0.12f, 0.12f, 1.0f);
    }
    textColor.a *= m_osdOpacity;
    dc->CreateSolidColorBrush(textColor, &textBrush);
    if (!bgBrush || !textBrush) return;

    const float paddingV = 10.0f * s;
    ComPtr<IDWriteTextLayout> textLayout;
    if (m_osdFormat && m_dwriteFactory) {
        m_dwriteFactory->CreateTextLayout(
            m_osdText.c_str(), (UINT32)m_osdText.length(),
            m_osdFormat.Get(), 2000.0f * s, 120.0f * s, &textLayout);
    }

    float toastW = 300.0f * s, toastH = 50.0f * s;
    float paddingH = 24.0f * s;
    if (textLayout) {
        DWRITE_TEXT_METRICS metrics;
        textLayout->GetMetrics(&metrics);
        toastH = metrics.height + paddingV * 2.0f;
        paddingH = (std::max)(24.0f * s, toastH * 0.55f);
        toastW = metrics.width + paddingH * 2.0f;
    }
    const float pillRadius = toastH * 0.5f;

    RECT rc; GetClientRect(hwnd, &rc);
    const float winW = (float)(rc.right - rc.left);

    float x = 0, y = 0;
    if (m_osdPos == OSDPosition::Bottom) {
        x = (winW - toastW) / 2.0f;
        // Keep clear of the info bar and playback controls.
        y = (std::min)((float)m_height - toastH - 80.0f * s, BottomChromeTop() - toastH - 16.0f * s);
    } else if (m_osdPos == OSDPosition::TopRight) {
        x = winW - toastW - 20.0f * s;
        y = 60.0f * s;
    } else {
        x = (winW - toastW) / 2.0f;
        y = 40.0f * s;
    }

    const D2D1_RECT_F bgRect = D2D1::RectF(x, y, x + toastW, y + toastH);
    dc->FillRoundedRectangle(D2D1::RoundedRect(bgRect, pillRadius, pillRadius), bgBrush.Get());
    if (textLayout) {
        dc->DrawTextLayout(D2D1::Point2F(x + paddingH, y + paddingV), textLayout.Get(), textBrush.Get());
    }

    // Progress underline inside the pill
    if (m_osdProgress >= 0.0f) {
        const float p = std::clamp(m_osdProgress, 0.0f, 1.0f);
        const float trackInsetH = (std::max)(16.0f * s, pillRadius * 0.75f);
        const float trackLeft = x + trackInsetH;
        const float trackW = (x + toastW - trackInsetH) - trackLeft;
        const float barH = 2.0f * s;
        const float barY = y + toastH - barH - 3.5f * s;
        if (trackW > 0.0f) {
            ComPtr<ID2D1SolidColorBrush> workBrush;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.25f * m_osdOpacity), &workBrush);
            if (workBrush) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackLeft, barY, trackLeft + trackW, barY + barH), barH * 0.5f, barH * 0.5f), workBrush.Get());
                const float fillRight = trackLeft + trackW * p;
                if (fillRight > trackLeft + 1.0f) {
                    const auto& tp = QuickView::UI::Theme::GetThemePalette();
                    workBrush->SetColor(D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.95f * m_osdOpacity));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackLeft, barY, fillRight, barY + barH), barH * 0.5f, barH * 0.5f), workBrush.Get());
                }
            }
        }
    }
}


void UIRenderer::DrawDecodingStatus(ID2D1DeviceContext* dc, HWND hwnd) {
    const int totalTiles = (m_telemetry.tileCount > 0) ? m_telemetry.tileCount : 0;
    int readyTiles = m_telemetry.tilesReady;
    if (readyTiles < 0) readyTiles = 0;
    if (readyTiles > totalTiles) readyTiles = totalTiles;

    const bool hasViewportTiles = totalTiles > 0;
    const bool hasTileProgressGap = hasViewportTiles && (readyTiles < totalTiles);
    const bool tilePipelineActive = hasViewportTiles || (m_telemetry.activeTileJobs > 0);
    const bool baseLoading =
        !tilePipelineActive &&
        !m_telemetry.baseLayerReady &&
        (m_telemetry.heavyBusyWorkers > 0);
    // [Fix] g_isLoading is the authoritative "load in progress" flag from main thread.
    // It bypasses telemetry conditions which can be stale (e.g. Phase 1 skeleton sets
    // baseLayerReady=true before Phase 2 resets it, leaving no OnPaint trigger between).
    bool decodingActive = hasTileProgressGap || baseLoading || (g_isLoading && !tilePipelineActive) || 
                          g_isLeftPaneDecoding || m_telemetry.masterWarmupActive;
    
    // [Fix] Only show decode progress bar for Titan images as per user requirement.
    // However, if we are actively full-decoding on the main/background thread (g_isLeftPaneDecoding),
    // we MUST show the progress bar to provide visual feedback.
    if (!g_isNavigatingToTitan && !hasTileProgressGap && !baseLoading && !g_isLeftPaneDecoding) {
        decodingActive = false;
    }


    // Only show the bar for loads that take a while: quick ones (most animated
    // images, ordinary photos) finish before it would appear, so nothing flashes.
    const DWORD now = GetTickCount();
    constexpr DWORD kShowDelayMs = 400;
    if (decodingActive) {
        if (m_decodeStartTime == 0) m_decodeStartTime = now;
    } else {
        m_decodeStartTime = 0;
    }
    m_decodePending = decodingActive && (now - m_decodeStartTime < kShowDelayMs);
    if (m_decodePending) decodingActive = false;
    if (m_decodeWasActive && !decodingActive && !m_decodePending) {
        m_decodeFinishTime = now;
        m_decodeDisplayedProgress = 1.0f;
    }
    m_decodeWasActive = decodingActive;


    float alpha = 0.0f;
    float progress = 0.0f;
    bool scanningMode = false;
    bool finishingMode = false;

    if (decodingActive) {

        alpha = 0.90f;

        if (hasTileProgressGap && readyTiles > 0) {
            progress = std::clamp((float)readyTiles / (float)totalTiles, 0.0f, 1.0f);
            m_decodeDisplayedProgress = progress;
        } else {
            scanningMode = true;
            m_decodeDisplayedProgress = 0.0f;
        }
    } else if (m_decodeFinishTime != 0) {
        const DWORD elapsed = now - m_decodeFinishTime;
        if (elapsed >= 500) {
            m_decodeFinishTime = 0;
            m_decodeDisplayedProgress = 0.0f;
            m_decodeLastScanTickMs = 0;
            m_decodeNeedsAnimTimer = false;
            return;
        }
        finishingMode = true;

        alpha = 1.0f - ((float)elapsed / 500.0f);
        progress = 1.0f;
    } else {
        m_decodeDisplayedProgress = 0.0f;
        // Continue: one-shot forced test bar may still need to draw.
    }

    D2D1_SIZE_F rtSize = dc->GetSize();
    float drawW = (m_width > 0) ? (float)m_width : rtSize.width;
    float drawH = (m_height > 0) ? (float)m_height : rtSize.height;
    float padX = 0.0f;
    float topInset = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, padX, topInset);
    (void)padX;

    // Adaptive thickness for high-DPI / high-resolution displays.
    // Keep enough visual presence while preserving "edge focus" subtlety.
    float dpiScale = m_uiScale;
    if (dpiScale < 1.0f) dpiScale = 1.0f;
    float resBoost = 1.0f;
    if (drawW >= 3000.0f || drawH >= 1700.0f) resBoost = 1.18f;
    if (drawW >= 3800.0f || drawH >= 2100.0f) resBoost = 1.30f;
    float barThickness = 3.0f * dpiScale * resBoost;
    if (barThickness < 3.0f) barThickness = 3.0f;
    if (barThickness > 6.0f) barThickness = 6.0f;
    const float glowPad = barThickness * 0.45f;
    const float barY = topInset + 1.0f;
    D2D1_RECT_F fullBar = D2D1::RectF(0.0f, barY, drawW, barY + barThickness);
    D2D1_RECT_F fullBarShadow = D2D1::RectF(0.0f, barY + 1.0f, drawW, barY + barThickness + 2.0f);

    const auto& tp = QuickView::UI::Theme::GetThemePalette();
    ComPtr<ID2D1SolidColorBrush> workBrush;
    D2D1_COLOR_F trackColor = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 0.25f * alpha);
    if (alpha > 0.0f) {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.10f, 0.16f, 0.90f * alpha), &workBrush);
        if (!workBrush) return;
        dc->FillRectangle(fullBarShadow, workBrush.Get());

        workBrush->SetColor(trackColor);
        dc->FillRectangle(fullBar, workBrush.Get());

        workBrush->SetColor(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 0.40f * alpha));
        dc->FillRectangle(D2D1::RectF(0.0f, barY, drawW, barY + 1.0f), workBrush.Get());
    }

    if (alpha > 0.0f && scanningMode && workBrush) {
        // Electric-arc flow: wall-clock progression independent of paint cadence.
        const uint64_t nowMs = ::GetTickCount64();
        if (m_decodeLastScanTickMs == 0 || nowMs <= m_decodeLastScanTickMs) {
            m_decodeLastScanTickMs = nowMs;
        } else {
            const uint64_t dtMs = (std::min<uint64_t>)(nowMs - m_decodeLastScanTickMs, 100ull);
            m_decodeLastScanTickMs = nowMs;
            m_decodeScanPhase += static_cast<float>(dtMs) * 0.00055f;
            if (m_decodeScanPhase >= 1.0f) m_decodeScanPhase -= std::floor(m_decodeScanPhase);
        }

        float packetW = drawW * 0.18f;
        if (packetW < 64.0f) packetW = 64.0f;
        if (packetW > 220.0f) packetW = 220.0f;

        float xHead = m_decodeScanPhase * (drawW + packetW) - packetW;

        auto DrawArcSegment = [&](float left, float right, float bodyAlpha, float glowAlpha) {
            if (right <= 0.0f || left >= drawW) return;
            if (left < 0.0f) left = 0.0f;
            if (right > drawW) right = drawW;

            D2D1_RECT_F seg = D2D1::RectF(left, barY, right, barY + barThickness);
            D2D1_RECT_F segGlow = D2D1::RectF(left, barY - glowPad, right, barY + barThickness + glowPad);
            D2D1_RECT_F segShadow = D2D1::RectF(left, barY + 1.0f, right, barY + barThickness + 2.0f);

            workBrush->SetColor(D2D1::ColorF(0.06f, 0.10f, 0.16f, 0.90f * alpha));
            dc->FillRectangle(segShadow, workBrush.Get());

            workBrush->SetColor(D2D1::ColorF(tp.accentGlow.r, tp.accentGlow.g, tp.accentGlow.b, (glowAlpha + 0.06f) * alpha));
            dc->FillRectangle(segGlow, workBrush.Get());

            workBrush->SetColor(D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, (bodyAlpha + 0.04f) * alpha));
            dc->FillRectangle(seg, workBrush.Get());
        };

        // Head and trailing arc fragments
        DrawArcSegment(xHead - packetW * 0.55f, xHead, 0.36f, 0.14f);
        DrawArcSegment(xHead - packetW * 0.22f, xHead + packetW * 0.15f, 0.66f, 0.22f);
        DrawArcSegment(xHead + packetW * 0.02f, xHead + packetW * 0.44f, 0.96f, 0.30f);

        // Spark fragment near head for "arc" feel.
        float sparkOffset = sinf((float)now * 0.006f) * packetW * 0.08f;
        DrawArcSegment(xHead + packetW * 0.46f + sparkOffset, xHead + packetW * 0.56f + sparkOffset, 0.98f, 0.34f);
    } else if (alpha > 0.0f && workBrush) {
        float fillW = progress * drawW;
        if (fillW < 0.0f) fillW = 0.0f;
        if (fillW > drawW) fillW = drawW;

        D2D1_RECT_F fillRect = D2D1::RectF(0.0f, barY, fillW, barY + barThickness);
        D2D1_RECT_F fillGlow = D2D1::RectF(0.0f, barY - glowPad, fillW, barY + barThickness + glowPad);
        D2D1_RECT_F fillShadow = D2D1::RectF(0.0f, barY + 1.0f, fillW, barY + barThickness + 2.0f);

        float flashBoost = 0.0f;
        if (finishingMode) {
            DWORD elapsed = now - m_decodeFinishTime;
            if (elapsed < 120) {
                float t = (float)elapsed / 120.0f;
                flashBoost = (1.0f - t) * 0.30f;
            }
        }

        D2D1_COLOR_F fillColor = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, (std::min)(1.0f, alpha + flashBoost));
        D2D1_COLOR_F glowColor = D2D1::ColorF(tp.accentGlow.r, tp.accentGlow.g, tp.accentGlow.b, (std::min)(1.0f, 0.40f * alpha + flashBoost * 0.40f));

        workBrush->SetColor(D2D1::ColorF(0.06f, 0.10f, 0.16f, 0.90f * alpha));
        dc->FillRectangle(fillShadow, workBrush.Get());
        workBrush->SetColor(glowColor);
        dc->FillRectangle(fillGlow, workBrush.Get());
        workBrush->SetColor(fillColor);
        dc->FillRectangle(fillRect, workBrush.Get());

        D2D1_COLOR_F fillStroke = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, (std::min)(1.0f, 0.46f * alpha + flashBoost * 0.50f));
        workBrush->SetColor(fillStroke);
        dc->FillRectangle(D2D1::RectF(0.0f, barY, fillW, barY + 1.0f), workBrush.Get());

        // Progress head highlight: improves readability on bright/complex images.
        if (fillW > 1.0f && fillW < drawW) {
            float headW = barThickness * 1.4f;
            if (headW < 2.0f) headW = 2.0f;
            if (headW > 6.0f) headW = 6.0f;
            D2D1_RECT_F headRect = D2D1::RectF(fillW - headW, barY - glowPad * 0.35f, fillW, barY + barThickness + glowPad * 0.35f);
            D2D1_COLOR_F headColor = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, (std::min)(1.0f, 0.52f * alpha + flashBoost * 0.35f));
            workBrush->SetColor(headColor);
            dc->FillRectangle(headRect, workBrush.Get());
        }
    }

    if (!(alpha > 0.0f && scanningMode)) {
        m_decodeLastScanTickMs = 0;
    }
    m_decodeNeedsAnimTimer = (decodingActive && scanningMode) || (m_decodeFinishTime != 0) || m_decodePending;
}

RECT UIRenderer::CalculateDecodeProgressDirtyRect(HWND hwnd) const noexcept {
    if (m_width == 0 || m_height == 0) {
        return RECT{ 0, 0, 0, 0 };
    }
    float padX = 0.0f;
    float topInset = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, padX, topInset);
    (void)padX;

    const float drawW = static_cast<float>(m_width);
    const float drawH = static_cast<float>(m_height);
    float dpiScale = m_uiScale;
    if (dpiScale < 1.0f) dpiScale = 1.0f;
    float resBoost = 1.0f;
    if (drawW >= 3000.0f || drawH >= 1700.0f) resBoost = 1.18f;
    if (drawW >= 3800.0f || drawH >= 2100.0f) resBoost = 1.30f;
    float barThickness = 3.0f * dpiScale * resBoost;
    if (barThickness < 3.0f) barThickness = 3.0f;
    if (barThickness > 6.0f) barThickness = 6.0f;
    const float glowPad = barThickness * 0.45f;
    const float barY = topInset + 1.0f;
    const LONG dirtyBottom = (std::min)(
        static_cast<LONG>(m_height),
        static_cast<LONG>(std::ceil(barY + barThickness + glowPad + 6.0f)));
    return RECT{ 0, 0, static_cast<LONG>(m_width), dirtyBottom };
}

bool UIRenderer::RenderDecodeProgressOnly(HWND hwnd, const ImageEngine::TelemetrySnapshot& telemetry) {
    m_telemetry = telemetry;
    if (!m_compEngine || !m_compEngine->IsInitialized() || m_width == 0 || m_height == 0) {
        return false;
    }

    const int totalTiles = (m_telemetry.tileCount > 0) ? m_telemetry.tileCount : 0;
    const int readyTiles = std::clamp(m_telemetry.tilesReady, 0, totalTiles);
    const bool hasViewportTiles = totalTiles > 0;
    const bool hasTileProgressGap = hasViewportTiles && (readyTiles < totalTiles);
    const bool tilePipelineActive = hasViewportTiles || (m_telemetry.activeTileJobs > 0);
    const bool baseLoading =
        !tilePipelineActive &&
        !m_telemetry.baseLayerReady &&
        (m_telemetry.heavyBusyWorkers > 0);
    bool decodingActive = hasTileProgressGap || baseLoading || (g_isLoading && !tilePipelineActive) ||
                          g_isLeftPaneDecoding || m_telemetry.masterWarmupActive;
    if (!g_isNavigatingToTitan && !hasTileProgressGap && !baseLoading && !g_isLeftPaneDecoding) {
        decodingActive = false;
    }

    if (!decodingActive && !m_decodeWasActive && m_decodeFinishTime == 0) {
        m_decodeNeedsAnimTimer = false;
        m_decodeLastScanTickMs = 0;
        return true;
    }

    const bool canUseLocalDirtyRect = !m_isDynamicDirty;

    if (canUseLocalDirtyRect) {
        const RECT barRect = CalculateDecodeProgressDirtyRect(hwnd);
        if (barRect.right > barRect.left && barRect.bottom > barRect.top) {
            ID2D1DeviceContext* dc = m_compEngine->BeginLayerUpdate(UILayer::Dynamic, &barRect);
            if (dc) {
                DrawDecodingStatus(dc, hwnd);
                m_compEngine->EndLayerUpdate(UILayer::Dynamic);
                m_compEngine->Commit();
                return true;
            }
        }
    }

    MarkDynamicDirty();
    return false;
}

void UIRenderer::DrawWin10WindowBorder(ID2D1DeviceContext* dc, HWND hwnd) {
    if (SystemInfo::IsWindows11OrGreater() || !dc || !hwnd ||
        m_width < 2 || m_height < 2 || m_isFullscreen || IsZoomed(hwnd)) {
        return;
    }

    extern uint32_t GetWin10WindowBorderState(HWND hwnd, bool* outVisible, bool* outActive) noexcept;

    bool visible = false;
    bool isActive = false;
    const uint32_t colorRef = GetWin10WindowBorderState(hwnd, &visible, &isActive);
    constexpr uint32_t kDwmColorNone = 0xFFFFFFFEu;
    constexpr uint32_t kDwmColorDefault = 0xFFFFFFFFu;
    if (!visible || colorRef == kDwmColorNone) {
        return;
    }

    D2D1_COLOR_F strokeColor{};
    if (colorRef == kDwmColorDefault) {
        const bool isLight = IsLightThemeActive();
        if (isLight) {
            strokeColor = isActive
                ? D2D1::ColorF(0.44f, 0.44f, 0.44f, 0.78f)
                : D2D1::ColorF(0.67f, 0.67f, 0.67f, 0.60f);
        } else {
            strokeColor = isActive
                ? D2D1::ColorF(0.32f, 0.32f, 0.34f, 0.90f)
                : D2D1::ColorF(0.24f, 0.24f, 0.26f, 0.70f);
        }
    } else {
        strokeColor = D2D1::ColorF(
            static_cast<float>(colorRef & 0xFFu) / 255.0f,
            static_cast<float>((colorRef >> 8) & 0xFFu) / 255.0f,
            static_cast<float>((colorRef >> 16) & 0xFFu) / 255.0f,
            1.0f);
    }

    ComPtr<ID2D1SolidColorBrush> borderBrush;
    if (FAILED(dc->CreateSolidColorBrush(strokeColor, &borderBrush)) || !borderBrush) {
        return;
    }

    // Static layer context uses 96 DPI (1:1 physical pixels); draw an aliased 1px inner border.
    const D2D1_ANTIALIAS_MODE prevAA = dc->GetAntialiasMode();
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    const D2D1_RECT_F borderRect = D2D1::RectF(
        0.5f,
        0.5f,
        static_cast<float>(m_width) - 0.5f,
        static_cast<float>(m_height) - 0.5f);
    dc->DrawRectangle(borderRect, borderBrush.Get(), 1.0f);
    dc->SetAntialiasMode(prevAA);
}

void UIRenderer::DrawWindowControls(ID2D1DeviceContext* dc, HWND hwnd) {
    if (!m_showControls && m_winCtrlHover == -1) return;
    const float s = m_uiScale;
    float btnW = 28.0f * s;
    float btnH = 28.0f * s;

    // Do not draw if there is not even enough space for the buttons
    if (m_width < btnW * 3) return;
    
    // [Fix] Only apply offset when MAXIMIZED (has hidden border)
    // Fullscreen has NO border, so no offset needed
    float xOffset = 0.0f;
    float yOffset = 0.0f;
    GetMaximizedWindowPaddings(hwnd, m_isFullscreen, xOffset, yOffset);
    
    // The bar sits flush in the top-right corner (honouring the hidden border of a
    // maximized window), so the mouse can be thrown into the corner or against the
    // top edge and still land on a button.
    float padX = 2.0f * s;
    float padY = 2.0f * s;
    float rightEdge = (float)m_width - xOffset - padX;
    float topEdge = yOffset + padY;

    D2D1_RECT_F closeRect = D2D1::RectF(rightEdge - btnW, topEdge, rightEdge, btnH + topEdge);
    D2D1_RECT_F maxRect = D2D1::RectF(rightEdge - btnW * 2, topEdge, rightEdge - btnW, btnH + topEdge);
    D2D1_RECT_F minRect = D2D1::RectF(rightEdge - btnW * 3, topEdge, rightEdge - btnW * 2, btnH + topEdge);
    
    // Square against the top and right edges, rounded only at the bottom-left.
    D2D1_RECT_F capsuleRect = D2D1::RectF(
        minRect.left - padX,
        minRect.top - padY,
        closeRect.right + padX, 
        closeRect.bottom + padY
    );
    float cornerRadius = (capsuleRect.bottom - capsuleRect.top) * 0.5f;

    ComPtr<ID2D1Layer> layer;
    bool useLayer = false;
    if (SUCCEEDED(dc->CreateLayer(&layer))) {
        D2D1_LAYER_PARAMETERS params = D2D1::LayerParameters();
        params.contentBounds = capsuleRect;
        // Expand layer bounds to accommodate shadow diffusion exactly like Toolbar
        float shadowMargin = 60.0f * s;
        params.contentBounds.left -= shadowMargin;
        params.contentBounds.top -= shadowMargin;
        params.contentBounds.right += shadowMargin;
        params.contentBounds.bottom += shadowMargin;
        params.opacity = 1.0f;
        dc->PushLayer(params, layer.Get());
        useLayer = true;
    }

    const bool isLight = IsLightThemeActive();
    {
        ComPtr<ID2D1SolidColorBrush> bgBrush;
        const D2D1_COLOR_F bg = isLight ? D2D1::ColorF(0.95f, 0.95f, 0.97f, 0.85f) : D2D1::ColorF(0.08f, 0.08f, 0.10f, 0.85f);
        dc->CreateSolidColorBrush(bg, &bgBrush);
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (bgBrush && factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
            const D2D1_RECT_F& c = capsuleRect;
            sink->BeginFigure(D2D1::Point2F(c.left, c.top), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(c.right, c.top));
            sink->AddLine(D2D1::Point2F(c.right, c.bottom));
            sink->AddLine(D2D1::Point2F(c.left + cornerRadius, c.bottom));
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(c.left, c.bottom - cornerRadius), D2D1::SizeF(cornerRadius, cornerRadius),
                                          0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            dc->FillGeometry(geo.Get(), bgBrush.Get());
        }
    }

    // Click areas run to the window's top edge (and, for Close, its right edge), and
    // cover the bar's padding, so there is no dead strip above or beside the buttons.
    m_winCloseRect = D2D1::RectF(closeRect.left, 0.0f, (float)m_width, capsuleRect.bottom);
    m_winMaxRect = D2D1::RectF(maxRect.left, 0.0f, maxRect.right, capsuleRect.bottom);
    m_winMinRect = D2D1::RectF(capsuleRect.left, 0.0f, minRect.right, capsuleRect.bottom);
    
    // Hover backgrounds (Glow / Halo Effect)
    auto DrawHover = [&](const D2D1_RECT_F& r, D2D1_COLOR_F color) {
        float cx = (r.left + r.right) * 0.5f;
        float cy = (r.top + r.bottom) * 0.5f;
        // The capsule height is 32px (28 + 2*padY).
        // A radius of 0.5f * 28 = 14px (diameter 28px) ensures the glow stays perfectly inside the capsule.
        float radius = std::min(r.right - r.left, r.bottom - r.top) * 0.5f;
        
        ComPtr<ID2D1GradientStopCollection> stops;
        D2D1_GRADIENT_STOP stopData[2];
        stopData[0].position = 0.0f;
        stopData[0].color = color;
        stopData[1].position = 1.0f;
        stopData[1].color = D2D1::ColorF(color.r, color.g, color.b, 0.0f); // fade to transparent
        
        dc->CreateGradientStopCollection(stopData, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &stops);
        
        if (stops) {
            ComPtr<ID2D1RadialGradientBrush> radialBrush;
            D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES radialProps = D2D1::RadialGradientBrushProperties(
                D2D1::Point2F(cx, cy),
                D2D1::Point2F(0, 0),
                radius,
                radius
            );
            dc->CreateRadialGradientBrush(radialProps, stops.Get(), &radialBrush);
            if (radialBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), radialBrush.Get());
            }
        }
    };

    if (m_winCtrlHover == 0) {
        // macOS Red
        DrawHover(closeRect, D2D1::ColorF(1.0f, 0.37f, 0.34f, 0.85f));
    } else if (m_winCtrlHover == 1) {
        // macOS Green
        DrawHover(maxRect, D2D1::ColorF(0.15f, 0.79f, 0.25f, 0.85f));
    } else if (m_winCtrlHover == 2) {
        // Vibrant Blue for Min
        DrawHover(minRect, D2D1::ColorF(0.0f, 0.48f, 1.0f, 0.85f));
    }

    ComPtr<ID2D1SolidColorBrush> foregroundBrush, accentBrush;
    dc->CreateSolidColorBrush(isLight ? D2D1::ColorF(D2D1::ColorF::Black) : D2D1::ColorF(D2D1::ColorF::White), &foregroundBrush);
    dc->CreateSolidColorBrush(QuickView::UI::Theme::GetThemePalette().accentText, &accentBrush);
    
    auto DrawIcon = [&](Icons::IconGlyph icon, D2D1_RECT_F rect, ID2D1Brush* brush, float iconScale) {
        if (!icon) return;
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        const float side = (std::min)(w, h) * iconScale;
        const float cx = (rect.left + rect.right) * 0.5f;
        const float cy = (rect.top + rect.bottom) * 0.5f;
        D2D1_RECT_F iconRect = D2D1::RectF(cx - side * 0.5f, cy - side * 0.5f, cx + side * 0.5f, cy + side * 0.5f);
        
        // Zero-cost abstraction: direct rendering without 4-way shadow
        QuickView::UI::GeekIconRenderer::DrawVectorIcon(dc, *icon, iconRect, brush);
    };
    
    DrawIcon(Icons::Minimize, minRect, foregroundBrush.Get(), 0.43f);
    DrawIcon((IsZoomed(hwnd) || m_isFullscreen) ? Icons::Restore : Icons::Maximize, maxRect, foregroundBrush.Get(), 0.43f);
    
    // For close button, if hovered, make icon white for contrast against red circle
    ComPtr<ID2D1SolidColorBrush> whiteBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBrush);
    ID2D1Brush* closeBrush = (m_winCtrlHover == 0) ? whiteBrush.Get() : foregroundBrush.Get();
    DrawIcon(Icons::ExitToolbar, closeRect, closeBrush, 0.43f);
    if (useLayer) dc->PopLayer();
}



// ============================================================================
// Window Controls Hit Testing (Unified with DrawWindowControls)
// ============================================================================
WindowControlHit UIRenderer::HitTestWindowControls(float x, float y) {
    if (!m_showControls) return WindowControlHit::None;
    
    // Helper: Point in rect
    auto PtInRect = [](float px, float py, const D2D1_RECT_F& r) {
        return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
    };
    
    if (PtInRect(x, y, m_winCloseRect)) return WindowControlHit::Close;
    if (PtInRect(x, y, m_winMaxRect)) return WindowControlHit::Maximize;
    if (PtInRect(x, y, m_winMinRect)) return WindowControlHit::Minimize;
    
    return WindowControlHit::None;
}

float UIRenderer::GetWindowControlsWidth() const {
    if (!m_showControls && m_winCtrlHover == -1) return 0.0f;
    const float s = m_uiScale;
    float btnW = 28.0f * s;
    if (m_width < btnW * 3) return 0.0f;

    float xOffset = 0.0f;
    float yOffset = 0.0f;
    extern HWND g_mainHwnd;
    if (g_mainHwnd) {
        GetMaximizedWindowPaddings(g_mainHwnd, m_isFullscreen, xOffset, yOffset);
    }

    float padX = 2.0f * s;
    float rightEdge = (float)m_width - xOffset - padX;
    float capsuleLeft = rightEdge - btnW * 3 - padX;
    
    float controlsWidth = (float)m_width - capsuleLeft;
    return (controlsWidth > 0.0f) ? controlsWidth : 0.0f;
}










static void GetCleanButtonText(const wchar_t *src, wchar_t *dest,
                               size_t destSize) {
  if (destSize == 0 || !dest) return;
  size_t i = 0;
  while (src[i] != L'\0' && src[i] != L'\t' && i < destSize - 1) {
    dest[i] = src[i];
    i++;
  }
  dest[i] = L'\0';
  size_t len = i;
  if (len >= 3 && dest[len - 1] == L'.' && dest[len - 2] == L'.' &&
      dest[len - 3] == L'.') {
    dest[len - 3] = L'\0';
  }
}

static const wchar_t *GetWelcomeSubtitle() {
  return L"Fast, simple image viewer";
}

void UIRenderer::DrawWelcomeScreen(ID2D1DeviceContext *dc) {
  // Ensure DWrite text formats are initialized with current UI scale
  EnsureTextFormats();

  const auto& tp = QuickView::UI::Theme::GetThemePalette();
  const D2D1_COLOR_F af = tp.accentFill;

  // 1. Draw Smooth Linear Gradient Window Background (No Color Banding)
  {
    ComPtr<ID2D1LinearGradientBrush> bgBrush;
    ComPtr<ID2D1GradientStopCollection> bgStopCollection;
    std::array<D2D1_GRADIENT_STOP, 3> bgStops;
    if (IsLightThemeActive()) {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(0.98f, 0.98f, 0.99f, 1.0f)};
      bgStops[1] = D2D1_GRADIENT_STOP{0.72f, D2D1::ColorF(0.955f + af.r * 0.01f, 0.960f + af.g * 0.01f, 0.975f + af.b * 0.01f, 1.0f)};
      bgStops[2] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(0.92f + af.r * 0.03f, 0.93f + af.g * 0.03f, 0.95f + af.b * 0.03f, 1.0f)};
    } else {
      // Deep space void softly tinted by subtle ambient accent atmosphere
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(0.006f, 0.006f, 0.008f, 1.0f)};
      bgStops[1] = D2D1_GRADIENT_STOP{0.72f, D2D1::ColorF(0.008f + af.r * 0.014f, 0.009f + af.g * 0.014f, 0.012f + af.b * 0.014f, 1.0f)};
      bgStops[2] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(0.012f + af.r * 0.060f, 0.014f + af.g * 0.060f, 0.018f + af.b * 0.060f, 1.0f)};
    }

    if (SUCCEEDED(
            dc->CreateGradientStopCollection(bgStops.data(), static_cast<UINT32>(bgStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &bgStopCollection))) {
      if (SUCCEEDED(dc->CreateLinearGradientBrush(
              D2D1::LinearGradientBrushProperties(
                  D2D1::Point2F(m_width / 2.0f, 0.0f),
                  D2D1::Point2F(m_width / 2.0f, (float)m_height)),
              bgStopCollection.Get(), &bgBrush))) {
        dc->FillRectangle(D2D1::RectF(0, 0, (float)m_width, (float)m_height),
                          bgBrush.Get());
      }
    }
  }

  // 2. Draw Space Station Horizon Glow (Smooth Gaussian falloff with linear gamma blending)
  {
    float w = (float)m_width;
    float h = (float)m_height;
    float s = m_uiScale;

    float curvePeakY = h - 57.5f * s;
    const D2D1_COLOR_F skyGlowBase = tp.isLight ? tp.accentFill : tp.accentText;
    const D2D1_COLOR_F horizonGlowColor = tp.isLight ? tp.accentFill : tp.accentGlow;

    // Smooth 6-stop Gaussian-like falloff in linear light (D2D1_GAMMA_1_0) to eliminate banding & edge cutoff
    ComPtr<ID2D1RadialGradientBrush> upGlowBrush;
    {
      ComPtr<ID2D1GradientStopCollection> upStopsCol;
      const float peakA = tp.isLight ? 0.24f : 0.34f;
      const std::array<D2D1_GRADIENT_STOP, 6> upStops = {{
          { 0.00f, D2D1::ColorF(skyGlowBase.r, skyGlowBase.g, skyGlowBase.b, peakA) },
          { 0.16f, D2D1::ColorF(horizonGlowColor.r, horizonGlowColor.g, horizonGlowColor.b, peakA * 0.62f) },
          { 0.34f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.28f) },
          { 0.56f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.10f) },
          { 0.78f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.025f) },
          { 1.00f, D2D1::ColorF(af.r, af.g, af.b, 0.0f) }
      }};
      if (SUCCEEDED(dc->CreateGradientStopCollection(upStops.data(), static_cast<UINT32>(upStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &upStopsCol))) {
        dc->CreateRadialGradientBrush(
            D2D1::RadialGradientBrushProperties(D2D1::Point2F(w * 0.5f, curvePeakY), D2D1::Point2F(0.0f, 0.0f), w * 0.50f, 68.0f * s),
            upStopsCol.Get(), &upGlowBrush);
      }
    }

    ComPtr<ID2D1RadialGradientBrush> downGlowBrush;
    {
      ComPtr<ID2D1GradientStopCollection> downStopsCol;
      const float peakA = tp.isLight ? 0.48f : 0.65f;
      const std::array<D2D1_GRADIENT_STOP, 6> downStops = {{
          { 0.00f, D2D1::ColorF(skyGlowBase.r, skyGlowBase.g, skyGlowBase.b, peakA) },
          { 0.16f, D2D1::ColorF(horizonGlowColor.r, horizonGlowColor.g, horizonGlowColor.b, peakA * 0.58f) },
          { 0.34f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.26f) },
          { 0.56f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.09f) },
          { 0.78f, D2D1::ColorF(af.r, af.g, af.b, peakA * 0.02f) },
          { 1.00f, D2D1::ColorF(af.r, af.g, af.b, 0.0f) }
      }};
      if (SUCCEEDED(dc->CreateGradientStopCollection(downStops.data(), static_cast<UINT32>(downStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &downStopsCol))) {
        dc->CreateRadialGradientBrush(
            D2D1::RadialGradientBrushProperties(D2D1::Point2F(w * 0.5f, curvePeakY), D2D1::Point2F(0.0f, 0.0f), w * 0.50f, 48.0f * s),
            downStopsCol.Get(), &downGlowBrush);
      }
    }

    // --- 2. Linear Gradient Brush for fading out at left/right ends with
    // center highlight ---
    ComPtr<ID2D1LinearGradientBrush> lineBrush;
    ComPtr<ID2D1GradientStopCollection> linearStopsCol;
    std::array<D2D1_GRADIENT_STOP, 7> linearStops;

    D2D1_COLOR_F coreColor = D2D1::ColorF(tp.accentFill.r, tp.accentFill.g, tp.accentFill.b, 1.0f);
    D2D1_COLOR_F highlightColor = D2D1::ColorF(tp.accentText.r, tp.accentText.g, tp.accentText.b, 1.0f);
    D2D1_COLOR_F fadeColor = coreColor;
    fadeColor.a = 0.0f;

    linearStops[0] = D2D1_GRADIENT_STOP{0.0f, fadeColor};
    linearStops[1] = D2D1_GRADIENT_STOP{0.25f, coreColor};
    linearStops[2] = D2D1_GRADIENT_STOP{0.35f, coreColor};
    linearStops[3] = D2D1_GRADIENT_STOP{0.5f, highlightColor};
    linearStops[4] = D2D1_GRADIENT_STOP{0.65f, coreColor};
    linearStops[5] = D2D1_GRADIENT_STOP{0.75f, coreColor};
    linearStops[6] = D2D1_GRADIENT_STOP{1.0f, fadeColor};

    if (SUCCEEDED(dc->CreateGradientStopCollection(linearStops.data(), static_cast<UINT32>(linearStops.size()),
                                                   &linearStopsCol))) {
      dc->CreateLinearGradientBrush(
          D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f),
                                              D2D1::Point2F(w, 0.0f)),
          linearStopsCol.Get(), &lineBrush);
    }

    // --- 3. Path Geometry for the curved horizon line ---
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);

    if (factory && lineBrush) {
      float horizonBaseY = h - 20.0f * s;
      float horizonCurveY = h - 95.0f * s;

      // Render upward atmospheric scatter BEFORE Earth core so the upper edge has zero geometry clipping
      if (upGlowBrush) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(w * 0.5f, curvePeakY), w * 0.50f, 68.0f * s), upGlowBrush.Get());
      }

      // Draw Earth dark core (solid block strictly below horizon curve)
      ComPtr<ID2D1PathGeometry> earthGeometry;
      if (SUCCEEDED(factory->CreatePathGeometry(&earthGeometry))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(earthGeometry->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(0.0f, horizonBaseY),
                            D2D1_FIGURE_BEGIN_FILLED);
          sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
              D2D1::Point2F(w / 2.0f, horizonCurveY),
              D2D1::Point2F(w, horizonBaseY)));
          sink->AddLine(D2D1::Point2F(w, h));
          sink->AddLine(D2D1::Point2F(0.0f, h));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
        }
        ComPtr<ID2D1SolidColorBrush> earthBrush;
        const D2D1_COLOR_F earthColor = IsLightThemeActive()
            ? D2D1::ColorF(0.92f + af.r * 0.025f, 0.93f + af.g * 0.025f, 0.95f + af.b * 0.025f, 1.0f)
            : D2D1::ColorF(0.004f + af.r * 0.008f, 0.004f + af.g * 0.008f, 0.006f + af.b * 0.008f, 1.0f);
        dc->CreateSolidColorBrush(earthColor, &earthBrush);
        dc->FillGeometry(earthGeometry.Get(), earthBrush.Get());

        // Inner planetary glow strictly inside Earth geometry (generous ry ensures fade completes before bottom clip)
        if (downGlowBrush) {
          ComPtr<ID2D1PathGeometry> downGeo;
          if (SUCCEEDED(factory->CreatePathGeometry(&downGeo))) {
            ComPtr<ID2D1GeometrySink> downSink;
            if (SUCCEEDED(downGeo->Open(&downSink))) {
              downSink->BeginFigure(D2D1::Point2F(0.0f, horizonBaseY), D2D1_FIGURE_BEGIN_FILLED);
              downSink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                  D2D1::Point2F(w * 0.5f, horizonCurveY),
                  D2D1::Point2F(w, horizonBaseY)));
              downSink->AddLine(D2D1::Point2F(w, h));
              downSink->AddLine(D2D1::Point2F(0.0f, h));
              downSink->EndFigure(D2D1_FIGURE_END_CLOSED);
              downSink->Close();
            }
            dc->FillGeometry(downGeo.Get(), downGlowBrush.Get());
          }
        }
      }

      // Draw Core Geometry (the sharp bright horizon line)
      ComPtr<ID2D1PathGeometry> coreGeometry;
      if (SUCCEEDED(factory->CreatePathGeometry(&coreGeometry))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(coreGeometry->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(0.0f, horizonBaseY),
                            D2D1_FIGURE_BEGIN_FILLED);
          sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
              D2D1::Point2F(w / 2.0f, horizonCurveY),
              D2D1::Point2F(w, horizonBaseY)));
          sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
              D2D1::Point2F(w / 2.0f, horizonCurveY + 3.0f * s),
              D2D1::Point2F(0.0f, horizonBaseY)));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
        }
      }
      if (coreGeometry) {
        lineBrush->SetOpacity(1.0f); // Maximize sharpness and intensity
        dc->FillGeometry(coreGeometry.Get(), lineBrush.Get());
      }
    }
  }

  // 3. Compact Vertical Layout Metrics
  float centerX = m_width / 2.0f;
  float centerY = m_height / 2.0f;

  float iconSize = 64.0f * m_uiScale;
  float iconX = centerX - iconSize / 2.0f;
  float iconY = centerY - 110.0f * m_uiScale;
  D2D1_RECT_F iconRect =
      D2D1::RectF(iconX, iconY, iconX + iconSize, iconY + iconSize);

  // 4. Draw Icons Neon Glow Backlight (Radial Gradient)
  {
    ComPtr<ID2D1RadialGradientBrush> glowBrush;
    ComPtr<ID2D1GradientStopCollection> glowStopsCol;
    std::array<D2D1_GRADIENT_STOP, 4> glowStops;
    const D2D1_COLOR_F iconGlow = tp.isLight ? tp.accentFill : tp.accentText;
    const float iconPeakAlpha = IsLightThemeActive() ? 0.14f : 0.20f;
    glowStops[0] = D2D1_GRADIENT_STOP{0.00f, D2D1::ColorF(iconGlow.r, iconGlow.g, iconGlow.b, iconPeakAlpha)};
    glowStops[1] = D2D1_GRADIENT_STOP{0.35f, D2D1::ColorF(af.r, af.g, af.b, iconPeakAlpha * 0.45f)};
    glowStops[2] = D2D1_GRADIENT_STOP{0.70f, D2D1::ColorF(af.r, af.g, af.b, iconPeakAlpha * 0.10f)};
    glowStops[3] = D2D1_GRADIENT_STOP{1.00f, D2D1::ColorF(af.r, af.g, af.b, 0.0f)};

    if (SUCCEEDED(
            dc->CreateGradientStopCollection(glowStops.data(), static_cast<UINT32>(glowStops.size()), D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &glowStopsCol))) {
      float glowCenterX = iconX + iconSize / 2.0f;
      float glowCenterY = iconY + iconSize / 2.0f;
      float glowRadius = iconSize * 1.5f;

      if (SUCCEEDED(dc->CreateRadialGradientBrush(
              D2D1::RadialGradientBrushProperties(
                  D2D1::Point2F(glowCenterX, glowCenterY), D2D1::Point2F(0, 0),
                  glowRadius, glowRadius),
              glowStopsCol.Get(), &glowBrush))) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(glowCenterX, glowCenterY),
                                      glowRadius, glowRadius),
                        glowBrush.Get());
      }
    }
  }

  // 5. Draw App Icon (Rendered via high-fidelity native D2D vectors)
  QuickView::UI::GeekIconRenderer::DrawLogo(dc, iconRect);

  // 6. Draw Title "QuickView"
  const wchar_t *title = L"QuickView Lite";
  float titleY = iconY + iconSize + 15.0f * m_uiScale;
  float titleH = 32.0f * m_uiScale;
  D2D1_RECT_F titleRect =
      D2D1::RectF(0, titleY, (float)m_width, titleY + titleH);

  if (m_welcomeTitleFormat) {
    D2D1_COLOR_F textColor = IsLightThemeActive()
                                 ? D2D1::ColorF(0.1f, 0.1f, 0.1f, 0.95f)
                                 : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f);
    ComPtr<ID2D1SolidColorBrush> textBrush;
    dc->CreateSolidColorBrush(textColor, &textBrush);
    dc->DrawText(title, 9, m_welcomeTitleFormat.Get(), titleRect,
                 textBrush.Get());
  }

  // 7. Draw Subtitle (Localized with zero-overhead fallback)
  const wchar_t *subtitle = GetWelcomeSubtitle();
  float subtitleY = titleY + titleH + 10.0f * m_uiScale;
  float subtitleH = 20.0f * m_uiScale;
  D2D1_RECT_F subtitleRect =
      D2D1::RectF(0, subtitleY, (float)m_width, subtitleY + subtitleH);

  if (m_welcomeSubtitleFormat) {
    D2D1_COLOR_F textColor = IsLightThemeActive()
                                 ? D2D1::ColorF(0.4f, 0.4f, 0.4f, 0.8f)
                                 : D2D1::ColorF(0.7f, 0.7f, 0.7f, 0.8f);
    ComPtr<ID2D1SolidColorBrush> textBrush;
    dc->CreateSolidColorBrush(textColor, &textBrush);
    dc->DrawText(subtitle, (UINT32)wcslen(subtitle),
                 m_welcomeSubtitleFormat.Get(), subtitleRect, textBrush.Get());
  }

  // 8. Draw "Open File" and "Open Folder" Buttons (Compacted distance of 25px)
  float btnW = 150.0f * m_uiScale;
  float btnH = 36.0f * m_uiScale;
  float gap = 20.0f * m_uiScale;

  float btnY = subtitleY + subtitleH + 25.0f * m_uiScale;
  float btn1X = centerX - btnW - gap / 2.0f;
  float btn2X = centerX + gap / 2.0f;

  m_welcomeOpenFileRect = D2D1::RectF(btn1X, btnY, btn1X + btnW, btnY + btnH);
  m_welcomeOpenFolderRect = D2D1::RectF(btn2X, btnY, btn2X + btnW, btnY + btnH);

  // Extract clean localized text without keyboard shortcuts and ellipsis
  std::array<wchar_t, 64> cleanOpenText = {};
  if (AppStrings::g.Context_Open) {
    GetCleanButtonText(AppStrings::g.Context_Open, cleanOpenText.data(), cleanOpenText.size());
  } else {
    wcscpy_s(cleanOpenText.data(), cleanOpenText.size(), L"Open");
  }

  const wchar_t *openFolderText = AppStrings::g.Context_OpenFolder
                                      ? AppStrings::g.Context_OpenFolder
                                      : L"Open Folder";

  DrawWelcomeButton(dc, m_welcomeOpenFileRect, cleanOpenText.data(), Icons::OpenVector,
                    m_hoverWelcomeBtn == 1);
  DrawWelcomeButton(dc, m_welcomeOpenFolderRect, openFolderText,
                    Icons::FolderVector, m_hoverWelcomeBtn == 2);
}

void UIRenderer::DrawWelcomeButton(ID2D1DeviceContext *dc, const D2D1_RECT_F &r,
                                   const wchar_t *text,
                                   const GeekIcons::VectorIcon &icon,
                                   int hoverState) {
  // Create Linear Gradient Brush for button background (0-overhead premium
  // touch)
  ComPtr<ID2D1LinearGradientBrush> btnBgBrush;
  ComPtr<ID2D1GradientStopCollection> btnBgStopsCol;
  std::array<D2D1_GRADIENT_STOP, 2> bgStops;
  const float s = m_uiScale;

  const auto& tp = QuickView::UI::Theme::GetThemePalette();
  const D2D1_COLOR_F af = tp.accentFill;

  if (hoverState != 0) {
    if (tp.isLight) {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(af.r, af.g, af.b, 0.24f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(af.r, af.g, af.b, 0.34f)};
    } else {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(af.r, af.g, af.b, 0.38f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(af.r, af.g, af.b, 0.48f)};
    }
  } else {
    if (tp.isLight) {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.03f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.07f)};
    } else {
      bgStops[0] = D2D1_GRADIENT_STOP{0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)};
      bgStops[1] = D2D1_GRADIENT_STOP{1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f)};
    }
  }

  if (SUCCEEDED(dc->CreateGradientStopCollection(bgStops.data(), static_cast<UINT32>(bgStops.size()), &btnBgStopsCol))) {
    dc->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.left, r.top),
                                            D2D1::Point2F(r.right, r.bottom)),
        btnBgStopsCol.Get(), &btnBgBrush);
  }

  const float pillRadius = (r.bottom - r.top) * 0.5f;

  if (btnBgBrush) {
    dc->FillRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius),
                             btnBgBrush.Get());
  } else {
    ComPtr<ID2D1SolidColorBrush> fallbackBrush;
    D2D1_COLOR_F fallbackColor = tp.isLight
                                     ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f)
                                     : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
    if (hoverState != 0)
      fallbackColor = tp.isLight
                          ? D2D1::ColorF(af.r, af.g, af.b, 0.20f)
                          : D2D1::ColorF(af.r, af.g, af.b, 0.35f);
    dc->CreateSolidColorBrush(fallbackColor, &fallbackBrush);
    dc->FillRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius),
                             fallbackBrush.Get());
  }

  // Button border
  D2D1_COLOR_F btnBorderColor = tp.isLight
                                    ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.1f)
                                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f);
  if (hoverState != 0) {
    btnBorderColor = D2D1::ColorF(af.r, af.g, af.b, 0.65f);
  }
  ComPtr<ID2D1SolidColorBrush> borderBrush;
  dc->CreateSolidColorBrush(btnBorderColor, &borderBrush);
  dc->DrawRoundedRectangle(D2D1::RoundedRect(r, pillRadius, pillRadius),
                           borderBrush.Get(), 1.0f);

  // Interactive Micro-displacement (0-overhead elastic touch)
  float hoverOffset = (hoverState != 0) ? (1.0f * s) : 0.0f;

  D2D1_COLOR_F contentColor = tp.isLight
                                  ? D2D1::ColorF(0.15f, 0.15f, 0.15f, 0.9f)
                                  : D2D1::ColorF(0.9f, 0.9f, 0.9f, 0.95f);
  if (hoverState != 0) {
    contentColor = tp.accentText;
  }
  ComPtr<ID2D1SolidColorBrush> contentBrush;
  dc->CreateSolidColorBrush(contentColor, &contentBrush);

  if (m_welcomeBtnFormat) {
    // Calculate absolute horizontal centering (0-overhead balance)
    float textW = 0.0f;
    float textH = 14.0f * s;
    UINT32 textLen = (UINT32)wcslen(text);
    ComPtr<IDWriteTextLayout> textLayout;
    float btnW = r.right - r.left;
    float btnH = r.bottom - r.top;
    HRESULT hrLayout = m_dwriteFactory->CreateTextLayout(
        text, textLen, m_welcomeBtnFormat.Get(), btnW, btnH, &textLayout);
    if (SUCCEEDED(hrLayout) && textLayout) {
      DWRITE_TEXT_METRICS metrics = {};
      if (SUCCEEDED(textLayout->GetMetrics(&metrics))) {
        textW = metrics.widthIncludingTrailingWhitespace;
        textH = metrics.height;
      }
    } else {
      textW = (float)textLen * 12.0f * s;
    }

    float subIconSize = 14.0f * s;
    float gapW = 8.0f * s;
    float contentW = subIconSize + gapW + textW;

    // Layout offsets
    float startX = r.left + (btnW - contentW) / 2.0f;
    float subIconX = startX + hoverOffset;
    float subIconY = r.top + (btnH - subIconSize) / 2.0f + hoverOffset;

    // Draw Icon
    QuickView::UI::GeekIconRenderer::DrawVectorIcon(
        dc, icon,
        D2D1::RectF(subIconX, subIconY, subIconX + subIconSize,
                    subIconY + subIconSize),
        contentBrush.Get());

    // Draw Text Layout
    float textX = startX + subIconSize + gapW + hoverOffset;
    float textY = r.top + (btnH - textH) / 2.0f + hoverOffset;

    if (textLayout) {
      dc->DrawTextLayout(D2D1::Point2F(textX, textY), textLayout.Get(),
                         contentBrush.Get());
    } else {
      D2D1_RECT_F textRect = D2D1::RectF(textX, r.top + hoverOffset, r.right,
                                         r.bottom + hoverOffset);
      dc->DrawText(text, textLen, m_welcomeBtnFormat.Get(), textRect,
                   contentBrush.Get());
    }
  }
}

