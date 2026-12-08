// Reads files on Windows file shares (\\NelsonNAS\files, and a drive mapped to one, such as S:)
// under netclient's contract for slow, lossy links, as the Go package does: hotel Wi-Fi with a
// quarter-second round trip and a third of packets lost, the tunnel home still up, where SMB
// answers a read with "An unexpected network error occurred" and the read would work a moment
// later.
//
// - No total-duration cap: an operation that keeps working is never failed for time.
// - A transient network failure (netfs_transient: the SMB and network errors, never not-found or
//   access denied) is retried with netclient's backoff: a jittered pause doubling from 1s to 30s,
//   given up after 10 minutes without progress, the give-up naming the server and how long it
//   tried.
// - netfs_read_file reads in chunks and, after a failure, reopens the file and carries on at the
//   byte it reached: each chunk that arrives restarts the give-up budget. It resumes only while
//   the file's size and modification time are those it started with, else it starts again.
// - Only operations safe to repeat are retried: reading a file, stat, listing a folder, globbing
//   and walking a tree. netfs_write_file writes once.
// - Each retry writes one line, netclient's: "slow link to <server>: <error>, retrying (n) in
//   <pause>", to stderr or the log a tool gives it.
// - Once an operation on a server has given up, later ones on it are tried once until one
//   succeeds, so a share that is down costs a run one budget, not one per file.
//
// Local paths go through the same calls: their errors are never network errors, so they are made
// once. Errors read as Go's os package words them: "open <path>: <the system's message>".
#ifndef NETFS_H
#define NETFS_H

#include <stdint.h>

#include "base.h"

// A failure, in Go's words.
struct netfs_error {
    struct error text;
    // The system error at its root (Windows' error code, or errno elsewhere); 0 for Go's own
    // errors ("invalid argument", "is a directory", a bad pattern).
    int32_t code;
    // netclient's give-up ("gave up on <host> after <tried> of retrying a slow or failing link:
    // <last>"); code is then the last failure's.
    bool gave_up;
    char host[256];
    uint64_t tried_ms;
};

str netfs_error_text(const struct netfs_error *e);
// Go's os.IsNotExist, os.IsExist and os.IsPermission: on the system error, never through a
// give-up.
bool netfs_is_not_exist(const struct netfs_error *e);
bool netfs_is_exist(const struct netfs_error *e);
bool netfs_is_permission(const struct netfs_error *e);
// Whether e is a network failure that may pass. Only Windows' file share errors are classified;
// elsewhere every error is an answer, made once.
bool netfs_transient(const struct netfs_error *e);
// Go's *fs.PathError of a system error: "<op> <path>: <the system's message>".
void netfs_path_error(struct netfs_error *e, str op, str path, int32_t code);

// Takes each retry's line.
typedef void netfs_log_fn(void *ctx, str line);

// Tunes a netfs; a zero field takes netclient's default.
struct netfs_options {
    uint64_t give_up_ms;     // retrying without a success; 10m
    uint64_t first_pause_ms; // the first retry's pause; 1s
    uint64_t max_pause_ms;   // the most a pause doubles to; 30s
    netfs_log_fn *log;       // nullptr writes each line to stderr
    void *log_ctx;
};

// A file's description, as Go's fs.FileInfo gives it.
struct netfs_info {
    struct buf name; // the path's last element, as Go's Name()
    uint64_t len;
    int64_t modified_ns; // Unix nanoseconds, when has_modified
    bool has_modified;
    bool is_dir;
    bool is_symlink; // a junction is neither a folder nor a link, as Go (1.23 on) reads one
};
void netfs_info_drop(struct netfs_info *i);

