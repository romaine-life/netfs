package netfs

import (
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"testing/fstest"
	"time"

	"forgejo.romaine.life/romaine-life/netclient"
	"golang.org/x/sys/windows"
)

const stateFile = `\\NelsonNAS\files\shell-config-profile-home\machine\state.json`

// share is an FS over a fake share: time moves only when it sleeps, each call takes
// the next of a script of errors (nil once the script runs out), and every retry line
// is kept.
type share struct {
	*FS
	now    time.Time
	slept  []time.Duration
	lines  []string
	errs   []error
	calls  int
	writes int
}

func newShare(errs ...error) *share {
	s := &share{now: time.Unix(1_000_000, 0), errs: errs}
	next := func(name string) error {
		s.calls++
		if len(s.errs) == 0 {
			return nil
		}
		err := s.errs[0]
		s.errs = s.errs[1:]
		if err == nil {
			return nil
		}
		return &fs.PathError{Op: "read", Path: name, Err: err}
	}
	files := fstest.MapFS{"machine/state.json": {Data: []byte("{}")}}
	fileInfo, _ := fs.Stat(files, "machine/state.json")
	dirInfo, _ := fs.Stat(files, "machine")
	info := func(name string) fs.FileInfo {
		if strings.HasSuffix(name, ".json") {
			return fileInfo
		}
		return dirInfo
	}
	s.FS = New(Options{
		Log:    func(line string) { s.lines = append(s.lines, line) },
		now:    func() time.Time { return s.now },
		sleep:  func(d time.Duration) { s.slept = append(s.slept, d); s.now = s.now.Add(d) },
		jitter: func(d time.Duration) time.Duration { return d },
		host:   func(string) string { return "NelsonNAS" },
		os: osCalls{
			// Each attempt's first read takes the script's next error.
			open: func(name string) (file, error) {
				return &fakeFile{data: []byte("{}"), info: fileInfo, fail: func(int64) error { return next(name) }}, nil
			},
			stat:  func(name string) (fs.FileInfo, error) { return info(name), next(name) },
			lstat: func(name string) (fs.FileInfo, error) { return info(name), next(name) },
			readDir: func(name string) ([]fs.DirEntry, error) {
				if err := next(name); err != nil {
					return nil, err
				}
				return fs.ReadDir(files, "machine")
			},
			writeFile: func(name string, _ []byte, _ fs.FileMode) error { s.writes++; return next(name) },
		},
	})
	return s
}

// fakeFile serves data in reads of at most step bytes (all of it when step is 0); fail
// is asked before each read, given the offset, and its error ends the read there.
type fakeFile struct {
	data    []byte
	info    fs.FileInfo
	pos     int64
	step    int
	started int64 // where the attempt began reading
	fail    func(at int64) error
}

func (f *fakeFile) Read(p []byte) (int, error) {
	if f.pos >= int64(len(f.data)) {
		return 0, io.EOF
	}
	if f.fail != nil {
		if err := f.fail(f.pos); err != nil {
			return 0, err
		}
	}
	if f.step > 0 && len(p) > f.step {
		p = p[:f.step]
	}
	n := copy(p, f.data[f.pos:])
	f.pos += int64(n)
	return n, nil
}
func (f *fakeFile) Seek(off int64, whence int) (int64, error) {
	if whence != io.SeekStart {
		return 0, errors.New("only SeekStart")
	}
	f.pos = off
	return off, nil
}
func (f *fakeFile) Close() error               { return nil }
func (f *fakeFile) Stat() (fs.FileInfo, error) { return f.info, nil }

type info struct {
	size int64
	mod  time.Time
}

func (i info) Name() string       { return "shows.db" }
func (i info) Size() int64        { return i.size }
func (i info) Mode() fs.FileMode  { return 0644 }
func (i info) ModTime() time.Time { return i.mod }
func (i info) IsDir() bool        { return false }
func (i info) Sys() any           { return nil }

