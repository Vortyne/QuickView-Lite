#include "pch.h"
#include "AppStrings.h"

namespace AppStrings {

static constexpr char kBlob[] =
    /* CurrentLocale */ "en-us\0"
    /* OSD_FolderEmpty */ "No images in this folder\0"
    /* Context_Open */ "Open...\0"
    /* Context_OpenWith */ "Open with...\0"
    /* Context_ShowInExplorer */ "Show in Explorer\0"
    /* Context_OpenFolder */ "Open Folder\0"
    /* Context_CopyPixels */ "Copy Image\0"
    /* Context_CopyPath */ "Copy Path\0"
    /* Context_Fullscreen */ "Fullscreen\0"
    /* Context_Delete */ "Delete\0"
    /* Context_Exit */ "Exit\0"
    /* OSD_PixelsCopied */ "Image copied to clipboard\0"
    /* OSD_Zoom100 */ "Zoom: 100%\0"
    /* OSD_ZoomFit */ "Zoom: Fit Screen\0"
    /* OSD_ZoomFitWindow */ "Zoom: Fit Window\0"
    /* OSD_MovedToRecycleBin */ "Moved to Recycle Bin\0"
    /* OSD_ZoomPrefix */ "Zoom: \0"
    /* OSD_AnimPlaying */ "Playing\0"
    /* OSD_AnimPaused */ "Paused\0"
    /* Dialog_Format_OnlyExt */ "%ls only\0"
    /* Context_Properties */ "Properties\0"
    /* Context_Scaling */ "Scaling\0"
    /* Context_ScalingAuto */ "Auto\0"
    /* Context_ScalingLinear */ "Smooth (linear)\0"
    /* Context_ScalingNearest */ "Pixel art (nearest neighbour)\0"
    /* Context_ScalingCubic */ "High quality (cubic)\0"
    /* Context_SetDefaultViewer */ "Set as default viewer\0"
    /* OSD_PathCopied */ "Path copied\0";

void Init() {
    static wchar_t s_arena[sizeof(kBlob)];
    const int written = MultiByteToWideChar(CP_UTF8, 0, kBlob, static_cast<int>(sizeof(kBlob) - 1),
                                            s_arena, static_cast<int>(sizeof(kBlob)));
    if (written <= 0) return;
    constexpr size_t kFieldCount = sizeof(Strings) / sizeof(const wchar_t*);
    static_assert(sizeof(Strings) == kFieldCount * sizeof(const wchar_t*));
    const wchar_t** dst = reinterpret_cast<const wchar_t**>(&g);
    const wchar_t* p = s_arena;
    const wchar_t* const end = s_arena + written;
    for (size_t i = 0; i < kFieldCount && p < end; ++i) {
        dst[i] = p;
        p += wcslen(p) + 1;
    }
}

}
