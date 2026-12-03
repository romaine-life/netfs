//! Go's `path/filepath`, byte for byte: `Clean`, `Join`, `Split`, `Dir`, `Base`, `Ext`,
//! `IsAbs`, `ToSlash`, `FromSlash`, `VolumeName`, `Match` and `Glob`, with Windows' rules on Windows (either slash a
//! separator, drive letters and UNC volumes, no backslash escapes in a pattern) and
//! Unix's elsewhere. Paths are Go strings here: bytes, UTF-8 when they came from Rust.

use std::path::Path;

#[cfg(windows)]
pub(crate) const SEP: u8 = b'\\';
#[cfg(not(windows))]
pub(crate) const SEP: u8 = b'/';

/// Go's `os.IsPathSeparator`.
pub(crate) fn is_sep(c: u8) -> bool {
    c == b'/' || (cfg!(windows) && c == b'\\')
}

/// The text Go's file calls get for a path.
pub(crate) fn text(p: &Path) -> String {
    p.to_string_lossy().into_owned()
}

#[cfg(windows)]
fn has_prefix_fold(s: &[u8], prefix: &[u8]) -> bool {
    if s.len() < prefix.len() {
        return false;
    }
    for (i, &p) in prefix.iter().enumerate() {
        if is_sep(p) {
            if !is_sep(s[i]) {
                return false;
            }
        } else if !p.eq_ignore_ascii_case(&s[i]) {
            return false;
        }
    }
    !(s.len() > prefix.len() && !is_sep(s[prefix.len()]))
}

#[cfg(windows)]
fn unc_len(path: &[u8], prefix: usize) -> usize {
    let mut count = 0;
    for (i, &c) in path.iter().enumerate().skip(prefix) {
        if is_sep(c) {
            count += 1;
            if count == 2 {
                return i;
            }
        }
    }
    path.len()
}

/// Go's `volumeNameLen`.
pub(crate) fn volume_len(path: &[u8]) -> usize {
    #[cfg(windows)]
    {
        if path.len() >= 2 && path[1] == b':' {
            return 2;
        }
        if path.is_empty() || !is_sep(path[0]) {
            return 0;
        }
        if has_prefix_fold(path, br"\\.\UNC") {
            return unc_len(path, br"\\.\UNC\".len());
        }
        if has_prefix_fold(path, br"\\.")
            || has_prefix_fold(path, br"\\?")
            || has_prefix_fold(path, br"\??")
        {
            if path.len() == 3 {
                return 3;
            }
            let rest = &path[4..];
            return match rest.iter().position(|&c| is_sep(c)) {
                Some(i) => path.len() - (rest.len() - i - 1) - 1,
                None => path.len(),
            };
        }
        if path.len() >= 2 && is_sep(path[1]) {
            return unc_len(path, 2);
        }
        0
    }
    #[cfg(not(windows))]
    {
        let _ = path;
        0
    }
}

/// Go's `filepath.VolumeName`, its slashes turned to the separator.
pub fn volume_name(path: &str) -> String {
    let n = volume_len(path.as_bytes());
    lossless(from_slash(path.as_bytes()[..n].to_vec()))
}

/// Go's `lazybuf`: the cleaned path, kept as a prefix of the input until it differs.
struct LazyBuf<'a> {
    path: &'a [u8],
    buf: Option<Vec<u8>>,
    w: usize,
    vol_and_path: &'a [u8],
    vol_len: usize,
}

