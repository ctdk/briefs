#!/usr/bin/env python3
"""merge-runs.py -- fold a split xfstests gate into one run archive.

A wedged VM (the silent virtio-net death family) splits a gate into
legs: the original run dies mid-loop, and the destroy+up+resume
playbook continues it.  Each leg leaves either a raw run-suite
stdout log (when the runner itself died with the guest) or a proper
archive (when the leg completed).  This script merges any mix, in
order, and writes one archive in the run-suite write_archive format.

Merge rule: legs are chronological; a later leg's result overrides
an earlier one ONLY when it actually ran the test.  A RESUMED marker
in a later leg means "skipped, log exists from an earlier leg" and
never overrides the real result.  Tests that appear only in the raw
leg-1 log keep the status that leg recorded.

Inputs are auto-detected: a file containing a "run_id:" header is an
archive; otherwise it is parsed as a raw run-suite stdout log.  Bare
per-test numbers in pre-briefs-sweep archives are normalized to
generic/ (only generic existed then).

Usage:
  merge-runs.py -o runs/run-<id>-kernel.txt LEG1.log LEG2.txt [LEG3.txt ...]
  merge-runs.py --note "extra context line" ... (repeatable)
"""
import argparse
import re
import sys
from collections import Counter

TOKEN_MAP = {"NOT RUN": "NOTRUN", "MOUNT FAIL": "MOUNT"}
ORDER = ["PASS", "FAIL", "NOTRUN", "SKIPPED", "HANG", "MOUNT", "MKFS", "UNKNOWN", "RESUMED"]
HEADER_KEYS = {"NOTRUN": "not_run", "MOUNT": "mount_fail", "MKFS": "mkfs_fail"}

RAW_RESULT = re.compile(r"^  -> (.+)$")
TEST_HEADER = re.compile(r"^  ([a-z]+/\d+)$")
ARCHIVE_LINE = re.compile(r"^(\S+) (\S+)$")
HEADER_LINE = re.compile(r"^([a-z_]+):\s*(.*)$")


def parse_raw_log(path):
    """Per-test statuses from a raw run-suite stdout log."""
    out = {}
    cur = None
    with open(path) as f:
        for line in f:
            line = line.rstrip("\n")
            m = TEST_HEADER.match(line)
            if m:
                cur = m.group(1)
                continue
            m = RAW_RESULT.match(line)
            if m and cur:
                tok = m.group(1)
                # "-> SKIPPED" is ambiguous in the raw log: known-hang
                # skips are SKIPPED, resume skips ("already run" /
                # "resume from") are RESUMED in archive terms.
                if tok.startswith("SKIPPED (already run)") or \
                        tok.startswith("SKIPPED (resume from"):
                    tok = "RESUMED"
                    out[cur] = tok
                    cur = None
                    continue
                for prefix, canon in TOKEN_MAP.items():
                    if tok.startswith(prefix):
                        tok = canon
                        break
                else:
                    head = tok.split()[0]
                    if head in ("PASS", "FAIL", "HANG", "SKIPPED",
                                "MKFS", "MOUNT", "UNKNOWN"):
                        tok = head
                    else:
                        tok = "UNKNOWN"
                out[cur] = tok
                cur = None
    return out, {}


def parse_archive(path):
    """Per-test statuses + header fields from a run archive."""
    statuses, header = {}, {}
    in_status = False
    with open(path) as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("# Per-test status"):
                in_status = True
                continue
            if in_status:
                m = ARCHIVE_LINE.match(line)
                if m:
                    name, tok = m.group(1), m.group(2)
                    if "/" not in name:
                        name = "generic/" + name  # pre-sweep archives
                    statuses[name] = tok
            else:
                m = HEADER_LINE.match(line)
                if m and m.group(1) not in ("pass", "fail", "not_run", "skipped",
                                            "hang", "mount_fail", "mkfs_fail",
                                            "unknown", "resumed"):
                    header[m.group(1)] = m.group(2).strip()
    return statuses, header


def merge(legs):
    """Chronological merge; RESUMED never overrides a real result."""
    merged = {}
    for statuses in legs:
        for name, tok in statuses.items():
            if tok == "RESUMED" and name in merged:
                continue
            merged[name] = tok
    return merged


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("legs", nargs="+", help="raw suite logs and/or archives, chronological")
    ap.add_argument("-o", "--out", required=True, help="output archive path")
    ap.add_argument("--note", action="append", default=[],
                    help="extra comment line in the header (repeatable)")
    ap.add_argument("--set", action="append", default=[], metavar="KEY=VALUE",
                    help="header field (e.g. --set run_id=... ) when no archive "
                         "leg survives to supply them")
    args = ap.parse_args()

    legs, header = [], {}
    for path in args.legs:
        with open(path) as f:
            is_archive = "run_id:" in f.read(4096)
        statuses, hdr = (parse_archive if is_archive else parse_raw_log)(path)
        legs.append(statuses)
        if is_archive:
            header = hdr  # latest archive wins for kernel/commit/etc.
        print(f"  {path}: {len(statuses)} tests ({'archive' if is_archive else 'raw log'})",
              file=sys.stderr)
    for kv in args.set:
        key, _, value = kv.partition("=")
        header[key] = value
    if not header.get("run_id"):
        sys.exit("merge-runs: no run_id: pass an archive leg or --set run_id=...")

    merged = merge(legs)
    cats = Counter(merged.values())

    def testnum(name):
        return int(name.split("/")[1])

    lines = [
        "# BrieFS xfstests run archive",
        "# Auto-generated by tests/xfstests/run-suite.sh.  Commit full-run",
        "# archives to track progress/regressions; compare with diff-runs.sh.",
        "",
        "# MERGED GATE RECORD: folded from split legs by merge-runs.py",
        "# (a wedge split the run; see the raw legs and the commit message).",
    ]
    lines += [f"# {n}" for n in args.note]
    lines.append(f"run_id:           {header.get('run_id', 'unknown')}")
    for key in ("date", "kernel", "branch", "commit", "mount", "fstype",
                "mount_cmd", "test_dev", "scratch_dev", "fsck_enabled",
                "fsck_warn", "skip_list"):
        lines.append(f"{key + ':':<18}{header.get(key, '')}")
    lines.append(f"tests_processed: {sum(cats.values())}")
    lines.append("")
    lines.append("# Totals (mutually-exclusive categories; sum to tests_processed)")
    for cat in ORDER:
        lines.append(f"{HEADER_KEYS.get(cat, cat.lower())}: {cats.get(cat, 0)}")
    lines.append("")
    for cat in ORDER:
        names = sorted((n for n, t in merged.items() if t == cat), key=testnum)
        lines.append(f"# {cat} ({len(names)})")
        if names:
            for i in range(0, len(names), 16):
                lines.append(" ".join(names[i:i + 16]))
        lines.append("")
    lines.append("# Per-test status (diff-friendly: <testnum> <category>, sorted by number)")
    for name in sorted(merged, key=testnum):
        lines.append(f"{name} {merged[name]}")

    with open(args.out, "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"merged: {sum(cats.values())} tests -> {args.out}", file=sys.stderr)
    for cat in ORDER:
        print(f"  {cat.lower()}: {cats.get(cat, 0)}", file=sys.stderr)


if __name__ == "__main__":
    main()
