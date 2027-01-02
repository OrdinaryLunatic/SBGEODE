#!/usr/bin/env bash
# Run from a v1.0-based checkout with DJGPP GCC 12.2, NASM 2.16.03 and
# Python 3 with Unicorn. Both builds and their maps stay outside the checkout.
# Pass --with-opl to also check the resident OPL controls and compare FM PCM.
set -euo pipefail
export LC_ALL=C TZ=UTC
# Test the makefile's default version, even if the shell exports VERSION.
unset VERSION COM1_FIFO16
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
    if [[ $version == fixed ]]; then cp "$dir/src/output/xmslow.bin" "$dir/"; fi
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
for test in xmslow xms_release dma_high pcm_chain voice_budget irq_idle mix_cost cost_decay vmpu_odd release_budget natural_release controller_reset period_recovery first_irq; do
    python3 -B -u "$root/tests/$test.py" "$out/fixed" | tee "$out/fixed/$test.log"
done
python3 -B -u "$root/tests/vmpu_polyphony.py" "$out/fixed" | tee "$out/fixed/poly.log"
python3 -B -u "$root/tests/irq_delivery.py" "$out/fixed" | tee "$out/fixed/irq.log"
python3 -B -u "$root/tests/specific_eoi.py" "$out/fixed" | tee "$out/fixed/eoi.log"
python3 -B -u "$root/tests/dsp_auto.py" "$out/fixed" | tee "$out/fixed/dsp_auto.log"
python3 -B -u "$root/tests/pcm_switch.py" "$out/fixed" | tee "$out/fixed/pcm_switch.log"
python3 -B -u "$root/tests/direct_dac.py" "$out/fixed" | tee "$out/fixed/direct_dac.log"
python3 -B -u "$root/tests/dsp_pending.py" "$out/fixed" | tee "$out/fixed/dsp_pending.log"
python3 -B -u "$root/tests/dma_pause.py" "$out/fixed" | tee "$out/fixed/dma_pause.log"
python3 -B -u "$root/tests/pcm_history.py" "$out/fixed" | tee "$out/fixed/pcm_history.log"
python3 -B -u "$root/tests/pcm_tail.py" "$out/fixed" | tee "$out/fixed/pcm_tail.log"
python3 -B -u "$root/tests/vdma_exhaust.py" "$out/fixed" | tee "$out/fixed/vdma_exhaust.log"
python3 -B -u "$root/tests/vdma_pairs.py" "$out/fixed" | tee "$out/fixed/vdma_pairs.log"
python3 -B -u "$root/tests/pcm_replace.py" "$out/fixed" | tee "$out/fixed/pcm_replace.log"
python3 -B -u "$root/tests/pcm_wrap.py" "$out/fixed" | tee "$out/fixed/pcm_wrap.log"
python3 -B -u "$root/tests/dma_bank.py" "$out/fixed" | tee "$out/fixed/dma_bank.log"
python3 -B -u "$root/tests/dac_period.py" "$out/fixed" | tee "$out/fixed/dac_period.log"
python3 -B -u "$root/tests/dac_space.py" "$out/fixed" | tee "$out/fixed/dac_space.log"
python3 -B -u "$root/tests/tsr_reconfigure.py" "$out/fixed" | tee "$out/fixed/tsr.log"
python3 -B -u "$root/tests/amis_callback.py" "$out/fixed" | tee "$out/fixed/amis.log"
python3 -B -u "$root/tests/irq_window.py" "$out/fixed" | tee "$out/fixed/irq_window.log"
python3 -B -u "$root/tests/tsr_validation.py" "$out/fixed" | tee "$out/fixed/validation.log"
python3 -B -u "$root/tests/cs5536.py" "$out/fixed" | tee "$out/fixed/cs5536.log"
python3 -B -u "$root/tests/tsr_ports.py" "$out/fixed" | tee "$out/fixed/ports.log"
python3 -B -u "$root/tests/tsr_environment.py" "$out/fixed" | tee "$out/fixed/environment.log"
python3 -B -u "$root/tests/tsr_rollback.py" "$out/fixed" | tee "$out/fixed/rollback.log"
python3 -B -u "$root/tests/tsr_audio.py" "$out/fixed" | tee "$out/fixed/audio.log"
python3 -B -u "$root/tests/opl_midi.py" "$out/fixed" | tee "$out/fixed/opl_midi.log"
python3 -B -u "$root/tests/irq_gap.py" "$out/fixed" | tee "$out/fixed/irq_gap.log"
python3 -B -u "$root/tests/opl_overlap.py" "$out/fixed" | tee "$out/fixed/opl_overlap.log"
python3 -B -u "$root/tests/sysex_busy.py" "$out/fixed" | tee "$out/fixed/sysex_busy.log"
python3 -B -u "$root/tests/uart_tail.py" "$out/fixed" | tee "$out/fixed/uart_tail.log"
python3 -B -u "$root/tests/vdma_ports.py" "$out/fixed" "$out/baseline" \
    | tee "$out/fixed/vdma.log"
python3 -B -u "$root/tests/geode_eop.py" "$out/fixed" "$out/baseline" \
    | tee "$out/fixed/eop.log"
if [[ ${1:-} == --with-opl ]]; then
    python3 -B -u "$root/tests/opl_runtime.py" "$out/fixed" "$out/baseline" \
        | tee "$out/fixed/opl.log"
fi
