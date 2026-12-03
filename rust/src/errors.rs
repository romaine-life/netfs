//! Errors as Go's os package and netfs word them, and which of them may pass. The error
//! types and Go's wording are goos's (romaine-life/goos), re-exported here so netfs's users
//! keep their names; netfs adds which failures are a network's that may pass.

use netclient::GaveUpError;
use std::io;

pub use goos::{
    PathError, invalid_argument, is_a_directory, is_exist, is_not_exist, is_permission, os_text,
    path_error, text,
};

/// The system error inside `err`, through the errors this crate and goos wrap, as Go's
/// `errors.As(err, &errno)` finds it.
pub(crate) fn errno(err: &io::Error) -> Option<i32> {
    if let Some(code) = goos::errno(err) {
        return Some(code);
    }
    let inner = err.get_ref()?;
    if let Some(p) = inner.downcast_ref::<PathError>() {
        return errno(&p.err);
    }
    if let Some(g) = inner.downcast_ref::<GaveUpError>() {
        let last = std::error::Error::source(g)?.downcast_ref::<io::Error>()?;
        return errno(last);
    }
    None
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
