#ifndef KMK_H
#define KMK_H

/*
 * kmk - a small make-like build tool with pluggable platform backends.
 *
 * The implementation is deliberately split into four translation units:
 *   lang.c    - KMakeScript parser/interpreter and Makefile front-end
 *   compile.c - dependency graph, scheduler, workers and artifact cleanup
 *   tui.c     - the live tree renderer
 *   main.c    - command line, shared containers and file helpers
 *
 * Platform-specific code lives behind backend.h (currently backend_win32.c).
 */

#include "backend.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define KMK_VERSION "1.0.0"
#define KMK_ERROR_MAX 2048

/* ASCII-only case-insensitive helpers so core files do not depend on MSVCRT. */
static inline int kmk_stricmp(const char *a, const char *b)
{
    for (;;) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        ca = (unsigned char)tolower(ca);
        cb = (unsigned char)tolower(cb);
        if (ca != cb) return (int)ca - (int)cb;
        if (!ca) return 0;
    }
}

static inline int kmk_strnicmp(const char *a, const char *b, size_t n)
{
    while (n--) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        ca = (unsigned char)tolower(ca);
        cb = (unsigned char)tolower(cb);
        if (ca != cb) return (int)ca - (int)cb;
        if (!ca) return 0;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Small allocation and string helpers (header-only)                   */
/* ------------------------------------------------------------------ */

static inline void *kmk_alloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("kmk: out of memory\n", stderr);
        exit(2);
    }
    return p;
}

static inline void *kmk_realloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fputs("kmk: out of memory\n", stderr);
        exit(2);
    }
    return q;
}

