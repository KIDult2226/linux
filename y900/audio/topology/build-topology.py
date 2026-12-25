#!/usr/bin/env python3
"""Build the TB522FU stock-LL companion topology from y900/audio/topology.

The proprietary Awinic Mojito SKT payload, MFC/SP/VI topology fragments, and
Q6APM-ready lowlatency.bin are intentionally not committed. Point --inventory
and --vi-topology at the private extracted trees (or set the matching
environment variables). The generated binary is never written into this repo
unless --output explicitly points at a private staging location.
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
LOWLATENCY_SHA = "42f3bd0edd842b37cb0fc2fa932a7dfeed61b0177620fe64818a519faa88f24c"
MOJITO_SHA = "f47e5b667ed3ccca6c55c54928ab9c7b6ca2c852499a3ef82537f050979f2961"


def fail(message: str) -> "NoReturn":
    print(f"build-topology: {message}", file=sys.stderr)
    raise SystemExit(1)


def need_dir(label: str, path: Path) -> Path:
    if not path.is_dir():
        fail(f"{label} directory not found: {path}")
    return path


def read_verified(path: Path, digest: str) -> bytes:
    if not path.is_file():
        fail(f"required input not found: {path}")
    data = path.read_bytes()
    got = hashlib.sha256(data).hexdigest()
    if got != digest:
        fail(f"unexpected sha256 for {path}: {got} (expected {digest})")
    return data


def build_skt_m4(inventory: Path, work: Path) -> None:
    low = inventory / "q6apm-ready/music/work/lowlatency.bin"
    params = bytearray(read_verified(low, LOWLATENCY_SHA))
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
            if hashlib.sha256(payload).hexdigest() != MOJITO_SHA:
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
    ap.add_argument("--iir", action="store_true",
                    help="include device40.mbdrc1/mfc3 (disable it at runtime with iir_mbdrc_enable=0)")
    ap.add_argument("--output", type=Path, default=None)
    ap.add_argument("--keep-temp", action="store_true")
    args = ap.parse_args()

    inventory = need_dir("inventory", args.inventory)
    vi_topology = need_dir("vi topology", args.vi_topology)
    for tool in ("m4", "alsatplg"):
        if not shutil.which(tool):
            fail(f"{tool} not found in PATH")

    work = Path(tempfile.mkdtemp(prefix="tb522fu-topology-"))
    try:
        build_skt_m4(inventory, work)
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
