/*
 * backend_posix.c - POSIX implementation of the kmk backend contract.
 *
 * Threads and synchronisation use pthreads.  Recursive-make jobserver
 * tokens use POSIX named semaphores.  Commands run through fork/exec with
 * stdout and stderr captured through a pipe.  The backend targets Linux
 * (Debian 12 was used for testing) and should also work on other POSIX
 * systems that provide the APIs declared in backend.h.
 */
#include "backend.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef SEM_VALUE_MAX
#define SEM_VALUE_MAX 32767
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

#define KMK_OUTPUT_CAP (256u * 1024u)

static void *p_alloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("kmk: out of memory\n", stderr);
        exit(2);
    }
    return p;
}

/* ================================================================== */
/* Locks, condition variables, events, threads                         */
/* ================================================================== */

typedef struct PosixLock {
    pthread_mutex_t mutex;
} PosixLock;

int kmk_lock_init(KmkLock *lock)
{
    PosixLock *l;
    pthread_mutexattr_t attr;
    int rc;
    if (!lock) return 0;
    l = (PosixLock *)p_alloc(sizeof(*l));
    pthread_mutexattr_init(&attr);
    (void)pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    rc = pthread_mutex_init(&l->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        free(l);
        errno = rc;
        return 0;
    }
    lock->impl = l;
    return 1;
}

void kmk_lock_destroy(KmkLock *lock)
{
    if (!lock || !lock->impl) return;
    (void)pthread_mutex_destroy(&((PosixLock *)lock->impl)->mutex);
    free(lock->impl);
    lock->impl = NULL;
}

void kmk_lock_acquire(KmkLock *lock)
{
    if (!lock || !lock->impl) return;
    (void)pthread_mutex_lock(&((PosixLock *)lock->impl)->mutex);
}

void kmk_lock_release(KmkLock *lock)
{
    if (!lock || !lock->impl) return;
    (void)pthread_mutex_unlock(&((PosixLock *)lock->impl)->mutex);
}

typedef struct PosixCond {
    pthread_cond_t cv;
} PosixCond;

int kmk_cond_init(KmkCond *cond)
{
    PosixCond *c;
    int rc;
    if (!cond) return 0;
    c = (PosixCond *)p_alloc(sizeof(*c));
    rc = pthread_cond_init(&c->cv, NULL);
    if (rc != 0) {
        free(c);
        errno = rc;
        return 0;
    }
    cond->impl = c;
    return 1;
}

void kmk_cond_destroy(KmkCond *cond)
{
    if (!cond || !cond->impl) return;
    (void)pthread_cond_destroy(&((PosixCond *)cond->impl)->cv);
    free(cond->impl);
    cond->impl = NULL;
}

void kmk_cond_wait(KmkCond *cond, KmkLock *lock, unsigned timeout_ms)
{
    PosixCond *c = (PosixCond *)cond->impl;
    PosixLock *l = (PosixLock *)lock->impl;
    if (timeout_ms == KMK_WAIT_INFINITE) {
        (void)pthread_cond_wait(&c->cv, &l->mutex);
    } else {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += (time_t)(timeout_ms / 1000u);
        deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_nsec -= 1000000000L;
            deadline.tv_sec += 1;
        }
        (void)pthread_cond_timedwait(&c->cv, &l->mutex, &deadline);
    }
}

void kmk_cond_wake(KmkCond *cond)
{
    if (cond && cond->impl)
        (void)pthread_cond_signal(&((PosixCond *)cond->impl)->cv);
}

void kmk_cond_wake_all(KmkCond *cond)
{
    if (cond && cond->impl)
        (void)pthread_cond_broadcast(&((PosixCond *)cond->impl)->cv);
}

struct KmkEvent {
    pthread_mutex_t mutex;
    pthread_cond_t cv;
    int manual_reset;
    int signaled;
};

KmkEvent *kmk_event_create(int manual_reset, int initial_state)
{
    KmkEvent *e = (KmkEvent *)p_alloc(sizeof(*e));
    int rc;
    rc = pthread_mutex_init(&e->mutex, NULL);
    if (rc != 0) {
        free(e);
        errno = rc;
        return NULL;
    }
    rc = pthread_cond_init(&e->cv, NULL);
    if (rc != 0) {
        pthread_mutex_destroy(&e->mutex);
        free(e);
        errno = rc;
        return NULL;
    }
    e->manual_reset = manual_reset ? 1 : 0;
    e->signaled = initial_state ? 1 : 0;
    return e;
}

