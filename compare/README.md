# netfs: the Go and Rust comparison (ATT-88)

The harness that compared the Rust crate with the Go package before
[netfs pull request 2](https://forgejo.romaine.life/romaine-life/netfs/pulls/2).
It lives on this branch only and isn't merged. Paths in it name the machine it ran on (nelsonpc).

- `gen.py <ops file> <tree>...` writes the calls (path functions on generated paths, pattern
  matches, file calls, and two calls to a server that never answers). It also builds the same
  scratch tree, with a junction and a read-only file, under each folder given.
- `goh/` is the Go side, built on the Go package through a `replace` to the checkout. It runs
  each call and prints one line per result, plus any retry lines.
- `compare.rs` is the Rust side. It is an ignored test that goes inside the crate as
  `rust/src/compare.rs` (with `#[cfg(test)] mod compare;` in `lib.rs`), run with `CMP_OPS`,
  `CMP_BASE` and `CMP_OUT` set.
- `run.sh` does all of it and diffs the two outputs. It masks only the times of what was made
  during the run.

Result: 8,843 calls were identical, apart from the lines that name each twin tree's own folder.
