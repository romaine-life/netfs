//! Reads files on Windows file shares (\\NelsonNAS\files, and a drive mapped to one, such
//! as S:) under netclient's contract for slow, lossy links, as the Go package does: hotel
//! Wi-Fi with a quarter-second round trip and a third of packets lost, the tunnel home
//! still up, where SMB answers a read with "An unexpected network error occurred" and the
//! read would work a moment later.
//!
//! - No total-duration cap: an operation that keeps working is never failed for time.
//! - A transient network failure ([`transient`]: the SMB and network errors, never
//!   not-found or access denied) is retried with netclient's `Backoff`: a jittered pause
//!   doubling from 1s to 30s, given up after 10 minutes without progress, the give-up a
//!   [`GaveUpError`] naming the server and how long it tried.
//! - `read_file` reads in chunks and, after a failure, reopens the file and carries on at
//!   the byte it reached, as netclient resumes a body with a Range request: each chunk
//!   that arrives restarts the give-up budget, so a file that keeps arriving always
//!   finishes, however slow SMB is. It resumes only while the file's size and modification
//!   time are those it started with, else it starts again, so a resumed read never joins
//!   two versions of a file.
//! - Only operations that are safe to repeat are retried: reading a file, stat, listing a
//!   folder, globbing and walking a tree. `write_file` writes once, never again, since a
//!   write that failed part-way may have landed.
//! - Each retry writes one line, netclient's: "slow link to <server>: <error>, retrying
//!   (n) in <pause>", to stderr or the log a tool gives it.
//! - Once an operation on a server has given up, later ones on it are tried once, not
//!   retried, until one succeeds, so a share that is down costs a run one budget, not one
//!   per file.
//!
//! Local paths go through the same calls: their errors are never network errors, so they
//! are made once. Errors read as Go's: a failed call is a [`PathError`] ("open <path>:
//! <message>") inside the `io::Error`, whose kind is the system error's.

#[cfg(test)]
mod compare;
mod errors;
mod gopath;
mod oscalls;
#[cfg(test)]
mod tests;

use std::collections::HashSet;
use std::io;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime};

use errors::one_line;
pub use errors::{PathError, os_text, path_error, text as error_text, transient};
use netclient::Backoff;
/// The give-up is netclient's, as the Go package returns `*netclient.GaveUpError`: its
/// `last` is the last failure in Go's words and its source that failure's `io::Error`.
pub use netclient::GaveUpError;
pub(crate) use oscalls::OsCalls;

/// Where a retry's line goes.
pub type Log = Arc<dyn Fn(&str) + Send + Sync>;

/// Tunes an `Fs`; a zero field takes netclient's default.
#[derive(Clone, Default)]
pub struct Options {
    /// Retrying without a success; 10m.
    pub give_up: Duration,
    /// The first retry's pause; 1s.
    pub first_pause: Duration,
    /// The most a pause doubles to; 30s.
    pub max_pause: Duration,
    /// Takes each retry's line; `None` writes it to stderr.
    pub log: Option<Log>,
}

/// What a test replaces: time, the server a path is on, and the file system calls.
#[derive(Clone)]
pub(crate) struct Hooks {
    pub(crate) now: Option<Arc<dyn Fn() -> Instant + Send + Sync>>,
    pub(crate) sleep: Arc<dyn Fn(Duration) + Send + Sync>,
    pub(crate) jitter: Option<Arc<dyn Fn(Duration) -> Duration + Send + Sync>>,
    pub(crate) host: Arc<dyn Fn(&str) -> String + Send + Sync>,
    pub(crate) os: Arc<dyn OsCalls>,
}

impl Default for Hooks {
    fn default() -> Hooks {
        Hooks {
            now: None,
            sleep: Arc::new(std::thread::sleep),
            jitter: None,
            host: Arc::new(server),
            os: Arc::new(oscalls::Real),
        }
    }
}

