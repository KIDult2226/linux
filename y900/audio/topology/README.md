# TB522FU stock companion topology

`TB522FU-full.m4` is the stock-LL companion chain plus the Awinic SKT/volume
stage. `TB522FU-vol.m4` and `TB522FU-prot.m4` are reduced diagnostic variants.

## Reproducible build

The proprietary SKT `lowlatency.bin` and the extracted Q6APM-ready topology
fragments are not committed. Build with the private extracted inputs:

```sh
python3 y900/audio/topology/build-topology.py --iir \
  --inventory /path/to/adsp-module-inventory \
  --vi-topology /path/to/aw-transport/vi-capture/topology \
  --output /path/to/TB522FU-stock-ll-full-iir-tplg.bin
```

`--inventory` and `--vi-topology` can also come from
`Y900_ADSP_INVENTORY` and `Y900_VI_TOPOLOGY`. The `--iir` form includes the
`device40.mbdrc1` + `device40.mfc3` path; the runtime parameter
`iir_mbdrc_enable=0` keeps MBDRC disabled to match the stock LL capture
(`PARAM_ID_MODULE_ENABLE=0`). The known-good private candidate produced by
this source is 28,256 bytes with SHA-256
`4b14abf6258f4d2cfaf5a6d76d453820248ace49fb7ae874276199b3753bc337`.

## Stock graph mapping

Active playback path included in `TB522FU-full.m4`:

| Stage | Module / instance | Notes |
|---|---|---|
| SKTune | `0x10013d02` @ `0x6103` | Mojito 11,052 B payload from `lowlatency.bin` |
| Volume control | `0x0700101b` @ `0x4057` | stock LL master gain `0x2000` (unity), mute 0 |
| MFC | stream/MFC instances | unity stereo-to-8-channel Q14 table |
| Companion limiter | `SAL 0x07001010` @ `0x4012` | stock ACDB `b0000002/0x4012` 112 B config |
| Logger | `0x4617` | stock companion tap before SP_RX |
| SP_RX | `0x10013d01` @ `0x49fb` | companion receive/protection module |
| Splitter | `0x07001011` @ `0x418e` | stock 104 B splitter config |
| Logger | `0x4007` | stock companion tap after splitter |
| TDM sink | `0x49f6` | secondary TDM 48 kHz/8ch/32-bit |
| SP_TX / VI | `0x10013d00` @ `0x49fa`, `TDM_SOURCE` `0x6200` | VI feedback source and control link to `0x49fb` |

Optional `device40.mbdrc1` (`0x07001017` @ `0x4017`) and `device40.mfc3`
are built only with `--iir`; the stock LL capture disables MBDRC at runtime.

## Intentional omissions (not guessed)

The stock `stock-graph-walk.out` / `gsl-call-speaker-ll-gain15` evidence shows
these main-graph modules are explicitly disabled or lack a confirmed template:

- `SAL 0x40cf`: `PARAM_ID_SAL_LIMITER_ENABLE=0` (Disable_always); the active
  limiter is the companion `0x4012` instance included above.
- `MSIIR 0x40e6`: `PARAM_ID_MODULE_ENABLE=0`; bypassed in stock LL.
- `SYNC 0x40d0` and unknown module `0x0700105b` @ `0x45b4`: topology role and
  parameter template are not confirmed in the extracted evidence; they are
  intentionally not inserted rather than guessing a DSP graph node.
- `SOFT_VOL`, `SOFT_PAUSE`, `SPR`, and generic `MFC/SYNC` stages in the stock
  deep/LL stream-builder graph are represented by the q6apm stream/backend
  path and the explicit `0x4057` volume stage; no separate standalone module
  is added here.
