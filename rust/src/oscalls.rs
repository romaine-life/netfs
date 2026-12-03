//! The file system calls an `Fs` makes, which tests replace, and the real ones, failing
//! as Go's os package fails: the same operation names in the error, and a folder opened
//! for reading failing at its first read, as Go's does.

use std::fs;
use std::io::{self, Read, Seek, SeekFrom, Write};

use crate::errors::{invalid_argument, is_a_directory, path_error};
use crate::{Entry, FileInfo};

/// An open file `read_file` reads through.
pub(crate) trait NetFile {
    /// Bytes read; 0 at the end.
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize>;
    /// Moves to `pos` from the start.
    fn seek(&mut self, pos: u64) -> io::Result<()>;
    fn stat(&self) -> io::Result<FileInfo>;
}

pub(crate) trait OsCalls: Send + Sync {
    fn open(&self, name: &str) -> io::Result<Box<dyn NetFile>>;
    fn stat(&self, name: &str) -> io::Result<FileInfo>;
    fn lstat(&self, name: &str) -> io::Result<FileInfo>;
    fn read_dir(&self, name: &str) -> io::Result<Vec<Entry>>;
    fn write_file(&self, name: &str, data: &[u8], perm: u32) -> io::Result<()>;
}

/// Go's `basename` for `os.Stat`'s name: the path's last element, trailing separators
/// and a drive letter dropped.
pub(crate) fn basename(name: &str) -> String {
    let mut name = name.as_bytes();
    if cfg!(windows) {
        if name.len() == 2 && name[1] == b':' {
            name = b".";
        } else if name.len() > 2 && name[1] == b':' {
            name = &name[2..];
        }
    }
    let sep = |c: u8| c == b'/' || (cfg!(windows) && c == b'\\');
    let mut i = name.len().saturating_sub(1);
    while i > 0 && sep(name[i]) {
        name = &name[..i];
        i -= 1;
    }
    let mut j = i as isize - 1;
    while j >= 0 {
        if sep(name[j as usize]) {
            name = &name[j as usize + 1..];
            break;
        }
        j -= 1;
    }
    String::from_utf8_lossy(name).into_owned()
}

pub(crate) struct Real;

struct RealFile {
    name: String,
    file: Option<fs::File>,
}

impl NetFile for RealFile {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        match &mut self.file {
            Some(f) => f.read(buf).map_err(|e| path_error("read", &self.name, e)),
            // A folder: Go opens it, and its read fails.
            None => Err(path_error("read", &self.name, incorrect_function())),
        }
    }
    fn seek(&mut self, pos: u64) -> io::Result<()> {
        match &mut self.file {
            Some(f) => f
                .seek(SeekFrom::Start(pos))
                .map(|_| ())
                .map_err(|e| path_error("seek", &self.name, e)),
            None => Ok(()),
        }
    }
    fn stat(&self) -> io::Result<FileInfo> {
        let m = match &self.file {
            Some(f) => f.metadata(),
            None => fs::metadata(&self.name),
        };
        m.map(|m| FileInfo::from_meta(basename(&self.name), m, &self.name))
            .map_err(|e| path_error("stat", &self.name, e))
    }
}

/// ERROR_INVALID_FUNCTION on Windows, what reading a folder gives Go; EISDIR elsewhere.
fn incorrect_function() -> io::Error {
    if cfg!(windows) {
        io::Error::from_raw_os_error(1)
    } else {
        io::Error::from_raw_os_error(21)
    }
}

fn nul(name: &str) -> bool {
    name.contains('\0')
}

impl OsCalls for Real {
    fn open(&self, name: &str) -> io::Result<Box<dyn NetFile>> {
        if nul(name) {
            return Err(path_error("open", name, invalid_argument()));
        }
        match fs::File::open(name) {
            Ok(f) => Ok(Box::new(RealFile {
                name: name.to_string(),
                file: Some(f),
            })),
            Err(e) => {
                if cfg!(windows) && fs::metadata(name).is_ok_and(|m| m.is_dir()) {
                    return Ok(Box::new(RealFile {
                        name: name.to_string(),
                        file: None,
                    }));
                }
                Err(path_error("open", name, e))
            }
        }
    }

    fn stat(&self, name: &str) -> io::Result<FileInfo> {
        stat(name, "Stat", |p| fs::metadata(p))
    }

    fn lstat(&self, name: &str) -> io::Result<FileInfo> {
        stat(name, "Lstat", |p| fs::symlink_metadata(p))
    }

    fn read_dir(&self, name: &str) -> io::Result<Vec<Entry>> {
        if nul(name) {
            return Err(path_error("open", name, invalid_argument()));
        }
        let rd = fs::read_dir(name).map_err(|e| path_error("open", name, dir_error(name, e)))?;
        let mut out = Vec::new();
        for e in rd {
            let e = e.map_err(|e| path_error("readdir", name, e))?;
            let entry_name = e.file_name().to_string_lossy().into_owned();
            let path = crate::gopath::join(&[name, &entry_name]);
            let ft = e.file_type().map_err(|e| path_error("readdir", name, e))?;
            // Windows lists a folder's entries with their descriptions; elsewhere Go
            // reads one when asked.
            let info = if cfg!(windows) {
                e.metadata()
                    .ok()
                    .map(|m| FileInfo::from_meta(entry_name.clone(), m, &path))
            } else {
                None
            };
            out.push(Entry {
                name: entry_name,
                is_dir: ft.is_dir(),
                is_symlink: ft.is_symlink() && !junction(&path),
                info,
                path,
            });
        }
        out.sort_by(|a, b| a.name.cmp(&b.name));
        Ok(out)
    }

