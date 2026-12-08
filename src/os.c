// house: os
// The file system calls a netfs makes (the Rust's oscalls.rs), failing as Go's os package fails:
// the same operation names in the error, the system's error code kept for the transient check,
// and a folder opened for reading failing at its first read, as Go's does. ix/platform's file
// calls word their failures its own way and keep no error code, and the share a drive is mapped to
// is netfs's alone, so the calls stay in this OS file of its own (kb c-world-platforms).
#include <stdlib.h>
#include <string.h>

#include "internal.h"

str netfs_basename(str name) {
#ifdef _WIN32
    if (name.len == 2 && name.ptr[1] == ':') {
        return STR(".");
    }
    if (name.len > 2 && name.ptr[1] == ':') {
        name = str_slice(name, 2, name.len - 2);
    }
#endif
    size_t i = name.len > 0 ? name.len - 1 : 0;
    while (i > 0 && netfs_is_sep(name.ptr[i])) {
        name = str_slice(name, 0, i);
        i--;
    }
    for (size_t j = i; j > 0; j--) {
        if (netfs_is_sep(name.ptr[j - 1])) {
            return str_slice(name, j, name.len - j);
        }
    }
    return name;
}

void netfs_sleep_ms(uint64_t ms) {
    struct platform_mutex m;
    struct platform_cond c;
    platform_mutex_init(&m);
    platform_cond_init(&c);
    platform_mutex_lock(&m);
    while (platform_cond_wait_ms(&c, &m, ms)) {
    }
    platform_mutex_unlock(&m);
    platform_cond_finish(&c);
    platform_mutex_finish(&m);
}

static bool has_nul(str s) {
    return memchr(s.ptr, 0, s.len) != nullptr;
}

static void info_init(struct netfs_info *i, str name) {
    *i = (struct netfs_info){};
    buf_init(&i->name, alloc_heap());
    buf_put(&i->name, name);
}

static int by_name(const void *a, const void *b) {
    const struct netfs_entry *x = a;
    const struct netfs_entry *y = b;
    return str_compare(buf_str(&x->name), buf_str(&y->name));
}

static void entry_path(str dir, str name, struct buf *out) {
    str parts[2] = {dir, name};
    buf_init(out, alloc_heap());
    netfs_join(parts, 2, out);
}

#ifdef _WIN32

#include <windows.h>
#include <winnetwk.h>

void netfs_os_text(int32_t code, struct buf *out) {
    wchar_t text[300];
    DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ARGUMENT_ARRAY | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD n = FormatMessageW(flags, nullptr, (DWORD)code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), text,
                             sizeof text / sizeof text[0], nullptr);
    if (n == 0) {
        n = FormatMessageW(flags, nullptr, (DWORD)code, 0, text, sizeof text / sizeof text[0], nullptr);
    }
    if (n == 0) {
        buf_format(out, "winapi error #%lu", (unsigned long)(DWORD)code);
        return;
    }
    while (n > 0 && (text[n - 1] == L'\n' || text[n - 1] == L'\r')) {
        n--;
    }
    char utf8[1024];
    int len = WideCharToMultiByte(CP_UTF8, 0, text, (int)n, utf8, (int)sizeof utf8, nullptr, nullptr);
    buf_put(out, (str){utf8, len > 0 ? (size_t)len : 0});
}

// s as Windows takes a name: UTF-16, NUL-ended, in a block of *units for wide_drop.
static wchar_t *wide(str s, size_t *units) {
    int n = s.len == 0 ? 0 : MultiByteToWideChar(CP_UTF8, 0, s.ptr, (int)s.len, nullptr, 0);
    *units = (size_t)n + 1;
    wchar_t *w = ALLOC(alloc_heap(), wchar_t, *units);
    if (n > 0) {
        (void)MultiByteToWideChar(CP_UTF8, 0, s.ptr, (int)s.len, w, n);
    }
    w[n] = 0;
    return w;
}

static void wide_drop(wchar_t *w, size_t units) {
    ALLOC_DROP(alloc_heap(), w, units);
}

static void put_wide(const wchar_t *w, struct buf *out) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return;
    }
    size_t at = out->len;
    buf_reserve(out, (size_t)n);
    (void)WideCharToMultiByte(CP_UTF8, 0, w, -1, &out->ptr[at], n, nullptr, nullptr);
    out->len = at + (size_t)n - 1;
}

