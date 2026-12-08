// Go's tests carried over, over a fake share: time moves only when it sleeps, each call takes the
// next of a script of errors (none once the script runs out), and every retry line is kept.
// Windows only where they script Windows' network errors.
#include <ammon_test.h>

#include <string.h>

#include "../src/internal.h"
#include "netclient.h"
#include "platform/core.h"
#include "platform/file.h"

#define STATE_FILE "\\\\NelsonNAS\\files\\shell-config-profile-home\\machine\\state.json"

// The fake share and its tests script Windows' network errors; off Windows nothing is transient.
#ifdef _WIN32

enum : int32_t {
    UNEXP_NET_ERR = 59,
    NETNAME_DELETED = 64,
    SEM_TIMEOUT = 121,
};

struct fake_file;

// What a test's opener makes of each open; nullptr takes the share's own file.
typedef struct fake_file *opener_fn(void *ctx);

struct state {
    uint64_t elapsed;
    uint64_t slept[256];
    size_t slept_len;
    uint64_t slept_sum;
    struct netfs_paths lines;
    int32_t errs[128]; // the script: 0 is no error
    size_t errs_len;
    size_t errs_at;
    size_t calls;
    size_t writes;
    opener_fn *open;
    void *open_ctx;
};

static bool next(struct state *st, str name, struct netfs_error *err) {
    st->calls++;
    int32_t code = st->errs_at < st->errs_len ? st->errs[st->errs_at] : 0;
    if (st->errs_at < st->errs_len) {
        st->errs_at++;
    }
    if (code != 0) {
        netfs_path_error(err, STR("read"), name, code);
        return false;
    }
    return true;
}

static void script(struct state *st, const int32_t *errs, size_t count) {
    memcpy(st->errs, errs, count * sizeof errs[0]);
    st->errs_len = count;
    st->errs_at = 0;
}

