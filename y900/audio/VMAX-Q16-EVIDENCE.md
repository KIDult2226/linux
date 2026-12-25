# TB522FU SP_RX VMAX readback / Q16.16 evidence (2026-12-25)

Branch: `y900/audio-chains` @ `8c718100b` (merged into `y900/loom10`).
Kernel: `7.4.0-rc7-tb522fu-loom10`.

## What was verified on Y900

Boot `749455a4-6ad3-4574-8769-bb1023fdb066` (kernel #95), staged modules
`/var/lib/tb522fu/vi-stock-20261225-vmax` (`snd-q6apm.ko` `1d5c52f2...`,
`snd-soc-aw88461.ko` `ffd069d2...`, `tb522fu_vi.ko` `ece37775...`).
PCM was opened with `aplay /dev/zero` (48 kHz S16 stereo) so the stock
SP_RX/SP_TX graph joined and `aw_feedback` reached preflight `ready=1`.
The root-only diagnostic `/sys/.../gprsvc:service:2:1/aw_vmax_probe` issued
real `APM_CMD_SET_CFG` / `APM_CMD_GET_CFG` frames using the stock PAL
six-channel framing (outer `0x10013d2a/2b/37`, inner `0x10013d17/18`).

Raw probe observations (writes issued via `write <ch> <hex>`, reads via
`read <ch>`; 10 repeated reads per value were unchanged):

```text
initial:
ch=0 read=0xffb4e687 written=0xffb4e687
ch=4 read=0xffe1ff41 written=0xffe1ff41
write ch0 0xffee3c05 -> read 0xffa3228c (stable over 10 samples)
write ch4 0xffe0fd22 -> read 0xffc2fc63 (stable over 10 samples)
write ch0 0x00000000 -> read 0xffb4e687
write ch2 0x00000000 -> read 0xffe1ff41
write ch0 0xff9c4000 -> read 0xff512687
write ch0 0xffb4e687 -> read 0xff69cd0e
write ch1 0xfff766a2 -> read 0xffac4d29
write ch2 0xffe1ff41 -> read 0xffc3fe82
write ch4 0xffee3c05 -> read 0xffd03b46
write ch4 0xfff15b8c -> read 0xffd35acd
```

## Arithmetic result

`GET` returns `base + written_offset` modulo 2^32; `write` receives the
**offset**, not the absolute value. Bases by lane:

- ch0/1 base = `0xffb4e687` = signed `-4921721` / 65536 = `-75.0995`
- ch2..5 base = `0xffe1ff41` = signed `-1966271` / 65536 = `-30.0029`

All observed pairs satisfy the relation (`q16-evidence.txt` from the host
check reports `ALL_MATCH`, 10/10):

| lane | base | write offset (signed Q16.16) | observed GET | base+offset |
|---|---|---:|---|---|
| ch0 | `0xffb4e687` | `0x00000000` (0) | `0xffb4e687` | `0xffb4e687` |
| ch0 | `0xffb4e687` | `0xffee3c05` (-17.7655) | `0xffa3228c` | `0xffa3228c` |
| ch0 | `0xffb4e687` | `0xffb4e687` (-75.0995) | `0xff69cd0e` | `0xff69cd0e` |
| ch1 | `0xffb4e687` | `0xfff766a2` (-8.5991) | `0xffac4d29` | `0xffac4d29` |
| ch4 | `0xffe1ff41` | `0xffe0fd22` (-31.0112) | `0xffc2fc63` | `0xffc2fc63` |
| ch4 | `0xffe1ff41` | `0xfff15b8c` (-14.6424) | `0xffd35acd` | `0xffd35acd` |

The raw numbers decode to plausible negative fractional values in Q16.16,
but vendor documentation for the physical unit/direction is not available.
The kernel therefore treats VMAX strictly as an **opaque signed Q16.16
offset**: it never converts it to dB, never uses it as gain, and only
validates `GET == base + last_written_offset`.

## Implementation

- `aw_pair.c`: `aw_read_vmax()` / `aw_write_vmax()` use the stock PAL
  legacy (ch0..3) and extended (ch4..5) setParam/getParam framing.
- `speaker.h`: `sp_vmax_base()`, `sp_vmax_expected()` and
  `sp_validate(..., vmax_offset)` validate the effective readback.
- `speaker_session.h`: successful VMAX writes update `vmax_offset[]`;
  failed writes are retried without losing a newer queued value.
  `aw_vmax_probe` (`0600`) exposes `read`, `read <ch>`, `write <ch> <hex>`
  for diagnostics only; default playback does not depend on the probe.
- `aw88461.c`: monitor start clears the cached VMAX so the current ACF
  value is resent on a new playback; ACF VMAX values are forwarded as
  offsets via `tb522fu_sp_vmax`.

## Final build / boundary

After adding the offset-tracking validation, the modules were rebuilt
against `linux-loom10-update` (7.4.0-rc7-tb522fu-loom10):

- `snd-q6apm.ko` sha256 `5ed71cb49f0b90c2a557e9f9372c43931be5afe2ba1374b7fd0944f666acfd8a`
- `q6apm-dai.ko` sha256 `7f8f73c3f4de6269d12c49691df4c47efec4a6ca293b0c8bcf7981bc89aea448`
- `snd-soc-aw88461.ko` sha256 `ab64660e3876b50b1b64f2944169b784c09107ad227a1919c1c87c1beb20bcb6`
- `tb522fu_vi.ko` sha256 `ece37775ed27915bbeea98f1586d533a4cd29a2622026025d003e12c9ed88a6e`

All report vermagic `7.4.0-rc7-tb522fu-loom10 SMP preempt mod_unload aarch64`;
host build logs are clean. The final rebuild has not been loaded on Y900
after the probe run: the board window was taken by CHG and is now an active
user desktop. The write/read protocol and probe interface were exercised on
the board; re-checking the final build (`sp_validate` offset tracking and
new-playback resend) is **PENDING** in the next guarded audio window. No gain
change, topology change, or VMAX write is enabled on the default path.
