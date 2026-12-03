//! The Rust side of the comparison with the Go, run by hand; not committed.
use std::fmt::Write as _;
use std::io;
use std::sync::{Arc, Mutex};
use std::time::{Duration, UNIX_EPOCH};

use crate::*;

fn q(s: &str) -> String {
    let mut o = String::from("\"");
    for c in s.chars() {
        match c {
            '\\' => o.push_str("\\\\"),
            '"' => o.push_str("\\\""),
            '\n' => o.push_str("\\n"),
            '\t' => o.push_str("\\t"),
            '\r' => o.push_str("\\r"),
            '\0' => o.push_str("\\x00"),
            c if (c as u32) < 0x20 => write!(o, "\\x{:02x}", c as u32).unwrap(),
            c => o.push(c),
        }
    }
    o.push('"');
    o
}

fn ql(v: &[String]) -> String {
    format!("[{}]", v.iter().map(|s| q(s)).collect::<Vec<_>>().join(" "))
}

#[test]
#[ignore]
fn compare() {
    let ops = std::fs::read_to_string(std::env::var("CMP_OPS").unwrap()).unwrap();
    let base = std::env::var("CMP_BASE").unwrap();
    let lines = Arc::new(Mutex::new(Vec::<String>::new()));
    let l2 = lines.clone();
    let share = Fs::new(Options {
        give_up: Duration::from_nanos(1),
        log: Some(Arc::new(move |l: &str| l2.lock().unwrap().push(format!("  LOG {l}")))),
        ..Default::default()
    });
    let fix = |s: &str| s.replace("<B>", &base);
    let unfix = |s: &str| s.replace(&base, "<B>");
    let e = |err: &io::Error| {
        let ga = match err.get_ref().and_then(|x| x.downcast_ref::<GaveUpError>()) {
            Some(g) => format!(" [gaveup {}]", g.host),
            None => String::new(),
        };
        format!(
            "ERR {} notexist={} transient={}{ga}",
            unfix(&err.to_string()),
            err.kind() == io::ErrorKind::NotFound,
            transient(err)
        )
    };
    let er = |r: io::Result<()>| match r {
        Ok(()) => "<nil>".to_string(),
        Err(err) => e(&err),
    };
    let info = |fi: &FileInfo| {
        let ns = fi.modified().map_or(0, |m| m.duration_since(UNIX_EPOCH).map_or(0, |d| d.as_nanos()));
        format!("{} size={} dir={} link={} mod={ns}", fi.name(), fi.len(), fi.is_dir(), fi.is_symlink())
    };
    let mut w = String::new();
    for line in ops.lines() {
        let parts: Vec<&str> = line.split('\t').collect();
        let (op, a) = (parts[0], fix(parts[1]));
        let b = parts.get(2).map(|s| fix(s)).unwrap_or_default();
        let out = match op {
            "clean" => gopath::clean(&a),
            "vol" => gopath::volume_name(&a),
            "split" => {
                let (d, n) = gopath::split(&a);
                format!("{d}|{n}")
            }
            "join" => gopath::join(&a.split('|').collect::<Vec<_>>()),
            "match" => match gopath::matches(&a, &b) {
                Ok(ok) => format!("{ok} <nil>"),
                Err(()) => "false syntax error in pattern".into(),
            },
            "server" => server(&a),
            "read" => match share.read_file(&a) {
                Ok(d) => {
                    // SHA-1 isn't a dependency here: the Go side's hash is matched by length and bytes.
                    format!("{} {}", d.len(), sha1_hex(&d))
                }
                Err(err) => e(&err),
            },
            "stat" | "lstat" => {
                let r = if op == "stat" { share.stat(&a) } else { share.lstat(&a) };
                match r {
                    Ok(fi) => info(&fi),
                    Err(err) => e(&err),
                }
            }
            "readdir" => match share.read_dir(&a) {
                Ok(es) => es
                    .iter()
                    .map(|d| {
                        let mut s = format!("{} dir={} link={}", d.name(), d.is_dir(), d.is_symlink());
                        if let Ok(fi) = d.info() {
                            s += &format!(" {}", info(&fi));
                        }
                        s
                    })
                    .collect::<Vec<_>>()
                    .join("; "),
                Err(err) => e(&err),
            },
            "write" => er(share.write_file(&a, b"data\n", if b == "ro" { 0o444 } else { 0o644 })),
            "glob" => match share.glob(&a) {
                Ok(m) => format!("{} <nil>", ql(&m.iter().map(|p| unfix(&p.to_string_lossy())).collect::<Vec<_>>())),
                Err(err) => format!("[] {}", e(&err)),
            },
            "walk" => {
                let mut seen = Vec::new();
                let r = share.walk_dir(&a, |p, d, err| {
                    let ps = p.to_string_lossy().into_owned();
                    let mut s = ps.clone();
                    if let Some(d) = d {
                        s += &format!(" dir={} link={}", d.is_dir(), d.is_symlink());
                    }
                    if let Some(err) = &err {
                        s += &format!(" {}", e(err));
                    }
                    seen.push(s);
                    if ps.ends_with("skipdir") {
                        return Err(Walk::SkipDir);
                    }
                    if ps.ends_with("skipall.txt") {
                        return Err(Walk::SkipAll);
                    }
                    if ps.ends_with("stop.txt") {
                        let base = gopath::split(&ps).1.to_string();
                        return Err(Walk::Err(io::Error::other(format!("stopped at {base}"))));
                    }
                    if let Some(err) = err
                        && b == "fail"
                    {
                        return Err(Walk::Err(err));
                    }
                    Ok(())
                });
                format!("{} => {}", seen.join(" ; "), er(r))
            }
            _ => String::new(),
        };
        let args: Vec<String> = parts[1..].iter().map(|s| q(s)).collect();
        writeln!(w, "{op} [{}] => {}", args.join(" "), unfix(&out)).unwrap();
        for l in lines.lock().unwrap().drain(..) {
            writeln!(w, "{}", unfix(&l)).unwrap();
        }
    }
    std::fs::write(std::env::var("CMP_OUT").unwrap(), w).unwrap();
}

/// SHA-1, written out here for the comparison alone.
fn sha1_hex(data: &[u8]) -> String {
    let mut h: [u32; 5] = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0];
    let mut msg = data.to_vec();
    let bits = (data.len() as u64) * 8;
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bits.to_be_bytes());
    for chunk in msg.chunks(64) {
        let mut w = [0u32; 80];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([chunk[4 * i], chunk[4 * i + 1], chunk[4 * i + 2], chunk[4 * i + 3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let (mut a, mut b, mut c, mut d, mut e) = (h[0], h[1], h[2], h[3], h[4]);
        for (i, wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | (!b & d), 0x5A827999),
                20..=39 => (b ^ c ^ d, 0x6ED9EBA1),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8F1BBCDC),
                _ => (b ^ c ^ d, 0xCA62C1D6),
            };
            let t = a.rotate_left(5).wrapping_add(f).wrapping_add(e).wrapping_add(k).wrapping_add(*wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = t;
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    }
    h.iter().map(|x| format!("{x:08x}")).collect()
}
