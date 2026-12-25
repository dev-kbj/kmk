/*
 * backend_win32.c - Windows implementation of the kmk backend contract.
 *
 * All Win32-specific locks, threads, process I/O, filesystem, console and
 * self-replacement logic live here. The core files include only backend.h
 * and remain independent of this implementation.
 */
#include "backend.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define KMK_OUTPUT_CAP (256u * 1024u)

/* Values loaded from the first kmk.conf found in cwd, then exe directory. */
static int cfg_loaded;
static char cfg_path_prepend[32700];
static char cfg_shell[KMK_PATH_MAX];
static char cfg_msys_root[KMK_PATH_MAX - 32];

static void *b_alloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("kmk: out of memory\n", stderr);
        ExitProcess(2);
    }
    return p;
}

/* ================================================================== */
/* Locks, condition variables, events, threads                         */
/* ================================================================== */

typedef struct WinLock {
    CRITICAL_SECTION cs;
} WinLock;

int kmk_lock_init(KmkLock *lock)
{
    WinLock *w = (WinLock *)b_alloc(sizeof(WinLock));
    InitializeCriticalSection(&w->cs);
    lock->impl = w;
    return 1;
}

void kmk_lock_destroy(KmkLock *lock)
{
    if (!lock || !lock->impl) return;
    DeleteCriticalSection(&((WinLock *)lock->impl)->cs);
    free(lock->impl);
    lock->impl = NULL;
}

void kmk_lock_acquire(KmkLock *lock)
{
    EnterCriticalSection(&((WinLock *)lock->impl)->cs);
}

void kmk_lock_release(KmkLock *lock)
{
    LeaveCriticalSection(&((WinLock *)lock->impl)->cs);
}

typedef struct WinCond {
    CONDITION_VARIABLE cv;
} WinCond;

int kmk_cond_init(KmkCond *cond)
{
    WinCond *w = (WinCond *)b_alloc(sizeof(WinCond));
    InitializeConditionVariable(&w->cv);
    cond->impl = w;
    return 1;
}

void kmk_cond_destroy(KmkCond *cond)
{
    if (!cond || !cond->impl) return;
    free(cond->impl);
    cond->impl = NULL;
}

void kmk_cond_wait(KmkCond *cond, KmkLock *lock, unsigned timeout_ms)
{
    DWORD wait = timeout_ms == KMK_WAIT_INFINITE ? INFINITE : (DWORD)timeout_ms;
    SleepConditionVariableCS(&((WinCond *)cond->impl)->cv,
                             &((WinLock *)lock->impl)->cs, wait);
}

void kmk_cond_wake(KmkCond *cond)
{
    WakeConditionVariable(&((WinCond *)cond->impl)->cv);
}

void kmk_cond_wake_all(KmkCond *cond)
{
    WakeAllConditionVariable(&((WinCond *)cond->impl)->cv);
}

struct KmkEvent {
    HANDLE handle;
};

KmkEvent *kmk_event_create(int manual_reset, int initial_state)
{
    KmkEvent *e = (KmkEvent *)b_alloc(sizeof(KmkEvent));
    e->handle = CreateEventA(NULL, manual_reset ? TRUE : FALSE,
                            initial_state ? TRUE : FALSE, NULL);
    if (!e->handle) {
        free(e);
        return NULL;
    }
    return e;
}

void kmk_event_destroy(KmkEvent *event)
{
    if (!event) return;
    CloseHandle(event->handle);
    free(event);
}

void kmk_event_set(KmkEvent *event)
{
    if (event) SetEvent(event->handle);
}

int kmk_event_wait(KmkEvent *event, unsigned timeout_ms)
{
    DWORD wait = timeout_ms == KMK_WAIT_INFINITE ? INFINITE : (DWORD)timeout_ms;
    if (!event) return 0;
    return WaitForSingleObject(event->handle, wait) == WAIT_OBJECT_0;
}