impl LazyBuf<'_> {
    fn index(&self, i: usize) -> u8 {
        match &self.buf {
            Some(b) => b[i],
            None => self.path[i],
        }
    }
    fn append(&mut self, c: u8) {
        if self.buf.is_none() {
            if self.w < self.path.len() && self.path[self.w] == c {
                self.w += 1;
                return;
            }
            self.buf = Some(self.path[..self.w].to_vec());
        }
        let b = self.buf.as_mut().unwrap();
        if self.w < b.len() {
            b[self.w] = c;
        } else {
            b.push(c);
        }
        self.w += 1;
    }
    fn prepend(&mut self, bytes: &[u8]) {
        let b = self.buf.as_mut().unwrap();
        b.truncate(self.w);
        let mut v = bytes.to_vec();
        v.extend_from_slice(b);
        *b = v;
        self.w += bytes.len();
    }
    fn string(&self) -> Vec<u8> {
        match &self.buf {
            None => self.vol_and_path[..self.vol_len + self.w].to_vec(),
            Some(b) => {
                let mut v = self.vol_and_path[..self.vol_len].to_vec();
                v.extend_from_slice(&b[..self.w]);
                v
            }
        }
    }
}

/// Go's `FromSlash`.
fn from_slash(mut p: Vec<u8>) -> Vec<u8> {
    if SEP != b'/' {
        for c in &mut p {
            if *c == b'/' {
                *c = SEP;
            }
        }
    }
    p
}

fn lossless(v: Vec<u8>) -> String {
    // Only ASCII bytes are moved or inserted, so UTF-8 in is UTF-8 out.
    String::from_utf8(v).unwrap_or_else(|e| String::from_utf8_lossy(e.as_bytes()).into_owned())
}

/// Go's `filepath.Clean`.
pub fn clean(original: &str) -> String {
    let orig = original.as_bytes();
    let vol_len = volume_len(orig);
    let path = &orig[vol_len..];
    if path.is_empty() {
        if vol_len > 1 && is_sep(orig[0]) && is_sep(orig[1]) {
            return lossless(from_slash(orig.to_vec()));
        }
        return format!("{original}.");
    }
    let rooted = is_sep(path[0]);
    let n = path.len();
    let mut out = LazyBuf {
        path,
        buf: None,
        w: 0,
        vol_and_path: orig,
        vol_len,
    };
    let (mut r, mut dotdot) = (0, 0);
    if rooted {
        out.append(SEP);
        r = 1;
        dotdot = 1;
    }
    while r < n {
        // A separator, or a "." element: skipped.
        if is_sep(path[r]) || (path[r] == b'.' && (r + 1 == n || is_sep(path[r + 1]))) {
            r += 1;
        } else if path[r] == b'.' && path[r + 1] == b'.' && (r + 2 == n || is_sep(path[r + 2])) {
            r += 2;
            if out.w > dotdot {
                out.w -= 1;
                while out.w > dotdot && !is_sep(out.index(out.w)) {
                    out.w -= 1;
                }
            } else if !rooted {
                if out.w > 0 {
                    out.append(SEP);
                }
                out.append(b'.');
                out.append(b'.');
                dotdot = out.w;
            }
        } else {
            if (rooted && out.w != 1) || (!rooted && out.w != 0) {
                out.append(SEP);
            }
            while r < n && !is_sep(path[r]) {
                out.append(path[r]);
                r += 1;
            }
        }
    }
    if out.w == 0 {
        out.append(b'.');
    }
    #[cfg(windows)]
    post_clean(&mut out);
    lossless(from_slash(out.string()))
}

/// Go's Windows `postClean`: a cleaned relative path that would read as a volume, or as a
/// `\??\` path, is kept relative.
#[cfg(windows)]
fn post_clean(out: &mut LazyBuf) {
    if out.vol_len != 0 || out.buf.is_none() {
        return;
    }
    let w = out.w;
    let b = out.buf.as_ref().unwrap()[..w].to_vec();
    for &c in &b {
        if is_sep(c) {
            break;
        }
        if c == b':' {
            out.prepend(&[b'.', SEP]);
            return;
        }
    }
    if b.len() >= 3 && is_sep(b[0]) && b[1] == b'?' && b[2] == b'?' {
        out.prepend(&[SEP, b'.']);
    }
}