// A read that fails part-way carries on at the byte it reached, the budget restarting
// with each chunk, so a file that keeps arriving finishes however many failures it takes.
func TestReadResumesAtTheByteItReached(t *testing.T) {
	data := []byte("0123456789")
	s := newShare()
	// A budget that three failures in a row would spend (1s, then 0.5s, then give up):
	// only progress restarting it lets the read finish.
	s.o.GiveUp = 1500 * time.Millisecond
	opens, seeks := 0, []int64{}
	s.o.os.open = func(string) (file, error) {
		opens++
		f := &fakeFile{data: data, info: info{10, time.Unix(5, 0)}, step: 3}
		f.fail = func(at int64) error {
			// Each attempt delivers one chunk, then the link drops: far more failures
			// than the budget allows without progress.
			if at > 0 && at%3 == 0 && at != f.started {
				return &fs.PathError{Op: "read", Path: "S:\\shows.db", Err: windows.ERROR_UNEXP_NET_ERR}
			}
			return nil
		}
		seekable := &resumeFile{fakeFile: f, seeks: &seeks}
		return seekable, nil
	}
	b, err := s.ReadFile(`S:\shows.db`)
	if err != nil || string(b) != string(data) {
		t.Fatalf("ReadFile = %q, %v; want the whole file", b, err)
	}
	if opens != 4 || fmt.Sprint(seeks) != "[3 6 9]" {
		t.Fatalf("%d opens seeking to %v; want 4 opens resuming at 3, 6 and 9", opens, seeks)
	}
	if len(s.lines) != 3 || !strings.HasSuffix(strings.Split(s.lines[0], ", retrying")[0], "resuming at byte 3") {
		t.Fatalf("lines %q; want three, each naming the byte it resumes at", s.lines)
	}
}

// resumeFile records where each attempt seeks, and lets fail know where it started.
type resumeFile struct {
	*fakeFile
	seeks *[]int64
}

func (r *resumeFile) Seek(off int64, whence int) (int64, error) {
	*r.seeks = append(*r.seeks, off)
	r.fakeFile.started = off
	return r.fakeFile.Seek(off, whence)
}

// A file that changed between attempts is read again from the start, never joined.
func TestReadStartsAgainWhenTheFileChanged(t *testing.T) {
	s := newShare()
	attempt := 0
	s.o.os.open = func(string) (file, error) {
		attempt++
		if attempt == 1 {
			f := &fakeFile{data: []byte("old-old-old"), info: info{11, time.Unix(5, 0)}, step: 4}
			f.fail = func(at int64) error {
				if at >= 4 {
					return windows.ERROR_NETNAME_DELETED
				}
				return nil
			}
			return f, nil
		}
		return &fakeFile{data: []byte("new-new-new!"), info: info{12, time.Unix(6, 0)}}, nil
	}
	b, err := s.ReadFile(`S:\shows.db`)
	if err != nil || string(b) != "new-new-new!" {
		t.Fatalf("ReadFile = %q, %v; want the new version whole", b, err)
	}
}

func TestTransientErrorIsRetriedAndLogged(t *testing.T) {
	s := newShare(windows.ERROR_UNEXP_NET_ERR, windows.ERROR_NETNAME_DELETED)
	b, err := s.ReadFile(stateFile)
	if err != nil || string(b) != "{}" {
		t.Fatalf("ReadFile = %q, %v; want the file after two retries", b, err)
	}
	if s.calls != 3 {
		t.Fatalf("calls = %d, want 3", s.calls)
	}
	want := []string{
		`slow link to NelsonNAS: read ` + stateFile + `: An unexpected network error occurred, retrying (1) in 1s`,
		`slow link to NelsonNAS: read ` + stateFile + `: The specified network name is no longer available, retrying (2) in 2s`,
	}
	if strings.Join(s.lines, "\n") != strings.Join(want, "\n") {
		t.Fatalf("lines:\n%s\nwant:\n%s", strings.Join(s.lines, "\n"), strings.Join(want, "\n"))
	}
}

func TestAnswersAreNotRetried(t *testing.T) {
	for _, errno := range []error{windows.ERROR_FILE_NOT_FOUND, windows.ERROR_PATH_NOT_FOUND, windows.ERROR_ACCESS_DENIED, windows.ERROR_LOGON_FAILURE, windows.ERROR_BAD_NET_NAME} {
		s := newShare(errno)
		_, err := s.ReadFile(stateFile)
		if !errors.Is(err, errno) || s.calls != 1 || len(s.lines) != 0 {
			t.Errorf("%v: err %v after %d calls and %d lines; want it returned at once", errno, err, s.calls, len(s.lines))
		}
	}
	s := newShare(windows.ERROR_FILE_NOT_FOUND)
	if _, err := s.Stat(stateFile); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("Stat's not-found is %v; want os.ErrNotExist", err)
	}
}

