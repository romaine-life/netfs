//! Go's `path/filepath`, from the shared gopath crate (romaine-life/gopath, ATT-114), which
//! holds the one copy, proven against Go with Windows' and Unix's rules (netfs's own
//! comparison corpus among its cases). What is netfs's own: a `Path` read as a Go string,
//! and which patterns its retried `Fs::glob` lists itself.

use std::path::Path;

#[cfg(test)]
pub(crate) use gopath::clean;
pub(crate) use gopath::{join, split, volume_name};

/// Go's `filepath.ErrBadPattern`.
pub const BAD_PATTERN: &str = "syntax error in pattern";

/// The text Go's file calls get for a path.
pub(crate) fn text(p: &Path) -> String {
    p.to_string_lossy().into_owned()
}

/// Whether a pattern has a wildcard, on either system: `Fs::glob` lists a folder itself
/// only when its folder part has none.
pub(crate) fn has_meta(path: &str) -> bool {
    path.contains(['*', '?', '['])
}

/// Go's `filepath.Match`, an error for a malformed pattern.
pub(crate) fn matches(pattern: &str, name: &str) -> Result<bool, ()> {
    gopath::match_(pattern, name).map_err(|_| ())
}

/// Go's `filepath.Glob`, its I/O errors ignored as Go ignores them.
pub(crate) fn glob(pattern: &str) -> Result<Vec<String>, ()> {
    gopath::glob(pattern).map_err(|_| ())
}