static struct netfs_info file_info(const char *name, uint64_t len, int64_t modified, bool is_dir) {
    struct netfs_info i = {.len = len, .modified_ns = modified * 1'000'000'000, .has_modified = true, .is_dir = is_dir};
    buf_init(&i.name, alloc_heap());
    buf_put(&i.name, str_from(name));
    return i;
}

static struct netfs_info info_for(str name) {
    return str_ends_with(name, STR(".json")) ? file_info("state.json", 2, 0, false) : file_info("machine", 0, 0, true);
}

// Serves data in reads of at most step bytes (all of it when 0); fail is asked before each read,
// given the offset and where the attempt began, and its error ends the read there.
typedef bool fail_fn(void *ctx, uint64_t at, uint64_t started, struct netfs_error *err);

struct fake_file {
    str data;
    struct netfs_info info;
    uint64_t pos;
    size_t step;
    uint64_t started;
    fail_fn *fail;
    void *fail_ctx;
    uint64_t *seeks; // where each seek went, when kept
    size_t *seeks_len;
};

static struct fake_file *fake_file_new(str data, struct netfs_info info, size_t step, fail_fn *fail, void *ctx) {
    struct fake_file *f = ALLOC_ZEROED(alloc_heap(), struct fake_file, 1);
    f->data = data;
    f->info = info;
    f->step = step;
    f->fail = fail;
    f->fail_ctx = ctx;
    return f;
}

static bool share_fail(void *ctx, uint64_t at, uint64_t started, struct netfs_error *err) {
    (void)at;
    (void)started;
    return next(ctx, STR(STATE_FILE), err);
}

STATUS static enum status fake_open(void *ctx, str name, void **file, struct netfs_error *err) {
    (void)name;
    (void)err;
    struct state *st = ctx;
    if (st->open != nullptr) {
        *file = st->open(st->open_ctx);
        return status_ok;
    }
    // Each attempt's first read takes the script's next error.
    *file = fake_file_new(STR("{}"), file_info("state.json", 2, 0, false), 0, share_fail, st);
    return status_ok;
}

STATUS static enum status fake_read(void *file, char *buf, size_t cap, size_t *got, struct netfs_error *err) {
    struct fake_file *f = file;
    if (f->pos >= f->data.len) {
        *got = 0;
        return status_ok;
    }
    if (!f->fail(f->fail_ctx, f->pos, f->started, err)) {
        return status_failed;
    }
    size_t want = cap;
    if (f->step > 0 && f->step < want) {
        want = f->step;
    }
    size_t rest = f->data.len - f->pos;
    size_t n = want < rest ? want : rest;
    memcpy(buf, &f->data.ptr[f->pos], n);
    f->pos += n;
    *got = n;
    return status_ok;
}

STATUS static enum status fake_seek(void *file, uint64_t pos, struct netfs_error *err) {
    (void)err;
    struct fake_file *f = file;
    if (f->seeks != nullptr) {
        f->seeks[*f->seeks_len] = pos;
        (*f->seeks_len)++;
    }
    f->started = pos;
    f->pos = pos;
    return status_ok;
}

STATUS static enum status fake_file_stat(void *file, struct netfs_info *out, struct netfs_error *err) {
    (void)err;
    struct fake_file *f = file;
    netfs_info_copy(out, &f->info);
    return status_ok;
}

static void fake_close(void *file) {
    struct fake_file *f = file;
    netfs_info_drop(&f->info);
    ALLOC_DROP(alloc_heap(), f, 1);
}

STATUS static enum status fake_stat(void *ctx, str name, struct netfs_info *out, struct netfs_error *err) {
    if (!next(ctx, name, err)) {
        return status_failed;
    }
    *out = info_for(name);
    return status_ok;
}

STATUS static enum status fake_read_dir(void *ctx, str name, struct netfs_entries *out, struct netfs_error *err) {
    *out = (struct netfs_entries){};
    if (!next(ctx, name, err)) {
        return status_failed;
    }
    struct netfs_info info = file_info("state.json", 2, 0, false);
    struct buf path;
    buf_init(&path, alloc_heap());
    str parts[2] = {name, STR("state.json")};
    netfs_join(parts, 2, &path);
    netfs_entries_push(out, netfs_entry_from_info(&info, buf_str(&path)));
    buf_drop(&path);
    return status_ok;
}

STATUS static enum status fake_write_file(void *ctx, str name, str data, uint32_t perm, struct netfs_error *err) {
    (void)data;
    (void)perm;
    struct state *st = ctx;
    st->writes++;
    return next(st, name, err) ? status_ok : status_failed;
}

static const struct netfs_os fake_os = {
    .open = fake_open,
    .read = fake_read,
    .seek = fake_seek,
    .file_stat = fake_file_stat,
    .close = fake_close,
    .stat = fake_stat,
    .lstat = fake_stat,
    .read_dir = fake_read_dir,
    .write_file = fake_write_file,
};

static uint64_t fake_now(void *ctx) {
    const struct state *st = ctx;
    return 1'000'000 + st->elapsed;
}

static void fake_sleep(void *ctx, uint64_t ms) {
    struct state *st = ctx;
    if (st->slept_len < sizeof st->slept / sizeof st->slept[0]) {
        st->slept[st->slept_len] = ms;
    }
    st->slept_len++;
    st->slept_sum += ms;
    st->elapsed += ms;
}

static uint64_t fake_jitter(void *ctx, uint64_t pause_ms) {
    (void)ctx;
    return pause_ms;
}

static void fake_host(void *ctx, str path, struct buf *out) {
    (void)ctx;
    (void)path;
    buf_put(out, STR("NelsonNAS"));
}

static void keep_line(void *ctx, str line) {
    struct state *st = ctx;
    netfs_paths_push(&st->lines, line);
}

static struct netfs_fs *new_share(struct state *st, struct netfs_options o) {
    o.log = keep_line;
    o.log_ctx = st;
    struct netfs_hooks h = {
        .now = fake_now,
        .sleep = fake_sleep,
        .jitter = fake_jitter,
        .host = fake_host,
        .os = &fake_os,
        .os_ctx = st,
        .ctx = st,
    };
    return netfs_new_with(&o, &h);
}

static void state_drop(struct state *st) {
    netfs_paths_drop(&st->lines);
}

static str line(const struct state *st, size_t i) {
    return buf_str(&st->lines.items[i]);
}

// ---- A read that fails part-way carries on at the byte it reached, the budget restarting with
// each chunk, so a file that keeps arriving finishes however many failures it takes.

struct resume {
    size_t opens;
    uint64_t seeks[16];
    size_t seeks_len;
};

static bool drops_after_a_chunk(void *ctx, uint64_t at, uint64_t started, struct netfs_error *err) {
    (void)ctx;
    // Each attempt delivers one chunk, then the link drops: far more failures than the budget
    // allows without progress.
    if (at > 0 && at % 3 == 0 && at != started) {
        netfs_path_error(err, STR("read"), STR("S:\\shows.db"), UNEXP_NET_ERR);
        return false;
    }
    return true;
}

static struct fake_file *resume_open(void *ctx) {
    struct resume *r = ctx;
    r->opens++;
    struct fake_file *f =
        fake_file_new(STR("0123456789"), file_info("shows.db", 10, 5, false), 3, drops_after_a_chunk, nullptr);
    f->seeks = r->seeks;
    f->seeks_len = &r->seeks_len;
    return f;
}

TEST(read_resumes_at_the_byte_it_reached) {
    // A budget that three failures in a row would spend (1s, then 0.5s, then give up): only
    // progress restarting it lets the read finish.
    struct state st = {};
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){.give_up_ms = 1500});
    struct resume r = {};
    st.open = resume_open;
    st.open_ctx = &r;
    struct buf b;
    buf_init(&b, alloc_heap());
    struct netfs_error err;
    CHECK(netfs_read_file(fs, STR("S:\\shows.db"), &b, &err) == status_ok);
    EXPECT_STR_EQ(buf_str(&b), STR("0123456789"));
    EXPECT_EQ(r.opens, 4);
    CHECK_EQ(r.seeks_len, 3);
    EXPECT(r.seeks[0] == 3 && r.seeks[1] == 6 && r.seeks[2] == 9);
    CHECK_EQ(st.lines.len, 3);
    str first = line(&st, 0);
    str before = str_slice(first, 0, str_find(first, STR(", retrying")));
    EXPECT(str_ends_with(before, STR("resuming at byte 3")));
    buf_drop(&b);
    netfs_free(fs);
    state_drop(&st);
}

