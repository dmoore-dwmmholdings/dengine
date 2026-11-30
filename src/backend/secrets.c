/* Secret files (DENG-956, Disegno DBE-R31).
 *
 * A host keeps signing keys and admin tokens either in the OS secret store or in a file that only
 * the service account can read. de_backend_secret_file_read() is the file path: it refuses a file
 * that another account could read, so a bad deployment fails at start instead of leaking keys.
 * Error messages name the path and the reason, never the content. */
#include "backend/backend_internal.h"

#include <string.h>

#if defined(_WIN32)

de_result de_backend_secret_file_read(const char *path, u8 *out, u32 cap, u32 *len) {
    if (len)
        *len = 0;
    if (!path || !out || !len) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file: bad argument");
    (void)cap;
    /* No ACL check exists yet on Windows, so fail closed: use the OS secret store instead. */
    return DE_FAIL(DE_ERR_UNSUPPORTED, "secret file %s: permission check not available on Windows",
                   path);
}

#else

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

de_result de_backend_secret_file_read(const char *path, u8 *out, u32 cap, u32 *len) {
    if (len)
        *len = 0;
    if (!path || !out || !len) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file: bad argument");
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return DE_FAIL(errno == ENOENT ? DE_ERR_NOT_FOUND : DE_ERR_IO,
                       "secret file %s: cannot open (errno %d)", path, errno);
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return DE_FAIL(DE_ERR_IO, "secret file %s: cannot stat", path);
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: not a regular file", path);
    }
    if ((st.st_mode & 077) != 0) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: readable by other accounts (mode %03o); use mode 600",
                       path, (unsigned)(st.st_mode & 0777));
    }
    if (st.st_uid != geteuid()) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: not owned by the service account", path);
    }
    if (st.st_size < 0 || (u64)st.st_size > cap) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: larger than %u bytes", path,
                       (unsigned)cap);
    }
    u32 got = 0;
    while (got < (u32)st.st_size) {
        ssize_t r = read(fd, out + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (u32)r;
    }
    close(fd);
    if (got != (u32)st.st_size) {
        memset(out, 0, cap);
        return DE_FAIL(DE_ERR_IO, "secret file %s: short read", path);
    }
    /* Trailing newlines are an editor artefact, not part of the secret. */
    while (got > 0 && (out[got - 1] == '\n' || out[got - 1] == '\r')) got--;
    *len = got;
    return DE_OK;
}

#endif
