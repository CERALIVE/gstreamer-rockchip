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
