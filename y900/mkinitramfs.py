#!/usr/bin/env python3
"""Replace modules.tar.gz inside a newc initramfs, preserving everything else.

Usage: mkinitramfs.py --ref loom7/initramfs.cpio.gz --modules modules.tar.gz \
                      --out initramfs.cpio.gz

The reference is the loom7 candidate initramfs (base user space + loom7
modules).  Only the modules.tar.gz member changes; init, busybox, /dev nodes,
permissions and every other entry stay byte-identical.  The output is gzipped
with mtime 0.
"""
import argparse
import gzip
import hashlib
import io
import struct
import sys


def parse_cpio(data):
    entries = []
    i = 0
    while True:
        if data[i:i + 6] != b"070701":
            raise SystemExit(f"cpio bad magic at {i}: {data[i:i+8]!r}")
        hdr = data[i:i + 110]
        f = [int(hdr[6 + 8 * j:6 + 8 * (j + 1)], 16) for j in range(13)]
        filesize, namesize = f[6], f[11]
        namebytes = data[i + 110:i + 110 + namesize]
        name = namebytes.rstrip(b"\0").decode("utf-8", "surrogateescape")
        he = (i + 110 + namesize + 3) & ~3
        de = (he + filesize + 3) & ~3
        entries.append(dict(name=name, hdr=hdr, namebytes=namebytes,
                            data=data[he:he + filesize], start=i, end=de,
                            mode=f[1], rdev=(f[9], f[10])))
        i = de
        if name == "TRAILER!!!":
            return entries, data[i:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", required=True)
    ap.add_argument("--modules", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    ref_gz = open(a.ref, "rb").read()
    ref = gzip.decompress(ref_gz)
    newmod = open(a.modules, "rb").read()
    entries, tail = parse_cpio(ref)
    by_name = {e["name"]: e for e in entries}
    if "modules.tar.gz" not in by_name:
        raise SystemExit("reference has no modules.tar.gz")
    if "init" not in by_name:
        raise SystemExit("reference has no init")
    orig_init = by_name["init"]["data"]

    out = bytearray()
    for e in entries:
        if e["name"] == "modules.tar.gz":
            hdr = bytearray(e["hdr"])
            hdr[54:62] = b"%08x" % len(newmod)
            out += hdr + e["namebytes"]
            out += b"\0" * ((-len(out)) % 4)
            out += newmod + b"\0" * ((-len(newmod)) % 4)
        else:
            out += ref[e["start"]:e["end"]]
    out += tail

    new_entries, new_tail = parse_cpio(bytes(out))
    new_by_name = {e["name"]: e for e in new_entries}
    if len(entries) != len(new_entries):
        raise SystemExit("entry count changed")
    for old, new in zip(entries, new_entries):
        if old["name"] != new["name"]:
            raise SystemExit(f"entry name changed: {old['name']} -> {new['name']}")
        if old["name"] == "modules.tar.gz":
            if new["data"] != newmod or int(new["hdr"][54:62], 16) != len(newmod):
                raise SystemExit("modules.tar.gz replacement failed")
        elif old["hdr"] != new["hdr"] or old["data"] != new["data"]:
            raise SystemExit(f"entry bytes changed: {old['name']}")
    if new_by_name["init"]["data"] != orig_init:
        raise SystemExit("init changed")
    for dev, (maj, minr) in (("dev/console", (5, 1)), ("dev/null", (1, 3))):
        e = new_by_name.get(dev)
        if not e or (e["mode"] & 0o170000) != 0o020000 or e["rdev"] != (maj, minr):
            raise SystemExit(f"{dev} is not char {maj}:{minr}")
    if new_tail != tail:
        raise SystemExit("cpio trailer changed")

    bio = io.BytesIO()
    with gzip.GzipFile(fileobj=bio, mode="wb", compresslevel=9, mtime=0) as gz:
        gz.write(bytes(out))
    out_gz = bio.getvalue()
    open(a.out, "wb").write(out_gz)
    print("init", hashlib.sha256(orig_init).hexdigest())
    print("modules", hashlib.sha256(newmod).hexdigest())
    print("entries", len(new_entries))
    print("cpio", len(out), "gz", len(out_gz))
    print("out", a.out, hashlib.sha256(out_gz).hexdigest())


if __name__ == "__main__":
    main()
