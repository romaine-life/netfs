// Go's path/filepath as netfs uses it (the Rust took it from the shared gopath crate, which isn't
// ported: ORD-167 leaves the Go-parity crates out): Clean, Join, Split, VolumeName, Match and
// Glob, step for step as Go's, with Windows' rules on Windows and Unix's elsewhere. Paths are
// UTF-8 worked on byte by byte, as Go's are.
#include <string.h>

#include "internal.h"

#ifdef _WIN32
static constexpr bool windows = true;
#else
static constexpr bool windows = false;
#endif

bool netfs_is_sep(char c) {
    return c == '/' || (windows && c == '\\');
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

// Go's pathHasPrefixFold: the prefix, a separator matching either separator and letters matched
// without case, followed by the end or a separator.
static bool has_prefix_fold(str s, str prefix) {
    if (s.len < prefix.len) {
        return false;
    }
    for (size_t i = 0; i < prefix.len; i++) {
        if (netfs_is_sep(prefix.ptr[i])) {
            if (!netfs_is_sep(s.ptr[i])) {
                return false;
            }
        } else if (lower(prefix.ptr[i]) != lower(s.ptr[i])) {
            return false;
        }
    }
    return !(s.len > prefix.len && !netfs_is_sep(s.ptr[prefix.len]));
}

// Go's uncLen: where the second separator after the prefix is, or the whole length.
static size_t unc_len(str p, size_t prefix_len) {
    size_t count = 0;
    for (size_t i = prefix_len; i < p.len; i++) {
        if (netfs_is_sep(p.ptr[i])) {
            count++;
            if (count == 2) {
                return i;
            }
        }
    }
    return p.len;
}

size_t netfs_volume_name_len(str p) {
    if (!windows) {
        return 0;
    }
    if (p.len >= 2 && p.ptr[1] == ':') {
        return 2;
    }
    if (p.len == 0 || !netfs_is_sep(p.ptr[0])) {
        return 0;
    }
    if (has_prefix_fold(p, STR("\\\\.\\UNC"))) {
        return unc_len(p, strlen("\\\\.\\UNC\\"));
    }
    if (has_prefix_fold(p, STR("\\\\.")) || has_prefix_fold(p, STR("\\\\?")) || has_prefix_fold(p, STR("\\??"))) {
        if (p.len == 3) {
            return 3; // exactly \\.
        }
        for (size_t i = 4; i < p.len; i++) {
            if (netfs_is_sep(p.ptr[i])) {
                return i;
            }
        }
        return p.len;
    }
    if (p.len >= 2 && netfs_is_sep(p.ptr[1])) {
        return unc_len(p, 2);
    }
    return 0;
}

// Go's FromSlash, appended to out.
static void from_slash(str s, struct buf *out) {
    for (size_t i = 0; i < s.len; i++) {
        buf_put_byte(out, windows && s.ptr[i] == '/' ? '\\' : s.ptr[i]);
    }
}

// Go's lazybuf: the cleaned path written over the original, copied only once it differs.
struct lazybuf {
    str path;
    char *buf; // path.len + 2 bytes once copied, zeroed past what was copied, as Go's make
    size_t w;
    str original;
    size_t vol_len;
};

static char lb_index(const struct lazybuf *b, size_t i) {
    return b->buf != nullptr ? b->buf[i] : b->path.ptr[i];
}

static void lb_append(struct lazybuf *b, char c) {
    if (b->buf == nullptr) {
        if (b->w < b->path.len && b->path.ptr[b->w] == c) {
            b->w++;
            return;
        }
        b->buf = ALLOC_ZEROED(alloc_heap(), char, b->path.len + 2);
        memcpy(b->buf, b->path.ptr, b->w);
    }
    b->buf[b->w] = c;
    b->w++;
}

static void lb_prepend(struct lazybuf *b, char c0, char c1) {
    memmove(&b->buf[2], b->buf, b->w);
    b->buf[0] = c0;
    b->buf[1] = c1;
    b->w += 2;
}

// Go's postClean on Windows: a relative path never becomes absolute or rooted. It reads the whole
// copied buffer, as Go's ranges over its whole slice.
static void post_clean(struct lazybuf *b) {
    if (!windows || b->vol_len != 0 || b->buf == nullptr) {
        return;
    }
    size_t n = b->path.len;
    for (size_t i = 0; i < n; i++) {
        char c = b->buf[i];
        if (netfs_is_sep(c)) {
            break;
        }
        if (c == ':') {
            lb_prepend(b, '.', NETFS_SEPARATOR);
            return;
        }
    }
    if (n >= 3 && netfs_is_sep(b->buf[0]) && b->buf[1] == '?' && b->buf[2] == '?') {
        lb_prepend(b, NETFS_SEPARATOR, '.');
    }
}

void netfs_clean(str original, struct buf *out) {
    size_t vol_len = netfs_volume_name_len(original);
    str path = str_slice(original, vol_len, original.len - vol_len);
    if (path.len == 0) {
        if (vol_len > 1 && netfs_is_sep(original.ptr[0]) && netfs_is_sep(original.ptr[1])) {
            from_slash(original, out); // a UNC volume name, as it is
            return;
        }
        buf_put(out, original);
        buf_put_byte(out, '.');
        return;
    }
    bool rooted = netfs_is_sep(path.ptr[0]);
    size_t n = path.len;
    struct lazybuf b = {.path = path, .original = original, .vol_len = vol_len};
    size_t r = 0;
    size_t dotdot = 0;
    if (rooted) {
        lb_append(&b, NETFS_SEPARATOR);
        r = 1;
        dotdot = 1;
    }
    while (r < n) {
        const char *p = path.ptr;
        if (netfs_is_sep(p[r]) || (p[r] == '.' && (r + 1 == n || netfs_is_sep(p[r + 1])))) {
            r++; // an empty or . element
        } else if (p[r] == '.' && r + 1 < n && p[r + 1] == '.' && (r + 2 == n || netfs_is_sep(p[r + 2]))) {
            // A .. element: back up to the separator before.
            r += 2;
            if (b.w > dotdot) {
                b.w--;
                while (b.w > dotdot && !netfs_is_sep(lb_index(&b, b.w))) {
                    b.w--;
                }
            } else if (!rooted) {
                if (b.w > 0) {
                    lb_append(&b, NETFS_SEPARATOR);
                }
                lb_append(&b, '.');
                lb_append(&b, '.');
                dotdot = b.w;
            }
        } else {
            if ((rooted && b.w != 1) || (!rooted && b.w != 0)) {
                lb_append(&b, NETFS_SEPARATOR);
            }
            while (r < n && !netfs_is_sep(p[r])) {
                lb_append(&b, p[r]);
                r++;
            }
        }
    }
    if (b.w == 0) {
        lb_append(&b, '.');
    }
    post_clean(&b);
    from_slash(str_slice(original, 0, vol_len), out);
    from_slash(b.buf != nullptr ? (str){b.buf, b.w} : str_slice(path, 0, b.w), out);
    if (b.buf != nullptr) {
        ALLOC_DROP(alloc_heap(), b.buf, b.path.len + 2);
    }
}

void netfs_join(const str *elems, size_t count, struct buf *out) {
    struct buf b;
    buf_init(&b, alloc_heap());
    if (windows) {
        char last = 0;
        for (size_t i = 0; i < count; i++) {
            str e = elems[i];
            // The first element goes in as it is; after a drive letter nothing is added, so C: and
            // f are C:f.
            if (b.len > 0 && netfs_is_sep(last)) {
                // No separator after one, nor more from a second element.
                while (e.len > 0 && netfs_is_sep(e.ptr[0])) {
                    e = str_slice(e, 1, e.len - 1);
                }
                // An element starting with ?? after a lone separator would make a root-local
                // device path; Go writes .\ between them.
                if (b.len == 1 && str_starts_with(e, STR("??")) && (e.len == 2 || netfs_is_sep(e.ptr[2]))) {
                    buf_put(&b, STR(".\\"));
                }
            } else if (b.len > 0 && last != ':') {
                buf_put_byte(&b, '\\');
                last = '\\';
            }
            if (e.len > 0) {
                buf_put(&b, e);
                last = e.ptr[e.len - 1];
            }
        }
    } else {
        size_t first = 0;
        while (first < count && elems[first].len == 0) {
            first++;
        }
        for (size_t i = first; i < count; i++) {
            if (i > first) {
                buf_put_byte(&b, '/');
            }
            buf_put(&b, elems[i]);
        }
    }
    if (b.len > 0) {
        netfs_clean(buf_str(&b), out);
    }
    buf_drop(&b);
}

void netfs_split(str path, str *dir, str *file) {
    size_t vol = netfs_volume_name_len(path);
    size_t i = path.len;
    while (i > vol && !netfs_is_sep(path.ptr[i - 1])) {
        i--;
    }
    *dir = str_slice(path, 0, i);
    *file = str_slice(path, i, path.len - i);
}

bool netfs_has_meta(str path) {
    for (size_t i = 0; i < path.len; i++) {
        char c = path.ptr[i];
        if (c == '*' || c == '?' || c == '[' || (!windows && c == '\\')) {
            return true;
        }
    }
    return false;
}

// ---- Match

// Go's utf8.DecodeRune over a path's bytes: a byte that starts no valid encoding is U+FFFD, one
// byte wide.
static uint32_t decode(str b, size_t *n) {
    uint8_t c = (uint8_t)b.ptr[0];
    size_t want;
    uint32_t r;
    uint32_t min;
    if (c < 0x80) {
        *n = 1;
        return c;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        want = 2;
        r = c & 0x1FU;
        min = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        want = 3;
        r = c & 0x0FU;
        min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        want = 4;
        r = c & 0x07U;
        min = 0x10000;
    } else {
        *n = 1;
        return 0xFFFD;
    }
    if (b.len < want) {
        *n = 1;
        return 0xFFFD;
    }
    for (size_t i = 1; i < want; i++) {
        uint8_t k = (uint8_t)b.ptr[i];
        if ((k & 0xC0U) != 0x80) {
            *n = 1;
            return 0xFFFD;
        }
        r = r << 6U | (k & 0x3FU);
    }
    if (r < min || r > 0x10FFFF || (r >= 0xD800 && r <= 0xDFFF)) {
        *n = 1;
        return 0xFFFD;
    }
    *n = want;
    return r;
}

// Go's scanChunk: the leading stars, the chunk up to the next star outside a range, and the rest.
static bool scan_chunk(str pattern, str *chunk, str *rest) {
    bool star = false;
    while (pattern.len > 0 && pattern.ptr[0] == '*') {
        pattern = str_slice(pattern, 1, pattern.len - 1);
        star = true;
    }
    bool inrange = false;
    for (size_t i = 0; i < pattern.len; i++) {
        switch (pattern.ptr[i]) {
        case '\\':
            // An escape, except on Windows, where \ separates.
            if (!windows && i + 1 < pattern.len) {
                i++;
            }
            break;
        case '[':
            inrange = true;
            break;
        case ']':
            inrange = false;
            break;
        case '*':
            if (!inrange) {
                *chunk = str_slice(pattern, 0, i);
                *rest = str_slice(pattern, i, pattern.len - i);
                return star;
            }
            break;
        default:
            break;
        }
    }
    *chunk = pattern;
    *rest = STR("");
    return star;
}

static str drop(str s, size_t n) {
    return str_slice(s, n, s.len - n);
}

// Go's getEsc: one character of a class, escaped or not, and the rest; false for a bad pattern.
static bool get_esc(str chunk, uint32_t *r, str *rest) {
    if (chunk.len == 0 || chunk.ptr[0] == '-' || chunk.ptr[0] == ']') {
        return false;
    }
    if (chunk.ptr[0] == '\\' && !windows) {
        chunk = drop(chunk, 1);
        if (chunk.len == 0) {
            return false;
        }
    }
    size_t n;
    *r = decode(chunk, &n);
    *rest = drop(chunk, n);
    return !((*r == 0xFFFD && n == 1) || rest->len == 0);
}

// Go's matchChunk: whether the chunk matches the start of s, and the rest of s after it; *bad for
// a malformed pattern.
static bool match_chunk(str chunk, str s, str *rest, bool *bad) {
    // Once the match has failed, the rest of the chunk is still read for its syntax.
    bool failed = false;
    while (chunk.len > 0) {
        failed = failed || s.len == 0;
        char c = chunk.ptr[0];
        if (c == '[') {
            uint32_t r = 0;
            if (!failed) {
                size_t n;
                r = decode(s, &n);
                s = drop(s, n);
            }
            chunk = drop(chunk, 1);
            bool negated = false;
            if (chunk.len > 0 && chunk.ptr[0] == '^') {
                negated = true;
                chunk = drop(chunk, 1);
            }
            bool matched = false;
            size_t nrange = 0;
            for (;;) {
                if (chunk.len > 0 && chunk.ptr[0] == ']' && nrange > 0) {
                    chunk = drop(chunk, 1);
                    break;
                }
                uint32_t lo;
                if (!get_esc(chunk, &lo, &chunk)) {
                    *bad = true;
                    return false;
                }
                uint32_t hi = lo;
                if (chunk.ptr[0] == '-') {
                    if (!get_esc(drop(chunk, 1), &hi, &chunk)) {
                        *bad = true;
                        return false;
                    }
                }
                matched = matched || (lo <= r && r <= hi);
                nrange++;
            }
            failed = failed || matched == negated;
        } else if (c == '?') {
            if (!failed) {
                failed = s.ptr[0] == NETFS_SEPARATOR;
                size_t n;
                (void)decode(s, &n);
                s = drop(s, n);
            }
            chunk = drop(chunk, 1);
        } else {
            if (c == '\\' && !windows) {
                chunk = drop(chunk, 1);
                if (chunk.len == 0) {
                    *bad = true;
                    return false;
                }
                c = chunk.ptr[0];
            }
            if (!failed) {
                failed = c != s.ptr[0];
                s = drop(s, 1);
            }
            chunk = drop(chunk, 1);
        }
    }
    if (failed) {
        return false;
    }
    *rest = s;
    return true;
}

static bool has_separator(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == NETFS_SEPARATOR) {
            return true;
        }
    }
    return false;
}

