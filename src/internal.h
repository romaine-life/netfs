// What the library's files share, and what its tests replace.
#ifndef NETFS_INTERNAL_H
#define NETFS_INTERNAL_H

#include "netfs.h"
#include "platform/thread.h"

#define NETFS_S(s) (int)(s).len, (s).ptr

// ---- Go's path/filepath, with the rules of the system it is built for (src/gopath.c)

#ifdef _WIN32
#define NETFS_SEPARATOR '\\'
#else
#define NETFS_SEPARATOR '/'
#endif

bool netfs_is_sep(char c);
size_t netfs_volume_name_len(str path);
// filepath.Clean, Join, Split and VolumeName; appended to out.
void netfs_clean(str path, struct buf *out);
void netfs_join(const str *elems, size_t count, struct buf *out);
void netfs_split(str path, str *dir, str *file);
// Whether a pattern has a wildcard, by the system's rules.
bool netfs_has_meta(str path);
// filepath.Match: false with *bad set for a malformed pattern.
bool netfs_match(str pattern, str name, bool *bad);
// filepath.Glob, read from the system, unretried: false for a malformed pattern.
STATUS enum status netfs_go_glob(str pattern, struct netfs_paths *out);
// Go's ErrBadPattern.
#define NETFS_BAD_PATTERN "syntax error in pattern"
// Appends a copy of p.
void netfs_paths_push(struct netfs_paths *paths, str p);

// ---- Errors (src/errors.c)

// Go's own errors, with no system error: "<op> <path>: <words>".
void netfs_go_error(struct netfs_error *e, str op, str path, const char *words);
// The system's words for code, as Go's syscall.Errno.Error gives them; appended to out.
void netfs_os_text(int32_t code, struct buf *out);
// e on one line, without the trailing period Windows' messages end in, so it reads inside the
// retry line; appended to out.
void netfs_one_line(const struct netfs_error *e, struct buf *out);
void netfs_error_copy(struct netfs_error *to, const struct netfs_error *from);

// ---- The file system calls a netfs makes, which tests replace (the real ones: src/os.c)

struct netfs_os {
    // An open file read_file reads through; file is the call's own.
    STATUS enum status (*open)(void *ctx, str name, void **file, struct netfs_error *err);
    // Bytes read into buf; 0 at the end.
    STATUS enum status (*read)(void *file, char *buf, size_t cap, size_t *got, struct netfs_error *err);
    // Moves to pos from the start.
    STATUS enum status (*seek)(void *file, uint64_t pos, struct netfs_error *err);
    STATUS enum status (*file_stat)(void *file, struct netfs_info *out, struct netfs_error *err);
    void (*close)(void *file);
    STATUS enum status (*stat)(void *ctx, str name, struct netfs_info *out, struct netfs_error *err);
    STATUS enum status (*lstat)(void *ctx, str name, struct netfs_info *out, struct netfs_error *err);
    STATUS enum status (*read_dir)(void *ctx, str name, struct netfs_entries *out, struct netfs_error *err);
    STATUS enum status (*write_file)(void *ctx, str name, str data, uint32_t perm, struct netfs_error *err);
};
extern const struct netfs_os netfs_real_os;

// The share a drive letter is mapped to (nothing for a local drive), appended to out.
void netfs_mapped_to(str drive, struct buf *out);
// Go's basename for os.Stat's name: the path's last element, trailing separators and a drive
// letter dropped.
str netfs_basename(str name);
// Waits ms milliseconds (platform keeps its sleep to itself).
void netfs_sleep_ms(uint64_t ms);

// What a test replaces: time, the server a path is on, and the file system calls. A nullptr
// takes the real one.
struct netfs_hooks {
    uint64_t (*now)(void *ctx);
    void (*sleep)(void *ctx, uint64_t ms);
    uint64_t (*jitter)(void *ctx, uint64_t pause_ms);
    void (*host)(void *ctx, str path, struct buf *out);
    const struct netfs_os *os;
    void *os_ctx;
    void *ctx;
};

struct netfs_fs *netfs_new_with(const struct netfs_options *o, const struct netfs_hooks *h);

void netfs_entries_push(struct netfs_entries *e, struct netfs_entry entry);
// Go's fs.FileInfoToDirEntry: info is moved into it.
struct netfs_entry netfs_entry_from_info(struct netfs_info *info, str path);
void netfs_info_copy(struct netfs_info *to, const struct netfs_info *from);

#endif
