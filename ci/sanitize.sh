#!/usr/bin/env bash
# Run from a fresh source checkout. The ordinary matrix still runs the
# shell contracts, whose external gst-inspect is not sanitizer-linked.
set -euo pipefail

# Converter stop waits and TSan child exits accumulate across Check forks.
# Bound serial groups separately without shortening either wait.
run_sanitized_test() {
  local mode=$1 name=$2 limit=$3 inventory group selected log executed
  local key=harness sanitizer=TSan
  local suite=rockchipmpp source=mpp_gstharness section=caps minimum=44 count=3
  local loop='' label=GstHarness
  shift 3
  local -a run=(timeout --kill-after=5 "$limit" "$@")
  # GLib exits successfully even when -p selects no tests.
  case "$mode:$name" in
    'asan:rkximage modifier mask') selected=/rkximage/mask ;;
    'asan:rkximage aspect ratio') selected=/rkximage/aspect ;;
  esac
  if [[ -n ${selected:-} ]]; then
    local status=0
    log=$("${run[@]}") || status=$?
    printf '%s\n' "$log"
    if ((status)); then return "$status"; fi
    jq -Rse --arg path "$selected" '
      split("\n") | map(select(test("^(#|TAP version [0-9]+$|$)") | not)) ==
        ["ok 1 " + $path, "1..1"]
    ' <<< "$log" > /dev/null || {
      echo "Expected exactly one passing $selected case" >&2
      return 1
    }
    return 0
  fi
  if [[ $name == 'rockchiprga rgaconvert negotiation and DMA-BUF transform' ]]; then
    key=rgaconvert
    if [[ $mode == asan ]]; then sanitizer=ASan; fi
    suite=rgaconvert source=rgaconvert section=element minimum=164 count=3 label=rgaconvert
    loop=test_error_fence_reclaims_quarantine_without_early_release
  elif [[ $mode == tsan && $name == 'rockchiprga rgacompositor layouts and DMA-BUF aggregation' ]]; then
    key=rgacompositor suite=rgacompositor source=rgacompositor section=element minimum=65 label=rgacompositor
  elif [[ $mode == tsan && $name == 'rockchipmpp enc-stall' ]]; then
    key=enc-stall suite=enc-stall source=enc-stall section=progress minimum=6 label=enc-stall count=2
  elif [[ $mode != tsan || $name != 'rockchipmpp GstHarness factories and caps' ]]; then
    "${run[@]}"
    return
  fi
  [[ ! -e $key.list && ! -e $key.executed ]] || { echo "Stale $key inventory" >&2; exit 1; }
  "${run[@]}" --list-tests > "$key.list"
  inventory=$(jq -Rse --arg suite "$suite" --arg source "${source//-/_}" \
    --argjson minimum "$minimum" --arg loop "$loop" '
    split("\n") |
    if .[-4] != "Running suite(s): \($suite)" or
       .[-3] != "100%: Checks: 0, Failures: 0, Errors: 0" or
       (.[-2] | test("^Check suite \($source) ran in [0-9]+[.][0-9]+s \\(tests failed: 0\\)$") | not) or
       .[-1] != ""
    then error("incomplete GstCheck listing") else .[:-4] end |
    if length < $minimum or length != (unique | length) or
       any(.[]; test("^Test: test_[A-Za-z0-9_]+$") | not)
    then error("missing, duplicate or malformed \($suite) cases")
    else map(ltrimstr("Test: ")) end |
    . as $names |
    if $suite == "rgaconvert" then
      # This case alone deliberately waits for two five-second stop deadlines.
      index("test_stop_escape_reaps_after_element_finalization") as $split |
      if $split == null or $split == 0 or
         .[$split-1] != "test_stop_retains_never_signalled_frame_past_error_deadline" or
         .[$split+1] != "test_stop_escape_keeps_inflight_submit_alive" or
         index($loop) <= $split
      then error("missing or misplaced rgaconvert stop or loop case")
      else [.[:$split], [.[$split]], .[$split+1:]] end
    elif $suite == "rgacompositor" then
      # Most compositor children spend a second in TSan at exit.
      [.[:22], .[22:44], .[44:]]
    elif $suite == "enc-stall" then
      # Separate the idle wait from the slow-peer and reset waits.
      if .[2] != "test_idle_then_temporary_silence" or .[3] != "test_slow_peer_is_not_chip_silence"
      then error("unexpected enc-stall split boundary")
      else [.[:3], .[3:]] end
    # Separate the slower encoder lifecycle cases from reset and EOS waits.
    else [.[:24], .[24:40], .[40:]] end |
    if add == $names then . else error("incomplete or reordered partition") end
  ' "$key.list") || exit 1

  for ((group=1; group<=count; group++)); do
    selected=$(jq -er --argjson group "$group" '.[$group-1] | select(length > 0) | join(",")' <<< "$inventory")
    log="$PWD/$key-$group.log"
    [[ ! -e $log ]] || { echo "Stale Check log: $log" >&2; exit 1; }
    echo "== $sanitizer $label group $group =="
    GST_CHECKS="$selected" CK_LOG_FILE_NAME="$log" "${run[@]}"
    # Check lists loop tests once but logs each iteration separately.
    executed=$(jq -Rse --arg selected "$selected" --arg loop "$loop" \
      --arg suite "$suite" --arg source "$source" --arg section "$section" '
      ($selected | split(",") | map(. + ":0", (select(. == $loop) + ":1"))) as $expected |
      split("\n") |
      (.[1:-3] | map(
        if test("^(?:[^:]+/)?\($source)[.]c:[0-9]+:P:\($section):test_[A-Za-z0-9_]+:[01]: Passed$")
        then split(":")[4:6] | join(":") else null end
      )) as $actual |
      select(.[0] == "Running suite \($suite)" and
        .[-3:] == ["Results for all suites run:",
          "100%: Checks: \($expected | length), Failures: 0, Errors: 0", ""] and
        $actual == $expected) | $actual | map(select(endswith(":0")) | rtrimstr(":0"))
    ' "$log") || {
      echo "Missing or unexpected $label results in group $group" >&2
      exit 1
    }
    printf '%s\n' "$executed" >> "$key.executed"
    cat "$log"
  done
  jq -se --argjson inventory "$inventory" '. == $inventory' \
    "$key.executed" > /dev/null || { echo "Incomplete $label coverage" >&2; exit 1; }
}

