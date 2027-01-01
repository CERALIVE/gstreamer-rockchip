#!/usr/bin/env bash
# Run inside build-tsan. A successful link alone doesn't prove the loader
# used the private core, or that its atomic operations are instrumented.
set -euo pipefail
glib=$1
version=$2
nm -D --undefined-only "$glib" > glib-symbols.txt
grep -w __tsan_init glib-symbols.txt
grep -w __tsan_atomic32_compare_exchange_strong glib-symbols.txt
grep -w __tsan_atomic32_exchange glib-symbols.txt

pkg_flags=$(pkg-config --cflags --libs glib-2.0)
read -ra flags <<< "$pkg_flags"
gcc -fsanitize=thread -fPIC -x c - -o check-glib "${flags[@]}" -ldl <<'C'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <glib.h>
#include <stdio.h>

int main(void) {
  Dl_info info;
  if (!dladdr(g_queue_pop_tail, &info))
    return 1;
  printf("%s %u.%u.%u\n", info.dli_fname, glib_major_version,
         glib_minor_version, glib_micro_version);
  return 0;
}
C
loaded=$(LD_PRELOAD="$(gcc -print-file-name=libtsan.so):$glib" ./check-glib)
echo "TSan GLib: $loaded"
[[ $loaded == "$glib $version" ]]
