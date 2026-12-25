/*
 * compile.c - dependency graph, parallel build scheduler, process execution
 * and StrictMode cleanup.
 */
#include "kmk.h"

#define KMK_MAX_PROCESS 128
#define KMK_OUTPUT_CAP (256u * 1024u)

typedef struct CompileEngine {
    Build *b;
    int jobs;
    int strict;

    int *queue;
    int qhead;
    int qtail;
    int qcap;
    int qcount;

    CONDITION_VARIABLE cv;
    int shutdown;

    int active;
    int next_order;
    HANDLE wake;
    HANDLE *threads;
    int thread_count;

    char shell_path[KMK_PATH_MAX];
    int shell_is_sh;

    /* Per-build TMP/TEMP handed to child compilers. Some Windows setups
       deny gcc access to the account Temp folder; a project-local scratch
       directory keeps builds working without touching user settings. */
    char child_temp_dir[KMK_PATH_MAX + 64];
    int child_temp_created;

    /* Windows cannot overwrite the image of the running .exe. When a recipe
       is about to relink kmk.exe itself, the old image is renamed aside,
       the new file is linked at the original path, and the old image is
       restored on failure or removed just after this process exits. */
    char self_path[KMK_PATH_MAX];
    char self_backup[KMK_PATH_MAX + 96];
    int self_renamed;
    int self_node_idx;
} CompileEngine;

/* ================================================================== */
/* Build graph lifecycle                                               */
/* ================================================================== */

Build *build_new(int make_mode)
{
    Build *b = (Build *)kmk_alloc(sizeof(Build));
    memset(b, 0, sizeof(*b));
    InitializeCriticalSection(&b->lock);
    b->make_mode = make_mode;
    b->default_goal = -1;
    b->jobs = 1;
    b->refresh_ms = 100;
    b->job_delay_ms = 0;
    sv_init(&b->rule_names);
    sv_init(&b->rule_templates);
    sv_init(&b->created_dirs);
    sv_init(&b->strict_pre_files);
    sv_init(&b->strict_pre_dirs);
    return b;
}

void build_set_error(Build *b, const char *fmt, ...)
{
    va_list ap;
    if (!b) return;
    va_start(ap, fmt);
    vsnprintf(b->error, sizeof(b->error), fmt, ap);
    va_end(ap);
}

void build_free(Build *b)
{
    int i;
    if (!b) return;
    for (i = 0; i < b->node_count; i++) {
        Node *n = &b->nodes[i];
        free(n->name);
        sv_free(&n->deps);
        sv_free(&n->order_deps);
        free(n->command);
        free(n->stem);
        free(n->output);
    }
    free(b->nodes);
    sv_free(&b->rule_names);
    sv_free(&b->rule_templates);
    for (i = 0; i < b->macro_count; i++) {
        free(b->macros[i].name);
        free(b->macros[i].value);
    }
    free(b->macros);
    for (i = 0; i < b->pattern_count; i++) {
        sv_free(&b->patterns[i].targets);
        sv_free(&b->patterns[i].prereqs);
        sv_free(&b->patterns[i].order_prereqs);
        free(b->patterns[i].recipe);
    }
    free(b->patterns);
    for (i = 0; i < b->vpath_count; i++) {
        free(b->vpaths[i].pattern);
        sv_free(&b->vpaths[i].dirs);
    }
    free(b->vpaths);
    free(b->roots);
    sv_free(&b->created_dirs);
    sv_free(&b->strict_pre_files);
    sv_free(&b->strict_pre_dirs);
    if (b->done_event) CloseHandle(b->done_event);
    if (b->backend_thread) CloseHandle(b->backend_thread);
    DeleteCriticalSection(&b->lock);
    free(b);
}

int build_find_node(const Build *b, const char *name)
{
    int i;
    for (i = 0; i < b->node_count; i++)
        if (strcmp(b->nodes[i].name, name) == 0) return i;
    return -1;
}

int build_get_node(Build *b, const char *name)
{
    int i = build_find_node(b, name);
    Node *n;
    if (i >= 0) return i;
    if (b->node_count == b->node_cap) {
        b->node_cap = b->node_cap ? b->node_cap * 2 : 32;
        b->nodes = (Node *)kmk_realloc(b->nodes,
                                       (size_t)b->node_cap * sizeof(Node));
    }
    n = &b->nodes[b->node_count];
    memset(n, 0, sizeof(*n));
    n->name = kmk_strdup(name);
    sv_init(&n->deps);
    sv_init(&n->order_deps);
    n->state = NODE_WAITING;
    return b->node_count++;
}

int build_add_dep(Build *b, int target, const char *dep)
{
    int di;
    if (target < 0 || target >= b->node_count) return 0;
    if (!dep || !*dep) return 0;
    if (sv_find(&b->nodes[target].deps, dep) >= 0) return 1;
    di = build_get_node(b, dep);
    (void)di;
    /* build_get_node may have reallocated the node array. */
    sv_push(&b->nodes[target].deps, dep);
    return 1;
}

int build_add_order_dep(Build *b, int target, const char *dep)
{
    int di;
    if (target < 0 || target >= b->node_count) return 0;
    if (!dep || !*dep) return 0;
    if (sv_find(&b->nodes[target].order_deps, dep) >= 0) return 1;
    di = build_get_node(b, dep);
    (void)di;
    /* build_get_node may have reallocated the node array. */
    sv_push(&b->nodes[target].order_deps, dep);
    return 1;
}

int build_find_rule(const Build *b, const char *name)
{
    return sv_find(&b->rule_names, name);
}

int build_set_rule_name(Build *b, int target, const char *rule)
{
    int ri = build_find_rule(b, rule);
    if (ri < 0) return 0;
    b->nodes[target].rule_name = b->rule_names.items[ri];
    return 1;
}

void build_mark_phony(Build *b, const char *name)
{
    int i = build_get_node(b, name);
    b->nodes[i].is_phony = 1;
}

/* ================================================================== */
/* Root selection and cycle detection                                  */
/* ================================================================== */

