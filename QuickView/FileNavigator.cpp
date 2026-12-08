#include "pch.h"
#include "FileNavigator.h"
#include <shlobj.h>
#include <exdisp.h>
#include <shobjidl.h>
#include <propkey.h>
#include <wrl/client.h>


// [Directory Watcher] Custom window message posted when background scan completes
// defined in header: constexpr UINT WM_NAVIGATOR_DIR_CHANGED = WM_APP + 50;

static bool PathsEqualCi(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

static std::wstring CanonicalFolderPath(const std::wstring& dir) {
    if (dir.empty()) return {};
    std::wstring s;
    wchar_t stackBuf[MAX_PATH];
    const DWORD len = GetFullPathNameW(dir.c_str(), MAX_PATH, stackBuf, nullptr);
    if (len > 0 && len < MAX_PATH) {
        s.assign(stackBuf, len);
    } else if (len >= MAX_PATH) {
        s.resize(len);
        const DWORD len2 = GetFullPathNameW(dir.c_str(), len, s.data(), nullptr);
        s.resize(len2 < len ? len2 : 0);
    } else {
        s = dir;
        std::replace(s.begin(), s.end(), L'/', L'\\');
    }
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    std::transform(s.begin(), s.end(), s.begin(), ::towlower);
    return s;
}

static std::wstring ShellItemFilePath(IShellItem* item) {
    if (!item) return {};
    PWSTR psz = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) || !psz) return {};
    std::wstring path = psz;
    CoTaskMemFree(psz);
    return path;
}

static std::wstring PidlsToPath(PCIDLIST_ABSOLUTE folderPidl, PCUITEMID_CHILD itemPidl) {
    if (!folderPidl || !itemPidl) return {};
    PIDLIST_ABSOLUTE full = ILCombine(folderPidl, itemPidl);
    if (!full) return {};
    Microsoft::WRL::ComPtr<IShellItem> item;
    std::wstring path;
    if (SUCCEEDED(SHCreateItemFromIDList(full, IID_PPV_ARGS(&item))) && item) {
        path = ShellItemFilePath(item.Get());
    }
    ILFree(full);
    return path;
}

struct ScopedExplorerComGuard {
    bool& flag;
    bool acquired = false;
    explicit ScopedExplorerComGuard(bool& f) : flag(f) {
        if (!flag) {
            flag = true;
            acquired = true;
        }
    }
    ~ScopedExplorerComGuard() {
        if (acquired) flag = false;
    }
    ScopedExplorerComGuard(const ScopedExplorerComGuard&) = delete;
    ScopedExplorerComGuard& operator=(const ScopedExplorerComGuard&) = delete;
};

// Live IFolderView for one Explorer window showing `dir`. UI-thread / STA only.
// One Item() call is cheap; never walk the whole view.
struct ExplorerFolderView {
    Microsoft::WRL::ComPtr<IFolderView> view;
    Microsoft::WRL::ComPtr<IShellFolder> shellFolder;
    PIDLIST_ABSOLUTE folderPidl = nullptr;
    int itemCount = 0;

    ExplorerFolderView() = default;
    ~ExplorerFolderView() {
        if (folderPidl) CoTaskMemFree(folderPidl);
    }
    ExplorerFolderView(const ExplorerFolderView&) = delete;
    ExplorerFolderView& operator=(const ExplorerFolderView&) = delete;

    bool Open(const std::wstring& dir) {
        if (dir.empty()) return false;
        const std::wstring target = CanonicalFolderPath(dir);

        Microsoft::WRL::ComPtr<IShellWindows> pShellWindows;
        if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                    IID_IShellWindows, (void**)&pShellWindows)) || !pShellWindows) {
            return false;
        }

        long windows = 0;
        pShellWindows->get_Count(&windows);
        for (long i = 0; i < windows; ++i) {
            VARIANT vIndex;
            vIndex.vt = VT_I4;
            vIndex.lVal = i;

            Microsoft::WRL::ComPtr<IDispatch> pDisp;
            if (FAILED(pShellWindows->Item(vIndex, &pDisp)) || !pDisp) continue;

            Microsoft::WRL::ComPtr<IWebBrowser2> pWebBrowser;
            if (FAILED(pDisp.As(&pWebBrowser)) || !pWebBrowser) continue;

            Microsoft::WRL::ComPtr<IServiceProvider> pServiceProvider;
            if (FAILED(pWebBrowser.As(&pServiceProvider)) || !pServiceProvider) continue;

            Microsoft::WRL::ComPtr<IShellBrowser> pShellBrowser;
            if (FAILED(pServiceProvider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&pShellBrowser))) || !pShellBrowser) continue;

            Microsoft::WRL::ComPtr<IShellView> pShellView;
            if (FAILED(pShellBrowser->QueryActiveShellView(&pShellView)) || !pShellView) continue;

            Microsoft::WRL::ComPtr<IFolderView> pFolderView;
            if (FAILED(pShellView.As(&pFolderView)) || !pFolderView) continue;

            Microsoft::WRL::ComPtr<IPersistFolder2> pPersistFolder;
            if (FAILED(pFolderView->GetFolder(IID_PPV_ARGS(&pPersistFolder))) || !pPersistFolder) continue;

            PIDLIST_ABSOLUTE pidlFolder = nullptr;
            if (FAILED(pPersistFolder->GetCurFolder(&pidlFolder)) || !pidlFolder) continue;

            Microsoft::WRL::ComPtr<IShellItem> folderItem;
            std::wstring folderPath;
            if (SUCCEEDED(SHCreateItemFromIDList(pidlFolder, IID_PPV_ARGS(&folderItem))) && folderItem) {
                folderPath = ShellItemFilePath(folderItem.Get());
            }
            if (folderPath.empty()) {
                wchar_t buf[MAX_PATH] = {};
                if (SHGetPathFromIDListW(pidlFolder, buf)) folderPath = buf;
            }
            if (CanonicalFolderPath(folderPath) != target) {
                CoTaskMemFree(pidlFolder);
                continue;
            }

            view = pFolderView;
            folderPidl = pidlFolder;
            pFolderView->GetFolder(IID_PPV_ARGS(&shellFolder));
            pFolderView->ItemCount(SVGIO_ALLVIEW, &itemCount);
            return true;
        }
        return false;
    }

    int FocusedIndex() const {
        if (!view) return -1;
        int index = -1;
        if (FAILED(view->GetFocusedItem(&index))) return -1;
        return index;
    }

    int SelectionMarkedIndex() const {
        if (!view) return -1;
        int index = -1;
        if (FAILED(view->GetSelectionMarkedItem(&index))) return -1;
        return index;
    }

    bool GetSortColumnRaw(SORTCOLUMN& sc) const {
        if (!view) return false;
        Microsoft::WRL::ComPtr<IFolderView2> view2;
        if (FAILED(view.As(&view2)) || !view2) return false;
        return SUCCEEDED(view2->GetSortColumns(&sc, 1));
    }

    std::wstring PathAt(int index) const {
        if (!view || index < 0) return {};
        PITEMID_CHILD pidlItem = nullptr;
        if (FAILED(view->Item(index, &pidlItem)) || !pidlItem) return {};
        std::wstring path = PidlsToPath(folderPidl, pidlItem);
        CoTaskMemFree(pidlItem);
        return path;
    }

    bool GetSortColumn(int& sortOrder, bool& sortDesc) const {
        if (!view) return false;
        Microsoft::WRL::ComPtr<IFolderView2> view2;
        if (FAILED(view.As(&view2)) || !view2) return false;
        SORTCOLUMN sc{};
        if (FAILED(view2->GetSortColumns(&sc, 1))) return false;
        sortDesc = (sc.direction == SORT_DESCENDING);
        const PROPERTYKEY& k = sc.propkey;
        if (k == PKEY_DateModified || k == PKEY_DateCreated || k == PKEY_DateAccessed) {
            sortOrder = 2;
        } else if (k == PKEY_Size) {
            sortOrder = 4;
        } else if (k == PKEY_FileExtension || k == PKEY_ItemType) {
            sortOrder = 5;
        } else if (k == PKEY_Photo_DateTaken || k == PKEY_ItemDate) {
            sortOrder = 3;
        } else {
            sortOrder = 1;
        }
        return true;
    }
};

