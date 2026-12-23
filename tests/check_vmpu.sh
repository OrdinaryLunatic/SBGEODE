#!/usr/bin/env bash
# Run from a v1.0-based checkout with DJGPP GCC 12.2, NASM 2.16.03 and
# Python 3 with Unicorn. Both builds and their maps stay outside the checkout.
# Pass --with-opl to also check the resident OPL controls and compare FM PCM.
set -euo pipefail
export LC_ALL=C TZ=UTC
# Test the makefile's default version, even if the shell exports VERSION.
unset VERSION
root=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/sbgeode-check-XXXXXX")
echo "Builds and logs in $out"

for version in baseline fixed; do
    dir="$out/$version"
    mkdir "$dir"
    args=()
    if [[ $version == baseline ]]; then
        git -C "$root" archive v1.0 src | tar -C "$dir" -xf -
        args=(--expect-v1-fault)
    else
        tar --exclude=src/output -C "$root" -cf - src | tar -C "$dir" -xf -
    fi
    make -C "$dir/src" -j8 \
        'LDFLAGS=-lstdc++ -lm -Wno-attributes -s -Wl,-Map,link.map' \
        > "$dir/make.log" 2>&1 || { tail -30 "$dir/make.log"; exit 1; }
    cp "$dir/src/output/sbemu.exe" "$dir/SBGEODE.EXE"
    cp "$dir/src/link.map" "$dir/link.map"
    # The stripped map can omit even the main ISR after LTO. Force only
    # the link step, keeping SBGEODE.EXE and its map intact for emulation.
    make -C "$dir/src" -W output/xmslow_blob.o \
        'LDFLAGS=-lstdc++ -lm -Wno-attributes' > "$dir/symbols.log" 2>&1 \
        || { tail -30 "$dir/symbols.log"; exit 1; }
    i586-pc-msdosdjgpp-nm -n "$dir/src/output/sbemu.exe" > "$dir/symbols.txt"
    python3 -B -u "$root/tests/vmpu_zero_frames.py" "$dir" "${args[@]}" \
        | tee "$dir/x86.log" | tail -3
done
diff -u <(grep '^Synth PCM SHA256' "$out/baseline/x86.log") \
        <(grep '^Synth PCM SHA256' "$out/fixed/x86.log")
echo "PASS unchanged synth PCM"
python3 -B -u "$root/tests/vdma_ports.py" "$out/fixed" "$out/baseline" \
    | tee "$out/fixed/vdma.log"
python3 -B -u "$root/tests/geode_eop.py" "$out/fixed" "$out/baseline" \
    | tee "$out/fixed/eop.log"
if [[ ${1:-} == --with-opl ]]; then
    python3 -B -u "$root/tests/opl_runtime.py" "$out/fixed" "$out/baseline" \
        | tee "$out/fixed/opl.log"
fi
