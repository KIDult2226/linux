#!/usr/bin/bash
# Restore the pre-deploy drop-ins/options/modules/firmware and clear early binds.
set -euo pipefail
umask 077
[[ $EUID == 0 ]] || { echo "rollback-stock must run as root" >&2; exit 2; }
backup=${1:?usage: rollback-stock.sh /var/lib/tb522fu/vi-stock-backup-<timestamp>}
REL=7.4.0-rc7-tb522fu-loom10
[[ -d $backup/usr && -d $backup/dropins && -d $backup/modprobe.d ]] || { echo "invalid backup: $backup" >&2; exit 3; }
(cd "$backup" && sha256sum --strict -c baseline.sha256 >/dev/null)
# Best-effort clear of per-boot bind mounts; a reboot is still required to
# unload any custom modules already loaded.
for target in \
  "/usr/lib/modules/$REL/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko" \
  "/usr/lib/modules/$REL/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko" \
  "/usr/lib/modules/$REL/kernel/sound/soc/qcom/snd-soc-sc8280xp.ko" \
  "/usr/lib/modules/$REL/kernel/sound/soc/codecs/snd-soc-aw88461.ko" \
  "/usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin" \
  "/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin" \
  "/run/modprobe.d/60-tb522fu-stock.conf"; do
    if awk -v t="$target" '$2==t {found=1} END {exit !found}' /proc/mounts; then
        umount -n -- "$target" 2>/dev/null || true
    fi
done
unitdir=/etc/systemd/system/tb522fu-module-index.service.d
rm -rf "$unitdir"
cp -a "$backup/dropins" "$unitdir"
rm -f /etc/modprobe.d/80-tb522fu-guarded.conf /etc/modprobe.d/80-tb522fu-stock.conf
cp -a "$backup/modprobe.d"/. /etc/modprobe.d/
rm -f /run/modprobe.d/60-tb522fu-stock.conf /run/tb522fu-audio-pre-coldplug.ok
while IFS= read -r -d '' rel; do
    install -d -m 700 "$(dirname "/$rel")"
    cp -a "$backup/$rel" "/$rel"
done < <(cd "$backup" && find usr -type f -print0)
depmod -a "$REL"
echo "ROLLBACK_STAGED backup=$backup"
echo "Reboot to return to the baseline module/topology set; verify baseline hashes afterward."
