#!/usr/bin/bash
# Restore the pre-deploy modules/firmware/options/drop-ins captured by deploy-guarded.sh.
set -euo pipefail
umask 077
[[ $EUID == 0 ]] || { echo "rollback-stock must run as root" >&2; exit 2; }
backup=${1:?usage: rollback-stock.sh /var/lib/tb522fu/vi-stock-backup-<timestamp>}
REL=7.4.0-rc7-tb522fu-loom10
[[ -d $backup/usr && -d $backup/dropins && -d $backup/modprobe.d ]] || { echo "invalid backup: $backup" >&2; exit 3; }
(cd "$backup" && sha256sum --strict -c baseline.sha256 >/dev/null)
unitdir=/etc/systemd/system/tb522fu-module-index.service.d
rm -rf "$unitdir"
cp -a "$backup/dropins" "$unitdir"
rm -f /etc/modprobe.d/80-tb522fu-guarded.conf /etc/modprobe.d/80-tb522fu-stock.conf
cp -a "$backup/modprobe.d"/. /etc/modprobe.d/
while IFS= read -r -d '' rel; do
    install -d -m 700 "$(dirname "/$rel")"
    cp -a "$backup/$rel" "/$rel"
done < <(cd "$backup" && find usr -type f -print0)
depmod -a "$REL"
echo "ROLLBACK_STAGED backup=$backup"
echo "Reboot to return to the baseline module/topology set; verify baseline hashes afterward."
