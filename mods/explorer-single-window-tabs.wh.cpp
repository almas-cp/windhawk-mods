// ==WindhawkMod==
// @id              explorer-single-window-tabs
// @name            Explorer Single Window Tabs
// @description     Redirects new File Explorer windows to open as tabs in a single existing window
// @version         0.8.1
// @author          ALMAS CP
// @github          https://github.com/almas-cp
// @homepage        https://github.com/almas-cp
// @include         explorer.exe
// @compilerOptions -lole32 -loleaut32 -lshlwapi -lshell32 -luuid -lcomctl32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Explorer Single Window Tabs

Prevents File Explorer from opening multiple windows. Every new folder is
redirected into a **new tab** inside the first (primary) Explorer window.

**Requires Windows 11 22H2 or later** (tabbed File Explorer).

## Bypass

Hold **Shift** while opening a folder to force a separate window.

## Known Limitations

- Control Panel always opens in its own window (by design).
- Dragging a tab out to detach it will be re-merged. Use **Shift** to
  open a separate window instead.
*/
// ==/WindhawkModReadme==

#include <windhawk_utils.h>
#include <windows.h>
#include <shlobj.h>
#include <exdisp.h>
#include <shlwapi.h>
#include <string>
#include <shldisp.h>
#include <vector>
#include <algorithm>
#include <atomic>

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
#define WC_CABINET   L"CabinetWClass"
#define WC_SHELLTAB  L"ShellTabWindowClass"
#define CMD_NEW_TAB  0xA21B  // Internal Explorer "new tab" command

// CLSIDs for special windows that should NOT be redirected into tabs
static const WCHAR kControlPanelCLSID[] =
    L"::{26EE0668-A00A-44D7-9371-BEB064C98683}";

static const WCHAR kRedirectPending[] = L"Windhawk.SingleWindowTabs.Pending";
static HANDLE g_redirectMutex = nullptr;
static std::atomic<bool> g_stopping{false};
static std::atomic<unsigned> g_workers{0};
static thread_local bool g_creatingExplorerWindow = false;

// Forward declaration (needed by RedirectThread before ShowWindow hook)
using ShowWindow_t = decltype(&ShowWindow);
static ShowWindow_t ShowWindow_Original;

struct RedirectInfo {
    HWND newWindow;
    HWND primaryWindow;
};

// ---------------------------------------------------------------------------
// Check whether a path is a normal folder that can be opened as a tab.
// Returns false for Control Panel and other special shell locations.
// ---------------------------------------------------------------------------
static bool IsRedirectablePath(const std::wstring& path) {
    if (path.find(kControlPanelCLSID) != std::wstring::npos)
        return false;

    if (path.compare(0, 9, L"shell:::{" ) == 0)
        return false;

    return true;
}

// ---------------------------------------------------------------------------
// Restore a window that was hidden for redirect but needs to be shown
// (e.g. Control Panel, or abort cases).
// ---------------------------------------------------------------------------
static void AbortRedirect(HWND hwnd) {
    RemovePropW(hwnd, kRedirectPending);

    if (!IsWindow(hwnd))
        return;

    // Remove transparency and restore the window
    LONG exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_LAYERED) {
        SetWindowLongW(hwnd, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
    }
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                 SWP_NOACTIVATE | SWP_FRAMECHANGED);
    ShowWindow_Original(hwnd, SW_SHOW);
}

// ---------------------------------------------------------------------------
// Find an existing visible File Explorer window (not Control Panel).
// Uses IShellWindows COM to check each window's actual path.
// ---------------------------------------------------------------------------
// Home and other virtual folders can have an empty LocationURL and no
// IShellBrowser view. Their automation Document still exposes Folder.Self.Path.
static std::wstring GetDocumentFolderPath(IWebBrowser2* browser) {
    std::wstring path;
    IDispatch* document = nullptr;
    IShellFolderViewDual* view = nullptr;
    Folder* folder = nullptr;
    Folder2* folder2 = nullptr;
    FolderItem* item = nullptr;
    BSTR value = nullptr;
    if (SUCCEEDED(browser->get_Document(&document)) && document &&
        SUCCEEDED(document->QueryInterface(IID_PPV_ARGS(&view))) &&
        SUCCEEDED(view->get_Folder(&folder)) && folder &&
        SUCCEEDED(folder->QueryInterface(IID_PPV_ARGS(&folder2))) &&
        SUCCEEDED(folder2->get_Self(&item)) && item &&
        SUCCEEDED(item->get_Path(&value)) && value) {
        path = value;
    }
    SysFreeString(value);
    if (item) item->Release();
    if (folder2) folder2->Release();
    if (folder) folder->Release();
    if (view) view->Release();
    if (document) document->Release();
    return path;
}

