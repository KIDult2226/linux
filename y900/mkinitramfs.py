#!/usr/bin/env python3
"""Pack the loom10 boot scripts, matching modules and Plymouth runtime into the ARM64 base."""
import argparse
import gzip
import hashlib
import re
import tarfile
from pathlib import Path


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


def append_entry(out, ino, name, fullmode, payload, nlink=1):
    path = name.encode() + b'\0'
    fields = (ino, fullmode, 0, 0, nlink, 0, len(payload),
              0, 0, 0, 0, len(path), 0)
    out += b'070701' + b''.join(b'%08x' % n for n in fields) + path
    out += b'\0' * (-len(out) % 4)
    out += payload
    out += b'\0' * (-len(out) % 4)


def load_tar_gz(path):
    """Return cpio additions (name, fullmode, payload, nlink) from a rootfs tar.gz."""
    result = []
    with tarfile.open(path, 'r:gz') as tf:
        members = tf.getmembers()
        members.sort(key=lambda m: m.name)
        for m in members:
            name = m.name
            while name.startswith('./'):
                name = name[2:]
            name = name.rstrip('/')
            if not name:
                continue
            if m.isdir():
                result.append((name, 0o040000 | (m.mode & 0o7777), b'', 2))
            elif m.issym():
                result.append((name, 0o120000 | 0o777, m.linkname.encode(), 1))
            elif m.isreg():
                f = tf.extractfile(m)
                if f is None:
                    raise SystemExit(f'cannot read tar member: {name}')
                result.append((name, 0o100000 | (m.mode & 0o7777), f.read(), 1))
            else:
                raise SystemExit(f'unsupported tar member type: {name}')
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", required=True)
    ap.add_argument("--modules", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--plymouth", default=None,
                    help="optional rootfs tar.gz to add under / (default: y900/plymouth-root.tar.gz if present)")
    ap.add_argument("--root-id-file",
                    help="replace etc/y900-root-id from this sha256sum line")
    a = ap.parse_args()

    root = Path(__file__).resolve().parent
    root_id = None
    if a.root_id_file:
        root_id = Path(a.root_id_file).read_text()
        if root_id not in ("portable\n",) and not re.fullmatch(r"[0-9a-f]{64}  -\n", root_id):
            raise SystemExit("root-id file must be one lowercase sha256sum line or 'portable'")
        root_id = root_id.encode()
    ref = gzip.decompress(Path(a.ref).read_bytes())
    entries, tail = parse_cpio(ref)
    base = {e['name']: e for e in entries}
    additions = {
        'init': (0o100000 | 0o755, (root / 'init').read_bytes(), 1),
        'check-root': (0o100000 | 0o644, (root / 'check-root').read_bytes(), 1),
        'modules.tar.gz': (0o100000 | 0o644, Path(a.modules).read_bytes(), 1),
    }
    plymouth_tar = Path(a.plymouth) if a.plymouth else root / 'plymouth-root.tar.gz'
    if not plymouth_tar.is_file():
        raise SystemExit(f'missing Plymouth initramfs payload: {plymouth_tar}')
    tar_additions = 0
    for name, fullmode, payload, nlink in load_tar_gz(plymouth_tar):
        if (fullmode & 0o170000) == 0o040000 and name in base and (base[name]['mode'] & 0o170000) == 0o040000:
            continue  # existing base directory
        if name in additions or name in base:
            raise SystemExit(f'duplicate initramfs member: {name}')
        additions[name] = (fullmode, payload, nlink)
        tar_additions += 1
    if additions.keys() & base.keys():
        raise SystemExit('duplicate members or obsolete initramfs base')
    for name in ('etc/y900-arch-root', 'etc/y900-root-id', 'etc/e2fsck.conf',
                 'usr/bin/debugfs', 'usr/bin/e2fsck', 'usr/lib/ld-linux-aarch64.so.1'):
        if name not in base or not base[name]['data']:
            raise SystemExit(f'missing root-check dependency: {name}')
    trailer = entries[-1]['start']
    out = bytearray()
    for e in entries[:-1]:
        if root_id is not None and e['name'] == 'etc/y900-root-id':
            hdr = bytearray(e['hdr'])
            hdr[54:62] = b'%08x' % len(root_id)
            out += bytes(hdr) + e['namebytes']
            out += b'\0' * (-len(out) % 4)
            out += root_id
            out += b'\0' * (-len(out) % 4)
        else:
            out += ref[e['start']:e['end']]
    ino = max(int(e['hdr'][6:14], 16) for e in entries) + 1
    for name, (fullmode, payload, nlink) in additions.items():
        append_entry(out, ino, name, fullmode, payload, nlink)
        ino += 1
    out += ref[trailer:entries[-1]['end']]
    out += b'\0' * (-len(out) % 512)

    new_entries, new_tail = parse_cpio(out)
    new_by_name = {e['name']: e for e in new_entries}
    if any(new_tail) or any(tail) or new_by_name.keys() != base.keys() | additions.keys():
        raise SystemExit('unexpected archive contents')
    for name, (fullmode, payload, nlink) in additions.items():
        member = new_by_name[name]
        if member['data'] != payload or member['mode'] != fullmode:
            raise SystemExit(f'incorrect payload or mode: {name}')
    print('init', hashlib.sha256(additions['init'][1]).hexdigest())
    print('check-root', hashlib.sha256(additions['check-root'][1]).hexdigest())
    print('plymouth tar', plymouth_tar, 'members added', tar_additions,
          'sha256', hashlib.sha256(plymouth_tar.read_bytes()).hexdigest())
    if root_id is not None and new_by_name['etc/y900-root-id']['data'] != root_id:
        raise SystemExit('incorrect payload: etc/y900-root-id')
    print('etc/y900-root-id', new_by_name['etc/y900-root-id']['data'].decode().strip())
    for dev, (maj, minr) in (("dev/console", (5, 1)), ("dev/null", (1, 3))):
        e = new_by_name.get(dev)
        if not e or (e["mode"] & 0o170000) != 0o020000 or e["rdev"] != (maj, minr):
            raise SystemExit(f"{dev} is not char {maj}:{minr}")

    out_gz = gzip.compress(out, compresslevel=9, mtime=0)
    Path(a.out).write_bytes(out_gz)
    print("entries", len(new_entries))
    print("cpio", len(out), "gz", len(out_gz))
    print("out", a.out, hashlib.sha256(out_gz).hexdigest())


if __name__ == "__main__":
    main()