static int prepare_dfs(Build *b, int idx, unsigned char *color)
{
    int j, pass;
    Node *n = &b->nodes[idx];
    n->reachable = 1;
    color[idx] = 1;
    for (pass = 0; pass < 2; pass++) {
        const StrVec *ds = pass ? &n->order_deps : &n->deps;
        for (j = 0; j < ds->count; j++) {
            int di = build_find_node(b, ds->items[j]);
            if (di < 0) continue;
            if (color[di] == 1) {
                build_set_error(b,
                                "dependency cycle detected: '%s' depends on '%s'",
                                n->name, b->nodes[di].name);
                return 0;
            }
            if (color[di] == 0) {
                if (!prepare_dfs(b, di, color)) return 0;
            }
        }
    }
    color[idx] = 2;
    return 1;
}

int build_prepare(Build *b, char *err, size_t errcap)
{
    unsigned char *color;
    int i, j;
    b->error[0] = '\0';
    if (b->node_count == 0) {
        build_set_error(b, "no targets were defined");
        if (err && errcap) snprintf(err, errcap, "%s", b->error);
        return 0;
    }
    free(b->roots);
    b->roots = NULL;
    b->root_count = 0;
    if (b->make_mode) {
        if (b->default_goal < 0 || b->default_goal >= b->node_count) {
            /* A file containing only pattern rules has no default goal. */
            for (i = 0; i < b->node_count; i++) {
                if (b->nodes[i].explicit_target) {
                    b->default_goal = i;
                    break;
                }
            }
        }
        if (b->default_goal < 0) {
            build_set_error(b, "Makefile has no default target");
            if (err && errcap) snprintf(err, errcap, "%s", b->error);
            return 0;
        }
        b->roots = (int *)kmk_alloc(sizeof(int));
        b->roots[0] = b->default_goal;
        b->root_count = 1;
    } else if (b->default_goal >= 0 && b->default_goal < b->node_count) {
        /* An explicit -Target selection in KMakeScript mode. */
        b->roots = (int *)kmk_alloc(sizeof(int));
        b->roots[0] = b->default_goal;
        b->root_count = 1;
    } else {
        unsigned char *has_dependent =
            (unsigned char *)kmk_alloc((size_t)b->node_count);
        memset(has_dependent, 0, (size_t)b->node_count);
        for (i = 0; i < b->node_count; i++) {
            for (j = 0; j < b->nodes[i].deps.count; j++) {
                int di = build_find_node(b, b->nodes[i].deps.items[j]);
                if (di >= 0) has_dependent[di] = 1;
            }
            for (j = 0; j < b->nodes[i].order_deps.count; j++) {
                int di = build_find_node(b, b->nodes[i].order_deps.items[j]);
                if (di >= 0) has_dependent[di] = 1;
            }
        }
        for (i = 0; i < b->node_count; i++) {
            if (b->nodes[i].explicit_target && !has_dependent[i]) {
                b->roots = (int *)kmk_realloc(
                    b->roots, (size_t)(b->root_count + 1) * sizeof(int));
                b->roots[b->root_count++] = i;
            }
        }
        free(has_dependent);
        if (b->root_count == 0) {
            build_set_error(b,
                            "no root target found (the dependency graph is cyclic?)");
            if (err && errcap) snprintf(err, errcap, "%s", b->error);
            return 0;
        }
    }
    color = (unsigned char *)kmk_alloc((size_t)b->node_count);
    memset(color, 0, (size_t)b->node_count);
    for (i = 0; i < b->root_count; i++) {
        if (!prepare_dfs(b, b->roots[i], color)) {
            free(color);
            if (err && errcap) snprintf(err, errcap, "%s", b->error);
            return 0;
        }
    }
    free(color);
    return 1;
}

/* ================================================================== */
/* Shell resolution and command construction                           */
/* ================================================================== */

static void lowercase_copy(char *dst, size_t cap, const char *src)
{
    size_t i;
    for (i = 0; i + 1 < cap && src[i]; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

static int looks_like_sh(const char *path)
{
    char low[KMK_PATH_MAX];
    const char *base;
    lowercase_copy(low, sizeof(low), path);
    base = kmk_basename_ptr(low);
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
        if (kmk_path_exists(name)) {
            DWORD got = GetFullPathNameA(name, (DWORD)outcap, out, NULL);
            return got > 0 && got < outcap;
        }
    }
    n = SearchPathA(NULL, name, NULL, (DWORD)outcap, out, NULL);
    return n > 0 && n < outcap;
}

/* MSYS2's runtime can be unavailable under restricted tokens (it fails to
   create its signal pipe / shared memory). Probe it before choosing POSIX
   mode; if the probe fails, cmd.exe still executes native compiler commands
   perfectly well. */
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
    if (resolve_program("sh.exe", out, outcap)) return 1;
    if (kmk_path_exists("C:\\msys64\\usr\\bin\\sh.exe")) {
        snprintf(out, outcap, "%s", "C:\\msys64\\usr\\bin\\sh.exe");
        return 1;
    }
    {
        const char *root = getenv("MSYS2_ROOT");
        if (root && *root) {
            char probe[KMK_PATH_MAX];
            snprintf(probe, sizeof(probe), "%s\\usr\\bin\\sh.exe", root);
            if (kmk_path_exists(probe)) {
                snprintf(out, outcap, "%s", probe);
                return 1;
            }
        }
    }
    return 0;
}