/// A file's description, as Go's `fs.FileInfo` gives it.
#[derive(Clone, Debug)]
pub struct FileInfo {
    pub(crate) name: String,
    pub(crate) len: u64,
    pub(crate) modified: Option<SystemTime>,
    pub(crate) is_dir: bool,
    pub(crate) is_symlink: bool,
    pub(crate) meta: Option<std::fs::Metadata>,
}

impl FileInfo {
    /// The file's own name, as Go's `Name()`: the path's last element.
    pub fn name(&self) -> &str {
        &self.name
    }
    pub fn len(&self) -> u64 {
        self.len
    }
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
    pub fn modified(&self) -> Option<SystemTime> {
        self.modified
    }
    pub fn is_dir(&self) -> bool {
        self.is_dir
    }
    pub fn is_symlink(&self) -> bool {
        self.is_symlink
    }
    /// The system's own description, when it came from the file system.
    pub fn metadata(&self) -> Option<&std::fs::Metadata> {
        self.meta.as_ref()
    }

    /// `path`'s description from the system's. A junction is neither a folder nor a link,
    /// as Go (1.23 on) reads one; Rust's own description calls it a link.
    pub(crate) fn from_meta(name: String, m: std::fs::Metadata, path: &str) -> FileInfo {
        let is_symlink = m.file_type().is_symlink() && !oscalls::junction(path);
        FileInfo {
            name,
            len: m.len(),
            modified: m.modified().ok(),
            is_dir: m.is_dir(),
            is_symlink,
            meta: Some(m),
        }
    }
}

/// One entry of a folder, as Go's `fs.DirEntry` gives it.
#[derive(Clone, Debug)]
pub struct Entry {
    pub(crate) name: String,
    pub(crate) is_dir: bool,
    pub(crate) is_symlink: bool,
    pub(crate) info: Option<FileInfo>,
    pub(crate) path: String,
}

impl Entry {
    pub fn name(&self) -> &str {
        &self.name
    }
    /// Whether it is a folder; a link to one is a link, as in Go.
    pub fn is_dir(&self) -> bool {
        self.is_dir
    }
    pub fn is_symlink(&self) -> bool {
        self.is_symlink
    }
    /// Its description: as the listing read it, or read now, as Go's `Info()`.
    pub fn info(&self) -> io::Result<FileInfo> {
        match &self.info {
            Some(i) => Ok(i.clone()),
            None => oscalls::Real.lstat(&self.path),
        }
    }

    /// Go's `fs.FileInfoToDirEntry`.
    pub(crate) fn from_info(info: FileInfo, path: &str) -> Entry {
        Entry {
            name: info.name.clone(),
            is_dir: info.is_dir,
            is_symlink: info.is_symlink,
            path: path.to_string(),
            info: Some(info),
        }
    }
}

/// What a walk's function asks for besides carrying on: Go's `SkipDir`, `SkipAll`, or an
/// error that ends the walk.
#[derive(Debug)]
pub enum Walk {
    SkipDir,
    SkipAll,
    Err(io::Error),
}

impl From<io::Error> for Walk {
    fn from(e: io::Error) -> Walk {
        Walk::Err(e)
    }
}

/// Makes file system calls, retrying the safe ones over a slow link.
pub struct Fs {
    o: Options,
    log: Log,
    hooks: Hooks,
    /// Servers an operation gave up on, until one succeeds.
    down: Mutex<HashSet<String>>,
}

/// How much `read_file` asks for at a time: each chunk that arrives is progress,
/// restarting the give-up budget.
const CHUNK_SIZE: usize = 256 << 10;

impl Fs {
    /// An `Fs` with `o`'s bounds.
    pub fn new(o: Options) -> Fs {
        Fs::with_hooks(o, Hooks::default())
    }

