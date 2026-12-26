# Y900 IPE kernel-release integration bundle

Contents: `y900/ipe/` = downstream SM8750 camera driver source (Qualcomm
`camera-driver`, includes `cam_icp`, `cam_cpas`, `cam_isp`, etc., qcs9100
config) matching the trace33 `camera_qcs9100.ko`; `y900/ipe/cam-ovl/` =
runtime pcoff overlay module source (`cam_ovl.c` + generated `cam-ipe.inc`).

Build (checked on host against out-rear 7.4.0-rc7-tb522fu-loom10):

```
printf '#define CAMERA_COMPILE_TIME "%s"\n#define CAMERA_COMPILE_HOST "y900"\n#define CAMERA_CC_VERSION "clang"\n' "$(date -u +%FT%TZ)" > y900/ipe/cam_generated_h
make -C "$KOUT" ARCH=arm64 LLVM=1 M="$KROOT/y900/ipe" \
  CAMERA_KERNEL_ROOT="$KROOT/y900/ipe" CAMERA_ARCH=qcs9100 \
  KCFLAGS="-Wno-error=format-truncation" -j$(nproc) modules
make -C "$KOUT" ARCH=arm64 LLVM=1 M="$KROOT/y900/ipe/cam-ovl" -j$(nproc) modules
```

Host build check (out-rear):
- `cam_ovl.ko` sha256 `80dba6a93e594e9539f535f8c2486fcd2c5fd286c2f451bbf6ee4dfcb201812b`
  (identical to trace33 bundle).
- `camera_qcs9100.ko` built cleanly; vermagic `7.4.0-rc7-tb522fu-loom10 SMP preempt mod_unload aarch64`;
  sha256 `1bc2930228573edd3063843655e9ede6b75edff3e7b64cb4216d6990c5433950`
  (differs from trace33 `018d3903...` only by build path/time/build-id; source is
  the trace33 source tree).

Add to `y900/build-kernel.sh` before `depmod` (see `build-kernel-snippet.sh`):
install both modules into `"$lib/extra/"` so `modules.tar.gz` ships them with
the exact `uname -r`; `y900-ipe` (0.1.2+) prefers `/lib/modules/$(uname -r)/extra`
over its bundled trace33 module. ICP firmware `CAMERA_ICP.*` is proprietary and
remains supplied by `y900-ipe-3a` (or install to `/lib/firmware` from a private
input directory during release build; not stored in this bundle).

Also add Kconfig/DT? No kernel config change is required; `cam_ovl` applies the
pcoff overlay at insmod time (same runtime opt-in path as trace33). Keep
`y900/ipe` out of the default in-tree build; it is only built explicitly by the
snippet so normal kernel boot is unaffected.


## Route D Phase 1 (static DT, 2026-12-26)

`sm8750-lenovo-y900-camera-ipe.dtsi` is now included statically by
`sm8750-lenovo-y900-acm.dts`; `cam_ovl.ko` is retired and not built by
`y900/build-kernel.sh`.  `build-kernel.sh` installs only
`camera_qcs9100.ko` into `extra/`.

- DT provides `cam_req_mgr`/`cam_sync`/`cam_smmu`/`cam_cpas`/`cam_icp0`/
  `cam_icp0_hw`/`cam_ipe0`, with `qcom,nrt-only-qchannel` on `cam_cpas` and
  disabled Phase 4 placeholders for `cam_icp1`/`cam_ofe`.
- Driver fixes: CPAS TITAN980 skips RT qchannel when
  `qcom,nrt-only-qchannel`; shared CAMNOC AXI clock floor 200 MHz; IPCLite TOC
  magic check/preserve; OFE genpd hwmode handling; `y900_ipe_poll` default 0.
- Companion files: `y900/camera/90-y900-cam-icp.rules` (hide control V4L nodes
  from generic userspace discovery), `y900/camera/90-y900-cam-icp.conf`
  (`options camera_qcs9100 skip_boot_icp_pc=1 y900_ipe_poll=0
  y900_ipe_reset_init=0`).
- Firmware must be installed at
  `/lib/firmware/qcom/sm8750/lenovo/tb522fu/CAMERA_ICP.*`; private firmware is
  not stored in the public tree (`Y900_CAMERA_ICP_INPUTS` optional staging in
  `build-kernel.sh`).
- Verification: `uart`/`camera-ipe` host scripts under
  `private/build/tb522fu-loom7/cp91/camera-ipe-spike/` plus
  `y900/camera/check-ipe-phandles.sh`.
