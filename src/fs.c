// A netfs: the retry around each safe call, the resumable read, listing, globbing and walking
// (the Rust's lib.rs).
#include <stdio.h>
#include <string.h>

#include "internal.h"
#include "netclient.h"
#include "platform/tty.h"

struct netfs_fs {
    struct netfs_options o;
    struct netfs_hooks h;
    // Servers an operation gave up on, until one succeeds.
    struct platform_mutex lock;
    struct netfs_paths down;
};

// How much read_file asks for at a time: each chunk that arrives is progress, restarting the
// give-up budget.
static constexpr size_t chunk_size = (size_t)256 << 10U;

// ---- Descriptions

void netfs_info_drop(struct netfs_info *i) {
    buf_drop(&i->name);
    *i = (struct netfs_info){};
}

void netfs_info_copy(struct netfs_info *to, const struct netfs_info *from) {
    *to = *from;
    buf_init(&to->name, alloc_heap());
    buf_put(&to->name, buf_str(&from->name));
}

void netfs_entries_push(struct netfs_entries *e, struct netfs_entry entry) {
    if (e->len == e->cap) {
        size_t cap = e->cap == 0 ? 8 : e->cap * 2;
        e->items = e->items == nullptr ? ALLOC(alloc_heap(), struct netfs_entry, cap)
                                       : ALLOC_RESIZE(alloc_heap(), e->items, e->cap, cap);
        e->cap = cap;
    }
    e->items[e->len] = entry;
    e->len++;
}

void netfs_entries_drop(struct netfs_entries *e) {
    for (size_t i = 0; i < e->len; i++) {
        buf_drop(&e->items[i].name);
        buf_drop(&e->items[i].path);
        if (e->items[i].has_info) {
            netfs_info_drop(&e->items[i].info);
        }
    }
    if (e->items != nullptr) {
        ALLOC_DROP(alloc_heap(), e->items, e->cap);
    }
    *e = (struct netfs_entries){};
}

struct netfs_entry netfs_entry_from_info(struct netfs_info *info, str path) {
    struct netfs_entry e = {.is_dir = info->is_dir, .is_symlink = info->is_symlink, .has_info = true};
    buf_init(&e.name, alloc_heap());
    buf_put(&e.name, buf_str(&info->name));
    buf_init(&e.path, alloc_heap());
    buf_put(&e.path, path);
    e.info = *info;
    *info = (struct netfs_info){};
    return e;
}

static void entry_drop(struct netfs_entry *e) {
    buf_drop(&e->name);
    buf_drop(&e->path);
    if (e->has_info) {
        netfs_info_drop(&e->info);
    }
}

enum status netfs_entry_info(const struct netfs_entry *e, struct netfs_info *out, struct netfs_error *err) {
    if (e->has_info) {
        netfs_info_copy(out, &e->info);
        return status_ok;
    }
    return netfs_real_os.lstat(nullptr, buf_str(&e->path), out, err);
}

// ---- A netfs

struct netfs_fs *netfs_new_with(const struct netfs_options *o, const struct netfs_hooks *h) {
    struct netfs_fs *fs = ALLOC_ZEROED(alloc_heap(), struct netfs_fs, 1);
    if (o != nullptr) {
        fs->o = *o;
    }
    if (h != nullptr) {
        fs->h = *h;
    }
    if (fs->h.os == nullptr) {
        fs->h.os = &netfs_real_os;
    }
    platform_mutex_init(&fs->lock);
    return fs;
}

struct netfs_fs *netfs_new(const struct netfs_options *o) {
    return netfs_new_with(o, nullptr);
}

void netfs_free(struct netfs_fs *fs) {
    if (fs == nullptr) {
        return;
    }
    netfs_paths_drop(&fs->down);
    platform_mutex_finish(&fs->lock);
    ALLOC_DROP(alloc_heap(), fs, 1);
}

