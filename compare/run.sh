#!/bin/bash
# Builds both twin trees, runs the Go and the Rust sides, and diffs them, masking only the
# times of what was made during the run (a junction, the written files).
S="$(cd "$(dirname "$0")" && pwd)"
cd "$S" || exit 1
rm -rf tg tr
python gen.py ops.txt "$(cygpath -w "$S/tg")" "$(cygpath -w "$S/tr")" >/dev/null
(cd goh && GOFLAGS=-p=2 go build -o ../goh.exe .) || exit 1
./goh.exe ops.txt "$(cygpath -w "$S/tg")" > out-go.txt
cd /d/repos/netfs/.claude/worktrees/ATT-88-rust || exit 1
CMP_OPS="$(cygpath -w "$S/ops.txt")" CMP_BASE="$(cygpath -w "$S/tr")" CMP_OUT="$(cygpath -w "$S/out-rust.txt")" \
  cmd //c "start /belownormal /b /wait cargo test -j 2 -- --ignored compare 2>&1" | grep 'panicked\|error\['
cd "$S" || exit 1
mask() { perl -pe 's/((?:junction|new\.txt|newro\.txt)[^;]*?)mod=\d+/$1mod=X/g' "$1"; }
mask out-go.txt > m-go.txt
mask out-rust.txt > m-rust.txt
echo "$(wc -l < ops.txt) calls; $(diff m-go.txt m-rust.txt | grep -c '^<') differ"