// ---- A file that changed between attempts is read again from the start, never joined.

static bool fails_from_4(void *ctx, uint64_t at, uint64_t started, struct netfs_error *err) {
    (void)ctx;
    (void)started;
    if (at >= 4) {
        netfs_path_error(err, STR("read"), STR("S:\\shows.db"), NETNAME_DELETED);
        return false;
    }
    return true;
}

static bool never_fails(void *ctx, uint64_t at, uint64_t started, struct netfs_error *err) {
    (void)ctx;
    (void)at;
    (void)started;
    (void)err;
    return true;
}

static struct fake_file *changing_open(void *ctx) {
    size_t *attempt = ctx;
    (*attempt)++;
    if (*attempt == 1) {
        return fake_file_new(STR("old-old-old"), file_info("shows.db", 11, 5, false), 4, fails_from_4, nullptr);
    }
    return fake_file_new(STR("new-new-new!"), file_info("shows.db", 12, 6, false), 0, never_fails, nullptr);
}

TEST(read_starts_again_when_the_file_changed) {
    struct state st = {};
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
    size_t attempt = 0;
    st.open = changing_open;
    st.open_ctx = &attempt;
    struct buf b;
    buf_init(&b, alloc_heap());
    struct netfs_error err;
    CHECK(netfs_read_file(fs, STR("S:\\shows.db"), &b, &err) == status_ok);
    EXPECT_STR_EQ(buf_str(&b), STR("new-new-new!"));
    buf_drop(&b);
    netfs_free(fs);
    state_drop(&st);
}