static int64_t unix_ns(FILETIME t) {
    int64_t ticks = (int64_t)((uint64_t)t.dwHighDateTime << 32U | t.dwLowDateTime);
    return (ticks - 116'444'736'000'000'000) * 100;
}

static constexpr DWORD reparse_mount_point = 0xA0000003;
static constexpr DWORD reparse_surrogate = 0x20000000;

// A description from attributes, and a reparse point's tag: a name surrogate (a link) is no
// folder, and is a link unless it is a junction, which Go reads as neither.
static void describe(struct netfs_info *i, DWORD attrs, DWORD tag, uint64_t len, FILETIME modified) {
    bool surrogate = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && (tag & reparse_surrogate) != 0;
    i->len = len;
    i->modified_ns = unix_ns(modified);
    i->has_modified = true;
    i->is_dir = !surrogate && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    i->is_symlink = surrogate && tag != reparse_mount_point;
}

// The handle's description, its tag read when it is a reparse point.
static bool handle_info(HANDLE h, str name, struct netfs_info *out) {
    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(h, &fi)) {
        return false;
    }
    DWORD tag = 0;
    if ((fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        FILE_ATTRIBUTE_TAG_INFO ti;
        if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti)) {
            tag = ti.ReparseTag;
        }
    }
    info_init(out, name);
    describe(out, fi.dwFileAttributes, tag, (uint64_t)fi.nFileSizeHigh << 32U | fi.nFileSizeLow, fi.ftLastWriteTime);
    return true;
}

struct real_file {
    HANDLE h;
    struct buf name;
};

STATUS static enum status real_open(void *ctx, str name, void **file, struct netfs_error *err) {
    (void)ctx;
    if (has_nul(name)) {
        netfs_go_error(err, STR("open"), name, "invalid argument");
        return status_failed;
    }
    size_t units;
    wchar_t *w = wide(name, &units);
    // A folder opens (backup semantics), and its first read fails, as Go's does.
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    DWORD code = GetLastError();
    wide_drop(w, units);
    if (h == INVALID_HANDLE_VALUE) {
        netfs_path_error(err, STR("open"), name, (int32_t)code);
        return status_failed;
    }
    struct real_file *f = ALLOC(alloc_heap(), struct real_file, 1);
    f->h = h;
    buf_init(&f->name, alloc_heap());
    buf_put(&f->name, name);
    *file = f;
    return status_ok;
}

STATUS static enum status real_read(void *file, char *buf, size_t cap, size_t *got, struct netfs_error *err) {
    struct real_file *f = file;
    DWORD n = 0;
    DWORD want = cap > 0x40000000 ? 0x40000000 : (DWORD)cap;
    if (!ReadFile(f->h, buf, want, &n, nullptr)) {
        DWORD code = GetLastError();
        if (code == ERROR_HANDLE_EOF || code == ERROR_BROKEN_PIPE) {
            *got = 0;
            return status_ok;
        }
        netfs_path_error(err, STR("read"), buf_str(&f->name), (int32_t)code);
        return status_failed;
    }
    *got = n;
    return status_ok;
}