void kmk_event_destroy(KmkEvent *event)
{
    if (!event) return;
    pthread_cond_destroy(&event->cv);
    pthread_mutex_destroy(&event->mutex);
    free(event);
}

void kmk_event_set(KmkEvent *event)
{
    if (!event) return;
    pthread_mutex_lock(&event->mutex);
    event->signaled = 1;
    if (event->manual_reset)
        pthread_cond_broadcast(&event->cv);
    else
        pthread_cond_signal(&event->cv);
    pthread_mutex_unlock(&event->mutex);
}

int kmk_event_wait(KmkEvent *event, unsigned timeout_ms)
{
    int got = 0;
    if (!event) return 0;
    pthread_mutex_lock(&event->mutex);
    if (timeout_ms == KMK_WAIT_INFINITE) {
        while (!event->signaled)
            pthread_cond_wait(&event->cv, &event->mutex);
        got = 1;
    } else {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += (time_t)(timeout_ms / 1000u);
        deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_nsec -= 1000000000L;
            deadline.tv_sec += 1;
        }
        while (!event->signaled) {
            int rc = pthread_cond_timedwait(&event->cv, &event->mutex,
                                            &deadline);
            if (rc == ETIMEDOUT) break;
        }
        got = event->signaled ? 1 : 0;
    }
    if (got && !event->manual_reset) event->signaled = 0;
    pthread_mutex_unlock(&event->mutex);
    return got;
}

struct KmkThread {
    pthread_t tid;
    KmkThreadFn fn;
    void *arg;
};

static void *posix_thread_main(void *arg)
{
    KmkThread *t = (KmkThread *)arg;
    (void)t->fn(t->arg);
    return NULL;
}

KmkThread *kmk_thread_start(KmkThreadFn fn, void *arg)
{
    KmkThread *t = (KmkThread *)p_alloc(sizeof(*t));
    int rc;
    t->fn = fn;
    t->arg = arg;
    rc = pthread_create(&t->tid, NULL, posix_thread_main, t);
    if (rc != 0) {
        free(t);
        errno = rc;
        return NULL;
    }
    return t;
}

int kmk_thread_join(KmkThread *thread)
{
    if (!thread) return 0;
    (void)pthread_join(thread->tid, NULL);
    free(thread);
    return 1;
}

/* ================================================================== */
/* Shared named semaphores (recursive-make jobserver)                  */
/* ================================================================== */

struct KmkSem {
    sem_t *sem;
    char name[256];
    int owner;
};

static int make_sem_name(const char *name, char *out, size_t cap)
{
    size_t n = strlen(name);
    int needs_slash = name[0] != '/';
    if (n + (size_t)needs_slash + 1 > cap) {
        errno = ENAMETOOLONG;
        return 0;
    }
    if (needs_slash) {
        out[0] = '/';
        memcpy(out + 1, name, n + 1);
    } else {
        memcpy(out, name, n + 1);
    }
    return 1;
}

KmkSem *kmk_sem_create(const char *name, unsigned initial, unsigned max)
{
    KmkSem *s;
    char full[256];
    sem_t *handle;
    int created = 0;
    (void)max;
    if (!name || !*name || initial > (unsigned)SEM_VALUE_MAX) {
        errno = EINVAL;
        return NULL;
    }
    if (!make_sem_name(name, full, sizeof(full))) return NULL;
    handle = sem_open(full, O_CREAT | O_EXCL, (mode_t)0600, (unsigned)initial);
    if (handle == SEM_FAILED) {
        if (errno != EEXIST) return NULL;
        handle = sem_open(full, 0);
        if (handle == SEM_FAILED) return NULL;
    } else {
        created = 1;
    }
    s = (KmkSem *)p_alloc(sizeof(*s));
    s->sem = handle;
    s->owner = created;
    memcpy(s->name, full, strlen(full) + 1);
    return s;
}

KmkSem *kmk_sem_open(const char *name)
{
    KmkSem *s;
    char full[256];
    sem_t *handle;
    if (!name || !*name) {
        errno = EINVAL;
        return NULL;
    }
    if (!make_sem_name(name, full, sizeof(full))) return NULL;
    handle = sem_open(full, 0);
    if (handle == SEM_FAILED) return NULL;
    s = (KmkSem *)p_alloc(sizeof(*s));
    s->sem = handle;
    s->owner = 0;
    memcpy(s->name, full, strlen(full) + 1);
    return s;
}

