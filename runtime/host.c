#define _POSIX_C_SOURCE 200809L
#include "host.h"
#include <errno.h>
#include <sys/stat.h>
#include <string.h>
#include "recomp.h"
#ifdef __EMSCRIPTEN__
#include <stdatomic.h>
#endif

#ifdef _WIN32
#include <windows.h>
#include <stdlib.h>

wchar_t *recomp_wide_path(const char *path) {
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    unsigned page = CP_UTF8;
    if (!length) {
        page = CP_ACP;
        length = MultiByteToWideChar(page, 0, path, -1, NULL, 0);
    }
    wchar_t *wide = length ? malloc((size_t)length * sizeof(*wide)) : NULL;
    if (wide && !MultiByteToWideChar(page, 0, path, -1, wide, length)) {
        free(wide);
        return NULL;
    }
    return wide;
}

int clock_gettime(int clock, struct timespec *value) {
    if (!value) {
        errno = EINVAL;
        return -1;
    }
    if (clock == CLOCK_MONOTONIC) {
        LARGE_INTEGER count, frequency;
        if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&count)) {
            errno = EIO;
            return -1;
        }
        value->tv_sec = (time_t)(count.QuadPart / frequency.QuadPart);
        value->tv_nsec = (long)((count.QuadPart % frequency.QuadPart) * INT64_C(1000000000) / frequency.QuadPart);
    } else if (clock == CLOCK_THREAD_CPUTIME_ID) {
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
            errno = EIO;
            return -1;
        }
        uint64_t ticks = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
        ticks += ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
        value->tv_sec = (time_t)(ticks / UINT64_C(10000000));
        value->tv_nsec = (long)(ticks % UINT64_C(10000000)) * 100;
    } else {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int nanosleep(const struct timespec *duration, struct timespec *remaining) {
    if (!duration || duration->tv_sec < 0 || duration->tv_nsec < 0 || duration->tv_nsec >= 1000000000) {
        errno = EINVAL;
        return -1;
    }
    uint64_t ticks = (uint64_t)duration->tv_sec * UINT64_C(10000000) + (duration->tv_nsec + 99) / 100;
    if (ticks) {
        /* Coarse timers can oversleep a VI or AI deadline by a full system
         * tick. Use precise one-shot waits where the OS supports them. */
        HANDLE timer =
            CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!timer && GetLastError() == ERROR_INVALID_PARAMETER)
            timer = CreateWaitableTimerW(NULL, FALSE, NULL);
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)ticks;
        if (!timer) {
            errno = EIO;
            return -1;
        }
        BOOL armed = SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        DWORD waited = armed ? WaitForSingleObject(timer, INFINITE) : WAIT_FAILED;
        CloseHandle(timer);
        if (waited != WAIT_OBJECT_0) {
            errno = EIO;
            return -1;
        }
    }
    if (remaining)
        *remaining = (struct timespec){0};
    return 0;
}

int clock_nanosleep(int clock, int flags, const struct timespec *value, struct timespec *remaining) {
    if (clock != CLOCK_MONOTONIC || (flags != 0 && flags != TIMER_ABSTIME) || !value || value->tv_sec < 0 ||
        value->tv_nsec < 0 || value->tv_nsec >= 1000000000)
        return EINVAL;
    struct timespec delay = *value;
    if (flags == TIMER_ABSTIME) {
        struct timespec now;
        if (clock_gettime(clock, &now))
            return errno;
        delay.tv_sec -= now.tv_sec;
        delay.tv_nsec -= now.tv_nsec;
        if (delay.tv_nsec < 0) {
            delay.tv_sec--;
            delay.tv_nsec += 1000000000;
        }
        if (delay.tv_sec < 0)
            return 0;
    }
    return nanosleep(&delay, remaining) ? errno : 0;
}

int setenv(const char *name, const char *value, int overwrite) {
    if (!overwrite && getenv(name))
        return 0;
    int error = _putenv_s(name, value);
    if (error)
        errno = error;
    return error ? -1 : 0;
}
#endif

uint64_t recomp_monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec < 0 ||
        (uint64_t)now.tv_sec > (UINT64_MAX - (uint64_t)now.tv_nsec) / UINT64_C(1000000000))
        recomp_fail("monotonic clock unavailable or exhausted", 0);
    uint64_t ns = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
#ifdef __EMSCRIPTEN__
    /* Browser workers have independently rounded performance time origins.
     * Emscripten's summed timestamps can regress at a worker handoff (observed
     * at 256 ns). Expose one shared monotonic timeline to guest clocks/pacing. */
    static _Atomic uint64_t latest;
    uint64_t previous = atomic_load_explicit(&latest, memory_order_relaxed);
    while (previous < ns &&
           !atomic_compare_exchange_weak_explicit(&latest, &previous, ns, memory_order_relaxed, memory_order_relaxed)) {
    }
    if (previous > ns)
        ns = previous;
#endif
    return ns;
}

bool recomp_create_directories(const char *path) {
    char buffer[4096];
    if (!path || !*path || strlen(path) >= sizeof(buffer))
        return false;
    strcpy(buffer, path);
    for (char *p = buffer + 1;; p++) {
        if (*p != '/' && *p != '\\' && *p)
            continue;
        char saved = *p;
        *p = 0;
#ifdef _WIN32
        /* Skip a drive root, e.g. C:, which already exists. */
        if (!(p == buffer + 2 && buffer[1] == ':')) {
            wchar_t *wide = recomp_wide_path(buffer);
            bool ok = wide && (!_wmkdir(wide) || errno == EEXIST);
            free(wide);
            if (!ok)
                return false;
        }
#else
        if (mkdir(buffer, 0755) && errno != EEXIST)
            return false;
#endif
        *p = saved;
        if (!saved)
            break;
    }
    return true;
}
