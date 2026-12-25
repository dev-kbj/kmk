/*
 * main.c - command line interface, file helpers and process environment.
 */
#include "kmk.h"

/* ------------------------------------------------------------------ */
/* File-system helpers                                                 */
/* ------------------------------------------------------------------ */

char *kmk_read_entire_file(const char *path, size_t *out_len)
{
    HANDLE h;
    LARGE_INTEGER size;
    char *buf;
    size_t total = 0;
    DWORD saved_error = 0;
    if (out_len) *out_len = 0;
    h = CreateFileA(path, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 ||
        size.QuadPart > 256LL * 1024 * 1024) {
        saved_error = (GetLastError() == ERROR_SUCCESS) ? ERROR_FILE_TOO_LARGE
                                                       : GetLastError();
        CloseHandle(h);
        SetLastError(saved_error);
        return NULL;
    }
    buf = (char *)kmk_alloc((size_t)size.QuadPart + 1);
    while (total < (size_t)size.QuadPart) {
        DWORD got = 0;
        DWORD want = (DWORD)((size.QuadPart - (LONGLONG)total) > 0x100000
                                 ? 0x100000
                                 : (size.QuadPart - (LONGLONG)total));
        if (!ReadFile(h, buf + total, want, &got, NULL) || got == 0) {
            saved_error = GetLastError();
            free(buf);
            CloseHandle(h);
            SetLastError(saved_error ? saved_error : ERROR_READ_FAULT);
            return NULL;
        }
        total += got;
    }
    buf[total] = '\0';
    CloseHandle(h);
    if (out_len) *out_len = total;
    return buf;
}

int kmk_path_exists(const char *path)
{
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES;
}

int kmk_is_dir(const char *path)
{
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES &&
           (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

unsigned long long kmk_file_mtime(const char *path, int *exists)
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
    return v.QuadPart;
}

void kmk_normalize_slashes(char *s)
{
    for (; *s; s++)
        if (*s == '\\') *s = '/';
}

char *kmk_dirname_dup(const char *path)
{
    const char *last = NULL;
    const char *p;
    for (p = path; *p; p++)
        if (*p == '/' || *p == '\\') last = p;
    if (!last) return kmk_strdup(".");
    if (last == path) return kmk_strdup("/");
    if (last == path + 2 && path[1] == ':')
        return kmk_strndup(path, 3);
    return kmk_strndup(path, (size_t)(last - path));
}

char *kmk_basename_ptr(const char *path)
{
    const char *base = path;
    for (; *path; path++)
        if (*path == '/' || *path == '\\') base = path + 1;
    return (char *)base;
}

/*
 * Create a directory and all missing parents. Every directory actually created
 * by this call is recorded in b->created_dirs so StrictMode can remove it.
 */
int kmk_mkdir_tracked(Build *b, const char *dir)
{
    char *p = kmk_strdup(dir);
    char *clean;
    size_t i, j = 0, n;
    DWORD err = 0;
    kmk_normalize_slashes(p);
    clean = (char *)kmk_alloc(strlen(p) + 1);
    for (i = 0; p[i]; i++) {
        if (p[i] == '/' && j > 0 && clean[j - 1] == '/') continue;
        clean[j++] = p[i];
    }
    clean[j] = '\0';
    while (j > 1 && clean[j - 1] == '/') clean[--j] = '\0';
    n = strlen(clean);
    for (i = 1; i <= n; i++) {
        if (clean[i] == '/' || clean[i] == '\0') {
            char saved = clean[i];
            DWORD attr;
            clean[i] = '\0';
            if (i == 2 && clean[1] == ':') {
                clean[i] = saved;
                continue;
            }
            attr = GetFileAttributesA(clean);
            if (attr == INVALID_FILE_ATTRIBUTES) {
                if (!CreateDirectoryA(clean, NULL)) {
                    DWORD ce = GetLastError();
                    if (ce != ERROR_ALREADY_EXISTS) {
                        err = ce;
                        clean[i] = saved;
                        goto fail;
                    }
                } else {
                    EnterCriticalSection(&b->lock);
                    sv_add_unique(&b->created_dirs, clean);
                    LeaveCriticalSection(&b->lock);
                }
            } else if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                err = ERROR_DIRECTORY;
                clean[i] = saved;
                goto fail;
            }
            clean[i] = saved;
        }
    }
    free(clean);
    free(p);
    return 1;
fail:
    free(clean);
    free(p);
    SetLastError(err);
    return 0;
}

void kmk_write_stdout(const char *data, size_t len)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    while (len > 0) {
        DWORD wrote = 0;
        DWORD chunk = (DWORD)(len > 0x4000000 ? 0x4000000 : len);
        if (!WriteFile(out, data, chunk, &wrote, NULL) || wrote == 0) break;
        data += wrote;
        len -= wrote;
    }
}

