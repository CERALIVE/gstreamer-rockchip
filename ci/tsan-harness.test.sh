#!/usr/bin/env bash
# Exercise the scheduler with Check's listing and result formats, including
# a new case beyond the original 44 and misleading successful exits.
set -euo pipefail

before=test_stop_retains_never_signalled_frame_past_error_deadline
solo=test_stop_escape_reaps_after_element_finalization
after=test_stop_escape_keeps_inflight_submit_alive
loop=test_error_fence_reclaims_quarantine_without_early_release

if [[ ${1:-} == rkximage ]]; then
  printf '%s\n' 'TAP version 14' '# Start of rkximage tests' "$2"
  exit "$3"
fi

if [[ ${1:-} == fixture && $fault == stall_* ]]; then
  if [[ ${2:-} == --list-tests ]]; then
    names=(test_silent_chip test_refusing_chip test_idle_then_temporary_silence
      test_slow_peer_is_not_chip_silence test_reset_first_poll_miss_does_not_cross_segments)
    if [[ $fault != stall_six ]]; then names+=(test_flush_poll_error_allows_new_segment); fi
    names+=(test_unresolved_reset_blocks_new_input)
    case "$fault" in
      stall_short) names=("${names[@]:0:5}") ;;
      stall_duplicate) names[5]=${names[4]} ;;
    esac
    printf 'Test: %s\n' "${names[@]}"
    echo 'Running suite(s): enc-stall'
    echo '100%: Checks: 0, Failures: 0, Errors: 0'
    echo 'Check suite enc_stall ran in 0.000s (tests failed: 0)'
    exit 0
  fi
  [[ -n ${GST_CHECKS:-} ]] || { echo 'unsplit enc-stall' >&2; exit 124; }
  printf '%s\n' "$GST_CHECKS" >> dispatched
  IFS=, read -ra names <<< "$GST_CHECKS"
  if [[ ${names[0]} == test_slow_peer_is_not_chip_silence ]]; then
    case "$fault" in
      stall_missing) unset 'names[2]' ;;
      stall_repeat) names[2]=${names[1]} ;;
      stall_overlap) names[2]=test_silent_chip ;;
      stall_error) exit 66 ;;
    esac
  fi
  {
    echo 'Running suite enc-stall'
    printf '../tests/check/enc-stall.c:123:P:progress:%s:0: Passed\n' "${names[@]}"
    echo 'Results for all suites run:'
    echo "100%: Checks: ${#names[@]}, Failures: 0, Errors: 0"
  } > "$CK_LOG_FILE_NAME"
  exit 0
fi

if [[ ${1:-} == fixture && $fault == rga_* ]]; then
  if [[ ${2:-} == --list-tests ]]; then
    names=(test_{1..152} "$before" "$solo" "$after" test_{156..163} "$loop")
    case "$fault" in
      rga_short) unset 'names[0]' ;;
      rga_duplicate) names[0]=$solo ;;
      rga_no_split) names[153]=test_other ;;
      rga_moved_split) names[152]=$solo; names[153]=$before ;;
      rga_no_loop) names[163]=test_other ;;
      rga_malformed) names[0]='test_*' ;;
      rga_extra) names=(test_new "${names[@]}") ;;
      rga_list_error) exit 66 ;;
    esac
    printf 'Test: %s\n' "${names[@]}"
    echo 'Running suite(s): rgaconvert'
    echo '100%: Checks: 0, Failures: 0, Errors: 0'
    echo 'Check suite rgaconvert ran in 0.000s (tests failed: 0)'
    exit 0
  fi

  [[ -n ${GST_CHECKS:-} ]] || { echo 'unsplit converter' >&2; exit 124; }
  printf '%s\n' "$GST_CHECKS" >> dispatched
  IFS=, read -ra names <<< "$GST_CHECKS"
  if [[ $GST_CHECKS == "$solo" && $fault == rga_*timeout ]]; then exec tail -f /dev/null; fi
  records=()
  for name in "${names[@]}"; do
    records+=("$name:0")
    if [[ $name == "$loop" ]]; then records+=("$name:1"); fi
  done
  if [[ ${names[0]} == "$after" ]]; then
    case "$fault" in
      rga_missing) unset 'records[2]' ;;
      rga_duplicate_result) records[1]=${records[0]} ;;
      rga_reordered) records[1]=test_157:0; records[2]=test_156:0 ;;
      rga_missing_loop) unset 'records[-1]' ;;
      rga_wrong_loop) records[-1]=$loop:0 ;;
      rga_reversed_loop) records[-2]=$loop:1; records[-1]=$loop:0 ;;
      rga_bad_record) records[0]+=:unexpected ;;
      rga_no_log) exit 0 ;;
    esac
  fi
  {
    echo 'Running suite rgaconvert'
    printf '../tests/check/rgaconvert.c:123:P:element:%s: Passed\n' "${records[@]}"
    echo 'Results for all suites run:'
    echo "100%: Checks: ${#records[@]}, Failures: 0, Errors: 0"
  } > "$CK_LOG_FILE_NAME"
  if [[ $fault == rga_bad_summary ]]; then echo '100%: Checks: 0' >> "$CK_LOG_FILE_NAME"; fi
  if [[ $fault == rga_asan_error && $GST_CHECKS == "$solo" ]]; then exit 65; fi
  if [[ $fault == rga_late_error && $GST_CHECKS == "$solo" ]]; then exit 66; fi
  exit 0