struct KmkThread {
    HANDLE handle;
    KmkThreadFn fn;
    void *arg;
};

struct KmkSem {
    HANDLE handle;
};

KmkSem *kmk_sem_create(const char *name, unsigned initial, unsigned max)
{
    KmkSem *s = (KmkSem *)b_alloc(sizeof(KmkSem));
    s->handle = CreateSemaphoreA(NULL, (LONG)initial, (LONG)max, name);
    if (!s->handle) { free(s); return NULL; }
    return s;
}

KmkSem *kmk_sem_open(const char *name)
{
    KmkSem *s = (KmkSem *)b_alloc(sizeof(KmkSem));
    s->handle = OpenSemaphoreA(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, name);
    if (!s->handle) { free(s); return NULL; }
    return s;
}

int kmk_sem_acquire(KmkSem *sem, unsigned timeout_ms)
{
    DWORD wait = timeout_ms == KMK_WAIT_INFINITE ? INFINITE : (DWORD)timeout_ms;
    return sem && WaitForSingleObject(sem->handle, wait) == WAIT_OBJECT_0;
}

void kmk_sem_release(KmkSem *sem)
{
    if (sem) ReleaseSemaphore(sem->handle, 1, NULL);
}

void kmk_sem_close(KmkSem *sem)
{
    if (!sem) return;
    CloseHandle(sem->handle);
    free(sem);
}

static DWORD WINAPI thread_trampoline(LPVOID param)
{
    KmkThread *t = (KmkThread *)param;
    return (DWORD)t->fn(t->arg);
}

KmkThread *kmk_thread_start(KmkThreadFn fn, void *arg)
{
    KmkThread *t = (KmkThread *)b_alloc(sizeof(KmkThread));
    t->fn = fn;
    t->arg = arg;
    t->handle = CreateThread(NULL, 0, thread_trampoline, t, 0, NULL);
    if (!t->handle) {
        free(t);
        return NULL;
    }
    return t;
}

int kmk_thread_join(KmkThread *thread)
{
    if (!thread) return 0;
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
    free(thread);
    return 1;
}

uint64_t kmk_os_monotonic_ms(void)
{
    return (uint64_t)GetTickCount64();
}

void kmk_os_sleep_ms(unsigned ms)
{
    Sleep((DWORD)ms);
}

unsigned long kmk_os_process_id(void)
{
    return (unsigned long)GetCurrentProcessId();
}

unsigned long kmk_os_last_error(void)
{
    return (unsigned long)GetLastError();
}

/* ================================================================== */
/* Filesystem                                                          */
/* ================================================================== */

int kmk_os_path_exists(const char *path)
{
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

int kmk_os_path_is_dir(const char *path)
{
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES &&
           (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

uint64_t kmk_os_file_mtime(const char *path, int *exists)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    ULARGE_INTEGER v;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        if (exists) *exists = 0;
        return 0;
    }
    if (exists) *exists = 1;
    v.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    v.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    return (uint64_t)v.QuadPart;
}

uint64_t kmk_os_file_size(const char *path, int *exists)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        if (exists) *exists = 0;
        return 0;
    }
    if (exists) *exists = 1;
    return ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
}

int kmk_os_read_entire_file(const char *path, char **data, size_t *len)
{
    HANDLE h;
    LARGE_INTEGER size;
    char *buf;
    size_t total = 0;
    if (data) *data = NULL;
    if (len) *len = 0;
    h = CreateFileA(path, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 ||
        size.QuadPart > 256LL * 1024 * 1024) {
        DWORD e = GetLastError();
        CloseHandle(h);
        SetLastError(e ? e : ERROR_FILE_TOO_LARGE);
        return 0;
    }
    buf = (char *)b_alloc((size_t)size.QuadPart + 1);
    while (total < (size_t)size.QuadPart) {
        DWORD got = 0;
        DWORD want = (DWORD)((size.QuadPart - (LONGLONG)total) > 0x100000
                                 ? 0x100000
                                 : (size.QuadPart - (LONGLONG)total));
        if (!ReadFile(h, buf + total, want, &got, NULL) || got == 0) {
            DWORD e = GetLastError();
            free(buf);
            CloseHandle(h);
            SetLastError(e ? e : ERROR_READ_FAULT);
            return 0;
        }
        total += got;
    }
    buf[total] = '\0';
    CloseHandle(h);
    if (data) *data = buf;
    else free(buf);
    if (len) *len = total;
    return 1;
}

