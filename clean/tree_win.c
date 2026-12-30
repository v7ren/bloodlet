// Walks a folder tree on a few threads, to delete it or to look for what forbids that.
// Everything below the root is opened by name relative to its parent's handle and never through a
// link, so nothing that is swapped while it runs can lead it out of the tree.
#define UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>

enum { DONE = 0, KEPT_SOME = 1, REPOSITORY = 2, ANOTHER = 3, RUNNING = 4 };
// What a walk is for: to delete, or to look for one or both of the others.
enum { ERASE = 1, FIND_REPOSITORY = 2, FIND_RUNNING = 4 };
enum { MAX_THREADS = 8, BATCH = 65536 };
#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

typedef struct Dir {
    struct Dir *up, *next;
    HANDLE h;
    // What still needs the handle: the listing itself, batches being worked on, folders inside.
    volatile LONG refs;
    volatile LONG kept;      // something inside could not be deleted
    volatile LONG bare_git;  // which of HEAD, objects and refs were seen
    uint16_t len;
    wchar_t name[];
} Dir;

typedef struct {
    SRWLOCK lock;
    CONDITION_VARIABLE wake;
    Dir *todo;  // last in, first out: goes deep first, so few handles are open at once
    BOOL finished;
    uint32_t what;
    volatile LONG found;  // 0, REPOSITORY or RUNNING
    uint64_t failed;
    uint32_t code;
    uint16_t *first;
    uint32_t cap;
    char *bufs;  // BATCH bytes for each thread
    volatile LONG workers;
} Walk;

// Counts something that could not be done, and keeps the path below the root of the first one, or of
// what the walk was looking for.
static void fail(Walk *w, const Dir *up, const wchar_t *name, size_t len, DWORD code) {
    AcquireSRWLockExclusive(&w->lock);
    if (!w->failed++ || w->found) {
        w->code = code;
        size_t at = w->cap - 1;
        w->first[at] = 0;
        while (len <= at) {
            at -= len;
            memcpy(w->first + at, name, len * sizeof *name);
            if (!up || !up->up || !at) break;
            w->first[--at] = L'\\';
            name = up->name;
            len = up->len;
            up = up->up;
        }
        memmove(w->first, w->first + at, (w->cap - at) * sizeof *w->first);
    }
    ReleaseSRWLockExclusive(&w->lock);
}

static void push(Walk *w, Dir *d) {
    AcquireSRWLockExclusive(&w->lock);
    d->next = w->todo;
    w->todo = d;
    ReleaseSRWLockExclusive(&w->lock);
    WakeConditionVariable(&w->wake);
}

static DWORD open_in(HANDLE dir, const wchar_t *name, size_t len, ACCESS_MASK access, ULONG options, HANDLE *h) {
    UNICODE_STRING n = {(USHORT)(len * sizeof *name), (USHORT)(len * sizeof *name), (PWSTR)name};
    OBJECT_ATTRIBUTES at;
    InitializeObjectAttributes(&at, &n, 0, dir, NULL);
    IO_STATUS_BLOCK io;
    NTSTATUS s = NtOpenFile(h, access | SYNCHRONIZE, &at, &io, SHARE_ALL,
        options | FILE_OPEN_REPARSE_POINT | FILE_OPEN_FOR_BACKUP_INTENT | FILE_SYNCHRONOUS_IO_NONALERT);
    return NT_SUCCESS(s) ? 0 : RtlNtStatusToDosError(s);
}

// Deletes what `h` is open on. Its name is gone once `h` is closed, whoever else has it open.
static DWORD erase(HANDLE h) {
    FILE_DISPOSITION_INFO_EX how = {FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
        FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE};
    DWORD code = 0;
    if (!SetFileInformationByHandle(h, FileDispositionInfoEx, &how, sizeof how)) {
        code = GetLastError();
        // shortcut: FAT and exFAT only know the old way, which refuses read-only files; clear the attribute if that bites.
        FILE_DISPOSITION_INFO old = {TRUE};
        if ((code == ERROR_INVALID_PARAMETER || code == ERROR_INVALID_FUNCTION || code == ERROR_NOT_SUPPORTED)) {
            code = SetFileInformationByHandle(h, FileDispositionInfo, &old, sizeof old) ? 0 : GetLastError();
        }
    }
    return code;
}

// Drops one use of `d`. The last one deletes it, unless something is left in it, and lets go of its parent.
static void release(Walk *w, Dir *d) {
    while (d && !InterlockedDecrement(&d->refs)) {
        Dir *up = d->up;
        if (d->h && w->what == ERASE && !d->kept) {
            DWORD code = erase(d->h);
            if (code) {
                d->kept = 1;
                fail(w, up, d->name, d->len, code);
            }
        }
        if (d->h) CloseHandle(d->h);
        if (d->kept && up) InterlockedExchange(&up->kept, 1);
        free(d);
        if (!up) {
            AcquireSRWLockExclusive(&w->lock);
            w->finished = TRUE;
            ReleaseSRWLockExclusive(&w->lock);
            WakeAllConditionVariable(&w->wake);
        }
        d = up;
    }
}

