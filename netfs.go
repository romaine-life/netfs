// Package netfs reads files on Windows file shares (\\NelsonNAS\files, and a drive
// mapped to one, such as S:) under netclient's contract for slow, lossy links: hotel
// Wi-Fi with a quarter-second round trip and a third of packets lost, the tunnel home
// still up, where SMB answers a read with "An unexpected network error occurred" and
// the read would work a moment later.
//
//   - No total-duration cap: an operation that keeps working is never failed for time.
//   - A transient network failure (Transient: the SMB and network errnos, never
//     not-found or access denied) is retried with netclient's Backoff: a jittered pause
//     doubling from 1s to 30s, given up after 10 minutes without progress, the give-up
//     a netclient.GaveUpError naming the server and how long it tried.
//   - ReadFile reads in chunks and, after a failure, reopens the file and carries on
//     at the byte it reached, as netclient resumes a body with a Range request: each
//     chunk that arrives restarts the give-up budget, so a file that keeps arriving
//     always finishes, however slow SMB is. It resumes only while the file's size and
//     modification time are those it started with, else it starts again, so a resumed
//     read never joins two versions of a file.
//   - Only operations that are safe to repeat are retried: reading a file, stat,
//     listing a folder, globbing and walking a tree. A copy from the share is a read and
//     a local write, so a retried read carries it on. WriteFile writes once, never
//     again, since a write that failed part-way may have landed.
//   - Each retry writes one line, netclient's: "slow link to <server>: <error>,
//     retrying (n) in <pause>", to stderr or the Log a tool gives it.
//   - Once an operation on a server has given up, later ones on it are tried once,
//     not retried, until one succeeds, so a share that is down costs a run one budget,
//     not one per file.
//
// Local paths go through the same calls: their errors are never network errnos, so
// they are made once, as os would make them.
package netfs

import (
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"forgejo.romaine.life/romaine-life/netclient"
)

// Options tunes an FS; a zero field takes netclient's default.
type Options struct {
	GiveUp     time.Duration // retrying without a success; 10m
	FirstPause time.Duration // the first retry's pause; 1s
	MaxPause   time.Duration // the most a pause doubles to; 30s
	// Log takes each retry's line; nil writes it to stderr.
	Log func(line string)

	now    func() time.Time
	sleep  func(time.Duration)
	jitter func(time.Duration) time.Duration
	host   func(path string) string
	os     osCalls
}

// osCalls are the file system calls an FS makes, which tests replace.
type osCalls struct {
	open      func(string) (file, error)
	stat      func(string) (fs.FileInfo, error)
	lstat     func(string) (fs.FileInfo, error)
	readDir   func(string) ([]fs.DirEntry, error)
	writeFile func(string, []byte, fs.FileMode) error
}

// FS makes file system calls, retrying the safe ones over a slow link.
type FS struct {
	o    Options
	mu   sync.Mutex
	down map[string]bool // servers an operation gave up on, until one succeeds
}

// New is an FS with o's bounds.
func New(o Options) *FS {
	if o.Log == nil {
		o.Log = func(line string) { fmt.Fprintln(os.Stderr, line) }
	}
	if o.now == nil {
		o.now = time.Now
	}
	if o.sleep == nil {
		o.sleep = time.Sleep
	}
	if o.host == nil {
		o.host = Server
	}
	if o.os.open == nil {
		o.os = osCalls{func(name string) (file, error) { return os.Open(name) }, os.Stat, os.Lstat, os.ReadDir, os.WriteFile}
	}
	return &FS{o: o, down: map[string]bool{}}
}

// Do runs op, which must be safe to repeat, on path, retrying it while it fails with a
// transient network error. It returns op's last error, or a netclient.GaveUpError
// wrapping it once the budget is spent.
func (f *FS) Do(path string, op func() error) error {
	b := f.backoff()
	return f.retry(path, &b, op, func(err error) string { return oneLine(err) })
}

