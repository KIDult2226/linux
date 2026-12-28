#!/usr/bin/env python3
"""Build the TB522FU stock-LL companion topology from y900/audio/topology.

The proprietary Awinic SKTune payload, MFC/SP/VI topology fragments and vendor
ACDB are intentionally not committed.  --inventory and --vi-topology point at
the private extracted trees (or the matching Y900_* environment variables);
the SKTune payload is extracted from the vendor ACDB deep-buffer speaker
subgraph 0xb0000008 (module 0x10013d02 instance 0x4aab, param 0x10013d26,
11,052 B, SKTune/awinic sha256 642c01f21ac5544b...).  The generated binary is
never written into this repo unless --output explicitly points at a private
staging location.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_ACDB = (
    "/home/kidult226/Y900/private/firmware/extracted/vendor/etc/"
    "acdbdata/sun_qrd_sku2/QRD_sun_sku2_acdb_cal.acdb"
)
SKT_ACDB_SHA = "642c01f21ac5544b9f0053a6b8fc22e36f4c9f7277dff698a5ca90d603504d3c"
SKT_ACDB_SG = 0xB0000008
SKT_ACDB_IID = 0x4AAB
MOJITO_LOWLATENCY_SHA = "42f3bd0edd842b37cb0fc2fa932a7dfeed61b0177620fe64818a519faa88f24c"
MOJITO_SKT_SHA = "f47e5b667ed3ccca6c55c54928ab9c7b6ca2c852499a3ef82537f050979f2961"
SKT_PARAMS = (
    (0x10013D14, 4, None),
    (0x10013D26, 11052, SKT_ACDB_SHA),
    (0x10013D52, 8, None),
)


def fail(message: str) -> "NoReturn":
    print(f"build-topology: {message}", file=sys.stderr)
    raise SystemExit(1)


def need_dir(label: str, path: Path) -> Path:
    if not path.is_dir():
        fail(f"{label} directory not found: {path}")
    return path


def _u32(data: bytes, off: int) -> int:
    return struct.unpack_from("<I", data, off)[0]


def load_acdb(path: Path) -> tuple[bytes, dict[bytes, tuple[int, int]]]:
    """Read the public ACDB chunk container used by Qualcomm audio."""
    data = path.read_bytes()
    if data[:4] != b"ACDB":
        fail(f"not an ACDB container: {path}")
    chunks: dict[bytes, tuple[int, int]] = {}
    off = 12
    while off + 8 <= len(data):
        tag = data[off:off + 4]
        size = _u32(data, off + 4)
        if not all(32 <= c < 127 for c in tag):
            break
        chunks[tag] = (off + 8, size)
        off += 8 + size
    for tag in (b"CSLU", b"CAKT", b"CDLU", b"CDDE", b"CDDO", b"POOL"):
        if tag not in chunks:
            fail(f"ACDB missing {tag.decode()} chunk: {path}")
    return data, chunks


def acdb_subgraph_rows(data: bytes, chunks: dict[bytes, tuple[int, int]],
                       target_sg: int, source: Path) -> list[dict]:
    """Return calibration rows for one subgraph from CSLU/POOL.

    Layout follows the public BSD-3 AudioReach audioreach-graphservices ACDB
    definitions (acdb_parser.h / acdb_types.h).
    """
    cs, _ = chunks[b"CSLU"]
    ka, _ = chunks[b"CAKT"]
    lu, _ = chunks[b"CDLU"]
    de, _ = chunks[b"CDDE"]
    do, _ = chunks[b"CDDO"]
    po, pool_size = chunks[b"POOL"]
    nsg = _u32(data, cs)
    off = cs + 4
    rows: list[dict] = []
    for _ in range(nsg):
        sg = _u32(data, off)
        n = _u32(data, off + 4)
        off += 8
        ents = [(_u32(data, off + 8 * j), _u32(data, off + 8 * j + 4)) for j in range(n)]
        off += 8 * n
        if sg != target_sg:
            continue
        for (ok, ol) in ents:
            nk = _u32(data, ka + ok)
            keys = [_u32(data, ka + ok + 4 + 4 * k) for k in range(nk)]
            nv, ne = _u32(data, lu + ol), _u32(data, lu + ol + 4)
            p = lu + ol + 8
            if nk != nv:
                fail(f"ACDB key/value mismatch in subgraph {sg:#x}")
            for _ in range(ne):
                vals = [_u32(data, p + 4 * k) for k in range(nk)]
                p += 4 * nk
                o_def, o_dot = _u32(data, p), _u32(data, p + 4)
                p += 12
                nid = _u32(data, de + o_def)
                pd = de + o_def + 4
                pairs = [(_u32(data, pd + 8 * i), _u32(data, pd + 8 * i + 4))
                         for i in range(nid)]
                pdo = do + o_dot
                ndo = _u32(data, pdo)
                pdo += 4
                offs = [_u32(data, pdo + 4 * i) for i in range(ndo)]
                if nid != ndo:
                    fail(f"ACDB data definition mismatch in subgraph {sg:#x}")
                for (iid, pid), o in zip(pairs, offs):
                    if o + 4 > pool_size:
                        fail(f"ACDB pool overrun in subgraph {sg:#x}")
                    size = _u32(data, po + o)
                    rows.append(dict(sg=sg, keys=keys, vals=vals, iid=iid,
                                     pid=pid, size=size, payload=po + o + 4))
    if not rows:
        fail(f"ACDB subgraph {target_sg:#x} not found in {source}")
    return rows


def build_skt_m4(acdb_path: Path, work: Path) -> None:
    data, chunks = load_acdb(acdb_path)
    rows = acdb_subgraph_rows(data, chunks, SKT_ACDB_SG, acdb_path)
    found: dict[int, bytes] = {}
    for r in rows:
        if r["iid"] != SKT_ACDB_IID or r["pid"] not in {p for p, _, _ in SKT_PARAMS}:
            continue
        payload = data[r["payload"]:r["payload"] + r["size"]]
        if r["pid"] in found and found[r["pid"]] != payload:
            fail(f"conflicting ACDB payloads for param {r['pid']:#x}")
        found[r["pid"]] = payload
    records = bytearray()
    for pid, expected_size, expected_sha in SKT_PARAMS:
        payload = found.get(pid)
        if payload is None:
            fail(f"missing ACDB param {pid:#x} in subgraph {SKT_ACDB_SG:#x}")
        if len(payload) != expected_size:
            fail(f"ACDB param {pid:#x} size {len(payload)} != {expected_size}")
        digest = hashlib.sha256(payload).hexdigest()
        if expected_sha and digest != expected_sha:
            fail(f"ACDB param {pid:#x} sha256 mismatch: {digest}")
        if pid == 0x10013D26:
            if payload[4:10] != b"SKTune" or payload[28:34] != b"awinic":
                fail("ACDB param 0x10013d26 is not SKTune/awinic")
        records += struct.pack("<4I", 0x6103, pid, expected_size, 0) + payload
        pad = (-len(payload)) % 8
        records += b"\x00" * pad
    if len(records) != 11120:
        fail(f"unexpected SKT parameter blob length {len(records)} != 11120")
    config = struct.pack("<4I", 16 + len(records), 0x01001006, 0, 0) + bytes(records)
    (work / "skt-cal.m4").write_text(
        ",".join(f"0x{word:08x}" for (word,) in struct.iter_unpack("<I", config))
    )


def build_skt_m4_mojito(inventory: Path, work: Path) -> None:
    """Build the A/B control payload from the legacy Mojito lowlatency.bin."""
    low = inventory / "q6apm-ready/music/work/lowlatency.bin"
    if not low.is_file():
        fail(f"required input not found: {low}")
    params = bytearray(low.read_bytes())
    if hashlib.sha256(low.read_bytes()).hexdigest() != MOJITO_LOWLATENCY_SHA:
        fail(f"unexpected sha256 for {low}")
    if len(params) != 11120:
        fail(f"lowlatency.bin length {len(params)} != 11120")
    pos = 0
    for expected_param, expected_size in (
        (0x10013D14, 4),
        (0x10013D26, 11052),
        (0x10013D52, 8),
    ):
        if pos + 16 > len(params):
            fail("truncated lowlatency.bin header")
        hdr = struct.unpack_from("<4I", params, pos)
        if hdr != (0x6EB5, expected_param, expected_size, 0):
            fail(f"unexpected SKT header at {pos}: {hdr}")
        struct.pack_into("<I", params, pos, 0x6103)
        if expected_param == 0x10013D26:
            payload = bytes(params[pos + 16:pos + 16 + expected_size])
            if hashlib.sha256(payload).hexdigest() != MOJITO_SKT_SHA:
                fail("Mojito payload sha256 mismatch")
            if payload[4:10] != b"Mojito":
                fail("SKT payload is not Mojito")
        pos += 16 + ((expected_size + 7) & ~7)
    if pos != len(params):
        fail(f"unexpected SKT payload length {pos} != {len(params)}")
    config = struct.pack("<4I", 16 + pos, 0x01001006, 0, 0) + params
    (work / "skt-cal.m4").write_text(
        ",".join(f"0x{word:08x}" for (word,) in struct.iter_unpack("<I", config))
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--inventory", type=Path,
                    default=Path(os.environ.get("Y900_ADSP_INVENTORY",
                                                "/home/kidult226/Y900/private/build/tb522fu-loom7/adsp-module-inventory")))
    ap.add_argument("--vi-topology", type=Path,
                    default=Path(os.environ.get("Y900_VI_TOPOLOGY",
                                                "/home/kidult226/Y900/private/build/tb522fu-loom7/aw-transport/vi-capture/topology")))
    ap.add_argument("--acdb", type=Path,
                    default=Path(os.environ.get("Y900_ACDB", DEFAULT_ACDB)),
                    help="vendor QRD_sun_sku2_acdb_cal.acdb with deep-buffer SKTune payload")
    ap.add_argument("--skt-source", choices=("acdb", "mojito"), default="acdb",
                    help="acdb = 642c deep-buffer SKTune (default); mojito = legacy A/B control")
    ap.add_argument("--iir", action="store_true",
                    help="include device40.mbdrc1/mfc3 (disable it at runtime with iir_mbdrc_enable=0)")
    ap.add_argument("--output", type=Path, default=None)
    ap.add_argument("--keep-temp", action="store_true")
    args = ap.parse_args()

    inventory = need_dir("inventory", args.inventory)
    vi_topology = need_dir("vi topology", args.vi_topology)
    if args.skt_source == "acdb" and not args.acdb.is_file():
        fail(f"ACDB not found: {args.acdb}")
    for tool in ("m4", "alsatplg"):
        if not shutil.which(tool):
            fail(f"{tool} not found in PATH")

    work = Path(tempfile.mkdtemp(prefix="tb522fu-topology-"))
    try:
        if args.skt_source == "mojito":
            build_skt_m4_mojito(inventory, work)
        else:
            build_skt_m4(args.acdb, work)
        includes = [
            "-I", str(work),
            "-I", str(inventory / "sp-playback"),
            "-I", str(vi_topology),
            "-I", str(inventory / "mbdrc-stereo/topology"),
            "-I", str(HERE / "work"),
        ]
        m4 = ["m4"]
        if args.iir:
            m4.append("-DTB522FU_IIR_TRIAL")
        m4 += includes + [str(HERE / "TB522FU-full.m4")]
        # The full source contains both the base and optional IIR graph; the
        # preprocessor flag selects the stock package variant.
        try:
            conf = subprocess.check_output(m4, text=True, cwd=work)
        except subprocess.CalledProcessError as exc:
            fail(f"m4 failed ({exc.returncode})")
        (work / "speaker-full.conf").write_text(conf)
        out = args.output
        if out is None:
            name = "TB522FU-stock-ll-full-iir-tplg.bin" if args.iir else "TB522FU-stock-ll-full-tplg.bin"
            out = HERE / name
        out.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["alsatplg", "-c", "speaker-full.conf", "-o", str(out)],
                       cwd=work, check=True)
        blob = out.read_bytes()
        for marker in (b"device40.sal1", b"device40.logger2", b"device40.sp_rx",
                       b"device40.vol_ctrl1", b"device40.splitter1", b"device40.logger3"):
            if marker not in blob:
                fail(f"generated topology is missing {marker.decode()}")
        if args.iir and b"device40.mbdrc1" not in blob:
            fail("IIR topology is missing device40.mbdrc1")
        if not args.iir and b"device40.mbdrc1" in blob:
            fail("non-IIR topology unexpectedly contains device40.mbdrc1")
        if args.skt_source == "acdb":
            if b"SKTune" not in blob or b"awinic" not in blob:
                fail("generated topology is missing SKTune/awinic payload")
            if b"Mojito" in blob or b"Lenove" in blob:
                fail("generated topology still contains the old Mojito SKT payload")
        else:
            if b"Mojito" not in blob:
                fail("generated topology is missing Mojito SKT payload")
        print(f"TOPOLOGY_OK {out} {len(blob)} bytes sha256={hashlib.sha256(blob).hexdigest()}")
        return 0
    finally:
        if args.keep_temp:
            print(f"kept temp dir {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
