package netfs

import (
	"encoding/json"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strconv"
	"testing"
)

// TestCompareFilepath writes Go's path/filepath answers over generated paths into
// $CMP_DIR/go-filepath.json, for the Rust crate's netfs::filepath to be checked against
// (rust/src/compare.rs). Without CMP_DIR it does nothing. Run on Windows for Windows'
// rules: README.md, Testing.
func TestCompareFilepath(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if dir == "" {
		t.Skip("CMP_DIR not set")
	}
	type c struct {
		Op  string   `json:"op"`
		In  []string `json:"in"`
		Out string   `json:"out"`
	}
	// Pieces a home path is made of, and the ones Windows reads specially: volumes, device
	// and UNC prefixes, dots, both slashes, colons, a pattern's metacharacters.
	pieces := []string{"a", "b", "files", "x.txt", ".ext", "a.b.c", ".", "..", "...", "/", `\`, "//", `\`,
		"C:", "c:", "z:", ":", "C:\\", "C:/", `\NelsonNAS\files`, "//host/share", `\?\`, `\.\`, `\??\`,
		`\.\UNC\h\s`, "UNC", "?", "??", "*", "[a-c]", "[^a]", "[", "]", "-", " ", "é", "日本", "\a", "a/"}
	r := rand.New(rand.NewPCG(52, 94))
	path := func() string {
		s := ""
		for n := r.IntN(6); n > 0; n-- {
			s += pieces[r.IntN(len(pieces))]
		}
		return s
	}
	var cases []c
	add := func(op string, out string, in ...string) { cases = append(cases, c{op, in, out}) }
	b := func(v bool) string { return strconv.FormatBool(v) }
	for i := 0; i < 4000; i++ {
		p := path()
		add("clean", filepath.Clean(p), p)
		d, f := filepath.Split(p)
		add("split", d+"|"+f, p)
		add("dir", filepath.Dir(p), p)
		add("base", filepath.Base(p), p)
		add("ext", filepath.Ext(p), p)
		add("is_abs", b(filepath.IsAbs(p)), p)
		add("to_slash", filepath.ToSlash(p), p)
		add("from_slash", filepath.FromSlash(p), p)
		add("volume_name", filepath.VolumeName(p), p)
		q, s := path(), path()
		add("join", filepath.Join(p, q), p, q)
		add("join", filepath.Join(p, q, s), p, q, s)
		m, err := filepath.Match(q, p)
		out := b(m)
		if err != nil {
			out = "error: " + err.Error()
		}
		add("match", out, q, p)
	}
	b2, err := json.Marshal(cases)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "go-filepath.json"), b2, 0o644); err != nil {
		t.Fatal(err)
	}
	t.Logf("%d cases", len(cases))
}
