// Opening things with Windows' own shell, which takes a path as data: no command line is ever built
// from a file name. C because the shell speaks COM and the Menu key needs a hook callback.
#define COBJMACROS
#define UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <stdint.h>
#include <wchar.h>

enum { OPENED = 0, CHANGED = 1, RUNS = 2 };

static HRESULT open_item(const wchar_t *path, BOOL folder) {
    PIDLIST_ABSOLUTE id = NULL;
    SFGAOF is = 0;
    HRESULT hr = SHParseDisplayName(path, NULL, &id, SFGAO_FOLDER | SFGAO_STREAM | SFGAO_LINK, &is);
    if (FAILED(hr)) return hr;
    // A zip file is both a folder and a stream to the shell.
    BOOL is_folder = (is & SFGAO_FOLDER) && !(is & SFGAO_STREAM);
    if (is_folder != folder) hr = CHANGED;
    else if (!folder && ((is & SFGAO_LINK) || AssocIsDangerous(PathFindExtensionW(path)))) hr = RUNS;
    else {
        // By item, not by name: a name such as C:\x would also match C:\x.exe.
        SHELLEXECUTEINFOW run = {
            .cbSize = sizeof run, .fMask = SEE_MASK_IDLIST | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI,
            .lpIDList = id, .nShow = SW_SHOWNORMAL,
        };
        BOOL ok = ShellExecuteExW(&run);
        if (!ok && GetLastError() == ERROR_NO_ASSOCIATION) {
            run.lpVerb = L"openas";
            ok = ShellExecuteExW(&run);
        }
        // Closing the "Open with" choice is an answer, not a failure.
        hr = ok || GetLastError() == ERROR_CANCELLED ? OPENED : HRESULT_FROM_WIN32(GetLastError());
    }
    CoTaskMemFree(id);
    return hr;
}

// Opens a folder in Explorer or a file in its default program. 0, CHANGED, RUNS or an HRESULT.
int32_t bloodlet_open(const uint16_t *path, int32_t folder) {
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    HRESULT hr = open_item((const wchar_t *)path, folder != 0);
    if (SUCCEEDED(co)) CoUninitialize();
    return hr;
}

// Shows a file or folder selected in Explorer. 0 or an HRESULT.
int32_t bloodlet_reveal(const uint16_t *path) {
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    PIDLIST_ABSOLUTE id = NULL;
    HRESULT hr = SHParseDisplayName((const wchar_t *)path, NULL, &id, 0, NULL);
    if (SUCCEEDED(hr)) hr = SHOpenFolderAndSelectItems(id, 0, NULL, 0);
    CoTaskMemFree(id);
    if (SUCCEEDED(co)) CoUninitialize();
    return hr;
}

static BOOL start_in(const wchar_t *dir, const KNOWNFOLDERID *base, const wchar_t *exe, const wchar_t *line) {
    PWSTR root = NULL;
    // Full paths: a program of the same name in `dir` must not be found first.
    wchar_t app[MAX_PATH], args[64];
    BOOL fits = SUCCEEDED(SHGetKnownFolderPath(base, 0, NULL, &root))
        && _snwprintf_s(app, MAX_PATH, _TRUNCATE, L"%ls\\%ls", root, exe) > 0;
    CoTaskMemFree(root);
    if (!fits) return FALSE;
    wcscpy_s(args, 64, line);
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(app, args, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, dir, &si, &pi)) return FALSE;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return TRUE;
}

// Windows Terminal, or PowerShell where there is none, with `dir` as its working folder. 0 or an HRESULT.
int32_t bloodlet_terminal(const uint16_t *dir) {
    const wchar_t *d = (const wchar_t *)dir;
    if (start_in(d, &FOLDERID_LocalAppData, L"Microsoft\\WindowsApps\\wt.exe", L"wt.exe -d .")
        || start_in(d, &FOLDERID_System, L"WindowsPowerShell\\v1.0\\powershell.exe", L"powershell.exe -NoLogo")) return 0;
    return HRESULT_FROM_WIN32(GetLastError());
}

// pkg/ui drops the Menu key; hand it over as F10, which the list takes for the same thing.
static LRESULT CALLBACK menu_key(int code, WPARAM removed, LPARAM lp) {
    MSG *m = (MSG *)lp;
    if (code == HC_ACTION && (m->message == WM_KEYDOWN || m->message == WM_KEYUP) && m->wParam == VK_APPS) m->wParam = VK_F10;
    return CallNextHookEx(NULL, code, removed, lp);
}

// Call on the window's thread; the hook ends with it.
int32_t bloodlet_menu_key(void) {
    return SetWindowsHookExW(WH_GETMESSAGE, menu_key, NULL, GetCurrentThreadId()) != NULL;
}

// From pkg/ui (win/ui_win.h).
void *blood_win_hwnd_for_host(uint64_t host);
uint32_t blood_win_set_titlebar(void *hwnd, float height_pt, uint32_t flags, const float *client_rects_xywh, uint32_t rect_count);

// Makes the top `height` points of the window its title bar, less `w` points from `x` on, where the page names are.
int32_t bloodlet_title_bar(uint64_t window, float height, float x, float w) {
    const float names[4] = {x, 0, w, height};
    return (int32_t)blood_win_set_titlebar(blood_win_hwnd_for_host(window), height, 0, names, 1);
}
