#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Root-owned per-kernel bundle; never load from an unprivileged build tree.
set -euo pipefail
export LC_ALL=C PATH=/usr/bin
bundle=$(cd "$(dirname "$0")" && pwd)
cd "$bundle"
rel=$(cat kernel-release)
ko=./tb522fu-cdsp-enable.ko
dt=/proc/device-tree/soc@0/remoteproc@32300000
fw=/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu
[[ $EUID == 0 && $(cat /etc/tb522fu/board) == lenovo-tb522fu && $(uname -r) == "$rel" ]]
[[ $(stat -c %u:%a .) == 0:700 && -z $(cat /sys/module/firmware_class/parameters/path) ]]
sha256sum --strict --quiet -c modules.sha256
(cd "$fw"; sha256sum --strict --quiet -c "$bundle/fw.sha256")
[[ $(wc -l <"$bundle/fw.sha256") == 20 && -z $(find "$fw" -maxdepth 1 -name 'cdsp*' \( ! -user root -o -perm /022 -o -type l \) -print -quit) ]]
[[ $(modinfo -F vermagic "$ko") == "$(modinfo -F vermagic qcom_q6v5_pas)" ]]
[[ $(tr -d '\0' <"$dt/status") == disabled && ! -e $dt/firmware-name && ! -e /dev/fastrpc-cdsp ]]
[[ -d /sys/module/fastrpc && -c /dev/fastrpc-adsp-secure && -L /sys/bus/platform/devices/15000000.iommu/driver ]]
case ${1:-} in
    check)
        # Check returns -ECANCELED only after the in-kernel checks pass. Any
        # other insmod failure is an error, not a successful negative test.
        if msg=$(insmod "$ko" 2>&1); then exit 1; fi
        if [[ $msg != *'Operation canceled'* ]]; then echo "$msg" >&2; exit 1; fi
        [[ $(tr -d '\0' <"$dt/status") == disabled && ! -e $dt/firmware-name && ! -e /sys/module/tb522fu_cdsp_enable ]]
        echo 'Validated CDSP, unchanged and not loaded.' ;;
    enable)
        insmod "$ko" confirm=1
        cmp tb522fu-cdsp-enable.note /sys/module/tb522fu_cdsp_enable/notes/.note.gnu.build-id
        udevadm wait --timeout=12 /dev/fastrpc-cdsp
        [[ -c /dev/fastrpc-cdsp && -L /sys/bus/platform/devices/32300000.remoteproc/driver ]]
        echo 'CDSP endpoint ready for this boot.' ;;
    *) echo 'usage: cdsp-session.sh check|enable' >&2; exit 2 ;;
esac
