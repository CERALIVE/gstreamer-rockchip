#!/usr/bin/env bash
# D24: only measured chroma-quality limits, never pipeline/submission errors.
EXPECTED_FAIL_CELLS=()

# Raw NV12 from the converter's 16-aligned pool. Check the complete visible
# margins, not padding, and include UV: a green patch can have black luma.
# Arguments: file, canvas W H, expected picture X Y W H, minimum frame count.
d5_check_bars() {
  python3 - "$@" <<'PY'
import sys

width, height, x, y, w, h, minimum = map(int, sys.argv[2:])
pitch, rows = (width + 15) & ~15, (height + 15) & ~15
size = pitch * rows * 3 // 2
if (minimum < 1 or min(w, h) <= 0 or min(x, y) < 0 or
        x + w > width or y + h > height or (width | height | x | y | w | h) & 1):
    sys.exit("invalid NV12 fixture")

frames = 0
bad = {}
with open(sys.argv[1], "rb") as source:
    while frame := source.read(size):
        if len(frame) != size:
            sys.exit("truncated NV12 frame")
        for plane, base, step, black in (("Y", 0, 1, 16), ("UV", pitch * rows, 2, 128)):
            for row in range(height // step):
                offset = base + row * pitch
                if row < y // step:
                    spans = (("top", 0, width),)
                elif row >= (y + h) // step:
                    spans = (("bottom", 0, width),)
                else:
                    spans = (("left", 0, x), ("right", x + w, width))
                for side, start, end in spans:
                    data = frame[offset + start:offset + end]
                    if data and data.count(black) != len(data):
                        col = start + next(i for i, value in enumerate(data) if value != black)
                        bad.setdefault((side, plane), (frames, row, col, frame[offset + col]))
        if max(frame[y * pitch + x:y * pitch + x + w]) <= 16:
            sys.exit(f"missing test pattern at frame {frames}")
        frames += 1
if frames < minimum:
    sys.exit(f"only {frames} frames, expected at least {minimum}")
print(f"{width}x{height} frames={frames} bar errors (frame,row,byte,value): {bad}")
sys.exit(int(bool(bad)))
PY
}

d5_matrix() {
  local visit=$1 operation pair result=0
  for operation in csc scale crop rotate; do
    for pair in NV12:NV16 NV16:NV12 BGR:NV12; do
      "$visit" "$operation" "${pair%%:*}" "${pair##*:}" || result=1
    done
  done
  # 60 rows, 160 columns or 32 columns per side. Thin bars need a rotated canvas.
  "$visit" fit NV12 NV12 640 480 0 60 640 360 || result=1
  "$visit" fit-sides NV12 NV12 1600 720 160 0 1280 720 || result=1
  "$visit" fit-thin NV12 NV12 1344 720 32 0 1280 720 || result=1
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