static struct netclient_backoff backoff(const struct netfs_fs *fs) {
    return (struct netclient_backoff){
        .give_up_ms = fs->o.give_up_ms,
        .first_pause_ms = fs->o.first_pause_ms,
        .max_pause_ms = fs->o.max_pause_ms,
        .now = fs->h.now,
        .jitter = fs->h.jitter,
        .ctx = fs->h.ctx,
    };
}

static void host_of(const struct netfs_fs *fs, str path, struct buf *out) {
    if (fs->h.host != nullptr) {
        fs->h.host(fs->h.ctx, path, out);
    } else {
        netfs_server(path, out);
    }
}

static bool down_has(struct netfs_fs *fs, str host, size_t *at) {
    for (size_t i = 0; i < fs->down.len; i++) {
        if (str_eq(buf_str(&fs->down.items[i]), host)) {
            *at = i;
            return true;
        }
    }
    return false;
}

// Clears a server's give-up once an operation on it succeeds.
static void up(struct netfs_fs *fs, str path) {
    platform_mutex_lock(&fs->lock);
    bool any = fs->down.len > 0;
    platform_mutex_unlock(&fs->lock);
    if (!any) {
        return;
    }
    struct buf host;
    buf_init(&host, alloc_heap());
    host_of(fs, path, &host);
    platform_mutex_lock(&fs->lock);
    size_t at;
    if (down_has(fs, buf_str(&host), &at)) {
        buf_drop(&fs->down.items[at]);
        fs->down.len--;
        fs->down.items[at] = fs->down.items[fs->down.len];
    }
    platform_mutex_unlock(&fs->lock);
    buf_drop(&host);
}

// One attempt of a retried operation, given its backoff to count progress on.
typedef enum status attempt_fn(void *ctx, struct netclient_backoff *b, struct netfs_error *err);
// A failure's words for the retry line, appended to out.
typedef void why_fn(void *ctx, const struct netfs_error *err, struct buf *out);

// Runs op until it succeeds, fails with an answer, or b gives up.
STATUS static enum status retry(struct netfs_fs *fs, str path, struct netclient_backoff *b, attempt_fn *op, why_fn *why,
                         void *ctx, struct netfs_error *err) {
    for (;;) {
        if (op(ctx, b, err) == status_ok) {
            up(fs, path);
            return status_ok;
        }
        if (!netfs_transient(err)) {
            return status_failed;
        }
        struct buf host;
        buf_init(&host, alloc_heap());
        host_of(fs, path, &host);
        size_t at;
        platform_mutex_lock(&fs->lock);
        bool down = down_has(fs, buf_str(&host), &at);
        platform_mutex_unlock(&fs->lock);
        if (down) {
            buf_drop(&host);
            return status_failed;
        }
        struct netclient_next next = netclient_backoff_next(b);
        if (!next.ok) {
            platform_mutex_lock(&fs->lock);
            netfs_paths_push(&fs->down, buf_str(&host));
            platform_mutex_unlock(&fs->lock);
            struct netclient_error gave;
            netclient_gave_up(&gave, buf_str(&host), next.tried_ms, netfs_error_text(err));
            str words = netclient_error_text(&gave);
            error_set(&err->text, "%.*s", NETFS_S(words));
            err->gave_up = true;
            err->tried_ms = next.tried_ms;
            (void)snprintf(err->host, sizeof err->host, "%.*s", NETFS_S(buf_str(&host)));
            buf_drop(&host);
            return status_failed;
        }
        struct buf reason, line;
        buf_init(&reason, alloc_heap());
        buf_init(&line, alloc_heap());
        why(ctx, err, &reason);
        netclient_retry_line(&line, buf_str(&host), buf_str(&reason), next.attempt, next.pause_ms);
        if (fs->o.log != nullptr) {
            fs->o.log(fs->o.log_ctx, buf_str(&line));
        } else {
            // Through platform, to the stream the command's starter handed it or the process's own
            // stderr (kb c-world-shell-children-and-move).
            buf_put_byte(&line, '\n');
            struct error ignored;
            (void)platform_stderr_write(buf_str(&line), &ignored);
        }
        buf_drop(&reason);
        buf_drop(&line);
        buf_drop(&host);
        if (fs->h.sleep != nullptr) {
            fs->h.sleep(fs->h.ctx, next.pause_ms);
        } else {
            platform_retry_pause_ms(next.pause_ms);
        }
    }
}