static void resolve_shell(CompileEngine *eng)
{
    const char *forced = getenv("KMK_SHELL");
    char found[KMK_PATH_MAX];
    char comspec[KMK_PATH_MAX];
    char *make_shell = NULL;
    eng->shell_is_sh = 0;
    eng->shell_path[0] = '\0';
    if (forced && *forced) {
        if (resolve_program(forced, found, sizeof(found))) {
            snprintf(eng->shell_path, sizeof(eng->shell_path), "%s", found);
            eng->shell_is_sh = looks_like_sh(found);
            return;
        }
    }
    if (eng->b->make_mode) {
        make_shell = kmk_make_expand_variable(eng->b, "SHELL");
        if (make_shell) {
            char *v = kmk_trim(make_shell);
            char low[KMK_PATH_MAX];
            lowercase_copy(low, sizeof(low), v);
            if (strstr(low, "cmd") != NULL) {
                free(make_shell);
                goto use_cmd;
            }
            if (strstr(low, "sh") != NULL || strchr(v, '/') || strchr(v, '\\')) {
                char candidate[KMK_PATH_MAX];
                if (resolve_program(v, candidate, sizeof(candidate)) &&
                    looks_like_sh(candidate)) {
                    if (probe_sh(candidate)) {
                        snprintf(eng->shell_path, sizeof(eng->shell_path), "%s",
                                 candidate);
                        eng->shell_is_sh = 1;
                        free(make_shell);
                        return;
                    }
                }
                if (find_sh_candidate(found, sizeof(found)) && probe_sh(found)) {
                    snprintf(eng->shell_path, sizeof(eng->shell_path), "%s", found);
                    eng->shell_is_sh = 1;
                    free(make_shell);
                    return;
                }
            }
            free(make_shell);
        }
        /* Prefer a working POSIX shell for GNU Make compatibility. If MSYS2
           is unavailable under the current security token, fall back to cmd. */
        if (find_sh_candidate(found, sizeof(found)) && probe_sh(found)) {
            snprintf(eng->shell_path, sizeof(eng->shell_path), "%s", found);
            eng->shell_is_sh = 1;
            return;
        }
    }
use_cmd:
    if (!GetEnvironmentVariableA("ComSpec", comspec, sizeof(comspec)) ||
        !*comspec)
        snprintf(comspec, sizeof(comspec), "C:\\Windows\\System32\\cmd.exe");
    snprintf(eng->shell_path, sizeof(eng->shell_path), "%s", comspec);
    eng->shell_is_sh = 0;
}

static char *build_command_line(CompileEngine *eng, const char *command)
{
    StrBuf b;
    sb_init(&b);
    if (eng->shell_is_sh) {
        const char *p;
        sb_printf(&b, "\"%s\" -c \"", eng->shell_path);
        /* Quote for the Windows command-line parser (the C runtime rules
           used by MSYS2's sh.exe), not for a second POSIX shell: sh receives
           this text as argv[2] and must see the original script verbatim. */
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
                    for (k = 0; k < backslashes * 2 + 1; k++)
                        sb_putc(&b, '\\');
                    sb_putc(&b, '"');
                    backslashes = 0;
                    p++;
                    continue;
                }
                while (backslashes > 0) {
                    sb_putc(&b, '\\');
                    backslashes--;
                }
                sb_putc(&b, *p++);
            }
            while (backslashes-- > 0) {
                sb_putc(&b, '\\');
                sb_putc(&b, '\\');
            }
        }
        sb_putc(&b, '"');
    } else {
        const char *p;
        int last_was_sep = 1;
        sb_printf(&b, "\"%s\" /D /S /C \"", eng->shell_path);
        for (p = command; *p; p++) {
            if (*p == '\r') continue;
            if (*p == '\n') {
                while (b.len > 0 && b.data[b.len - 1] == ' ')
                    b.data[--b.len] = '\0';
                if (!last_was_sep && b.len > 0) {
                    sb_puts(&b, " && ");
                    last_was_sep = 1;
                }
                continue;
            }
            sb_putc(&b, *p);
            if (!isspace((unsigned char)*p)) last_was_sep = 0;
        }
        sb_putc(&b, '"');
    }
    return sb_detach(&b);
}

/* ================================================================== */
/* Child process execution with merged stdout/stderr capture           */
/* ================================================================== */

typedef struct ExecResult {
    int exit_code;
    int started;
    char *output;
    size_t output_len;
    int truncated;
} ExecResult;

static void append_capture(StrBuf *out, const char *chunk, size_t n,
                           int *truncated)
{
    size_t room;
    if (out->len >= KMK_OUTPUT_CAP) {
        if (n > 0) *truncated = 1;
        return;
    }
    room = KMK_OUTPUT_CAP - out->len;
    if (n > room) {
        n = room;
        *truncated = 1;
    }
    sb_putn(out, chunk, n);
}

static void drain_pipe(HANDLE pipe, StrBuf *out, int *truncated)
{
    char chunk[4096];
    for (;;) {
        DWORD avail = 0;
        DWORD got = 0;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL) || avail == 0)
            break;
        if (!ReadFile(pipe, chunk, (DWORD)(avail < sizeof(chunk) ? avail : sizeof(chunk)),
                      &got, NULL) ||
            got == 0)
            break;
        append_capture(out, chunk, got, truncated);
    }
}