bool netfs_match(str pattern, str name, bool *bad) {
    *bad = false;
next:
    while (pattern.len > 0) {
        str chunk;
        bool star = scan_chunk(pattern, &chunk, &pattern);
        if (star && chunk.len == 0) {
            // A trailing * matches the rest of the name, unless it has a separator.
            return !has_separator(name);
        }
        // A match at the start of the name.
        str t;
        bool ok = match_chunk(chunk, name, &t, bad);
        if (ok && (t.len == 0 || pattern.len > 0)) {
            name = t;
            continue;
        }
        if (*bad) {
            return false;
        }
        if (star) {
            // A match skipping i+1 bytes, never past a separator.
            for (size_t i = 0; i < name.len && name.ptr[i] != NETFS_SEPARATOR; i++) {
                ok = match_chunk(chunk, drop(name, i + 1), &t, bad);
                if (ok) {
                    // Only the last chunk may match short of the name's end.
                    if (pattern.len == 0 && t.len > 0) {
                        continue;
                    }
                    name = t;
                    goto next;
                }
                if (*bad) {
                    return false;
                }
            }
        }
        return false;
    }
    return name.len == 0;
}

// ---- Glob

void netfs_paths_push(struct netfs_paths *paths, str p) {
    if (paths->len == paths->cap) {
        size_t cap = paths->cap == 0 ? 8 : paths->cap * 2;
        paths->items = paths->items == nullptr ? ALLOC(alloc_heap(), struct buf, cap)
                                               : ALLOC_RESIZE(alloc_heap(), paths->items, paths->cap, cap);
        paths->cap = cap;
    }
    struct buf *b = &paths->items[paths->len];
    paths->len++;
    buf_init(b, alloc_heap());
    buf_put(b, p);
}

