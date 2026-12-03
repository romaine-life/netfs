//! `filepath` side by side with Go's `path/filepath` (ATT-94). Go's `TestCompareFilepath`
//! (filepath_compare_test.go) writes generated paths and Go's answers into
//! `$CMP_DIR/go-filepath.json`; this test runs the same inputs through the crate, prints
//! how many it compared and every difference. With no `CMP_DIR` it returns at once, so
//! `cargo test` passes over it. README.md, Testing, says how to run it.

use serde_json::Value;

use crate::filepath;

#[test]
fn filepath_answers_as_go_does() {
    let Some(dir) = std::env::var("CMP_DIR").ok().filter(|d| !d.is_empty()) else {
        return;
    };
    let text = std::fs::read(format!("{dir}/go-filepath.json")).unwrap();
    let cases: Vec<Value> = serde_json::from_slice(&text).unwrap();
    let mut diffs = 0;
    for c in &cases {
        let op = c["op"].as_str().unwrap();
        let ins: Vec<&str> = c["in"]
            .as_array()
            .map(|a| a.iter().map(|v| v.as_str().unwrap()).collect())
            .unwrap_or_default();
        let p = ins.first().copied().unwrap_or("");
        let got = match op {
            "clean" => filepath::clean(p),
            "split" => {
                let (d, f) = filepath::split(p);
                format!("{d}|{f}")
            }
            "dir" => filepath::dir(p),
            "base" => filepath::base(p),
            "ext" => filepath::ext(p).to_string(),
            "is_abs" => filepath::is_abs(p).to_string(),
            "to_slash" => filepath::to_slash(p),
            "from_slash" => filepath::from_slash(p),
            "volume_name" => filepath::volume_name(p),
            "join" => filepath::join(&ins),
            "match" => match filepath::matches(ins[0], ins[1]) {
                Ok(m) => m.to_string(),
                Err(e) => format!("error: {e}"),
            },
            _ => panic!("unknown op {op}"),
        };
        let want = c["out"].as_str().unwrap();
        if got != want {
            diffs += 1;
            println!("DIFF {op} {ins:?}: go {want:?}, rust {got:?}");
        }
    }
    println!("filepath: {} cases, {diffs} differences", cases.len());
    assert_eq!(diffs, 0);
}
