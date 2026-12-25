#!/usr/bin/env python3
"""Judge one machine's log: native and container output must be the same, "== name" section by
section. Lines that begin with p<n> are the events of process n; only the order within one
process is compared, because the order between processes is not defined."""
import difflib
import re
import sys

scenario, path = sys.argv[1:3]
text = open(path, errors="replace").read().replace("\r", "")


def fail(why):
    print(f"FAIL {scenario}: {why}")
    print("\n".join("    " + line[:200] for line in text.splitlines()[-40:]))
    sys.exit(1)


def sections(part):
    out, name = {}, "-"
    for line in part.splitlines():
        if line.startswith("== "):
            name = line[3:]
            continue
        # rseq (293) is refused on purpose. Whether malloc asks for huge pages (madvise,
        # 233) depends on where the random heap address lies.
        if re.match(r"p\d+ (enter|leave) (293|233)\b", line):
            continue
        m = re.match(r"p\d+ ", line)
        key = m.group(0).strip() if m else ""
        if m and " signal 17 " in line:  # SIGCHLD: when it lands between two calls is a race
            key += " child signals"
        out.setdefault(name, {}).setdefault(key, []).append(line)
    return out


if "@@done" not in text:
    fail("the machine did not finish")
if "@@outside" in text:
    part = text.split("@@outside\n")[1].split("@@done")[0]
    oks = len(re.findall(r"^ok ", part, re.M))
    if re.search(r"^FAIL", part, re.M) or oks == 0 or "@@end" not in part:
        fail("see the log")
    print(f"ok {scenario}: {oks} checks")
    sys.exit(0)

native = sections(text.split("@@native\n")[1].split("@@ayana")[0])
inside = sections(text.split("@@ayana\n")[1].split("@@keeper")[0])
bad = 0
for name in native:
    a, b = native[name], inside.get(name, {})
    for key in sorted(set(a) | set(b)):
        diff = list(difflib.unified_diff(a.get(key, []), b.get(key, []), "native", "ayana", lineterm="", n=1))
        if diff:
            bad += 1
            print(f"FAIL {scenario}: {name}" + (f" ({key})" if key else ""))
            print("\n".join("    " + line[:200] for line in diff[2:42]))
lines = sum(len(v) for s in native.values() for v in s.values())
if bad or lines == 0:
    if lines == 0:
        fail("no output")
    sys.exit(1)
print(f"ok {scenario}: {len(native)} sections, {lines} lines the same")
