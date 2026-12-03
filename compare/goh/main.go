// The Go side of netfs's comparison: each line of the ops file is "op<TAB>arg<TAB>arg2",
// <B> in an argument is this side's base folder; each result is one line.
package main

import (
	"bufio"
	"crypto/sha1"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"forgejo.romaine.life/romaine-life/netclient"
	"forgejo.romaine.life/romaine-life/netfs"
)

func main() {
	base := os.Args[2]
	var lines []string
	share := netfs.New(netfs.Options{GiveUp: 1, Log: func(l string) { lines = append(lines, "  LOG "+l) }})
	f, _ := os.Open(os.Args[1])
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	w := bufio.NewWriter(os.Stdout)
	defer w.Flush()
	fix := func(s string) string { return strings.ReplaceAll(s, "<B>", base) }
	unfix := func(s string) string { return strings.ReplaceAll(s, base, "<B>") }
	e := func(err error) string {
		if err == nil {
			return "<nil>"
		}
		var g *netclient.GaveUpError
		ga := ""
		if errors.As(err, &g) {
			ga = " [gaveup " + g.Host + "]"
		}
		return fmt.Sprintf("ERR %s notexist=%v transient=%v%s", unfix(err.Error()), os.IsNotExist(err), netfs.Transient(err), ga)
	}
	info := func(fi fs.FileInfo) string {
		return fmt.Sprintf("%s size=%d dir=%v link=%v mod=%d", fi.Name(), fi.Size(), fi.IsDir(), fi.Mode()&fs.ModeSymlink != 0, fi.ModTime().UnixNano())
	}
	for sc.Scan() {
		parts := strings.Split(sc.Text(), "\t")
		op, a := parts[0], fix(parts[1])
		b := ""
		if len(parts) > 2 {
			b = fix(parts[2])
		}
		var out string
		switch op {
		case "clean":
			out = filepath.Clean(a)
		case "vol":
			out = filepath.VolumeName(a)
		case "split":
			d, n := filepath.Split(a)
			out = d + "|" + n
		case "join":
			out = filepath.Join(strings.Split(a, "|")...)
		case "match":
			ok, err := filepath.Match(a, b)
			out = fmt.Sprint(ok, " ", err)
		case "server":
			out = netfs.Server(a)
		case "read":
			d, err := share.ReadFile(a)
			if err != nil {
				out = e(err)
			} else {
				out = fmt.Sprintf("%d %x", len(d), sha1.Sum(d))
			}
		case "stat", "lstat":
			var fi fs.FileInfo
			var err error
			if op == "stat" {
				fi, err = share.Stat(a)
			} else {
				fi, err = share.Lstat(a)
			}
			if err != nil {
				out = e(err)
			} else {
				out = info(fi)
			}
		case "readdir":
			es, err := share.ReadDir(a)
			if err != nil {
				out = e(err)
			} else {
				var names []string
				for _, d := range es {
					fi, ierr := d.Info()
					s := fmt.Sprintf("%s dir=%v link=%v", d.Name(), d.IsDir(), d.Type()&fs.ModeSymlink != 0)
					if ierr == nil {
						s += " " + info(fi)
					}
					names = append(names, s)
				}
				out = strings.Join(names, "; ")
			}
		case "write":
			var perm os.FileMode = 0o644
			if b == "ro" {
				perm = 0o444
			}
			out = e(share.WriteFile(a, []byte("data\n"), perm))
		case "glob":
			m, err := share.Glob(a)
			for i := range m {
				m[i] = unfix(m[i])
			}
			out = fmt.Sprintf("%q %s", m, e(err))
		case "walk":
			var seen []string
			err := share.WalkDir(a, func(p string, d fs.DirEntry, err error) error {
				s := p
				if d != nil {
					s += fmt.Sprintf(" dir=%v link=%v", d.IsDir(), d.Type()&fs.ModeSymlink != 0)
				}
				if err != nil {
					s += " " + e(err)
				}
				seen = append(seen, s)
				switch {
				case strings.HasSuffix(p, "skipdir"):
					return filepath.SkipDir
				case strings.HasSuffix(p, "skipall.txt"):
					return filepath.SkipAll
				case strings.HasSuffix(p, "stop.txt"):
					return errors.New("stopped at " + filepath.Base(p))
				case err != nil && b == "fail":
					return err
				}
				return nil
			})
			out = strings.Join(seen, " ; ") + " => " + e(err)
		case "sleep":
			time.Sleep(20 * time.Millisecond)
		}
		fmt.Fprintf(w, "%s %q => %s\n", op, parts[1:], unfix(out))
		for _, l := range lines {
			fmt.Fprintln(w, unfix(l))
		}
		lines = nil
	}
	_ = sort.Strings
}
