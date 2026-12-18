#!/usr/bin/bash
# TB522FU loom10 guarded pre-coldplug deployment. Run only in an authorized reboot window.
set -euo pipefail
umask 077
PKG=$(cd "$(dirname "$(realpath "$0")")/.." && pwd)
REL=7.4.0-rc7-tb522fu-loom10
if [[ ${1:-} == --dry-run ]]; then
    cat <<EOF
DRY-RUN deploy-guarded (no board changes):
  package=$PKG
  target release=$REL
  backup=/var/lib/tb522fu/vi-stock-backup-<timestamp>
  stage=/var/lib/tb522fu/vi-stock-<timestamp>
  replace modules: snd-q6apm.ko q6apm-dai.ko snd-soc-sc8280xp.ko snd-soc-aw88461.ko
  replace firmware: TB522FU-skt-tplg.bin(2333dcb8...) aw88461_acf.bin
  disable old drop-ins: 60-audio-daily.conf 80-vi-daily.conf
  add drop-in: 90-vi-stock.conf (insmod staged tb522fu_vi.ko)
  add modprobe option: /etc/modprobe.d/80-tb522fu-guarded.conf
  run depmod -a $REL; no reboot in script
EOF
    exit 0
fi
[[ $EUID == 0 ]] || { echo "deploy-guarded must run as root" >&2; exit 2; }
[[ -f /etc/y900-arch-root ]] && grep -qx board=lenovo-tb522fu /etc/y900-arch-root
[[ $(uname -r) == "$REL" ]] || { echo "unexpected kernel: $(uname -r)" >&2; exit 3; }
(cd "$PKG" && sha256sum --strict -c SHA256SUMS >/dev/null)
for p in /proc/asound/card0/pcm0p/sub0/status /proc/asound/card0/pcm2c/sub0/status; do
    if [[ -r $p && $(< "$p") != closed ]]; then
        echo "audio PCM is not closed: $p" >&2; exit 4
    fi
done
if command -v pactl >/dev/null 2>&1; then
    if [[ -n "$(pactl list short sink-inputs 2>/dev/null)$(pactl list short source-outputs 2>/dev/null)" ]]; then
        echo "active PulseAudio/PipeWire stream present; refusing" >&2; exit 5
    fi
fi
[[ ! -e /var/lib/pacman/db.lck && ! -e /run/tb522fu-trial ]] || { echo "pacman lock or audio trial marker present" >&2; exit 6; }

unitdir=/etc/systemd/system/tb522fu-module-index.service.d
ts=$(date +%Y%m%d-%H%M%S)
backup=/var/lib/tb522fu/vi-stock-backup-$ts
stage=/var/lib/tb522fu/vi-stock-$ts
install -d -m 700 "$backup" "$stage" "$stage/kernel"
cp -a "$unitdir" "$backup/dropins"
cp -a /etc/modprobe.d "$backup/modprobe.d"
mods=(
  "/usr/lib/modules/$REL/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko"
  "/usr/lib/modules/$REL/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko"
  "/usr/lib/modules/$REL/kernel/sound/soc/qcom/snd-soc-sc8280xp.ko"
  "/usr/lib/modules/$REL/kernel/sound/soc/codecs/snd-soc-aw88461.ko"
)
fw=(
  "/usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin"
  "/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin"
)
for f in "${mods[@]}" "${fw[@]}"; do
    [[ -e $f ]] || { echo "missing baseline target: $f" >&2; exit 7; }
    install -d -m 700 "$backup$(dirname "$f")"
    cp -a "$f" "$backup$f"
done
(cd "$backup" && find usr -type f -print0 | sort -z | xargs -0 sha256sum > baseline.sha256)

# Keep the conservative volume-only main firmware for the first guarded boot.
install -m 600 "$PKG/kernel/tb522fu_vi.ko" "$stage/kernel/tb522fu_vi.ko"
install -m 644 "$PKG/kernel/snd-q6apm.ko" "${mods[0]}"
install -m 644 "$PKG/kernel/q6apm-dai.ko" "${mods[1]}"
install -m 644 "$PKG/kernel/snd-soc-sc8280xp.ko" "${mods[2]}"
install -m 644 "$PKG/kernel/snd-soc-aw88461.ko" "${mods[3]}"
install -m 644 "$PKG/firmware/TB522FU-skt-tplg.bin" "${fw[0]}"
install -m 644 "$PKG/firmware/aw88461_acf.bin" "${fw[1]}"
install -m 644 "$PKG/modprobe.d/80-tb522fu-guarded.conf" /etc/modprobe.d/80-tb522fu-guarded.conf
rm -f /etc/modprobe.d/80-tb522fu-stock.conf
for f in 60-audio-daily.conf 80-vi-daily.conf; do
    if [[ -e "$unitdir/$f" ]]; then
        mv "$unitdir/$f" "$backup/dropins-removed-$f"
    fi
done
insmod_bin=$(command -v insmod || true)
[[ -n $insmod_bin ]] || { echo "insmod not found" >&2; exit 8; }
printf '[Service]\nExecStartPost=-%s %s\n' "$insmod_bin" "$stage/kernel/tb522fu_vi.ko" > "$unitdir/90-vi-stock.conf"
chmod 644 "$unitdir/90-vi-stock.conf"
depmod -a "$REL"
if command -v systemd-analyze >/dev/null 2>&1; then
    systemd-analyze verify --man=no tb522fu-module-index.service || true
fi
printf 'backup=%s\nstage=%s\nkernel=%s\n' "$backup" "$stage" "$REL" > "$stage/RECEIPT"
echo "DEPLOY_STAGED backup=$backup stage=$stage"
echo "Next: reboot in the authorized window, then run scripts/board-verify.sh and rollback with scripts/rollback-stock.sh $backup if needed."
