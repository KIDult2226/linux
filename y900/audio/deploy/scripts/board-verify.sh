#!/usr/bin/env bash
# Read-only post-deploy checks for the TB522FU stock-LL loom10 package.
set -euo pipefail
pkg=${1:-$(cd "$(dirname "$(realpath "$0")")/.." && pwd)}
rel=7.4.0-rc7-tb522fu-loom10
fail=0
say() { printf '%s\n' "$*"; }
ck() { if "$@"; then say "PASS $*"; else say "FAIL $*"; fail=1; fi; }

ck bash -c 'grep -qx board=lenovo-tb522fu /etc/y900-arch-root 2>/dev/null || grep -qx lenovo-tb522fu /etc/tb522fu/board 2>/dev/null'
ck test "$(uname -r)" = "$rel"
for m in snd-q6apm q6apm-dai snd-soc-aw88461 snd-soc-sc8280xp tb522fu_vi; do
  p=$(modinfo -n "$m" 2>/dev/null || true)
  if [ "$m" = tb522fu_vi ]; then p="$pkg/kernel/tb522fu_vi.ko"; fi
  ck test -n "$p"
  [ -n "$p" ] || continue
  ck bash -c "[[ \$(modinfo -F vermagic '$p') == '$rel SMP preempt mod_unload aarch64' ]]"
  say "  $m: $(modinfo -F name -F depends -F parm "$p" 2>/dev/null | tr '\n' ' ')"
done
ck bash -c "[[ -e /proc/device-tree/sound/vi-feedback-dai-link || -e /sys/firmware/devicetree/base/sound/vi-feedback-dai-link ]]"
ck bash -c "lsmod | awk '\$1==\"tb522fu_vi\"{found=1} END{exit !found}'"
ck bash -c "[[ \$(cat /sys/module/snd_q6apm/parameters/iir_mbdrc_enable 2>/dev/null) == N ]]"
ck bash -c "[[ \$(cat /sys/module/q6apm_dai/parameters/pcm_bound 2>/dev/null) == Y ]]"
ck bash -c "[[ \$(cat /sys/module/snd_soc_aw88461/parameters/monitor 2>/dev/null) == Y ]]"
ck bash -c "grep -q 'TB522FU' /proc/asound/cards 2>/dev/null"
ck bash -c "[[ \$(sha256sum /usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin | cut -d' ' -f1) == \$(sha256sum '$pkg/firmware/TB522FU-skt-tplg.bin' | cut -d' ' -f1) ]]"
ck bash -c "[[ \$(sha256sum /usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin | cut -d' ' -f1) == \$(sha256sum '$pkg/firmware/aw88461_acf.bin' | cut -d' ' -f1) ]]"
ck bash -c "grep -q 'MBDRC graph=40 iid=0x4017 enabled=0 rc=0' <(journalctl -k -b --no-pager 2>/dev/null || dmesg 2>/dev/null)"
ck bash -c "grep -q 'SKTune graph=40 iid=0x6103 bytes=11120 rc=0' <(journalctl -k -b --no-pager 2>/dev/null || dmesg 2>/dev/null)"
ck bash -c "grep -q 'AW pair configured bytes=32712 rc=0' <(journalctl -k -b --no-pager 2>/dev/null || dmesg 2>/dev/null)"
ck bash -c "! grep -q 'speaker preflight failed' <(journalctl -k -b --no-pager 2>/dev/null || dmesg 2>/dev/null)"
ck bash -c "! grep -qi 'monitor disabled after error' <(journalctl -k -b --no-pager 2>/dev/null || dmesg 2>/dev/null)"
say "NOTE: 本脚本只做静态/启动日志检查;低电平播放与六路反馈验收按 DEPLOY.md 人工确认。"
[ "$fail" = 0 ] && say RESULT=PASS || { say RESULT=FAIL; exit 1; }