int kmk_os_mkdir_one(const char *path)
{
    if (CreateDirectoryA(path, NULL)) return 1;
    {
        DWORD e = GetLastError();
        if (e == ERROR_ALREADY_EXISTS && kmk_os_path_is_dir(path)) {
            SetLastError(ERROR_ALREADY_EXISTS);
            return 0;
        }
        SetLastError(e);
        return -1;
    }
}

int kmk_os_remove_dir(const char *path)
{
    return RemoveDirectoryA(path) ? 1 : 0;
}

int kmk_os_delete_file(const char *path)
{
    return DeleteFileA(path) ? 1 : 0;
}

int kmk_os_move_file(const char *from, const char *to, int replace_existing)
{
    return MoveFileExA(from, to,
                      replace_existing ? MOVEFILE_REPLACE_EXISTING : 0) ? 1 : 0;
}

int kmk_os_set_normal_attr(const char *path)
{
    return SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL) ? 1 : 0;
}

int kmk_os_get_cwd(char *buf, size_t cap)
{
    DWORD n;
    if (!cap) return 0;
    n = GetCurrentDirectoryA((DWORD)cap, buf);
    return n > 0 && n < cap;
}

int kmk_os_chdir(const char *path)
{
    return SetCurrentDirectoryA(path) ? 1 : 0;
}

int kmk_os_full_path(const char *path, char *buf, size_t cap)
{
    DWORD n;
    if (!cap) return 0;
    n = GetFullPathNameA(path, (DWORD)cap, buf, NULL);
    return n > 0 && n < cap;
}

int kmk_os_get_module_path(char *buf, size_t cap)
{
    DWORD n;
    if (!cap) return 0;
    n = GetModuleFileNameA(NULL, buf, (DWORD)cap);
    return n > 0 && n < cap;
}

int kmk_os_setenv(const char *name, const char *value)
{
    return SetEnvironmentVariableA(name, value) ? 1 : 0;
}

struct KmkDirIter {
    HANDLE handle;
    WIN32_FIND_DATAA data;
    int first;
};

KmkDirIter *kmk_os_dir_open(const char *pattern)
{
    KmkDirIter *it = (KmkDirIter *)b_alloc(sizeof(KmkDirIter));
    it->handle = FindFirstFileA(pattern, &it->data);
    if (it->handle == INVALID_HANDLE_VALUE) {
        free(it);
        return NULL;
    }
    it->first = 1;
    return it;
}

