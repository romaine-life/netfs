//! Errors as Go's os package and netfs word them, and which of them may pass.

use std::fmt;
use std::io;
use std::time::Duration;

/// A failed file call, as Go's `*fs.PathError` reads: "<op> <path>: <system's message>".
/// It is the inner error of the `io::Error` a call returns, whose kind is the system
/// error's, so `kind() == NotFound` is Go's `os.IsNotExist`.
#[derive(Debug)]
pub struct PathError {
    pub op: String,
    pub path: String,
    pub err: io::Error,
}

impl fmt::Display for PathError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} {}: {}", self.op, self.path, os_text(&self.err))
    }
}

impl std::error::Error for PathError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        Some(&self.err)
    }
}

/// `err` from the call `op` on `path`, worded as Go's `*fs.PathError`: what a crate that
/// does its own file calls (feed-client's outbox) wraps a failure in to read as Go's
/// `os` package words it (`open <path>: The system cannot find the file specified.`).
pub fn path_error(op: &str, path: &str, err: io::Error) -> io::Error {
    io::Error::new(
        err.kind(),
        PathError {
            op: op.to_string(),
            path: path.to_string(),
            err,
        },
    )
}

/// Go's `syscall.EINVAL` for a path holding a NUL, which Go refuses before calling.
pub(crate) fn invalid_argument() -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, GoErrno("invalid argument"))
}

/// Go's `syscall.EISDIR`, which Go's Windows open gives a folder opened for writing.
pub(crate) fn is_a_directory() -> io::Error {
    io::Error::new(io::ErrorKind::IsADirectory, GoErrno("is a directory"))
}

/// One of the errors Go's syscall package invents on Windows, in its words.
#[derive(Debug)]
struct GoErrno(&'static str);

impl fmt::Display for GoErrno {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.0)
    }
}

impl std::error::Error for GoErrno {}

/// An operation that kept failing until the give-up budget passed without progress, as
/// netclient's Go `GaveUpError` reads. The `io::Error` holding it is of kind
/// `Other`, as Go's `os.IsNotExist` doesn't look inside one; `transient` and the last
/// failure do.
#[derive(Debug)]
pub struct GaveUpError {
    pub host: String,
    /// How long it was retried.
    pub tried: Duration,
    /// The last failure.
    pub last: io::Error,
}

impl fmt::Display for GaveUpError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "gave up on {} after {} of retrying a slow or failing link: {}",
            self.host,
            crate::godur::string(crate::godur::round(self.tried)),
            text(&self.last)
        )
    }
}

impl std::error::Error for GaveUpError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        Some(&self.last)
    }
}

/// An error's text as Go prints it: a system error in Go's words, anything else as it is.
pub fn text(err: &io::Error) -> String {
    match err.get_ref() {
        Some(inner) => inner.to_string(),
        None => os_text(err),
    }
}

/// The system error inside `err`, through the errors this crate wraps, as Go's
/// `errors.As(err, &errno)` finds it.
pub(crate) fn errno(err: &io::Error) -> Option<i32> {
    if let Some(code) = err.raw_os_error() {
        return Some(code);
    }
    let inner = err.get_ref()?;
    if let Some(p) = inner.downcast_ref::<PathError>() {
        return errno(&p.err);
    }
    if let Some(g) = inner.downcast_ref::<GaveUpError>() {
        return errno(&g.last);
    }
    None
}

/// A system error as Go words it: on Windows the system's English message (Go's
/// `syscall.Errno`), on Unix its message in lower case, as Go's own table has them.
pub fn os_text(err: &io::Error) -> String {
    #[cfg(windows)]
    if let Some(code) = err.raw_os_error() {
        return windows_text(code as u32);
    }
    if err.get_ref().is_some() {
        return text(err);
    }
    let s = err.to_string();
    let s = match s.rfind(" (os error ") {
        Some(i) if s.ends_with(')') => s[..i].to_string(),
        _ => s,
    };
    if cfg!(unix) {
        let mut c = s.chars();
        if let Some(first) = c.next() {
            return first.to_lowercase().chain(c).collect();
        }
    }
    s
}

#[cfg(windows)]
fn windows_text(code: u32) -> String {
    use windows_sys::Win32::System::Diagnostics::Debug::{
        FORMAT_MESSAGE_ARGUMENT_ARRAY, FORMAT_MESSAGE_FROM_SYSTEM, FORMAT_MESSAGE_IGNORE_INSERTS,
        FormatMessageW,
    };
    let mut buf = [0u16; 300];
    let flags =
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ARGUMENT_ARRAY | FORMAT_MESSAGE_IGNORE_INSERTS;
    let mut n = 0;
    for lang in [0x0409, 0] {
        // SAFETY: the buffer and its length in characters are passed together.
        n = unsafe {
            FormatMessageW(
                flags,
                std::ptr::null(),
                code,
                lang,
                buf.as_mut_ptr(),
                buf.len() as u32,
                std::ptr::null(),
            )
        } as usize;
        if n > 0 {
            break;
        }
    }
    if n == 0 {
        return format!("winapi error #{code}");
    }
    while n > 0 && (buf[n - 1] == u16::from(b'\n') || buf[n - 1] == u16::from(b'\r')) {
        n -= 1;
    }
    String::from_utf16_lossy(&buf[..n])
}

/// Windows' errors for a network path that may answer a moment later. Not-found, access
/// denied, a refused logon and a share name the server doesn't have are answers, so they
/// are not among them.
#[cfg(windows)]
const TRANSIENT: [i32; 21] = [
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
];

/// Whether `err` is a network failure that may pass. Only Windows' file share errors are
/// classified; elsewhere every error is an answer, made once.
pub fn transient(err: &io::Error) -> bool {
    #[cfg(windows)]
    {
        errno(err).is_some_and(|code| TRANSIENT.contains(&code))
    }
    #[cfg(not(windows))]
    {
        let _ = err;
        false
    }
}

/// `err` on one line, without the trailing period Windows' messages end in, so it reads
/// inside the retry line.
pub(crate) fn one_line(err: &io::Error) -> String {
    let t = text(err);
    let joined = t.split_whitespace().collect::<Vec<_>>().join(" ");
    joined
        .strip_suffix('.')
        .map(str::to_string)
        .unwrap_or(joined)
}
