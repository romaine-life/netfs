# netfs

> A library of [ordos](https://forgejo.romaine.life/ordos/ordos): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ordos/netfs`; what they need comes second.

Reads files on Windows file shares (`\\NelsonNAS\files`, and a drive mapped to one, such as
`S:`) under [netclient](https://forgejo.romaine.life/ordos/netclient)'s contract for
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

```text
require forgejo.romaine.life/ordos/netfs v0.1.0
```

```go
import "forgejo.romaine.life/ordos/netfs"

share := netfs.New(netfs.Options{Log: logLine}) // a nil Log writes to stderr
data, err := share.ReadFile(`\\NelsonNAS\files\tools\manifest.json`)
```

**Rust** (`netfs`, by git tag): a Go module and a Rust crate (`rust/`) with the same behavior,
taken as [logline](https://forgejo.romaine.life/ordos/logline) is. The Go goes when its
last Go importer has converted ([ATT-52](https://openproject.home.romaine.life/wp/ATT-52)).

```toml
netfs = { git = "https://forgejo.romaine.life/ordos/netfs", tag = "v0.1.2" }
```

```rust
let share = netfs::Fs::new(netfs::Options { log: Some(log_line), ..Default::default() });
let data = share.read_file(r"\\NelsonNAS\files\tools\manifest.json")?;
```

| Go | Rust |
| --- | --- |
| `New(Options{GiveUp, FirstPause, MaxPause, Log})` | `Fs::new(Options { give_up, first_pause, max_pause, log })` |
| `Do(path, op)` | `run(path, op)`, `op` returning the value |
| `ReadFile`, `Stat`, `Lstat`, `ReadDir` | `read_file`, `stat`, `lstat`, `read_dir` (a `FileInfo`, sorted `Entry`s) |
| `WriteFile(name, data, perm)` | `write_file(name, data, perm)` |
| `Glob(pattern)` | `glob(pattern)` |
| `WalkDir(root, fn)` | `walk_dir(root, f)`; `f` returns `Err(Walk::SkipDir \| SkipAll \| Err(e))` |
| `Transient(err)`, `Server(path)` | `transient(&err)`, `server(path)` |
| `*netclient.GaveUpError` | `netfs::GaveUpError` inside the `io::Error`, of kind `Other` |
| `*fs.PathError` | `netfs::PathError` inside the `io::Error`, whose kind is the system error's |

Errors read as Go's: "open <path>: <Windows' message>", `GetFileAttributesEx` for a stat, Go's
own "invalid argument" for a path with a NUL and "is a directory" for writing onto a folder.
Paths are cleaned, joined, split and matched by Go's `path/filepath` from the shared
[gopath](https://forgejo.romaine.life/ordos/gopath) crate, so walks and globs name the
same paths, and a junction is neither a folder nor a link, as Go reads one.
Measured against the Go on 8,843 calls (7,500 path functions and 1,200 pattern matches on
generated paths; reads, stats, listings, writes, globs and walks on twin scratch trees with a
junction, a read-only file and odd names; two calls to a server that never answers, retried
and given up): identical answers, errors and retry lines.

`netfs::filepath` (`clean`, `join`, `split`, `dir`, `base`, `ext`, `is_abs`, `to_slash`,
`from_slash`, `volume_name`, `matches`) re-exports gopath's under the names netfs gave them
while it held its own copy; a new user takes gopath, which also has `rel`, `abs`,
`split_list` and each system's rules on either. netfs's comparison corpus (the 48,000
generated cases below) is among the cases gopath is proven on, on Windows and on Linux.

## Testing

`go test ./...` and `cargo test`; the share tests are Windows-only and use fake errnos, so they
need no share.

The path comparison with Go runs only when `CMP_DIR` names a scratch folder: `go test -run
TestCompareFilepath .` writes Go's answers there, then `cargo test compare -- --nocapture`
checks the crate against them and prints the case count and every difference.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves
to builds outside CI.