static void plain_why(void *ctx, const struct netfs_error *err, struct buf *out) {
    (void)ctx;
    netfs_one_line(err, out);
}

struct user_op {
    netfs_op_fn *op;
    void *ctx;
};

STATUS static enum status run_user(void *ctx, struct netclient_backoff *b, struct netfs_error *err) {
    (void)b;
    struct user_op *u = ctx;
    return u->op(u->ctx, err);
}

enum status netfs_run(struct netfs_fs *fs, str path, netfs_op_fn *op, void *ctx, struct netfs_error *err) {
    struct netclient_backoff b = backoff(fs);
    struct user_op u = {op, ctx};
    return retry(fs, path, &b, run_user, plain_why, &u, err);
}

// ---- Reading

// One read_file: what it has read so far, and the size and time of the file it was read from.
struct resumable {
    struct netfs_fs *fs;
    str name;
    struct buf buf;
    bool seen;
    uint64_t len;
    int64_t modified_ns;
    bool has_modified;
    char *chunk;
};

// Opens the file and reads it to the end, from where an earlier attempt stopped if the file is
// unchanged since, or from the start.
STATUS static enum status read_attempt(void *ctx, struct netclient_backoff *b, struct netfs_error *err) {
    struct resumable *r = ctx;
    const struct netfs_os *os = r->fs->h.os;
    void *file;
    if (os->open(r->fs->h.os_ctx, r->name, &file, err) != status_ok) {
        return status_failed;
    }
    struct netfs_info info;
    if (os->file_stat(file, &info, err) != status_ok) {
        os->close(file);
        return status_failed;
    }
    bool same = r->seen && r->len == info.len && r->has_modified == info.has_modified &&
                (!info.has_modified || r->modified_ns == info.modified_ns);
    if (!same) {
        r->seen = true;
        r->len = info.len;
        r->modified_ns = info.modified_ns;
        r->has_modified = info.has_modified;
        buf_clear(&r->buf);
    }
    netfs_info_drop(&info);
    enum status s = status_ok;
    if (r->buf.len > 0) {
        s = os->seek(file, r->buf.len, err);
    }
    while (s == status_ok) {
        size_t got;
        s = os->read(file, r->chunk, chunk_size, &got, err);
        if (s != status_ok || got == 0) {
            break;
        }
        buf_put(&r->buf, (str){r->chunk, got});
        netclient_backoff_progress(b);
    }
    os->close(file);
    return s;
}

static void read_why(void *ctx, const struct netfs_error *err, struct buf *out) {
    const struct resumable *r = ctx;
    netfs_one_line(err, out);
    if (r->buf.len > 0) {
        buf_format(out, ", resuming at byte %zu", r->buf.len);
    }
}

enum status netfs_read_file(struct netfs_fs *fs, str name, struct buf *out, struct netfs_error *err) {
    struct netclient_backoff b = backoff(fs);
    struct resumable r = {.fs = fs, .name = name};
    buf_init(&r.buf, alloc_heap());
    r.chunk = ALLOC(alloc_heap(), char, chunk_size);
    enum status s = retry(fs, name, &b, read_attempt, read_why, &r, err);
    if (s == status_ok) {
        buf_put(out, buf_str(&r.buf));
    }
    ALLOC_DROP(alloc_heap(), r.chunk, chunk_size);
    buf_drop(&r.buf);
    return s;
}

struct stat_op {
    struct netfs_fs *fs;
    str name;
    bool follow;
    struct netfs_info *out;
};

