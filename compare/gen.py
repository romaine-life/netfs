# Writes netfs's comparison: ops.txt, and the same scratch tree under each base given.
# No backslash literals in this file: the tools that wrote it unescape them. B is one.
import os, random, subprocess, sys
B = chr(92); TAB = chr(9)
random.seed(88)

def tree(base):
    def w(rel, data=b"hello" + bytes([10])):
        p = os.path.join(base, *rel.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, "wb").write(data)
    os.makedirs(base, exist_ok=True)
    w("a.txt"); w("b.json", b"{}"); w("c.JSON"); w("big.bin", bytes(range(256)) * 3000)
    w("sub/x.json"); w("sub/deep/y.txt"); w("sub/deep/z.json"); w("[weird].txt"); w("space name.txt")
    w("caf" + chr(233) + ".txt"); w("dot.d/.hidden"); w("walk/a/1.txt"); w("walk/skipdir/2.txt")
    w("walk/b/stop.txt"); w("walk/b/later.txt"); w("walk/c/skipall.txt"); w("walk/d/never.txt"); w("empty.txt", b"")
    os.makedirs(os.path.join(base, "emptydir"), exist_ok=True)
    ro = os.path.join(base, "ro.txt"); open(ro, "wb").write(b"ro"); os.chmod(ro, 0o444)
    # A junction (no privilege needed) to sub.
    subprocess.run(["cmd", "/c", "mklink", "/J", os.path.join(base, "junction"), os.path.join(base, "sub")], capture_output=True)
    # Every file and folder the same time on both sides; a.txt and sub/x.json another.
    for root, dirs, fs in os.walk(base, topdown=False):
        for n in fs + dirs:
            p = os.path.join(root, n)
            if os.path.basename(p) != "junction" and not os.path.islink(p) and "junction" not in p:
                os.utime(p, (1_750_000_000, 1_750_000_000))
    os.utime(base, (1_750_000_000, 1_750_000_000))
    for n in ("a.txt", "sub/x.json"):
        os.utime(os.path.join(base, *n.split("/")), (1_700_000_000, 1_700_000_000))

ops = []
def op(*a): ops.append(TAB.join(a))

# Pure path functions, on generated paths.
atoms = ["a", "b", ".", "..", "", "C:", "c:", B + B + "srv" + B + "share", B + B + "?" + B + "c:", B + B + "." + B + "UNC" + B + "h" + B + "s",
         B + "??" + B + "c:", "//srv/sh", "x:y", "??", "é", "dir.d", "*", "a*b", "[ab]", "?", "...", " "]
seps = [B, "/", B + B, "//", ""]
def path():
    n = random.randint(0, 5)
    s = ""
    for i in range(n):
        s += random.choice(atoms) + (random.choice(seps) if i < n - 1 or random.random() < .3 else "")
    return s
for _ in range(1500):
    p = path()
    op("clean", p); op("vol", p); op("split", p); op("server", p)
    op("join", "|".join(path() for _ in range(random.randint(0, 4))))
pats = ["*", "*.json", "a?c", "[a-c]*", "[^a]*", "[]", "[", "[a-", "[-a]", "a[", "*x*y*", "a" + B + "*", "a/*", "**", "?", "[!a]", "[a-z0-9]?.txt", "*[", "[" + B + "]]", "x]"]
names = ["", "abc", "a.json", "a" + B + "b", "a/b", "xay", "é", "]", "-", "abc.txt", "z9.txt", "*", "[", "aXcY", "a" + B]
for _ in range(1200):
    p = random.choice(pats) if random.random() < .6 else "".join(random.choice(["*", "?", "[a-c]", "a", "b", "c", ".", B, "[^b]", "[", "]", "-", "x"]) for _ in range(random.randint(0, 6)))
    op("match", p, random.choice(names) if random.random() < .5 else "".join(random.choice("abcx." + B + "/") for _ in range(random.randint(0, 5))))

# File calls on the tree.
def P(rel): return "<B>" + B + rel.replace("/", B)
files = ["a.txt", "b.json", "big.bin", "empty.txt", "sub", "sub/x.json", "missing.txt", "missing/x.txt", "a.txt/x", "emptydir", "junction",
         "junction/x.json", "ro.txt", "[weird].txt", "space name.txt", "caf" + chr(233) + ".txt", "dot.d/.hidden", "sub/", "sub//deep/./y.txt", "sub/../a.txt", ""]
for f in files:
    for o in ("read", "stat", "lstat", "readdir"):
        op(o, P(f))
for o in ("read", "stat", "lstat", "readdir"):
    op(o, "<B>" + B + "a" + chr(0) + "b")
    op(o, B + B + "?" + B + "<B>" + B + "a.txt")
    op(o, "Q:" + B + "nothing-mapped-here.txt")
op("write", P("new.txt")); op("read", P("new.txt")); op("write", P("new.txt")); op("write", P("ro.txt")); op("write", P("newro.txt"), "ro")
op("write", P("newro.txt")); op("write", P("missing/x.txt")); op("write", P("sub")); op("write", "<B>" + B + "n" + chr(0) + ".txt")
for g in ["*.txt", "*.json", "*.JSON", "sub/*.json", "sub/*/*.json", "*/*.json", "*/deep/*", "missing/*.txt", "a.txt", "missing.txt", "[", "[weird].txt",
          "[[]weird].txt", "*", "?.txt", "sub/deep/[xy].*", "j*/*", "emptydir/*", "a.txt/*", "*" + B, "sub" + B]:
    op("glob", P(g))
op("glob", "*.nothing-here")
for r in ["walk", "sub", "missing", "a.txt", "junction", "emptydir", ""]:
    op("walk", P(r)); op("walk", P(r), "fail")

# A server that never answers (TEST-NET-1): a real network failure, retried then given up.
op("read", B + B + "192.0.2.1" + B + "share" + B + "x.txt")
op("readdir", B + B + "192.0.2.1" + B + "share")
open(sys.argv[1], "w", encoding="utf-8", newline="").write(chr(10).join(ops) + chr(10))
for b in sys.argv[2:]:
    tree(b)
print(len(ops))