/* ------------------------------------------------------------------ */
/* Environment setup: make a default MSYS2 UCRT64 installation usable  */
/* from a plain Windows shell without modifying the user's registry.   */
/* ------------------------------------------------------------------ */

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

static void setup_environment(int make_mode)
{
    char gcc[MAX_PATH];
    char path[32700];
    DWORD path_len;
    int need_gcc;
    int need_sh = 0;
    need_gcc = !(SearchPathA(NULL, "gcc.exe", NULL, MAX_PATH, gcc, NULL) > 0);
    if (make_mode) {
        char sh[MAX_PATH];
        need_sh = !(SearchPathA(NULL, "sh.exe", NULL, MAX_PATH, sh, NULL) > 0);
    }
    if (!need_gcc && !need_sh) return;
    if (!kmk_path_exists("C:\\msys64\\ucrt64\\bin\\gcc.exe") &&
        !kmk_path_exists("C:\\msys64\\usr\\bin\\sh.exe"))
        return;
    path_len = GetEnvironmentVariableA("PATH", path, (DWORD)sizeof(path));
    if (path_len == 0 || path_len >= sizeof(path) - 256) return;
    {
        StrBuf nb;
        sb_init(&nb);
        if (need_gcc && kmk_path_exists("C:\\msys64\\ucrt64\\bin\\gcc.exe") &&
            !path_contains_dir(path, "C:\\msys64\\ucrt64\\bin")) {
            sb_puts(&nb, "C:\\msys64\\ucrt64\\bin;");
        }
        if ((need_sh || need_gcc) && kmk_path_exists("C:\\msys64\\usr\\bin\\sh.exe") &&
            !path_contains_dir(path, "C:\\msys64\\usr\\bin")) {
            sb_puts(&nb, "C:\\msys64\\usr\\bin;");
        }
        sb_puts(&nb, path);
        if (nb.len > 0) SetEnvironmentVariableA("PATH", nb.data);
        sb_free(&nb);
    }
}

/* ------------------------------------------------------------------ */
/* Command line                                                        */
/* ------------------------------------------------------------------ */

static void print_usage(void)
{
    fputs(
        "kmk " KMK_VERSION " - a small native Make-like build tool\n"
        "\n"
        "Usage:\n"
        "  kmk [options]\n"
        "\n"
        "Options:\n"
        "  -Process N    run up to N compilation jobs in parallel (default 1)\n"
        "  -MakeMode     read Makefile instead of KMakeScript\n"
        "  -StrictMode   on failure remove artifacts generated by this run\n"
        "  -Target NAME  build one specific target instead of the default goal\n"
        "  -Delay MS     slow compile pacing: pause MS before each job and run\n"
        "                jobs one at a time (0..60000, default 0 = off)\n"
        "                try -Delay 800 to watch files compile one by one\n"
        "  -Refresh MS   TUI screen redraw interval only, 10..10000 (default 100);\n"
        "                this does not slow down compilation\n"
        "  -Help         show this help\n"
        "  -Version      show the version\n"
        "\n"
        "KMakeScript mode reads the extension-less file 'KMakeScript' in the\n"
        "current directory. The TUI refreshes every 0.1 seconds by default.\n",
        stdout);
}

static int parse_positive_int(const char *s, int *out)
{
    char *end = NULL;
    long v;
    if (!s || !*s) return 0;
    v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 1 || v > 128) return 0;
    *out = (int)v;
    return 1;
}

static int parse_refresh_ms(const char *s, int *out)
{
    char *end = NULL;
    long v;
    if (!s || !*s) return 0;
    v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 10 || v > 10000) return 0;
    *out = (int)v;
    return 1;
}

static int parse_delay_ms(const char *s, int *out)
{
    char *end = NULL;
    long v;
    if (!s || !*s) return 0;
    v = strtol(s, &end, 10);
    if (!end || *end != '\0' || v < 0 || v > 60000) return 0;
    *out = (int)v;
    return 1;
}

/*
 * Internal helper mode launched by the newly linked kmk.exe after a
 * successful self-rebuild. It waits for the old process (still running from
 * the renamed image) to exit, then removes that renamed old image.
 */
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

