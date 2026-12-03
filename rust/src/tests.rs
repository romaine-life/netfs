//! Go's tests carried over, over a fake share: time moves only when it sleeps, each call
//! takes the next of a script of errors (none once the script runs out), and every retry
//! line is kept. Windows only where they script Windows' network errors.

use std::collections::VecDeque;
use std::io;
use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::errors::{errno, path_error};
use crate::oscalls::{NetFile, OsCalls};
use crate::{Entry, FileInfo, Fs, GaveUpError, Hooks, Options, Walk, gopath, server};

const STATE_FILE: &str = r"\\NelsonNAS\files\shell-config-profile-home\machine\state.json";

#[derive(Default)]
struct State {
    elapsed: Duration,
    slept: Vec<Duration>,
    lines: Vec<String>,
    errs: VecDeque<Option<i32>>,
    calls: usize,
    writes: usize,
}

type Opener = Arc<dyn Fn(&str) -> io::Result<Box<dyn NetFile>> + Send + Sync>;

struct FakeOs {
    st: Arc<Mutex<State>>,
    open: Mutex<Option<Opener>>,
}

fn next(st: &Mutex<State>, name: &str) -> io::Result<()> {
    let mut s = st.lock().unwrap();
    s.calls += 1;
    match s.errs.pop_front().flatten() {
        Some(code) => Err(path_error("read", name, io::Error::from_raw_os_error(code))),
        None => Ok(()),
    }
}

fn file_info(name: &str, len: u64, modified: u64, is_dir: bool) -> FileInfo {
    FileInfo {
        name: name.to_string(),
        len,
        modified: Some(UNIX_EPOCH + Duration::from_secs(modified)),
        is_dir,
        is_symlink: false,
        meta: None,
    }
}

fn info_for(name: &str) -> FileInfo {
    if name.ends_with(".json") {
        file_info("state.json", 2, 0, false)
    } else {
        file_info("machine", 0, 0, true)
    }
}

impl OsCalls for FakeOs {
    fn open(&self, name: &str) -> io::Result<Box<dyn NetFile>> {
        if let Some(open) = self.open.lock().unwrap().clone() {
            return open(name);
        }
        // Each attempt's first read takes the script's next error.
        let st = self.st.clone();
        let name = name.to_string();
        Ok(Box::new(FakeFile::new(
            b"{}",
            file_info("state.json", 2, 0, false),
            0,
            move |_, _| next(&st, &name),
        )))
    }
    fn stat(&self, name: &str) -> io::Result<FileInfo> {
        next(&self.st, name).map(|()| info_for(name))
    }
    fn lstat(&self, name: &str) -> io::Result<FileInfo> {
        next(&self.st, name).map(|()| info_for(name))
    }
    fn read_dir(&self, name: &str) -> io::Result<Vec<Entry>> {
        next(&self.st, name)?;
        let info = file_info("state.json", 2, 0, false);
        Ok(vec![Entry::from_info(
            info,
            &gopath::join(&[name, "state.json"]),
        )])
    }
    fn write_file(&self, name: &str, _: &[u8], _: u32) -> io::Result<()> {
        self.st.lock().unwrap().writes += 1;
        next(&self.st, name)
    }
}

type Fail = Box<dyn FnMut(u64, u64) -> io::Result<()> + Send>;

/// Serves `data` in reads of at most `step` bytes (all of it when 0); `fail` is asked
/// before each read, given the offset and where the attempt began, and its error ends
/// the read there.
struct FakeFile {
    data: Vec<u8>,
    info: FileInfo,
    pos: u64,
    step: usize,
    started: u64,
    fail: Fail,
    seeks: Option<Arc<Mutex<Vec<u64>>>>,
}

impl FakeFile {
    fn new(
        data: &[u8],
        info: FileInfo,
        step: usize,
        fail: impl FnMut(u64, u64) -> io::Result<()> + Send + 'static,
    ) -> FakeFile {
        FakeFile {
            data: data.to_vec(),
            info,
            pos: 0,
            step,
            started: 0,
            fail: Box::new(fail),
            seeks: None,
        }
    }
}

impl NetFile for FakeFile {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if self.pos >= self.data.len() as u64 {
            return Ok(0);
        }
        (self.fail)(self.pos, self.started)?;
        let mut want = buf.len();
        if self.step > 0 {
            want = want.min(self.step);
        }
        let rest = &self.data[self.pos as usize..];
        let n = want.min(rest.len());
        buf[..n].copy_from_slice(&rest[..n]);
        self.pos += n as u64;
        Ok(n)
    }
    fn seek(&mut self, pos: u64) -> io::Result<()> {
        if let Some(seeks) = &self.seeks {
            seeks.lock().unwrap().push(pos);
        }
        self.started = pos;
        self.pos = pos;
        Ok(())
    }
    fn stat(&self) -> io::Result<FileInfo> {
        Ok(self.info.clone())
    }
}

