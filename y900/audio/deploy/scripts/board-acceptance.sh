#!/usr/bin/bash
# Read-only acceptance checks; playback only with explicit --allow-play.
set -euo pipefail
allow_play=0
profile=guarded
for a in "$@"; do
    case $a in
        --allow-play) allow_play=1 ;;
        --profile=*) profile=${a#*=} ;;
        *) echo "usage: board-acceptance.sh [--allow-play] [--profile=guarded|stock]" >&2; exit 2 ;;
    esac
done
rel=7.4.0-rc7-tb522fu-loom10
fail=0
say() { printf '%s\n' "$*"; }
ck() { if "$@"; then say "PASS $*"; else say "FAIL $*"; fail=1; fi; }
[[ $EUID == 0 ]] || { echo "run as root" >&2; exit 2; }
ck test "$(uname -r)" = "$rel"
ck grep -qx board=lenovo-tb522fu /etc/y900-arch-root
ck test -e /proc/device-tree/sound/vi-feedback-dai-link
for m in snd_q6apm q6apm_dai snd_soc_aw88461 snd_soc_sc8280xp; do
    ck test "$(modinfo -F vermagic "$m" 2>/dev/null)" = "$rel SMP preempt mod_unload aarch64"
done
ck test -f /usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin
ck test "$(sha256sum /usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin | cut -d' ' -f1)" = c6bcf81236c6b6acf84763164cc27a5b0b416ac21098fdf76ad2c964f73a1db2
ck test "$(sha256sum /usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin | cut -d' ' -f1)" = 6cfebc681b481343c7b7505b1e956e7a3e1f1fefde57c8beec2e02ff4f3a5986
say "== modprobe options =="
modprobe -c | grep -E '^options (snd_q6apm|q6apm_dai|snd_soc_aw88461) ' || true
say "== boot audio log signatures =="
log=$(journalctl -k -b --no-pager 2>/dev/null || dmesg 2>/dev/null || true)
for pat in 'SKTune graph=40' 'AW pair configured' 'MBDRC graph=40'; do
    printf '%s\n' "$log" | grep -E "$pat" | tail -2 || true
done
printf '%s\n' "$log" | grep -E 'speaker preflight|monitor disabled after error|SP.*(fail|error)' | tail -10 || true
say "== feedback sysfs =="
fb=$(find /sys/bus/aprbus/devices -name aw_feedback -type f 2>/dev/null | head -1 || true)
if [[ -n $fb ]]; then cat "$fb"; else say "aw_feedback not found"; fi
say "== speaker controls =="
amixer -c TB522FU cget numid=54,iface=MIXER,name='Spkr0 Playback Volume' 2>/dev/null | tail -2 || true
if (( allow_play )); then
    say "== low-level playback (-30 dBFS, 1 s) =="
    wav=$(mktemp /tmp/y900-accept.XXXXXX.wav)
    python3 - "$wav" <<'PY'
import struct, sys, wave, math
p=sys.argv[1]; rate=48000; n=rate; amp=round(32767*10**(-30/20))
with wave.open(p,'wb') as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(rate)
    frames=bytearray()
    for i in range(n):
        s=round(amp*math.sin(2*math.pi*996*i/rate))
        frames += struct.pack('<hh', s, s)
    w.writeframes(frames)
PY
    trap 'rm -f "$wav"' EXIT
    if command -v pw-play >/dev/null 2>&1; then
        timeout 3s pw-play "$wav" || { say "FAIL pw-play"; fail=1; }
    elif command -v paplay >/dev/null 2>&1; then
        timeout 3s paplay "$wav" || { say "FAIL paplay"; fail=1; }
    else
        say "FAIL no pw-play/paplay"; fail=1
    fi
    if [[ -n $fb ]]; then cat "$fb"; fi
    printf '%s\n' "$(journalctl -k -b --no-pager 2>/dev/null | tail -80 || true)" | grep -E 'SKTune|MBDRC|AW pair|preflight|monitor|SP' | tail -30 || true
else
    say "playback skipped (use --allow-play only in an authorized audio window)"
fi
say "profile=$profile (guarded vs stock must be checked via modprobe options)"
[[ $fail == 0 ]] && say RESULT=PASS || { say RESULT=FAIL; exit 1; }