TEST(a_transient_error_is_retried_and_logged) {
    struct state st = {};
    script(&st, (const int32_t[]){UNEXP_NET_ERR, NETNAME_DELETED}, 2);
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
    struct buf b;
    buf_init(&b, alloc_heap());
    struct netfs_error err;
    CHECK(netfs_read_file(fs, STR(STATE_FILE), &b, &err) == status_ok);
    EXPECT_STR_EQ(buf_str(&b), STR("{}"));
    EXPECT_EQ(st.calls, 3);
    CHECK_EQ(st.lines.len, 2);
    EXPECT_STR_EQ(line(&st, 0), STR("slow link to NelsonNAS: read " STATE_FILE
                                    ": An unexpected network error occurred, retrying (1) in 1s"));
    EXPECT_STR_EQ(line(&st, 1), STR("slow link to NelsonNAS: read " STATE_FILE
                                    ": The specified network name is no longer available, retrying (2) in 2s"));
    buf_drop(&b);
    netfs_free(fs);
    state_drop(&st);
}

TEST(answers_are_not_retried) {
    // Not found, path not found, access denied, a refused logon, a share the server lacks.
    static const int32_t codes[] = {2, 3, 5, 1326, 67};
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        struct state st = {};
        script(&st, &codes[i], 1);
        struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
        struct buf b;
        buf_init(&b, alloc_heap());
        struct netfs_error err;
        EXPECT(netfs_read_file(fs, STR(STATE_FILE), &b, &err) != status_ok);
        EXPECT(err.code == codes[i] && st.calls == 1 && st.lines.len == 0);
        buf_drop(&b);
        netfs_free(fs);
        state_drop(&st);
    }
    struct state st = {};
    script(&st, (const int32_t[]){2}, 1);
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
    struct netfs_info info;
    struct netfs_error err;
    EXPECT(netfs_stat(fs, STR(STATE_FILE), &info, &err) != status_ok);
    EXPECT(netfs_is_not_exist(&err));
    netfs_free(fs);
    state_drop(&st);
}

