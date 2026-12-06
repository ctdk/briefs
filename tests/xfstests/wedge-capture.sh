#!/bin/bash
# wedge-capture.sh -- capture everything HOST-visible about a wedged
# std VM (the silent virtio-net death family) BEFORE any destroy.
#
# The lesson of the 2026-12-05 gate (third occurrence of the family):
# every capture tool we had was guest-side (capture-hang.sh) and died
# with the guest's network.  The evidence that distinguishes the
# competing root causes -- host RAM flips vs a QEMU/vhost-net bug --
# lives on the HOST:
#   - the vhost-<pid> kernel threads' stacks (/proc/<qemu>/task/*/stack):
#     a blocked or wedged vhost thread is invisible to every other
#     tool and points squarely at the host side
#   - the guest serial console file (once the console is file-backed;
#     see the serial type='file' change) -- the PTY-backed console
#     loses all wedge-time output
#   - a memory dump of the guest
#   - the kernel log around the event
#
# This script only CAPTURES.  Recovery (virsh destroy + vagrant up +
# gate resume) stays manual: an automatic destroy must never race a
# human who is already debugging the machine.
#
# Usage (host, most steps need root):
#   sudo bash tests/xfstests/wedge-capture.sh [--vm briefs_std] [--dir DIR] \
#        [--log /path/to/gate-suite-log.txt] [--since "1 hour ago"]
set -uo pipefail

VM="briefs_std"
DIR=""
LOG=""
SINCE="2 hours ago"
while [ $# -gt 0 ]; do
    case "$1" in
        --vm)    VM="$2"; shift 2 ;;
        --dir)   DIR="$2"; shift 2 ;;
        --log)   LOG="$2"; shift 2 ;;
        --since) SINCE="$2"; shift 2 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ "$(id -u)" -eq 0 ] || { echo "run as root (sudo bash $0)" >&2; exit 1; }

[ -n "$DIR" ] || DIR="$HOME/src/briefs-notes/wedge-capture-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$DIR"

echo "=== wedge capture: $VM -> $DIR ==="

{
echo "=== $(date -u +%Y-%m-%dT%H:%M:%SZ) capture of $VM ==="
echo
echo "=== virsh state ==="
virsh domstate "$VM"
virsh dominfo "$VM" | grep -E 'CPU|Memory|Running|Persistent'
echo
echo "=== network reachability ==="
IP=$(virsh domifaddr "$VM" 2>/dev/null | awk '/ipv4/{print $4}' | cut -d/ -f1)
echo "guest ip: ${IP:-none}"
if [ -n "$IP" ]; then
    ping -c 3 -W 2 "$IP" 2>&1 | tail -2
fi
echo
echo "=== host kernel log since '$SINCE' (full; the wedge leaves no splat of its own, so look for anything unusual in the window) ==="
journalctl -k --since "$SINCE" --no-pager
echo
echo "=== qemu process + per-thread stacks (the vhost-<pid> threads are the point) ==="
QPID=$(pgrep -f "qemu-system.*$VM" | head -1)
if [ -n "$QPID" ]; then
    echo "qemu pid: $QPID"
    echo "--- thread states ---"
    for t in /proc/$QPID/task/*; do
        tid=${t##*/}
        comm=$(cat "$t/comm" 2>/dev/null)
        state=$(awk '/^State:/{print $2, $3}' "$t/status" 2>/dev/null)
        echo "tid $tid  $comm  $state"
    done
    echo "--- stacks of vhost / qemu threads (kernel-side view) ---"
    for t in /proc/$QPID/task/*; do
        comm=$(cat "$t/comm" 2>/dev/null)
        case "$comm" in
            vhost-*|*qemu*)
                echo "----- ${t##*/} ($comm) -----"
                cat "$t/stack" 2>/dev/null || echo "  (stack unreadable)"
                ;;
        esac
    done
    echo "--- host-side vhost kernel threads (ps) ---"
    ps -eo pid,stat,wchan:32,comm | grep -E 'vhost' || echo "  (no vhost threads visible)"
else
    echo "qemu pid: NOT FOUND (is the VM running?)"
fi
echo
echo "=== guest serial console tail (needs the file-backed console; PTY loses everything) ==="
for f in /var/log/libvirt/qemu/${VM}-console.log /var/log/libvirt/qemu/${VM}.log; do
    if [ -f "$f" ]; then
        echo "----- $f (last 100 lines) -----"
        tail -100 "$f"
    fi
done
echo
} > "$DIR/capture.txt" 2>&1
echo "  -> $DIR/capture.txt"

if [ -n "$LOG" ]; then
    if [ -f "$LOG" ]; then
        tail -200 "$LOG" > "$DIR/gate-log-tail.txt"
        echo "  -> $DIR/gate-log-tail.txt"
    else
        echo "  !! gate log $LOG not found" >&2
    fi
fi

echo "=== memory dump (memory-only, can take minutes) ==="
if timeout 600 virsh dump "$VM" "$DIR/wedge-vmcore" 2>&1; then
    echo "  -> $DIR/wedge-vmcore ($(du -h "$DIR/wedge-vmcore" 2>/dev/null | cut -f1))"
else
    echo "  !! virsh dump failed/timed out -- capture.txt still valid" >&2
fi

echo "=== capture complete: $DIR ==="
echo "Recovery (manual, the 392 playbook):"
echo "  virsh destroy $VM && vagrant up std   (from the briefs repo)"
echo "  then re-attach loop0, verify module, and resume the gate from the per-test logs"