int kmk_os_dir_next(KmkDirIter *it, KmkDirEntry *entry)
{
    if (!it) return 0;
    if (!it->first) {
        if (!FindNextFileA(it->handle, &it->data)) return 0;
    }
    it->first = 0;
    snprintf(entry->name, sizeof(entry->name), "%s", it->data.cFileName);
    entry->is_dir = (it->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    entry->is_reparse =
        (it->data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    entry->size = ((uint64_t)it->data.nFileSizeHigh << 32) |
                  (uint64_t)it->data.nFileSizeLow;
    return 1;
}

void kmk_os_dir_close(KmkDirIter *it)
{
    if (!it) return;
    FindClose(it->handle);
    free(it);
}

FILE *kmk_os_popen(const char *command, const char *mode)
{
    return _popen(command, mode);
}

int kmk_os_pclose(FILE *pipe)
{
    return _pclose(pipe);
}

static char *cfg_trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return s;
}

static void cfg_load_once(void)
{
    char cwd[KMK_PATH_MAX], exe[KMK_PATH_MAX], cand[KMK_PATH_MAX + 32];
    char *data = NULL;
    size_t len = 0;
    if (cfg_loaded) return;
    cfg_loaded = 1;
    cfg_path_prepend[0] = cfg_shell[0] = cfg_msys_root[0] = '\0';
    if (kmk_os_get_cwd(cwd, sizeof(cwd))) {
        snprintf(cand, sizeof(cand), "%s\\kmk.conf", cwd);
        if (kmk_os_read_entire_file(cand, &data, &len)) goto parse;
    }
    if (kmk_os_get_module_path(exe, sizeof(exe))) {
        char *p = strrchr(exe, '\\');
        if (p) *p = '\0';
        snprintf(cand, sizeof(cand), "%s\\kmk.conf", exe);
        if (kmk_os_read_entire_file(cand, &data, &len)) goto parse;
    }
    return;
parse:
    {
        char *p = data;
        while (p && *p) {
            char *line = p;
            char *key, *val, *eq;
            while (*p && *p != '\n') p++;
            if (*p) *p++ = '\0';
            line = cfg_trim(line);
            if (!*line || *line == '#') continue;
            eq = strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            key = cfg_trim(line);
            val = cfg_trim(eq + 1);
            if ((*val == '"' || *val == '\'') && strlen(val) >= 2 &&
                val[strlen(val) - 1] == *val) {
                val[strlen(val) - 1] = '\0';
                val++;
            }
            if (_stricmp(key, "path_prepend") == 0)
                snprintf(cfg_path_prepend, sizeof(cfg_path_prepend), "%s", val);
            else if (_stricmp(key, "shell") == 0)
                snprintf(cfg_shell, sizeof(cfg_shell), "%s", val);
            else if (_stricmp(key, "msys2_root") == 0)
                snprintf(cfg_msys_root, sizeof(cfg_msys_root), "%s", val);
        }
    }
    free(data);
}

/* ================================================================== */
/* Shell selection and command execution                               */
/* ================================================================== */

static void lower_copy(char *dst, size_t cap, const char *src)
{
    size_t i;
    for (i = 0; i + 1 < cap && src[i]; i++)
        dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

static int looks_like_sh(const char *path)
{
    char low[KMK_PATH_MAX];
    const char *base;
    lower_copy(low, sizeof(low), path);
    base = low;
    {
        const char *p;
        for (p = low; *p; p++)
            if (*p == '/' || *p == '\\') base = p + 1;
    }
    return strcmp(base, "sh") == 0 || strcmp(base, "sh.exe") == 0 ||
           strcmp(base, "bash") == 0 || strcmp(base, "bash.exe") == 0 ||
           strcmp(base, "dash") == 0 || strcmp(base, "dash.exe") == 0 ||
           strcmp(base, "ash") == 0 || strcmp(base, "ash.exe") == 0 ||
           strcmp(base, "zsh") == 0 || strcmp(base, "zsh.exe") == 0;
}

static int resolve_program(const char *name, char *out, size_t outcap)
{
    DWORD n;
    if (strchr(name, '\\') || strchr(name, '/')) {
        if (kmk_os_path_exists(name)) {
            DWORD got = GetFullPathNameA(name, (DWORD)outcap, out, NULL);
            return got > 0 && got < outcap;
        }
    }
    n = SearchPathA(NULL, name, NULL, (DWORD)outcap, out, NULL);
    return n > 0 && n < outcap;
}

static int probe_sh(const char *path)
{
    char cmdline[KMK_PATH_MAX + 40];
    SECURITY_ATTRIBUTES sa;
    HANDLE nul;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    int ok = 0;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                      FILE_ATTRIBUTE_NORMAL, NULL);
    snprintf(cmdline, sizeof(cmdline), "\"%s\" -c \"exit 0\"", path);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (nul != INVALID_HANDLE_VALUE) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = nul;
        si.hStdOutput = nul;
        si.hStdError = nul;
    }
    memset(&pi, 0, sizeof(pi));
    if (CreateProcessA(path, cmdline, NULL, NULL,
                       nul != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, NULL,
                       NULL, &si, &pi)) {
        DWORD w = WaitForSingleObject(pi.hProcess, 5000);
        if (w == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
        if (GetExitCodeProcess(pi.hProcess, &code) && code == 0) ok = 1;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    return ok;
}

static int find_sh_candidate(char *out, size_t outcap)
{
    cfg_load_once();
    if (resolve_program("sh.exe", out, outcap)) return 1;
    if (cfg_msys_root[0]) {
        char probe[KMK_PATH_MAX];
        snprintf(probe, sizeof(probe), "%s\\usr\\bin\\sh.exe", cfg_msys_root);
        if (kmk_os_path_exists(probe)) {
            snprintf(out, outcap, "%s", probe);
            return 1;
        }
    }
    return 0;
}

int kmk_os_resolve_shell(KmkShell *shell, int make_mode,
                         const char *requested_shell)
{
    const char *forced;
    char found[KMK_PATH_MAX];
    char comspec[KMK_PATH_MAX];
    cfg_load_once();
    forced = getenv("KMK_SHELL");
    shell->path[0] = '\0';
    shell->is_sh = 0;
    if (cfg_shell[0] && resolve_program(cfg_shell, found, sizeof(found))) {
        snprintf(shell->path, sizeof(shell->path), "%s", found);
        shell->is_sh = looks_like_sh(found);
        return 1;
    }
    if (forced && *forced) {
        if (resolve_program(forced, found, sizeof(found))) {
            snprintf(shell->path, sizeof(shell->path), "%s", found);
            shell->is_sh = looks_like_sh(found);
            return 1;
        }
    }
    if (make_mode) {
        if (requested_shell) {
            char *copy = _strdup(requested_shell);
            char *v = copy ? copy : (char *)"";
            while (*v && isspace((unsigned char)*v)) v++;
            {
                size_t n = strlen(v);
                while (n > 0 && isspace((unsigned char)v[n - 1])) v[--n] = '\0';
            }
            if (*v) {
                char low[KMK_PATH_MAX];
                lower_copy(low, sizeof(low), v);
                if (strstr(low, "cmd") != NULL) {
                    free(copy);
                    goto use_cmd;
                }
                if (strstr(low, "sh") != NULL || strchr(v, '/') ||
                    strchr(v, '\\')) {
                    char candidate[KMK_PATH_MAX];
                    if (resolve_program(v, candidate, sizeof(candidate)) &&
                        looks_like_sh(candidate) && probe_sh(candidate)) {
                        snprintf(shell->path, sizeof(shell->path), "%s", candidate);
                        shell->is_sh = 1;
                        free(copy);
                        return 1;
                    }
                    if (find_sh_candidate(found, sizeof(found)) && probe_sh(found)) {
                        snprintf(shell->path, sizeof(shell->path), "%s", found);
                        shell->is_sh = 1;
                        free(copy);
                        return 1;
                    }
                }
            }
            free(copy);
        }
        if (find_sh_candidate(found, sizeof(found)) && probe_sh(found)) {
            snprintf(shell->path, sizeof(shell->path), "%s", found);
            shell->is_sh = 1;
            return 1;
        }
    }
use_cmd:
    if (!GetEnvironmentVariableA("ComSpec", comspec, sizeof(comspec)) || !*comspec) {
        if (!resolve_program("cmd.exe", comspec, sizeof(comspec)))
            snprintf(comspec, sizeof(comspec), "cmd.exe");
    }
    snprintf(shell->path, sizeof(shell->path), "%s", comspec);
    shell->is_sh = 0;
    return 1;
}

static char *build_command_line(const KmkShell *shell, const char *command)
{
    size_t cap = strlen(command) * 2 + strlen(shell->path) + 128;
    char *out = (char *)b_alloc(cap);
    size_t len = 0;
    if (shell->is_sh) {
        const char *p;
        len += (size_t)snprintf(out + len, cap - len, "\"%s\" -c \"", shell->path);
        p = command;
        {
            int backslashes = 0;
            while (*p) {
                if (*p == '\\') {
                    backslashes++;
                    p++;
                    continue;
                }
                if (*p == '"') {
                    int k;
                    for (k = 0; k < backslashes * 2 + 1 && len + 1 < cap; k++)
                        out[len++] = '\\';
                    if (len + 1 < cap) out[len++] = '"';
                    backslashes = 0;
                    p++;
                    continue;
                }
                while (backslashes > 0 && len + 1 < cap) {
                    out[len++] = '\\';
                    backslashes--;
                }
                if (len + 1 < cap) out[len++] = *p++;
            }
            while (backslashes-- > 0 && len + 2 < cap) {
                out[len++] = '\\';
                out[len++] = '\\';
            }
        }
        if (len + 1 < cap) out[len++] = '"';
    } else {
        const char *p;
        int last_was_sep = 1;
        len += (size_t)snprintf(out + len, cap - len, "\"%s\" /D /S /C \"",
                                shell->path);
        for (p = command; *p && len + 8 < cap; p++) {
            if (*p == '\r') continue;
            if (*p == '\n') {
                while (len > 0 && out[len - 1] == ' ') len--;
                if (!last_was_sep && len > 0) {
                    memcpy(out + len, " && ", 4);
                    len += 4;
                    last_was_sep = 1;
                }
                continue;
            }
            out[len++] = *p;
            if (!isspace((unsigned char)*p)) last_was_sep = 0;
        }
        if (len + 1 < cap) out[len++] = '"';
    }
    out[len] = '\0';
    return out;
}

typedef struct BStr {
    char *data;
    size_t len;
    size_t cap;
} BStr;

static void bstr_put(BStr *b, const char *data, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->len + n + 1) cap *= 2;
        b->data = (char *)realloc(b->data, cap);
        if (!b->data) {
            fputs("kmk: out of memory\n", stderr);
            ExitProcess(2);
        }
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void capture_append(BStr *out, const char *data, size_t n, int *truncated)
{
    if (out->len >= KMK_OUTPUT_CAP) {
        if (n) *truncated = 1;
        return;
    }
    if (n > KMK_OUTPUT_CAP - out->len) {
        n = KMK_OUTPUT_CAP - out->len;
        *truncated = 1;
    }
    bstr_put(out, data, n);
}

static void drain_pipe(HANDLE pipe, BStr *out, int *truncated)
{
    char chunk[4096];
    for (;;) {
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL) || avail == 0)
            break;
        if (!ReadFile(pipe, chunk,
                      (DWORD)(avail < sizeof(chunk) ? avail : sizeof(chunk)),
                      &got, NULL) ||
            got == 0)
            break;
        capture_append(out, chunk, got, truncated);
    }
}

