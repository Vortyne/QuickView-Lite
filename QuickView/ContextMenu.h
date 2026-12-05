#pragma once
// ============================================================
// ContextMenu.h - Right-click Context Menu
// ============================================================

#include <windows.h>

// Command IDs (WM_COMMAND wParam)
enum ContextMenuCommand : UINT {
    IDM_OPEN_WITH = 1001,
    IDM_SHOW_IN_EXPLORER,
    IDM_COPY_PATH,
    IDM_PROPERTIES,
    IDM_COPY_IMAGE,
    IDM_DELETE,
    IDM_SCALE_AUTO,
    IDM_SCALE_LINEAR,
    IDM_SCALE_NEAREST,
    IDM_SCALE_CUBIC,
    IDM_FULLSCREEN,
    IDM_SET_DEFAULT_VIEWER,
    IDM_EXIT,
    IDM_SETTINGS,      // opens the Settings window
    IDM_SET_EDIT_INI,  // Settings window: open the INI in Notepad
    IDM_RENAME,        // opens the in-app rename box
    IDM_OPEN_FILE,     // Open file dialog
};

/// Show the context menu at a screen position.
void ShowContextMenu(HWND hwnd, POINT pt, bool hasImage, bool isFullscreen);