static BOOL is(const wchar_t *name, size_t len, const wchar_t *want) {
    return len == wcslen(want) && !_wcsnicmp(name, want, len);
}

// Whether a program in this folder is running. Windows lets a folder be renamed around one, but never
// lets a running file be opened for writing. Nothing is written.
// shortcut: goes by the usual names of programs and libraries, and does not notice one whose file is
// read-only; ask Windows for the users of every file if that bites.
static BOOL running(const Dir *d, const wchar_t *name, size_t len) {
    static const wchar_t *const ENDS[] = {L".exe", L".dll", L".node", L".pyd"};
    for (size_t i = 0; i < sizeof ENDS / sizeof *ENDS; i++) {
        size_t n = wcslen(ENDS[i]);
        if (len <= n || !is(name + len - n, n, ENDS[i])) continue;
        HANDLE h;
        DWORD code = open_in(d->h, name, len, FILE_WRITE_DATA, FILE_NON_DIRECTORY_FILE, &h);
        if (!code) CloseHandle(h);
        return code == ERROR_SHARING_VIOLATION;
    }
    return FALSE;
}

static void entry(Walk *w, Dir *d, const FILE_FULL_DIR_INFO *e) {
    const wchar_t *name = e->FileName;
    size_t len = e->FileNameLength / sizeof *name;
    if (is(name, len, L".") || is(name, len, L"..")) return;
    if (w->what & FIND_REPOSITORY) {
        // A bare repository has no .git; git itself knows one by these three.
        LONG part = is(name, len, L"HEAD") ? 1 : is(name, len, L"objects") ? 2 : is(name, len, L"refs") ? 4 : 0;
        if (is(name, len, L".git") || (part && (InterlockedOr(&d->bare_git, part) | part) == 7)) InterlockedExchange(&w->found, REPOSITORY);
    }
    DWORD code;
    // For a reparse point EaSize holds the tag. Cloud folders have one too, but are no links.
    BOOL link = (e->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(e->EaSize);
    if ((e->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !link) {
        Dir *in = malloc(sizeof *in + len * sizeof *name);
        if (in) {
            *in = (Dir){.up = d, .refs = 1, .len = (uint16_t)len};
            memcpy(in->name, name, len * sizeof *name);
            InterlockedIncrement(&d->refs);
            push(w, in);
            return;
        }
        code = ERROR_NOT_ENOUGH_MEMORY;
    } else {
        if (w->what != ERASE) {
            if (!link && (w->what & FIND_RUNNING) && running(d, name, len)) {
                InterlockedExchange(&w->found, RUNNING);
                fail(w, d, name, len, ERROR_SHARING_VIOLATION);
            }
            return;
        }
        HANDLE h;
        code = open_in(d->h, name, len, DELETE, 0, &h);
        if (!code) {
            code = erase(h);
            CloseHandle(h);
        }
    }
    // Someone else deleted it first.
    if (!code || code == ERROR_FILE_NOT_FOUND) return;
    InterlockedExchange(&d->kept, 1);
    fail(w, d, name, len, code);
}

// Reads one batch of `d`, hands the rest of the listing to whoever is free, and works on the batch.
static void step(Walk *w, Dir *d, char *buf) {
    DWORD code = 0;
    if (!d->h && !w->found) {
        code = open_in(d->up->h, d->name, d->len, FILE_LIST_DIRECTORY | (w->what == ERASE ? DELETE : 0), FILE_DIRECTORY_FILE, &d->h);
        if (code) d->h = NULL;
    }
    if (!code && !w->found) {
        if (GetFileInformationByHandleEx(d->h, FileFullDirectoryInfo, buf, BATCH)) {
            InterlockedIncrement(&d->refs);
            push(w, d);
            for (char *at = buf;;) {
                FILE_FULL_DIR_INFO *e = (FILE_FULL_DIR_INFO *)at;
                entry(w, d, e);
                if (!e->NextEntryOffset) break;
                at += e->NextEntryOffset;
            }
        } else {
            code = GetLastError();
            if (code == ERROR_NO_MORE_FILES) code = 0;
        }
    }
    if (code && code != ERROR_FILE_NOT_FOUND) {
        d->kept = 1;
        fail(w, d->up, d->name, d->len, code);
    }
    release(w, d);
}

static DWORD WINAPI work(void *arg) {
    Walk *w = arg;
    char *buf = w->bufs + (InterlockedIncrement(&w->workers) - 1) * BATCH;
    for (;;) {
        AcquireSRWLockExclusive(&w->lock);
        while (!w->todo && !w->finished) SleepConditionVariableSRW(&w->wake, &w->lock, INFINITE, 0);
        Dir *d = w->todo;
        if (d) w->todo = d->next;
        ReleaseSRWLockExclusive(&w->lock);
        if (!d) return 0;
        step(w, d, buf);
    }
}

static BOOL has_id(HANDLE h, uint64_t dev, uint64_t low, uint64_t high) {
    FILE_ID_INFO id;
    uint64_t want[2] = {low, high};
    return GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id) && id.VolumeSerialNumber == dev && !memcmp(&id.FileId, want, 16);
}

// Whether `h` is open on what has this id, and found at just this path, through no link. A NULL path is any.
BOOL bloodlet_is(HANDLE h, const wchar_t *path, uint64_t dev, uint64_t low, uint64_t high) {
    if (!has_id(h, dev, low, high)) return FALSE;
    if (!path) return TRUE;
    wchar_t *real = malloc(32768 * sizeof *real);
    if (!real) return FALSE;
    DWORD n = GetFinalPathNameByHandleW(h, real, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    // Both begin with \\?\.
    BOOL same = n && n < 32768 && CompareStringOrdinal(real, -1, path, -1, TRUE) == CSTR_EQUAL;
    free(real);
    return same;
}

NTSTATUS NTAPI NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);

// Gives the folder at `path` another name where it is, if it still is the one with this id. Checked and
// renamed through one handle, so no other folder can take its place in between.
int32_t bloodlet_rename(const uint16_t *path, uint64_t dev, uint64_t low, uint64_t high, const uint16_t *name, uint32_t *code) {
    *code = 0;
    HANDLE h = CreateFileW((const wchar_t *)path, FILE_READ_ATTRIBUTES | DELETE, SHARE_ALL, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *code = GetLastError();
        return KEPT_SOME;
    }
    int32_t said = ANOTHER;
    if (bloodlet_is(h, (const wchar_t *)path, dev, low, high)) {
        size_t bytes = wcslen((const wchar_t *)name) * sizeof *name;
        FILE_RENAME_INFO *to = calloc(1, sizeof *to + bytes);
        said = to ? DONE : KEPT_SOME;
        *code = to ? 0 : ERROR_NOT_ENOUGH_MEMORY;
        if (to) {
            to->FileNameLength = (DWORD)bytes;
            memcpy(to->FileName, name, bytes);
            // Not SetFileInformationByHandle, which takes a bare name to be in the current folder.
            IO_STATUS_BLOCK io;
            NTSTATUS s = NtSetInformationFile(h, &io, to, (ULONG)(sizeof *to + bytes), 10 /* FileRenameInformation */);
            if (!NT_SUCCESS(s)) {
                *code = RtlNtStatusToDosError(s);
                said = KEPT_SOME;
            }
            free(to);
        }
    }
    CloseHandle(h);
    return said;
}

// Deletes the folder or file at `path` for good (`what` is ERASE), or looks for a git repository or a
// running program in the folder. Only if it still is the one with this id. What cannot be deleted or
// read is counted in `failed` and does not stop the rest; `first` is where the first one is, or the
// running program, and `code` its Windows error.
int32_t bloodlet_tree(const uint16_t *path, uint64_t dev, uint64_t low, uint64_t high, uint32_t what,
                      uint16_t *first, uint32_t cap, uint64_t *failed, uint32_t *code) {
    Walk w = {.what = what, .first = first, .cap = cap};
    *first = 0;
    *failed = 0;
    *code = 0;
    DWORD attrs = GetFileAttributesW((const wchar_t *)path);
    BOOL folder = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
    // Sharing nothing makes a single file that any program has open fail as in use.
    HANDLE h = CreateFileW((const wchar_t *)path, FILE_READ_ATTRIBUTES | (folder ? FILE_LIST_DIRECTORY : 0) | (what == ERASE ? DELETE : 0),
        folder ? SHARE_ALL : 0, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *failed = 1;
        *code = GetLastError();
        return KEPT_SOME;
    }
    FILE_ATTRIBUTE_TAG_INFO tag;
    if (!has_id(h, dev, low, high) ||
        !GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) || !(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != !folder ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(tag.ReparseTag))) {
        CloseHandle(h);
        return ANOTHER;
    }
    if (!folder) {
        *code = what == ERASE ? erase(h) : 0;
        *failed = *code != 0;
        CloseHandle(h);
        return *failed ? KEPT_SOME : DONE;
    }
    Dir *root = malloc(sizeof *root);
    w.bufs = malloc(MAX_THREADS * BATCH);
    if (!root || !w.bufs) {
        free(root);
        free(w.bufs);
        CloseHandle(h);
        *failed = 1;
        *code = ERROR_NOT_ENOUGH_MEMORY;
        return KEPT_SOME;
    }
    *root = (Dir){.h = h, .refs = 1};
    push(&w, root);
    HANDLE threads[MAX_THREADS];
    DWORD n = 0, cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    // The caller's thread works too, so it also gets done when no thread can be made.
    while (n + 1 < MAX_THREADS && n + 1 < cpus && (threads[n] = CreateThread(NULL, 0, work, &w, 0, NULL))) n++;
    work(&w);
    if (n) WaitForMultipleObjects(n, threads, TRUE, INFINITE);
    while (n) CloseHandle(threads[--n]);
    free(w.bufs);
    *failed = w.failed;
    *code = w.code;
    return w.found ? w.found : w.failed ? KEPT_SOME : DONE;
}