    fn write_file(&self, name: &str, data: &[u8], perm: u32) -> io::Result<()> {
        if nul(name) {
            return Err(path_error("open", name, invalid_argument()));
        }
        let mut o = fs::OpenOptions::new();
        o.write(true).create(true).truncate(true);
        #[cfg(unix)]
        std::os::unix::fs::OpenOptionsExt::mode(&mut o, perm);
        #[cfg(windows)]
        if perm & 0o200 == 0 {
            // Go's os.OpenFile makes a file without the owner's write bit read-only.
            std::os::windows::fs::OpenOptionsExt::attributes(&mut o, 1); // FILE_ATTRIBUTE_READONLY
        }
        let mut f = o.open(name).map_err(|e| {
            if cfg!(windows) && fs::metadata(name).is_ok_and(|m| m.is_dir()) {
                return path_error("open", name, is_a_directory());
            }
            path_error("open", name, e)
        })?;
        f.write_all(data).map_err(|e| path_error("write", name, e))
    }
}

/// Go's stat: a description named by the path's last element, or its error under the
/// call Go names (`GetFileAttributesEx` on Windows, `stat` or `lstat` elsewhere).
fn stat(name: &str, go_op: &str, f: fn(&str) -> io::Result<fs::Metadata>) -> io::Result<FileInfo> {
    if nul(name) {
        return Err(path_error(go_op, name, invalid_argument()));
    }
    let op = if cfg!(windows) {
        "GetFileAttributesEx".to_string()
    } else {
        go_op.to_lowercase()
    };
    f(name)
        .map(|m| FileInfo::from_meta(basename(name), m, name))
        .map_err(|e| path_error(&op, name, e))
}

/// Go opens a Windows folder before listing it, so a folder that isn't there fails as
/// opening it does (a missing name, or a missing path), and a file named as a folder as a
/// path not found; Rust's listing reports a path not found, or an invalid folder name.
fn dir_error(name: &str, e: io::Error) -> io::Error {
    const ERROR_PATH_NOT_FOUND: i32 = 3;
    const ERROR_DIRECTORY: i32 = 267;
    if !cfg!(windows) {
        return e;
    }
    match e.raw_os_error() {
        Some(ERROR_DIRECTORY) => io::Error::from_raw_os_error(ERROR_PATH_NOT_FOUND),
        Some(ERROR_PATH_NOT_FOUND) => match fs::symlink_metadata(name) {
            Err(opened) if opened.raw_os_error().is_some() => opened,
            _ => e,
        },
        _ => e,
    }
}

/// Whether `path` itself is a junction (a mount point reparse point), which Go reads as
/// neither a folder nor a link. Asked only of what Rust calls a link.
#[cfg(windows)]
pub(crate) fn junction(path: &str) -> bool {
    use windows_sys::Win32::Storage::FileSystem::{FindClose, FindFirstFileW, WIN32_FIND_DATAW};
    const IO_REPARSE_TAG_MOUNT_POINT: u32 = 0xA000_0003;
    if path.contains('\0') {
        return false;
    }
    let wide: Vec<u16> = path.encode_utf16().chain([0]).collect();
    // SAFETY: a NUL-ended name and a find record to fill, closed after.
    unsafe {
        let mut data: WIN32_FIND_DATAW = std::mem::zeroed();
        let h = FindFirstFileW(wide.as_ptr(), &mut data);
        if h == windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE {
            return false;
        }
        FindClose(h);
        data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT
    }
}

#[cfg(not(windows))]
pub(crate) fn junction(_: &str) -> bool {
    false
}

/// The share a drive letter is mapped to, or "" for a local drive.
#[cfg(windows)]
pub(crate) fn mapped_to(drive: &str) -> String {
    use windows_sys::Win32::NetworkManagement::WNet::WNetGetConnectionW;
    if drive.contains('\0') {
        return String::new();
    }
    let local: Vec<u16> = drive.encode_utf16().chain([0]).collect();
    let mut buf = vec![0u16; 1024];
    let mut n = buf.len() as u32;
    // SAFETY: a NUL-ended drive name and a buffer with its length in characters.
    let r = unsafe { WNetGetConnectionW(local.as_ptr(), buf.as_mut_ptr(), &mut n) };
    if r != 0 {
        return String::new();
    }
    let end = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
    String::from_utf16_lossy(&buf[..end])
}

/// There are no mapped drives off Windows.
#[cfg(not(windows))]
pub(crate) fn mapped_to(_: &str) -> String {
    String::new()
}
