#!/usr/bin/env bash
# kvm_suite.sh -- the QEMU scenarios CI runs, plus the ones that exercise
# shared state from several cores, under KVM on two and four cores.
#
# TCG stays the smokes' accelerator, for determinism, but it serializes far
# more than real hardware does, so a clean TCG run is weak evidence for memory
# ordering (docs/roadmaps/open/SMP_ROADMAP.md, "Verification"). This is the
# KVM run that is owed before the kernel lock is split, and that every slice
# of the split runs again.
#
# Usage: tools/kvm_suite.sh [--cores "2 4"] [scenario ...]
#
# It builds through ./build.sh smoke, as any smoke does. Each scenario's
# result is one line: PASS, FAIL, BUILD FAILED (which stops the run), or NO
# BOOT when the serial log never shows the kernel's "booting..." line (KVM
# boots sometimes stop inside OVMF or as Limine draws; SMP_ROADMAP.md,
# "Pending: KVM does not always boot"). A run
# that did not boot is tried once more and both results are printed; a FAIL
# is never retried. Exit status 0 only when every scenario passed.
set -u

root=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$root" || exit 2

if [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
    echo "kvm-suite: /dev/kvm is not usable here; nothing was run" >&2
    exit 2
fi

cores=(2 4)
if [[ $# -ge 2 && $1 == --cores ]]; then
    read -r -a cores <<<"$2"
    shift 2
fi

scenarios=("$@")
if [[ ${#scenarios[@]} -eq 0 ]]; then
    # CI's four, then the desktop, both file systems, the two panics, which
    # stop every other core, the kernel TLB's wait across cores, and the
    # multi-core concurrency stress suites.
    scenarios=(smoke native-test windowd-smoke sxgui-smoke taskbar-smoke
               sxfs-smoke sxfs3-smoke panic-smoke panic-lock-order smp-tlb-wait
               pthread-test smp-stress)
fi

logs="$root/build/smoke-logs"
results=()
failed=0

newest_log() {
    ls -t "$logs/$1".*.serial.log 2>/dev/null | head -n 1
}

run_one() {
    local count=$1 scenario=$2 before after status
    before=$(newest_log "$scenario")
    SAVANXP_QUIET=1 ./build.sh smoke --accel kvm --smp "$count" --scenario "$scenario" \
        >"$logs/kvm-suite.last.txt" 2>&1
    status=$?
    after=$(newest_log "$scenario")
    if [[ $status -eq 0 ]]; then
        echo PASS
    elif grep -q '^==> .*: FAILED' "$logs/kvm-suite.last.txt"; then
        echo "BUILD FAILED"
    elif [[ -n $after && $after != "$before" ]] && grep -aq 'booting\.\.\.' "$after"; then
        echo FAIL
    else
        echo "NO BOOT"
    fi
}

mkdir -p "$logs"
for count in "${cores[@]}"; do
    for scenario in "${scenarios[@]}"; do
        result=$(run_one "$count" "$scenario")
        line="$result"
        if [[ $result == "NO BOOT" ]]; then
            retry=$(run_one "$count" "$scenario")
            line="NO BOOT, then $retry"
            result=$retry
        fi
        [[ $result == PASS ]] || failed=1
        if [[ $result == "BUILD FAILED" ]]; then
            echo "kvm-suite: the build failed; see $logs/kvm-suite.last.txt" >&2
            exit 1
        fi
        results+=("$(printf '%-5s %-18s %s' "smp=$count" "$scenario" "$line")")
        echo "kvm-suite: ${results[-1]}"
    done
done

echo "kvm-suite: summary"
printf '  %s\n' "${results[@]}"
exit "$failed"
