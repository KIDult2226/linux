#!/usr/bin/env bash
# Compare every phandle in the baseline Y900 DTB with the rebuilt DTB.
# Route D Phase 1 adds static camera/IPE nodes and must not move any existing
# phandle (VI/audio overlays depend on 0xcf/0x152/0xc5/0xa6/0x408/0xd9/
# 0x400/0x401/0xd1/0x2c/0x2d staying put).
set -euo pipefail
base=${1:?baseline dtb}
new=${2:?new dtb}
base_dts=$(mktemp); new_dts=$(mktemp); trap 'rm -f "$base_dts" "$new_dts"' EXIT
dtc -I dtb -O dts -q "$base" > "$base_dts"
dtc -I dtb -O dts -q "$new"  > "$new_dts"
python3 - "$base_dts" "$new_dts" <<'PY'
import re, sys

def parse(path):
    text = open(path).read()
    stack = []
    out = {}
    for raw in text.splitlines():
        line = raw.strip()
        m = re.match(r'^([A-Za-z0-9,._@+\-]+|&[A-Za-z0-9_]+)\s*\{$', line)
        if m:
            stack.append(m.group(1))
            continue
        if line == '};':
            if stack:
                stack.pop()
            continue
        m = re.match(r'phandle\s*=\s*<([^>]+)>;', line)
        if m and stack:
            out['/' + '/'.join(stack)] = m.group(1).strip()
    return out

base = parse(sys.argv[1])
new = parse(sys.argv[2])
changed = [(k, v, new.get(k)) for k, v in base.items() if new.get(k) != v]
missing = [k for k in base if k not in new]
print(f"baseline phandles={len(base)} changed={len(changed)} missing={len(missing)}")
for k, v, got in changed[:20]:
    print(f"CHANGED {k}: {v} -> {got}")
for k in missing[:20]:
    print(f"MISSING {k}")
# Explicit checks called out by the camera/VI overlays.
critical = {
    '/soc@0/clock-controller@ade0000': '0xd1',
    '/soc@0/iommu@15000000': '0x2c',
    '/soc@0/clock-controller@100000': '0x2d',
}
for path, want in critical.items():
    got = new.get(path)
    print(f"CRITICAL {path}: {got} (want {want}) {'OK' if got == want else 'FAIL'}")
    if got != want:
        sys.exit(1)
wanted_vals = {'0xcf', '0x152', '0xc5', '0xa6', '0x408', '0xd9', '0x400', '0x401'}
have = set(new.values())
print('VI/audio phandle values preserved:', sorted(wanted_vals & have))
if not wanted_vals.issubset(have):
    print('MISSING values:', sorted(wanted_vals - have))
    sys.exit(1)
print('new nodes:', len([k for k in new if k not in base]))
if changed or missing:
    sys.exit(1)
PY