int kmk_sem_acquire(KmkSem *sem, unsigned timeout_ms)
{
    if (!sem) return 0;
    if (timeout_ms == KMK_WAIT_INFINITE) {
        while (sem_wait(sem->sem) != 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        return 1;
    } else {
        uint64_t deadline = kmk_os_monotonic_ms() + timeout_ms;
        for (;;) {
            if (sem_trywait(sem->sem) == 0) return 1;
            if (errno != EAGAIN && errno != EINTR) return 0;
            {
                uint64_t now = kmk_os_monotonic_ms();
                uint64_t remain;
                struct timespec ts;
                if (now >= deadline) return 0;
                remain = deadline - now;
                if (remain > 5) remain = 5;
                ts.tv_sec = 0;
                ts.tv_nsec = (long)remain * 1000000L;
                (void)nanosleep(&ts, NULL);
            }
        }
    }
}

void kmk_sem_release(KmkSem *sem)
{
    if (!sem) return;
    while (sem_post(sem->sem) != 0) {
        if (errno == EINTR) continue;
        return;
    }
}

void kmk_sem_close(KmkSem *sem)
{
    if (!sem) return;
    if (sem->owner) (void)sem_unlink(sem->name);
    (void)sem_close(sem->sem);
    free(sem);
}

/* ================================================================== */
/* Time and process identity                                           */
/* ================================================================== */

uint64_t kmk_os_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void kmk_os_sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

unsigned long kmk_os_process_id(void)
{
    return (unsigned long)getpid();
}

unsigned long kmk_os_last_error(void)
{
    return (unsigned long)errno;
}

/* ================================================================== */
/* Filesystem                                                          */
/* ================================================================== */

int kmk_os_path_exists(const char *path)
{
    struct stat st;
    if (!path) return 0;
    return stat(path, &st) == 0;
}

int kmk_os_path_is_dir(const char *path)
{
    struct stat st;
    if (!path) return 0;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

uint64_t kmk_os_file_mtime(const char *path, int *exists)
{
    struct stat st;
    if (exists) *exists = 0;
    if (!path || stat(path, &st) != 0) return 0;
    if (exists) *exists = 1;
#ifdef __APPLE__
    return (uint64_t)st.st_mtimespec.tv_sec * 1000000000ULL +
           (uint64_t)st.st_mtimespec.tv_nsec;
#else
    return (uint64_t)st.st_mtim.tv_sec * 1000000000ULL +
           (uint64_t)st.st_mtim.tv_nsec;
#endif
}

uint64_t kmk_os_file_size(const char *path, int *exists)
{
    struct stat st;
    if (exists) *exists = 0;
    if (!path || stat(path, &st) != 0) return 0;
    if (exists) *exists = 1;
    return st.st_size > 0 ? (uint64_t)st.st_size : 0;
}

int kmk_os_read_entire_file(const char *path, char **data, size_t *len)
{
    int fd;
    struct stat st;
    char *buf;
    size_t size, total = 0;
    if (data) *data = NULL;
    if (len) *len = 0;
    if (!path) return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        errno = EISDIR;
        return 0;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > 256ULL * 1024 * 1024) {
        close(fd);
        errno = EFBIG;
        return 0;
    }
    size = (size_t)st.st_size;
    buf = (char *)p_alloc(size + 1);
    while (total < size) {
        ssize_t got = read(fd, buf + total, size - total);
        if (got < 0) {
            int e;
            if (errno == EINTR) continue;
            e = errno;
            free(buf);
            close(fd);
            errno = e;
            return 0;
        }
        if (got == 0) break;
        total += (size_t)got;
    }
    close(fd);
    buf[total] = '\0';
    if (data) *data = buf;
    else free(buf);
    if (len) *len = total;
    return 1;
}

int kmk_os_mkdir_one(const char *path)
{
    int e;
    if (mkdir(path, (mode_t)0777) == 0) return 1;
    e = errno;
    if (e == EEXIST && kmk_os_path_is_dir(path)) {
        errno = EEXIST;
        return 0;
    }
    errno = e;
    return -1;
}

int kmk_os_remove_dir(const char *path)
{
    return rmdir(path) == 0 ? 1 : 0;
}

int kmk_os_delete_file(const char *path)
{
    return unlink(path) == 0 ? 1 : 0;
}

int kmk_os_move_file(const char *from, const char *to, int replace_existing)
{
    if (!replace_existing) {
        struct stat st;
        if (lstat(to, &st) == 0) {
            errno = EEXIST;
            return 0;
        }
        if (errno != ENOENT) return 0;
    }
    return rename(from, to) == 0 ? 1 : 0;
}

int kmk_os_set_normal_attr(const char *path)
{
    struct stat st;
    mode_t want;
    if (stat(path, &st) != 0) return 0;
    want = st.st_mode | S_IRUSR | S_IWUSR;
    if (S_ISDIR(st.st_mode)) want |= S_IXUSR;
    if (want == st.st_mode) return 1;
    return chmod(path, want) == 0 ? 1 : 0;
}

int kmk_os_get_cwd(char *buf, size_t cap)
{
    if (!buf || cap == 0) return 0;
    return getcwd(buf, cap) != NULL ? 1 : 0;
}

int kmk_os_chdir(const char *path)
{
    return chdir(path) == 0 ? 1 : 0;
}

static int normalize_lexical_path(const char *in, char *out, size_t cap)
{
    const char *p = in;
    size_t o = 0;
    if (cap < 2) {
        errno = ENAMETOOLONG;
        return 0;
    }
    out[o++] = '/';
    while (*p) {
        const char *s;
        size_t n;
        while (*p == '/') p++;
        if (!*p) break;
        s = p;
        while (*p && *p != '/') p++;
        n = (size_t)(p - s);
        if (n == 1 && s[0] == '.') continue;
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            while (o > 1 && out[o - 1] != '/') o--;
            if (o > 1) o--;
            out[o] = '\0';
            continue;
        }
        if (o > 1) {
            if (o + 1 >= cap) {
                errno = ENAMETOOLONG;
                return 0;
            }
            out[o++] = '/';
        }
        if (o + n >= cap) {
            errno = ENAMETOOLONG;
            return 0;
        }
        memcpy(out + o, s, n);
        o += n;
    }
    out[o] = '\0';
    return 1;
}