static HWND FindExistingExplorer(HWND exclude) {
    IShellWindows* pSW = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&pSW))))
        return nullptr;

    long count = 0;
    pSW->get_Count(&count);

    HWND result = nullptr;
    for (long i = 0; i < count; i++) {
        VARIANT idx;
        VariantInit(&idx);
        idx.vt   = VT_I4;
        idx.lVal = i;

        IDispatch* pDisp = nullptr;
        if (FAILED(pSW->Item(idx, &pDisp)) || !pDisp)
            continue;

        IWebBrowser2* pBrowser = nullptr;
        if (SUCCEEDED(pDisp->QueryInterface(IID_PPV_ARGS(&pBrowser)))) {
            SHANDLE_PTR hwndPtr = 0;
            pBrowser->get_HWND(&hwndPtr);
            HWND hwnd =
                reinterpret_cast<HWND>(static_cast<ULONG_PTR>(hwndPtr));

            WCHAR className[64] = {};
            if (hwnd && hwnd != exclude && IsWindowVisible(hwnd) &&
                !GetPropW(hwnd, kRedirectPending) &&
                GetClassNameW(hwnd, className, ARRAYSIZE(className)) &&
                wcscmp(className, WC_CABINET) == 0) {
                // Get the window's path to verify it's real File Explorer
                std::wstring path;

                BSTR url = nullptr;
                if (SUCCEEDED(pBrowser->get_LocationURL(&url)) && url &&
                    wcslen(url) > 0) {
                    WCHAR filePath[MAX_PATH * 2];
                    DWORD len = MAX_PATH * 2;
                    if (SUCCEEDED(PathCreateFromUrlW(url, filePath, &len, 0)))
                        path = filePath;
                    else
                        path = url;
                    SysFreeString(url);
                } else {
                    if (url) SysFreeString(url);

                    // Fallback: PIDL path (for "This PC", etc.)
                    IServiceProvider* pSP = nullptr;
                    if (SUCCEEDED(
                            pDisp->QueryInterface(IID_PPV_ARGS(&pSP)))) {
                        IShellBrowser* pSB = nullptr;
                        if (SUCCEEDED(pSP->QueryService(
                                SID_STopLevelBrowser, IID_PPV_ARGS(&pSB)))) {
                            IShellView* pSV = nullptr;
                            if (SUCCEEDED(
                                    pSB->QueryActiveShellView(&pSV))) {
                                IFolderView* pFV = nullptr;
                                if (SUCCEEDED(pSV->QueryInterface(
                                        IID_PPV_ARGS(&pFV)))) {
                                    IPersistFolder2* pPF = nullptr;
                                    if (SUCCEEDED(pFV->GetFolder(
                                            IID_PPV_ARGS(&pPF)))) {
                                        PIDLIST_ABSOLUTE pidl = nullptr;
                                        if (SUCCEEDED(
                                                pPF->GetCurFolder(&pidl))) {
                                            PWSTR name = nullptr;
                                            if (SUCCEEDED(
                                                    SHGetNameFromIDList(
                                                        pidl,
                                                        SIGDN_DESKTOPABSOLUTEPARSING,
                                                        &name))) {
                                                path = name;
                                                CoTaskMemFree(name);
                                            }
                                            CoTaskMemFree(pidl);
                                        }
                                        pPF->Release();
                                    }
                                    pFV->Release();
                                }
                                pSV->Release();
                            }
                            pSB->Release();
                        }
                        pSP->Release();
                    }
                }

                if (path.empty()) path = GetDocumentFolderPath(pBrowser);

                // Only use this window if its path is redirectable
                // (i.e. not Control Panel or other special shell locations)
                if (!path.empty() && IsRedirectablePath(path)) {
                    result = hwnd;
                    pBrowser->Release();
                    pDisp->Release();
                    break;
                }
            }
            pBrowser->Release();
        }
        pDisp->Release();
    }
    pSW->Release();
    return result;
}