STATUS static enum status real_seek(void *file, uint64_t pos, struct netfs_error *err) {
    struct real_file *f = file;
    LARGE_INTEGER to = {.QuadPart = (LONGLONG)pos};
    if (!SetFilePointerEx(f->h, to, nullptr, FILE_BEGIN)) {
        netfs_path_error(err, STR("seek"), buf_str(&f->name), (int32_t)GetLastError());
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status real_file_stat(void *file, struct netfs_info *out, struct netfs_error *err) {
    struct real_file *f = file;
    str name = buf_str(&f->name);
    if (!handle_info(f->h, netfs_basename(name), out)) {
        netfs_path_error(err, STR("stat"), name, (int32_t)GetLastError());
        return status_failed;
    }
    return status_ok;
}

static void real_close(void *file) {
    struct real_file *f = file;
    CloseHandle(f->h);
    buf_drop(&f->name);
    ALLOC_DROP(alloc_heap(), f, 1);
}

// Go's stat, under the call Go names on Windows: a description named by the path's last element.
STATUS static enum status stat_as(str name, bool follow, struct netfs_info *out, struct netfs_error *err) {
    if (has_nul(name)) {
        netfs_go_error(err, follow ? STR("Stat") : STR("Lstat"), name, "invalid argument");
        return status_failed;
    }
    size_t units;
    wchar_t *w = wide(name, &units);
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           flags, nullptr);
    DWORD code = GetLastError();
    wide_drop(w, units);
    if (h == INVALID_HANDLE_VALUE) {
        netfs_path_error(err, STR("GetFileAttributesEx"), name, (int32_t)code);
        return status_failed;
    }
    bool ok = handle_info(h, netfs_basename(name), out);
    code = GetLastError();
    CloseHandle(h);
    if (!ok) {
        netfs_path_error(err, STR("GetFileAttributesEx"), name, (int32_t)code);
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status real_stat(void *ctx, str name, struct netfs_info *out, struct netfs_error *err) {
    (void)ctx;
    return stat_as(name, true, out, err);
}

STATUS static enum status real_lstat(void *ctx, str name, struct netfs_info *out, struct netfs_error *err) {
    (void)ctx;
    return stat_as(name, false, out, err);
}

// Go opens a Windows folder before listing it, so a folder that isn't there fails as opening it
// does (a missing name, or a missing path), and a file named as a folder as a path not found.
static DWORD dir_error(str name, DWORD code) {
    if (code == ERROR_DIRECTORY) {
        return ERROR_PATH_NOT_FOUND;
    }
    if (code == ERROR_PATH_NOT_FOUND) {
        size_t units;
        wchar_t *w = wide(name, &units);
        WIN32_FILE_ATTRIBUTE_DATA d;
        BOOL found = GetFileAttributesExW(w, GetFileExInfoStandard, &d);
        DWORD opened = GetLastError();
        wide_drop(w, units);
        if (!found) {
            return opened;
        }
    }
    return code;
}

STATUS static enum status real_read_dir(void *ctx, str name, struct netfs_entries *out, struct netfs_error *err) {
    (void)ctx;
    *out = (struct netfs_entries){};
    if (has_nul(name)) {
        netfs_go_error(err, STR("open"), name, "invalid argument");
        return status_failed;
    }
    struct buf pattern;
    buf_init(&pattern, alloc_heap());
    buf_put(&pattern, name);
    if (name.len > 0 && !netfs_is_sep(name.ptr[name.len - 1])) {
        buf_put_byte(&pattern, '\\');
    }
    buf_put_byte(&pattern, '*');
    size_t units;
    wchar_t *w = wide(buf_str(&pattern), &units);
    buf_drop(&pattern);
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(w, &d);
    DWORD code = GetLastError();
    wide_drop(w, units);
    if (h == INVALID_HANDLE_VALUE) {
        netfs_path_error(err, STR("open"), name, (int32_t)dir_error(name, code));
        return status_failed;
    }
    enum status s = status_ok;
    for (;;) {
        bool dot = d.cFileName[0] == L'.' && (d.cFileName[1] == 0 || (d.cFileName[1] == L'.' && d.cFileName[2] == 0));
        if (!dot) {
            struct netfs_entry e = {};
            buf_init(&e.name, alloc_heap());
            put_wide(d.cFileName, &e.name);
            entry_path(name, buf_str(&e.name), &e.path);
            DWORD tag = (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ? d.dwReserved0 : 0;
            info_init(&e.info, buf_str(&e.name));
            describe(&e.info, d.dwFileAttributes, tag, (uint64_t)d.nFileSizeHigh << 32U | d.nFileSizeLow,
                     d.ftLastWriteTime);
            e.has_info = true;
            e.is_dir = e.info.is_dir;
            e.is_symlink = e.info.is_symlink;
            netfs_entries_push(out, e);
        }
        if (!FindNextFileW(h, &d)) {
            code = GetLastError();
            if (code != ERROR_NO_MORE_FILES) {
                netfs_path_error(err, STR("readdir"), name, (int32_t)code);
                s = status_failed;
            }
            break;
        }
    }
    FindClose(h);
    if (s != status_ok) {
        netfs_entries_drop(out);
        return s;
    }
    if (out->len > 1) {
        qsort(out->items, out->len, sizeof out->items[0], by_name);
    }
    return status_ok;
}

STATUS static enum status real_write_file(void *ctx, str name, str data, uint32_t perm, struct netfs_error *err) {
    (void)ctx;
    if (has_nul(name)) {
        netfs_go_error(err, STR("open"), name, "invalid argument");
        return status_failed;
    }
    size_t units;
    wchar_t *w = wide(name, &units);
    // Go's os.OpenFile makes a file without the owner's write bit read-only.
    DWORD attrs = (perm & 0200U) == 0 ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, attrs,
                           nullptr);
    DWORD code = GetLastError();
    DWORD target = h == INVALID_HANDLE_VALUE ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    wide_drop(w, units);
    if (h == INVALID_HANDLE_VALUE) {
        if (target != INVALID_FILE_ATTRIBUTES && (target & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            netfs_go_error(err, STR("open"), name, "is a directory");
        } else {
            netfs_path_error(err, STR("open"), name, (int32_t)code);
        }
        return status_failed;
    }
    enum status s = status_ok;
    while (data.len > 0) {
        DWORD n = 0;
        DWORD want = data.len > 0x40000000 ? 0x40000000 : (DWORD)data.len;
        if (!WriteFile(h, data.ptr, want, &n, nullptr)) {
            netfs_path_error(err, STR("write"), name, (int32_t)GetLastError());
            s = status_failed;
            break;
        }
        data = str_slice(data, n, data.len - n);
    }
    CloseHandle(h);
    return s;
}

void netfs_mapped_to(str drive, struct buf *out) {
    if (has_nul(drive)) {
        return;
    }
    size_t units;
    wchar_t *local = wide(drive, &units);
    wchar_t remote[1024];
    DWORD n = sizeof remote / sizeof remote[0];
    DWORD r = WNetGetConnectionW(local, remote, &n);
    wide_drop(local, units);
    if (r == NO_ERROR) {
        remote[sizeof remote / sizeof remote[0] - 1] = 0;
        put_wide(remote, out);
    }
}

#else

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

void netfs_os_text(int32_t code, struct buf *out) {
    // Go's table is the C library's words, starting lowercase.
    const char *words = strerror(code);
    size_t at = out->len;
    buf_put(out, str_from(words));
    if (out->len > at && out->ptr[at] >= 'A' && out->ptr[at] <= 'Z') {
        out->ptr[at] = (char)(out->ptr[at] - 'A' + 'a');
    }
}

// A NUL-ended copy of s, for the system.
static char *zero_ended(str s) {
    char *z = ALLOC(alloc_heap(), char, s.len + 1);
    memcpy(z, s.ptr, s.len);
    z[s.len] = 0;
    return z;
}

static void zero_drop(char *z, str s) {
    ALLOC_DROP(alloc_heap(), z, s.len + 1);
}

static void from_stat(struct netfs_info *i, const struct stat *st) {
    i->len = st->st_size > 0 ? (uint64_t)st->st_size : 0;
    i->modified_ns = (int64_t)st->st_mtim.tv_sec * 1'000'000'000 + st->st_mtim.tv_nsec;
    i->has_modified = true;
    i->is_dir = S_ISDIR(st->st_mode);
    i->is_symlink = S_ISLNK(st->st_mode);
}

struct real_file {
    int fd;
    struct buf name;
};

STATUS static enum status real_open(void *ctx, str name, void **file, struct netfs_error *err) {
    (void)ctx;
    if (has_nul(name)) {
        netfs_go_error(err, STR("open"), name, "invalid argument");
        return status_failed;
    }
    char *z = zero_ended(name);
    int fd;
    do {
        fd = open(z, O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    int code = errno;
    zero_drop(z, name);
    if (fd < 0) {
        netfs_path_error(err, STR("open"), name, code);
        return status_failed;
    }
    struct real_file *f = ALLOC(alloc_heap(), struct real_file, 1);
    f->fd = fd;
    buf_init(&f->name, alloc_heap());
    buf_put(&f->name, name);
    *file = f;
    return status_ok;
}

STATUS static enum status real_read(void *file, char *buf, size_t cap, size_t *got, struct netfs_error *err) {
    struct real_file *f = file;
    ssize_t n;
    do {
        n = read(f->fd, buf, cap);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        netfs_path_error(err, STR("read"), buf_str(&f->name), errno);
        return status_failed;
    }
    *got = (size_t)n;
    return status_ok;
}

STATUS static enum status real_seek(void *file, uint64_t pos, struct netfs_error *err) {
    struct real_file *f = file;
    if (lseek(f->fd, (off_t)pos, SEEK_SET) < 0) {
        netfs_path_error(err, STR("seek"), buf_str(&f->name), errno);
        return status_failed;
    }
    return status_ok;
}

STATUS static enum status real_file_stat(void *file, struct netfs_info *out, struct netfs_error *err) {
    struct real_file *f = file;
    struct stat st;
    str name = buf_str(&f->name);
    if (fstat(f->fd, &st) != 0) {
        netfs_path_error(err, STR("stat"), name, errno);
        return status_failed;
    }
    info_init(out, netfs_basename(name));
    from_stat(out, &st);
    return status_ok;
}

static void real_close(void *file) {
    struct real_file *f = file;
    close(f->fd);
    buf_drop(&f->name);
    ALLOC_DROP(alloc_heap(), f, 1);
}

STATUS static enum status stat_as(str name, bool follow, struct netfs_info *out, struct netfs_error *err) {
    if (has_nul(name)) {
        netfs_go_error(err, follow ? STR("stat") : STR("lstat"), name, "invalid argument");
        return status_failed;
    }
    char *z = zero_ended(name);
    struct stat st;
    int r = follow ? stat(z, &st) : lstat(z, &st);
    int code = errno;
    zero_drop(z, name);
    if (r != 0) {
        netfs_path_error(err, follow ? STR("stat") : STR("lstat"), name, code);
        return status_failed;
    }
    info_init(out, netfs_basename(name));
    from_stat(out, &st);
    return status_ok;
}

STATUS static enum status real_stat(void *ctx, str name, struct netfs_info *out, struct netfs_error *err) {
    (void)ctx;
    return stat_as(name, true, out, err);
}

STATUS static enum status real_lstat(void *ctx, str name, struct netfs_info *out, struct netfs_error *err) {
    (void)ctx;
    return stat_as(name, false, out, err);
}

STATUS static enum status real_read_dir(void *ctx, str name, struct netfs_entries *out, struct netfs_error *err) {
    (void)ctx;
    *out = (struct netfs_entries){};
    if (has_nul(name)) {
        netfs_go_error(err, STR("open"), name, "invalid argument");
        return status_failed;
    }
    char *z = zero_ended(name);
    DIR *d = opendir(z);
    int code = errno;
    zero_drop(z, name);
    if (d == nullptr) {
        netfs_path_error(err, STR("open"), name, code);
        return status_failed;
    }
    enum status s = status_ok;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (de == nullptr) {
            if (errno != 0) {
                netfs_path_error(err, STR("readdir"), name, errno);
                s = status_failed;
            }
            break;
        }
        str n = str_from(de->d_name);
        if (str_eq(n, STR(".")) || str_eq(n, STR(".."))) {
            continue;
        }
        struct netfs_entry e = {};
        buf_init(&e.name, alloc_heap());
        buf_put(&e.name, n);
        entry_path(name, n, &e.path);
        unsigned char type = de->d_type;
        if (type == DT_UNKNOWN) {
            struct netfs_info i;
            struct netfs_error ignored;
            if (stat_as(buf_str(&e.path), false, &i, &ignored) == status_ok) {
                type = i.is_dir ? DT_DIR : i.is_symlink ? DT_LNK : DT_REG;
                netfs_info_drop(&i);
            }
        }
        // Go reads an entry's description when asked, off Windows.
        e.is_dir = type == DT_DIR;
        e.is_symlink = type == DT_LNK;
        netfs_entries_push(out, e);
    }
    closedir(d);
    if (s != status_ok) {
        netfs_entries_drop(out);
        return s;
    }
    if (out->len > 1) {
        qsort(out->items, out->len, sizeof out->items[0], by_name);
    }
    return status_ok;
}

STATUS static enum status real_write_file(void *ctx, str name, str data, uint32_t perm, struct netfs_error *err) {
    (void)ctx;
    if (has_nul(name)) {
        netfs_go_error(err, STR("open"), name, "invalid argument");
        return status_failed;
    }
    char *z = zero_ended(name);
    int fd;
    do {
        fd = open(z, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, (mode_t)perm);
    } while (fd < 0 && errno == EINTR);
    int code = errno;
    zero_drop(z, name);
    if (fd < 0) {
        netfs_path_error(err, STR("open"), name, code);
        return status_failed;
    }
    enum status s = status_ok;
    while (data.len > 0) {
        ssize_t n = write(fd, data.ptr, data.len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            netfs_path_error(err, STR("write"), name, errno);
            s = status_failed;
            break;
        }
        data = str_slice(data, (size_t)n, data.len - (size_t)n);
    }
    close(fd);
    return s;
}

// There are no mapped drives off Windows.
void netfs_mapped_to(str drive, struct buf *out) {
    (void)drive;
    (void)out;
}

#endif

const struct netfs_os netfs_real_os = {
    .open = real_open,
    .read = real_read,
    .seek = real_seek,
    .file_stat = real_file_stat,
    .close = real_close,
    .stat = real_stat,
    .lstat = real_lstat,
    .read_dir = real_read_dir,
    .write_file = real_write_file,
};