KmkProcessResult kmk_os_run_shell(const KmkShell *shell, const char *command)
{
    KmkProcessResult res;
    SECURITY_ATTRIBUTES sa;
    HANDLE pipe_r = NULL, pipe_w = NULL;
    HANDLE nul = INVALID_HANDLE_VALUE;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    BStr out;
    char *mutable_cmd;
    char *cmdline;
    memset(&res, 0, sizeof(res));
    res.exit_code = -1;
    memset(&out, 0, sizeof(out));
    if (!command || !*command) {
        res.output = _strdup("empty command\n");
        res.output_len = res.output ? strlen(res.output) : 0;
        return res;
    }
    cmdline = build_command_line(shell, command);
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&pipe_r, &pipe_w, &sa, 0)) {
        free(cmdline);
        res.output = _strdup("kmk: CreatePipe failed\n");
        res.output_len = strlen(res.output);
        return res;
    }
    SetHandleInformation(pipe_r, HANDLE_FLAG_INHERIT, 0);
    nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = pipe_w;
    si.hStdError = pipe_w;
    memset(&pi, 0, sizeof(pi));
    mutable_cmd = _strdup(cmdline);
    free(cmdline);
    if (!CreateProcessA(shell->path, mutable_cmd, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        DWORD e = GetLastError();
        char msg[KMK_PATH_MAX + 128];
        snprintf(msg, sizeof(msg),
                 "kmk: could not start shell '%s' (error %lu)\n",
                 shell->path, (unsigned long)e);
        res.output = _strdup(msg);
        res.output_len = res.output ? strlen(res.output) : 0;
        free(mutable_cmd);
        CloseHandle(pipe_r);
        CloseHandle(pipe_w);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        return res;
    }
    res.started = 1;
    free(mutable_cmd);
    CloseHandle(pipe_w);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    for (;;) {
        DWORD waitres;
        drain_pipe(pipe_r, &out, &res.truncated);
        waitres = WaitForSingleObject(pi.hProcess, 25);
        if (waitres == WAIT_OBJECT_0) {
            drain_pipe(pipe_r, &out, &res.truncated);
            break;
        }
        if (waitres == WAIT_FAILED) break;
    }
    {
        DWORD code = 0;
        if (GetExitCodeProcess(pi.hProcess, &code)) res.exit_code = (int)code;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(pipe_r);
    res.output = out.data ? out.data : _strdup("");
    res.output_len = res.output ? strlen(res.output) : 0;
    return res;
}

void kmk_process_result_free(KmkProcessResult *result)
{
    if (!result) return;
    free(result->output);
    result->output = NULL;
    result->output_len = 0;
}

/* ================================================================== */
/* Terminal                                                            */
/* ================================================================== */

typedef struct WinConsole {
    HANDLE out;
    DWORD old_mode;
    UINT old_cp;
} WinConsole;

int kmk_console_open(KmkConsole *console)
{
    HANDLE out;
    DWORD mode;
    console->impl = NULL;
    console->native = 0;
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(out, &mode)) return 0;
    {
        DWORD want = mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                     ENABLE_PROCESSED_OUTPUT;
        if (!SetConsoleMode(out, want)) return 0;
    }
    {
        WinConsole *wc = (WinConsole *)b_alloc(sizeof(WinConsole));
        wc->out = out;
        wc->old_mode = mode;
        wc->old_cp = GetConsoleOutputCP();
        console->impl = wc;
        console->native = 1;
        SetConsoleOutputCP(CP_UTF8);
    }
    return 1;
}

