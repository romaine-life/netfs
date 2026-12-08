# netfs

> A library of [ordos](https://forgejo.romaine.life/ix/ix): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ix/netfs`; what they need comes second.

Reads files on Windows file shares (`\\NelsonNAS\files`, and a drive mapped to one, such as
`S:`) under [netclient](https://forgejo.romaine.life/ix/netclient)'s contract for
slow, lossy links. Over hotel Wi-Fi SMB answers a read with "An unexpected network error
occurred" when the read would work a moment later.

- No total-duration cap: an operation that keeps working is never failed for time.
- A transient network failure (the SMB and network errnos, never not-found or access denied)
  is retried with netclient's backoff, given up after 10 minutes without progress.
- `ReadFile` reads in chunks and after a failure reopens the file and carries on at the byte
  it reached, only while the file's size and modification time are those it started with.
- Only operations safe to repeat are retried: reading, stat, listing, globbing and walking.
  `WriteFile` writes once.
- Once a server has given up, later operations on it are tried once until one succeeds, so
  a share that is down costs a run one budget, not one per file.

Local paths go through the same calls and are made once, as `os` would make them.

It was agent-tools' `netfs` package until shared packages got repositories of their own
([AGT-85](https://openproject.home.romaine.life/wp/AGT-85),
[AHT-258](https://openproject.home.romaine.life/wp/AHT-258)).

## Using it

**Go** (the package `netfs`, for its Go users until they convert):

```text
require forgejo.romaine.life/ix/netfs v0.1.0
```

```go
import "forgejo.romaine.life/ix/netfs"

share := netfs.New(netfs.Options{Log: logLine}) // a nil Log writes to stderr
data, err := share.ReadFile(`\\NelsonNAS\files\tools\manifest.json`)
```

**C** (`include/netfs.h`, a component of the ix world, [ORD-167](https://openproject.home.romaine.life/wp/ORD-167),
[ORD-238](https://openproject.home.romaine.life/wp/ORD-238)). It replaced the Rust crate, which is in
this repository's history up to the port; the Go package stays beside it until its last Go user
has converted ([ORD-122](https://openproject.home.romaine.life/wp/ORD-122)). A world component builds it in
through Ammon, beside ix/base, ix/netclient and ix/platform:

```c
#include "netfs.h"

struct netfs_fs *share = netfs_new(&(struct netfs_options){.log = log_line, .log_ctx = ctx}); // nullptr: stderr
struct buf data;
buf_init(&data, alloc_heap());
struct netfs_error err;
if (netfs_read_file(share, STR("\\\\NelsonNAS\\files\\tools\\manifest.json"), &data, &err) != status_ok) {
    // netfs_error_text(&err): the Go's words; err.gave_up, err.host and err.tried_ms for a give-up
}
netfs_free(share);
```

| Rust | C |
| --- | --- |
| `Fs::new(Options { give_up, first_pause, max_pause, log })` | `netfs_new(&o)` (`struct netfs_options`: milliseconds, 0 for netclient's defaults; `log` called with `log_ctx`), `netfs_free` |
| `run(path, op)` | `netfs_run(fs, path, op, ctx, &err)`, `op` filling what `ctx` points at |
| `read_file`, `stat`, `lstat`, `read_dir` | `netfs_read_file` (into a `struct buf`), `netfs_stat`, `netfs_lstat` (a `struct netfs_info`), `netfs_read_dir` (sorted `struct netfs_entries`); each given back with its `_drop` |
| `Entry::info` | `netfs_entry_info(&entry, &info, &err)` |
| `write_file(name, data, perm)` | `netfs_write_file(fs, name, data, perm, &err)` |
| `glob(pattern)` | `netfs_glob(fs, pattern, &paths, &err)` (`struct netfs_paths`) |
| `walk_dir(root, f)`, `Walk::SkipDir`, `SkipAll` | `netfs_walk_dir(fs, root, fn, ctx, &err)`; `fn` answers `netfs_walk_on`, `netfs_walk_skip_dir`, `netfs_walk_skip_all` or `netfs_walk_stop` (with its error) |
| `transient(&err)`, `server(path)` | `netfs_transient(&err)`, `netfs_server(path, &out)` |
| `GaveUpError` inside the `io::Error` | `struct netfs_error` with `gave_up` set, the host and the time tried, and the last error's code |
| `PathError`, an `io::Error` of the system error's kind | `struct netfs_error`'s `code` (the system's), read by `netfs_is_not_exist`, `netfs_is_exist` and `netfs_is_permission` as Go's `errors.Is` reads it; `netfs_path_error` words one |

Errors read as Go's: "open <path>: <Windows' message>", `GetFileAttributesEx` for a stat, Go's
own "invalid argument" for a path with a NUL and "is a directory" for writing onto a folder.
Paths are cleaned, joined, split and matched as Go's `path/filepath` does them, so walks and globs
name the same paths, and a junction is neither a folder nor a link, as Go reads one.

## Testing

`go test ./...` for the Go package (the share tests are Windows-only), and for the C:

```sh
ammon . --name ix/netfs --with ix/base=<checkout> --with ix/netclient=<checkout> \
    --with ix/platform=<checkout> --with ix/logline=<checkout> --with ix/pcre2-world=<checkout> \
    --outside <ix/ix checkout>/release/outside.pin
```

`test/netfs_test.c` carries the Rust's tests over a fake share (time moving only when a retry
sleeps, a script of Windows' network errors) and a temporary folder, and adds Go's refusals of a
bad glob pattern and a glob with wildcards in its folder. The share tests are Windows-only, as the
Rust's were: off Windows nothing is transient.

Where the C differs from the Rust:

- `netfs::filepath`, the re-export of gopath's path functions, is gone: gopath is not ported
  (ORD-167), and its users' C uses the house's own. netfs keeps the part of Go's `path/filepath`
  it needs (clean, join, split, match and glob) inside.
- An error's text is at most 2,047 bytes (base's `struct error`).
- Off Windows, an error's words are the C library's `strerror` with its first letter lowered,
  which is Go's table for the common errors.
- Go's own errors ("invalid argument", "is a directory", a bad pattern) carry no system code, so
  `netfs_is_not_exist` and the rest answer false for them.
- `FileInfo::metadata`, the standard library's description, has no C counterpart; `struct
  netfs_info` holds the name, length, modification time and kind.
- The pause between tries is `platform_retry_pause_ms`, platform's pause between tries of an
  outside operation (a share gives no event when it comes back).

## Shipping

The C is built into ix.exe by the world (kb c-world-birth-playbook), not taken by tag. The Go
package's Go users take its existing tags until they convert.