TEST(gives_up_after_the_budget) {
    struct state st = {};
    for (size_t i = 0; i < 100; i++) {
        st.errs[i] = SEM_TIMEOUT;
    }
    st.errs_len = 100;
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
    struct netfs_entries entries;
    struct netfs_error err;
    CHECK(netfs_read_dir(fs, STR("S:\\machine"), &entries, &err) != status_ok);
    EXPECT(err.gave_up);
    EXPECT_STR_EQ(str_from(err.host), STR("NelsonNAS"));
    EXPECT_EQ(err.tried_ms, netclient_default_give_up_ms);
    EXPECT_EQ(err.code, SEM_TIMEOUT); // the give-up holds the last error
    EXPECT(!netfs_is_not_exist(&err));
    EXPECT_STR_EQ(netfs_error_text(&err), STR("gave up on NelsonNAS after 10m0s of retrying a slow or failing link: "
                                              "read S:\\machine: The semaphore timeout period has expired."));
    for (size_t i = 0; i < st.slept_len && i < sizeof st.slept / sizeof st.slept[0]; i++) {
        EXPECT(st.slept[i] <= 30'000);
    }
    EXPECT_EQ(st.slept_sum, netclient_default_give_up_ms);
    EXPECT_EQ(st.lines.len, st.slept_len);

    // The server is down now: the next read is tried once, and a success clears it.
    size_t calls = st.calls;
    struct buf b;
    buf_init(&b, alloc_heap());
    EXPECT(netfs_read_file(fs, STR(STATE_FILE), &b, &err) != status_ok);
    EXPECT(err.code == SEM_TIMEOUT && st.calls == calls + 1);
    script(&st, (const int32_t[]){0, UNEXP_NET_ERR}, 2);
    CHECK(netfs_read_file(fs, STR(STATE_FILE), &b, &err) == status_ok);
    // A read after the server came back is retried.
    CHECK(netfs_read_file(fs, STR(STATE_FILE), &b, &err) == status_ok);
    buf_drop(&b);
    netfs_free(fs);
    state_drop(&st);
}

TEST(a_write_is_not_retried) {
    struct state st = {};
    script(&st, (const int32_t[]){UNEXP_NET_ERR}, 1);
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
    struct netfs_error err;
    EXPECT(netfs_write_file(fs, STR(STATE_FILE), STR("{}"), 0644, &err) != status_ok);
    EXPECT(err.code == UNEXP_NET_ERR && st.writes == 1 && st.lines.len == 0);
    netfs_free(fs);
    state_drop(&st);
}

struct seen {
    struct netfs_paths names;
};

static enum netfs_walk see(void *ctx, str path, const struct netfs_entry *d, const struct netfs_error *failed,
                           struct netfs_error *err) {
    (void)d;
    struct seen *s = ctx;
    if (failed != nullptr) {
        netfs_error_copy(err, failed);
        return netfs_walk_stop;
    }
    netfs_paths_push(&s->names, platform_path_file_name(path));
    return netfs_walk_on;
}

TEST(walk_dir_and_glob_retry_each_listing) {
    // The root's lstat, then the listing, each failing once.
    struct state st = {};
    script(&st, (const int32_t[]){UNEXP_NET_ERR, 0, UNEXP_NET_ERR}, 3);
    struct netfs_fs *fs = new_share(&st, (struct netfs_options){});
    struct seen s = {};
    struct netfs_error err;
    CHECK(netfs_walk_dir(fs, STR("\\\\NelsonNAS\\files\\machine"), see, &s, &err) == status_ok);
    CHECK_EQ(s.names.len, 2);
    EXPECT_STR_EQ(buf_str(&s.names.items[0]), STR("machine"));
    EXPECT_STR_EQ(buf_str(&s.names.items[1]), STR("state.json"));
    EXPECT_EQ(st.lines.len, 2);
    netfs_paths_drop(&s.names);
    netfs_free(fs);
    state_drop(&st);

    st = (struct state){};
    script(&st, (const int32_t[]){NETNAME_DELETED}, 1);
    fs = new_share(&st, (struct netfs_options){});
    struct netfs_paths m = {};
    CHECK(netfs_glob(fs, STR("\\\\NelsonNAS\\files\\machine\\*.json"), &m, &err) == status_ok);
    CHECK_EQ(m.len, 1);
    EXPECT_STR_EQ(buf_str(&m.items[0]), STR("\\\\NelsonNAS\\files\\machine\\state.json"));
    EXPECT_EQ(st.lines.len, 1);
    netfs_paths_drop(&m);
    netfs_free(fs);
    state_drop(&st);

    st = (struct state){};
    script(&st, (const int32_t[]){3}, 1);
    fs = new_share(&st, (struct netfs_options){});
    CHECK(netfs_glob(fs, STR("\\\\NelsonNAS\\files\\gone\\*.ttf"), &m, &err) == status_ok);
    EXPECT_EQ(m.len, 0);
    netfs_paths_drop(&m);
    netfs_free(fs);
    state_drop(&st);
}

// Each answer is what Go's path/filepath gives on Windows.
TEST(paths_are_cleaned_joined_and_matched_as_go_does) {
    static const char *const cases[][2] = {
        {"a\\..\\c:", ".\\c:"},
        {"C:\\a\\..\\..\\b\\", "C:\\b"},
        {"\\\\server\\share\\..\\x", "\\\\server\\share\\x"},
        {"", "."},
        {"C:", "C:."},
        {"\\\\?\\c:\\", "\\\\?\\c:\\"},
        {"a//b/./c/", "a\\b\\c"},
    };
    struct buf b;
    buf_init(&b, alloc_heap());
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        buf_clear(&b);
        netfs_clean(str_from(cases[i][0]), &b);
        EXPECT_STR_EQ(buf_str(&b), str_from(cases[i][1]));
    }
    buf_clear(&b);
    netfs_join((const str[]){STR("C:"), STR("f")}, 2, &b);
    EXPECT_STR_EQ(buf_str(&b), STR("C:f"));
    buf_clear(&b);
    netfs_join((const str[]){STR("\\"), STR("??"), STR("x")}, 3, &b);
    EXPECT_STR_EQ(buf_str(&b), STR("\\.\\??\\x"));
    buf_drop(&b);
    str dir, file;
    netfs_split(STR("C:\\a\\b.txt"), &dir, &file);
    EXPECT(str_eq(dir, STR("C:\\a\\")) && str_eq(file, STR("b.txt")));
    bool bad;
    EXPECT(netfs_match(STR("*.json"), STR("a.json"), &bad) && !bad);
    EXPECT(netfs_match(STR("[a-c]?x"), STR("bzx"), &bad) && !bad);
    EXPECT(!netfs_match(STR("[^a-c]x"), STR("bx"), &bad) && !bad);
    EXPECT(!netfs_match(STR("["), STR("x"), &bad) && bad);
    EXPECT(netfs_match(STR("a\\b"), STR("a\\b"), &bad) && !bad);
}

