#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$root/tests/board/d5-quality-contract.sh"
[[ ${#EXPECTED_FAIL_CELLS[@]} == 0 ]]
for operation in csc scale crop rotate; do
  for pair in 'NV12->NV16' 'NV16->NV12' 'BGR->NV12'; do
    cell="$operation:$pair"
    [[ $(d5_quality_verdict "$cell" 1) == PASS ]]
    if verdict=$(d5_quality_verdict "$cell" 0); then exit 1; fi
    [[ "$verdict" == FAIL ]]
  done
done
for operation in fit fit-sides fit-thin; do
  cell="$operation:NV12->NV12"
  [[ $(d5_quality_verdict "$cell" 1) == PASS ]]
  if verdict=$(d5_quality_verdict "$cell" 0); then exit 1; fi
  [[ "$verdict" == FAIL ]]
done
printf 'D24 verdict checks: PASS (15 positive and 15 below-threshold controls)\n'

print_fit_cell() {
  if [[ $1 == fit* ]]; then
    printf '%s %s->%s %sx%s\n' "$1" "$2" "$3" "$4" "$5"
  fi
}

# Compare the board's actual fit cases, not just their quality verdicts.
actual=$(d5_matrix print_fit_cell | LC_ALL=C sort)
diff -u - <(printf '%s\n' "$actual") <<'EXPECTED'
fit NV12->NV12 640x480
fit-sides NV12->NV12 1600x720
fit-thin NV12->NV12 1344x720
EXPECTED
printf 'D5 fit enumeration and dimensions: PASS\n'

# Dirty padding must not count. A single visible byte must count, even
# when only chroma changes, or only the first or second frame is affected.
sample=$(mktemp)
trap 'rm -f "$sample"' EXIT
for defect in clean top bottom left right short; do
  python3 - "$sample" "$defect" <<'PY'
import sys

pitch, rows = 480, 368
uv = pitch * rows
frame = bytearray([255]) * (uv * 3 // 2)
frame[:480 * 360] = bytes([16]) * (480 * 360)
frame[uv:uv + 480 * 180] = bytes([128]) * (480 * 180)
for row in range(44, 314):
    frame[row * pitch + 32:row * pitch + 448] = bytes([235]) * 416
data = frame * 2
defect = sys.argv[2]
offsets = {"top": uv + 56, "bottom": len(frame) + 334 * pitch,
           "left": 44 * pitch + 31, "right": uv + 156 * pitch + 448}
if defect == "short":
    data.pop()
elif defect in offsets:
    data[offsets[defect]] = 0
with open(sys.argv[1], "wb") as output:
    output.write(data)
PY
  if d5_check_bars "$sample" 480 360 32 44 416 270 2; then
    [[ $defect == clean ]]
  else
    [[ $defect != clean ]]
  fi
done
