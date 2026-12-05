#pragma once
#include <cstdint>
#include <string>

/// <summary>
/// UI strings (English). Field order must match the blob in AppStrings.cpp.
/// </summary>
namespace AppStrings {
    void Init();

    struct Strings {
        const wchar_t* CurrentLocale = nullptr;
        const wchar_t* OSD_FolderEmpty = nullptr;
        const wchar_t* Context_Open = nullptr;
        const wchar_t* Context_OpenWith = nullptr;
        const wchar_t* Context_ShowInExplorer = nullptr;
        const wchar_t* Context_OpenFolder = nullptr;
        const wchar_t* Context_CopyPixels = nullptr;
        const wchar_t* Context_CopyPath = nullptr;
        const wchar_t* Context_Fullscreen = nullptr;
        const wchar_t* Context_Delete = nullptr;
        const wchar_t* Context_Exit = nullptr;
        const wchar_t* OSD_PixelsCopied = nullptr;
        const wchar_t* OSD_Zoom100 = nullptr;
        const wchar_t* OSD_ZoomFit = nullptr;
        const wchar_t* OSD_ZoomFitWindow = nullptr;
        const wchar_t* OSD_MovedToRecycleBin = nullptr;
        const wchar_t* OSD_ZoomPrefix = nullptr;
        const wchar_t* OSD_AnimPlaying = nullptr;
        const wchar_t* OSD_AnimPaused = nullptr;
        const wchar_t* Dialog_Format_OnlyExt = nullptr;
        const wchar_t* Context_Properties = nullptr;
        const wchar_t* Context_Scaling = nullptr;
        const wchar_t* Context_ScalingAuto = nullptr;
        const wchar_t* Context_ScalingLinear = nullptr;
        const wchar_t* Context_ScalingNearest = nullptr;
        const wchar_t* Context_ScalingCubic = nullptr;
        const wchar_t* Context_SetDefaultViewer = nullptr;
        const wchar_t* OSD_PathCopied = nullptr;
    };

    inline Strings g{};
}
