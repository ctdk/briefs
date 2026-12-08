#!/bin/bash
# gate-watch.sh -- host-side watcher for a BrieFS full-suite gate.
#
# Fixes the two watcher mistakes of the 2026-12-05 gate:
#   1. The summary check must happen BEFORE any failure interpretation
#      (the first watcher fired a false "VM unreachable" because the
#      pgrep in its remote command returns rc=1 once the gate EXITS
#      normally, which it conflated with SSH failure).
#   2. Progress must be read from the HOST-side copy of the suite log
#      (the gate log lives on the /xfstests NFS export = a local file
#      on the host), not through SSH -- the SSH path dies with the
#      guest's network, which is precisely what we are watching for.
#
# Terminal states (exactly one, reported on stdout):
#   GATE-COMPLETE  -- the run-suite summary is in the log (totals follow)
#   GATE-DIED      -- VM reachable, no run-suite process, no summary
#   VM-WEDGE       -- ping dead, guest still "running", log frozen:
#                     runs wedge-capture.sh (capture only, NO destroy)
#                     and reports the capture dir
#
# Usage (host):
#   bash tests/xfstests/gate-watch.sh /path/to/gate-suite-log.txt \
#        [--poll 600] [--vm briefs_std] [--key <ssh private key>]
set -u

LOG=""
POLL=600
VM="briefs_std"
KEY="$HOME/src/briefs/.vagrant/machines/std/libvirt/private_key"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

[ $# -ge 1 ] && LOG="$1" && shift
while [ $# -gt 0 ]; do
    case "$1" in
        --poll) POLL="$2"; shift 2 ;;
        --vm)   VM="$2"; shift 2 ;;
        --key)  KEY="$2"; shift 2 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done
[ -f "$LOG" ] || { echo "gate log not found: $LOG" >&2; exit 2; }

vm_ip() {
    virsh domifaddr "$VM" 2>/dev/null | awk '/ipv4/{print $4}' | cut -d/ -f1
}

stale_polls=0
wedge_confirmed=0
# The frozen-log detector: a gate whose suite log has not grown in 3
# polls is wedged EVEN IF the VM pings fine (the 2026-12-07 soft lockup:
# CPU0 spun on a writeback spinlock for 21 hours; network stayed up, the
# gate process stayed alive in a blocked umount, and the ping-only wedge
# signature never fired -- the watcher sat silent for a day).
last_size=$(stat -c %s "$LOG" 2>/dev/null || echo 0)
frozen_polls=0
while true; do
    sleep "$POLL"

    # 1. Summary first -- before any failure interpretation.
    if grep -q "BrieFS per-test run complete" "$LOG"; then
        echo "GATE-COMPLETE: summary follows"
        grep -E '^  (PASS|FAIL|NOT RUN|SKIPPED|HANG|MKFS FAIL|MOUNT FAIL|UNKNOWN|FSCK WARN|RESUMED):' "$LOG"
        exit 0
    fi

    # 2. Frozen log: no growth for 3 polls = wedged regardless of
    #    ping state.  Wedge-capture first (it works either way), then
    #    report; recovery stays manual.
    size=$(stat -c %s "$LOG" 2>/dev/null || echo 0)
    if [ "$size" = "$last_size" ]; then
        frozen_polls=$((frozen_polls + 1))
    else
        frozen_polls=0
    fi
    last_size=$size
    if [ "$frozen_polls" -ge 3 ]; then
        echo "GATE-FROZEN: suite log unchanged $frozen_polls polls (ping $(timeout 3 ping -c1 -W2 "$(vm_ip)" >/dev/null 2>&1 && echo alive || echo DEAD), guest $(virsh domstate "$VM" 2>/dev/null)); capturing"
        CAPDIR="$HOME/src/briefs-notes/wedge-capture-$(date +%Y%m%d-%H%M%S)"
        sudo bash "$SCRIPT_DIR/wedge-capture.sh" --vm "$VM" --dir "$CAPDIR" --log "$LOG" \
            && echo "GATE-FROZEN: captured to $CAPDIR; RECOVERY IS MANUAL"
        exit 1
    fi

    # 2. VM network reachability (the wedge family's signature).
    IP=$(vm_ip)
    if [ -n "$IP" ] && ! ping -c 3 -W 3 "$IP" >/dev/null 2>&1; then
        stale_polls=$((stale_polls + 1))
        # Wedge = ping dead AND the log frozen (no new output this
        # poll cycle).  A live gate writes its log over NFS, so a
        # growing log with a dead ping is not the family's shape.
        if [ "$stale_polls" -ge 2 ]; then
            if [ "$wedge_confirmed" -eq 0 ]; then
                echo "VM-WEDGE: $VM ping dead $stale_polls polls in a row, guest $(virsh domstate "$VM" 2>/dev/null); capturing"
                CAPDIR="$HOME/src/briefs-notes/wedge-capture-$(date +%Y%m%d-%H%M%S)"
                sudo bash "$SCRIPT_DIR/wedge-capture.sh" --vm "$VM" --dir "$CAPDIR" --log "$LOG" \
                    && echo "VM-WEDGE: captured to $CAPDIR; RECOVERY IS MANUAL (virsh destroy + vagrant up + resume)"
                wedge_confirmed=1
            fi
            # Keep confirming so the task stays alive and the
            # summary (if the wedge self-resolves) is still reported.
            continue
        fi
        continue
    fi
    stale_polls=0
    wedge_confirmed=0

    # 3. VM reachable: is the gate itself still alive?  Check the
    #    pgrep RESULT, never its exit code.
    SSH="ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=15 -i $KEY vagrant@$IP"
    procs=$(timeout 60 $SSH 'pgrep -c -f run-suite.sh' 2>/dev/null)
    if [ -z "$procs" ]; then
        # SSH failed (reachable ping, dead ssh?) -- not a terminal
        # state on one miss; only judge when we can see the process
        # table clearly.
        continue
    fi
    if [ "$procs" = "0" ] && ! grep -q "BrieFS per-test run complete" "$LOG"; then
        echo "GATE-DIED: run-suite is gone but no summary was written"
        exit 1
    fi
done