# The focused regression sources the same scheduler without building plugins.
if [[ ${BASH_SOURCE[0]} != "$0" ]]; then return; fi

case "${1:-}" in
  asan)
    sanitize=address,undefined
    rkximage=enabled
    export ASAN_OPTIONS=halt_on_error=1:detect_leaks=1:exitcode=65
    export LSAN_OPTIONS=exitcode=65
    export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1:exitcode=65
    ;;
  tsan)
    sanitize=thread
    rkximage=disabled
    workspace=${GITHUB_WORKSPACE:-$PWD}
    export TSAN_OPTIONS=halt_on_error=1:exitcode=66
    ;;
  *) echo 'usage: bash ci/sanitize.sh asan|tsan' >&2; exit 2 ;;
esac

build="$PWD/build-$1"
mkdir "$build" # Refuse an old Meson configuration or test inventory.
runtime=$(gcc -print-file-name="lib$1.so")
[[ -f "$runtime" ]] || { echo "Missing GCC runtime: $runtime" >&2; exit 1; }
export CC="${CC:-gcc}"
export CFLAGS="${CFLAGS:-} -fno-omit-frame-pointer -fno-sanitize-recover=all"
meson setup "$build" -Dbuildtype=debug -Db_ndebug=false \
  -Drkximage="$rkximage" -Dkmssrc=disabled -Drockchipmpp=enabled -Drga=enabled \
  -Dglib-asserts=enabled -Dgobject-cast-checks=enabled \
  -Db_sanitize="$sanitize"
meson compile -C "$build"

