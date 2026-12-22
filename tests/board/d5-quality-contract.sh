#!/usr/bin/env bash
# D24: only measured chroma-quality limits, never pipeline/submission errors.
EXPECTED_FAIL_CELLS=()

d5_matrix() {
  local visit=$1 operation pair result=0
  for operation in csc scale crop rotate; do
    for pair in NV12:NV16 NV16:NV12 BGR:NV12; do
      "$visit" "$operation" "${pair%%:*}" "${pair##*:}" || result=1
    done
  done
  # 60 rows, 160 columns or 32 columns per side. Thin bars need a rotated canvas.
  "$visit" fit NV12 NV12 640 480 || result=1
  "$visit" fit-sides NV12 NV12 1600 720 || result=1
  "$visit" fit-thin NV12 NV12 1344 720 || result=1
  return "$result"
}

d5_quality_verdict() {
  local cell=$1 quality_pass=$2 known=0 expected
  for expected in "${EXPECTED_FAIL_CELLS[@]}"; do
    [[ "$cell" != "$expected" ]] || known=1
  done
  if [[ "$quality_pass" == 0 && "$known" == 1 ]]; then
    printf 'EXPECTED-FAIL\n'
  elif [[ "$quality_pass" == 1 && "$known" == 0 ]]; then
    printf 'PASS\n'
  else
    printf 'FAIL\n'
    return 1
  fi
}
