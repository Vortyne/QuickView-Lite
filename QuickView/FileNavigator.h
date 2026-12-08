#pragma once
#include "pch.h"
#include <string>
#include <string_view>
#include <vector>
#include <utility>
#include <unordered_map>
#include <optional>
#include <mutex>
#include <atomic>
#include <thread>
#include <algorithm>
#include <cwctype>
#include <functional>
#include <Shlwapi.h>   // for StrCmpLogicalW
#include "SupportedExtensions.h" // Unified supported extensions
#include "StringUtils.h"

#pragma comment(lib, "Shlwapi.lib")

// [Directory Watcher] Custom window message posted when background scan completes
constexpr UINT WM_NAVIGATOR_DIR_CHANGED = WM_APP + 50;
constexpr WPARAM NAVIGATOR_EXPLORER_REFRESH = 1; // wParam: only the Explorer item count changed

// [ImageID Architecture] Stable content-based unique identifier
using ImageID = size_t;  // 64-bit path hash

// Helper: Compute normalized path hash (case-insensitive for Windows)
inline ImageID ComputePathHash(const std::wstring& path) {
    std::wstring normalized = path;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), ::towlower);
    return std::hash<std::wstring>{}(normalized);
}

struct ExplorerFolderView;

class FileNavigator {
public:
    // Background scan result (produced by watcher thread, consumed by main thread)
    struct DirectoryScanResult {
        std::vector<std::wstring> files;
        std::vector<uintmax_t> sizes;
        std::vector<ImageID> ids;
    };

    // Background Explorer cursor bind result (produced by watcher thread, consumed on UI thread)
    struct ExplorerBindResult {
        bool bound = false;
        int index = -1;
        int count = 0;
        std::wstring openedPath;
        bool hasSort = false;
        GUID sortFmtid{};
        DWORD sortPid = 0;
        int sortDir = 0;
        std::vector<std::pair<int, std::wstring>> prefetchedPaths;
    };

    FileNavigator() = default;
    ~FileNavigator() { StopDirectoryWatcher(); }
    FileNavigator(const FileNavigator&) = delete;
    FileNavigator& operator=(const FileNavigator&) = delete;

    // deferFolderScan: seed the opened file and do not block on a folder
    // listing. Auto + a live Explorer window binds an index cursor (Next/Prev
    // are Item(i±1)). Otherwise a names-only scan runs on the watcher thread.
    // Callers that need a complete playlist before returning (sort change,
    // tests, folder gallery) leave this false.
    void Initialize(const std::wstring& currentPath, HWND hwnd = nullptr, bool deferFolderScan = false);

    // Ultra-fast single-file seed for cold boot.
    // Skips all Explorer COM bindings, directory watchers, and pairing threads
    // so the initial image can be presented on screen with zero blocking.
    // Call HydrateBootNavigator() after the first frame is displayed.
    void InitializeForBoot(const std::wstring& currentPath, HWND hwnd = nullptr);
    void HydrateBootNavigator();

    // If `path` is already in the current playlist, retarget the index and return true.
    // Used to open another file in the same folder without re-listing.
    bool TrySelectExisting(const std::wstring& path);

    // Build the compact on-disk playlist (names-only directory pass).
    // No-op when the list is already materialized, unless
    // forceEvenIfExplorerBound is true.
    void EnsureMaterialized(bool forceEvenIfExplorerBound = false);
    bool UsingExplorerCursor() const { return m_explorerBound && !m_playlistReady; }
    // Re-read the live Explorer view (sort column + current-file index).
    // Auto mode calls this before Next/Prev and when the window is activated.
    void SyncWithExplorer();

    // Always loops: past the last file wraps to the first (HitEnd() reports it).
    std::wstring Next();
    std::wstring Previous();
    std::wstring First();
    std::wstring Last();
    
    inline bool HitEnd() const { return m_hitEnd; }

    std::wstring PeekNext() const;
    std::wstring PeekPrevious() const;
    void Refresh();
    // The current file was renamed on disk: swap the name in place, keeping its position.
    void RenameCurrent(const std::wstring& oldPath, const std::wstring& newPath);
    
    // Status info
    size_t Count() const;
    int Index() const;
    void SetIndex(int index);
    bool RemoveAt(int index);
    const std::wstring& GetWatchedDir() const { return m_watchedDir; }

    // Random access
    const std::wstring& GetFile(int index) const;
    // Pure in-memory lookup: returns cached/materialized path or empty string without COM/IO.
    const std::wstring& TryGetCachedFile(int index) const;
    std::wstring GetResolvedPath(const std::wstring& requestedPath) const;
    int FindIndex(const std::wstring& path) const;
    uintmax_t GetFileSize(int index) const;
    ImageID GetImageID(int index) const;