void netfs_paths_drop(struct netfs_paths *p) {
    for (size_t i = 0; i < p->len; i++) {
        buf_drop(&p->items[i]);
    }
    if (p->items != nullptr) {
        ALLOC_DROP(alloc_heap(), p->items, p->cap);
    }
    *p = (struct netfs_paths){};
}

// Go's cleanGlobPath (cleanGlobPathWindows there): the folder part of a pattern without its
// trailing separator, onto out, and how much of it is the volume.
static size_t clean_glob_path(str path, struct buf *out) {
    if (path.len == 0) {
        buf_put(out, STR("."));
        return 0;
    }
    if (!windows) {
        buf_put(out, str_eq(path, STR("/")) ? path : str_slice(path, 0, path.len - 1));
        return 0;
    }
    size_t vollen = netfs_volume_name_len(path);
    if (vollen + 1 == path.len && netfs_is_sep(path.ptr[path.len - 1])) {
        buf_put(out, path); // /, \, C:\ and C:/
        return vollen + 1;
    }
    if (vollen == path.len && path.len == 2) {
        buf_put(out, path); // C: is C:.
        buf_put_byte(out, '.');
        return vollen;
    }
    buf_put(out, str_slice(path, 0, path.len - 1));
    return vollen < path.len - 1 ? vollen : path.len - 1;
}