int kmk_os_full_path(const char *path, char *buf, size_t cap)
{
    char resolved[PATH_MAX];
    char combined[KMK_PATH_MAX * 2];
    char cwd[KMK_PATH_MAX];
    if (!path || !buf || cap == 0) return 0;
    if (!*path) {
        return getcwd(buf, cap) != NULL ? 1 : 0;
    }
    /* Existing paths are canonicalised (like realpath); this also makes
       self-artifact comparison work when kmk is started through a symlink. */
    if (realpath(path, resolved) != NULL) {
        size_t n = strlen(resolved);
        if (n >= cap) {
            errno = ENAMETOOLONG;
            return 0;
        }
        memcpy(buf, resolved, n + 1);
        return 1;
    }
    /* Paths that do not exist yet (for example a target that is about to be
       linked) are made absolute and lexically normalised. */
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(combined)) {
            errno = ENAMETOOLONG;
            return 0;
        }
        memcpy(combined, path, strlen(path) + 1);
    } else {
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        if (strlen(cwd) + 1 + strlen(path) >= sizeof(combined)) {
            errno = ENAMETOOLONG;
            return 0;
        }
        {
            size_t clen = strlen(cwd);
            size_t plen = strlen(path);
            memcpy(combined, cwd, clen);
            combined[clen] = '/';
            memcpy(combined + clen + 1, path, plen + 1);
        }
    }
    return normalize_lexical_path(combined, buf, cap);
}

int kmk_os_get_module_path(char *buf, size_t cap)
{
    if (!buf || cap < 2) return 0;
#ifdef __linux__
    {
        ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
        if (n > 0 && (size_t)n < cap - 1) {
            buf[n] = '\0';
            return 1;
        }
    }
#elif defined(__APPLE__)
    {
        uint32_t size = (uint32_t)cap;
        if (_NSGetExecutablePath(buf, &size) == 0) return 1;
        errno = ENAMETOOLONG;
        return 0;
    }
#endif
    errno = ENOENT;
    return 0;
}

