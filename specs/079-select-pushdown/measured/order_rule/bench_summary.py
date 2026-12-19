import re
import statistics
import sys

lines = open(sys.argv[1]).read().splitlines()
times = {}
counts = {}
tag = None
pending = False
for line in lines:
    m = re.match(r'^Q (\S+) (true|false)$', line)
    if m:
        tag = (m.group(1), m.group(2))
        pending = False
        continue
    if tag and re.match(r'^\d+\|', line):
        counts.setdefault(tag, set()).add(line)
        pending = True
        continue
    m = re.match(r'^Run Time \(s\): real ([0-9.]+)', line)
    if m and tag and pending:
        times.setdefault(tag, []).append(float(m.group(1)))
        tag = None
        pending = False
labels = []
for k in times:
    if k[0] not in labels:
        labels.append(k[0])
print(f"{'query':<12} {'on (median s)':>14} {'off (median s)':>15} {'x':>7}  results equal")
for label in labels:
    on = times.get((label, 'true'), [])
    off = times.get((label, 'false'), [])
    eq = counts.get((label, 'true')) == counts.get((label, 'false')) and len(counts.get((label, 'true'), ())) == 1
    mon, moff = statistics.median(on), statistics.median(off)
    print(f"{label:<12} {mon:>14.3f} {moff:>15.3f} {moff / mon:>7.1f}  {eq}  (on {on}, off {off})")