func (f *FS) backoff() netclient.Backoff {
	return netclient.Backoff{GiveUp: f.o.GiveUp, FirstPause: f.o.FirstPause, MaxPause: f.o.MaxPause, Now: f.o.now, Jitter: f.o.jitter}
}

// retry runs op until it succeeds, fails with an answer, or b gives up; why is a
// failure's text for the retry line.
func (f *FS) retry(path string, b *netclient.Backoff, op func() error, why func(error) string) error {
	for {
		err := op()
		if err == nil || !Transient(err) {
			if err == nil {
				f.up(path)
			}
			return err
		}
		host := f.o.host(path)
		if f.isDown(host) {
			return err
		}
		pause, attempt, tried, ok := b.Next()
		if !ok {
			f.mu.Lock()
			f.down[host] = true
			f.mu.Unlock()
			return &netclient.GaveUpError{Host: host, Tried: tried, Err: err}
		}
		f.o.Log(netclient.RetryLine(host, why(err), attempt, pause))
		f.o.sleep(pause)
	}
}

func (f *FS) isDown(host string) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.down[host]
}

// up clears a server's give-up once an operation on it succeeds.
func (f *FS) up(path string) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if len(f.down) > 0 {
		delete(f.down, f.o.host(path))
	}
}

// file is what ReadFile reads through: an *os.File, or a test's fake.
type file interface {
	io.ReadSeekCloser
	Stat() (fs.FileInfo, error)
}

// chunkSize is how much ReadFile asks for at a time: each chunk that arrives is
// progress, restarting the give-up budget.
const chunkSize = 256 << 10

// ReadFile is os.ReadFile, retried, carrying on after a failure at the byte it reached
// while the file is unchanged (see the package comment).
func (f *FS) ReadFile(name string) ([]byte, error) {
	r := &resumable{f: f, name: name, b: f.backoff()}
	err := f.retry(name, &r.b, r.read, func(err error) string {
		if len(r.buf) == 0 {
			return oneLine(err)
		}
		return fmt.Sprintf("%s, resuming at byte %d", oneLine(err), len(r.buf))
	})
	if err != nil {
		return nil, err
	}
	return r.buf, nil
}

// resumable is one ReadFile: what it has read so far, and the file it was read from.
type resumable struct {
	f    *FS
	name string
	b    netclient.Backoff
	buf  []byte
	seen fs.FileInfo
}

// read opens the file and reads it to the end, from where an earlier attempt stopped if
// the file is unchanged since, or from the start.
func (r *resumable) read() error {
	fh, err := r.f.o.os.open(r.name)
	if err != nil {
		return err
	}
	defer fh.Close()
	info, err := fh.Stat()
	if err != nil {
		return err
	}
	if r.seen == nil || info.Size() != r.seen.Size() || !info.ModTime().Equal(r.seen.ModTime()) {
		r.seen = info
		r.buf = make([]byte, 0, max(info.Size(), 0))
	}
	if len(r.buf) > 0 {
		if _, err := fh.Seek(int64(len(r.buf)), io.SeekStart); err != nil {
			return err
		}
	}
	chunk := make([]byte, chunkSize)
	for {
		n, err := fh.Read(chunk)
		if n > 0 {
			r.buf = append(r.buf, chunk[:n]...)
			r.b.Progress()
		}
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
	}
}

// Stat is os.Stat, retried.
func (f *FS) Stat(name string) (fs.FileInfo, error) {
	var info fs.FileInfo
	err := f.Do(name, func() (err error) { info, err = f.o.os.stat(name); return err })
	return info, err
}

// Lstat is os.Lstat, retried.
func (f *FS) Lstat(name string) (fs.FileInfo, error) {
	var info fs.FileInfo
	err := f.Do(name, func() (err error) { info, err = f.o.os.lstat(name); return err })
	return info, err
}

// ReadDir is os.ReadDir, retried; a failure part-way lists the folder again.
func (f *FS) ReadDir(name string) ([]fs.DirEntry, error) {
	var entries []fs.DirEntry
	err := f.Do(name, func() (err error) { entries, err = f.o.os.readDir(name); return err })
	return entries, err
}