/// Go's `filepath.Join`.
pub fn join(elems: &[&str]) -> String {
    #[cfg(windows)]
    {
        let mut b: Vec<u8> = Vec::new();
        let mut last = 0u8;
        for e in elems {
            let mut e = e.as_bytes();
            if b.is_empty() {
                // The first non-empty element, as it is.
            } else if is_sep(last) {
                while !e.is_empty() && is_sep(e[0]) {
                    e = &e[1..];
                }
                if b.len() == 1 && e.starts_with(b"??") && (e.len() == 2 || is_sep(e[2])) {
                    b.extend_from_slice(br".\");
                }
            } else if last == b':' {
                // Relative to a drive's current folder: no separator.
            } else {
                b.push(b'\\');
                last = b'\\';
            }
            if !e.is_empty() {
                b.extend_from_slice(e);
                last = e[e.len() - 1];
            }
        }
        if b.is_empty() {
            return String::new();
        }
        clean(&lossless(b))
    }
    #[cfg(not(windows))]
    {
        let parts: Vec<&str> = elems.iter().copied().filter(|e| !e.is_empty()).collect();
        if parts.is_empty() {
            return String::new();
        }
        clean(&parts.join("/"))
    }
}

/// Go's `filepath.Split`: the folder with its trailing separator, and the name.
pub fn split(path: &str) -> (&str, &str) {
    let b = path.as_bytes();
    let vol = volume_len(b);
    let mut i = b.len();
    while i > vol && !is_sep(b[i - 1]) {
        i -= 1;
    }
    path.split_at(i)
}

/// Go's `filepath.FromSlash`: each `/` the separator.
pub fn from_slash_str(path: &str) -> String {
    lossless(from_slash(path.as_bytes().to_vec()))
}

/// Go's `filepath.ToSlash`: each separator a `/`.
pub fn to_slash(path: &str) -> String {
    if SEP == b'/' {
        return path.to_string();
    }
    path.replace(SEP as char, "/")
}

/// Go's `filepath.IsAbs`.
pub fn is_abs(path: &str) -> bool {
    let b = path.as_bytes();
    if cfg!(windows) {
        let l = volume_len(b);
        if l == 0 {
            return false;
        }
        // A volume starting with two separators is a UNC or device path: absolute.
        if is_sep(b[0]) && is_sep(b[1]) {
            return true;
        }
        b.len() > l && is_sep(b[l])
    } else {
        b.first() == Some(&b'/')
    }
}

/// Go's `filepath.Base`: the last element, trailing separators dropped; `.` for an empty
/// path and the separator for one of separators only.
pub fn base(path: &str) -> String {
    if path.is_empty() {
        return ".".to_string();
    }
    let mut b = path.as_bytes();
    while !b.is_empty() && is_sep(b[b.len() - 1]) {
        b = &b[..b.len() - 1];
    }
    b = &b[volume_len(b)..];
    if let Some(i) = b.iter().rposition(|&c| is_sep(c)) {
        b = &b[i + 1..];
    }
    if b.is_empty() {
        return (SEP as char).to_string();
    }
    lossless(b.to_vec())
}

/// Go's `filepath.Dir`: all but the last element, cleaned; a UNC volume alone for a path
/// directly under one.
pub fn dir(path: &str) -> String {
    let b = path.as_bytes();
    let vol = volume_len(b);
    let mut i = b.len();
    while i > vol && !is_sep(b[i - 1]) {
        i -= 1;
    }
    let d = clean(&path[vol..i]);
    let v = volume_name(path);
    if d == "." && vol > 2 {
        return v;
    }
    v + &d
}

/// Go's `filepath.Ext`: the last element's suffix from its final `.`, or empty.
pub fn ext(path: &str) -> &str {
    let b = path.as_bytes();
    for i in (0..b.len()).rev() {
        if is_sep(b[i]) {
            break;
        }
        if b[i] == b'.' {
            return &path[i..];
        }
    }
    ""
}

/// Go's `filepath.ErrBadPattern`.
pub const BAD_PATTERN: &str = "syntax error in pattern";

/// Go's `utf8.DecodeRuneInString`: the character and its length, U+FFFD and 1 for a
/// broken byte.
fn decode(s: &[u8]) -> (char, usize) {
    for n in 1..=s.len().min(4) {
        if let Ok(t) = std::str::from_utf8(&s[..n]) {
            return (t.chars().next().unwrap(), n);
        }
    }
    ('\u{fffd}', 1)
}

fn scan_chunk(mut pattern: &[u8]) -> (bool, &[u8], &[u8]) {
    let mut star = false;
    while !pattern.is_empty() && pattern[0] == b'*' {
        pattern = &pattern[1..];
        star = true;
    }
    let mut inrange = false;
    let mut i = 0;
    while i < pattern.len() {
        match pattern[i] {
            b'\\' if !cfg!(windows) => {
                if i + 1 < pattern.len() {
                    i += 1;
                }
            }
            b'[' => inrange = true,
            b']' => inrange = false,
            b'*' if !inrange => break,
            _ => {}
        }
        i += 1;
    }
    (star, &pattern[..i], &pattern[i..])
}

fn get_esc(mut chunk: &[u8]) -> Result<(char, &[u8]), ()> {
    if chunk.is_empty() || chunk[0] == b'-' || chunk[0] == b']' {
        return Err(());
    }
    if chunk[0] == b'\\' && !cfg!(windows) {
        chunk = &chunk[1..];
        if chunk.is_empty() {
            return Err(());
        }
    }
    let (r, n) = decode(chunk);
    let bad = r == '\u{fffd}' && n == 1 && std::str::from_utf8(&chunk[..1]).is_err();
    let rest = &chunk[n..];
    if bad || rest.is_empty() {
        return Err(());
    }
    Ok((r, rest))
}

/// Go's `matchChunk`: what of `s` is left once `chunk` matched its start.
fn match_chunk<'a>(mut chunk: &[u8], mut s: &'a [u8]) -> Result<Option<&'a [u8]>, ()> {
    let mut failed = false;
    while !chunk.is_empty() {
        if !failed && s.is_empty() {
            failed = true;
        }
        match chunk[0] {
            b'[' => {
                let mut r = '\0';
                if !failed {
                    let (c, n) = decode(s);
                    r = c;
                    s = &s[n..];
                }
                chunk = &chunk[1..];
                let mut negated = false;
                if !chunk.is_empty() && chunk[0] == b'^' {
                    negated = true;
                    chunk = &chunk[1..];
                }
                let mut matched = false;
                let mut nrange = 0;
                loop {
                    if !chunk.is_empty() && chunk[0] == b']' && nrange > 0 {
                        chunk = &chunk[1..];
                        break;
                    }
                    let (lo, rest) = get_esc(chunk)?;
                    chunk = rest;
                    let mut hi = lo;
                    if chunk[0] == b'-' {
                        let (h, rest) = get_esc(&chunk[1..])?;
                        hi = h;
                        chunk = rest;
                    }
                    if lo <= r && r <= hi {
                        matched = true;
                    }
                    nrange += 1;
                }
                if matched == negated {
                    failed = true;
                }
            }
            b'?' => {
                if !failed {
                    if s[0] == SEP {
                        failed = true;
                    }
                    let (_, n) = decode(s);
                    s = &s[n..];
                }
                chunk = &chunk[1..];
            }
            c => {
                let mut c = c;
                if c == b'\\' && !cfg!(windows) {
                    chunk = &chunk[1..];
                    if chunk.is_empty() {
                        return Err(());
                    }
                    c = chunk[0];
                }
                if !failed {
                    if c != s[0] {
                        failed = true;
                    }
                    s = &s[1..];
                }
                chunk = &chunk[1..];
            }
        }
    }
    Ok(if failed { None } else { Some(s) })
}

