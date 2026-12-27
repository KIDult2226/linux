#!/usr/bin/env bash
# Build Y900/TB522FU loom10 kernel + ABI-matched modules on GitHub Actions.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
OUT=${OUT:-$ROOT/artifacts}
INIT=/tmp/loom10-initramfs.cpio.gz
mkdir -p "$OUT"
rm -rf /tmp/loom10-empty
mkdir -p /tmp/loom10-empty
(cd /tmp/loom10-empty && find . -mindepth 1 -print0 | cpio --null -o --quiet -H newc | gzip -n) > "$INIT"

cp y900/loom10.config .config
scripts/config --file .config --set-str INITRAMFS_SOURCE "$INIT"
# Keep the device hardware paths, drop unrelated desktop/x86 drivers to keep CI fast.
scripts/config --file .config \
	--disable DRM_NOUVEAU --disable DRM_AMDGPU --disable DRM_I915 --disable DRM_XE \
	--disable DRM_RADEON --disable MLX4_CORE --disable MLX5_CORE \
	--disable IWLWIFI --disable IWLMVM --disable SND_HDA --disable SND_HDA_INTEL \
	--disable BTRFS_FS --disable XFS_FS --disable MEDIA_USB_SUPPORT
make ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 olddefconfig

while IFS= read -r req; do
	[[ "$req" == CONFIG_*=* ]] || continue
	grep -Fqx "$req" .config || { echo "Missing kernel requirement: $req" >&2; exit 1; }
done < y900/droidloom.fragment

REL=$(make -s ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 kernelrelease)
echo "Building $REL"

make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 qcom/sm8750-lenovo-y900-acm.dtb
make -k -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 vmlinux modules

stage=$(mktemp -d /tmp/loom10-stage.XXXXXX)
mkdir -p "$stage/usr/lib"
ln -s usr/lib "$stage/lib"
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 INSTALL_MOD_PATH="$stage" INSTALL_MOD_STRIP=1 modules_install
lib="$stage/usr/lib/modules/$REL"
[ -L "$lib/build" ] && unlink "$lib/build"

# Out-of-tree module dirs retain stale .o/.mod.o across config changes (e.g.
# CONFIG_TRACEPOINTS/FTRACE changing struct module size while vermagic stays
# identical), so always clean before building and verify this_module below.
for oot_dir in y900/sd y900/npu y900/iris y900/gaze y900/aon-cam y900/camera/rear-main y900/audio/vi; do
	make ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/$oot_dir" clean
done
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/sd" modules
install -Dm644 y900/sd/tb522fu_sd.ko "$lib/extra/tb522fu_sd.ko"
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/npu" modules
install -Dm644 y900/npu/tb522fu-cdsp-enable.ko "$lib/extra/tb522fu-cdsp-enable.ko"
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/iris" modules
install -Dm644 y900/iris/tb522fu-iris-enable.ko "$lib/extra/tb522fu-iris-enable.ko"
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/gaze" modules
install -Dm644 y900/gaze/tb522fu_gaze.ko "$lib/extra/tb522fu_gaze.ko"
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/aon-cam" modules
install -Dm644 y900/aon-cam/tb522fu_aon_cam.ko "$lib/extra/tb522fu_aon_cam.ko"
# Rear main OV13B10 sensor. Its DT graph is static in the board DTB, so the
# module only needs to bind before qcom_camss is asked to build the media graph.
# Keep CONFIG_VIDEO_OV13B10 disabled: the in-tree driver is ACPI-only and uses
# the same i2c driver name, while this board needs the TXD module below.
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/camera/rear-main" modules
install -Dm644 y900/camera/rear-main/tb522fu_rear_capture.ko "$lib/extra/tb522fu_rear_capture.ko"

# Optional TB522FU stock audio modules. Proprietary SP bank/RE blobs are
# private inputs and are not stored in this public tree. In-tree aw88461 and
# sc8280xp patches are already part of the normal modules target.
AUDIO_INPUTS=${Y900_AUDIO_INPUTS:-$ROOT/y900/audio/private}
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$ROOT/y900/audio/vi" modules
install -Dm644 y900/audio/vi/tb522fu_vi.ko "$lib/extra/tb522fu_vi.ko"
if [[ -f "$AUDIO_INPUTS/sp-bank.bin" && -f "$AUDIO_INPUTS/sp-re.bin" ]]; then
	audio_tmp=$(mktemp -d /tmp/loom10-audio.XXXXXX)
	cp -a y900/audio "$audio_tmp/audio"
	find "$audio_tmp/audio/q6apm" -type f \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' -o -name '*.cmd' -o -name 'modules.order' -o -name 'Module.symvers' \) -delete
	cp "$AUDIO_INPUTS/sp-bank.bin" "$AUDIO_INPUTS/sp-re.bin" "$audio_tmp/audio/q6apm/"
	make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 M="$audio_tmp/audio/q6apm" modules
	install -Dm644 "$audio_tmp/audio/q6apm/snd-q6apm.ko" "$lib/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko"
	install -Dm644 "$audio_tmp/audio/q6apm/q6apm-dai.ko" "$lib/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko"
	rm -rf "$audio_tmp"
	echo "Y900 audio: installed q6apm/vi modules"