int kmk_os_setenv(const char *name, const char *value)
{
    if (!name) return 0;
    if (!value) return unsetenv(name) == 0 ? 1 : 0;
    return setenv(name, value, 1) == 0 ? 1 : 0;
}

struct KmkDirIter {
    char *dir;
    char **names;
    size_t count;
    size_t pos;
};

static int cmp_name_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

KmkDirIter *kmk_os_dir_open(const char *pattern)
{
    KmkDirIter *it;
    DIR *dir;
    struct dirent *de;
    const char *slash;
    const char *mask;
    char *dirpath;
    size_t cap = 32;
    if (!pattern || !*pattern) {
        errno = EINVAL;
        return NULL;
    }
    slash = strrchr(pattern, '/');
    if (slash) {
        size_t n = slash == pattern ? 1 : (size_t)(slash - pattern);
        dirpath = (char *)p_alloc(n + 1);
        memcpy(dirpath, pattern, n);
        dirpath[n] = '\0';
        mask = slash + 1;
    } else {
        dirpath = (char *)p_alloc(2);
        strcpy(dirpath, ".");
        mask = pattern;
    }
    if (!*mask) mask = "*";
    dir = opendir(dirpath);
    if (!dir) {
        int e = errno;
        free(dirpath);
        errno = e;
        return NULL;
    }
    it = (KmkDirIter *)p_alloc(sizeof(*it));
    memset(it, 0, sizeof(*it));
    it->dir = dirpath;
    it->names = (char **)p_alloc(cap * sizeof(char *));
    for (;;) {
        errno = 0;
        de = readdir(dir);
        if (!de) break;
        if (fnmatch(mask, de->d_name, 0) != 0) continue;
        if (it->count == cap) {
            char **grown;
            cap *= 2;
            grown = (char **)realloc(it->names, cap * sizeof(char *));
            if (!grown) {
                fputs("kmk: out of memory\n", stderr);
                exit(2);
            }
            it->names = grown;
        }
        it->names[it->count] = (char *)p_alloc(strlen(de->d_name) + 1);
        strcpy(it->names[it->count], de->d_name);
        it->count++;
    }
    closedir(dir);
    if (it->count > 1)
        qsort(it->names, it->count, sizeof(char *), cmp_name_ptr);
    return it;
}

int kmk_os_dir_next(KmkDirIter *it, KmkDirEntry *entry)
{
    const char *name;
    char *full;
    size_t need;
    struct stat lst;
    if (!it || !entry || it->pos >= it->count) return 0;
    name = it->names[it->pos++];
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->is_dir = 0;
    entry->is_reparse = 0;
    entry->size = 0;
    need = strlen(it->dir) + 1 + strlen(name) + 1;
    full = (char *)p_alloc(need);
    snprintf(full, need, "%s/%s", it->dir, name);
    if (lstat(full, &lst) == 0) {
        struct stat st;
        entry->is_reparse = S_ISLNK(lst.st_mode) ? 1 : 0;
        if (stat(full, &st) == 0) {
            entry->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
            if (st.st_size > 0) entry->size = (uint64_t)st.st_size;
        }
    }
    free(full);
    return 1;
}

void kmk_os_dir_close(KmkDirIter *it)
{
    size_t i;
    if (!it) return;
    for (i = 0; i < it->count; i++) free(it->names[i]);
    free(it->names);
    free(it->dir);
    free(it);
}

/* ================================================================== */
/* popen-style helper used by GNU Make $(shell) / !=                   */
/* ================================================================== */

FILE *kmk_os_popen(const char *command, const char *mode)
{
    return popen(command, mode);
}

int kmk_os_pclose(FILE *pipe)
{
    int status = pclose(pipe);
    if (status == -1) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

/* ================================================================== */
/* Configuration file and shell selection                              */
/* ================================================================== */

static int cfg_loaded;
static char cfg_path_prepend[32700];
static char cfg_shell[KMK_PATH_MAX];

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
    int have = 0;
    if (cfg_loaded) return;
    cfg_loaded = 1;
    cfg_path_prepend[0] = cfg_shell[0] = '\0';
    if (kmk_os_get_cwd(cwd, sizeof(cwd))) {
        snprintf(cand, sizeof(cand), "%s/kmk.conf", cwd);
        if (kmk_os_read_entire_file(cand, &data, &len)) have = 1;
    }
    if (!have && kmk_os_get_module_path(exe, sizeof(exe))) {
        char *slash = strrchr(exe, '/');
        if (slash) {
            if (slash == exe) exe[1] = '\0';
            else *slash = '\0';
        } else {
            strcpy(exe, ".");
        }
        snprintf(cand, sizeof(cand), "%s/kmk.conf", exe);
        if (kmk_os_read_entire_file(cand, &data, &len)) have = 1;
    }
    if (!have) return;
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
            if (strcasecmp(key, "path_prepend") == 0)
                snprintf(cfg_path_prepend, sizeof(cfg_path_prepend), "%s", val);
            else if (strcasecmp(key, "shell") == 0)
                snprintf(cfg_shell, sizeof(cfg_shell), "%s", val);
        }
    }
    free(data);
}

