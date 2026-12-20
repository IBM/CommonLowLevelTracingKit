#!/usr/bin/env python3
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Evaluate the console logs of step_kernel_test.sh boots.

usage: kernel_test_report.py <out dir> <boot>=<expected suite|-> ...

For every boot directory <out dir>/<boot>/console.log it checks
  - that the guest finished (CLLTK_DONE marker) - otherwise hang/panic
  - the KTAP result of the expected KUnit suite
  - every report of the kernel's own checkers (BUG, WARNING, KASAN, UBSAN,
    lockdep, kmemleak, lockups, panics) and every clltk error message

Kernel reports are grouped by (kind, first clltk stack frame), so one defect
hit a thousand times is one finding. Writes <out dir>/summary.md and exits 1
if anything failed.
"""
import re
import sys
from collections import OrderedDict
from pathlib import Path

ANSI = re.compile(r"\x1b\[[0-9;]*m")
TIMESTAMP = re.compile(r"^\[\s*\d+\.\d+\]\s?")
HEADER = re.compile(
    r"(BUG: |WARNING: |UBSAN: |KASAN: |KFENCE: |Kernel panic|Oops|general protection fault|"
    r"unreferenced object|suspected memory leak|soft lockup|hard LOCKUP|detected stall|blocked for more than|"
    r"DEBUG_LOCKS_WARN_ON|detected field-spanning write|scheduling while atomic|"
    r"CommonLowLevelTracingKit:|CLLTK_[A-Z]+_FAILED|still in use at unload)"
)
END = re.compile(r"---\[ end trace|^CLLTK_STAGE|^\s*$")
# KCSAN reports contain blank lines and end with a line of '='
KCSAN_END = re.compile(r"^={20,}$|^CLLTK_STAGE")
# each racing access: "read to ... by task 78 on cpu 1:" / "race at unknown
# origin, with read to ...", followed by the stack of that access
KCSAN_ACCESS = re.compile(r"(read|write).* (by task|by interrupt|on cpu)|race at unknown origin")
OUR_FRAME = re.compile(r"([A-Za-z0-9_.]+)\+0x[0-9a-f]+/0x[0-9a-f]+ \[(clltk[a-z_]*|simple_tracing_test)\]")
OUR_SOURCE = re.compile(r"(\.\./)*((tracing_library|kernel_tracing_library|abstraction|c-vector)[^\s:]*:\d+)")


def clean(line):
    return TIMESTAMP.sub("", ANSI.sub("", line)).rstrip()


def normalize(title):
    title = re.sub(r"0x[0-9a-f]+", "0x…", title)
    title = re.sub(r"\b[0-9a-f]{8,}\b", "…", title)
    title = re.sub(r"(CPU#?|pid[:=] ?|/)\d+", r"\g<1>N", title)
    title = re.sub(r"\(size \d+\)", "(size N)", title)
    title = re.sub(r"\[\d+:\w+\]", "", title)
    title = re.sub(r"for \d+ seconds", "for N seconds", title)
    return title.strip()[:180]


def kind_of(title):
    for k in ("KCSAN", "KASAN", "UBSAN", "KFENCE", "unreferenced object", "suspected memory leak",
              "Kernel panic",
              "circular locking", "inconsistent lock state", "recursive locking",
              "Invalid wait context", "sleeping function called from invalid context",
              "scheduling while atomic", "field-spanning write", "soft lockup",
              "blocked for more than", "CommonLowLevelTracingKit", "_FAILED",
              "still in use at unload"):
        if k in title:
            return {"unreferenced object": "kmemleak", "suspected memory leak": "kmemleak",
                    "CommonLowLevelTracingKit": "clltk error",
                    "still in use at unload": "tracebuffer left open at unload",
                    "_FAILED": "module load/unload"}.get(k, k)
    return title.split(":")[0]


def kcsan_access_in_clltk(block):
    for k, line in enumerate(block):
        if KCSAN_ACCESS.search(line):
            for frame in block[k + 1:k + 3]:
                if frame.strip() and "+0x" in frame:
                    if OUR_FRAME.search(frame):
                        return True
                    break
    return False


# a backtrace frame without symbol: code of a module that is already unloaded
# (kmemleak scans after the test unloaded every clltk module)
UNLOADED_FRAME = re.compile(r"^\s*0x[0-9a-f]{8,}\s*$")
# where an interrupt entered: frames below it belong to the interrupted code
IRQ_BOUNDARY = re.compile(r"el1h_64_irq\+|el1_interrupt\+|</IRQ>")
# reports about the context a lock is taken in: clltk is only responsible if
# its code runs in that context or holds one of the locks
CONTEXT_KINDS = ("Invalid wait context", "inconsistent lock state", "circular locking",
                 "sleeping function called from invalid context", "scheduling while atomic",
                 "recursive locking")


# printk: a lock rule broken below it (console drivers, e.g. pl011 on 6.6
# with raw lock nesting checks) is the console's, whoever printed
PRINTK_FRAME = re.compile(r"\b(_printk|vprintk|vprintk_emit|vprintk_default)\+0x")


def clltk_in_context(block):
    """clltk code in the offending context: in the held locks or on the stack
    above the interrupt boundary, and not merely as a caller of printk."""
    in_printk = False
    for line in block:
        if IRQ_BOUNDARY.search(line):
            return False
        if PRINTK_FRAME.search(line):
            in_printk = True
        if OUR_FRAME.search(line):
            return not in_printk
    return False


def first_clltk_line(lines):
    """Index of the first stage that loads clltk code (every stage but kunit)."""
    for n, line in enumerate(lines):
        if "CLLTK_STAGE " in line and line.split("CLLTK_STAGE ", 1)[1].split()[0] != "kunit":
            return n
    return len(lines)


def parse_reports(lines):
    reports = []
    clltk_from = first_clltk_line(lines)
    i = 0
    while i < len(lines):
        line = lines[i]
        # tests that provoke an error on purpose mark its message
        if not HEADER.search(line) or "[expected in test]" in line:
            i += 1
            continue
        block = [line]
        kcsan = "KCSAN:" in line
        j = i + 1
        while j < len(lines) and j < i + 60:
            nxt = lines[j]
            if HEADER.search(nxt) and j > i + 3 and "WARNING: CPU" not in nxt:
                break
            if kcsan:
                if KCSAN_END.search(nxt):
                    break
            elif END.search(nxt) and j > i + 1:
                break
            block.append(nxt)
            j += 1
        location = ""
        for b in block:
            m = OUR_FRAME.search(b)
            if m:
                location = m.group(1)
                break
        if not location:
            for b in block:
                m = OUR_SOURCE.search(b)
                if m:
                    location = m.group(2)
                    break
        title = line
        # lockdep and "BUG: sleeping ..." put the useful text on the header
        # line; field-spanning writes on the line before the WARNING
        # KCSAN instruments the whole kernel. A race counts if one of the two
        # racing accesses is made by clltk code (the top frame of its stack);
        # a race between two accesses inside the kernel, with clltk only as a
        # caller further down, is listed but not counted
        kind = kind_of(title)
        if kind == "KCSAN" and not kcsan_access_in_clltk(block):
            kind = "KCSAN (kernel internal, not counted)"
        elif kind == "kmemleak" and "unreferenced object" in title and \
                not any(OUR_FRAME.search(b) or UNLOADED_FRAME.search(b) for b in block):
            # allocated by the kernel itself, not on a call path from clltk
            kind = "kmemleak (kernel internal, not counted)"
        elif kind in CONTEXT_KINDS and not clltk_in_context(block):
            # e.g. the kernel's console code in an interrupt that happened to
            # interrupt a tracepoint: clltk is not in the offending context
            kind += " (kernel internal, not counted)"
        elif i < clltk_from:
            # nothing of clltk was loaded yet: the kernel or the emulation
            # (e.g. a starved console thread during boot), listed only
            kind += " (before clltk was loaded, not counted)"
        reports.append((kind, normalize(title), location or "-", block))
        i = j
    # the "N new suspected memory leaks" line only counts if the leaked objects
    # themselves are missing from the log (they are judged one by one)
    if any("unreferenced object" in r[1] for r in reports):
        reports = [(k + " (summary, not counted)", t, l, b)
                   if k == "kmemleak" and "suspected memory leak" in t else (k, t, l, b)
                   for k, t, l, b in reports]
    return reports


def ktap(lines, suite):
    status, failed, current = None, [], None
    for line in lines:
        m = re.match(r"\s*# Subtest: (\S+)", line)
        if m:
            current = m.group(1)
            continue
        m = re.match(r"(\s*)(not ok|ok) \d+ (\S+)(.*)", line)
        if not m:
            continue
        indent, st, name, rest = m.groups()
        if name == suite and len(indent) <= 4:
            status = st
        elif current == suite and st == "not ok" and "# SKIP" not in rest:
            failed.append(name)
    return status or "missing", failed


def main():
    out = Path(sys.argv[1])
    boots = OrderedDict(a.split("=", 1) for a in sys.argv[2:])
    findings = OrderedDict()  # (kind, title, location) -> {"boots": set, "count": n, "block": [...]}
    rows = []
    failed = False
    for boot, suite in boots.items():
        log = out / boot / "console.log"
        lines = [clean(l) for l in log.read_text(errors="replace").splitlines()] if log.exists() else []
        done = any("CLLTK_DONE" in l for l in lines)
        stages = [l.split("CLLTK_STAGE ", 1)[1] for l in lines if "CLLTK_STAGE " in l]
        boot_state = "finished" if done else f"DIED in stage '{stages[-1] if stages else 'boot'}'"
        if suite not in ("-", "@faults"):
            st, failed_cases = ktap(lines, suite)
        else:
            st, failed_cases = "-", []
        reports = parse_reports(lines)
        if suite == "@faults":
            # fault injection boot: an allocation failure is unrecoverable in
            # clltk by contract, so its error message and the panic it causes
            # are the accepted end of this boot - every other report counts
            controlled = [r for r in reports if r[0] == "clltk error" or
                          (r[0] == "Kernel panic" and "CommonLowLevelTracingKit" in r[1])]
            # an unfinished boot is only accepted when clltk really panicked:
            # an error message followed by a hang is a finding
            # (checked on the lines: the panic directly follows clltk's error
            # message and is part of the same report block)
            panicked = any("Kernel panic" in line and "CommonLowLevelTracingKit" in line
                           for line in lines)
            reports = [(k + " (expected: injected fault, not counted)", t, l, b)
                       if (k, t, l, b) in controlled else (k, t, l, b) for k, t, l, b in reports]
            if panicked and not done:
                done = True
                boot_state = "stopped by clltk's panic on an injected fault (expected)"
        counted = [r for r in reports if "not counted" not in r[0]]
        ok = done and st in ("ok", "-") and not failed_cases and not counted
        failed |= not ok
        rows.append((boot, suite, boot_state, st, failed_cases, len(counted), ok))
        for kind, title, loc, block in reports:
            key = (kind, title, loc)
            f = findings.setdefault(key, {"boots": [], "count": 0, "block": block})
            f["count"] += 1
            if boot not in f["boots"]:
                f["boots"].append(boot)

    md = ["| boot | suite | guest | KUnit | failed cases | kernel reports | result |",
          "|---|---|---|---|---|---|---|"]
    for boot, suite, state, st, fc, nrep, ok in rows:
        md.append(f"| {boot} | {suite} | {state} | {st} | {', '.join(fc) or '-'} | {nrep} | "
                  f"{'PASS' if ok else 'FAIL'} |")
    md += ["", f"### Unique findings: {len(findings)}", "",
           "| # | kind | clltk location | report | hits | boots |", "|---|---|---|---|---|---|"]
    for n, ((kind, title, loc), f) in enumerate(findings.items(), 1):
        md.append(f"| {n} | {kind} | `{loc}` | {title.replace('|', '/')} | {f['count']} | "
                  f"{', '.join(f['boots'])} |")
    md += ["", "### First occurrence of each finding", ""]
    for n, ((kind, title, loc), f) in enumerate(findings.items(), 1):
        md += [f"<details><summary>{n}. {kind} at {loc}</summary>", "", "```",
               *f["block"][:40], "```", "</details>", ""]
    (out / "summary.md").write_text("\n".join(md) + "\n")
    print("\n".join(md[: md.index("### First occurrence of each finding")]))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
