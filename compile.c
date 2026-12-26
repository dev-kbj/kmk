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

    KmkCond cv;
    int shutdown;

    int active;
    int next_order;
    KmkEvent *wake;
    KmkThread **threads;
    int thread_count;
    KmkSem *jobserver;
    int jobserver_owned;

    KmkShell shell;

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
    kmk_lock_init(&b->lock);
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
    for (i = 0; i < b->target_var_count; i++) {
        free(b->target_vars[i].target);
        free(b->target_vars[i].name);
        free(b->target_vars[i].value);
    }
    free(b->target_vars);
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
    free(b->goal_nodes);
    sv_free(&b->created_dirs);
    sv_free(&b->strict_pre_files);
    sv_free(&b->strict_pre_dirs);
    if (b->done_event) kmk_event_destroy(b->done_event);
    if (b->backend_thread) kmk_thread_join(b->backend_thread);
    kmk_lock_destroy(&b->lock);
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
    if (b->make_mode && b->goal_count > 0) {
        b->roots = (int *)kmk_alloc((size_t)b->goal_count * sizeof(int));
        for (i = 0; i < b->goal_count; i++)
            b->roots[i] = b->goal_nodes[i];
        b->root_count = b->goal_count;
    } else if (b->make_mode) {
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
/* Shell resolution                                                    */
/* ================================================================== */

static void resolve_shell(CompileEngine *eng)
{
    Build *b = eng->b;
    char *requested = NULL;
    if (b->make_mode)
        requested = kmk_make_expand_variable(b, "SHELL");
    kmk_os_resolve_shell(&eng->shell, b->make_mode, requested);
    free(requested);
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
#if defined(_WIN32)
    if (b->make_mode) {
        const char *base = kmk_basename_ptr(name);
        if (strchr(base, '.') == NULL) {
            snprintf(alias, alias_cap, "%s.exe", name);
            if (kmk_path_exists(alias)) return alias;
        }
    }
#else
    (void)b;
    (void)alias;
    (void)alias_cap;
#endif
    return NULL;
}

static int node_is_self_artifact(Build *b, Node *n)
{
    char alias[KMK_PATH_MAX], full[KMK_PATH_MAX];
    char self[KMK_PATH_MAX], self_full[KMK_PATH_MAX];
    const char *artifact;
    artifact = node_artifact_path(b, n->name, alias, sizeof(alias));
    if (!artifact) return 0;
    if (!kmk_os_get_module_path(self, sizeof(self))) return 0;
    if (!kmk_os_full_path(self, self_full, sizeof(self_full))) return 0;
    if (!kmk_os_full_path(artifact, full, sizeof(full))) return 0;
    return kmk_stricmp(self_full, full) == 0;
}

static int force_clean_artifacts(Build *b)
{
    int i;
    for (i = 0; i < b->node_count; i++) {
        Node *n = &b->nodes[i];
        char alias[KMK_PATH_MAX];
        const char *artifact;
        if (!n->reachable || !n->has_recipe || n->is_phony || n->is_special)
            continue;
        artifact = node_artifact_path(b, n->name, alias, sizeof(alias));
        if (!artifact || kmk_os_path_is_dir(artifact)) continue;
        /* The running image must survive. Its rebuild uses the normal
           rename/link/rollback self-replacement path. */
        if (node_is_self_artifact(b, n)) continue;
        kmk_os_set_normal_attr(artifact);
        if (!kmk_os_delete_file(artifact) && kmk_os_path_exists(artifact)) {
            build_set_error(b, "-Force: cannot delete target '%s' (error %lu)",
                            artifact, kmk_os_last_error());
            return 0;
        }
    }
    return 1;
}

static void snapshot_node(Build *b, Node *n)
{
    char alias[KMK_PATH_MAX];
    const char *actual;
    int exists = 0;
    n->touched = 0;
    actual = node_artifact_path(b, n->name, alias, sizeof(alias));
    if (actual) {
        uint64_t tm = kmk_os_file_mtime(actual, &exists);
        if (exists) {
        n->existed_before = 1;
            n->mtime_before = tm;
            n->size_before = kmk_os_file_size(actual, NULL);
            return;
        }
    }
    n->existed_before = 0;
    n->mtime_before = 0;
    n->size_before = 0;
}

static int file_changed_since(Build *b, Node *n)
{
    char alias[KMK_PATH_MAX];
    const char *actual = node_artifact_path(b, n->name, alias, sizeof(alias));
    int exists = 0;
    uint64_t tm;
    if (!actual) return 0;
    tm = kmk_os_file_mtime(actual, &exists);
    if (!exists) return 0;
    if (!n->existed_before) return 1;
    if (tm != n->mtime_before) return 1;
    if (kmk_os_file_size(actual, NULL) != n->size_before) return 1;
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
    if (b->force_rebuild && n->reachable && n->has_recipe) return 1;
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
    KmkDirIter *it;
    KmkDirEntry entry;
    int ok = 1;
    snprintf(pattern, sizeof(pattern), "%s/*", path);
    it = kmk_os_dir_open(pattern);
    if (it) {
        while (kmk_os_dir_next(it, &entry)) {
            char child[KMK_PATH_MAX];
            if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
                continue;
            snprintf(child, sizeof(child), "%s/%s", path, entry.name);
            kmk_os_set_normal_attr(child);
            if (entry.is_dir) {
                if (!delete_tree_count(child, files, dirs)) ok = 0;
            } else {
                if (kmk_os_delete_file(child)) (*files)++;
                else ok = 0;
            }
        }
        kmk_os_dir_close(it);
    }
    kmk_os_set_normal_attr(path);
    if (kmk_os_remove_dir(path)) {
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
    unsigned long pid = (unsigned long)kmk_os_process_id();
    unsigned long tick = (unsigned long)kmk_os_monotonic_ms();
    int attempt;
    eng->child_temp_created = 0;
    eng->child_temp_dir[0] = '\0';
    if (!kmk_os_get_cwd(cwd, sizeof(cwd))) return;
    for (attempt = 0; attempt < 8; attempt++) {
        if (attempt == 0)
            snprintf(dir, sizeof(dir), "%s" KMK_PATH_SEP ".kmk-tmp-%lu-%lu",
                     cwd, pid, tick);
        else
            snprintf(dir, sizeof(dir), "%s" KMK_PATH_SEP ".kmk-tmp-%lu-%lu-%d",
                     cwd, pid, tick, attempt);
        if (kmk_os_mkdir_one(dir) == 1) {
            if (!kmk_os_full_path(dir, full, sizeof(full)) ||
                strlen(full) >= KMK_PATH_MAX) {
                kmk_os_remove_dir(dir);
                return;
            }
            snprintf(eng->child_temp_dir, sizeof(eng->child_temp_dir), "%s", full);
            eng->child_temp_created = 1;
            kmk_os_setenv("TEMP", full);
            kmk_os_setenv("TMP", full);
            kmk_os_setenv("TMPDIR", full);
            return;
        }
        if (!kmk_os_path_exists(dir)) return;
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
    kmk_os_set_normal_attr(eng->self_path);
    kmk_os_delete_file(eng->self_path);
    if (kmk_os_move_file(eng->self_backup, eng->self_path, 1)) {
        if (eng->self_node_idx >= 0 && eng->self_node_idx < b->node_count) {
            kmk_lock_acquire(&b->lock);
            b->nodes[eng->self_node_idx].touched = 0;
            kmk_lock_release(&b->lock);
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
    if (!eng->self_renamed) return;
    if (!kmk_path_exists(eng->self_path)) {
        rollback_self_replacement(eng);
        return;
    }
    if (kmk_os_finish_self_replace(eng->self_path, eng->self_backup))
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
    KmkDirIter *it;
    KmkDirEntry entry;
    snprintf(pattern, sizeof(pattern), "%s" KMK_PATH_SEP "*", absdir);
    it = kmk_os_dir_open(pattern);
    if (!it) return;
    while (kmk_os_dir_next(it, &entry)) {
        if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
            continue;
        if (reldir[0])
            snprintf(child_rel, sizeof(child_rel), "%s/%s", reldir, entry.name);
        else
            snprintf(child_rel, sizeof(child_rel), "%s", entry.name);
        snprintf(child_abs, sizeof(child_abs), "%s" KMK_PATH_SEP "%s", absdir,
                 entry.name);
        if (entry.is_dir) {
            sv_push(dirs, child_rel);
            /* Never follow junctions/symlinks: they could loop or escape. */
            if (!entry.is_reparse)
                strict_scan_dir(child_abs, child_rel, files, dirs);
        } else {
            sv_push(files, child_rel);
        }
    }
    kmk_os_dir_close(it);
}

static void strict_take_snapshot(Build *b)
{
    char cwd[KMK_PATH_MAX];
    if (b->strict_snapshot_taken) return;
    if (!kmk_os_get_cwd(cwd, sizeof(cwd))) {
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
    if (!kmk_os_get_cwd(cwd, sizeof(cwd))) return;
    sv_init(&now_files);
    sv_init(&now_dirs);
    strict_scan_dir(cwd, "", &now_files, &now_dirs);
    for (i = 0; i < now_files.count; i++) {
        if (!strvec_sorted_has(&b->strict_pre_files, now_files.items[i])) {
            kmk_os_set_normal_attr(now_files.items[i]);
            if (kmk_os_delete_file(now_files.items[i])) (*files)++;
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
            kmk_os_set_normal_attr(d);
            if (kmk_os_remove_dir(d)) (*dirs)++;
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
        kmk_os_set_normal_attr(actual);
        if (kmk_os_delete_file(actual)) files++;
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
            if (!kmk_os_path_is_dir(d)) continue;
            delete_tree_count(d, &files, &dirs);
        }
        free(order);
    }
    strict_cleanup_new_tree(b, &files, &dirs);
    kmk_lock_acquire(&b->lock);
    b->cleanup_files = files;
    b->cleanup_dirs = dirs;
    kmk_lock_release(&b->lock);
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
    if (!kmk_os_get_module_path(eng->self_path, sizeof(eng->self_path))) {
        eng->self_path[0] = '\0';
        return;
    }
    {
        char full[KMK_PATH_MAX];
        if (kmk_os_full_path(eng->self_path, full, sizeof(full)))
            snprintf(eng->self_path, sizeof(eng->self_path), "%s", full);
    }
}

/* Does path name this very executable?  Both the raw target and the actual
   artifact path are tried: in MakeMode on Windows a target written as
   "kmk" is linked to "kmk.exe", so checking only the raw name would miss
   the running image and the linker would get "Permission denied". */
static int path_matches_self(CompileEngine *eng, const char *path)
{
    char full[KMK_PATH_MAX];
    if (!path || !path[0] || !eng->self_path[0]) return 0;
    if (!kmk_os_full_path(path, full, sizeof(full))) return 0;
    return kmk_stricmp(full, eng->self_path) == 0;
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
    char alias[KMK_PATH_MAX];
    char backup[KMK_PATH_MAX + 96];
    const char *artifact;
    int is_self;
    int len;
    if (!eng->self_path[0] || eng->self_renamed) return;
    is_self = path_matches_self(eng, target);
    if (!is_self) {
        artifact = node_artifact_path(b, target, alias, sizeof(alias));
        if (artifact) is_self = path_matches_self(eng, artifact);
    }
#if defined(_WIN32)
    if (!is_self && b->make_mode &&
        strchr(kmk_basename_ptr(target), '.') == NULL) {
        char exe_name[KMK_PATH_MAX];
        snprintf(exe_name, sizeof(exe_name), "%s.exe", target);
        is_self = path_matches_self(eng, exe_name);
    }
#endif
    if (!is_self) return;
    len = snprintf(backup, sizeof(backup), "%s.kmk-old-%lu-%lu",
                   eng->self_path, (unsigned long)kmk_os_process_id(),
                   (unsigned long)kmk_os_monotonic_ms());
    if (len <= 0 || (size_t)len >= sizeof(backup)) return;
    kmk_lock_acquire(&b->lock);
    if (!eng->self_renamed) {
        if (kmk_os_move_file(eng->self_path, backup, 0)) {
            snprintf(eng->self_backup, sizeof(eng->self_backup), "%s", backup);
            eng->self_renamed = 1;
            eng->self_node_idx = node_idx;
        }
    }
    kmk_lock_release(&b->lock);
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
    int recursive_command = 0;
    int job_token = 0;
    KmkProcessResult er;
    StrBuf combined;
    int truncated = 0;
    memset(&er, 0, sizeof(er));
    sb_init(&combined);

    kmk_lock_acquire(&b->lock);
    cmd = kmk_strdup(b->nodes[idx].command ? b->nodes[idx].command : "");
    target = kmk_strdup(b->nodes[idx].name);
    kmk_lock_release(&b->lock);

    if (*eng->self_path && strstr(cmd, eng->self_path)) recursive_command = 1;
    if (recursive_command) {
        /* A recursive make owns the jobserver slots below it; do not hold a
           parent token while waiting for it, or all workers can deadlock. */
    } else if (eng->jobserver &&
               kmk_sem_acquire(eng->jobserver, KMK_WAIT_INFINITE)) {
        job_token = 1;
    }
    prepare_self_replacement(eng, idx, target);

    /* Compile pacing: the target is already RUNNING (green) here. Holding it
       for the configured interval lets the eye follow one file at a time. */
    if (b->job_delay_ms > 0)
        kmk_os_sleep_ms((unsigned)b->job_delay_ms);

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
                  dir, kmk_os_last_error());
        er.exit_code = -1;
        er.started = 0;
        er.output = sb_detach(&eb);
        er.output_len = strlen(er.output);
    } else if (b->make_mode && b->opt_oneshell) {
        char *whole = kmk_strdup(cmd);
        char *w = whole, *r = whole;
        while (*r) { if (*r != '\x01') *w++ = *r; r++; }
        *w = '\0';
        er = kmk_os_run_shell(&eng->shell, whole);
        exit_code = er.exit_code;
        free(whole);
        sb_free(&combined);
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
                    KmkProcessResult r = kmk_os_run_shell(&eng->shell, q);
                    if (r.output && r.output_len) {
                        size_t room = combined.len < KMK_OUTPUT_CAP
                                          ? KMK_OUTPUT_CAP - combined.len
                                          : 0;
                        size_t take = r.output_len < room ? r.output_len : room;
                        if (take) sb_putn(&combined, r.output, take);
                        if (take < r.output_len) truncated = 1;
                    }
                    if (r.truncated) truncated = 1;
                    kmk_process_result_free(&r);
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
        er = kmk_os_run_shell(&eng->shell, cmd);
        exit_code = er.exit_code;
        sb_free(&combined);
    }
    free(dir);
    free(cmd);

    changed = file_changed_since(b, &b->nodes[idx]);
    if (exit_code != 0 && changed && b->opt_delete_on_error) {
        char d_alias[KMK_PATH_MAX];
        const char *artifact =
            node_artifact_path(b, b->nodes[idx].name, d_alias, sizeof(d_alias));
        if (artifact) {
            kmk_os_set_normal_attr(artifact);
            kmk_os_delete_file(artifact);
            changed = 0;
        }
    }
    if (exit_code != 0 && b->opt_ignore) exit_code = 0;

    kmk_lock_acquire(&b->lock);
    {
        Node *n = &b->nodes[idx];
        n->output = er.output;
        n->output_len = er.output_len;
        n->output_truncated = er.truncated;
        n->exit_code = exit_code;
        n->end_tick = kmk_os_monotonic_ms();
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
    kmk_lock_release(&b->lock);
    kmk_event_set(eng->wake);
    if (job_token) kmk_sem_release(eng->jobserver);
    free(target);
}

static unsigned long worker_main(void *param)
{
    CompileEngine *eng = (CompileEngine *)param;
    Build *b = eng->b;
    for (;;) {
        int idx;
        kmk_lock_acquire(&b->lock);
        while (eng->qcount == 0 && !eng->shutdown)
            kmk_cond_wait(&eng->cv, &b->lock, KMK_WAIT_INFINITE);
        if (eng->qcount == 0 && eng->shutdown) {
            kmk_lock_release(&b->lock);
            break;
        }
        idx = queue_pop_locked(eng);
        kmk_lock_release(&b->lock);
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
    kmk_lock_acquire(&b->lock);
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
    b->end_tick = kmk_os_monotonic_ms();
    kmk_lock_release(&b->lock);
    kmk_event_set(b->done_event);
}

static unsigned long backend_main(void *param)
{
    Build *b = (Build *)param;
    CompileEngine *eng = (CompileEngine *)b->engine;
    int i, j;

    eng->threads =
        (KmkThread **)kmk_alloc((size_t)eng->jobs * sizeof(KmkThread *));
    for (i = 0; i < eng->jobs; i++) {
        KmkThread *h = kmk_thread_start(worker_main, eng);
        if (!h) break;
        eng->threads[eng->thread_count++] = h;
    }
    eng->jobs = eng->thread_count;
    if (eng->thread_count == 0) {
        backend_finish_empty(eng);
        cleanup_child_temp(eng);
        free(eng->threads);
        free(eng->queue);
        if (eng->wake) kmk_event_destroy(eng->wake);
        if (eng->jobserver) kmk_sem_close(eng->jobserver);
        kmk_cond_destroy(&eng->cv);
        free(eng);
        b->engine = NULL;
        return 0;
    }

    for (;;) {
        int progress = 0;
        int waiting = 0;
        int active;
        kmk_lock_acquire(&b->lock);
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
                n->start_tick = kmk_os_monotonic_ms();
                eng->active++;
                queue_push_locked(eng, i);
                kmk_cond_wake(&eng->cv);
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
            kmk_lock_release(&b->lock);
            break;
        }
        kmk_lock_release(&b->lock);
        if (!progress) kmk_event_wait(eng->wake, 100);
    }

    kmk_lock_acquire(&b->lock);
    eng->shutdown = 1;
    kmk_cond_wake_all(&eng->cv);
    kmk_lock_release(&b->lock);
    for (i = 0; i < eng->thread_count; i++)
        kmk_thread_join(eng->threads[i]);

    /* Remove compiler scratch files before StrictMode compares snapshots. */
    cleanup_child_temp(eng);
    /* If this run renamed its own running image, restore it before the
       StrictMode snapshot cleanup can see the relocated backup. */
    if (b->failed) rollback_self_replacement(eng);
    if (b->failed && eng->strict) cleanup_strict(b);
    if (!b->failed) commit_self_replacement(eng);

    kmk_lock_acquire(&b->lock);
    b->finished = 1;
    b->end_tick = kmk_os_monotonic_ms();
    kmk_lock_release(&b->lock);
    kmk_event_set(b->done_event);

    free(eng->threads);
    free(eng->queue);
    if (eng->wake) kmk_event_destroy(eng->wake);
    if (eng->jobserver) kmk_sem_close(eng->jobserver);
    kmk_cond_destroy(&eng->cv);
    free(eng);
    b->engine = NULL;
    return 0;
}

static void setup_jobserver(CompileEngine *eng)
{
    const char *existing = getenv("KMK_JOBSERVER");
    const char *lvl = getenv("MAKELEVEL");
    char name[160], buf[64];
    int level = lvl ? atoi(lvl) : 0;
    if (existing && *existing) {
        eng->jobserver = kmk_sem_open(existing);
    } else if (eng->jobs > 1) {
        snprintf(name, sizeof(name), "kmk-jobserver-%lu-%llu",
                 kmk_os_process_id(),
                 (unsigned long long)kmk_os_monotonic_ms());
        eng->jobserver = kmk_sem_create(name, (unsigned)eng->jobs,
                                        (unsigned)eng->jobs);
        if (eng->jobserver) {
            eng->jobserver_owned = 1;
            kmk_os_setenv("KMK_JOBSERVER", name);
        }
    }
    snprintf(buf, sizeof(buf), "%d", level + 1);
    kmk_os_setenv("MAKELEVEL", buf);
    snprintf(buf, sizeof(buf), "%s%s",
             eng->b->make_mode ? "-MakeMode " : "",
             eng->jobserver ? "-j" : "");
    if (eng->jobserver) {
        char jbuf[32];
        snprintf(jbuf, sizeof(jbuf), "%d", eng->jobs);
        strncat(buf, jbuf, sizeof(buf) - strlen(buf) - 1);
    }
    if (eng->b->make_mode || eng->jobserver) {
        kmk_os_setenv("MAKEFLAGS", buf);
        kmk_os_setenv("MFLAGS", buf);
    }
    {
        StrBuf cv;
        int i;
        sb_init(&cv);
        for (i = 0; i < eng->b->macro_count; i++)
            if (eng->b->macros[i].is_cli)
                sb_printf(&cv, "%s=%s\n", eng->b->macros[i].name,
                          eng->b->macros[i].value);
        kmk_os_setenv("KMK_CMDLINE_VARS", cv.data ? cv.data : "");
        sb_free(&cv);
    }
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
    b->start_tick = kmk_os_monotonic_ms();
    if (b->force_rebuild && !force_clean_artifacts(b)) return 0;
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
    kmk_cond_init(&eng->cv);
    eng->wake = kmk_event_create(0, 0);
    init_self_path(eng);
    eng->self_node_idx = -1;
    prepare_child_temp(eng);
    resolve_shell(eng);
    setup_jobserver(eng);
    b->engine = eng;
    b->done_event = kmk_event_create(1, 0);
    b->started = 1;
    b->backend_thread = kmk_thread_start(backend_main, b);
    if (!b->backend_thread) {
        build_set_error(b, "could not create build thread");
        b->finished = 1;
        b->failed = 1;
        kmk_event_set(b->done_event);
        b->engine = NULL;
        cleanup_child_temp(eng);
        if (eng->wake) kmk_event_destroy(eng->wake);
        if (eng->jobserver) kmk_sem_close(eng->jobserver);
        if (b->done_event) { kmk_event_destroy(b->done_event); b->done_event = NULL; }
        kmk_cond_destroy(&eng->cv);
        free(eng->queue);
        free(eng);
        return 0;
    }
    return 1;
}

void compile_wait(Build *b)
{
    if (b->backend_thread) {
        kmk_thread_join(b->backend_thread);
        b->backend_thread = NULL;
    }
}