// ---------------------------------------------------------------------------
// COM: Extract navigation path from an Explorer window by HWND
// ---------------------------------------------------------------------------
static std::wstring GetExplorerWindowPath(HWND targetHwnd) {
    std::wstring result;

    IShellWindows* pSW = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&pSW))))
        return result;

    long count = 0;
    pSW->get_Count(&count);

    for (long i = 0; i < count; i++) {
        VARIANT idx;
        VariantInit(&idx);
        idx.vt   = VT_I4;
        idx.lVal = i;

        IDispatch* pDisp = nullptr;
        if (FAILED(pSW->Item(idx, &pDisp)) || !pDisp)
            continue;

        IWebBrowser2* pBrowser = nullptr;
        if (SUCCEEDED(pDisp->QueryInterface(IID_PPV_ARGS(&pBrowser)))) {
            SHANDLE_PTR hwndPtr = 0;
            pBrowser->get_HWND(&hwndPtr);

            if (reinterpret_cast<HWND>(static_cast<ULONG_PTR>(hwndPtr)) ==
                targetHwnd) {
                // Method 1: LocationURL → filesystem path
                BSTR url = nullptr;
                if (SUCCEEDED(pBrowser->get_LocationURL(&url)) && url &&
                    wcslen(url) > 0) {
                    WCHAR path[MAX_PATH * 2];
                    DWORD pathLen = MAX_PATH * 2;
                    if (SUCCEEDED(PathCreateFromUrlW(url, path, &pathLen, 0)))
                        result = path;
                    else
                        result = url;
                    SysFreeString(url);
                } else {
                    if (url) SysFreeString(url);
                }

                // Method 2: PIDL via IShellBrowser (for special folders)
                if (result.empty()) {
                    IServiceProvider* pSP = nullptr;
                    if (SUCCEEDED(
                            pDisp->QueryInterface(IID_PPV_ARGS(&pSP)))) {
                        IShellBrowser* pSB = nullptr;
                        if (SUCCEEDED(pSP->QueryService(
                                SID_STopLevelBrowser, IID_PPV_ARGS(&pSB)))) {
                            IShellView* pSV = nullptr;
                            if (SUCCEEDED(
                                    pSB->QueryActiveShellView(&pSV))) {
                                IFolderView* pFV = nullptr;
                                if (SUCCEEDED(pSV->QueryInterface(
                                        IID_PPV_ARGS(&pFV)))) {
                                    IPersistFolder2* pPF = nullptr;
                                    if (SUCCEEDED(pFV->GetFolder(
                                            IID_PPV_ARGS(&pPF)))) {
                                        PIDLIST_ABSOLUTE pidl = nullptr;
                                        if (SUCCEEDED(
                                                pPF->GetCurFolder(&pidl))) {
                                            PWSTR name = nullptr;
                                            if (SUCCEEDED(
                                                    SHGetNameFromIDList(
                                                        pidl,
                                                        SIGDN_DESKTOPABSOLUTEPARSING,
                                                        &name))) {
                                                result = name;
                                                CoTaskMemFree(name);
                                            }
                                            CoTaskMemFree(pidl);
                                        }
                                        pPF->Release();
                                    }
                                    pFV->Release();
                                }
                                pSV->Release();
                            }
                            pSB->Release();
                        }
                        pSP->Release();
                    }
                }

                if (result.empty()) result = GetDocumentFolderPath(pBrowser);
                pBrowser->Release();
                pDisp->Release();
                break;
            }
            pBrowser->Release();
        }
        pDisp->Release();
    }
    pSW->Release();
    return result;
}

