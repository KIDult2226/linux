#!/usr/bin/bash
# Early boot override before systemd-modules-load/udev: bind-mount the staged
# custom modules, firmware, and modprobe options over the baseline restored by
# initramfs, then load the current-DTB VI overlay before the sound card binds.
set -euo pipefail
umask 077
STAGE=$(cd "$(dirname "$(realpath "$0")")" && pwd)
REL=7.4.0-rc7-tb522fu-loom10
BOOT=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null || true)
MARK=/run/tb522fu-audio-pre-coldplug.ok
LOG=/run/tb522fu-audio-pre-coldplug.log
mkdir -p /run
log() { printf '%s %s\n' "$(date -u +%FT%TZ)" "$*" >> "$LOG"; }
if [[ -e "$MARK" ]]; then
    log "idempotent: marker present ($MARK)"
    exit 0
fi
log "start boot=$BOOT stage=$STAGE"
[[ -f /etc/y900-arch-root ]] && grep -qx board=lenovo-tb522fu /etc/y900-arch-root
[[ $(uname -r) == "$REL" ]]
[[ -f "$STAGE/manifest.sha256" ]]
(cd "$STAGE" && sha256sum --strict -c manifest.sha256 >/dev/null)
# Refuse to run after the sound card or a previous VI overlay is bound.
if [[ -e /sys/bus/platform/devices/sound/driver || -e /proc/device-tree/sound/vi-feedback-dai-link ]]; then
    log "refuse: sound driver or VI link already present"
    exit 4
fi
for m in snd_soc_sc8280xp snd_soc_aw88461 snd_q6apm q6apm_dai q6apm_lpass_dais; do
    if [[ -e /sys/module/$m ]]; then
        log "refuse: module $m already loaded"
        exit 4
    fi
done

mounted=()
undo() {
    local j
    for ((j=${#mounted[@]}-1; j>=0; --j)); do
        umount -n -- "${mounted[j]}" 2>/dev/null || true
    done
}
trap 'rc=$?; if (( rc )); then log "FAILED rc=$rc"; undo; fi' EXIT
is_mounted() {
    awk -v t="$1" '$2==t {found=1} END {exit !found}' /proc/mounts
}
bind_ro() {
    local src=$1 dst=$2
    [[ -f "$src" && -e "$dst" ]]
    if is_mounted "$dst"; then
        log "already mounted $dst"
        return 0
    fi
    mount -n --bind "$src" "$dst"
    mounted+=("$dst")
    mount -n -o remount,bind,ro "$dst"
    [[ "$dst" -ef "$src" ]]
    log "mounted $dst <- $src"
}

MODDIR="/usr/lib/modules/$REL/kernel/sound/soc"
bind_ro "$STAGE/kernel/snd-q6apm.ko" "$MODDIR/qcom/qdsp6/snd-q6apm.ko"
bind_ro "$STAGE/kernel/q6apm-dai.ko" "$MODDIR/qcom/qdsp6/q6apm-dai.ko"
bind_ro "$STAGE/kernel/snd-soc-sc8280xp.ko" "$MODDIR/qcom/snd-soc-sc8280xp.ko"
bind_ro "$STAGE/kernel/snd-soc-aw88461.ko" "$MODDIR/codecs/snd-soc-aw88461.ko"
bind_ro "$STAGE/firmware/TB522FU-skt-tplg.bin" "/usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin"
bind_ro "$STAGE/firmware/aw88461_acf.bin" "/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin"
# Modprobe reads /run/modprobe.d before /etc/modprobe.d. Keep the persistent
# rootfs options untouched and bind the guarded options only for this boot.
install -d -m 755 /run/modprobe.d
OPT_TARGET=/run/modprobe.d/60-tb522fu-stock.conf
: > "$OPT_TARGET"
chmod 644 "$OPT_TARGET"
bind_ro "$STAGE/options/80-tb522fu-guarded.conf" "$OPT_TARGET"

for pair in \
  "snd_q6apm:$MODDIR/qcom/qdsp6/snd-q6apm.ko" \
  "q6apm_dai:$MODDIR/qcom/qdsp6/q6apm-dai.ko" \
  "snd_soc_sc8280xp:$MODDIR/qcom/snd-soc-sc8280xp.ko" \
  "snd_soc_aw88461:$MODDIR/codecs/snd-soc-aw88461.ko"; do
    m=${pair%%:*}; target=${pair#*:}
    p=$(modinfo -n "$m")
    [[ $(realpath -e "$p") == $(realpath -e "$target") ]]
    [[ $(modinfo -F vermagic "$p") == "$REL SMP preempt mod_unload aarch64" ]]
done
[[ $(modprobe -c | awk '$1=="options" && $2=="snd_q6apm"') == 'options snd_q6apm iir_mbdrc_enable=0' ]]
[[ $(modprobe -c | awk '$1=="options" && $2=="q6apm_dai"') == 'options q6apm_dai pcm_bound=1' ]]
[[ $(modprobe -c | awk '$1=="options" && $2=="snd_soc_aw88461"') == 'options snd_soc_aw88461 monitor=1' ]]
if ! lsmod | awk '$1=="tb522fu_vi"{found=1} END{exit !found}'; then
    insmod "$STAGE/kernel/tb522fu_vi.ko"
fi
[[ -e /proc/device-tree/sound/vi-feedback-dai-link ]]
printf 'boot=%s stage=%s result=ok\n' "$BOOT" "$STAGE" > "$MARK"
log "success marker=$MARK"
trap - EXIT