STATUS static enum status stat_attempt(void *ctx, struct netclient_backoff *b, struct netfs_error *err) {
    (void)b;
    struct stat_op *o = ctx;
    const struct netfs_os *os = o->fs->h.os;
    return (o->follow ? os->stat : os->lstat)(o->fs->h.os_ctx, o->name, o->out, err);
}

enum status netfs_stat(struct netfs_fs *fs, str name, struct netfs_info *out, struct netfs_error *err) {
    struct netclient_backoff b = backoff(fs);
    struct stat_op o = {fs, name, true, out};
    return retry(fs, name, &b, stat_attempt, plain_why, &o, err);
}

enum status netfs_lstat(struct netfs_fs *fs, str name, struct netfs_info *out, struct netfs_error *err) {
    struct netclient_backoff b = backoff(fs);
    struct stat_op o = {fs, name, false, out};
    return retry(fs, name, &b, stat_attempt, plain_why, &o, err);
}

struct dir_op {
    struct netfs_fs *fs;
    str name;
    struct netfs_entries *out;
};

STATUS static enum status dir_attempt(void *ctx, struct netclient_backoff *b, struct netfs_error *err) {
    (void)b;
    struct dir_op *o = ctx;
    return o->fs->h.os->read_dir(o->fs->h.os_ctx, o->name, o->out, err);
}

enum status netfs_read_dir(struct netfs_fs *fs, str name, struct netfs_entries *out, struct netfs_error *err) {
    struct netclient_backoff b = backoff(fs);
    struct dir_op o = {fs, name, out};
    return retry(fs, name, &b, dir_attempt, plain_why, &o, err);
}

enum status netfs_write_file(struct netfs_fs *fs, str name, str data, uint32_t perm, struct netfs_error *err) {
    return fs->h.os->write_file(fs->h.os_ctx, name, data, perm, err);
}

// ---- Globbing and walking

static void bad_pattern(struct netfs_error *err) {
    *err = (struct netfs_error){};
    error_set(&err->text, NETFS_BAD_PATTERN);
}

// Keeps filepath.Glob's silence about errors except a network failure's.
static bool network_failure(const struct netfs_error *err) {
    return err->gave_up || netfs_transient(err);
}

enum status netfs_glob(struct netfs_fs *fs, str pattern, struct netfs_paths *out, struct netfs_error *err) {
    str dir, file;
    netfs_split(pattern, &dir, &file);
    if (netfs_has_meta(dir)) {
        if (netfs_go_glob(pattern, out) != status_ok) {
            bad_pattern(err);
            return status_failed;
        }
        return status_ok;
    }
    bool bad;
    (void)netfs_match(file, STR(""), &bad);
    if (bad) {
        bad_pattern(err);
        return status_failed;
    }
    if (!netfs_has_meta(file)) {
        struct netfs_info info;
        if (netfs_lstat(fs, pattern, &info, err) == status_ok) {
            netfs_info_drop(&info);
            netfs_paths_push(out, pattern);
            return status_ok;
        }
        return network_failure(err) ? status_failed : status_ok;
    }
    if (dir.len == 0) {
        dir = STR(".");
    }
    struct netfs_entries entries;
    if (netfs_read_dir(fs, dir, &entries, err) != status_ok) {
        return network_failure(err) ? status_failed : status_ok;
    }
    for (size_t i = 0; i < entries.len; i++) {
        str name = buf_str(&entries.items[i].name);
        if (netfs_match(file, name, &bad)) {
            struct buf joined;
            buf_init(&joined, alloc_heap());
            str parts[2] = {dir, name};
            netfs_join(parts, 2, &joined);
            netfs_paths_push(out, buf_str(&joined));
            buf_drop(&joined);
        }
    }
    netfs_entries_drop(&entries);
    return status_ok;
}

struct walker {
    struct netfs_fs *fs;
    netfs_walk_fn *f;
    void *ctx;
    struct netfs_error *err;
};

