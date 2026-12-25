# Y900 / TB522FU loom10 stock audio chain

This directory contains the GPL kernel source/patches for the Y900 stock-like
speaker chain on `7.4.0-rc7-tb522fu-loom10`.

Status: **merged into `y900/loom10`** (from `y900/audio-chains` @ `8c718100b`,
based on `fa3bc1cfe`). Host module builds (`q6apm`/`aw88461`/`vi`/`spk_id`) and
the topology builder check passed. The board SP_RX VMAX write/read probe was
exercised; final guarded playback/integration verification (loading the final
build, offset-tracking validation, protection response and desktop acceptance)
is **PENDING** in the next controlled audio window.

## In-tree patches

- `sound/soc/codecs/aw88461.c`: fixed 1023/raw 0xc016 playback with the
  factory ACF temperature/VBAT monitor. The monitor applies `ipeak` and
  `profile + max(1023 - volume, monitor_gain)` gain floor, matching the
  stock kernel monitor; there is no fixed-767 fallback. VMAX is forwarded
  asynchronously to q6apm's `tb522fu_sp_vmax` sink when present; q6apm uses
  the stock PAL six-channel SP_RX setParam framing (outer
  `0x10013d2a/2b/37`, inner VMAX `0x10013d17/18`). SP_RX `GET` returns
  `base + signed Q16.16 offset` and writes receive the offset; `aw_pair.c`
  exposes readback and a root-only `aw_vmax_probe` diagnostic, and
  `sp_validate()` checks the last successfully written offset. See
  [VMAX-Q16-EVIDENCE.md](VMAX-Q16-EVIDENCE.md) for the board probe data,
  Q16.16 arithmetic and final build boundary. If the q6apm sink is absent,
  VMAX remains log-only. Factory CALI_RE is sent at start; dynamic
  per-unit F0/Te/R0 calibration remains outside this kernel path.
  Stop/fault still hard-mute hardware.
- `sound/soc/qcom/sc8280xp.c`: allow the `SECONDARY_TDM_TX_0` backend to
  negotiate the same 8-channel/32-bit format as `SECONDARY_TDM_RX_0`.

## Out-of-tree audio sources

- `q6apm/`: custom TB522FU q6apm/q6apm-dai sources (SKT OOB, SP_RX/SP_TX
  feedback/VI, SAL limiter + splitter config support, `pcm_bound` switch).
  Built with:
  ```sh
  make -C "$KERNEL" O="$OUT" M="$ROOT/y900/audio/q6apm" \
    ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 modules
  ```
- `vi/`: `tb522fu_vi.ko` pre-coldplug DT overlay module (source and generated
  `vi.inc` overlay cells committed here; no firmware blob).
- `topology/`: m4 topology sources for volume-only/protection/full companion
  candidates. `topology/build-topology.py` builds the full companion
  SAL/SP_RX/SPLITTER graph from private extracted inputs and validates the
  generated binary; see `topology/README.md`. The stock `lowlatency.bin`
  (Awinic Mojito payload) and ACDB calibration input are private and are not
  committed; see `y900/audio/deploy/MANIFEST.md` and `REPORT.md`.
- `deploy/`: guarded deploy/rollback/acceptance scripts and docs. Generated
  `.ko`, topology `.bin`, ACF, and checksum manifests are private artifacts;
  do not commit them to this public repository.

## Required private inputs (not in git)

The proprietary calibration/firmware blobs are intentionally excluded from
the public tree. For `q6apm` builds, `q6apm/aw_bank.S` needs `sp-bank.bin`
(32712 B) and `sp-re.bin` (48 B) from the private Y900 audio package
(`cp91/fx-reverse/loom10-port/package/src` or `q6apm/`). The optional
`y900/build-kernel.sh` hook reads them from `Y900_AUDIO_INPUTS` (default
`$ROOT/y900/audio/private`):

```sh
install -d y900/audio/private
cp <private-package>/q6apm/sp-bank.bin y900/audio/private/
cp <private-package>/q6apm/sp-re.bin  y900/audio/private/
Y900_AUDIO_INPUTS=$ROOT/y900/audio/private y900/build-kernel.sh
```

When the private files are absent, CI keeps the in-tree upstream q6apm and
still builds the in-tree aw88461/sc8280xp patches and `tb522fu_vi.ko`.

## Merge gate

After the guarded board window:
1. Run `deploy/scripts/board-verify.sh` and `board-acceptance.sh` on the
   deployed package (guarded first, then stock).
2. Verify aplay 1023/raw 0xc016 at all six amps, no faults, and StockDAX
   playback on internal speakers; keep rollback backup.
3. Rebase this branch onto then-current `y900/loom10`, run CI, then merge to
   `y900/loom10`. Do not merge before hardware evidence is recorded.