struct Share {
    fs: Fs,
    st: Arc<Mutex<State>>,
    os: Arc<FakeOs>,
}

fn new_share(errs: &[Option<i32>], o: Options) -> Share {
    let st = Arc::new(Mutex::new(State {
        errs: errs.iter().copied().collect(),
        ..Default::default()
    }));
    let os = Arc::new(FakeOs {
        st: st.clone(),
        open: Mutex::new(None),
    });
    let start = Instant::now();
    let (s1, s2, s3) = (st.clone(), st.clone(), st.clone());
    let hooks = Hooks {
        now: Some(Arc::new(move || start + s1.lock().unwrap().elapsed)),
        sleep: Arc::new(move |d| {
            let mut s = s2.lock().unwrap();
            s.slept.push(d);
            s.elapsed += d;
        }),
        jitter: Some(Arc::new(|d| d)),
        host: Arc::new(|_: &str| "NelsonNAS".to_string()),
        os: os.clone(),
    };
    let o = Options {
        log: Some(Arc::new(move |line: &str| {
            s3.lock().unwrap().lines.push(line.to_string())
        })),
        ..o
    };
    Share {
        fs: Fs::with_hooks(o, hooks),
        st,
        os,
    }
}

const UNEXP_NET_ERR: i32 = 59;
const NETNAME_DELETED: i32 = 64;
const SEM_TIMEOUT: i32 = 121;

/// A read that fails part-way carries on at the byte it reached, the budget restarting
/// with each chunk, so a file that keeps arriving finishes however many failures it takes.
#[cfg(windows)]
#[test]
fn read_resumes_at_the_byte_it_reached() {
    // A budget that three failures in a row would spend (1s, then 0.5s, then give up):
    // only progress restarting it lets the read finish.
    let s = new_share(
        &[],
        Options {
            give_up: Duration::from_millis(1500),
            ..Default::default()
        },
    );
    let opens = Arc::new(Mutex::new(0));
    let seeks = Arc::new(Mutex::new(Vec::new()));
    let (o2, k2) = (opens.clone(), seeks.clone());
    *s.os.open.lock().unwrap() = Some(Arc::new(move |_| {
        *o2.lock().unwrap() += 1;
        let mut f = FakeFile::new(
            b"0123456789",
            file_info("shows.db", 10, 5, false),
            3,
            |at, started| {
                // Each attempt delivers one chunk, then the link drops: far more failures
                // than the budget allows without progress.
                if at > 0 && at % 3 == 0 && at != started {
                    return Err(path_error(
                        "read",
                        r"S:\shows.db",
                        io::Error::from_raw_os_error(UNEXP_NET_ERR),
                    ));
                }
                Ok(())
            },
        );
        f.seeks = Some(k2.clone());
        Ok(Box::new(f) as Box<dyn NetFile>)
    }));
    let b = s.fs.read_file(r"S:\shows.db").unwrap();
    assert_eq!(b, b"0123456789");
    assert_eq!(*opens.lock().unwrap(), 4);
    assert_eq!(*seeks.lock().unwrap(), vec![3, 6, 9]);
    let st = s.st.lock().unwrap();
    assert_eq!(st.lines.len(), 3, "{:?}", st.lines);
    assert!(
        st.lines[0]
            .split(", retrying")
            .next()
            .unwrap()
            .ends_with("resuming at byte 3"),
        "{:?}",
        st.lines
    );
}

/// A file that changed between attempts is read again from the start, never joined.
#[cfg(windows)]
#[test]
fn read_starts_again_when_the_file_changed() {
    let s = new_share(&[], Options::default());
    let attempt = Arc::new(Mutex::new(0));
    *s.os.open.lock().unwrap() = Some(Arc::new(move |_| {
        let mut a = attempt.lock().unwrap();
        *a += 1;
        if *a == 1 {
            return Ok(Box::new(FakeFile::new(
                b"old-old-old",
                file_info("shows.db", 11, 5, false),
                4,
                |at, _| {
                    if at >= 4 {
                        return Err(io::Error::from_raw_os_error(NETNAME_DELETED));
                    }
                    Ok(())
                },
            )) as Box<dyn NetFile>);
        }
        Ok(Box::new(FakeFile::new(
            b"new-new-new!",
            file_info("shows.db", 12, 6, false),
            0,
            |_, _| Ok(()),
        )))
    }));
    assert_eq!(s.fs.read_file(r"S:\shows.db").unwrap(), b"new-new-new!");
}

