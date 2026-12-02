#define _POSIX_C_SOURCE 200809L
#include "runtime.h"
#include "runtime_debug.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

bool recomp_save_image(const char *path, const uint8_t *bytes, size_t size) {
    if (!path)
        return true;
    size_t length = strlen(path) + 16;
    char *temp = malloc(length);
    if (!temp)
        return false;
    snprintf(temp, length, "%s.tmp.XXXXXX", path);
#ifdef _WIN32
    wchar_t *destination = recomp_wide_path(path);
    wchar_t *temporary = NULL;
    int fd = -1;
    /* Exclusive creation prevents concurrent saves from sharing a temporary. */
    static _Thread_local unsigned sequence;
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        snprintf(temp, length, "%s.%08x.tmp", path, (unsigned)GetCurrentThreadId() ^ ++sequence);
        free(temporary);
        temporary = recomp_wide_path(temp);
        if (!temporary || !destination)
            break;
        if (!_wsopen_s(&fd, temporary, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _SH_DENYRW, _S_IREAD | _S_IWRITE))
            break;
        if (errno != EEXIST)
            break;
    }
    bool okay = fd >= 0;
    if (okay) {
        size_t written = 0;
        while (written < size) {
            int count = _write(fd, bytes + written, (unsigned)(size - written));
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                okay = false;
                break;
            }
            written += (size_t)count;
        }
        if (okay && _commit(fd))
            okay = false;
        if (_close(fd))
            okay = false;
        if (okay && !MoveFileExW(temporary, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            okay = false;
    }
    if (!okay && fd >= 0)
        _wunlink(temporary);
    free(temporary);
    free(destination);
#else
    int fd = mkstemp(temp);
    bool okay = fd >= 0;
    if (okay) {
        size_t written = 0;
        while (written < size) {
            ssize_t count = write(fd, bytes + written, size - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                okay = false;
                break;
            }
            written += (size_t)count;
        }
        if (okay && fsync(fd))
            okay = false;
        if (close(fd))
            okay = false;
        if (okay && rename(temp, path))
            okay = false;
    }
    if (!okay && fd >= 0)
        unlink(temp);
#endif
    RECOMP_LOG("save", "save persist path=%s bytes=%zu result=%s", path, size, okay ? "ok" : "failed");
    free(temp);
    return okay;
}