    pub(crate) fn with_hooks(o: Options, hooks: Hooks) -> Fs {
        let log = o
            .log
            .clone()
            .unwrap_or_else(|| Arc::new(|line: &str| eprintln!("{line}")));
        Fs {
            o,
            log,
            hooks,
            down: Mutex::new(HashSet::new()),
        }
    }

    fn backoff(&self) -> Backoff {
        let mut b = Backoff::default();
        b.give_up = self.o.give_up;
        b.first_pause = self.o.first_pause;
        b.max_pause = self.o.max_pause;
        b.now = self.hooks.now.clone();
        b.jitter = self.hooks.jitter.clone();
        b
    }

    fn down(&self) -> std::sync::MutexGuard<'_, HashSet<String>> {
        self.down.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Runs `op`, which must be safe to repeat, on `path`, retrying it while it fails with
    /// a transient network error (Go's `Do`). It returns `op`'s last error, or a
    /// [`GaveUpError`] holding it once the budget is spent.
    pub fn run<T>(
        &self,
        path: impl AsRef<Path>,
        mut op: impl FnMut() -> io::Result<T>,
    ) -> io::Result<T> {
        let mut b = self.backoff();
        self.retry(&gopath::text(path.as_ref()), &mut b, |_| op(), one_line)
    }

    /// Runs `op` until it succeeds, fails with an answer, or `b` gives up; `why` is a
    /// failure's text for the retry line.
    fn retry<T>(
        &self,
        path: &str,
        b: &mut Backoff,
        mut op: impl FnMut(&mut Backoff) -> io::Result<T>,
        why: impl Fn(&io::Error) -> String,
    ) -> io::Result<T> {
        loop {
            let err = match op(b) {
                Ok(v) => {
                    self.up(path);
                    return Ok(v);
                }
                Err(e) => e,
            };
            if !transient(&err) {
                return Err(err);
            }
            let host = (self.hooks.host)(path);
            if self.down().contains(&host) {
                return Err(err);
            }
            let next = b.next_pause();
            if !next.ok {
                self.down().insert(host.clone());
                // Of kind Other: Go's os.IsNotExist and its kin don't look inside a give-up.
                return Err(io::Error::other(
                    GaveUpError::new(host, next.tried, errors::text(&err)).with_source(err),
                ));
            }
            (self.log)(&netclient::retry_line(
                &host,
                &why(&err),
                next.attempt,
                next.pause,
            ));
            (self.hooks.sleep)(next.pause);
        }
    }

    /// Clears a server's give-up once an operation on it succeeds.
    fn up(&self, path: &str) {
        let mut down = self.down();
        if !down.is_empty() {
            let host = (self.hooks.host)(path);
            down.remove(&host);
        }
    }

    /// Go's `os.ReadFile`, retried, carrying on after a failure at the byte it reached
    /// while the file is unchanged.
    pub fn read_file(&self, name: impl AsRef<Path>) -> io::Result<Vec<u8>> {
        let name = gopath::text(name.as_ref());
        let mut b = self.backoff();
        let r = std::cell::RefCell::new(Resumable::default());
        self.retry(
            &name,
            &mut b,
            |b| r.borrow_mut().read(&*self.hooks.os, &name, b),
            |err| {
                let n = r.borrow().buf.len();
                if n == 0 {
                    one_line(err)
                } else {
                    format!("{}, resuming at byte {n}", one_line(err))
                }
            },
        )?;
        Ok(r.into_inner().buf)
    }

    /// Go's `os.Stat`, retried.
    pub fn stat(&self, name: impl AsRef<Path>) -> io::Result<FileInfo> {
        let name = gopath::text(name.as_ref());
        self.run(&name, || self.hooks.os.stat(&name))
    }

    /// Go's `os.Lstat`, retried.
    pub fn lstat(&self, name: impl AsRef<Path>) -> io::Result<FileInfo> {
        let name = gopath::text(name.as_ref());
        self.run(&name, || self.hooks.os.lstat(&name))
    }