int kmk_console_size(KmkConsole *console, int *cols, int *rows)
{
    CONSOLE_SCREEN_BUFFER_INFO ci;
    WinConsole *wc = (WinConsole *)console->impl;
    if (!console->native || !wc) return 0;
    if (!GetConsoleScreenBufferInfo(wc->out, &ci)) return 0;
    *cols = ci.srWindow.Right - ci.srWindow.Left + 1;
    *rows = ci.srWindow.Bottom - ci.srWindow.Top + 1;
    if (*cols < 5) *cols = 5;
    if (*rows < 3) *rows = 3;
    return 1;
}

void kmk_console_restore(KmkConsole *console)
{
    WinConsole *wc = (WinConsole *)console->impl;
    if (wc) {
        SetConsoleMode(wc->out, wc->old_mode);
        SetConsoleOutputCP(wc->old_cp);
        free(wc);
    }
    console->impl = NULL;
    console->native = 0;
}

int kmk_os_write_stdout(const char *data, size_t len)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    while (len > 0) {
        DWORD wrote = 0;
        DWORD chunk = (DWORD)(len > 0x4000000 ? 0x4000000 : len);
        if (!WriteFile(out, data, chunk, &wrote, NULL) || wrote == 0) return 0;
        data += wrote;
        len -= wrote;
    }
    return 1;
}