#[cfg(windows)]
#[test]
fn a_transient_error_is_retried_and_logged() {
    let s = new_share(
        &[Some(UNEXP_NET_ERR), Some(NETNAME_DELETED)],
        Options::default(),
    );
    assert_eq!(s.fs.read_file(STATE_FILE).unwrap(), b"{}");
    let st = s.st.lock().unwrap();
    assert_eq!(st.calls, 3);
    assert_eq!(
        st.lines,
        vec![
            format!(
                "slow link to NelsonNAS: read {STATE_FILE}: An unexpected network error occurred, retrying (1) in 1s"
            ),
            format!(
                "slow link to NelsonNAS: read {STATE_FILE}: The specified network name is no longer available, retrying (2) in 2s"
            ),
        ]
    );
}

#[cfg(windows)]
#[test]
fn answers_are_not_retried() {
    // Not found, path not found, access denied, a refused logon, a share the server lacks.
    for code in [2, 3, 5, 1326, 67] {
        let s = new_share(&[Some(code)], Options::default());
        let err = s.fs.read_file(STATE_FILE).unwrap_err();
        let st = s.st.lock().unwrap();
        assert!(
            errno(&err) == Some(code) && st.calls == 1 && st.lines.is_empty(),
            "{code}: {err} after {} calls",
            st.calls
        );
    }
    let s = new_share(&[Some(2)], Options::default());
    assert_eq!(
        s.fs.stat(STATE_FILE).unwrap_err().kind(),
        io::ErrorKind::NotFound
    );
}

#[cfg(windows)]
#[test]
fn gives_up_after_the_budget() {
    let s = new_share(&[Some(SEM_TIMEOUT); 100], Options::default());
    let err = s.fs.read_dir(r"S:\machine").unwrap_err();
    let gave_up = err
        .get_ref()
        .and_then(|e| e.downcast_ref::<GaveUpError>())
        .expect("a give-up");
    assert_eq!(gave_up.host, "NelsonNAS");
    assert_eq!(gave_up.tried, netclient::DEFAULT_GIVE_UP);
    assert_eq!(
        errno(&err),
        Some(SEM_TIMEOUT),
        "the give-up doesn't hold the last error"
    );
    assert_eq!(
        err.to_string(),
        r"gave up on NelsonNAS after 10m0s of retrying a slow or failing link: read S:\machine: The semaphore timeout period has expired."
    );
    {
        let st = s.st.lock().unwrap();
        assert!(st.slept.iter().all(|&d| d <= netclient::DEFAULT_MAX_PAUSE));
        assert_eq!(
            st.slept.iter().sum::<Duration>(),
            netclient::DEFAULT_GIVE_UP
        );
        assert_eq!(st.lines.len(), st.slept.len());
    }

    // The server is down now: the next read is tried once, and a success clears it.
    let calls = s.st.lock().unwrap().calls;
    let err = s.fs.read_file(STATE_FILE).unwrap_err();
    assert!(
        errno(&err) == Some(SEM_TIMEOUT) && s.st.lock().unwrap().calls == calls + 1,
        "{err}"
    );
    s.st.lock().unwrap().errs = [None, Some(UNEXP_NET_ERR)].into_iter().collect();
    s.fs.read_file(STATE_FILE).unwrap();
    s.fs.read_file(STATE_FILE)
        .expect("a read after the server came back wasn't retried");
}

#[cfg(windows)]
#[test]
fn a_write_is_not_retried() {
    let s = new_share(&[Some(UNEXP_NET_ERR)], Options::default());
    let err = s.fs.write_file(STATE_FILE, b"{}", 0o644).unwrap_err();
    let st = s.st.lock().unwrap();
    assert!(errno(&err) == Some(UNEXP_NET_ERR) && st.writes == 1 && st.lines.is_empty());
}

#[cfg(windows)]
#[test]
fn walk_dir_and_glob_retry_each_listing() {
    // The root's lstat, then the listing, each failing once.
    let s = new_share(
        &[Some(UNEXP_NET_ERR), None, Some(UNEXP_NET_ERR)],
        Options::default(),
    );
    let mut seen = Vec::new();
    s.fs.walk_dir(r"\\NelsonNAS\files\machine", |p, _, err| {
        if let Some(e) = err {
            return Err(Walk::Err(e));
        }
        seen.push(p.file_name().unwrap().to_string_lossy().into_owned());
        Ok(())
    })
    .unwrap();
    assert_eq!(seen, ["machine", "state.json"]);
    assert_eq!(s.st.lock().unwrap().lines.len(), 2);

    let s = new_share(&[Some(NETNAME_DELETED)], Options::default());
    let m = s.fs.glob(r"\\NelsonNAS\files\machine\*.json").unwrap();
    assert_eq!(m, [Path::new(r"\\NelsonNAS\files\machine\state.json")]);
    assert_eq!(s.st.lock().unwrap().lines.len(), 1);
    let s = new_share(&[Some(3)], Options::default());
    assert!(
        s.fs.glob(r"\\NelsonNAS\files\gone\*.ttf")
            .unwrap()
            .is_empty()
    );
}

