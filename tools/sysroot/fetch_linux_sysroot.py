#!/usr/bin/env python3
"""Build a pinned Debian glibc sysroot for Linux cross builds (DENG-1124).

Usage: tools/sysroot/fetch_linux_sysroot.py [--arch amd64|arm64] [--manifest FILE] [--out DIR]
                                            [--cache DIR] [--keep-cache]

--arch picks the manifest debian-bookworm-<arch>.json next to this script (default amd64; arm64
is for the linux-sysroot-arm64-* presets, DENG-1263). --manifest names a manifest file instead.
Each manifest's own "arch" must match --arch when both are given.

Downloads each .deb named in the manifest from snapshot.debian.org (the only host used), checks
its sha256, and extracts it with bsdtar into DIR. No root, no Docker. Absolute symlinks in the
extracted tree are rewritten as relative ones, so the sysroot can be moved.
Then: export DE_LINUX_SYSROOT=DIR, and see docs/building.md, "Linux from a sysroot".
"""
import argparse, hashlib, json, os, shutil, subprocess, sys, urllib.request
from urllib.parse import urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
ALLOWED_HOSTS = ("snapshot.debian.org", "deb.debian.org")
ARCHES = ("amd64", "arm64")
DEFAULT_ROOT = "/Volumes/Code/research/dengine/.sysroots"


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(url, dest):
    if urlparse(url).hostname not in ALLOWED_HOSTS:
        sys.exit("refusing to download from " + url)
    tmp = dest + ".part"
    with urllib.request.urlopen(url, timeout=120) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f)
    os.replace(tmp, dest)


def extract(deb, out):
    members = subprocess.run(["bsdtar", "-tf", deb], check=True, capture_output=True,
                             text=True).stdout.split()
    data = next((m for m in members if m.startswith("data.tar")), None)
    if data is None:
        sys.exit(deb + ": no data.tar member")
    p1 = subprocess.Popen(["bsdtar", "-xOf", deb, data], stdout=subprocess.PIPE)
    p2 = subprocess.run(["bsdtar", "-xf", "-", "-C", out], stdin=p1.stdout)
    p1.stdout.close()
    if p1.wait() or p2.returncode:
        sys.exit("extract failed: " + deb)


def relativise_symlinks(root):
    n = 0
    for d, dirs, files in os.walk(root):
        for name in dirs + files:
            p = os.path.join(d, name)
            if not os.path.islink(p):
                continue
            t = os.readlink(p)
            if os.path.isabs(t):
                rel = os.path.relpath(os.path.join(root, t.lstrip("/")), d)
                os.unlink(p)
                os.symlink(rel, p)
                n += 1
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--arch", choices=ARCHES, help="target sysroot architecture (default amd64)")
    ap.add_argument("--manifest", help="manifest file (default: debian-bookworm-<arch>.json)")
    ap.add_argument("--out")
    ap.add_argument("--cache")
    ap.add_argument("--keep-cache", action="store_true")
    a = ap.parse_args()
    manifest = a.manifest or os.path.join(HERE, "debian-bookworm-%s.json" % (a.arch or "amd64"))
    m = json.load(open(manifest))
    if a.arch and m["arch"] != a.arch:
        sys.exit("%s is a %s manifest, but --arch %s was given" % (manifest, m["arch"], a.arch))
    if m["arch"] not in ARCHES:
        sys.exit("%s: unsupported arch %r" % (manifest, m["arch"]))
    name = "debian-%s-%s" % (m["suite"], m["arch"])
    out = os.path.abspath(a.out or os.path.join(DEFAULT_ROOT, name))
    cache = os.path.abspath(a.cache or out + ".debcache")
    os.makedirs(cache, exist_ok=True)
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(out)
    for p in m["packages"]:
        deb = os.path.join(cache, os.path.basename(p["path"]).replace(":", "%3a"))
        if not (os.path.exists(deb) and sha256_of(deb) == p["sha256"]):
            fetch(m["snapshot_base"] + p["path"], deb)
        got = sha256_of(deb)
        if got != p["sha256"]:
            sys.exit("sha256 mismatch for %s: expected %s, got %s" % (p["name"], p["sha256"], got))
        print("ok  %s %s" % (p["name"], p["version"]))
        extract(deb, out)
    n = relativise_symlinks(out)
    print("rewrote %d absolute symlinks as relative" % n)
    if not a.keep_cache:
        shutil.rmtree(cache)
    print("sysroot: " + out)
    print("export DE_LINUX_SYSROOT=" + out)


if __name__ == "__main__":
    main()
