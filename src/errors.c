// Errors as Go's os package and netfs word them, and which of them may pass (the Rust's
// errors.rs, over goos's PathError and wording).
#include <string.h>

#include "internal.h"

str netfs_error_text(const struct netfs_error *e) {
    return error_text(&e->text);
}

void netfs_error_copy(struct netfs_error *to, const struct netfs_error *from) {
    if (to != from) {
        memcpy(to, from, sizeof *to);
    }
}

void netfs_path_error(struct netfs_error *e, str op, str path, int32_t code) {
    struct buf why;
    buf_init(&why, alloc_heap());
    netfs_os_text(code, &why);
    *e = (struct netfs_error){.code = code};
    error_set(&e->text, "%.*s %.*s: %.*s", NETFS_S(op), NETFS_S(path), NETFS_S(buf_str(&why)));
    buf_drop(&why);
}

void netfs_go_error(struct netfs_error *e, str op, str path, const char *words) {
    *e = (struct netfs_error){};
    error_set(&e->text, "%.*s %.*s: %s", NETFS_S(op), NETFS_S(path), words);
}

static bool one_of(int32_t code, const int32_t *codes, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (codes[i] == code) {
            return true;
        }
    }
    return false;
}

// Go's syscall.Errno.Is for fs.ErrNotExist, fs.ErrExist and fs.ErrPermission.
#ifdef _WIN32
static const int32_t not_exist[] = {2, 3, 53}; // FILE_NOT_FOUND, PATH_NOT_FOUND, BAD_NETPATH
static const int32_t exist[] = {183, 80, 145}; // ALREADY_EXISTS, FILE_EXISTS, DIR_NOT_EMPTY
static const int32_t permission[] = {5};       // ACCESS_DENIED
#else
#include <errno.h>
static const int32_t not_exist[] = {ENOENT};
static const int32_t exist[] = {EEXIST, ENOTEMPTY};
static const int32_t permission[] = {EACCES, EPERM};
#endif

bool netfs_is_not_exist(const struct netfs_error *e) {
    return !e->gave_up && e->code != 0 && one_of(e->code, not_exist, sizeof not_exist / sizeof not_exist[0]);
}

bool netfs_is_exist(const struct netfs_error *e) {
    return !e->gave_up && e->code != 0 && one_of(e->code, exist, sizeof exist / sizeof exist[0]);
}

bool netfs_is_permission(const struct netfs_error *e) {
    return !e->gave_up && e->code != 0 && one_of(e->code, permission, sizeof permission / sizeof permission[0]);
}

bool netfs_transient(const struct netfs_error *e) {
#ifdef _WIN32
    // Windows' errors for a network path that may answer a moment later. Not-found, access denied,
    // a refused logon and a share name the server doesn't have are answers, so they are not among
    // them.
    static const int32_t transient[] = {
        51,   // ERROR_REM_NOT_LIST: the remote computer is not available
        53,   // ERROR_BAD_NETPATH: the network path was not found
        54,   // ERROR_NETWORK_BUSY
        55,   // ERROR_DEV_NOT_EXIST: the network resource is no longer available
        58,   // ERROR_BAD_NET_RESP: the server can't do the request now
        59,   // ERROR_UNEXP_NET_ERR: an unexpected network error occurred
        64,   // ERROR_NETNAME_DELETED: the network name is no longer available
        121,  // ERROR_SEM_TIMEOUT: the semaphore timeout period has expired
        240,  // ERROR_VC_DISCONNECTED: the session was canceled
        1201, // ERROR_CONNECTION_UNAVAIL
        1222, // ERROR_NO_NETWORK
        1225, // ERROR_CONNECTION_REFUSED
        1226, // ERROR_GRACEFUL_DISCONNECT
        1229, // ERROR_CONNECTION_INVALID
        1231, // ERROR_NETWORK_UNREACHABLE
        1232, // ERROR_HOST_UNREACHABLE
        1234, // ERROR_PORT_UNREACHABLE
        1235, // ERROR_REQUEST_ABORTED
        1236, // ERROR_CONNECTION_ABORTED
        1460, // ERROR_TIMEOUT
        5035, // ERROR_NETWORK_NOT_AVAILABLE
    };
    return e->code != 0 && one_of(e->code, transient, sizeof transient / sizeof transient[0]);
#else
    (void)e;
    return false;
#endif
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

void netfs_one_line(const struct netfs_error *e, struct buf *out) {
    str t = netfs_error_text(e);
    size_t start = out->len;
    size_t i = 0;
    while (i < t.len) {
        while (i < t.len && is_space(t.ptr[i])) {
            i++;
        }
        size_t from = i;
        while (i < t.len && !is_space(t.ptr[i])) {
            i++;
        }
        if (i > from) {
            if (out->len > start) {
                buf_put_byte(out, ' ');
            }
            buf_put(out, str_slice(t, from, i - from));
        }
    }
    if (out->len > start && out->ptr[out->len - 1] == '.') {
        out->len--;
    }
}