    /// Go's `os.ReadDir`, retried: the entries sorted by name; a failure part-way lists the
    /// folder again.
    pub fn read_dir(&self, name: impl AsRef<Path>) -> io::Result<Vec<Entry>> {
        let name = gopath::text(name.as_ref());
        self.run(&name, || self.hooks.os.read_dir(&name))
    }

    /// Go's `os.WriteFile`, made once: a write that failed may have reached the share in
    /// part, so it is never sent again here. `perm` is Go's: on Unix the new file's mode,
    /// on Windows read-only when it has no owner write bit.
    pub fn write_file(&self, name: impl AsRef<Path>, data: &[u8], perm: u32) -> io::Result<()> {
        self.hooks
            .os
            .write_file(&gopath::text(name.as_ref()), data, perm)
    }

    /// Go's `filepath.Glob` for a pattern whose folder has no wildcards, the folder listed
    /// with `read_dir`. Unlike `filepath.Glob`, a folder it can't list over a failing link
    /// is an error rather than no matches; a missing folder is still no matches. A pattern
    /// whose folder has wildcards is Go's `filepath.Glob`, unretried.
    pub fn glob(&self, pattern: &str) -> io::Result<Vec<PathBuf>> {
        let bad = || io::Error::new(io::ErrorKind::InvalidInput, gopath::BAD_PATTERN);
        let (dir, file) = gopath::split(pattern);
        if gopath::has_meta(dir) {
            return gopath::glob(pattern)
                .map(|m| m.into_iter().map(PathBuf::from).collect())
                .map_err(|()| bad());
        }
        gopath::matches(file, "").map_err(|()| bad())?;
        if !gopath::has_meta(file) {
            return match self.lstat(pattern) {
                Ok(_) => Ok(vec![PathBuf::from(pattern)]),
                Err(e) => network_only(e).map(|()| Vec::new()),
            };
        }
        let dir = if dir.is_empty() { "." } else { dir };
        let entries = match self.read_dir(dir) {
            Ok(entries) => entries,
            Err(e) => return network_only(e).map(|()| Vec::new()),
        };
        let mut out = Vec::new();
        for e in entries {
            if gopath::matches(file, &e.name) == Ok(true) {
                out.push(PathBuf::from(gopath::join(&[dir, &e.name])));
            }
        }
        Ok(out)
    }

    /// Go's `filepath.WalkDir`, with each folder listed, and the root read, by this `Fs`:
    /// `f` gets each path, its entry, and the error reading it, if any.
    pub fn walk_dir(
        &self,
        root: impl AsRef<Path>,
        mut f: impl FnMut(&Path, Option<&Entry>, Option<io::Error>) -> Result<(), Walk>,
    ) -> io::Result<()> {
        let root = gopath::text(root.as_ref());
        let res = match self.lstat(&root) {
            Err(e) => f(Path::new(&root), None, Some(e)),
            Ok(info) => self.walk(&root, &Entry::from_info(info, &root), &mut f),
        };
        match res {
            Ok(()) | Err(Walk::SkipDir) | Err(Walk::SkipAll) => Ok(()),
            Err(Walk::Err(e)) => Err(e),
        }
    }

    fn walk(
        &self,
        path: &str,
        d: &Entry,
        f: &mut impl FnMut(&Path, Option<&Entry>, Option<io::Error>) -> Result<(), Walk>,
    ) -> Result<(), Walk> {
        let r = f(Path::new(path), Some(d), None);
        if r.is_err() || !d.is_dir {
            if matches!(r, Err(Walk::SkipDir)) && d.is_dir {
                return Ok(());
            }
            return r;
        }
        let entries = match self.read_dir(path) {
            Ok(entries) => entries,
            Err(e) => {
                let r = f(Path::new(path), Some(d), Some(e));
                if r.is_err() {
                    if matches!(r, Err(Walk::SkipDir)) && d.is_dir {
                        return Ok(());
                    }
                    return r;
                }
                Vec::new()
            }
        };
        for e in &entries {
            match self.walk(&gopath::join(&[path, &e.name]), e, f) {
                Ok(()) => {}
                Err(Walk::SkipDir) => break,
                Err(other) => return Err(other),
            }
        }
        Ok(())
    }
}