static bool PathIsSameShot(const std::wstring& a, const std::wstring& b) { return PathsEqualCi(a, b); }

static int LocatePathInView(const ExplorerFolderView& view, const std::wstring& path, bool allowWalk) {
    if (path.empty() || !view.view) return -1;
    auto matches = [&](int idx) {
        return idx >= 0 && PathIsSameShot(view.PathAt(idx), path);
    };
    const int mark = view.SelectionMarkedIndex();
    if (matches(mark)) return mark;
    const int focus = view.FocusedIndex();
    if (matches(focus)) return focus;
    if (!allowWalk) return -1;
    for (int i = 0; i < view.itemCount; ++i) {
        if (matches(i)) return i;
    }
    return -1;
}

// STA-thread-safe probe that extracts POD cursor state without mutating FileNavigator members
static bool ProbeExplorerView(const std::wstring& dir, const std::wstring& openedPath, const std::wstring& fallbackPath, FileNavigator::ExplorerBindResult& outRes) {
    outRes = {};
    if (dir.empty() || (openedPath.empty() && fallbackPath.empty())) return false;

    ExplorerFolderView view;
    if (!view.Open(dir) || view.itemCount <= 0) return false;

    int idx = LocatePathInView(view, openedPath, false);
    if (idx < 0 && !fallbackPath.empty() && fallbackPath != openedPath) {
        idx = LocatePathInView(view, fallbackPath, false);
    }
    if (idx < 0) return false;

    outRes.bound = true;
    outRes.index = idx;
    outRes.count = view.itemCount;
    outRes.openedPath = !openedPath.empty() ? openedPath : fallbackPath;
    SORTCOLUMN sc{};
    if (view.GetSortColumnRaw(sc)) {
        outRes.sortFmtid = sc.propkey.fmtid;
        outRes.sortPid = sc.propkey.pid;
        outRes.sortDir = (int)sc.direction;
        outRes.hasSort = true;
    }

    // Pre-fetch neighbor paths [idx - 2, idx + 2] on this STA thread to avoid UI-thread COM re-queries during prefetching
    const int minPrefetch = (std::max)(0, idx - 2);
    const int maxPrefetch = (std::min)(view.itemCount - 1, idx + 2);
    outRes.prefetchedPaths.reserve(static_cast<size_t>(maxPrefetch - minPrefetch + 1));
    for (int i = minPrefetch; i <= maxPrefetch; ++i) {
        if (i == idx) continue;
        std::wstring p = view.PathAt(i);
        if (!p.empty()) {
            outRes.prefetchedPaths.emplace_back(i, std::move(p));
        }
    }
    return true;
}

void FileNavigator::Initialize(const std::wstring& currentPath, HWND hwnd, bool deferFolderScan) {
    if (hwnd) m_hwnd = hwnd;

    const DWORD targetAttrs = GetFileAttributesW(currentPath.c_str());
    if (targetAttrs == INVALID_FILE_ATTRIBUTES) return;
    const bool isDirectory = (targetAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!isDirectory) {
        std::lock_guard<std::mutex> lock(m_keepPathMutex);
        m_keepPath = currentPath;
    }

    // A directory is scanned directly; a file scans its parent directory.
    const std::wstring dirStr = isDirectory ? currentPath : std::wstring(QuickView::ParentPathView(currentPath));
    if (dirStr.empty()) return;

    // Same folder, scan already running or finished: retarget without
    // tearing down the watcher (opening another file in a 40k folder).
    if (deferFolderScan && hwnd && !isDirectory
        && m_watcherThread.joinable()
        && !m_watchedDir.empty() && _wcsicmp(dirStr.c_str(), m_watchedDir.c_str()) == 0) {
        if (TrySelectExisting(currentPath)) return;
        if (!m_playlistReady) {
            SeedOpenedFile(currentPath);
            if (TryBindExplorer(dirStr, CurrentVisiblePath())) {
                m_needInitialScan = false;
            } else {
                ClearExplorerCursor();
                EnsureMaterialized();
            }
            return;
        }
    }

    StopDirectoryWatcher();
    m_bootDeferredHydration = false;

    m_files.clear();
    m_sizes.clear();
    m_ids.clear();
    m_currentIndex = -1;
    m_playlistReady = false;
    ClearExplorerCursor();

    if (deferFolderScan && hwnd && !isDirectory) {
        SeedOpenedFile(currentPath);
        // Never block the UI thread on cross-process Explorer COM RPC; the
        // watcher thread does the Explorer probe and the fallback scan.
        m_initialBindPath = CurrentVisiblePath();
        m_needExplorerBind = true;
        m_needInitialScan = false;
        StartDirectoryWatcher(dirStr);
        return;
    }

    std::vector<SortEntry> entries;
    if (!CollectFolderEntries(dirStr, entries)) return;
    SortEntries(entries, 0, false, dirStr);

    for (const auto& e : entries) {
        m_files.push_back(e.p);
        m_sizes.push_back(e.s);
        m_ids.push_back(ComputePathHash(e.p));
    }

    if (!isDirectory) {
        for (size_t i = 0; i < m_files.size(); ++i) {
            if (_wcsicmp(m_files[i].c_str(), currentPath.c_str()) == 0) {
                m_currentIndex = (int)i;
                break;
            }
        }
    }

    m_playlistReady = true;
    m_needInitialScan = false;
    if (m_hwnd) StartDirectoryWatcher(dirStr);
}