/// Go's `filepath.Match`; `Err` is `ErrBadPattern`.
pub(crate) fn matches(pattern: &str, name: &str) -> Result<bool, ()> {
    let mut pattern = pattern.as_bytes();
    let mut name = name.as_bytes();
    'pattern: while !pattern.is_empty() {
        let (star, chunk, rest) = scan_chunk(pattern);
        pattern = rest;
        if star && chunk.is_empty() {
            return Ok(!name.contains(&SEP));
        }
        let res = match_chunk(chunk, name);
        if let Ok(Some(t)) = res
            && (t.is_empty() || !pattern.is_empty())
        {
            name = t;
            continue;
        }
        res?;
        if star {
            let mut i = 0;
            while i < name.len() && name[i] != SEP {
                match match_chunk(chunk, &name[i + 1..]) {
                    Ok(Some(t)) => {
                        if pattern.is_empty() && !t.is_empty() {
                            i += 1;
                            continue;
                        }
                        name = t;
                        continue 'pattern;
                    }
                    Ok(None) => {}
                    Err(()) => return Err(()),
                }
                i += 1;
            }
        }
        return Ok(false);
    }
    Ok(name.is_empty())
}

/// Whether a path holds a wildcard, as netfs reads one: `*`, `?` or `[` on any system.
pub(crate) fn has_meta(path: &str) -> bool {
    path.contains(['*', '?', '['])
}