# Meson replaces LD_PRELOAD for mock tests. Use its registered commands
# and environments, but put GCC's runtime before the instrumented mock.
cd "$build"
glib=
if [[ $1 == tsan ]]; then
  # GLib's internal GMutex atomics order the pool-spawner queue. Stock
  # builds hide that handoff from TSan. Build only the matching core.
  version=$(pkg-config --modversion glib-2.0)
  [[ $version == 2.84.4 ]] || {
    echo "No verified TSan GLib source for $version; update version and checksum together" >&2
    exit 1
  }
  curl --fail --location --proto '=https' --max-time 60 --retry 3 --retry-delay 2 \
    -o glib.tar.xz \
    "https://download.gnome.org/sources/glib/2.84/glib-$version.tar.xz"
  echo '8a9ea10943c36fc117e253f80c91e477b673525ae45762942858aef57631bb90  glib.tar.xz' | sha256sum -c - || {
    echo "TSan GLib $version checksum mismatch; verify the source and update version and checksum together" >&2
    exit 1
  }
  tar xf glib.tar.xz
  meson setup glib-build "glib-$version" --wrap-mode=nodownload \
    -Dbuildtype=debug -Db_sanitize=thread -Dtests=false -Dinstalled_tests=false \
    -Dintrospection=disabled -Dman-pages=disabled -Ddocumentation=false \
    -Dnls=disabled -Dsysprof=disabled -Ddtrace=disabled -Dsystemtap=disabled
  ninja -C glib-build -j3 glib/libglib-2.0.so.0.8400.4
  glib="$build/glib-build/glib/libglib-2.0.so.0"
  bash "$workspace/ci/tsan-glib.test.sh" "$glib" "$version"
fi

jq -ce --arg mode "$1" '
  map(select(.name != "rockchipmpp plugin registration and properties" and
             .name != "rockchiprga d5 exact quality limits")) |
  if length < 15 or (unique_by(.name) | length) != length or
     ($mode == "asan" and (["rkximage modifier mask", "rkximage aspect ratio"] - map(.name) != [])) or
     ($mode == "tsan" and (map(select(.name == "rockchipmpp GstHarness factories and caps")) | length) != 1) or
     ($mode == "tsan" and (map(select(.name == "rockchipmpp enc-stall")) | length) != 1) or
     ($mode == "tsan" and (map(select(.name == "rockchiprga rgacompositor layouts and DMA-BUF aggregation")) | length) != 1) or
     (map(select(.name == "rockchiprga rgaconvert negotiation and DMA-BUF transform")) | length) != 1 or
     any(.[]; (.cmd[0] | startswith(env.PWD + "/") | not))
  then error("missing or unexpected C test command") else .[] end
' meson-info/intro-tests.json > c-tests.jsonl

unset GST_CHECKS GST_CHECKS_IGNORE MPP_DECODER_SEAM_ACCOUNTING_ONLY
export GST_REGISTRY_FORK=no
while IFS= read -r test; do
  name=$(jq -er '.name' <<< "$test")
  printf '== %s: %s ==\n' "$1" "$name"
  limit=$(jq -er '.timeout | select(. > 0)' <<< "$test")
  jq --raw-output0 '.cmd[]' <<< "$test" > command.args
  jq --raw-output0 --arg runtime "$runtime" --arg glib "$glib" '
    .env | .LD_PRELOAD = ($runtime + (if .LD_PRELOAD then ":" + .LD_PRELOAD else "" end)) |
    if $glib != "" then .LD_PRELOAD += ":" + $glib else . end |
    to_entries[] | "\(.key)=\(.value)"
  ' <<< "$test" > test.env
  mapfile -d '' -t cmd < command.args
  mapfile -d '' -t vars < test.env
  export GST_REGISTRY_1_0="$build/${cmd[0]##*/}.registry"
  run_sanitized_test "$1" "$name" "$limit" env "${vars[@]}" "${cmd[@]}" < /dev/null
done < c-tests.jsonl