#[test]
fn the_server_a_path_is_on() {
    for (path, want) in [
        (r"\\NelsonNAS\files\shell-config-profile-home", "NelsonNAS"),
        (r"\\?\UNC\NelsonNAS\tools\tmux\current.json", "NelsonNAS"),
        ("//NelsonNAS/spt-config/menu.yaml", "NelsonNAS"),
    ] {
        assert_eq!(server(path), want, "{path}");
    }
}

/// A real folder, read through the real calls: what Go's os reads.
#[test]
fn local_files_go_through_the_same_calls() {
    let dir = tempfile::tempdir().unwrap();
    let d = dir.path().to_string_lossy().into_owned();
    let fs = Fs::new(Options::default());
    fs.write_file(gopath::join(&[&d, "b.txt"]), b"bee", 0o644)
        .unwrap();
    fs.write_file(gopath::join(&[&d, "a.txt"]), b"a", 0o644)
        .unwrap();
    std::fs::create_dir(gopath::join(&[&d, "sub"])).unwrap();
    assert_eq!(fs.read_file(gopath::join(&[&d, "b.txt"])).unwrap(), b"bee");
    let names: Vec<String> = fs
        .read_dir(&d)
        .unwrap()
        .iter()
        .map(|e| e.name().to_string())
        .collect();
    assert_eq!(names, ["a.txt", "b.txt", "sub"]);
    let info = fs.stat(gopath::join(&[&d, "b.txt"])).unwrap();
    assert_eq!(
        (info.name(), info.len(), info.is_dir()),
        ("b.txt", 3, false)
    );
    assert!(info.modified().unwrap() <= SystemTime::now());
    let missing = gopath::join(&[&d, "missing.txt"]);
    let err = fs.read_file(&missing).unwrap_err();
    assert_eq!(err.kind(), io::ErrorKind::NotFound);
    assert!(
        err.to_string().starts_with(&format!("open {missing}: ")),
        "{err}"
    );
    let m = fs.glob(&gopath::join(&[&d, "*.txt"])).unwrap();
    assert_eq!(m.len(), 2);
    let mut walked = Vec::new();
    fs.walk_dir(&d, |p, _, _| {
        walked.push(p.to_string_lossy().into_owned());
        Ok(())
    })
    .unwrap();
    assert_eq!(walked.len(), 4);
}

/// Each answer is what Go's path/filepath gives on Windows.
#[cfg(windows)]
#[test]
fn paths_are_cleaned_joined_and_matched_as_go_does() {
    for (p, want) in [
        (r"a\..\c:", r".\c:"),
        (r"C:\a\..\..\b\", r"C:\b"),
        (r"\\server\share\..\x", r"\\server\share\x"),
        ("", "."),
        ("C:", "C:."),
        (r"\\?\c:\", r"\\?\c:\"),
        ("a//b/./c/", r"a\b\c"),
    ] {
        assert_eq!(gopath::clean(p), want, "clean {p:?}");
    }
    assert_eq!(gopath::join(&["C:", "f"]), "C:f");
    assert_eq!(gopath::join(&[r"\", "??", "x"]), r"\.\??\x");
    assert_eq!(gopath::split(r"C:\a\b.txt"), (r"C:\a\", "b.txt"));
    assert_eq!(gopath::matches("*.json", "a.json"), Ok(true));
    assert_eq!(gopath::matches("[a-c]?x", "bzx"), Ok(true));
    assert_eq!(gopath::matches("[^a-c]x", "bx"), Ok(false));
    assert_eq!(gopath::matches("[", "x"), Err(()));
    assert_eq!(gopath::matches(r"a\b", r"a\b"), Ok(true));
}

#[test]
fn a_failure_wrapped_outside_reads_as_gos_os_package() {
    let dir = tempfile::tempdir().unwrap();
    let missing = dir.path().join("outbox.json");
    let path = missing.display().to_string();
    let err = std::fs::read(&missing).unwrap_err();
    let wrapped = crate::path_error("open", &path, err);
    assert_eq!(wrapped.kind(), std::io::ErrorKind::NotFound);
    let want = if cfg!(windows) {
        format!("open {path}: The system cannot find the file specified.")
    } else {
        format!("open {path}: no such file or directory")
    };
    assert_eq!(crate::error_text(&wrapped), want);
}