/// Go's own `hasMeta`, which on Unix counts a backslash too.
fn go_has_meta(path: &str) -> bool {
    has_meta(path) || (!cfg!(windows) && path.contains('\\'))
}

/// Go's `filepath.Glob`, its I/O errors ignored as Go ignores them.
pub(crate) fn glob(pattern: &str) -> Result<Vec<String>, ()> {
    glob_depth(pattern, 0)
}

fn glob_depth(pattern: &str, depth: usize) -> Result<Vec<String>, ()> {
    matches(pattern, "")?;
    if depth == 10000 {
        return Err(());
    }
    if !go_has_meta(pattern) {
        return Ok(
            if std::fs::symlink_metadata(pattern).is_ok() && !pattern.contains('\0') {
                vec![pattern.to_string()]
            } else {
                Vec::new()
            },
        );
    }
    let (dir, file) = split(pattern);
    let (vol_len, dir) = clean_glob_path(dir);
    if !go_has_meta(&dir[vol_len..]) {
        return glob_dir(&dir, file, Vec::new());
    }
    if dir == pattern {
        return Err(());
    }
    let mut out = Vec::new();
    for d in glob_depth(&dir, depth + 1)? {
        out = glob_dir(&d, file, out)?;
    }
    Ok(out)
}

/// Go's `cleanGlobPath` and, on Windows, `cleanGlobPathWindows`: the folder without its
/// trailing separator, and the length of its volume.
fn clean_glob_path(path: &str) -> (usize, String) {
    if cfg!(windows) {
        let b = path.as_bytes();
        let vollen = volume_len(b);
        if path.is_empty() {
            (0, ".".to_string())
        } else if vollen + 1 == b.len() && is_sep(b[b.len() - 1]) {
            (vollen + 1, path.to_string())
        } else if vollen == b.len() && b.len() == 2 {
            (vollen, format!("{path}."))
        } else {
            let vollen = vollen.min(b.len() - 1);
            (vollen, path[..path.len() - 1].to_string())
        }
    } else {
        match path {
            "" => (0, ".".to_string()),
            "/" => (0, path.to_string()),
            _ => (0, path[..path.len() - 1].to_string()),
        }
    }
}

/// Go's `glob`: the names in `dir` matching `pattern`, joined to it; a folder that can't
/// be read has none.
fn glob_dir(dir: &str, pattern: &str, mut out: Vec<String>) -> Result<Vec<String>, ()> {
    if dir.contains('\0') {
        return Ok(out);
    }
    match std::fs::metadata(dir) {
        Ok(m) if m.is_dir() => {}
        _ => return Ok(out),
    }
    let Ok(entries) = std::fs::read_dir(dir) else {
        return Ok(out);
    };
    let mut names: Vec<String> = entries
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .collect();
    names.sort();
    for n in names {
        if matches(pattern, &n)? {
            out.push(join(&[dir, &n]));
        }
    }
    Ok(out)
}
