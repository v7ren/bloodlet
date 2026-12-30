// The Windows shell parts of bloodlet_clean: known folders, and recycling through IFileOperation.
// C because the progress sink is a 19-method COM object that Windows calls back into.
#define COBJMACROS
#define UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>

static const GUID *const FOLDERS[] = {
    // The first four are protected with everything inside them (see INSIDE in guard.blood).
    &FOLDERID_Windows, &FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86, &FOLDERID_UserProgramFiles,
    &FOLDERID_ProgramData, &FOLDERID_UserProfiles, &FOLDERID_Public, &FOLDERID_Profile,
    &FOLDERID_RoamingAppData, &FOLDERID_LocalAppData, &FOLDERID_LocalAppDataLow,
    &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Downloads, &FOLDERID_Music, &FOLDERID_Pictures,
    &FOLDERID_Videos, &FOLDERID_Favorites, &FOLDERID_Links, &FOLDERID_Contacts, &FOLDERID_SavedSearches,
    &FOLDERID_SavedGames, &FOLDERID_OneDrive,
};

// Path length written to buf (without NUL), 0 when this PC has no such folder, -1 past the end.
int32_t bloodlet_known_folder(uint32_t index, uint16_t *buf, uint32_t cap) {
    if (index >= sizeof FOLDERS / sizeof *FOLDERS) return -1;
    PWSTR path = NULL;
    int32_t len = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERS[index], KF_FLAG_DONT_VERIFY, NULL, &path))) {
        size_t n = wcslen(path);
        if (n < cap) {
            memcpy(buf, path, (n + 1) * sizeof *buf);
            len = (int32_t)n;
        }
    }
    CoTaskMemFree(path);
    return len;
}

enum { RECYCLED = 0, FAILED = 1, TOO_BIG = 2, BIN_OFF = 3, BIN_UNKNOWN = 4, UNREADABLE = 5, PATH_TOO_LONG = 6, ANOTHER = 7, TOOK_ANOTHER = 8 };

// In tree_win.c.
BOOL bloodlet_is(HANDLE h, const wchar_t *path, uint64_t dev, uint64_t low, uint64_t high);

// Adds the size of everything under `path` (a buffer of 32768) without entering links.
static BOOL tree_size(wchar_t *path, size_t len, uint64_t *total) {
    if (len + 3 > 32767) return FALSE;
    wcscpy(path + len, L"\\*");
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileExW(path, FindExInfoBasic, &d, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = TRUE;
    do {
        if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            *total += ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
        } else if (!(d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            size_t n = wcslen(d.cFileName);
            if (len + 1 + n > 32000) { ok = FALSE; break; }
            path[len] = L'\\';
            wcscpy(path + len + 1, d.cFileName);
            ok = tree_size(path, len + 1 + n, total);
        }
    } while (ok && FindNextFileW(h, &d));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES) ok = FALSE;
    FindClose(h);
    return ok;
}

static BOOL policy_no_recycle(HKEY root) {
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
               L"NoRecycleFiles", RRF_RT_REG_DWORD, NULL, &v, &n) == ERROR_SUCCESS && v;
}

// The shell deletes for good, without saying so, when the bin is off or too small, and drops the
// oldest recycled items to make room. Answer that before asking it to do anything.
int32_t bloodlet_bin_room(const uint16_t *of) {
    const wchar_t *path = (const wchar_t *)of;
    // shortcut: the shell cannot recycle paths past MAX_PATH, so they are refused; needs a shorter path.
    if (wcslen(path) >= MAX_PATH) return PATH_TOO_LONG;
    wchar_t root[4] = {path[0], L':', L'\\', 0};
    wchar_t vol[64], key[200];
    if (policy_no_recycle(HKEY_CURRENT_USER) || policy_no_recycle(HKEY_LOCAL_MACHINE)) return BIN_OFF;
    if (!GetVolumeNameForVolumeMountPointW(root, vol, 64)) return BIN_UNKNOWN;
    wchar_t *open = wcschr(vol, L'{'), *shut = wcschr(vol, L'}');
    if (!open || !shut) return BIN_UNKNOWN;
    shut[1] = 0;
    _snwprintf(key, 200, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\Volume\\%ls", open);
    DWORD nuke = 0, cap_mb = 0, n = sizeof(DWORD), m = sizeof(DWORD);
    // shortcut: a drive whose bin was never used has no key and is refused; use the default size if that bites.
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"NukeOnDelete", RRF_RT_REG_DWORD, NULL, &nuke, &n) ||
        RegGetValueW(HKEY_CURRENT_USER, key, L"MaxCapacity", RRF_RT_REG_DWORD, NULL, &cap_mb, &m)) return BIN_UNKNOWN;
    if (nuke) return BIN_OFF;
    SHQUERYRBINFO used = {.cbSize = sizeof used};
    if (FAILED(SHQueryRecycleBinW(root, &used))) return BIN_UNKNOWN;
    wchar_t *buf = malloc(32768 * sizeof *buf);
    if (!buf) return UNREADABLE;
    _snwprintf(buf, 32768, L"\\\\?\\%ls", path);
    uint64_t size = 0;
    WIN32_FILE_ATTRIBUTE_DATA d;
    BOOL ok = GetFileAttributesExW(buf, GetFileExInfoStandard, &d);
    if (ok && !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    else if (ok) ok = tree_size(buf, wcslen(buf), &size);
    free(buf);
    if (!ok) return UNREADABLE;
    return size + (uint64_t)used.i64Size > (uint64_t)cap_mb << 20 ? TOO_BIG : RECYCLED;
}