// WriteFile is os.WriteFile, made once: a write that failed may have reached the
// share in part, so it is never sent again here.
func (f *FS) WriteFile(name string, data []byte, perm fs.FileMode) error {
	return f.o.os.writeFile(name, data, perm)
}

// Glob is filepath.Glob for a pattern whose folder has no wildcards, the folder listed
// with ReadDir. Unlike filepath.Glob, a folder it can't list over a failing link is an
// error rather than no matches; a missing folder is still no matches.
func (f *FS) Glob(pattern string) ([]string, error) {
	dir, file := filepath.Split(pattern)
	if hasMeta(dir) {
		return filepath.Glob(pattern)
	}
	if _, err := filepath.Match(file, ""); err != nil {
		return nil, err
	}
	if !hasMeta(file) {
		if _, err := f.Lstat(pattern); err != nil {
			return nil, networkOnly(err)
		}
		return []string{pattern}, nil
	}
	if dir == "" {
		dir = "."
	}
	entries, err := f.ReadDir(dir)
	if err != nil {
		return nil, networkOnly(err)
	}
	var matches []string
	for _, e := range entries {
		if ok, _ := filepath.Match(file, e.Name()); ok {
			matches = append(matches, filepath.Join(dir, e.Name()))
		}
	}
	return matches, nil
}

// networkOnly keeps filepath.Glob's silence about errors except a network failure's.
func networkOnly(err error) error {
	var gaveUp *netclient.GaveUpError
	if errors.As(err, &gaveUp) || Transient(err) {
		return err
	}
	return nil
}

func hasMeta(path string) bool { return strings.ContainsAny(path, `*?[`) }

// WalkDir is filepath.WalkDir with each folder listed, and the root read, by this FS.
func (f *FS) WalkDir(root string, fn fs.WalkDirFunc) error {
	info, err := f.Lstat(root)
	if err != nil {
		err = fn(root, nil, err)
	} else {
		err = f.walkDir(root, fs.FileInfoToDirEntry(info), fn)
	}
	if err == filepath.SkipDir || err == filepath.SkipAll {
		return nil
	}
	return err
}

func (f *FS) walkDir(path string, d fs.DirEntry, fn fs.WalkDirFunc) error {
	if err := fn(path, d, nil); err != nil || !d.IsDir() {
		if err == filepath.SkipDir && d.IsDir() {
			err = nil
		}
		return err
	}
	entries, err := f.ReadDir(path)
	if err != nil {
		if err = fn(path, d, err); err != nil {
			if err == filepath.SkipDir && d.IsDir() {
				err = nil
			}
			return err
		}
	}
	for _, e := range entries {
		if err := f.walkDir(filepath.Join(path, e.Name()), e, fn); err != nil {
			if err == filepath.SkipDir {
				break
			}
			return err
		}
	}
	return nil
}

// oneLine is err on one line, without the trailing period Windows' messages end in, so
// it reads inside the retry line.
func oneLine(err error) string {
	return strings.TrimSuffix(strings.Join(strings.Fields(err.Error()), " "), ".")
}

// Server names the computer path is on: a UNC path's server, a mapped drive's server,
// or else the path's volume.
func Server(path string) string {
	p := strings.ReplaceAll(path, "/", `\`)
	if len(p) >= 8 && strings.EqualFold(p[:8], `\\?\UNC\`) {
		p = `\\` + p[8:]
	}
	if strings.HasPrefix(p, `\\`) && !strings.HasPrefix(p, `\\?\`) {
		server, _, _ := strings.Cut(p[2:], `\`)
		return server
	}
	vol := filepath.VolumeName(strings.TrimPrefix(p, `\\?\`))
	if len(vol) == 2 && vol[1] == ':' {
		if remote := mappedTo(vol); strings.HasPrefix(remote, `\\`) {
			return Server(remote)
		}
	}
	if vol == "" {
		return path
	}
	return vol
}