// ---------------------------------------------------------------------------
// Snapshot COM identities rather than relying on global ShellWindows order.
// Keep references alive in this apartment until the redirect completes.
// ---------------------------------------------------------------------------
static bool SnapshotTabs(HWND primary, std::vector<IUnknown*>& tabs) {
    IShellWindows* windows = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&windows)))) return false;
    long count = 0;
    windows->get_Count(&count);
    for (long i = 0; i < count; ++i) {
        VARIANT index = {};
        index.vt = VT_I4;
        index.lVal = i;
        IDispatch* dispatch = nullptr;
        IWebBrowser2* browser = nullptr;
        if (SUCCEEDED(windows->Item(index, &dispatch)) && dispatch) {
            if (SUCCEEDED(dispatch->QueryInterface(IID_PPV_ARGS(&browser)))) {
                SHANDLE_PTR handle = 0;
                browser->get_HWND(&handle);
                if ((HWND)(ULONG_PTR)handle == primary) {
                    IUnknown* identity = nullptr;
                    if (SUCCEEDED(browser->QueryInterface(IID_PPV_ARGS(&identity))))
                        tabs.push_back(identity);
                }
                browser->Release();
            }
            dispatch->Release();
        }
    }
    windows->Release();
    return !tabs.empty();
}

// ---------------------------------------------------------------------------
// COM: Navigate the most recently added tab to the target path
// ---------------------------------------------------------------------------
static bool NavigateNewTab(HWND primaryHwnd, const std::wstring& path,
                           const std::vector<IUnknown*>& previousTabs) {
    IShellWindows* pSW = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&pSW))))
        return false;

    long count = 0;
    pSW->get_Count(&count);

    bool success = false;
    for (long i = count - 1; i >= 0; i--) {
        VARIANT idx;
        VariantInit(&idx);
        idx.vt   = VT_I4;
        idx.lVal = i;

        IDispatch* pDisp = nullptr;
        if (FAILED(pSW->Item(idx, &pDisp)) || !pDisp)
            continue;

        IWebBrowser2* pBrowser = nullptr;
        if (SUCCEEDED(pDisp->QueryInterface(IID_PPV_ARGS(&pBrowser)))) {
            SHANDLE_PTR hwndPtr = 0;
            pBrowser->get_HWND(&hwndPtr);

            if (reinterpret_cast<HWND>(static_cast<ULONG_PTR>(hwndPtr)) ==
                primaryHwnd) {
                IUnknown* identity = nullptr;
                bool isEmptyOrNew = false;
                if (SUCCEEDED(pBrowser->QueryInterface(IID_PPV_ARGS(&identity)))) {
                    isEmptyOrNew = std::find(previousTabs.begin(), previousTabs.end(),
                                             identity) == previousTabs.end();
                    identity->Release();
                }

                if (isEmptyOrNew) {
                    VARIANT target;
                    VariantInit(&target);
                    VARIANT empty;
                    VariantInit(&empty);
                    HRESULT hr = E_FAIL;

                    // CLSID paths (e.g. `::{...}`) need PIDL-based navigation
                    // because Navigate2 with a BSTR doesn't handle them.
                    if (path.size() >= 3 && path[0] == L':' &&
                        path[1] == L':' && path[2] == L'{') {
                        PIDLIST_ABSOLUTE pidl = nullptr;
                        if (SUCCEEDED(SHParseDisplayName(path.c_str(),
                                nullptr, &pidl, 0, nullptr)) && pidl) {
                            UINT pidlSize = ILGetSize(pidl);
                            SAFEARRAY* sa = SafeArrayCreateVector(
                                VT_UI1, 0, pidlSize);
                            if (sa) {
                                void* data = nullptr;
                                SafeArrayAccessData(sa, &data);
                                memcpy(data, pidl, pidlSize);
                                SafeArrayUnaccessData(sa);

                                target.vt     = VT_ARRAY | VT_UI1;
                                target.parray = sa;
                                hr = pBrowser->Navigate2(&target, &empty,
                                                          &empty, &empty,
                                                          &empty);
                                SafeArrayDestroy(sa);
                            }
                            CoTaskMemFree(pidl);
                        }
                    } else {
                        // Regular filesystem path — BSTR works fine
                        target.vt      = VT_BSTR;
                        target.bstrVal = SysAllocString(path.c_str());
                        hr = pBrowser->Navigate2(&target, &empty,
                                                  &empty, &empty, &empty);
                        SysFreeString(target.bstrVal);
                    }

                    Wh_Log(L"Navigate2 [%d] hr=0x%08X", static_cast<int>(i),
                           hr);
                    // Keep the source window until the destination has actually
                    // reached the requested folder, not just accepted Navigate2.
                    for (int attempt = 0; SUCCEEDED(hr) && attempt < 40 &&
                         !g_stopping.load(); ++attempt) {
                        const auto actual = GetDocumentFolderPath(pBrowser);
                        if (!actual.empty() && _wcsicmp(actual.c_str(), path.c_str()) == 0) {
                            success = true;
                            break;
                        }
                        Sleep(50);
                    }

                    pBrowser->Release();
                    pDisp->Release();
                    break;
                }
            }
            pBrowser->Release();
        }
        pDisp->Release();
    }
    pSW->Release();
    return success;
}