static ExecResult run_process(CompileEngine *eng, const char *cmdline)
{
    ExecResult res;
    SECURITY_ATTRIBUTES sa;
    HANDLE pipe_r = NULL, pipe_w = NULL;
    HANDLE nul = INVALID_HANDLE_VALUE;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    StrBuf out;
    char *mutable_cmd;
    memset(&res, 0, sizeof(res));
    res.exit_code = -1;
    sb_init(&out);
    if (!cmdline || !*cmdline) {
        res.output = kmk_strdup("empty command\n");
        res.output_len = strlen(res.output);
        return res;
    }
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&pipe_r, &pipe_w, &sa, 0)) {
        res.output = kmk_strdup("kmk: CreatePipe failed\n");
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
    mutable_cmd = kmk_strdup(cmdline);
    if (!CreateProcessA(eng->shell_path, mutable_cmd, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        DWORD e = GetLastError();
        sb_printf(&out, "kmk: could not start shell '%s' (error %lu)\n",
                  eng->shell_path, (unsigned long)e);
        res.output = sb_detach(&out);
        res.output_len = strlen(res.output);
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
        DWORD avail = 0;
        DWORD waitres;
        drain_pipe(pipe_r, &out, &res.truncated);
        waitres = WaitForSingleObject(pi.hProcess, 25);
        if (waitres == WAIT_OBJECT_0) {
            drain_pipe(pipe_r, &out, &res.truncated);
            break;
        }
        if (waitres == WAIT_FAILED) break;
        (void)avail;
    }
    {
        DWORD code = 0;
        if (GetExitCodeProcess(pi.hProcess, &code)) {
            res.exit_code = (int)code;
        }
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(pipe_r);
    res.output = sb_detach(&out);
    res.output_len = res.output ? strlen(res.output) : 0;
    return res;
}

/* ================================================================== */
/* Runtime snapshots and up-to-date test                              */
/* ================================================================== */

/*
 * MinGW gcc adds ".exe" when told "-o name" without an extension. GNU Make
 * on Windows treats such a file as the target "name" for timestamp/existence
 * checks; mirror that behavior in MakeMode.
 */
static const char *node_artifact_path(Build *b, const char *name, char *alias,
                                      size_t alias_cap)
{
    if (kmk_path_exists(name)) return name;
    if (b->make_mode) {
        const char *base = kmk_basename_ptr(name);
        if (strchr(base, '.') == NULL) {
            snprintf(alias, alias_cap, "%s.exe", name);
            if (kmk_path_exists(alias)) return alias;
        }
    }
    return NULL;
}

static void snapshot_node(Build *b, Node *n)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    char alias[KMK_PATH_MAX];
    const char *actual;
    n->touched = 0;
    actual = node_artifact_path(b, n->name, alias, sizeof(alias));
    if (actual && GetFileAttributesExA(actual, GetFileExInfoStandard, &fad)) {
        n->existed_before = 1;
        n->mtime_before.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        n->mtime_before.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        n->size_before = fad.nFileSizeLow;
    } else {
        n->existed_before = 0;
        n->mtime_before.QuadPart = 0;
        n->size_before = 0;
    }
}

static int file_changed_since(Build *b, Node *n)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    ULARGE_INTEGER tm;
    char alias[KMK_PATH_MAX];
    const char *actual = node_artifact_path(b, n->name, alias, sizeof(alias));
    if (!actual || !GetFileAttributesExA(actual, GetFileExInfoStandard, &fad))
        return 0;
    tm.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    tm.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    if (!n->existed_before) return 1;
    if (tm.QuadPart != n->mtime_before.QuadPart) return 1;
    if (fad.nFileSizeLow != n->size_before) return 1;
    return 0;
}

static int node_needs_build(Build *b, Node *n)
{
    int exists = 0;
    unsigned long long tm;
    int i;
    char alias[KMK_PATH_MAX];
    const char *actual;
    if (n->is_phony) return 1;
    actual = node_artifact_path(b, n->name, alias, sizeof(alias));
    tm = kmk_file_mtime(actual ? actual : n->name, &exists);
    if (!exists) return 1;
    for (i = 0; i < n->deps.count; i++) {
        int di = build_find_node(b, n->deps.items[i]);
        int dexists = 0;
        unsigned long long dtm;
        char dalias[KMK_PATH_MAX];
        const char *dactual;
        if (di < 0) continue;
        if (b->nodes[di].was_updated) return 1;
        dactual = node_artifact_path(b, n->deps.items[i], dalias,
                                     sizeof(dalias));
        dtm = kmk_file_mtime(dactual ? dactual : n->deps.items[i], &dexists);
        if (!dexists && b->nodes[di].was_run) return 1;
        if (dexists && dtm > tm) return 1;
    }
    return 0;
}

/* ================================================================== */
/* StrictMode cleanup                                                  */
/* ================================================================== */

static int delete_tree_count(const char *path, int *files, int *dirs)
{
    char pattern[KMK_PATH_MAX];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int ok = 1;
    snprintf(pattern, sizeof(pattern), "%s/*", path);
    h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char child[KMK_PATH_MAX];
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
                continue;
            snprintf(child, sizeof(child), "%s/%s", path, fd.cFileName);
            SetFileAttributesA(child, FILE_ATTRIBUTE_NORMAL);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!delete_tree_count(child, files, dirs)) ok = 0;
            } else {
                if (DeleteFileA(child)) (*files)++;
                else ok = 0;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    if (RemoveDirectoryA(path)) {
        (*dirs)++;
        return ok;
    }
    return 0;
}

/*
 * Give child processes a scratch TEMP/TMP inside the project for this build.
 * This avoids Windows accounts where gcc is denied access to the shared
 * %LOCALAPPDATA%\Temp folder (for example under restrictive sandboxes or
 * endpoint policies). The directory is unique per run and removed when the
 * compile backend shuts down.
 */