fi

if [[ ${1:-} == fixture && $fault == comp_* ]]; then
  if [[ $fault == comp_asan ]]; then
    [[ $# == 1 && -z ${GST_CHECKS+x} ]] || exit 1
    echo unfiltered >> dispatched
    exit 0
  fi
  if [[ ${2:-} == --list-tests ]]; then
    names=(test_{1..65})
    case "$fault" in
      comp_extra) names+=(test_new) ;;
      comp_short) unset 'names[-1]' ;;
      comp_duplicate) names[64]=test_1 ;;
      comp_malformed) names[64]='test_*' ;;
    esac
    printf 'Test: %s\n' "${names[@]}"
    echo 'Running suite(s): rgacompositor'
    echo '100%: Checks: 0, Failures: 0, Errors: 0'
    if [[ $fault == comp_truncated ]]; then exit 0; fi
    echo 'Check suite rgacompositor ran in 0.000s (tests failed: 0)'
    if [[ $fault == comp_list_error ]]; then exit 66; fi
    exit 0
  fi
  [[ -n ${GST_CHECKS:-} ]] || { echo 'unsplit compositor' >&2; exit 124; }
  printf '%s\n' "$GST_CHECKS" >> dispatched
  IFS=, read -ra names <<< "$GST_CHECKS"
  section=element index=0 total=${#names[@]}
  if [[ ${names[0]} == test_23 ]]; then
    case "$fault" in
      comp_missing) unset 'names[-1]' ;;
      comp_repeat) names[1]=test_23 ;;
      comp_overlap) names[0]=test_22 ;;
      comp_reordered) names[0]=test_24; names[1]=test_23 ;;
      comp_section) section=caps ;;
      comp_iteration) index=1 ;;
      comp_total) total=21 ;;
      comp_no_log|comp_stale) exit 0 ;;
    esac
  fi
  {
    echo 'Running suite rgacompositor'
    for name in "${names[@]}"; do
      echo "../tests/check/rgacompositor.c:123:P:$section:$name:$index: Passed"
    done
    echo 'Results for all suites run:'
    echo "100%: Checks: $total, Failures: 0, Errors: 0"
  } > "$CK_LOG_FILE_NAME"
  if [[ $CK_LOG_FILE_NAME == */rgacompositor-2.log ]]; then
    case "$fault" in
      comp_late_error) exit 66 ;;
      comp_timeout) exec tail -f /dev/null ;;
    esac
  fi
  exit 0
fi