// One entry of a folder, as Go's fs.DirEntry gives it.
struct netfs_entry {
    struct buf name;
    struct buf path;
    bool is_dir; // a link to a folder is a link, as in Go
    bool is_symlink;
    bool has_info; // Windows lists a folder's entries with their descriptions
    struct netfs_info info;
};
struct netfs_entries {
    struct netfs_entry *items;
    size_t len;
    size_t cap;
};
void netfs_entries_drop(struct netfs_entries *e);
// Its description: as the listing read it, or read now, as Go's Info().
STATUS enum status netfs_entry_info(const struct netfs_entry *e, struct netfs_info *out, struct netfs_error *err);

// Paths, as glob gives them.
struct netfs_paths {
    struct buf *items;
    size_t len;
    size_t cap;
};
void netfs_paths_drop(struct netfs_paths *p);

// Makes file system calls, retrying the safe ones over a slow link. Any thread may use one.
struct netfs_fs;

// A netfs with o's bounds (o may be nullptr for every default).
struct netfs_fs *netfs_new(const struct netfs_options *o);
void netfs_free(struct netfs_fs *fs);

// Runs op, which must be safe to repeat, on path, retrying it while it fails with a transient
// network error (Go's Do). It returns op's last error, or a give-up holding it once the budget is
// spent.
typedef enum status netfs_op_fn(void *ctx, struct netfs_error *err);
STATUS enum status netfs_run(struct netfs_fs *fs, str path, netfs_op_fn *op, void *ctx, struct netfs_error *err);

// Go's os.ReadFile, retried, carrying on after a failure at the byte it reached while the file is
// unchanged; appended to out.
STATUS enum status netfs_read_file(struct netfs_fs *fs, str name, struct buf *out, struct netfs_error *err);
// Go's os.Stat and os.Lstat, retried.
STATUS enum status netfs_stat(struct netfs_fs *fs, str name, struct netfs_info *out, struct netfs_error *err);
STATUS enum status netfs_lstat(struct netfs_fs *fs, str name, struct netfs_info *out, struct netfs_error *err);
// Go's os.ReadDir, retried: the entries sorted by name; a failure part-way lists the folder
// again.
STATUS enum status netfs_read_dir(struct netfs_fs *fs, str name, struct netfs_entries *out, struct netfs_error *err);
// Go's os.WriteFile, made once: a write that failed may have reached the share in part, so it is
// never sent again here. perm is Go's: on Unix the new file's mode, on Windows read-only when it
// has no owner write bit.
STATUS enum status netfs_write_file(struct netfs_fs *fs, str name, str data, uint32_t perm, struct netfs_error *err);
// Go's filepath.Glob for a pattern whose folder has no wildcards, the folder listed with
// netfs_read_dir. Unlike filepath.Glob, a folder it can't list over a failing link is an error
// rather than no matches; a missing folder is still no matches. A pattern whose folder has
// wildcards is Go's filepath.Glob, unretried. A malformed pattern fails as Go's ErrBadPattern
// ("syntax error in pattern").
STATUS enum status netfs_glob(struct netfs_fs *fs, str pattern, struct netfs_paths *out, struct netfs_error *err);

// What a walk's function asks for: carry on, Go's SkipDir or SkipAll, or stop with the error it
// put in err.
enum netfs_walk : uint8_t {
    netfs_walk_on,
    netfs_walk_skip_dir,
    netfs_walk_skip_all,
    netfs_walk_stop,
};
// Each path, its entry (nullptr when the root couldn't be read), and the error reading it
// (nullptr for none).
typedef enum netfs_walk netfs_walk_fn(void *ctx, str path, const struct netfs_entry *d, const struct netfs_error *failed,
                                      struct netfs_error *err);
// Go's filepath.WalkDir, with each folder listed, and the root read, by this netfs.
STATUS enum status netfs_walk_dir(struct netfs_fs *fs, str root, netfs_walk_fn *f, void *ctx, struct netfs_error *err);

// The computer path is on: a UNC path's server, a mapped drive's server, or else the path's volume
// (on Unix, the path itself); appended to out.
void netfs_server(str path, struct buf *out);

#endif
