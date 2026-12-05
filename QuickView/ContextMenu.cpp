#include "pch.h"
#include "ContextMenu.h"
#include "GeekContextMenu.h"
#include "AppStrings.h"
#include "EditState.h"

extern AppConfig g_config;

using namespace QuickView::UI::Menu;
using MI = GeekMenuItem;

void ShowContextMenu(HWND hwnd, POINT pt, bool hasImage, bool isFullscreen) {
    LinearWideStringPool menuStrings;
    menuStrings.Reserve(256);
    auto hk = [&](HotkeyAction action) -> const wchar_t* {
        const std::wstring s = GetHotkeyLabel(action);
        return s.empty() ? nullptr : menuStrings.Store(s);
    };

    const auto& S = AppStrings::g;
    const ScalingMode scaling = g_config.Scaling;

    std::vector<MI> items;
    items.push_back(MI::Normal(IDM_OPEN_FILE, L"Open...", GeekIcons::Open, hk(HotkeyAction::OpenFile)));
    items.push_back(MI::Normal(IDM_OPEN_WITH, S.Context_OpenWith, GeekIcons::OpenWith).Enabled(hasImage));
    items.push_back(MI::Normal(IDM_SHOW_IN_EXPLORER, S.Context_ShowInExplorer, GeekIcons::Explorer).Enabled(hasImage));
    items.push_back(MI::Normal(IDM_COPY_PATH, S.Context_CopyPath, GeekIcons::Link, hk(HotkeyAction::CopyPath)).Enabled(hasImage));
    items.push_back(MI::Normal(IDM_COPY_IMAGE, S.Context_CopyPixels, GeekIcons::Image, hk(HotkeyAction::CopyPixels)).Enabled(hasImage));
    items.push_back(MI::Normal(IDM_PROPERTIES, S.Context_Properties, GeekIcons::Info, hk(HotkeyAction::Properties)).Enabled(hasImage));
    items.push_back(MI::Sep());
    items.push_back(MI::Normal(IDM_RENAME, L"Rename", GeekIcons::Rename, hk(HotkeyAction::Rename)).Enabled(hasImage));
    items.push_back(MI::Normal(IDM_DELETE, S.Context_Delete, GeekIcons::Delete, hk(HotkeyAction::DeleteFile), true).Enabled(hasImage));
    items.push_back(MI::Sep());
    items.push_back(MI::Sub(S.Context_Scaling, GeekIcons::Visuals, {
        MI::Check(IDM_SCALE_AUTO, S.Context_ScalingAuto, scaling == ScalingMode::Auto, nullptr, L"1"),
        MI::Check(IDM_SCALE_LINEAR, S.Context_ScalingLinear, scaling == ScalingMode::Linear, nullptr, L"2"),
        MI::Check(IDM_SCALE_NEAREST, S.Context_ScalingNearest, scaling == ScalingMode::Nearest, nullptr, L"3"),
        MI::Check(IDM_SCALE_CUBIC, S.Context_ScalingCubic, scaling == ScalingMode::HighQualityCubic, nullptr, L"4"),
    }));
    items.push_back(MI::Check(IDM_FULLSCREEN, S.Context_Fullscreen, isFullscreen, nullptr, hk(HotkeyAction::ToggleFullscreen)));
    items.push_back(MI::Sep());

    items.push_back(MI::Normal(IDM_SETTINGS, L"Settings...", GeekIcons::Settings));
    items.push_back(MI::Normal(IDM_EXIT, S.Context_Exit, GeekIcons::Exit, hk(HotkeyAction::Exit)));

    GeekContextMenu::ShowMenu(hwnd, pt.x, pt.y, {}, std::move(items), false, std::move(menuStrings));
}