else
	echo "Y900 audio: private sp-bank.bin/sp-re.bin missing at $AUDIO_INPUTS; keeping in-tree q6apm"
fi

# Y900 IPE downstream camera driver (rebuilt with the kernel release so the
# module vermagic always matches uname -r).  Route D Phase 1 uses the static DT
# include sm8750-lenovo-y900-camera-ipe.dtsi; cam_ovl is retired.
find "$ROOT/y900/ipe" -type f \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' -o -name '*.cmd' -o -name 'modules.order' -o -name 'Module.symvers' \) -delete
printf '#define CAMERA_COMPILE_TIME "%s"\n#define CAMERA_COMPILE_HOST "y900"\n#define CAMERA_CC_VERSION "clang"\n' "$(date -u +%FT%TZ)" > y900/ipe/cam_generated_h
make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 \
	M="$ROOT/y900/ipe" CAMERA_KERNEL_ROOT="$ROOT/y900/ipe" CAMERA_ARCH=qcs9100 \
	KCFLAGS="-Wno-error=format-truncation" modules
install -Dm644 y900/ipe/camera_qcs9100.ko "$lib/extra/camera_qcs9100.ko"

# Fail the build if any out-of-tree module has a mismatched struct module size.
ref_mod="$lib/kernel/drivers/media/platform/qcom/jpeg/qcom-jenc.ko"
readelf_bin=$(command -v llvm-readelf || command -v readelf)
ref_sz=$("$readelf_bin" -SW "$ref_mod" | awk '{for(i=1;i<=NF;i++) if($i==".gnu.linkonce.this_module" && !s) s=$(i+4)} END{print s}')
[[ -n "$ref_sz" ]] || { echo "ERROR: cannot read this_module size from $ref_mod" >&2; exit 1; }
echo "Verifying .gnu.linkonce.this_module == 0x$ref_sz across all extra/out-of-tree modules..."
for ko in "$lib"/extra/*.ko "$lib/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko" "$lib/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko"; do
	[[ -f "$ko" ]] || continue
	sz=$("$readelf_bin" -SW "$ko" | awk '{for(i=1;i<=NF;i++) if($i==".gnu.linkonce.this_module" && !s) s=$(i+4)} END{print s}')
	if [[ "$sz" != "$ref_sz" ]]; then
		echo "ABI MISMATCH: $ko has this_module=0x${sz:-none} != kernel 0x$ref_sz" >&2
		exit 1
	fi
done

if command -v depmod >/dev/null; then
	depmod -b "$stage" -ae -F System.map "$REL"
fi

( cd "$stage"; tar --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 -cf - usr/lib/modules | gzip -n > "$OUT/modules.tar.gz" )
python3 y900/initramfs-early-gpucc.py --ref y900/arch-initramfs-final.cpio.gz --out /tmp/loom10-initramfs-base.cpio.gz
if [[ -n ${Y900_ROOT_ID_FILE:-} ]]; then
	python3 y900/mkinitramfs.py --ref /tmp/loom10-initramfs-base.cpio.gz --modules "$OUT/modules.tar.gz" \
		--out "$INIT" --root-id-file "$Y900_ROOT_ID_FILE"
elif [[ ${Y900_PORTABLE_ROOT_ID:-1} != 0 ]]; then
	portable_root_id=$(mktemp /tmp/y900-root-id.XXXXXX)
	printf 'portable\n' > "$portable_root_id"
	python3 y900/mkinitramfs.py --ref /tmp/loom10-initramfs-base.cpio.gz --modules "$OUT/modules.tar.gz" \
		--out "$INIT" --root-id-file "$portable_root_id"
	rm -f "$portable_root_id"
else
	python3 y900/mkinitramfs.py --ref /tmp/loom10-initramfs-base.cpio.gz --modules "$OUT/modules.tar.gz" --out "$INIT"
fi

make -j"$(nproc)" ARCH=arm64 LLVM=1 LOCALVERSION=-loom10 Image Image.gz
cp arch/arm64/boot/Image arch/arm64/boot/Image.gz "$OUT/"
cp .config Module.symvers System.map "$OUT/"
cp arch/arm64/boot/dts/qcom/sm8750-lenovo-y900-acm.dtb "$OUT/"
cp "$INIT" "$OUT/initramfs.cpio.gz"
cp y900/npu/tb522fu-cdsp-enable.ko "$OUT/"
llvm-objcopy --dump-section .note.gnu.build-id="$OUT/tb522fu-cdsp-enable.note" y900/npu/tb522fu-cdsp-enable.ko
cp y900/iris/tb522fu-iris-enable.ko "$OUT/"
llvm-objcopy --dump-section .note.gnu.build-id="$OUT/tb522fu-iris-enable.note" y900/iris/tb522fu-iris-enable.ko
cp y900/gaze/tb522fu_gaze.ko "$OUT/"
cp y900/aon-cam/tb522fu_aon_cam.ko y900/aon-cam/tb522fu-aon-cam.service \
	y900/aon-cam/tb522fu-gaze-awake y900/aon-cam/70-tb522fu-aon-cam.rules "$OUT/"
cp y900/camera/rear-main/tb522fu_rear_capture.ko "$OUT/"
cp y900/npu/cdsp-session.sh y900/npu/fw.sha256 y900/npu/activate \
	y900/npu/activate.template y900/npu/install-npu-bundle.sh "$OUT/"
cp y900/iris/activate.sh "$OUT/activate-iris.sh"
cp y900/iris/tb522fu-iris-loom10.service "$OUT/"
cp y900/camera/tb522fu-camera-loom10.service "$OUT/"
cp y900/camera/60-persistent-v4l.rules y900/camera/71-y900-cam-icp-no-uaccess.rules \
	y900/camera/90-y900-cam-icp.rules y900/camera/90-y900-cam-icp.conf "$OUT/"
# Top-level firmware asset (standard /usr/lib/firmware/qcom/sm8750/lenovo/tb522fu
# layout).  publish-host-kernel-release.sh only uploads top-level regular files.
if [[ -n ${Y900_CAMERA_ICP_INPUTS:-} && -d $Y900_CAMERA_ICP_INPUTS ]]; then
	fw_stage=$(mktemp -d /tmp/y900-cam-icp-fw.XXXXXX)
	install -d "$fw_stage/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu"
	install -m644 "$Y900_CAMERA_ICP_INPUTS"/CAMERA_ICP.* \
		"$Y900_CAMERA_ICP_INPUTS"/CAMERA_ICP_1.* \
		"$fw_stage/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/"
	tar --zstd --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 \
		-C "$fw_stage" -cf "$OUT/y900-camera-icp-fw.tar.zst" \
		usr/lib/firmware/qcom/sm8750/lenovo/tb522fu
	rm -rf "$fw_stage"
fi
cp y900/pm3/y900-pm3-read-pon y900/pm3/y900-pm3-pon.service "$OUT/"
fw_sum_args=()
[[ -f "$OUT/y900-camera-icp-fw.tar.zst" ]] && fw_sum_args+=(y900-camera-icp-fw.tar.zst)
( cd "$OUT"; sha256sum Image Image.gz .config initramfs.cpio.gz modules.tar.gz \
	Module.symvers System.map sm8750-lenovo-y900-acm.dtb \
	tb522fu-cdsp-enable.ko tb522fu-cdsp-enable.note \
	tb522fu-iris-enable.ko tb522fu-iris-enable.note tb522fu_gaze.ko \
	tb522fu_aon_cam.ko tb522fu-aon-cam.service tb522fu-gaze-awake \
	tb522fu_rear_capture.ko \
	70-tb522fu-aon-cam.rules \
	60-persistent-v4l.rules \
	71-y900-cam-icp-no-uaccess.rules \
	90-y900-cam-icp.rules 90-y900-cam-icp.conf \
	cdsp-session.sh fw.sha256 activate activate.template install-npu-bundle.sh \
	activate-iris.sh tb522fu-iris-loom10.service tb522fu-camera-loom10.service \
	y900-pm3-read-pon y900-pm3-pon.service "${fw_sum_args[@]}" > SHA256SUMS; ls -lh; sha256sum -c SHA256SUMS )