static void prepare_child_temp(CompileEngine *eng)
{
    char cwd[KMK_PATH_MAX];
    char dir[KMK_PATH_MAX + 64];
    char full[KMK_PATH_MAX + 64];
    unsigned long pid = (unsigned long)GetCurrentProcessId();
    unsigned long tick = (unsigned long)GetTickCount();
    int attempt;
    eng->child_temp_created = 0;
    eng->child_temp_dir[0] = '\0';
    if (!GetCurrentDirectoryA(sizeof(cwd), cwd)) return;
    for (attempt = 0; attempt < 8; attempt++) {
        if (attempt == 0)
            snprintf(dir, sizeof(dir), "%s\\.kmk-tmp-%lu-%lu", cwd, pid, tick);
        else
            snprintf(dir, sizeof(dir), "%s\\.kmk-tmp-%lu-%lu-%d", cwd, pid,
                     tick, attempt);
        if (CreateDirectoryA(dir, NULL)) {
            DWORD got = GetFullPathNameA(dir, (DWORD)sizeof(full), full, NULL);
            if (got == 0 || got >= KMK_PATH_MAX) {
                RemoveDirectoryA(dir);
                return;
            }
            snprintf(eng->child_temp_dir, sizeof(eng->child_temp_dir), "%s", full);
            eng->child_temp_created = 1;
            SetEnvironmentVariableA("TEMP", full);
            SetEnvironmentVariableA("TMP", full);
            SetEnvironmentVariableA("TMPDIR", full);
            return;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return;
    }
}

static void cleanup_child_temp(CompileEngine *eng)
{
    int files = 0, dirs = 0;
    if (!eng->child_temp_created) return;
    delete_tree_count(eng->child_temp_dir, &files, &dirs);
    eng->child_temp_created = 0;
}

static void rollback_self_replacement(CompileEngine *eng)
{
    Build *b = eng->b;
    if (!eng->self_renamed) return;
    /* Remove a failed/partial link result, then put the old, working image
       back at its original path. The current process keeps running from the
       renamed image until it exits. */
    SetFileAttributesA(eng->self_path, FILE_ATTRIBUTE_NORMAL);
    DeleteFileA(eng->self_path);
    if (MoveFileExA(eng->self_backup, eng->self_path, MOVEFILE_REPLACE_EXISTING)) {
        if (eng->self_node_idx >= 0 && eng->self_node_idx < b->node_count) {
            EnterCriticalSection(&b->lock);
            b->nodes[eng->self_node_idx].touched = 0;
            LeaveCriticalSection(&b->lock);
        }
        eng->self_renamed = 0;
    }
}

/*
 * Success: the new kmk.exe is already at self_path. Ask that new executable
 * (via a tiny internal mode handled in main.c) to wait for this process to
 * exit and then delete the renamed old image.
 */
static void commit_self_replacement(CompileEngine *eng)
{
    char cmdline[KMK_PATH_MAX * 2 + 256];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    int len;
    if (!eng->self_renamed) return;
    if (!kmk_path_exists(eng->self_path)) {
        rollback_self_replacement(eng);
        return;
    }
    len = snprintf(cmdline, sizeof(cmdline),
                   "\"%s\" --kmk-cleanup-old %lu \"%s\"",
                   eng->self_path, (unsigned long)GetCurrentProcessId(),
                   eng->self_backup);
    if (len > 0 && (size_t)len < sizeof(cmdline)) {
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        memset(&pi, 0, sizeof(pi));
        if (CreateProcessA(eng->self_path, cmdline, NULL, NULL, FALSE,
                           CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            eng->self_renamed = 0;
            return;
        }
    }
    /* Last-resort fallback if the helper could not start. */
    if (MoveFileExA(eng->self_backup, NULL, MOVEFILE_DELAY_UNTIL_REBOOT))
        eng->self_renamed = 0;
}

static int cmp_path_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void strict_scan_dir(const char *absdir, const char *reldir,
                            StrVec *files, StrVec *dirs)
{
    char pattern[KMK_PATH_MAX];
    char child_abs[KMK_PATH_MAX];
    char child_rel[KMK_PATH_MAX];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pattern, sizeof(pattern), "%s\\*", absdir);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            continue;
        if (reldir[0])
            snprintf(child_rel, sizeof(child_rel), "%s/%s", reldir, fd.cFileName);
        else
            snprintf(child_rel, sizeof(child_rel), "%s", fd.cFileName);
        snprintf(child_abs, sizeof(child_abs), "%s\\%s", absdir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            sv_push(dirs, child_rel);
            /* Never follow junctions/symlinks: they could loop or escape. */
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                strict_scan_dir(child_abs, child_rel, files, dirs);
        } else {
            sv_push(files, child_rel);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static void strict_take_snapshot(Build *b)
{
    char cwd[KMK_PATH_MAX];
    if (b->strict_snapshot_taken) return;
    if (!GetCurrentDirectoryA(sizeof(cwd), cwd)) {
        b->strict_snapshot_taken = 1;
        return;
    }
    strict_scan_dir(cwd, "", &b->strict_pre_files, &b->strict_pre_dirs);
    if (b->strict_pre_files.count > 1)
        qsort(b->strict_pre_files.items, (size_t)b->strict_pre_files.count,
              sizeof(char *), cmp_path_ptr);
    if (b->strict_pre_dirs.count > 1)
        qsort(b->strict_pre_dirs.items, (size_t)b->strict_pre_dirs.count,
              sizeof(char *), cmp_path_ptr);
    b->strict_snapshot_taken = 1;
}

static int strvec_sorted_has(const StrVec *v, const char *s)
{
    return bsearch(&s, v->items, (size_t)v->count, sizeof(char *),
                   cmp_path_ptr) != NULL;
}

static void strict_cleanup_new_tree(Build *b, int *files, int *dirs)
{
    char cwd[KMK_PATH_MAX];
    StrVec now_files, now_dirs;
    int i;
    int *order;
    if (!b->strict_snapshot_taken) return;
    if (!GetCurrentDirectoryA(sizeof(cwd), cwd)) return;
    sv_init(&now_files);
    sv_init(&now_dirs);
    strict_scan_dir(cwd, "", &now_files, &now_dirs);
    for (i = 0; i < now_files.count; i++) {
        if (!strvec_sorted_has(&b->strict_pre_files, now_files.items[i])) {
            SetFileAttributesA(now_files.items[i], FILE_ATTRIBUTE_NORMAL);
            if (DeleteFileA(now_files.items[i])) (*files)++;
        }
    }
    order = (int *)kmk_alloc((size_t)(now_dirs.count ? now_dirs.count : 1) *
                             sizeof(int));
    for (i = 0; i < now_dirs.count; i++) order[i] = i;
    for (i = 0; i < now_dirs.count; i++) {
        int j;
        for (j = i + 1; j < now_dirs.count; j++) {
            if (strlen(now_dirs.items[order[j]]) >
                strlen(now_dirs.items[order[i]])) {
                int tmp = order[i];
                order[i] = order[j];
                order[j] = tmp;
            }
        }
    }
    for (i = 0; i < now_dirs.count; i++) {
        const char *d = now_dirs.items[order[i]];
        if (!strvec_sorted_has(&b->strict_pre_dirs, d)) {
            SetFileAttributesA(d, FILE_ATTRIBUTE_NORMAL);
            if (RemoveDirectoryA(d)) (*dirs)++;
        }
    }
    free(order);
    sv_free(&now_files);
    sv_free(&now_dirs);
}

static void cleanup_strict(Build *b)
{
    int files = 0, dirs = 0;
    int i, j, n = b->created_dirs.count;
    for (i = 0; i < b->node_count; i++) {
        Node *nd = &b->nodes[i];
        char alias[KMK_PATH_MAX];
        const char *actual;
        if (!nd->was_run || !nd->touched) continue;
        actual = node_artifact_path(b, nd->name, alias, sizeof(alias));
        if (!actual) continue;
        SetFileAttributesA(actual, FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileA(actual)) files++;
    }
    /* Deepest directories first. */
    if (n > 0) {
        int *order = (int *)kmk_alloc((size_t)n * sizeof(int));
        for (i = 0; i < n; i++) order[i] = i;
        for (i = 0; i < n; i++) {
            for (j = i + 1; j < n; j++) {
                if (strlen(b->created_dirs.items[order[j]]) >
                    strlen(b->created_dirs.items[order[i]])) {
                    int tmp = order[i];
                    order[i] = order[j];
                    order[j] = tmp;
                }
            }
        }
        for (i = 0; i < n; i++) {
            const char *d = b->created_dirs.items[order[i]];
            DWORD attr = GetFileAttributesA(d);
            if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
                continue;
            delete_tree_count(d, &files, &dirs);
        }
        free(order);
    }
    strict_cleanup_new_tree(b, &files, &dirs);
    EnterCriticalSection(&b->lock);
    b->cleanup_files = files;
    b->cleanup_dirs = dirs;
    LeaveCriticalSection(&b->lock);
}

/* ================================================================== */
/* Workers and scheduler                                               */
/* ================================================================== */

static void queue_push_locked(CompileEngine *eng, int node)
{
    eng->queue[eng->qtail] = node;
    eng->qtail = (eng->qtail + 1) % eng->qcap;
    eng->qcount++;
}

static int queue_pop_locked(CompileEngine *eng)
{
    int v = eng->queue[eng->qhead];
    eng->qhead = (eng->qhead + 1) % eng->qcap;
    eng->qcount--;
    return v;
}

static void init_self_path(CompileEngine *eng)
{
    DWORD n = GetModuleFileNameA(NULL, eng->self_path, KMK_PATH_MAX);
    if (n == 0 || n >= KMK_PATH_MAX) {
        eng->self_path[0] = '\0';
        return;
    }
    {
        char full[KMK_PATH_MAX];
        DWORD g = GetFullPathNameA(eng->self_path, KMK_PATH_MAX, full, NULL);
        if (g > 0 && g < KMK_PATH_MAX)
            snprintf(eng->self_path, sizeof(eng->self_path), "%s", full);
    }
}

/*
 * Called from a worker just before executing a recipe. If the recipe's target
 * is this very executable, move the running image out of the way so the
 * linker can create the new kmk.exe at the expected path.
 */
static void prepare_self_replacement(CompileEngine *eng, int node_idx,
                                     const char *target)
{
    Build *b = eng->b;
    char full[KMK_PATH_MAX];
    char backup[KMK_PATH_MAX + 96];
    DWORD g;
    int len;
    if (!eng->self_path[0] || eng->self_renamed) return;
    g = GetFullPathNameA(target, KMK_PATH_MAX, full, NULL);
    if (g == 0 || g >= KMK_PATH_MAX) return;
    if (_stricmp(full, eng->self_path) != 0) return;
    len = snprintf(backup, sizeof(backup), "%s.kmk-old-%lu-%lu",
                   eng->self_path, (unsigned long)GetCurrentProcessId(),
                   (unsigned long)GetTickCount());
    if (len <= 0 || (size_t)len >= sizeof(backup)) return;
    EnterCriticalSection(&b->lock);
    if (!eng->self_renamed) {
        if (MoveFileExA(eng->self_path, backup, 0)) {
            snprintf(eng->self_backup, sizeof(eng->self_backup), "%s", backup);
            eng->self_renamed = 1;
            eng->self_node_idx = node_idx;
        }
    }
    LeaveCriticalSection(&b->lock);
}

static void run_node_job(CompileEngine *eng, int idx)
{
    Build *b = eng->b;
    char *cmd = NULL;
    char *target = NULL;
    char *dir = NULL;
    int mk_ok = 1;
    int exit_code = -1;
    int changed = 0;
    ExecResult er;
    StrBuf combined;
    int truncated = 0;
    memset(&er, 0, sizeof(er));
    sb_init(&combined);

    EnterCriticalSection(&b->lock);
    cmd = kmk_strdup(b->nodes[idx].command ? b->nodes[idx].command : "");
    target = kmk_strdup(b->nodes[idx].name);
    LeaveCriticalSection(&b->lock);

    prepare_self_replacement(eng, idx, target);

    /* Compile pacing: the target is already RUNNING (green) here. Holding it
       for the configured interval lets the eye follow one file at a time. */
    if (b->job_delay_ms > 0)
        Sleep((DWORD)b->job_delay_ms);

    dir = kmk_dirname_dup(target);
    if (strcmp(dir, ".") != 0 && strcmp(dir, "/") != 0 &&
        strcmp(dir, "\\") != 0) {
        if (!kmk_mkdir_tracked(b, dir)) {
            mk_ok = 0;
        }
    }
    if (!mk_ok) {
        StrBuf eb;
        sb_init(&eb);
        sb_printf(&eb, "kmk: cannot create output directory '%s' (error %lu)\n",
                  dir, (unsigned long)GetLastError());
        er.exit_code = -1;
        er.started = 0;
        er.output = sb_detach(&eb);
        er.output_len = strlen(er.output);
    } else if (b->make_mode) {
        /*
         * GNU make runs every recipe line in its own shell. Do the same so a
         * failing line stops the recipe (even without `set -e`), while a line
         * with the '-' modifier is allowed to fail and execution continues.
         *
         * lang.c marks ignored lines with a leading \x01 byte.
         */
        const char *p = cmd;
        int any_started = 0;
        exit_code = 0;
        while (p && *p) {
            const char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            char *one;
            char *q;
            int line_ignore = 0;
            if (llen > 0 && p[llen - 1] == '\r') llen--;
            one = kmk_strndup(p, llen);
            q = one;
            if (*q == '\x01') {
                line_ignore = 1;
                q++;
            }
            {
                char *t = q;
                while (*t == ' ' || *t == '\t') t++;
                if (*t) {
                    char *cmdline = build_command_line(eng, q);
                    ExecResult r = run_process(eng, cmdline);
                    free(cmdline);
                    if (r.output && r.output_len)
                        append_capture(&combined, r.output, r.output_len, &truncated);
                    if (r.truncated) truncated = 1;
                    free(r.output);
                    if (r.started) any_started = 1;
                    if ((!r.started || r.exit_code != 0) && !line_ignore) {
                        exit_code = r.started ? r.exit_code : -1;
                        free(one);
                        break;
                    }
                }
            }
            free(one);
            if (!nl) break;
            p = nl + 1;
        }
        er.started = any_started;
        er.exit_code = exit_code;
        er.output = sb_detach(&combined);
        er.output_len = er.output ? strlen(er.output) : 0;
        er.truncated = truncated;
    } else {
        char *cmdline = build_command_line(eng, cmd);
        er = run_process(eng, cmdline);
        exit_code = er.exit_code;
        free(cmdline);
        sb_free(&combined);
    }
    free(dir);
    free(cmd);

    changed = file_changed_since(b, &b->nodes[idx]);

    EnterCriticalSection(&b->lock);
    {
        Node *n = &b->nodes[idx];
        n->output = er.output;
        n->output_len = er.output_len;
        n->output_truncated = er.truncated;
        n->exit_code = exit_code;
        n->end_tick = GetTickCount();
        n->touched = changed;
        if (exit_code == 0 && er.started) {
            n->state = NODE_DONE;
            n->was_updated = 1;
        } else {
            n->state = NODE_FAILED;
            n->was_updated = 0;
            b->failed = 1;
            b->cancelled = 1;
        }
        eng->active--;
    }
    LeaveCriticalSection(&b->lock);
    SetEvent(eng->wake);
    free(target);
}

static DWORD WINAPI worker_main(LPVOID param)
{
    CompileEngine *eng = (CompileEngine *)param;
    Build *b = eng->b;
    for (;;) {
        int idx;
        EnterCriticalSection(&b->lock);
        while (eng->qcount == 0 && !eng->shutdown)
            SleepConditionVariableCS(&eng->cv, &b->lock, INFINITE);
        if (eng->qcount == 0 && eng->shutdown) {
            LeaveCriticalSection(&b->lock);
            break;
        }
        idx = queue_pop_locked(eng);
        LeaveCriticalSection(&b->lock);
        run_node_job(eng, idx);
    }
    return 0;
}

static void mark_scheduler_failure(Build *b, Node *n, const char *msg)
{
    if (!msg) msg = "kmk: build failed\n";
    n->state = NODE_FAILED;
    n->exit_code = -1;
    n->was_updated = 0;
    n->output = kmk_strdup(msg);
    n->output_len = strlen(msg);
    b->failed = 1;
    b->cancelled = 1;
}

static void backend_finish_empty(CompileEngine *eng)
{
    Build *b = eng->b;
    EnterCriticalSection(&b->lock);
    {
        int i;
        for (i = 0; i < b->node_count; i++) {
            if (b->nodes[i].reachable && b->nodes[i].state == NODE_WAITING) {
                b->nodes[i].state = NODE_FAILED;
                if (!b->nodes[i].output) {
                    b->nodes[i].output = kmk_strdup(
                        "kmk: no worker thread could be created\n");
                    b->nodes[i].output_len = strlen(b->nodes[i].output);
                }
            }
        }
        b->failed = 1;
    }
    b->finished = 1;
    b->end_tick = GetTickCount();
    LeaveCriticalSection(&b->lock);
    SetEvent(b->done_event);
}

static DWORD WINAPI backend_main(LPVOID param)
{
    Build *b = (Build *)param;
    CompileEngine *eng = (CompileEngine *)b->engine;
    int i, j;

    eng->threads = (HANDLE *)kmk_alloc((size_t)eng->jobs * sizeof(HANDLE));
    for (i = 0; i < eng->jobs; i++) {
        HANDLE h = CreateThread(NULL, 0, worker_main, eng, 0, NULL);
        if (!h) break;
        eng->threads[eng->thread_count++] = h;
    }
    eng->jobs = eng->thread_count;
    if (eng->thread_count == 0) {
        backend_finish_empty(eng);
        cleanup_child_temp(eng);
        free(eng->threads);
        free(eng->queue);
        if (eng->wake) CloseHandle(eng->wake);
        free(eng);
        b->engine = NULL;
        return 0;
    }

    for (;;) {
        int progress = 0;
        int waiting = 0;
        int active;
        EnterCriticalSection(&b->lock);
        if (!b->cancelled) {
            for (i = 0; i < b->node_count; i++) {
                Node *n = &b->nodes[i];
                int any_fail = 0, all_done = 1;
                int dep_pass;
                if (!n->reachable || n->state != NODE_WAITING) continue;
                for (dep_pass = 0; dep_pass < 2 && !any_fail; dep_pass++) {
                    const StrVec *dsv = dep_pass ? &n->order_deps : &n->deps;
                    for (j = 0; j < dsv->count; j++) {
                        int di = build_find_node(b, dsv->items[j]);
                        NodeState ds;
                        if (di < 0) continue;
                        ds = b->nodes[di].state;
                        if (ds == NODE_FAILED || ds == NODE_BLOCKED) {
                            any_fail = 1;
                            break;
                        }
                        if (ds != NODE_DONE) all_done = 0;
                    }
                }
                if (any_fail) {
                    n->state = NODE_BLOCKED;
                    n->was_updated = 0;
                    progress = 1;
                    continue;
                }
                if (!all_done) continue;
                if (!n->has_recipe) {
                    if (n->deps.count == 0 && n->order_deps.count == 0) {
                        if (n->is_phony || n->explicit_target) {
                            n->state = NODE_DONE;
                            n->was_updated = 1;
                            progress = 1;
                        } else {
                            int exists = 0;
                            kmk_file_mtime(n->name, &exists);
                            if (exists) {
                                n->state = NODE_DONE;
                                n->was_updated = 0;
                                progress = 1;
                            } else {
                                StrBuf eb;
                                sb_init(&eb);
                                sb_printf(&eb,
                                          "No rule to make target '%s' (file not found)\n",
                                          n->name);
                                mark_scheduler_failure(b, n, eb.data);
                                sb_free(&eb);
                                progress = 1;
                                break;
                            }
                        }
                    } else {
                        int upd = n->is_phony ? 1 : 0;
                        for (j = 0; j < n->deps.count; j++) {
                            int di = build_find_node(b, n->deps.items[j]);
                            if (di >= 0 && b->nodes[di].was_updated) upd = 1;
                        }
                        n->state = NODE_DONE;
                        n->was_updated = upd;
                        progress = 1;
                    }
                    continue;
                }
                if (!node_needs_build(b, n)) {
                    n->state = NODE_DONE;
                    n->was_updated = 0;
                    progress = 1;
                    continue;
                }
                if (eng->active >= eng->jobs) continue;
                if (b->make_mode) {
                    char *cmd = kmk_make_expand_recipe(b, n);
                    if (!cmd) {
                        StrBuf eb;
                        sb_init(&eb);
                        sb_printf(&eb, "kmk: %s\n",
                                  b->error[0] ? b->error : "recipe expansion failed");
                        mark_scheduler_failure(b, n, eb.data);
                        sb_free(&eb);
                        progress = 1;
                        break;
                    }
                    free(n->command);
                    n->command = cmd;
                }
                /* Strip trailing newlines; they only separate recipe lines. */
                if (n->command) {
                    size_t cl = strlen(n->command);
                    while (cl > 0 &&
                           (n->command[cl - 1] == '\n' ||
                            n->command[cl - 1] == '\r'))
                        n->command[--cl] = '\0';
                }
                if (!n->command || !*n->command) {
                    mark_scheduler_failure(b, n,
                                           "kmk: empty command generated for target\n");
                    progress = 1;
                    break;
                }
                snapshot_node(b, n);
                n->state = NODE_RUNNING;
                n->was_run = 1;
                n->exit_code = 0;
                n->order = ++eng->next_order;
                n->start_tick = GetTickCount();
                eng->active++;
                queue_push_locked(eng, i);
                WakeConditionVariable(&eng->cv);
                progress = 1;
            }
        }
        if (b->cancelled) {
            for (i = 0; i < b->node_count; i++) {
                if (b->nodes[i].reachable &&
                    b->nodes[i].state == NODE_WAITING) {
                    b->nodes[i].state = NODE_BLOCKED;
                    b->nodes[i].was_updated = 0;
                    progress = 1;
                }
            }
        }
        active = eng->active;
        for (i = 0; i < b->node_count; i++)
            if (b->nodes[i].reachable &&
                b->nodes[i].state == NODE_WAITING)
                waiting++;
        if (active == 0 && (waiting == 0 || b->cancelled)) {
            LeaveCriticalSection(&b->lock);
            break;
        }
        LeaveCriticalSection(&b->lock);
        if (!progress) WaitForSingleObject(eng->wake, 100);
    }

    EnterCriticalSection(&b->lock);
    eng->shutdown = 1;
    WakeAllConditionVariable(&eng->cv);
    LeaveCriticalSection(&b->lock);
    WaitForMultipleObjects((DWORD)eng->thread_count, eng->threads, TRUE, INFINITE);
    for (i = 0; i < eng->thread_count; i++) CloseHandle(eng->threads[i]);

    /* Remove compiler scratch files before StrictMode compares snapshots. */
    cleanup_child_temp(eng);
    /* If this run renamed its own running image, restore it before the
       StrictMode snapshot cleanup can see the relocated backup. */
    if (b->failed) rollback_self_replacement(eng);
    if (b->failed && eng->strict) cleanup_strict(b);
    if (!b->failed) commit_self_replacement(eng);

    EnterCriticalSection(&b->lock);
    b->finished = 1;
    b->end_tick = GetTickCount();
    LeaveCriticalSection(&b->lock);
    SetEvent(b->done_event);

    free(eng->threads);
    free(eng->queue);
    if (eng->wake) CloseHandle(eng->wake);
    free(eng);
    b->engine = NULL;
    return 0;
}

int compile_start(Build *b, int jobs, int strict)
{
    CompileEngine *eng;
    int i;
    if (b->started) return 0;
    if (jobs < 1) jobs = 1;
    if (jobs > KMK_MAX_PROCESS) jobs = KMK_MAX_PROCESS;
    /* Pacing is intentionally serial: a build configured with a visible
       per-job delay should show exactly one green task at a time, even if
       -Process N was also supplied. */
    if (b->job_delay_ms > 0) jobs = 1;
    b->jobs = jobs;
    b->strict = strict;
    b->failed = 0;
    b->cancelled = 0;
    b->interrupted = 0;
    b->finished = 0;
    b->cleanup_files = 0;
    b->cleanup_dirs = 0;
    b->error[0] = '\0';
    b->start_tick = GetTickCount();
    if (strict) strict_take_snapshot(b);
    for (i = 0; i < b->node_count; i++) {
        Node *n = &b->nodes[i];
        n->state = NODE_WAITING;
        n->was_run = 0;
        n->was_updated = 0;
        n->exit_code = 0;
        n->order = 0;
        n->start_tick = 0;
        n->end_tick = 0;
        free(n->output);
        n->output = NULL;
        n->output_len = 0;
        n->output_truncated = 0;
        n->touched = 0;
    }
    eng = (CompileEngine *)kmk_alloc(sizeof(CompileEngine));
    memset(eng, 0, sizeof(*eng));
    eng->b = b;
    eng->jobs = jobs;
    eng->strict = strict;
    eng->qcap = jobs + 1;
    eng->queue = (int *)kmk_alloc((size_t)eng->qcap * sizeof(int));
    InitializeConditionVariable(&eng->cv);
    eng->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    init_self_path(eng);
    eng->self_node_idx = -1;
    prepare_child_temp(eng);
    resolve_shell(eng);
    b->engine = eng;
    b->done_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    b->started = 1;
    b->backend_thread = CreateThread(NULL, 0, backend_main, b, 0, NULL);
    if (!b->backend_thread) {
        build_set_error(b, "could not create build thread");
        b->finished = 1;
        b->failed = 1;
        SetEvent(b->done_event);
        b->engine = NULL;
        cleanup_child_temp(eng);
        if (eng->wake) CloseHandle(eng->wake);
        free(eng->queue);
        free(eng);
        return 0;
    }
    return 1;
}

void compile_wait(Build *b)
{
    if (b->backend_thread) {
        WaitForSingleObject(b->backend_thread, INFINITE);
        CloseHandle(b->backend_thread);
        b->backend_thread = NULL;
    }
}