static inline char *kmk_strdup(const char *s)
{
    size_t n;
    char *p;
    if (!s) s = "";
    n = strlen(s);
    p = (char *)kmk_alloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static inline char *kmk_strndup(const char *s, size_t n)
{
    char *p = (char *)kmk_alloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static inline char *kmk_trim(char *s)
{
    char *e;
    while (*s && isspace((unsigned char)*s)) s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static inline char *kmk_skip_ws(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    return s;
}

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static inline void sb_init(StrBuf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static inline void sb_reserve(StrBuf *b, size_t extra)
{
    size_t need = b->len + extra + 1;
    size_t cap;
    if (need <= b->cap) return;
    cap = b->cap ? b->cap : 64;
    while (cap < need) cap *= 2;
    b->data = (char *)kmk_realloc(b->data, cap);
    b->cap = cap;
}

static inline void sb_putc(StrBuf *b, char c)
{
    sb_reserve(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static inline void sb_putn(StrBuf *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static inline void sb_puts(StrBuf *b, const char *s)
{
    if (s) sb_putn(b, s, strlen(s));
}

static inline void sb_putchar(StrBuf *b, int c) { sb_putc(b, (char)c); }

static inline void sb_printf(StrBuf *b, const char *fmt, ...)
{
    va_list ap, cp;
    int n;
    va_start(ap, fmt);
    va_copy(cp, ap);
    n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n > 0) {
        sb_reserve(b, (size_t)n);
        vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
        b->len += (size_t)n;
    }
    va_end(ap);
}

static inline char *sb_detach(StrBuf *b)
{
    char *p;
    if (!b->data) return kmk_strdup("");
    p = b->data;
    b->data = NULL;
    b->len = b->cap = 0;
    return p;
}

static inline void sb_free(StrBuf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

typedef struct StrVec {
    char **items;
    int count;
    int cap;
} StrVec;

static inline void sv_init(StrVec *v)
{
    v->items = NULL;
    v->count = 0;
    v->cap = 0;
}

static inline void sv_reserve(StrVec *v, int extra)
{
    int need = v->count + extra;
    int cap;
    if (need <= v->cap) return;
    cap = v->cap ? v->cap : 8;
    while (cap < need) cap *= 2;
    v->items = (char **)kmk_realloc(v->items, (size_t)cap * sizeof(char *));
    v->cap = cap;
}

static inline void sv_push_own(StrVec *v, char *s)
{
    sv_reserve(v, 1);
    v->items[v->count++] = s;
}

static inline void sv_push(StrVec *v, const char *s)
{
    sv_push_own(v, kmk_strdup(s));
}

static inline int sv_find(const StrVec *v, const char *s)
{
    int i;
    for (i = 0; i < v->count; i++)
        if (strcmp(v->items[i], s) == 0) return i;
    return -1;
}

static inline int sv_add_unique(StrVec *v, const char *s)
{
    if (sv_find(v, s) >= 0) return 0;
    sv_push(v, s);
    return 1;
}

static inline void sv_remove_at(StrVec *v, int idx)
{
    if (idx < 0 || idx >= v->count) return;
    free(v->items[idx]);
    memmove(&v->items[idx], &v->items[idx + 1],
            (size_t)(v->count - idx - 1) * sizeof(char *));
    v->count--;
}

static inline void sv_free(StrVec *v)
{
    int i;
    for (i = 0; i < v->count; i++) free(v->items[i]);
    free(v->items);
    v->items = NULL;
    v->count = v->cap = 0;
}

static inline char *sv_join(const StrVec *v, const char *sep)
{
    StrBuf b;
    int i;
    size_t sl = strlen(sep);
    sb_init(&b);
    for (i = 0; i < v->count; i++) {
        if (i) sb_putn(&b, sep, sl);
        sb_puts(&b, v->items[i]);
    }
    return sb_detach(&b);
}

/* ------------------------------------------------------------------ */
/* Build graph                                                         */
/* ------------------------------------------------------------------ */

typedef enum NodeState {
    NODE_WAITING = 0,
    NODE_RUNNING,
    NODE_DONE,
    NODE_FAILED,
    NODE_BLOCKED
} NodeState;

typedef struct Node {
    char *name;
    StrVec deps;
    StrVec order_deps;    /* order-only prerequisites: wait for them, but
                             do not use their timestamps for rebuilding */

    /* KMakeScript: rule_name points into Build.rule_names. */
    char *rule_name;
    /* KMakeScript: final command. MakeMode: unexpanded recipe template. */
    char *command;
    /* MakeMode pattern stem ($*), otherwise NULL. */
    char *stem;

    int has_recipe;       /* command is executable */
    int is_phony;
    int explicit_target;  /* appeared on the left side of a rule */
    int is_special;
    int reachable;        /* reachable from a build root */

    /* Runtime state, protected by Build.lock. */
    NodeState state;
    int was_run;
    int was_updated;
    int exit_code;
    int order;            /* dispatch order, 0 = not started */
    uint64_t start_tick;
    uint64_t end_tick;
    char *output;         /* captured stdout+stderr, NUL terminated */
    size_t output_len;
    int output_truncated;

    /* Bookkeeping for StrictMode. */
    int existed_before;
    int touched;
    uint64_t mtime_before;
    uint64_t size_before;
} Node;

typedef struct Macro {
    char *name;
    char *value;
    int is_simple;
    int is_cli;         /* command-line override; normal assignments skip it */
} Macro;

typedef struct TargetVar {
    char *target;       /* exact target name or a pattern containing '%' */
    char *name;
    char *value;
    int is_simple;
} TargetVar;

typedef struct PatternRule {
    StrVec targets;   /* each contains one '%' */
    StrVec prereqs;   /* may contain '%' */
    StrVec order_prereqs; /* order-only prerequisite patterns */
    char *recipe;     /* owned, may be NULL */
} PatternRule;

typedef struct VPathRule {
    char *pattern;    /* e.g. %.c */
    StrVec dirs;      /* search directories for matching prerequisites */
} VPathRule;

typedef struct Build {
    Node *nodes;
    int node_count;
    int node_cap;

    /* KMakeScript Working definitions. */
    StrVec rule_names;
    StrVec rule_templates;

    /* MakeMode variable table and pattern rules. */
    Macro *macros;
    int macro_count;
    int macro_cap;
    TargetVar *target_vars;
    int target_var_count;
    int target_var_cap;
    PatternRule *patterns;
    int pattern_count;
    int pattern_cap;
    VPathRule *vpaths;
    int vpath_count;
    int vpath_cap;

    int make_mode;
    int default_goal;      /* node index, -1 if none */
    int *roots;
    int root_count;
    int *goal_nodes;       /* explicit MakeMode goals from CLI */
    int goal_count;
    int goal_cap;

    /* Runtime engine state. */
    KmkLock lock;
    int jobs;
    int strict;
    int refresh_ms;        /* TUI redraw interval (default 100 ms) */
    int job_delay_ms;      /* artificial pacing before each compile job */
    int opt_ignore;        /* .IGNORE: global recipe failure ignore */
    int opt_delete_on_error; /* .DELETE_ON_ERROR: remove changed failed target */
    int opt_not_parallel;  /* .NOTPARALLEL: force one job */
    int opt_oneshell;      /* .ONESHELL: run a whole recipe in one shell */
    int force_rebuild;     /* -Force: delete build targets and rebuild them */
    int started;
    int finished;
    int failed;
    int cancelled;
    int interrupted;
    int cleanup_files;
    int cleanup_dirs;
    uint64_t start_tick;
    uint64_t end_tick;
    StrVec created_dirs;
    /* StrictMode compares the working tree against this pre-build snapshot
       so files and directories created by recipes are cleaned as well. */
    StrVec strict_pre_files;
    StrVec strict_pre_dirs;
    int strict_snapshot_taken;

    KmkEvent *done_event;
    KmkThread *backend_thread;
    void *engine;          /* private to compile.c */

    char error[KMK_ERROR_MAX];
} Build;

/* compile.c */
Build *build_new(int make_mode);
void build_free(Build *b);
int build_find_node(const Build *b, const char *name);
int build_get_node(Build *b, const char *name);
int build_add_dep(Build *b, int target, const char *dep);
int build_add_order_dep(Build *b, int target, const char *dep);
int build_find_rule(const Build *b, const char *name);
int build_set_rule_name(Build *b, int target, const char *rule);
void build_mark_phony(Build *b, const char *name);
int build_prepare(Build *b, char *err, size_t errcap);
int compile_start(Build *b, int jobs, int strict);
void compile_wait(Build *b);
void build_set_error(Build *b, const char *fmt, ...);

/* lang.c */
int kmk_parse_file(Build *b, const char *path, char *err, size_t errcap);
char *kmk_make_expand_recipe(Build *b, Node *n);
char *kmk_make_expand_variable(Build *b, const char *name);
int kmk_make_apply_cli(Build *b, const char *assignment, char *err, size_t errcap);
void kmk_make_init_builtins(Build *b, const char *self_exe);
int kmk_make_ensure_target(Build *b, const char *name);
char *kmk_as_flat(const char *s);
char *kmk_strip_last_ext(const char *s);
/*
 * Wildcard expansion shared by both front-ends. Returns a newly allocated
 * StrVec sorted in byte order. Directories are not returned.
 */
int kmk_glob(const char *pattern, StrVec *out);

/* tui.c */
int tui_run(Build *b);

/* main.c helpers (shared by all modules) */
char *kmk_read_entire_file(const char *path, size_t *out_len);
int kmk_path_exists(const char *path);
int kmk_is_dir(const char *path);
unsigned long long kmk_file_mtime(const char *path, int *exists);
void kmk_normalize_slashes(char *s);
char *kmk_dirname_dup(const char *path);
char *kmk_basename_ptr(const char *path);
int kmk_mkdir_tracked(Build *b, const char *dir);
void kmk_write_stdout(const char *data, size_t len);

#endif /* KMK_H */
