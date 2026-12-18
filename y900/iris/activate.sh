#!/bin/bash
# Enable SM8750 Iris on TB522FU with the patched in-tree qcom-iris module.
set -euo pipefail
[[ $(cat /etc/tb522fu/board) = lenovo-tb522fu ]]
REL=$(uname -r)
modprobe -a videocc_sm8750 videobuf2_dma_contig v4l2_mem2mem mdt_loader ubwc_config
modprobe qcom-iris
if [[ ! -d /sys/module/tb522fu_iris_enable ]]; then
	if ! modprobe tb522fu-iris-enable 2>/dev/null; then
		insmod "/lib/modules/$REL/extra/tb522fu-iris-enable.ko"
	fi
fi
codec=/sys/bus/platform/devices/aa00000.video-codec
for i in $(seq 1 20); do
	[[ -L $codec/iommu_group && -d $codec/video4linux ]] && break
	sleep 0.25
done
[[ $(basename "$(readlink "$codec/driver" 2>/dev/null || true)") = qcom-iris && -L $codec/iommu_group ]]
for type in decoder encoder; do
	entry=$(grep -lFx "qcom-iris-$type" "$codec"/video4linux/video*/name)
	udevadm wait --timeout=5 "/dev/$(basename "${entry%/name}")"
done