// Go's glob: the names in dir matching pattern, onto out; a folder that can't be read adds none.
STATUS static enum status glob_dir(str dir, str pattern, struct netfs_paths *out) {
    struct netfs_info info;
    struct netfs_error err;
    if (netfs_real_os.stat(nullptr, dir, &info, &err) != status_ok) {
        return status_ok;
    }
    bool is_dir = info.is_dir;
    netfs_info_drop(&info);
    struct netfs_entries entries = {};
    if (!is_dir || netfs_real_os.read_dir(nullptr, dir, &entries, &err) != status_ok) {
        return status_ok;
    }
    enum status s = status_ok;
    for (size_t i = 0; i < entries.len; i++) {
        bool bad;
        str name = buf_str(&entries.items[i].name);
        if (netfs_match(pattern, name, &bad)) {
            struct buf joined;
            buf_init(&joined, alloc_heap());
            str parts[2] = {dir, name};
            netfs_join(parts, 2, &joined);
            netfs_paths_push(out, buf_str(&joined));
            buf_drop(&joined);
        } else if (bad) {
            s = status_failed;
            break;
        }
    }
    netfs_entries_drop(&entries);
    return s;
}

// Go's globWithLimit.
STATUS static enum status glob_depth(str pattern, size_t depth, struct netfs_paths *out) {
    // Go's limit on how many separators a pattern may recurse through (CVE-2022-30632).
    if (depth == 10000) {
        return status_failed;
    }
    bool bad;
    (void)netfs_match(pattern, STR(""), &bad);
    if (bad) {
        return status_failed;
    }
    if (!netfs_has_meta(pattern)) {
        struct netfs_info info;
        struct netfs_error err;
        if (netfs_real_os.lstat(nullptr, pattern, &info, &err) == status_ok) {
            netfs_info_drop(&info);
            netfs_paths_push(out, pattern);
        }
        return status_ok;
    }
    str dir_part, file;
    netfs_split(pattern, &dir_part, &file);
    struct buf dir;
    buf_init(&dir, alloc_heap());
    size_t volume_len = clean_glob_path(dir_part, &dir);
    enum status s = status_ok;
    str d = buf_str(&dir);
    if (!netfs_has_meta(str_slice(d, volume_len, d.len - volume_len))) {
        s = glob_dir(d, file, out);
    } else if (str_eq(d, pattern)) {
        s = status_failed; // a prefix of a pattern can't be the pattern itself
    } else {
        struct netfs_paths dirs = {};
        s = glob_depth(d, depth + 1, &dirs);
        for (size_t i = 0; s == status_ok && i < dirs.len; i++) {
            s = glob_dir(buf_str(&dirs.items[i]), file, out);
        }
        netfs_paths_drop(&dirs);
    }
    buf_drop(&dir);
    return s;
}

enum status netfs_go_glob(str pattern, struct netfs_paths *out) {
    struct netfs_paths found = {};
    enum status s = glob_depth(pattern, 0, &found);
    if (s == status_ok) {
        for (size_t i = 0; i < found.len; i++) {
            netfs_paths_push(out, buf_str(&found.items[i]));
        }
    }
    netfs_paths_drop(&found);
    return s;
}