if [[ ${1:-} == fixture ]]; then
  if [[ ${2:-} == --list-tests ]]; then
    printf 'Test: test_%s\n' {1..32}
    case "$fault" in
      short) printf 'Test: test_%s\n' {33..43} ;;
      empty) ;;
      duplicate|malformed)
        printf 'Test: test_%s\n' {33..44}
        if [[ $fault == duplicate ]]; then echo 'Test: test_1'; else echo 'Test: test_*'; fi
        ;;
      list_error) exit 66 ;;
      current) printf 'Test: test_%s\n' {33..52} ;;
      *) printf 'Test: test_%s\n' {33..45} ;;
    esac
    echo 'Running suite(s): rockchipmpp'
    echo '100%: Checks: 0, Failures: 0, Errors: 0'
    echo 'Check suite mpp_gstharness ran in 0.000s (tests failed: 0)'
    exit 0
  fi

  [[ -n ${GST_CHECKS:-} ]] || { echo 'unsplit harness' >&2; exit 124; }
  printf '%s\n' "$GST_CHECKS" >> dispatched
  IFS=, read -ra names <<< "$GST_CHECKS"
  if [[ ${names[0]} == test_41 ]]; then
    case "$fault" in
      missing) unset 'names[-1]' ;;
      overlap) names[0]=test_1 ;;
      repeated) names[0]=test_42 ;;
      reordered) names[0]=test_42; names[1]=test_41 ;;
      bad_record) names[0]='test_41:unexpected' ;;
      no_log) exit 0 ;;
      empty_log) : > "$CK_LOG_FILE_NAME"; exit 0 ;;
      timeout) exec tail -f /dev/null ;;
    esac
  fi
  {
    echo 'Running suite rockchipmpp'
    printf '../tests/mpp_gstharness.c:123:P:caps:%s:0: Passed\n' "${names[@]}"
    echo 'Results for all suites run:'
    echo "100%: Checks: ${#names[@]}, Failures: 0, Errors: 0"
  } > "$CK_LOG_FILE_NAME"
  if [[ $fault == late_error ]]; then exit 66; fi
  exit 0
fi

here=$(cd "$(dirname "$0")" && pwd)
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
cd "$scratch"
check_rkximage() {
  local status=0
  bash -c '
    source "$1/sanitize.sh"
    run_sanitized_test asan "rkximage $2" 1 bash "$1/tsan-harness.test.sh" rkximage "$3" "$4"
  ' _ "$here" "$1" "$3" "${4:-0}" > rkximage.log 2>&1 || status=$?
  if [[ $status != "$2" ]]; then
    cat rkximage.log >&2
    echo "rkximage $1: expected $2, got $status for $3" >&2
    exit 1
  fi
}
check_rkximage 'modifier mask' 0 $'ok 1 /rkximage/mask\n1..1'
check_rkximage 'aspect ratio' 0 $'ok 1 /rkximage/aspect\n1..1'
check_rkximage 'aspect ratio' 1 '1..0'
check_rkximage 'aspect ratio' 1 $'ok 1 /rkximage/mask\n1..1'
check_rkximage 'modifier mask' 1 $'ok 1 /rkximage/aspect\n1..1'
check_rkximage 'aspect ratio' 1 $'ok 1 /rkximage/aspect\nok 2 /rkximage/aspect\n1..2'
check_rkximage 'aspect ratio' 1 $'ok 1 /rkximage/aspect # SKIP\n1..1'
check_rkximage 'aspect ratio' 65 $'ok 1 /rkximage/aspect\n1..1' 65
echo 'ASan rkximage scheduling checks passed'