/* ================================================================== */
/* Windows self-replacement / housekeeping helpers                    */
/* ================================================================== */

static int cleanup_old_helper(const char *pid_text, const char *backup_path)
{
    DWORD pid = (DWORD)strtoul(pid_text, NULL, 10);
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
    int attempt;
    if (parent) {
        WaitForSingleObject(parent, 30000);
        CloseHandle(parent);
    }
    for (attempt = 0; attempt < 100; attempt++) {
        SetFileAttributesA(backup_path, FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileA(backup_path)) return 0;
        {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return 0;
        }
        Sleep(100);
    }
    return 1;
}

int kmk_os_internal_mode(int argc, char **argv, int *exit_code)
{
    if (argc == 4 && strcmp(argv[1], "--kmk-cleanup-old") == 0) {
        *exit_code = cleanup_old_helper(argv[2], argv[3]);
        return 1;
    }
    return 0;
}

int kmk_os_finish_self_replace(const char *new_exe, const char *backup)
{
    char cmdline[KMK_PATH_MAX * 2 + 256];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    int len = snprintf(cmdline, sizeof(cmdline),
                       "\"%s\" --kmk-cleanup-old %lu \"%s\"",
                       new_exe, (unsigned long)GetCurrentProcessId(), backup);
    if (len > 0 && (size_t)len < sizeof(cmdline)) {
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        memset(&pi, 0, sizeof(pi));
        if (CreateProcessA(new_exe, cmdline, NULL, NULL, FALSE,
                           CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return 1;
        }
    }
    if (MoveFileExA(backup, NULL, MOVEFILE_DELAY_UNTIL_REBOOT)) return 1;
    return 0;
}

static int path_contains_dir(const char *path, const char *dir)
{
    size_t dlen = strlen(dir);
    const char *p = path;
    while (p && *p) {
        const char *semi = strchr(p, ';');
        size_t len = semi ? (size_t)(semi - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\\' || p[len - 1] == '/')) len--;
        if (_strnicmp(p, dir, len) == 0 && dlen == len) return 1;
        p = semi ? semi + 1 : NULL;
    }
    return 0;
}

void kmk_os_prepare_environment(int make_mode)
{
    char path[32700];
    char prefix[32700];
    size_t plen = 0;
    DWORD path_len;
    const char *raw;
    const char *p;
    (void)make_mode;
    cfg_load_once();
    raw = cfg_path_prepend;
    if (!raw || !*raw) return;
    path_len = GetEnvironmentVariableA("PATH", path, (DWORD)sizeof(path));
    if (path_len == 0 || path_len >= sizeof(path)) return;
    p = raw;
    while (*p) {
        const char *start;
        const char *end;
        char dir[KMK_PATH_MAX];
        size_t len;
        while (*p == ';' || isspace((unsigned char)*p)) p++;
        start = p;
        while (*p && *p != ';') p++;
        end = p;
        while (end > start && isspace((unsigned char)end[-1])) end--;
        if (end - start >= 2 &&
            ((*start == '"' && end[-1] == '"') ||
             (*start == '\'' && end[-1] == '\''))) {
            start++;
            end--;
        }
        len = (size_t)(end - start);
        if (len == 0 || len >= sizeof(dir) || plen + len + 2 >= sizeof(prefix))
            continue;
        memcpy(dir, start, len);
        dir[len] = '\0';
        if (!kmk_os_path_is_dir(dir) || path_contains_dir(path, dir)) continue;
        memcpy(prefix + plen, dir, len);
        plen += len;
        prefix[plen++] = ';';
    }
    if (plen > 0) {
        char *combined = (char *)b_alloc(plen + strlen(path) + 1);
        memcpy(combined, prefix, plen);
        strcpy(combined + plen, path);
        SetEnvironmentVariableA("PATH", combined);
        free(combined);
    }
}