func TestGivesUpAfterTheBudget(t *testing.T) {
	errs := make([]error, 100)
	for i := range errs {
		errs[i] = windows.ERROR_SEM_TIMEOUT
	}
	s := newShare(errs...)
	_, err := s.ReadDir(`S:\machine`)
	var gaveUp *netclient.GaveUpError
	if !errors.As(err, &gaveUp) || gaveUp.Host != "NelsonNAS" || gaveUp.Tried != netclient.DefaultGiveUp {
		t.Fatalf("err = %v; want a give-up on NelsonNAS after %s", err, netclient.DefaultGiveUp)
	}
	if !errors.Is(err, windows.ERROR_SEM_TIMEOUT) {
		t.Fatalf("the give-up %v doesn't wrap the last error", err)
	}
	var total time.Duration
	for _, d := range s.slept {
		total += d
		if d > netclient.DefaultMaxPause {
			t.Fatalf("paused %s, more than the most a pause doubles to", d)
		}
	}
	if total != netclient.DefaultGiveUp || len(s.lines) != len(s.slept) {
		t.Fatalf("slept %s in %d pauses with %d lines; want the whole budget, a line each", total, len(s.slept), len(s.lines))
	}

	// The server is down now: the next read is tried once, and a success clears it.
	calls := s.calls
	if _, err := s.ReadFile(stateFile); !errors.Is(err, windows.ERROR_SEM_TIMEOUT) || s.calls != calls+1 {
		t.Fatalf("a read after the give-up returned %v after %d calls; want one try", err, s.calls-calls)
	}
	s.errs = []error{nil, windows.ERROR_UNEXP_NET_ERR}
	if _, err := s.ReadFile(stateFile); err != nil {
		t.Fatal(err)
	}
	if _, err := s.ReadFile(stateFile); err != nil {
		t.Fatalf("a read after the server came back wasn't retried: %v", err)
	}
}

func TestWriteIsNotRetried(t *testing.T) {
	s := newShare(windows.ERROR_UNEXP_NET_ERR)
	err := s.WriteFile(stateFile, []byte("{}"), 0644)
	if !errors.Is(err, windows.ERROR_UNEXP_NET_ERR) || s.writes != 1 || len(s.lines) != 0 {
		t.Fatalf("WriteFile = %v after %d writes and %d lines; want one write and its error", err, s.writes, len(s.lines))
	}
}

func TestWalkDirAndGlobRetryEachListing(t *testing.T) {
	// Lstat of the root, then the listing, each failing once.
	s := newShare(windows.ERROR_UNEXP_NET_ERR, nil, windows.ERROR_UNEXP_NET_ERR)
	var seen []string
	err := s.WalkDir(`\\NelsonNAS\files\machine`, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		seen = append(seen, filepath.Base(p))
		return nil
	})
	if err != nil || strings.Join(seen, ",") != "machine,state.json" || len(s.lines) != 2 {
		t.Fatalf("WalkDir saw %v with %v and %d retries", seen, err, len(s.lines))
	}

	s = newShare(windows.ERROR_NETNAME_DELETED)
	matches, err := s.Glob(`\\NelsonNAS\files\machine\*.json`)
	if err != nil || len(matches) != 1 || matches[0] != `\\NelsonNAS\files\machine\state.json` || len(s.lines) != 1 {
		t.Fatalf("Glob = %v, %v with %d retries", matches, err, len(s.lines))
	}
	s = newShare(windows.ERROR_PATH_NOT_FOUND)
	if matches, err := s.Glob(`\\NelsonNAS\files\gone\*.ttf`); err != nil || matches != nil {
		t.Fatalf("Glob of a missing folder = %v, %v; want no matches", matches, err)
	}
}

func TestServer(t *testing.T) {
	for path, want := range map[string]string{
		`\\NelsonNAS\files\shell-config-profile-home`: "NelsonNAS",
		`\\?\UNC\NelsonNAS\tools\tmux\current.json`:   "NelsonNAS",
		`//NelsonNAS/spt-config/menu.yaml`:            "NelsonNAS",
	} {
		if got := Server(path); got != want {
			t.Errorf("Server(%q) = %q, want %q", path, got, want)
		}
	}
}