static int is_executable_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           access(path, X_OK) == 0;
}

static int resolve_program(const char *name, char *out, size_t outcap)
{
    char resolved[PATH_MAX];
    if (!name || !*name) return 0;
    if (strchr(name, '/') != NULL) {
        if (!is_executable_file(name)) return 0;
        if (realpath(name, resolved) != NULL) {
            if (strlen(resolved) >= outcap) {
                errno = ENAMETOOLONG;
                return 0;
            }
            strcpy(out, resolved);
        } else {
            if (strlen(name) >= outcap) return 0;
            strcpy(out, name);
        }
        return 1;
    }
    {
        const char *pathenv = getenv("PATH");
        char *copy;
        char *save = NULL;
        char *tok;
        if (!pathenv || !*pathenv) pathenv = "/usr/local/bin:/usr/bin:/bin";
        copy = (char *)p_alloc(strlen(pathenv) + 1);
        strcpy(copy, pathenv);
        for (tok = strtok_r(copy, ":", &save); tok;
             tok = strtok_r(NULL, ":", &save)) {
            char *cand;
            size_t need;
            if (!*tok) tok = ".";
            need = strlen(tok) + 1 + strlen(name) + 1;
            cand = (char *)p_alloc(need);
            snprintf(cand, need, "%s/%s", tok, name);
            if (is_executable_file(cand)) {
                if (realpath(cand, resolved) != NULL &&
                    strlen(resolved) < outcap) {
                    strcpy(out, resolved);
                    free(cand);
                    free(copy);
                    return 1;
                }
                if (strlen(cand) < outcap) {
                    strcpy(out, cand);
                    free(cand);
                    free(copy);
                    return 1;
                }
            }
            free(cand);
        }
        free(copy);
    }
    return 0;
}

static int looks_like_sh(const char *path)
{
    static const char *names[] = {"sh",   "bash", "dash", "zsh",
                                  "ash",  "ksh",  "mksh", NULL};
    const char *base = strrchr(path, '/');
    int i;
    base = base ? base + 1 : path;
    for (i = 0; names[i]; i++)
        if (strcmp(base, names[i]) == 0) return 1;
    return 0;
}

int kmk_os_resolve_shell(KmkShell *shell, int make_mode,
                         const char *requested_shell)
{
    const char *forced;
    char found[KMK_PATH_MAX];
    cfg_load_once();
    shell->path[0] = '\0';
    shell->is_sh = 0;
    if (cfg_shell[0] && resolve_program(cfg_shell, found, sizeof(found)))
        goto use;
    forced = getenv("KMK_SHELL");
    if (forced && *forced &&
        resolve_program(forced, found, sizeof(found)))
        goto use;
    if (make_mode && requested_shell) {
        char *copy = (char *)p_alloc(strlen(requested_shell) + 1);
        char *v = copy;
        size_t n;
        strcpy(copy, requested_shell);
        while (*v && isspace((unsigned char)*v)) v++;
        n = strlen(v);
        while (n > 0 && isspace((unsigned char)v[n - 1])) v[--n] = '\0';
        if (*v && resolve_program(v, found, sizeof(found))) {
            free(copy);
            goto use;
        }
        free(copy);
    }
    if (resolve_program("/bin/sh", found, sizeof(found))) goto use;
    if (resolve_program("sh", found, sizeof(found))) goto use;
    snprintf(shell->path, sizeof(shell->path), "%s", "/bin/sh");
    shell->is_sh = 1;
    return 1;
use:
    snprintf(shell->path, sizeof(shell->path), "%s", found);
    shell->is_sh = looks_like_sh(found);
    return 1;
}

