/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
/* Ends the process when the plugin uses a mutex before its initialization or
 * after its destruction. Linux accepts a mutex of zeros, so no other test sees
 * this mistake there, but on Windows it crashes OBS (issue #153).
 *
 * The functions replace those of the C library for the whole process. Only calls
 * from the plugin are checked. The mutexes of the other libraries are known too:
 * when one of their functions ends with a jump to a function here, the plugin
 * that called it looks like the caller. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <search.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORTED __attribute__((visibility("default")))

static void *g_known; // tree of the addresses of all initialized mutexes
static atomic_flag g_busy = ATOMIC_FLAG_INIT;

static void *original(const char *name)
{
    void *function = dlsym(RTLD_NEXT, name);
    if (!function) {
        abort();
    }
    return function;
}

#define ORIGINAL(name)                                                     \
    static _Atomic(void *) cached;                                         \
    if (!atomic_load(&cached)) {                                           \
        atomic_store(&cached, original(#name));                            \
    }                                                                      \
    __typeof__(&name) next = (__typeof__(&name))atomic_load(&cached)

static int compare(const void *a, const void *b)
{
    return (a > b) - (a < b);
}

static void *with_known(void *(*action)(const pthread_mutex_t *), const pthread_mutex_t *mutex)
{
    while (atomic_flag_test_and_set(&g_busy)) {
    }
    void *result = action(mutex);
    atomic_flag_clear(&g_busy);
    return result;
}

static void *add(const pthread_mutex_t *mutex)
{
    return tsearch(mutex, &g_known, compare);
}

static void *find(const pthread_mutex_t *mutex)
{
    return tfind(mutex, &g_known, compare);
}

static void *forget(const pthread_mutex_t *mutex)
{
    return tdelete(mutex, &g_known, compare);
}

// Where the plugin is in memory. Unknown, and nothing is checked, until it is loaded.
static _Atomic(const char *) g_plugin_start;
static _Atomic(const char *) g_plugin_end;

static int find_plugin(struct dl_phdr_info *info, size_t size, void *param)
{
    (void)size;
    (void)param;
    if (!strstr(info->dlpi_name, "c64stream.so")) {
        return 0;
    }
    size_t end = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const size_t segment_end = info->dlpi_phdr[i].p_vaddr + info->dlpi_phdr[i].p_memsz;
        if (info->dlpi_phdr[i].p_type == PT_LOAD && segment_end > end) {
            end = segment_end;
        }
    }
    atomic_store(&g_plugin_start, (const char *)info->dlpi_addr);
    atomic_store(&g_plugin_end, (const char *)info->dlpi_addr + end);
    return 1;
}

bool mutex_check_start(void)
{
    return dl_iterate_phdr(find_plugin, NULL) == 1;
}

static bool in_plugin(const void *address)
{
    return (const char *)address < atomic_load(&g_plugin_end) && (const char *)address >= atomic_load(&g_plugin_start);
}

static void check(const char *function, const pthread_mutex_t *mutex, const void *caller)
{
    Dl_info owner;
    // One with PTHREAD_MUTEX_INITIALIZER is in the data of a library.
    if (!in_plugin(caller) || with_known(find, mutex) || dladdr(mutex, &owner)) {
        return;
    }
    fprintf(stderr, "MUTEX CHECK: %s of a mutex that is not initialized, at c64stream.so+0x%zx\n", function,
            (size_t)((const char *)caller - atomic_load(&g_plugin_start)));
    fflush(stderr);
    abort();
}

EXPORTED int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes)
{
    ORIGINAL(pthread_mutex_init);
    const int result = next(mutex, attributes);
    if (result == 0) {
        with_known(add, mutex);
    }
    return result;
}

EXPORTED int pthread_mutex_destroy(pthread_mutex_t *mutex)
{
    ORIGINAL(pthread_mutex_destroy);
    check("destruction", mutex, __builtin_return_address(0));
    with_known(forget, mutex);
    return next(mutex);
}

EXPORTED int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    ORIGINAL(pthread_mutex_lock);
    check("lock", mutex, __builtin_return_address(0));
    return next(mutex);
}

EXPORTED int pthread_mutex_trylock(pthread_mutex_t *mutex)
{
    ORIGINAL(pthread_mutex_trylock);
    check("trylock", mutex, __builtin_return_address(0));
    return next(mutex);
}

EXPORTED int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    ORIGINAL(pthread_mutex_unlock);
    check("unlock", mutex, __builtin_return_address(0));
    return next(mutex);
}