typedef struct {
    IFileOperationProgressSink iface;
    const wchar_t *path;
    uint64_t dev, low, high;
    BOOL would_nuke, other, recycled, took_other;
    HRESULT hr;
} Sink;

// Opens what is at `path` itself, a link there is not followed.
static HANDLE peek(const wchar_t *path) {
    return CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

static HRESULT STDMETHODCALLTYPE sink_query(IFileOperationProgressSink *s, REFIID iid, void **out) {
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IFileOperationProgressSink)) {
        *out = s;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
// The sink lives on the stack of the thread that runs the operation.
static ULONG STDMETHODCALLTYPE sink_ref(IFileOperationProgressSink *s) { (void)s; return 1; }
static HRESULT STDMETHODCALLTYPE sink_none(IFileOperationProgressSink *s) { (void)s; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_finish(IFileOperationProgressSink *s, HRESULT hr) { (void)s; (void)hr; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_pre_rename(IFileOperationProgressSink *s, DWORD f, IShellItem *i, LPCWSTR n) { (void)s; (void)f; (void)i; (void)n; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_post_rename(IFileOperationProgressSink *s, DWORD f, IShellItem *i, LPCWSTR n, HRESULT hr, IShellItem *c) { (void)s; (void)f; (void)i; (void)n; (void)hr; (void)c; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_pre_copy(IFileOperationProgressSink *s, DWORD f, IShellItem *i, IShellItem *d, LPCWSTR n) { (void)s; (void)f; (void)i; (void)d; (void)n; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_post_copy(IFileOperationProgressSink *s, DWORD f, IShellItem *i, IShellItem *d, LPCWSTR n, HRESULT hr, IShellItem *c) { (void)s; (void)f; (void)i; (void)d; (void)n; (void)hr; (void)c; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_pre_new(IFileOperationProgressSink *s, DWORD f, IShellItem *d, LPCWSTR n) { (void)s; (void)f; (void)d; (void)n; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_post_new(IFileOperationProgressSink *s, DWORD f, IShellItem *d, LPCWSTR n, LPCWSTR t, DWORD a, HRESULT hr, IShellItem *c) { (void)s; (void)f; (void)d; (void)n; (void)t; (void)a; (void)hr; (void)c; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_progress(IFileOperationProgressSink *s, UINT a, UINT b) { (void)s; (void)a; (void)b; return S_OK; }

// The last call before the shell moves it.
static HRESULT STDMETHODCALLTYPE sink_pre_delete(IFileOperationProgressSink *s, DWORD flags, IShellItem *i) {
    (void)i;
    Sink *k = (Sink *)s;
    // Without this flag the shell is about to delete permanently.
    if (!(flags & TSF_DELETE_RECYCLE_IF_POSSIBLE)) k->would_nuke = TRUE;
    else {
        // Shorter than MAX_PATH: bloodlet_bin_room refuses the rest.
        wchar_t full[4 + MAX_PATH] = L"\\\\?\\";
        HANDLE h = peek(wcscat(full, k->path));
        k->other = h == INVALID_HANDLE_VALUE || !bloodlet_is(h, full, k->dev, k->low, k->high);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!k->other) return S_OK;
    }
    return E_ABORT;
}
static HRESULT STDMETHODCALLTYPE sink_post_delete(IFileOperationProgressSink *s, DWORD f, IShellItem *i, HRESULT hr, IShellItem *in_bin) {
    (void)f; (void)i;
    Sink *k = (Sink *)s;
    k->hr = hr;
    k->recycled = SUCCEEDED(hr) && in_bin != NULL;
    PWSTR now = NULL;
    if (k->recycled && SUCCEEDED(IShellItem_GetDisplayName(in_bin, SIGDN_FILESYSPATH, &now))) {
        HANDLE h = peek(now);
        k->took_other = h != INVALID_HANDLE_VALUE && !bloodlet_is(h, NULL, k->dev, k->low, k->high);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        CoTaskMemFree(now);
    }
    return S_OK;
}

static IFileOperationProgressSinkVtbl SINK = {
    sink_query, sink_ref, sink_ref, sink_none, sink_finish, sink_pre_rename, sink_post_rename,
    sink_pre_copy, sink_post_copy, sink_pre_copy, sink_post_copy, sink_pre_delete, sink_post_delete,
    sink_pre_new, sink_post_new, sink_progress, sink_none, sink_none, sink_none,
};

typedef struct {
    Sink sink;
    int32_t code;
    HRESULT hr;
} Job;

static DWORD WINAPI recycle_thread(void *arg) {
    Job *job = arg;
    Sink *sink = &job->sink;
    IFileOperation *op = NULL;
    IShellItem *item = NULL;
    BOOL aborted = FALSE;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    job->code = FAILED;
    if (SUCCEEDED(hr)) {
        hr = CoCreateInstance(&CLSID_FileOperation, NULL, CLSCTX_ALL, &IID_IFileOperation, (void **)&op);
        if (SUCCEEDED(hr)) hr = IFileOperation_SetOperationFlags(op, FOF_NO_UI | FOF_NO_CONNECTED_ELEMENTS | FOFX_RECYCLEONDELETE | FOFX_ADDUNDORECORD | FOFX_EARLYFAILURE);
        if (SUCCEEDED(hr)) hr = SHCreateItemFromParsingName(sink->path, NULL, &IID_IShellItem, (void **)&item);
        if (SUCCEEDED(hr)) hr = IFileOperation_DeleteItem(op, item, &sink->iface);
        if (SUCCEEDED(hr)) hr = IFileOperation_PerformOperations(op);
        if (op) IFileOperation_GetAnyOperationsAborted(op, &aborted);
        if (sink->would_nuke) job->code = BIN_OFF;
        else if (sink->other) job->code = ANOTHER;
        else if (sink->took_other) job->code = TOOK_ANOTHER;
        else if (SUCCEEDED(hr) && !aborted && sink->recycled) job->code = RECYCLED;
        else if (SUCCEEDED(hr)) hr = sink->hr;
        if (item) IShellItem_Release(item);
        if (op) IFileOperation_Release(op);
        CoUninitialize();
    }
    job->hr = hr;
    return 0;
}

// Moves the folder or file `path` to the Recycle Bin if it still is the one with this id, or leaves it
// and says why not. `hr` is for FAILED. Ask bloodlet_bin_room first.
int32_t bloodlet_recycle(const uint16_t *path, uint64_t dev, uint64_t low, uint64_t high, uint32_t *hr) {
    *hr = 0;
    if (wcslen((const wchar_t *)path) >= MAX_PATH) return PATH_TOO_LONG;
    // While this is open without FILE_SHARE_DELETE, neither the folder it is in nor any above that can be
    // renamed, so none can become a link.
    wchar_t dir[MAX_PATH];
    wcscpy(dir, (const wchar_t *)path);
    wcsrchr(dir, L'\\')[1] = 0;
    HANDLE hold = CreateFileW(dir, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (hold == INVALID_HANDLE_VALUE) {
        *hr = (uint32_t)HRESULT_FROM_WIN32(GetLastError());
        return FAILED;
    }
    Job job = {{.iface = {&SINK}, .path = (const wchar_t *)path, .dev = dev, .low = low, .high = high, .hr = E_FAIL}, FAILED, E_FAIL};
    // Its own thread: the caller's may already be in another COM apartment, or be drawing a window.
    HANDLE t = CreateThread(NULL, 0, recycle_thread, &job, 0, NULL);
    if (t) {
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    CloseHandle(hold);
    *hr = (uint32_t)job.hr;
    return job.code;
}