int main(int argc, char **argv)
{
    int make_mode = 0;
    int strict = 0;
    int jobs = 1;
    int refresh_ms = 100;
    int delay_ms = 0;
    const char *target_name = NULL;
    const char *script;
    int i;
    Build *b;
    char err[KMK_ERROR_MAX];
    int exit_code = 0;

    if (argc == 4 && strcmp(argv[1], "--kmk-cleanup-old") == 0)
        return cleanup_old_helper(argv[2], argv[3]);

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (_stricmp(arg, "-MakeMode") == 0) {
            make_mode = 1;
        } else if (_stricmp(arg, "-StrictMode") == 0) {
            strict = 1;
        } else if (_stricmp(arg, "-Target") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "kmk: -Target needs a target name\n");
                return 2;
            }
            target_name = argv[++i];
        } else if (_stricmp(arg, "-Process") == 0) {
            if (i + 1 >= argc || !parse_positive_int(argv[i + 1], &jobs)) {
                fprintf(stderr,
                        "kmk: -Process needs a number from 1 to 128\n");
                return 2;
            }
            i++;
        } else if (_strnicmp(arg, "-Process=", 9) == 0) {
            if (!parse_positive_int(arg + 9, &jobs)) {
                fprintf(stderr,
                        "kmk: -Process needs a number from 1 to 128\n");
                return 2;
            }
        } else if (_stricmp(arg, "-Refresh") == 0 ||
                   _stricmp(arg, "-RefreshMs") == 0) {
            if (i + 1 >= argc || !parse_refresh_ms(argv[i + 1], &refresh_ms)) {
                fprintf(stderr,
                        "kmk: -Refresh needs milliseconds from 10 to 10000\n");
                return 2;
            }
            i++;
        } else if (_strnicmp(arg, "-Refresh=", 9) == 0) {
            if (!parse_refresh_ms(arg + 9, &refresh_ms)) {
                fprintf(stderr,
                        "kmk: -Refresh needs milliseconds from 10 to 10000\n");
                return 2;
            }
        } else if (_strnicmp(arg, "-RefreshMs=", 11) == 0) {
            if (!parse_refresh_ms(arg + 11, &refresh_ms)) {
                fprintf(stderr,
                        "kmk: -Refresh needs milliseconds from 10 to 10000\n");
                return 2;
            }
        } else if (_stricmp(arg, "-Delay") == 0 ||
                   _stricmp(arg, "-DelayMs") == 0) {
            if (i + 1 >= argc || !parse_delay_ms(argv[i + 1], &delay_ms)) {
                fprintf(stderr,
                        "kmk: -Delay needs milliseconds from 0 to 60000\n");
                return 2;
            }
            i++;
        } else if (_strnicmp(arg, "-Delay=", 7) == 0) {
            if (!parse_delay_ms(arg + 7, &delay_ms)) {
                fprintf(stderr,
                        "kmk: -Delay needs milliseconds from 0 to 60000\n");
                return 2;
            }
        } else if (_strnicmp(arg, "-DelayMs=", 9) == 0) {
            if (!parse_delay_ms(arg + 9, &delay_ms)) {
                fprintf(stderr,
                        "kmk: -Delay needs milliseconds from 0 to 60000\n");
                return 2;
            }
        } else if (_stricmp(arg, "-Help") == 0 || _stricmp(arg, "--help") == 0 ||
                   _stricmp(arg, "-h") == 0 || _stricmp(arg, "/?") == 0) {
            print_usage();
            return 0;
        } else if (_stricmp(arg, "-Version") == 0 || _stricmp(arg, "--version") == 0) {
            printf("kmk %s\n", KMK_VERSION);
            return 0;
        } else {
            fprintf(stderr, "kmk: unknown option '%s' (try -Help)\n", arg);
            return 2;
        }
    }

    setup_environment(make_mode);
    script = make_mode ? "Makefile" : "KMakeScript";
    if (!kmk_path_exists(script)) {
        fprintf(stderr, "kmk: cannot find '%s' in the current directory\n", script);
        if (make_mode)
            fprintf(stderr, "kmk: -MakeMode expects a Makefile in the current directory\n");
        else
            fprintf(stderr, "kmk: create a KMakeScript (with no extension) in the current directory\n");
        return 2;
    }
    if (kmk_is_dir(script)) {
        fprintf(stderr, "kmk: '%s' is a directory\n", script);
        return 2;
    }

    b = build_new(make_mode);
    b->refresh_ms = refresh_ms;
    b->job_delay_ms = delay_ms;
    err[0] = '\0';
    if (!kmk_parse_file(b, script, err, sizeof(err))) {
        fprintf(stderr, "kmk: %s\n", err[0] ? err : "failed to parse build description");
        build_free(b);
        return 2;
    }
    if (target_name) {
        int ti = build_find_node(b, target_name);
        if (ti < 0 && make_mode)
            ti = kmk_make_ensure_target(b, target_name);
        if (ti < 0) {
            fprintf(stderr, "kmk: target '%s' is not defined\n", target_name);
            build_free(b);
            return 2;
        }
        b->default_goal = ti;
    }
    if (!build_prepare(b, err, sizeof(err))) {
        fprintf(stderr, "kmk: %s\n", err[0] ? err : "failed to prepare build");
        build_free(b);
        return 2;
    }
    if (!compile_start(b, jobs, strict)) {
        fprintf(stderr, "kmk: %s\n",
                b->error[0] ? b->error : "failed to start build");
        build_free(b);
        return 2;
    }
    tui_run(b);
    compile_wait(b);
    exit_code = b->failed ? 1 : 0;
    build_free(b);
    return exit_code;
}