// ---------------------------------------------------------------------------
// Redirect thread: close new window → create tab → navigate
// ---------------------------------------------------------------------------
static DWORD WINAPI RedirectThread(LPVOID param) {
    auto* info    = static_cast<RedirectInfo*>(param);
    HWND  newWnd  = info->newWindow;
    HWND  primary = info->primaryWindow;
    delete info;

    struct WorkerGuard {
        bool locked = false;
        ~WorkerGuard() {
            if (locked) ReleaseMutex(g_redirectMutex);
            --g_workers;
        }
    } guard;
    while (!g_stopping.load()) {
        DWORD wait = WaitForSingleObject(g_redirectMutex, 50);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
            guard.locked = true;
            break;
        }
        if (wait == WAIT_FAILED) break;
    }
    if (!guard.locked || g_stopping.load()) {
        AbortRedirect(newWnd);
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        AbortRedirect(newWnd);
        return 1;
    }

    // Wait for the new window to finish navigating (max ~2s)
    std::wstring path;
    for (int attempt = 0; attempt < 80 && IsWindow(newWnd) && !g_stopping.load(); attempt++) {
        Sleep(50);
        path = GetExplorerWindowPath(newWnd);
        if (!path.empty()) break;
    }

    // Re-verify primary is still alive
    if (!IsWindow(primary))
        primary = FindExistingExplorer(newWnd);

    if (path.empty() || !primary || !IsWindow(primary) ||
        newWnd == primary) {
        AbortRedirect(newWnd);
        CoUninitialize();
        return 0;
    }

    // Don't redirect Control Panel or other special shell windows
    if (!IsRedirectablePath(path)) {
        Wh_Log(L"Non-redirectable path, allowing window: %s", path.c_str());
        AbortRedirect(newWnd);
        CoUninitialize();
        return 0;
    }

    // Serialize redirects across Explorer processes, and identify only the
    // tab created for this request. Never overwrite a pre-existing Home tab.
    std::vector<IUnknown*> previousTabs;
    HWND shellTab = FindWindowExW(primary, nullptr, WC_SHELLTAB, nullptr);
    bool navigated = false;
    if (shellTab && SnapshotTabs(primary, previousTabs) &&
        PostMessageW(shellTab, WM_COMMAND, CMD_NEW_TAB, 0)) {
        for (int wait = 0; wait < 40 && !g_stopping.load() &&
             IsWindow(newWnd) && IsWindow(primary); ++wait) {
            Sleep(100);
            navigated = NavigateNewTab(primary, path, previousTabs);
            if (navigated) break;
        }
    }
    for (auto* tab : previousTabs) tab->Release();
    if (!navigated) {
        Wh_Log(L"Redirect failed; preserving source window %p", newWnd);
        AbortRedirect(newWnd);
        CoUninitialize();
        return 0;
    }
    RemovePropW(newWnd, kRedirectPending);
    PostMessageW(newWnd, WM_CLOSE, 0, 0);

    // Bring primary window to foreground
    if (IsIconic(primary))
        ShowWindow(primary, SW_RESTORE);

    DWORD pid = 0;
    GetWindowThreadProcessId(primary, &pid);
    AllowSetForegroundWindow(pid);
    SetForegroundWindow(primary);

    Wh_Log(L"%s → %s", navigated ? L"Redirected" : L"Failed", path.c_str());

    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------
// Hook: CreateWindowExW
// ---------------------------------------------------------------------------
using CreateWindowExW_t = decltype(&CreateWindowExW);
CreateWindowExW_t CreateWindowExW_Original;

