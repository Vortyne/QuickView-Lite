#pragma once
#include <string_view>
#include <array>
#include <span>
#include <string>
#include <cstdint>

namespace QuickView {

// ============================================================================
// Extension lists: the single source of truth
// ============================================================================
// Each extension appears in exactly one segment. The public lists are put
// together at compile time, so they cannot drift apart. Every helper is
// constexpr and allocation-free.

namespace detail {

template <std::size_t... Ns>
consteval auto Concat(const std::array<std::wstring_view, Ns>&... lists) {
    std::array<std::wstring_view, (Ns + ...)> result{};
    std::size_t i = 0;
    (([&] { for (const auto& e : lists) result[i++] = e; }()), ...);
    return result;
}

// Core formats: JPEG, PNG/APNG, BMP, GIF, WebP
inline constexpr std::array<std::wstring_view, 10> STANDARD_EXTENSIONS = {
    L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".apng", L".bmp", L".dib", L".gif", L".webp"
};

// Extra formats: AVIF and JPEG XL (native decoders), TIFF/ICO/HEIC (WIC)
inline constexpr std::array<std::wstring_view, 10> EXTRA_EXTENSIONS = {
    L".avif", L".avifs", L".jxl", L".tif", L".tiff", L".ico", L".cur", L".heic", L".heif", L".hif"
};

// Silent video loops, audio ignored: WebM (libwebm + libvpx/dav1d) and
// MP4 (Media Foundation). Folder lists include them only when turned on.
inline constexpr std::array<std::wstring_view, 1> WEBM_EXTENSIONS = { L".webm" };
inline constexpr std::array<std::wstring_view, 1> MP4_EXTENSIONS = { L".mp4" };
inline constexpr auto VIDEO_EXTENSIONS = Concat(WEBM_EXTENSIONS, MP4_EXTENSIONS);

} // namespace detail

// Everything QuickView Lite can open
inline constexpr auto SUPPORTED_EXTENSIONS = detail::Concat(
    detail::STANDARD_EXTENSIONS, detail::EXTRA_EXTENSIONS, detail::VIDEO_EXTENSIONS);

// Registered with Windows. Video types (.webm/.mp4) only join the "Open with" list:
// "Set as default viewer" never makes QuickView Lite their default app.
inline constexpr auto ALL_ASSOCIABLE_EXTENSIONS = detail::Concat(
    detail::STANDARD_EXTENSIONS, detail::EXTRA_EXTENSIONS, detail::VIDEO_EXTENSIONS);

// Which video types folder lists (navigation) include; set from the settings.
struct BrowseOptions {
    bool webm = false;
    bool mp4 = false;
};
inline BrowseOptions g_browseOptions;

enum class AssocExtCategory : uint8_t {
    Standard = 0,
    Extra,
    Video,
    Count
};

// ============================================================================
// Classification helpers (constexpr, allocation-free, case-insensitive)
// ============================================================================

constexpr wchar_t ToLowerAscii(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

// Case-insensitive compare; both sides are expected to include the dot.
constexpr bool ExtEqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) return false;
    }
    return true;
}

// Extension of a path ("dir\a.PNG" -> ".PNG"), empty if none.
// A dot inside a directory name does not count.
constexpr std::wstring_view ExtensionOf(std::wstring_view path) {
    const std::size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return {};
    const std::size_t sep = path.find_last_of(L"\\/");
    if (sep != std::wstring_view::npos && sep > dot) return {};
    return path.substr(dot);
}

constexpr bool IsSupportedExtension(std::wstring_view ext) {
    for (const auto& s : SUPPORTED_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, s)) return true;
    }
    return false;
}

// Folder playlist: every supported file
constexpr bool IsPlaylistImageExtension(std::wstring_view ext) {
    return IsSupportedExtension(ext);
}

constexpr bool IsAssociableExtension(std::wstring_view ext) {
    for (const auto& s : ALL_ASSOCIABLE_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, s)) return true;
    }
    return false;
}

// Folder lists: supported, minus the video types that are turned off.
inline bool IsBrowsableExtension(std::wstring_view ext) {
    if (!IsSupportedExtension(ext)) return false;
    for (const auto& v : detail::WEBM_EXTENSIONS) if (ExtEqualsIgnoreCase(ext, v)) return g_browseOptions.webm;
    for (const auto& v : detail::MP4_EXTENSIONS) if (ExtEqualsIgnoreCase(ext, v)) return g_browseOptions.mp4;
    return true;
}

constexpr bool IsVideoExtension(std::wstring_view ext) {
    for (const auto& v : detail::VIDEO_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, v)) return true;
    }
    return false;
}

constexpr bool IsVideoPath(std::wstring_view path) {
    return IsVideoExtension(ExtensionOf(path));
}

constexpr AssocExtCategory GetCategoryOfExtension(std::wstring_view ext) {
    for (const auto& s : detail::STANDARD_EXTENSIONS) if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::Standard;
    for (const auto& s : detail::EXTRA_EXTENSIONS)    if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::Extra;
    for (const auto& s : detail::VIDEO_EXTENSIONS)    if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::Video;
    return AssocExtCategory::Count;
}

// Compile-time regression tests (zero runtime cost)
static_assert(SUPPORTED_EXTENSIONS.size() == 22);
static_assert(ALL_ASSOCIABLE_EXTENSIONS.size() == 22);
static_assert(IsVideoPath(L"C:\\clips\\loop.mp4"));
static_assert(IsPlaylistImageExtension(L".JPG"));
static_assert(IsPlaylistImageExtension(L".webm"));
static_assert(!IsPlaylistImageExtension(L".cr3"));
static_assert(!IsSupportedExtension(L".pdf"));
static_assert(IsVideoPath(L"C:\\clips\\loop.WEBM"));
static_assert(ExtensionOf(L"C:\\dir.png\\readme") == L"");
static_assert(GetCategoryOfExtension(L".JXL") == AssocExtCategory::Extra);

namespace detail {
inline void AppendCommaSeparatedExts(std::wstring& out, std::span<const std::wstring_view> exts) {
    for (const auto& e : exts) {
        if (!out.empty()) out.push_back(L',');
        out.append(e);
    }
}
} // namespace detail

// Default association set: every supported format
inline std::wstring GetRecommendedAssocExtensionsString() {
    std::wstring result;
    result.reserve(160);
    detail::AppendCommaSeparatedExts(result, SUPPORTED_EXTENSIONS);
    return result;
}

}
