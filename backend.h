#ifndef KMK_BACKEND_H
#define KMK_BACKEND_H

#if !defined(_WIN32)
/* Expose POSIX 2008 APIs (clock_gettime, sem_open, lstat, ...) when the
   compiler runs in strict C11 mode.  backend.h is the first header included
   by every translation unit, so feature macros defined here take effect. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#endif

/*
 * Platform backend contract for kmk.
 *
 * The four language/build/TUI core files only use the types and functions
 * declared here. A backend implementation owns every OS-specific detail:
 * threads, locks, process execution, filesystem access, timestamps and
 * terminal setup.
 *
 * Implemented: backend_win32.c (Windows) and backend_posix.c (POSIX/Linux).
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define KMK_BACKEND_WIN32 1
#define KMK_BACKEND_POSIX 2
#define KMK_WAIT_INFINITE 0xFFFFFFFFu
#define KMK_PATH_MAX 4096

/* Directory separator used by the platform-neutral core when it builds
   paths itself (glob patterns, recursive scans, temporary directories). */
#if defined(_WIN32)
#define KMK_PATH_SEP "\\"
#else
#define KMK_PATH_SEP "/"
#endif

/* ---- locks / condition variables / events / threads ------------------ */

typedef struct KmkLock {
    void *impl;
} KmkLock;

typedef struct KmkCond {
    void *impl;
} KmkCond;

typedef struct KmkEvent KmkEvent;
typedef struct KmkThread KmkThread;
typedef struct KmkSem KmkSem;
typedef unsigned long (*KmkThreadFn)(void *arg);

int kmk_lock_init(KmkLock *lock);
void kmk_lock_destroy(KmkLock *lock);
void kmk_lock_acquire(KmkLock *lock);
void kmk_lock_release(KmkLock *lock);

int kmk_cond_init(KmkCond *cond);
void kmk_cond_destroy(KmkCond *cond);
void kmk_cond_wait(KmkCond *cond, KmkLock *lock, unsigned timeout_ms);
void kmk_cond_wake(KmkCond *cond);
void kmk_cond_wake_all(KmkCond *cond);

KmkEvent *kmk_event_create(int manual_reset, int initial_state);
void kmk_event_destroy(KmkEvent *event);
void kmk_event_set(KmkEvent *event);
int kmk_event_wait(KmkEvent *event, unsigned timeout_ms);

KmkThread *kmk_thread_start(KmkThreadFn fn, void *arg);
int kmk_thread_join(KmkThread *thread);

/* Recursive-make jobserver tokens (shared across kmk processes). */
KmkSem *kmk_sem_create(const char *name, unsigned initial, unsigned max);
KmkSem *kmk_sem_open(const char *name);
int kmk_sem_acquire(KmkSem *sem, unsigned timeout_ms);
void kmk_sem_release(KmkSem *sem);
void kmk_sem_close(KmkSem *sem);

uint64_t kmk_os_monotonic_ms(void);
void kmk_os_sleep_ms(unsigned ms);
unsigned long kmk_os_process_id(void);

/* ---- filesystem ------------------------------------------------------ */

int kmk_os_path_exists(const char *path);
int kmk_os_path_is_dir(const char *path);
uint64_t kmk_os_file_mtime(const char *path, int *exists);
uint64_t kmk_os_file_size(const char *path, int *exists);
int kmk_os_read_entire_file(const char *path, char **data, size_t *len);
/*
 * Create one directory level. Returns 1 if it was created, 0 if it already
 * exists as a directory, and -1 on error (kmk_os_last_error() has details).
 */
int kmk_os_mkdir_one(const char *path);
int kmk_os_remove_dir(const char *path);
int kmk_os_delete_file(const char *path);
int kmk_os_move_file(const char *from, const char *to, int replace_existing);
int kmk_os_set_normal_attr(const char *path);
int kmk_os_get_cwd(char *buf, size_t cap);
int kmk_os_chdir(const char *path);
int kmk_os_full_path(const char *path, char *buf, size_t cap);
int kmk_os_get_module_path(char *buf, size_t cap);
int kmk_os_setenv(const char *name, const char *value);
unsigned long kmk_os_last_error(void);

typedef struct KmkDirEntry {
    char name[1024];
    int is_dir;
    int is_reparse;
    uint64_t size;
} KmkDirEntry;

typedef struct KmkDirIter KmkDirIter;
KmkDirIter *kmk_os_dir_open(const char *pattern);
int kmk_os_dir_next(KmkDirIter *iter, KmkDirEntry *entry);
void kmk_os_dir_close(KmkDirIter *iter);

/* ---- popen-style helper used by GNU Make $(shell) / != --------------- */

FILE *kmk_os_popen(const char *command, const char *mode);
int kmk_os_pclose(FILE *pipe);

/* ---- command execution ----------------------------------------------- */

typedef struct KmkShell {
    char path[KMK_PATH_MAX];
    int is_sh;
} KmkShell;

typedef struct KmkProcessResult {
    int exit_code;
    int started;
    char *output;
    size_t output_len;
    int truncated;
} KmkProcessResult;

/*
 * Resolve the shell for this run. requested_shell is the expanded value of
 * the Makefile's SHELL variable (or NULL in KScript mode).
 */
int kmk_os_resolve_shell(KmkShell *shell, int make_mode,
                         const char *requested_shell);
KmkProcessResult kmk_os_run_shell(const KmkShell *shell, const char *command);
void kmk_process_result_free(KmkProcessResult *result);

/* ---- terminal -------------------------------------------------------- */

typedef struct KmkConsole {
    void *impl;
    int native;       /* backend has a real console with VT enabled */
} KmkConsole;

/*
 * Try to take over the native terminal for ANSI/VT output. Returns 1 if
 * native VT mode is active (size/restore are then valid), 0 otherwise.
 */
int kmk_console_open(KmkConsole *console);
int kmk_console_size(KmkConsole *console, int *cols, int *rows);
void kmk_console_restore(KmkConsole *console);
int kmk_os_write_stdout(const char *data, size_t len);

/* ---- Windows self-replacement helpers (POSIX may implement as no-ops) */

/*
 * Handle backend-internal command-line modes such as the helper used to
 * delete a renamed old executable after self-rebuild. Returns 1 if argc/argv
 * were consumed and *exit_code is the process exit code.
 */
int kmk_os_internal_mode(int argc, char **argv, int *exit_code);
/*
 * After a successful self-rebuild, schedule deletion of backup now that the
 * current process is the renamed old image. Returns 1 if handled.
 */
int kmk_os_finish_self_replace(const char *new_exe, const char *backup);
/* Best-effort setup for the current process environment (path_prepend etc). */
void kmk_os_prepare_environment(int make_mode);

#endif /* KMK_BACKEND_H */