static enum netfs_walk walk(struct walker *w, str path, const struct netfs_entry *d) {
    enum netfs_walk r = w->f(w->ctx, path, d, nullptr, w->err);
    if (r != netfs_walk_on || !d->is_dir) {
        return r == netfs_walk_skip_dir && d->is_dir ? netfs_walk_on : r;
    }
    struct netfs_entries entries = {};
    struct netfs_error failed;
    if (netfs_read_dir(w->fs, path, &entries, &failed) != status_ok) {
        r = w->f(w->ctx, path, d, &failed, w->err);
        if (r != netfs_walk_on) {
            return r == netfs_walk_skip_dir && d->is_dir ? netfs_walk_on : r;
        }
    }
    r = netfs_walk_on;
    for (size_t i = 0; i < entries.len; i++) {
        struct buf child;
        buf_init(&child, alloc_heap());
        str parts[2] = {path, buf_str(&entries.items[i].name)};
        netfs_join(parts, 2, &child);
        enum netfs_walk c = walk(w, buf_str(&child), &entries.items[i]);
        buf_drop(&child);
        if (c == netfs_walk_skip_dir) {
            break;
        }
        if (c != netfs_walk_on) {
            r = c;
            break;
        }
    }
    netfs_entries_drop(&entries);
    return r;
}

enum status netfs_walk_dir(struct netfs_fs *fs, str root, netfs_walk_fn *f, void *ctx, struct netfs_error *err) {
    struct walker w = {fs, f, ctx, err};
    struct netfs_info info;
    struct netfs_error failed;
    enum netfs_walk r;
    if (netfs_lstat(fs, root, &info, &failed) != status_ok) {
        r = f(ctx, root, nullptr, &failed, err);
    } else {
        struct netfs_entry e = netfs_entry_from_info(&info, root);
        r = walk(&w, root, &e);
        entry_drop(&e);
    }
    return r == netfs_walk_stop ? status_failed : status_ok;
}

// ---- Servers

static bool prefix_fold(str s, str prefix) {
    if (s.len < prefix.len) {
        return false;
    }
    for (size_t i = 0; i < prefix.len; i++) {
        char a = s.ptr[i];
        char b = prefix.ptr[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

void netfs_server(str path, struct buf *out) {
    struct buf p;
    buf_init(&p, alloc_heap());
    for (size_t i = 0; i < path.len; i++) {
        buf_put_byte(&p, path.ptr[i] == '/' ? '\\' : path.ptr[i]);
    }
    str s = buf_str(&p);
    if (prefix_fold(s, STR("\\\\?\\UNC\\"))) {
        struct buf unc;
        buf_init(&unc, alloc_heap());
        buf_put(&unc, STR("\\\\"));
        buf_put(&unc, str_slice(s, 8, s.len - 8));
        buf_drop(&p);
        p = unc;
        s = buf_str(&p);
    }
    if (str_starts_with(s, STR("\\\\")) && !str_starts_with(s, STR("\\\\?\\"))) {
        str rest = str_slice(s, 2, s.len - 2);
        size_t at = str_find(rest, STR("\\"));
        buf_put(out, str_slice(rest, 0, at));
        buf_drop(&p);
        return;
    }
    str v = str_starts_with(s, STR("\\\\?\\")) ? str_slice(s, 4, s.len - 4) : s;
    str vol = str_slice(v, 0, netfs_volume_name_len(v));
    if (vol.len == 2 && vol.ptr[1] == ':') {
        struct buf remote;
        buf_init(&remote, alloc_heap());
        netfs_mapped_to(vol, &remote);
        if (str_starts_with(buf_str(&remote), STR("\\\\"))) {
            netfs_server(buf_str(&remote), out);
            buf_drop(&remote);
            buf_drop(&p);
            return;
        }
        buf_drop(&remote);
    }
    if (vol.len == 0) {
        buf_put(out, path);
    } else {
        for (size_t i = 0; i < vol.len; i++) {
            buf_put_byte(out, vol.ptr[i] == '/' ? '\\' : vol.ptr[i]);
        }
    }
    buf_drop(&p);
}
