#!/usr/bin/env python3
"""Load gpucc_sm8750 before userspace in the public Y900 initramfs base.

The Adreno SMMU is built in and depends on GPUCC clocks/power domains, but
gpucc_sm8750 is a module which was only loaded by systemd after userspace
started.  If userspace is slow, deferred probe can time out before GPUCC is
available, leaving only simpledrm and a black panel with the backlight on.

Bases without an /init member are passed through unchanged; the private
bring-up packing script adds its own /init, which already contains this block.
"""
import argparse
import gzip
import hashlib
from pathlib import Path

ANCHOR = b'tar -xzf /modules.tar.gz -C / || fail "extract modules"\n'
BLOCK = (
    b"# Adreno SMMU is built in and depends on GPUCC clocks/power domains. GPUCC is\n"
    b"# a loadable module, so load it here before deferred probe can time out.\n"
    b"if modprobe -v gpucc_sm8750; then\n"
    b'    echo "Y900: gpucc_sm8750 loaded in initramfs" > /dev/kmsg\n'
    b"else\n"
    b'    echo "Y900: gpucc_sm8750 early load failed" > /dev/kmsg\n'
    b"fi\n"
)


def parse_cpio(data):
    entries = []
    i = 0
    while True:
        if data[i:i + 6] != b"070701":
            raise SystemExit(f"cpio bad magic at {i}: {data[i:i + 8]!r}")
        hdr = data[i:i + 110]
        fields = [int(hdr[6 + 8 * j:6 + 8 * (j + 1)], 16) for j in range(13)]
        filesize, namesize = fields[6], fields[11]
        namebytes = data[i + 110:i + 110 + namesize]
        name = namebytes.rstrip(b"\0").decode("utf-8", "surrogateescape")
        he = (i + 110 + namesize + 3) & ~3
        de = (he + filesize + 3) & ~3
        entries.append(dict(name=name, hdr=hdr, namebytes=namebytes,
                            data=data[he:he + filesize], start=i, end=de))
        i = de
        if name == "TRAILER!!!":
            return entries, data[i:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    ref_gz = Path(a.ref).read_bytes()
    ref = gzip.decompress(ref_gz)
    entries, tail = parse_cpio(ref)
    by_name = {e["name"]: e for e in entries}
    init = by_name.get("init")

    if init is None:
        Path(a.out).write_bytes(ref_gz)
        print("no /init in reference; copied base unchanged")
        print("out", a.out, hashlib.sha256(ref_gz).hexdigest())
        return

    data = init["data"]
    if b"gpucc_sm8750" in data:
        Path(a.out).write_bytes(ref_gz)
        print("/init already loads gpucc_sm8750; copied base unchanged")
        print("out", a.out, hashlib.sha256(ref_gz).hexdigest())
        return
    if data.count(ANCHOR) != 1:
        raise SystemExit("expected exactly one modules extraction anchor in /init")

    new_data = data.replace(ANCHOR, ANCHOR + BLOCK, 1)
    out = bytearray()
    for e in entries:
        if e["name"] != "init":
            out += ref[e["start"]:e["end"]]
            continue
        hdr = bytearray(e["hdr"])
        hdr[54:62] = b"%08x" % len(new_data)
        out += bytes(hdr) + e["namebytes"]
        out += b"\0" * (-len(out) % 4)
        out += new_data
        out += b"\0" * (-len(new_data) % 4)
    out += tail

    new_entries, new_tail = parse_cpio(bytes(out))
    new_by_name = {e["name"]: e for e in new_entries}
    if len(new_entries) != len(entries) or new_by_name.keys() != by_name.keys() or new_tail != tail:
        raise SystemExit("cpio structure changed unexpectedly")
    for e in entries:
        if e["name"] != "init" and new_by_name[e["name"]]["data"] != e["data"]:
            raise SystemExit(f"unexpected cpio change: {e['name']}")
    if new_by_name["init"]["data"] != new_data or b"gpucc_sm8750" not in new_by_name["init"]["data"]:
        raise SystemExit("init patch verification failed")

    out_gz = gzip.compress(bytes(out), compresslevel=9, mtime=0)
    Path(a.out).write_bytes(out_gz)
    print("init", hashlib.sha256(new_data).hexdigest())
    print("entries", len(new_entries))
    print("out", a.out, hashlib.sha256(out_gz).hexdigest())


if __name__ == "__main__":
    main()
