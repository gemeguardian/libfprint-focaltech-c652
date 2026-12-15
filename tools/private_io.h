// SPDX-License-Identifier: LGPL-2.1-or-later
// Shared by diagnostic tools: biometric exports must not depend on umask.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int private_mkdir(const char *path)
{
    if (mkdir(path, 0700) != 0 && errno != EEXIST) return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    int result = fstat(fd, &st);
    if (result == 0 && st.st_uid != geteuid()) { errno = EPERM; result = -1; }
    if (result == 0) result = fchmod(fd, 0700);
    int saved = errno;
    close(fd); errno = saved;
    return result;
}

static inline int private_write_file(const char *path, const void *data, size_t size)
{
    char *temp = (char *)malloc(strlen(path) + sizeof ".tmp.XXXXXX");
    if (!temp) { errno = ENOMEM; return -1; }
    sprintf(temp, "%s.tmp.XXXXXX", path);
    int fd = mkstemp(temp); // 0600; same directory for atomic rename.
    if (fd < 0) { int saved = errno; free(temp); errno = saved; return -1; }
    int result = fchmod(fd, 0600);
    const char *bytes = (const char *)data;
    while (result == 0 && size > 0) {
        ssize_t n = write(fd, bytes, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (n == 0) errno = EIO; result = -1; break; }
        bytes += n; size -= (size_t)n;
    }
    int saved = errno;
    if (close(fd) != 0 && result == 0) { result = -1; saved = errno; }
    if (result == 0 && rename(temp, path) != 0) { result = -1; saved = errno; }
    if (result != 0) unlink(temp);
    free(temp); errno = saved;
    return result;
}