/* ================================================================== */
/* Shell command execution                                             */
/* ================================================================== */

typedef struct BStr {
    char *data;
    size_t len;
    size_t cap;
} BStr;

static void bstr_put(BStr *b, const char *data, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        char *grown;
        while (cap < b->len + n + 1) cap *= 2;
        grown = (char *)realloc(b->data, cap);
        if (!grown) {
            fputs("kmk: out of memory\n", stderr);
            exit(2);
        }
        b->data = grown;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void capture_append(BStr *out, const char *data, size_t n,
                           int *truncated)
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

KmkProcessResult kmk_os_run_shell(const KmkShell *shell, const char *command)
{
    KmkProcessResult res;
    int pipefd[2];
    pid_t pid;
    BStr out;
    int truncated = 0;
    int status = 0;
    char chunk[8192];
    memset(&res, 0, sizeof(res));
    memset(&out, 0, sizeof(out));
    res.exit_code = -1;
    if (!command || !*command) {
        res.output = (char *)p_alloc(sizeof("empty command\n"));
        strcpy(res.output, "empty command\n");
        res.output_len = strlen(res.output);
        return res;
    }
    if (!shell || !shell->path[0]) {
        res.output = (char *)p_alloc(sizeof("kmk: no shell configured\n"));
        strcpy(res.output, "kmk: no shell configured\n");
        res.output_len = strlen(res.output);
        return res;
    }
    if (pipe(pipefd) != 0) {
        char msg[KMK_PATH_MAX + 128];
        snprintf(msg, sizeof(msg), "kmk: pipe failed: %s\n", strerror(errno));
        res.output = (char *)p_alloc(strlen(msg) + 1);
        strcpy(res.output, msg);
        res.output_len = strlen(res.output);
        return res;
    }
    (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    pid = fork();
    if (pid < 0) {
        char msg[KMK_PATH_MAX + 128];
        int e = errno;
        close(pipefd[0]);
        close(pipefd[1]);
        snprintf(msg, sizeof(msg),
                 "kmk: could not fork shell '%s' (error %d: %s)\n",
                 shell->path, e, strerror(e));
        res.output = (char *)p_alloc(strlen(msg) + 1);
        strcpy(res.output, msg);
        res.output_len = strlen(res.output);
        return res;
    }
    if (pid == 0) {
        int devnull;
        char *argv[4];
        static const char err_prefix[] = "kmk: could not start shell: ";
        ssize_t ignored;
        devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            if (devnull != STDIN_FILENO) {
                (void)dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
        }
        (void)dup2(pipefd[1], STDOUT_FILENO);
        (void)dup2(pipefd[1], STDERR_FILENO);
        if (pipefd[1] != STDOUT_FILENO && pipefd[1] != STDERR_FILENO)
            close(pipefd[1]);
        if (pipefd[0] != STDIN_FILENO && pipefd[0] != STDOUT_FILENO &&
            pipefd[0] != STDERR_FILENO)
            close(pipefd[0]);
        argv[0] = (char *)shell->path;
        argv[1] = (char *)"-c";
        argv[2] = (char *)command;
        argv[3] = NULL;
        execv(shell->path, argv);
        ignored = write(STDERR_FILENO, err_prefix, sizeof(err_prefix) - 1);
        ignored = write(STDERR_FILENO, shell->path, strlen(shell->path));
        ignored = write(STDERR_FILENO, "\n", 1);
        (void)ignored;
        _exit(127);
    }
    res.started = 1;
    close(pipefd[1]);
    for (;;) {
        ssize_t got = read(pipefd[0], chunk, sizeof(chunk));
        if (got > 0) {
            capture_append(&out, chunk, (size_t)got, &truncated);
            continue;
        }
        if (got == 0) break;
        if (errno == EINTR) continue;
        break;
    }
    close(pipefd[0]);
    for (;;) {
        pid_t w = waitpid(pid, &status, 0);
        if (w == pid) break;
        if (w < 0 && errno == EINTR) continue;
        status = 0;
        break;
    }
    if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) res.exit_code = 128 + WTERMSIG(status);
    else res.exit_code = -1;
    if (!out.data) {
        out.data = (char *)p_alloc(1);
        out.data[0] = '\0';
        out.len = 0;
    }
    res.output = out.data;
    res.output_len = strlen(out.data);
    res.truncated = truncated;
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

int kmk_console_open(KmkConsole *console)
{
    const char *term;
    if (!console) return 0;
    console->impl = NULL;
    console->native = 0;
    if (!isatty(STDOUT_FILENO)) return 0;
    term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return 0;
    /* POSIX terminals speak ANSI natively; no output mode switch is needed.
       kmk does not read terminal input, so the input flags stay untouched. */
    console->native = 1;
    return 1;
}

int kmk_console_size(KmkConsole *console, int *cols, int *rows)
{
    struct winsize ws;
    if (!console || !console->native) return 0;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) return 0;
    if (ws.ws_col == 0 || ws.ws_row == 0) return 0;
    *cols = (int)ws.ws_col;
    *rows = (int)ws.ws_row;
    if (*cols < 5) *cols = 5;
    if (*rows < 3) *rows = 3;
    return 1;
}

void kmk_console_restore(KmkConsole *console)
{
    if (!console) return;
    console->impl = NULL;
    console->native = 0;
}

int kmk_os_write_stdout(const char *data, size_t len)
{
    while (len > 0) {
        ssize_t wrote = write(STDOUT_FILENO, data, len);
        if (wrote < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (wrote == 0) return 0;
        data += wrote;
        len -= (size_t)wrote;
    }
    return 1;
}

/* ================================================================== */
/* Self-replacement helpers                                            */
/* ================================================================== */

int kmk_os_internal_mode(int argc, char **argv, int *exit_code)
{
    (void)argc;
    (void)argv;
    (void)exit_code;
    /* POSIX has no delayed-cleanup helper mode. */
    return 0;
}

int kmk_os_finish_self_replace(const char *new_exe, const char *backup)
{
    (void)new_exe;
    if (!backup) return 0;
    /* The backup is the previous executable image of the running process.
       On POSIX an unlinked executable keeps running, so deleting it here
       behaves like the Windows delayed-cleanup helper. */
    if (unlink(backup) == 0 || errno == ENOENT) return 1;
    return 0;
}

/* ================================================================== */
/* Environment preparation                                             */
/* ================================================================== */

static int path_list_contains(const char *path, const char *dir)
{
    size_t dlen = strlen(dir);
    const char *p = path;
    while (dlen > 0 && dir[dlen - 1] == '/') dlen--;
    while (p && *p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        size_t trimmed = len;
        while (trimmed > 0 && p[trimmed - 1] == '/') trimmed--;
        if (trimmed == dlen && strncmp(p, dir, dlen) == 0) return 1;
        p = colon ? colon + 1 : NULL;
    }
    return 0;
}

void kmk_os_prepare_environment(int make_mode)
{
    const char *pathenv;
    char *copy, *save = NULL, *tok;
    char *prefix;
    size_t plen = 0;
    (void)make_mode;
    cfg_load_once();
    if (!cfg_path_prepend[0]) return;
    pathenv = getenv("PATH");
    if (!pathenv) pathenv = "";
    prefix = (char *)p_alloc(strlen(cfg_path_prepend) * 2 + 2);
    prefix[0] = '\0';
    copy = (char *)p_alloc(strlen(cfg_path_prepend) + 1);
    strcpy(copy, cfg_path_prepend);
    for (tok = strtok_r(copy, ":", &save); tok;
         tok = strtok_r(NULL, ":", &save)) {
        size_t n;
        tok = cfg_trim(tok);
        n = strlen(tok);
        if (n >= 2 &&
            ((tok[0] == '"' && tok[n - 1] == '"') ||
             (tok[0] == '\'' && tok[n - 1] == '\''))) {
            tok[n - 1] = '\0';
            tok++;
            n -= 2;
        }
        if (n == 0 || !kmk_os_path_is_dir(tok)) continue;
        if (path_list_contains(pathenv, tok)) continue;
        if (plen) prefix[plen++] = ':';
        memcpy(prefix + plen, tok, n);
        plen += n;
    }
    free(copy);
    if (plen > 0) {
        char *combined =
            (char *)p_alloc(plen + 1 + strlen(pathenv) + 1);
        memcpy(combined, prefix, plen);
        combined[plen] = ':';
        strcpy(combined + plen + 1, pathenv);
        (void)setenv("PATH", combined, 1);
        free(combined);
    }
    free(prefix);
}