#endif

TEST(the_server_a_path_is_on) {
    static const char *const cases[][2] = {
        {"\\\\NelsonNAS\\files\\shell-config-profile-home", "NelsonNAS"},
        {"\\\\?\\UNC\\NelsonNAS\\tools\\tmux\\current.json", "NelsonNAS"},
        {"//NelsonNAS/spt-config/menu.yaml", "NelsonNAS"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct buf b;
        buf_init(&b, alloc_heap());
        netfs_server(str_from(cases[i][0]), &b);
        EXPECT_STR_EQ(buf_str(&b), str_from(cases[i][1]));
        buf_drop(&b);
    }
}

// A temporary folder of the test's own, removed by scratch_drop.
static void scratch(struct buf *dir) {
    buf_init(dir, alloc_heap());
    platform_temp_dir(dir);
    buf_format(dir, "%cnetfs-test-%lld", NETFS_SEPARATOR, (long long)platform_unix_ms());
    struct error err;
    CHECK(platform_dir_create_all(buf_str(dir), &err) == status_ok);
}

static void path_of(str dir, const char *name, struct buf *out) {
    buf_init(out, alloc_heap());
    netfs_join((const str[]){dir, str_from(name)}, 2, out);
}

static enum netfs_walk count(void *ctx, str path, const struct netfs_entry *d, const struct netfs_error *failed,
                             struct netfs_error *err) {
    (void)path;
    (void)d;
    (void)failed;
    (void)err;
    size_t *n = ctx;
    (*n)++;
    return netfs_walk_on;
}

// A real folder, read through the real calls: what Go's os reads.
TEST(local_files_go_through_the_same_calls) {
    struct buf dir, a, b, sub, missing;
    scratch(&dir);
    str d = buf_str(&dir);
    path_of(d, "a.txt", &a);
    path_of(d, "b.txt", &b);
    path_of(d, "sub", &sub);
    path_of(d, "missing.txt", &missing);
    struct netfs_fs *fs = netfs_new(nullptr);
    struct netfs_error err;
    CHECK(netfs_write_file(fs, buf_str(&b), STR("bee"), 0644, &err) == status_ok);
    CHECK(netfs_write_file(fs, buf_str(&a), STR("a"), 0644, &err) == status_ok);
    struct error perr;
    CHECK(platform_dir_create_all(buf_str(&sub), &perr) == status_ok);
    struct buf got;
    buf_init(&got, alloc_heap());
    CHECK(netfs_read_file(fs, buf_str(&b), &got, &err) == status_ok);
    EXPECT_STR_EQ(buf_str(&got), STR("bee"));
    struct netfs_entries entries;
    CHECK(netfs_read_dir(fs, d, &entries, &err) == status_ok);
    CHECK_EQ(entries.len, 3);
    EXPECT_STR_EQ(buf_str(&entries.items[0].name), STR("a.txt"));
    EXPECT_STR_EQ(buf_str(&entries.items[1].name), STR("b.txt"));
    EXPECT_STR_EQ(buf_str(&entries.items[2].name), STR("sub"));
    EXPECT(entries.items[2].is_dir && !entries.items[0].is_dir);
    struct netfs_info info;
    CHECK(netfs_entry_info(&entries.items[1], &info, &err) == status_ok);
    EXPECT_EQ(info.len, 3);
    netfs_info_drop(&info);
    netfs_entries_drop(&entries);
    CHECK(netfs_stat(fs, buf_str(&b), &info, &err) == status_ok);
    EXPECT(str_eq(buf_str(&info.name), STR("b.txt")) && info.len == 3 && !info.is_dir);
    EXPECT(info.has_modified && info.modified_ns <= platform_unix_ms() * 1'000'000 + 1'000'000'000);
    netfs_info_drop(&info);
    EXPECT(netfs_read_file(fs, buf_str(&missing), &got, &err) != status_ok);
    EXPECT(netfs_is_not_exist(&err));
    struct buf want;
    buf_init(&want, alloc_heap());
    buf_format(&want, "open %.*s: ", NETFS_S(buf_str(&missing)));
    EXPECT(str_starts_with(netfs_error_text(&err), buf_str(&want)));
    buf_drop(&want);
    struct buf pattern;
    path_of(d, "*.txt", &pattern);
    struct netfs_paths m = {};
    CHECK(netfs_glob(fs, buf_str(&pattern), &m, &err) == status_ok);
    EXPECT_EQ(m.len, 2);
    netfs_paths_drop(&m);
    buf_drop(&pattern);
    size_t walked = 0;
    CHECK(netfs_walk_dir(fs, d, count, &walked, &err) == status_ok);
    EXPECT_EQ(walked, 4);
    // Writing onto a folder fails as Go's does.
    EXPECT(netfs_write_file(fs, buf_str(&sub), STR("x"), 0644, &err) != status_ok);
    netfs_free(fs);
    (void)platform_file_remove(buf_str(&a), &perr);
    (void)platform_file_remove(buf_str(&b), &perr);
    (void)platform_dir_remove(buf_str(&sub), &perr);
    (void)platform_dir_remove(d, &perr);
    buf_drop(&got);
    buf_drop(&a);
    buf_drop(&b);
    buf_drop(&sub);
    buf_drop(&missing);
    buf_drop(&dir);
}

TEST(a_failure_wrapped_outside_reads_as_gos_os_package) {
    // ERROR_FILE_NOT_FOUND on Windows, ENOENT elsewhere: both 2.
    struct netfs_error err;
    netfs_path_error(&err, STR("open"), STR("outbox.json"), 2);
    EXPECT(netfs_is_not_exist(&err) && !netfs_transient(&err));
#ifdef _WIN32
    EXPECT_STR_EQ(netfs_error_text(&err), STR("open outbox.json: The system cannot find the file specified."));
#else
    EXPECT_STR_EQ(netfs_error_text(&err), STR("open outbox.json: no such file or directory"));
#endif
}

// What the C adds: Go's Match and Glob refusals, and a pattern with wildcards in its folder.
TEST(bad_patterns_fail_as_go_does) {
    struct netfs_fs *fs = netfs_new(nullptr);
    struct netfs_paths m = {};
    struct netfs_error err;
    EXPECT(netfs_glob(fs, STR("a[.txt"), &m, &err) != status_ok);
    EXPECT_STR_EQ(netfs_error_text(&err), STR(NETFS_BAD_PATTERN));
    EXPECT(netfs_glob(fs, STR("[/*.txt"), &m, &err) != status_ok);
    struct buf dir, pattern;
    scratch(&dir);
    struct buf sub;
    path_of(buf_str(&dir), "s1", &sub);
    struct error perr;
    CHECK(platform_dir_create_all(buf_str(&sub), &perr) == status_ok);
    struct buf file;
    path_of(buf_str(&sub), "x.txt", &file);
    CHECK(netfs_write_file(fs, buf_str(&file), STR("x"), 0644, &err) == status_ok);
    path_of(buf_str(&dir), "s?", &pattern);
    buf_put_byte(&pattern, NETFS_SEPARATOR);
    buf_put(&pattern, STR("*.txt"));
    CHECK(netfs_glob(fs, buf_str(&pattern), &m, &err) == status_ok);
    CHECK_EQ(m.len, 1);
    EXPECT_STR_EQ(buf_str(&m.items[0]), buf_str(&file));
    netfs_paths_drop(&m);
    bool bad;
    EXPECT(netfs_match(STR("*"), STR("abc"), &bad) && !bad);
    (void)platform_file_remove(buf_str(&file), &perr);
    (void)platform_dir_remove(buf_str(&sub), &perr);
    (void)platform_dir_remove(buf_str(&dir), &perr);
    buf_drop(&file);
    buf_drop(&sub);
    buf_drop(&pattern);
    buf_drop(&dir);
    netfs_free(fs);
}