HWND WINAPI CreateWindowExW_Hook(DWORD dwExStyle, LPCWSTR lpClassName,
                                  LPCWSTR lpWindowName, DWORD dwStyle,
                                  int X, int Y, int nWidth, int nHeight,
                                  HWND hWndParent, HMENU hMenu,
                                  HINSTANCE hInstance, LPVOID lpParam) {
    auto original = [=]() {
        return CreateWindowExW_Original(dwExStyle, lpClassName, lpWindowName,
                                        dwStyle, X, Y, nWidth, nHeight,
                                        hWndParent, hMenu, hInstance, lpParam);
    };

    bool isCabinet = lpClassName && !IS_INTRESOURCE(lpClassName) &&
                     wcscmp(lpClassName, WC_CABINET) == 0;
    if (!isCabinet) {
        return original();
    }

    // Bypass if Shift is held
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
        return original();
    }

    if (g_stopping.load()) return original();
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HWND existing = FindExistingExplorer(nullptr);
    if (SUCCEEDED(com)) CoUninitialize();

    // First window
    if (!existing) {
        return original();
    }

    Wh_Log(L"Creating Explorer window");
    g_creatingExplorerWindow = true;

    HWND hwnd = CreateWindowExW_Original(dwExStyle, lpClassName, lpWindowName,
                                          dwStyle, X, Y, nWidth, nHeight,
                                          hWndParent, hMenu, hInstance,
                                          lpParam);

    Wh_Log(L"Created window %p", hwnd);
    g_creatingExplorerWindow = false;

    if (hwnd) {
        // Make window fully transparent instead of stripping WS_VISIBLE.
        // This keeps WS_VISIBLE set so the window registers in IShellWindows
        // (required for path extraction of special folders like Recycle Bin)
        // but the user never sees it.
        SetWindowLongW(hwnd, GWL_EXSTYLE,
                       GetWindowLongW(hwnd, GWL_EXSTYLE) | WS_EX_LAYERED);
        SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);

        SetPropW(hwnd, kRedirectPending, reinterpret_cast<HANDLE>(1));

        // Redirect — window is transparent, thread will close it
        auto* ri = new RedirectInfo{hwnd, existing};
        ++g_workers;
        HANDLE hThread =
            CreateThread(nullptr, 0, RedirectThread, ri, 0, nullptr);
        if (hThread) {
            CloseHandle(hThread);
        } else {
            --g_workers;
            delete ri;
            AbortRedirect(hwnd);
        }
    }

    return hwnd;
}

// ---------------------------------------------------------------------------
// Hook: ShowWindow — prevent the redirected window from flashing
// ---------------------------------------------------------------------------
BOOL WINAPI ShowWindow_Hook(HWND hWnd, int nCmdShow) {
    if (g_creatingExplorerWindow || GetPropW(hWnd, kRedirectPending)) {
        WCHAR className[64];
        if (GetClassNameW(hWnd, className, ARRAYSIZE(className)) &&
            wcscmp(className, WC_CABINET) == 0) {
            Wh_Log(
                L"Blocked ShowWindow for %p %s", hWnd,
                g_creatingExplorerWindow ? L"(creating)" : L"(last created)");
            return TRUE;
        }
    }
    return ShowWindow_Original(hWnd, nCmdShow);
}

// ---------------------------------------------------------------------------
// Mod lifecycle
// ---------------------------------------------------------------------------
BOOL Wh_ModInit() {
    g_redirectMutex = CreateMutexW(nullptr, FALSE,
        L"Local\\Windhawk.ExplorerSingleWindowTabs.Redirect");
    if (!g_redirectMutex) return FALSE;
    Wh_SetFunctionHook(reinterpret_cast<void*>(CreateWindowExW),
                        reinterpret_cast<void*>(CreateWindowExW_Hook),
                        reinterpret_cast<void**>(&CreateWindowExW_Original));
    Wh_SetFunctionHook(reinterpret_cast<void*>(ShowWindow),
                        reinterpret_cast<void*>(ShowWindow_Hook),
                        reinterpret_cast<void**>(&ShowWindow_Original));
    return TRUE;
}

void Wh_ModBeforeUninit() {
    g_stopping = true;
    while (g_workers.load()) Sleep(10);
}

void Wh_ModUninit() {
    if (g_redirectMutex) CloseHandle(g_redirectMutex);
}