/// Keeps `filepath.Glob`'s silence about errors except a network failure's.
fn network_only(err: io::Error) -> io::Result<()> {
    let gave_up = err
        .get_ref()
        .is_some_and(|e| e.downcast_ref::<GaveUpError>().is_some());
    if gave_up || transient(&err) {
        Err(err)
    } else {
        Ok(())
    }
}

/// One `read_file`: what it has read so far, and the size and time of the file it was
/// read from.
#[derive(Default)]
struct Resumable {
    buf: Vec<u8>,
    seen: Option<(u64, Option<SystemTime>)>,
}

impl Resumable {
    /// Opens the file and reads it to the end, from where an earlier attempt stopped if
    /// the file is unchanged since, or from the start.
    fn read(&mut self, os: &dyn OsCalls, name: &str, b: &mut Backoff) -> io::Result<()> {
        let mut fh = os.open(name)?;
        let info = fh.stat()?;
        let now = (info.len, info.modified);
        if self.seen != Some(now) {
            self.seen = Some(now);
            self.buf = Vec::with_capacity(info.len as usize);
        }
        if !self.buf.is_empty() {
            fh.seek(self.buf.len() as u64)?;
        }
        let mut chunk = vec![0u8; CHUNK_SIZE];
        loop {
            let n = fh.read(&mut chunk)?;
            if n == 0 {
                return Ok(());
            }
            self.buf.extend_from_slice(&chunk[..n]);
            b.progress();
        }
    }
}

/// The computer `path` is on: a UNC path's server, a mapped drive's server, or else the
/// path's volume (on Unix, the path itself).
pub fn server(path: &str) -> String {
    let mut p = path.replace('/', "\\");
    if p.len() >= 8 && p.as_bytes()[..8].eq_ignore_ascii_case(br"\\?\UNC\") {
        p = format!(r"\\{}", &p[8..]);
    }
    if p.starts_with(r"\\") && !p.starts_with(r"\\?\") {
        let rest = &p[2..];
        return rest.split_once('\\').map_or(rest, |(s, _)| s).to_string();
    }
    let vol = gopath::volume_name(p.strip_prefix(r"\\?\").unwrap_or(&p));
    if vol.len() == 2 && vol.as_bytes()[1] == b':' {
        let remote = oscalls::mapped_to(&vol);
        if remote.starts_with(r"\\") {
            return server(&remote);
        }
    }
    if vol.is_empty() {
        return path.to_string();
    }
    vol
}

/// Go's `path/filepath` as the Go package's users call it, byte for byte, with Windows'
/// rules on Windows (either slash a separator, drive letters, UNC and device volumes) and
/// Unix's elsewhere: a converted crate that builds or prints paths as its Go did takes them
/// from here.
pub mod filepath {
    use std::fmt;

    pub use crate::gopath::{
        BAD_PATTERN, base, clean, dir, ext, from_slash_str as from_slash, is_abs, join, split,
        to_slash, volume_name,
    };

    /// Go's `filepath.ErrBadPattern`: "syntax error in pattern".
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct BadPattern;

    impl fmt::Display for BadPattern {
        fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
            f.write_str(BAD_PATTERN)
        }
    }

    impl std::error::Error for BadPattern {}

    /// Go's `filepath.Match`: whether `name` matches the shell pattern, or
    /// [`BadPattern`] for a malformed one.
    pub fn matches(pattern: &str, name: &str) -> Result<bool, BadPattern> {
        crate::gopath::matches(pattern, name).map_err(|()| BadPattern)
    }
}