    inline const std::vector<std::wstring>& GetAllFiles() const { return m_files; }

    // [ImageID] Get hash ID for current image
    inline ImageID GetCurrentImageID() const {
        return GetImageID(Index());
    }
    
    // [ImageID] Compute hash from path (for external use)
    static ImageID PathToImageID(const std::wstring& path) {
        return ComputePathHash(path);
    }

    // [Directory Watcher] Apply pending scan result from background thread (main thread only)
    void ApplyPendingScanResult();
    // Refresh IFolderView::ItemCount after a directory change (Explorer cursor).
    void RefreshExplorerCount();

    // Shared sort comparator for Entry vectors (used by Initialize and PerformDirectoryScan).
    // sortOrder 0 (Auto) maps the live Explorer window's sort column; it does
    // not walk Explorer's item list.
    struct SortEntry {
        std::wstring p;
        uintmax_t s = 0;
        uint64_t m = 0; // Win32 FILETIME last-write 100ns ticks
        std::wstring t; // type (extension)
    };

    static void SortEntries(std::vector<SortEntry>& entries, int sortOrder, bool sortDesc, const std::wstring& dirPath = L"");
    // Map the live Explorer window's sort column onto QuickView's SortOrder.
    // Does not enumerate folder items (O(open Explorer windows), not O(files)).
    static bool ResolveExplorerSortColumn(const std::wstring& targetDir, int& sortOrder, bool& sortDesc);

private:
    // [Directory Watcher] Background directory monitoring
    DirectoryScanResult PerformDirectoryScan();
    void WatcherThreadProc();
    void StartDirectoryWatcher(const std::wstring& dirPath);
    void StopDirectoryWatcher();
    void SeedOpenedFile(const std::wstring& path);
    bool CollectFolderEntries(const std::wstring& dir, std::vector<SortEntry>& entries) const;
    bool ScanCancelled() const;
    bool TryBindExplorer(const std::wstring& dir, const std::wstring& openedPath);
    void ApplyExplorerBindResult(ExplorerBindResult&& res);
    bool SyncExplorerCursor(bool allowDematerialize);
    bool SyncExplorerCursorWithView(const ExplorerFolderView& view, bool allowDematerialize);
    void ClearExplorerCursor();
    std::wstring CurrentVisiblePath() const;
    void AdoptCurrentFile(const std::wstring& path);
    int FindExplorerNeighbor(int dir) const;
    int FindExplorerNeighborWithView(const ExplorerFolderView& view, int dir) const;
    void PrefetchExplorerWindowAround(const ExplorerFolderView& view, int centerIndex) const;
    bool IsExplorerVisibleImage(const std::wstring& path) const;
    std::wstring ExplorerStep(int dir);
    bool TryExplorerStep(int dir, std::wstring& outPath);
    std::wstring ExplorerStepWithView(const ExplorerFolderView& view, int dir);
    const std::wstring& CacheExplorerPath(int index, std::wstring path) const;

    // Data Members
    std::vector<std::wstring> m_files;
    std::vector<uintmax_t> m_sizes;
    std::vector<ImageID> m_ids;  // [ImageID] Precomputed path hashes
    int m_currentIndex = -1;
    bool m_hitEnd = false;

    // [Directory Watcher] Background monitoring state
    HWND m_hwnd = nullptr;
    std::wstring m_watchedDir;
    std::atomic<bool> m_playlistReady{ false };
    std::atomic<bool> m_needInitialScan{ false };
    bool m_explorerBound = false;
    int m_explorerIndex = -1;
    mutable int m_explorerCount = 0;
    mutable std::unordered_map<int, std::wstring> m_explorerPathCache;
    mutable GUID m_explorerSortFmtid{};
    mutable DWORD m_explorerSortPid = 0;
    mutable int m_explorerSortDir = 0;
    mutable bool m_hasExplorerSort = false;
    mutable bool m_inExplorerComCall = false;
    HANDLE m_hCancelEvent = nullptr;
    std::thread m_watcherThread;
    std::mutex m_scanResultMutex;
    std::optional<DirectoryScanResult> m_pendingScanResult;
    std::atomic<bool> m_needExplorerBind{ false };
    std::wstring m_initialBindPath;
    // The file that was opened stays in the folder list even when its type
    // (webm/mp4) is turned off for browsing. Read by the watcher thread.
    mutable std::mutex m_keepPathMutex;
    std::wstring m_keepPath;
    std::optional<ExplorerBindResult> m_pendingExplorerBind;
    bool m_bootDeferredHydration = false;
};
