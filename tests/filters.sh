#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-"$here/../src"}
out=$(mktemp -d)
{
  printf '#include <stdint.h>\n#include <math.h>\n#include <string.h>\n#define SBEMU_CHANNELS 2\n'
  sed -n '/^static inline int16_t MAIN_Sat16/,/^static DPMI_ISR_HANDLE MAIN_IntHandlePM/{ /^static DPMI_ISR_HANDLE/d;p; }' "$src/main.c"
  cat "$here/filters.c"
} > "$out/test.c"
gcc -O2 -std=gnu17 -fsanitize=undefined -fno-sanitize-recover=all "$out/test.c" -lm -o "$out/test"
"$out/test"
