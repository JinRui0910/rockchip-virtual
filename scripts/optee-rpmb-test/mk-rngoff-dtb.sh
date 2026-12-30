#!/bin/sh
# Derive a test dtb with the RK3588 trng node disabled.
#
# The vendor rk_rng driver takes its clock from an SCMI clk
# (rk3588s.dtsi: rng@fe378000, clocks = <&scmi_clk ...>).  In the rehearsal
# the secure firmware has no SCMI clock server, so the hwrng kthread blocks
# forever in pm_runtime_resume -> clk_bulk_prepare_enable and the kernel
# reports RCU stalls every ~18s.  Disabling the node for a test boot removes
# that noise (verified: no more RCU stalls).
#
# usage: mk-rngoff-dtb.sh <board.dtb> <out-lean.dtb>   (run from rk3588-qemu/)
set -e
SRC=${1:?board dtb}
OUT=${2:?out dtb}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
dtc -I dtb -O dts -q "$SRC" > "$TMP/full.dts"
python3 - "$TMP/full.dts" <<'PY'
import re, sys
p = sys.argv[1]
s = open(p).read()
m = re.search(r'\b(rng@fe378000)\s*\{', s)
if not m:
    raise SystemExit("rng@fe378000 not found")
start = m.end() - 1
depth = 0
j = start
while j < len(s):
    if s[j] == '{':
        depth += 1
    elif s[j] == '}':
        depth -= 1
        if depth == 0:
            break
    j += 1
block = s[start:j + 1]
new = block.replace('status = "okay";', 'status = "disabled";', 1)
if new == block:
    new = block.replace('{', '{\n\t\tstatus = "disabled";', 1)
open(p, 'w').write(s[:start] + new + s[j + 1:])
PY
dtc -I dts -O dtb -q -o "$TMP/full-off.dtb" "$TMP/full.dts"
python3 scripts/mkdtblean.py "$TMP/full-off.dtb" "$OUT"