check() {
  local status=0 name='rockchipmpp GstHarness factories and caps'
  export fault=$1
  mkdir "$fault"
  if [[ $fault == stall_* ]]; then name='rockchipmpp enc-stall'; fi
  if [[ $fault == rga_* ]]; then name='rockchiprga rgaconvert negotiation and DMA-BUF transform'; fi
  if [[ $fault == comp_* ]]; then name='rockchiprga rgacompositor layouts and DMA-BUF aggregation'; fi
  if [[ $fault == comp_stale ]]; then cp comp_complete/rgacompositor-2.log "$fault/"; fi
  if [[ $fault == rga_stale ]]; then : > "$fault/rgaconvert-2.log"; fi
  if [[ $fault == rga_stale_inventory ]]; then : > "$fault/rgaconvert.executed"; fi
  (cd "$fault" && bash -c '
    source "$1/sanitize.sh"
    run_sanitized_test "$3" "$2" 1 env bash "$1/tsan-harness.test.sh" fixture
  ' _ "$here" "$name" "${3:-tsan}") > "$fault/output" 2>&1 || status=$?
  if [[ $status != "$2" ]]; then
    cat "$fault/output" >&2
    echo "$fault: expected $2, got $status" >&2
    exit 1
  fi
}
check stall_six 0
check stall_seven 0
first=test_silent_chip,test_refusing_chip,test_idle_then_temporary_silence
second=test_slow_peer_is_not_chip_silence,test_reset_first_poll_miss_does_not_cross_segments
last=test_unresolved_reset_blocks_new_input
printf '%s\n' "$first" "$second,$last" | diff -u - stall_six/dispatched
printf '%s\n' "$first" "$second,test_flush_poll_error_allows_new_segment,$last" | diff -u - stall_seven/dispatched
for fault in stall_short stall_duplicate stall_missing stall_repeat stall_overlap; do
  check "$fault" 1
done
check stall_error 66
echo 'TSan enc-stall scheduling checks passed'

check complete 0
check current 0
{
  printf 'test_1'
  printf ',test_%s' {2..24}
  printf '\ntest_25'
  printf ',test_%s' {26..40}
  printf '\ntest_41'
  printf ',test_%s' {42..45}
} > expected
{ cat expected; printf '\n'; } | diff -u - complete/dispatched
{ cat expected; printf ',test_%s' {46..52}; printf '\n'; } | diff -u - current/dispatched
for fault in short empty duplicate malformed; do
  check "$fault" 1
  # A later rejection of a bad pass record is not listing validation.
  [[ ! -e $fault/dispatched ]] || { echo "$fault: dispatched invalid inventory" >&2; exit 1; }
done
for fault in missing overlap repeated reordered bad_record no_log empty_log; do
  check "$fault" 1
done
check list_error 66
check late_error 66
check timeout 124
echo 'TSan harness scheduling checks passed'

check rga_complete 0
check rga_extra 0
{
  printf 'test_1'
  printf ',test_%s' {2..152}
  printf ',%s\n%s\n%s' "$before" "$solo" "$after"
  printf ',test_%s' {156..163}
  printf ',%s\n' "$loop"
} > expected
diff -u expected rga_complete/dispatched
{ printf 'test_new,'; cat expected; } | diff -u - rga_extra/dispatched
for fault in rga_short rga_duplicate rga_no_split rga_moved_split rga_no_loop \
    rga_malformed rga_stale_inventory; do
  check "$fault" 1
  [[ ! -e $fault/dispatched ]] || { echo "$fault: dispatched invalid inventory" >&2; exit 1; }
done
for fault in rga_missing rga_duplicate_result rga_reordered rga_missing_loop \
    rga_wrong_loop rga_reversed_loop rga_bad_record rga_bad_summary rga_no_log rga_stale; do
  check "$fault" 1
done
check rga_list_error 66
check rga_late_error 66
check rga_timeout 124
echo 'TSan rgaconvert scheduling checks passed'

check rga_asan 0 asan
diff -u expected rga_asan/dispatched
check rga_asan_error 65 asan
check rga_asan_timeout 124 asan
echo 'ASan rgaconvert scheduling checks passed'

check comp_complete 0
check comp_extra 0
{
  printf 'test_1'; printf ',test_%s' {2..22}
  printf '\ntest_23'; printf ',test_%s' {24..44}
  printf '\ntest_45'; printf ',test_%s' {46..65}
} > expected
{ cat expected; printf '\n'; } | diff -u - comp_complete/dispatched
{ cat expected; printf ',test_new\n'; } | diff -u - comp_extra/dispatched
check comp_asan 0 asan
echo unfiltered | diff -u - comp_asan/dispatched
check comp_list_error 66
for fault in comp_short comp_duplicate comp_malformed comp_truncated; do
  check "$fault" 1
  [[ ! -e $fault/dispatched ]]
done
[[ ! -e comp_list_error/dispatched ]]
check comp_stale 1
head -n1 expected | diff -u - comp_stale/dispatched
for fault in comp_missing comp_repeat comp_overlap comp_reordered comp_section \
    comp_iteration comp_total comp_no_log comp_late_error comp_timeout; do
  case "$fault" in
    comp_late_error) check "$fault" 66 ;;
    comp_timeout) check "$fault" 124 ;;
    *) check "$fault" 1 ;;
  esac
  head -n2 expected | diff -u - "$fault/dispatched"
done
echo 'TSan rgacompositor scheduling checks passed'