void FileNavigator::InitializeForBoot(const std::wstring& currentPath, HWND hwnd) {
    if (hwnd) m_hwnd = hwnd;

    const DWORD targetAttrs = GetFileAttributesW(currentPath.c_str());
    if (targetAttrs == INVALID_FILE_ATTRIBUTES || (targetAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return;

    const std::wstring dirStr(QuickView::ParentPathView(currentPath));
    if (dirStr.empty()) return;

    StopDirectoryWatcher();

    m_files.clear();
    m_sizes.clear();
    m_ids.clear();
    m_currentIndex = -1;
    m_playlistReady = false;
    ClearExplorerCursor();

    m_watchedDir = dirStr;

    // Fast zero-cost in-memory seed (skips all Explorer COM bindings and disk scans)
    SeedOpenedFile(currentPath);
    m_needInitialScan = true;
    m_bootDeferredHydration = true;
}

void FileNavigator::HydrateBootNavigator() {
    if (!m_bootDeferredHydration) return;
    m_bootDeferredHydration = false;

    if (m_watchedDir.empty()) return;

    // Explorer binding & fallback directory scan run on the background STA watcher thread
    m_initialBindPath = CurrentVisiblePath();
    m_needExplorerBind = true;
    m_needInitialScan = false;
    StartDirectoryWatcher(m_watchedDir);
}

// Step through the live Explorer view when one shows this folder. Returns
// true when Explorer handled the step (outPath may be empty at a dead end).
bool FileNavigator::TryExplorerStep(int dir, std::wstring& outPath) {
    if (m_watchedDir.empty()) return false;
    bool needMaterializeFallback = false;
    {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (!comGuard.acquired) {
            if (UsingExplorerCursor()) { outPath.clear(); return true; }
            return false;
        }
        ExplorerFolderView view;
        if (view.Open(m_watchedDir) && view.itemCount > 0) {
            SyncExplorerCursorWithView(view, true);
            if (UsingExplorerCursor()) {
                outPath = ExplorerStepWithView(view, dir);
                if (UsingExplorerCursor()) return true;
                needMaterializeFallback = true;
            }
        } else if (UsingExplorerCursor()) {
            ClearExplorerCursor();
            needMaterializeFallback = true;
        }
    }
    if (needMaterializeFallback) EnsureMaterialized();
    return false;
}

std::wstring FileNavigator::Next() {
    if (m_bootDeferredHydration) HydrateBootNavigator();
    if (!m_playlistReady && !UsingExplorerCursor() && !m_watchedDir.empty() && m_files.size() <= 1) {
        // User navigated before background Explorer bind / initial directory scan landed
        EnsureMaterialized();
    }
    std::wstring stepPath;
    if (TryExplorerStep(+1, stepPath)) return stepPath;

    if (m_files.empty()) return L"";
    m_hitEnd = (m_currentIndex + 1 >= (int)m_files.size());
    m_currentIndex = m_hitEnd ? 0 : m_currentIndex + 1;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::Previous() {
    if (m_bootDeferredHydration) HydrateBootNavigator();
    if (!m_playlistReady && !UsingExplorerCursor() && !m_watchedDir.empty() && m_files.size() <= 1) {
        EnsureMaterialized();
    }
    std::wstring stepPath;
    if (TryExplorerStep(-1, stepPath)) return stepPath;

    if (m_files.empty()) return L"";
    m_hitEnd = (m_currentIndex <= 0);
    m_currentIndex = m_hitEnd ? (int)m_files.size() - 1 : m_currentIndex - 1;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::First() {
    if (UsingExplorerCursor() || !m_watchedDir.empty()) {
        std::wstring path;
        bool handledByExplorer = false;
        bool needMaterializeFallback = false;
        {
            ScopedExplorerComGuard comGuard(m_inExplorerComCall);
            if (!comGuard.acquired) {
                if (UsingExplorerCursor()) return L"";
            } else {
                ExplorerFolderView view;
                if (view.Open(m_watchedDir) && view.itemCount > 0) {
                    SyncExplorerCursorWithView(view, true);
                    if (UsingExplorerCursor()) {
                        handledByExplorer = true;
                        const int saved = m_explorerIndex;
                        m_explorerIndex = -1;
                        path = ExplorerStepWithView(view, +1);
                        if (!UsingExplorerCursor()) {
                            handledByExplorer = false;
                            needMaterializeFallback = true;
                        } else if (path.empty()) {
                            m_explorerIndex = saved;
                            m_currentIndex = saved;
                        }
                    }
                } else if (UsingExplorerCursor()) {
                    ClearExplorerCursor();
                    needMaterializeFallback = true;
                }
            }
        }
        if (handledByExplorer) return path;
        if (needMaterializeFallback) EnsureMaterialized();
    }
    if (m_files.empty()) return L"";
    m_hitEnd = false;
    m_currentIndex = 0;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::Last() {
    if (UsingExplorerCursor() || !m_watchedDir.empty()) {
        std::wstring path;
        bool handledByExplorer = false;
        bool needMaterializeFallback = false;
        {
            ScopedExplorerComGuard comGuard(m_inExplorerComCall);
            if (!comGuard.acquired) {
                if (UsingExplorerCursor()) return L"";
            } else {
                ExplorerFolderView view;
                if (view.Open(m_watchedDir) && view.itemCount > 0) {
                    SyncExplorerCursorWithView(view, true);
                    if (UsingExplorerCursor()) {
                        handledByExplorer = true;
                        const int saved = m_explorerIndex;
                        m_explorerIndex = view.itemCount;
                        path = ExplorerStepWithView(view, -1);
                        if (!UsingExplorerCursor()) {
                            handledByExplorer = false;
                            needMaterializeFallback = true;
                        } else if (path.empty()) {
                            m_explorerIndex = saved;
                            m_currentIndex = saved;
                        }
                    }
                } else if (UsingExplorerCursor()) {
                    ClearExplorerCursor();
                    needMaterializeFallback = true;
                }
            }
        }
        if (handledByExplorer) return path;
        if (needMaterializeFallback) EnsureMaterialized();
    }
    if (m_files.empty()) return L"";
    m_hitEnd = false;
    m_currentIndex = (int)m_files.size() - 1;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::PeekNext() const {
    if (UsingExplorerCursor() || !m_watchedDir.empty()) {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (comGuard.acquired) {
            ExplorerFolderView view;
            if (view.Open(m_watchedDir) && view.itemCount > 0) {
                const_cast<FileNavigator*>(this)->SyncExplorerCursorWithView(view, false);
                if (UsingExplorerCursor()) {
                    const int next = FindExplorerNeighborWithView(view, +1);
                    if (next < 0) return L"";
                    auto it = m_explorerPathCache.find(next);
                    if (it == m_explorerPathCache.end()) return L"";
                    return it->second;
                }
            }
        }
        if (UsingExplorerCursor()) return L"";
    }
    if (m_files.empty()) return L"";
    size_t nextIdx = (m_currentIndex + 1) % m_files.size();
    return m_files[nextIdx];
}

std::wstring FileNavigator::PeekPrevious() const {
    if (UsingExplorerCursor() || !m_watchedDir.empty()) {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (comGuard.acquired) {
            ExplorerFolderView view;
            if (view.Open(m_watchedDir) && view.itemCount > 0) {
                const_cast<FileNavigator*>(this)->SyncExplorerCursorWithView(view, false);
                if (UsingExplorerCursor()) {
                    const int prev = FindExplorerNeighborWithView(view, -1);
                    if (prev < 0) return L"";
                    auto it = m_explorerPathCache.find(prev);
                    if (it == m_explorerPathCache.end()) return L"";
                    return it->second;
                }
            }
        }
        if (UsingExplorerCursor()) return L"";
    }
    if (m_files.empty()) return L"";
    size_t prevIdx = (m_currentIndex - 1 + m_files.size()) % m_files.size();
    return m_files[prevIdx];
}

void FileNavigator::Refresh() {
    const std::wstring path = CurrentVisiblePath();
    if (path.empty()) return;
    const uintmax_t sz = QuickView::QueryFileSize(path.c_str());
    if (UsingExplorerCursor()) {
        if (!m_sizes.empty()) m_sizes[0] = sz;
        return;
    }
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_sizes.size()) {
        m_sizes[m_currentIndex] = sz;
    }
}

void FileNavigator::RenameCurrent(const std::wstring& oldPath, const std::wstring& newPath) {
    {
        std::lock_guard<std::mutex> lock(m_keepPathMutex);
        if (PathsEqualCi(m_keepPath, oldPath)) m_keepPath = newPath;
    }
    if (UsingExplorerCursor()) {
        AdoptCurrentFile(newPath);
        for (auto& [idx, cached] : m_explorerPathCache) {
            if (PathsEqualCi(cached, oldPath)) cached = newPath;
        }
        return;
    }
    for (size_t i = 0; i < m_files.size(); ++i) {
        if (!PathsEqualCi(m_files[i], oldPath)) continue;
        m_files[i] = newPath;
        if (i < m_ids.size()) m_ids[i] = ComputePathHash(newPath);
        m_currentIndex = (int)i;
        return;
    }
}

void FileNavigator::SetIndex(int index) {
    if (UsingExplorerCursor()) {
        if (index < 0 || index >= m_explorerCount) return;
        m_explorerIndex = index;
        m_currentIndex = index;
        m_hitEnd = false;
        std::wstring path = GetFile(index);
        if (!path.empty()) AdoptCurrentFile(path);
        return;
    }
    if (index >= 0 && index < (int)m_files.size()) {
        m_currentIndex = index;
        m_hitEnd = false;
    }
}

bool FileNavigator::RemoveAt(int index) {
    if (UsingExplorerCursor()) {
        ClearExplorerCursor();
        EnsureMaterialized();
    }
    if (index < 0 || index >= (int)m_files.size()) return false;
    
    
    m_files.erase(m_files.begin() + index);
    if (index < (int)m_sizes.size()) m_sizes.erase(m_sizes.begin() + index);
    if (index < (int)m_ids.size()) m_ids.erase(m_ids.begin() + index);
    
    if (m_files.empty()) {
        m_currentIndex = -1;
    } else {
        if (m_currentIndex == index) {
            if (m_currentIndex >= (int)m_files.size()) {
                m_currentIndex = (int)m_files.size() - 1;
            }
        } else if (m_currentIndex > index) {
            m_currentIndex--;
        }
    }
    return true;
}

const std::wstring& FileNavigator::GetFile(int index) const {
    static const std::wstring empty;
    if (UsingExplorerCursor()) {
        if (index < 0 || (m_explorerCount > 0 && index >= m_explorerCount)) return empty;
        auto it = m_explorerPathCache.find(index);
        if (it != m_explorerPathCache.end()) return it->second;
        if (index == m_explorerIndex && !m_files.empty()) {
            return CacheExplorerPath(index, m_files.front());
        }
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (!comGuard.acquired) return empty;
        ExplorerFolderView view;
        if (!view.Open(m_watchedDir)) return empty;
        m_explorerCount = view.itemCount;
        std::wstring path = view.PathAt(index);
        if (path.empty()) return empty;
        return CacheExplorerPath(index, std::move(path));
    }
    if (index < 0 || index >= (int)m_files.size()) return empty;
    return m_files[index];
}

const std::wstring& FileNavigator::TryGetCachedFile(int index) const {
    static const std::wstring empty;
    if (UsingExplorerCursor()) {
        if (index < 0 || (m_explorerCount > 0 && index >= m_explorerCount)) return empty;
        if (index == m_explorerIndex && !m_files.empty()) return m_files.front();
        auto it = m_explorerPathCache.find(index);
        return (it != m_explorerPathCache.end()) ? it->second : empty;
    }
    if (index < 0 || index >= (int)m_files.size()) return empty;
    return m_files[index];
}

std::wstring FileNavigator::GetResolvedPath(const std::wstring& requestedPath) const {
    return requestedPath;
}

int FileNavigator::FindIndex(const std::wstring& path) const {

    if (UsingExplorerCursor()) {
        if (PathsEqualCi(CurrentVisiblePath(), path)) return m_explorerIndex;
        for (const auto& [idx, cached] : m_explorerPathCache) {
            if (PathsEqualCi(cached, path)) return idx;
        }
        return -1;
    }

    for (size_t i = 0; i < m_files.size(); ++i) {
        if (_wcsicmp(m_files[i].c_str(), path.c_str()) == 0) return (int)i;
    }
    return -1;
}

bool FileNavigator::TrySelectExisting(const std::wstring& path) {
    if (path.empty()) return false;

    if (UsingExplorerCursor()) {
        if (PathsEqualCi(CurrentVisiblePath(), path)) return true;
        SeedOpenedFile(path);
        if (TryBindExplorer(m_watchedDir, CurrentVisiblePath())) return true;
        ClearExplorerCursor();
        m_currentIndex = 0;
        return false;
    }

    for (size_t i = 0; i < m_files.size(); ++i) {
        if (_wcsicmp(m_files[i].c_str(), path.c_str()) == 0) {
            SetIndex((int)i);
            return true;
        }
    }
    return false;
}

void FileNavigator::SeedOpenedFile(const std::wstring& path) {
    m_hitEnd = false;
    m_playlistReady = false;
    AdoptCurrentFile(path);
    m_currentIndex = 0;
}

bool FileNavigator::ScanCancelled() const {
    return m_hCancelEvent && WaitForSingleObject(m_hCancelEvent, 0) == WAIT_OBJECT_0;
}

bool FileNavigator::CollectFolderEntries(const std::wstring& dir, std::vector<SortEntry>& entries) const {
    const std::wstring pattern = QuickView::JoinPath(dir, L"*");
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return true;

    size_t n = 0;
    do {
        if ((++n & 0xFF) == 0 && ScanCancelled()) {
            FindClose(hFind);
            return false;
        }
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        const std::wstring_view name(ffd.cFileName);
        const std::wstring_view ext = QuickView::ExtensionOf(name);
        if (!QuickView::IsBrowsableExtension(ext)) {
            // A turned-off video type: only the file that was opened stays.
            if (!QuickView::IsPlaylistImageExtension(ext)) continue;
            std::lock_guard<std::mutex> lock(m_keepPathMutex);
            if (_wcsicmp(QuickView::JoinPath(dir, name).c_str(), m_keepPath.c_str()) != 0) continue;
        }

        SortEntry e;
        e.p = QuickView::JoinPath(dir, name);
        e.s = (static_cast<uintmax_t>(ffd.nFileSizeHigh) << 32) | static_cast<uintmax_t>(ffd.nFileSizeLow);
        e.m = QuickView::FileTimePartsToTicks(ffd.ftLastWriteTime.dwLowDateTime, ffd.ftLastWriteTime.dwHighDateTime);
        e.t.reserve(ext.size());
        for (wchar_t c : ext) {
            e.t.push_back(QuickView::ToLowerAscii(c));
        }
        entries.push_back(std::move(e));
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);
    return true;
}

void FileNavigator::ClearExplorerCursor() {
    m_explorerBound = false;
    m_explorerIndex = -1;
    m_explorerCount = 0;
    m_explorerPathCache.clear();
    m_hasExplorerSort = false;
    m_explorerSortPid = 0;
    m_explorerSortDir = 0;
    m_explorerSortFmtid = {};
}

std::wstring FileNavigator::CurrentVisiblePath() const {
    if (UsingExplorerCursor()) {
        if (!m_files.empty()) return m_files.front();
        if (m_explorerIndex >= 0) {
            auto it = m_explorerPathCache.find(m_explorerIndex);
            if (it != m_explorerPathCache.end()) return it->second;
        }
        return {};
    }
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_files.size()) {
        return m_files[m_currentIndex];
    }
    return {};
}

void FileNavigator::AdoptCurrentFile(const std::wstring& path) {
    m_files.assign(1, path);
    m_sizes.assign(1, QuickView::QueryFileSize(path.c_str()));
    m_ids.assign(1, ComputePathHash(path));
}

const std::wstring& FileNavigator::CacheExplorerPath(int index, std::wstring path) const {
    static std::wstring empty;
    if (path.empty()) return empty;
    auto [it, inserted] = m_explorerPathCache.emplace(index, std::move(path));
    if (!inserted) it->second = std::move(path);
    return it->second;
}

bool FileNavigator::IsExplorerVisibleImage(const std::wstring& path) const {
    if (path.empty()) return false;
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    return QuickView::IsBrowsableExtension(QuickView::ExtensionOf(path));
}


void FileNavigator::ApplyExplorerBindResult(ExplorerBindResult&& res) {
    m_explorerBound = true;
    m_explorerIndex = res.index;
    m_explorerCount = res.count;
    m_currentIndex = res.index;
    m_explorerPathCache.clear();
    CacheExplorerPath(res.index, std::move(res.openedPath));
    for (auto& [pIdx, pPath] : res.prefetchedPaths) {
        CacheExplorerPath(pIdx, std::move(pPath));
    }
    if (res.hasSort) {
        m_explorerSortFmtid = res.sortFmtid;
        m_explorerSortPid = res.sortPid;
        m_explorerSortDir = res.sortDir;
        m_hasExplorerSort = true;
    }
}

bool FileNavigator::TryBindExplorer(const std::wstring& dir, const std::wstring& openedPath) {
    if (dir.empty() || openedPath.empty()) {
        ClearExplorerCursor();
        return false;
    }

    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return false;

    ExplorerBindResult res;
    if (!ProbeExplorerView(dir, openedPath, CurrentVisiblePath(), res)) {
        ClearExplorerCursor();
        return false;
    }

    ApplyExplorerBindResult(std::move(res));
    return true;
}

void FileNavigator::PrefetchExplorerWindowAround(const ExplorerFolderView& view, int centerIndex) const {
    if (!view.view || view.itemCount <= 0 || centerIndex < 0) return;
    const int minIdx = (std::max)(0, centerIndex - 2);
    const int maxIdx = (std::min)(view.itemCount - 1, centerIndex + 2);
    for (int i = minIdx; i <= maxIdx; ++i) {
        if (m_explorerPathCache.find(i) != m_explorerPathCache.end()) continue;
        std::wstring p = view.PathAt(i);
        if (!p.empty()) CacheExplorerPath(i, std::move(p));
    }
}

bool FileNavigator::SyncExplorerCursorWithView(const ExplorerFolderView& view, bool allowDematerialize) {
    if (m_watchedDir.empty()) return UsingExplorerCursor();
    if (!view.view || view.itemCount <= 0) return UsingExplorerCursor();

    SORTCOLUMN sc{};
    const bool haveSort = view.GetSortColumnRaw(sc);
    PROPERTYKEY oldKey{};
    oldKey.fmtid = m_explorerSortFmtid;
    oldKey.pid = m_explorerSortPid;
    const bool sortChanged = haveSort && m_hasExplorerSort
        && (!IsEqualPropertyKey(sc.propkey, oldKey) || (int)sc.direction != m_explorerSortDir);

    if (haveSort) {
        m_explorerSortFmtid = sc.propkey.fmtid;
        m_explorerSortPid = sc.propkey.pid;
        m_explorerSortDir = (int)sc.direction;
        m_hasExplorerSort = true;
    }

    const std::wstring current = CurrentVisiblePath();
    const bool indexStale = UsingExplorerCursor()
        && m_explorerIndex >= 0
        && !PathIsSameShot(view.PathAt(m_explorerIndex), current);

    if (!sortChanged && !indexStale && UsingExplorerCursor()) {
        m_explorerCount = view.itemCount;
        return true;
    }

    // Relocate the current file in the (possibly re-sorted) view. Walk the
    // whole view only when sort actually changed and selection no longer
    // points at the file we are showing.
    int idx = LocatePathInView(view, current, false);
    if (idx < 0 && (sortChanged || UsingExplorerCursor())) {
        idx = LocatePathInView(view, current, true);
    }
    if (idx < 0) return UsingExplorerCursor();

    if (sortChanged || indexStale) m_explorerPathCache.clear();

    m_explorerBound = true;
    m_explorerIndex = idx;
    m_explorerCount = view.itemCount;
    m_currentIndex = idx;
    if (allowDematerialize && m_playlistReady) {
        m_playlistReady = false;
        if (!current.empty()) AdoptCurrentFile(current);
    }
    if (!current.empty()) CacheExplorerPath(idx, current);
    PrefetchExplorerWindowAround(view, idx);
    return true;
}

bool FileNavigator::SyncExplorerCursor(bool allowDematerialize) {
    if (m_watchedDir.empty()) return UsingExplorerCursor();

    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return UsingExplorerCursor();

    ExplorerFolderView view;
    if (!view.Open(m_watchedDir) || view.itemCount <= 0) return UsingExplorerCursor();
    return SyncExplorerCursorWithView(view, allowDematerialize);
}

void FileNavigator::SyncWithExplorer() {
    SyncExplorerCursor(true);
}

int FileNavigator::FindExplorerNeighborWithView(const ExplorerFolderView& view, int dir) const {
    if (dir == 0 || m_watchedDir.empty() || !view.view || view.itemCount <= 0) return -1;
    m_explorerCount = view.itemCount;

    int i = m_explorerIndex;
    for (int n = 0; n < view.itemCount; ++n) {
        i += dir;
        if (i < 0 || i >= view.itemCount) {
                        i = (dir > 0) ? 0 : view.itemCount - 1;
        }
        if (i == m_explorerIndex) return -2;
        std::wstring path = view.PathAt(i);
        if (!IsExplorerVisibleImage(path)) continue;
        CacheExplorerPath(i, std::move(path));
        return i;
    }
    return -2;
}

int FileNavigator::FindExplorerNeighbor(int dir) const {
    if (dir == 0 || m_watchedDir.empty()) return -1;
    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return -2;
    ExplorerFolderView view;
    if (!view.Open(m_watchedDir) || view.itemCount <= 0) return -1;
    return FindExplorerNeighborWithView(view, dir);
}

std::wstring FileNavigator::ExplorerStepWithView(const ExplorerFolderView& view, int dir) {
    const int next = FindExplorerNeighborWithView(view, dir);
    if (next == -1) {
        // Explorer window unavailable — fall back outside COM guard.
        ClearExplorerCursor();
        return {};
    }
    if (next < 0) {
        m_hitEnd = true;
        return L"";
    }
    m_hitEnd = (((dir > 0 && next < m_explorerIndex) || (dir < 0 && next > m_explorerIndex)));
    m_explorerIndex = next;
    m_currentIndex = next;
    auto it = m_explorerPathCache.find(next);
    const std::wstring path = (it != m_explorerPathCache.end()) ? it->second : CurrentVisiblePath();
    PrefetchExplorerWindowAround(view, next);
    if (!path.empty()) AdoptCurrentFile(path);
    return CurrentVisiblePath();
}

std::wstring FileNavigator::ExplorerStep(int dir) {
    bool needFallback = false;
    {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (!comGuard.acquired) return L"";
        ExplorerFolderView view;
        if (view.Open(m_watchedDir) && view.itemCount > 0) {
            std::wstring res = ExplorerStepWithView(view, dir);
            if (UsingExplorerCursor()) return res;
            needFallback = true;
        } else {
            ClearExplorerCursor();
            needFallback = true;
        }
    }
    if (needFallback) {
        // Explorer window gone — fall back to a names-only playlist outside COM guard.
        EnsureMaterialized();
        return (dir > 0) ? Next() : Previous();
    }
    return L"";
}

void FileNavigator::RefreshExplorerCount() {
    if (!UsingExplorerCursor() || m_watchedDir.empty()) return;
    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return;
    ExplorerFolderView view;
    if (!view.Open(m_watchedDir)) {
        ClearExplorerCursor();
        return;
    }
    m_explorerCount = view.itemCount;
    m_explorerPathCache.clear();
    if (m_explorerIndex >= 0 && m_explorerIndex < m_explorerCount) {
        CacheExplorerPath(m_explorerIndex, CurrentVisiblePath());
        PrefetchExplorerWindowAround(view, m_explorerIndex);
    }
}

void FileNavigator::EnsureMaterialized(bool forceEvenIfExplorerBound) {
    if (m_bootDeferredHydration) {
        HydrateBootNavigator();
    }
    if (m_playlistReady) return;
    // Auto + live Explorer view: keep the cursor unless caller explicitly demands
    // a materialized playlist (e.g. GalleryOverlay).
    if (!forceEvenIfExplorerBound && !m_watchedDir.empty()) {
        if (UsingExplorerCursor() || TryBindExplorer(m_watchedDir, CurrentVisiblePath())) {
            return;
        }
    }
    if (m_watchedDir.empty() && m_files.empty()) return;

    const std::wstring current = CurrentVisiblePath();
    if (m_watchedDir.empty()) {
        m_playlistReady = true;
        ClearExplorerCursor();
        return;
    }

    DirectoryScanResult result = PerformDirectoryScan();
    {
        std::lock_guard<std::mutex> lock(m_scanResultMutex);
        m_pendingScanResult = std::move(result);
    }
    // ApplyPending reads the current file from m_files[m_currentIndex] —
    // park the visible path at index 0 so relocation works.
    if (!current.empty()) {
        if (m_files.empty()) m_files.push_back(current);
        else m_files[0] = current;
        m_currentIndex = 0;
    }
    ClearExplorerCursor();
    ApplyPendingScanResult();
}

size_t FileNavigator::Count() const {
    if (UsingExplorerCursor()) {
        return (m_explorerCount > 0) ? (size_t)m_explorerCount : (size_t)1;
    }
    return m_files.size();
}

int FileNavigator::Index() const {
    if (UsingExplorerCursor()) return m_explorerIndex;
    return m_currentIndex;
}

uintmax_t FileNavigator::GetFileSize(int index) const {
    if (UsingExplorerCursor()) {
        if (index == m_explorerIndex && !m_sizes.empty()) return m_sizes[0];
        const std::wstring& path = TryGetCachedFile(index);
        if (path.empty()) return 0;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
        return (static_cast<uintmax_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }
    if (index < 0 || index >= (int)m_sizes.size()) return 0;
    return m_sizes[index];
}

ImageID FileNavigator::GetImageID(int index) const {
    if (UsingExplorerCursor()) {
        if (index == m_explorerIndex && !m_ids.empty()) return m_ids[0];
        const std::wstring& path = TryGetCachedFile(index);
        return path.empty() ? 0 : ComputePathHash(path);
    }
    if (index < 0 || index >= (int)m_ids.size()) return 0;
    return m_ids[index];
}

void FileNavigator::ApplyPendingScanResult() {
    std::optional<ExplorerBindResult> bindResult;
    DirectoryScanResult result;
    bool hasScanResult = false;
    {
        std::lock_guard<std::mutex> lock(m_scanResultMutex);
        if (m_pendingExplorerBind) {
            bindResult = std::move(m_pendingExplorerBind);
            m_pendingExplorerBind.reset();
        }
        if (m_pendingScanResult) {
            result = std::move(*m_pendingScanResult);
            m_pendingScanResult.reset();
            hasScanResult = true;
        }
    }

    if (bindResult && bindResult->bound && !m_playlistReady.load() &&
        !m_explorerBound && PathsEqualCi(CurrentVisiblePath(), bindResult->openedPath)) {
        ApplyExplorerBindResult(std::move(*bindResult));
    }

    if (!hasScanResult) return;

    // Cache current path BEFORE swap for index reconciliation
    const std::wstring currentPath = CurrentVisiblePath();

    // Same files as the list we already have (a rename, or a change that
    // added/removed nothing): keep the current order so nothing jumps around.
    // Only a file appearing or disappearing takes the freshly sorted order.
    bool keepOrder = false;
    if (m_playlistReady.load() && !m_files.empty() && result.ids.size() == m_ids.size()) {
        std::vector<ImageID> a(m_ids), b(result.ids);
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        keepOrder = (a == b);
    }

    if (keepOrder) {
        std::unordered_map<ImageID, uintmax_t> sizeById;
        sizeById.reserve(result.ids.size());
        for (size_t i = 0; i < result.ids.size() && i < result.sizes.size(); ++i) {
            sizeById[result.ids[i]] = result.sizes[i];
        }
        for (size_t i = 0; i < m_ids.size() && i < m_sizes.size(); ++i) {
            auto it = sizeById.find(m_ids[i]);
            if (it != sizeById.end()) m_sizes[i] = it->second;
        }
    } else {
        m_files = std::move(result.files);
        m_sizes = std::move(result.sizes);
        m_ids = std::move(result.ids);
    }

    if (!currentPath.empty()) {
        auto it = std::find_if(m_files.begin(), m_files.end(), [&](const std::wstring& f) {
            return _wcsicmp(f.c_str(), currentPath.c_str()) == 0;
        });
        if (it != m_files.end()) {
            m_currentIndex = (int)std::distance(m_files.begin(), it);
        } else {
            // File was deleted externally — clamp to nearest valid index
            if (m_currentIndex >= (int)m_files.size()) m_currentIndex = (int)m_files.size() - 1;
            if (m_files.empty()) m_currentIndex = -1;
        }
    }

    m_playlistReady = true;
    ClearExplorerCursor();
}

bool FileNavigator::ResolveExplorerSortColumn(const std::wstring& targetDir, int& sortOrder, bool& sortDesc) {
    ExplorerFolderView view;
    if (!view.Open(targetDir)) return false;
    return view.GetSortColumn(sortOrder, sortDesc);
}

void FileNavigator::SortEntries(std::vector<SortEntry>& entries, int sortOrder, bool sortDesc, const std::wstring& dirPath) {
    // Helper to get pointer to null-terminated file/entry name substring to avoid dynamic allocations
    auto getSortNamePtr = [](const std::wstring& path) -> LPCWSTR {
        size_t lastPipe = path.find_last_of(L'|');
        if (lastPipe != std::wstring::npos) {
            return path.c_str() + lastPipe + 1;
        }
        size_t lastSlash = path.find_last_of(L"\\/");
        if (lastSlash != std::wstring::npos) {
            return path.c_str() + lastSlash + 1;
        }
        return path.c_str();
    };

    // Auto: adopt Explorer's sort *column* (one COM query). Never walk the
    // folder's item list — that is O(files) shell binds and freezes 40k+ dirs.
    if (sortOrder == 0) {
        int mapped = 1;
        bool mappedDesc = sortDesc;
        if (!dirPath.empty() && ResolveExplorerSortColumn(dirPath, mapped, mappedDesc)) {
            sortOrder = mapped;
            sortDesc = mappedDesc;
        } else {
            sortOrder = 1;
        }
    }

    std::sort(entries.begin(), entries.end(), [sortOrder, sortDesc, &getSortNamePtr](const SortEntry& a, const SortEntry& b){
        int cmp = 0;
        LPCWSTR nameA = getSortNamePtr(a.p);
        LPCWSTR nameB = getSortNamePtr(b.p);
        switch (sortOrder) {
            case 0: // leftover Auto — treat as name
            case 1: // Name
                cmp = StrCmpLogicalW(nameA, nameB);
                break;
            case 2: // Modified
            case 3: // Date taken: the live Explorer cursor follows it exactly;
                    // this fallback (no Explorer window) approximates it with the modified date.
                if (a.m < b.m) cmp = -1;
                else if (a.m > b.m) cmp = 1;
                else cmp = StrCmpLogicalW(nameA, nameB);
                break;
            case 4: // Size
                if (a.s < b.s) cmp = -1;
                else if (a.s > b.s) cmp = 1;
                else cmp = StrCmpLogicalW(nameA, nameB);
                break;
            case 5: // Type
                cmp = StrCmpLogicalW(a.t.c_str(), b.t.c_str());
                if (cmp == 0) cmp = StrCmpLogicalW(nameA, nameB);
                break;
        }

        if (sortDesc) return cmp > 0;
        return cmp < 0;
    });
}

FileNavigator::DirectoryScanResult FileNavigator::PerformDirectoryScan() {
    DirectoryScanResult result;
    std::vector<SortEntry> entries;
    if (!CollectFolderEntries(m_watchedDir, entries)) {
        return result; // cancelled
    }
    if (ScanCancelled()) return {};
    SortEntries(entries, 0, false, m_watchedDir);

    result.files.reserve(entries.size());
    result.sizes.reserve(entries.size());
    result.ids.reserve(entries.size());
    for (const auto& e : entries) {
        result.files.push_back(e.p);
        result.sizes.push_back(e.s);
        result.ids.push_back(ComputePathHash(e.p));
    }
    return result;
}

void FileNavigator::WatcherThreadProc() {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    auto publishScan = [this]() {
        if (ScanCancelled()) return;
        auto scanResult = PerformDirectoryScan();
        if (ScanCancelled()) return;
        if (scanResult.files.empty() && !QuickView::PathExists(m_watchedDir.c_str())) return;
        // An empty folder is a valid result (publish it). A cancelled scan
        // returns a default-constructed result; ScanCancelled already bailed.
        {
            std::lock_guard<std::mutex> lock(m_scanResultMutex);
            m_pendingScanResult = std::move(scanResult);
        }
        if (m_hwnd) PostMessageW(m_hwnd, WM_NAVIGATOR_DIR_CHANGED, 0, 0);
    };

    // Probe live Explorer window off the UI thread first; fall back to names-only directory scan if unavailable
    if (m_needExplorerBind.load() && !ScanCancelled()) {
        ExplorerBindResult bindRes;
        if (ProbeExplorerView(m_watchedDir, m_initialBindPath, m_initialBindPath, bindRes)) {
            if (!ScanCancelled()) {
                {
                    std::lock_guard<std::mutex> lock(m_scanResultMutex);
                    m_pendingExplorerBind = std::move(bindRes);
                }
                if (m_hwnd) PostMessageW(m_hwnd, WM_NAVIGATOR_DIR_CHANGED, 0, 0);
            }
            m_needExplorerBind.store(false);
        } else if (!ScanCancelled()) {
            m_needInitialScan.store(true);
            m_needExplorerBind.store(false);
            publishScan();
        } else {
            m_needExplorerBind.store(false);
        }
    } else if (m_needInitialScan.load()) {
        publishScan();
    }

    HANDLE hNotify = FindFirstChangeNotificationW(
        m_watchedDir.c_str(),
        FALSE,                          // Non-recursive (current directory only)
        FILE_NOTIFY_CHANGE_FILE_NAME    // File create, delete, rename only
    );
    if (hNotify == INVALID_HANDLE_VALUE) {
        if (SUCCEEDED(comHr)) CoUninitialize();
        return;
    }

    HANDLE handles[2] = { hNotify, m_hCancelEvent };

    while (true) {
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 + 1) break;  // Cancel event signaled
        if (wait != WAIT_OBJECT_0) break;       // Error or abandoned

        // === Coalescing / Debounce Loop (300ms) ===
        // Drain all rapid-fire events until 300ms of silence
        bool cancelled = false;
        while (true) {
            if (!FindNextChangeNotification(hNotify)) {
                cancelled = true; // Directory removed or device ejected
                break;
            }
            DWORD r = WaitForMultipleObjects(2, handles, FALSE, 300);
            if (r == WAIT_OBJECT_0 + 1) { cancelled = true; break; } // Cancel
            if (r == WAIT_TIMEOUT) break; // 300ms silence — proceed to scan
            if (r != WAIT_OBJECT_0) { cancelled = true; break; } // Error
            // r == WAIT_OBJECT_0: more changes arrived, loop again (reset timer)
        }
        if (cancelled) break;


        // Materialized playlists rescan; Explorer cursor just refreshes ItemCount.
        if (m_playlistReady.load() || m_needInitialScan.load()) {
            publishScan();
        } else if (m_hwnd) {
            PostMessageW(m_hwnd, WM_NAVIGATOR_DIR_CHANGED, NAVIGATOR_EXPLORER_REFRESH, 0);
        }

        // Re-arm for next batch of changes
        if (!FindNextChangeNotification(hNotify)) break; // Directory gone
    }

    FindCloseChangeNotification(hNotify);
    if (SUCCEEDED(comHr)) CoUninitialize();
}

void FileNavigator::StartDirectoryWatcher(const std::wstring& dirPath) {
    // StopDirectoryWatcher clears the pending Explorer-bind request; keep the
    // one the caller just set, or the initial scan/bind never runs.
    const bool needExplorerBind = m_needExplorerBind.load();
    StopDirectoryWatcher();
    m_needExplorerBind.store(needExplorerBind);
    m_watchedDir = dirPath;

    // Create manual-reset event (initially non-signaled) for graceful shutdown
    m_hCancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_hCancelEvent) return;

    m_watcherThread = std::thread(&FileNavigator::WatcherThreadProc, this);
}

void FileNavigator::StopDirectoryWatcher() {
    if (m_hCancelEvent) {
        SetEvent(m_hCancelEvent); // Signal cancellation
    }
    if (m_watcherThread.joinable()) {
        m_watcherThread.join();   // Wait for clean exit
    }
    if (m_hCancelEvent) {
        CloseHandle(m_hCancelEvent);
        m_hCancelEvent = nullptr;
    }
    // Discard any unprocessed result
    std::lock_guard<std::mutex> lock(m_scanResultMutex);
    m_pendingScanResult.reset();
    m_pendingExplorerBind.reset();
    m_needExplorerBind.store(false);
}
