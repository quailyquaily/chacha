"""Sample resident memory and measure process CPU time for each decoder."""
import os
import re
import select
import statistics
import subprocess
import sys
import time
from pathlib import Path

tmp = Path(sys.argv[1])
os.sched_setaffinity(0, {min(os.sched_getaffinity(0))})
cases = {}
for cc in ("ftlc", "gcc"):
    cases[cc] = [tmp / cc, tmp / "chat.sse", tmp / "chat.sse.txt", "1"]
for name in ("TextOnly", "Uniai"):
    cases[name] = [tmp / "go", "-test.run=^$", "-test.bench=^BenchmarkChacha$/^" + name + "$",
                   "-test.benchmem", "-test.cpu=1"]


def measure(cmd):
    start = time.monotonic()
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as proc:
        rollup = Path(f"/proc/{proc.pid}/smaps_rollup")
        rss = private = 0
        while True:
            pid, status, usage = os.wait4(proc.pid, os.WNOHANG)
            if pid:
                proc.returncode = os.waitstatus_to_exitcode(status)
                break
            try:
                fields = {line.split(':')[0]: int(line.split()[1])
                          for line in rollup.read_text().splitlines()[1:] if 'kB' in line}
                rss = max(rss, fields.get('Rss', 0))
                private = max(private, fields.get('Private_Clean', 0) + fields.get('Private_Dirty', 0))
            except (ProcessLookupError, FileNotFoundError):
                pass
            select.select([proc.stdout], [], [], 0.02)
        elapsed = time.monotonic() - start
        output = proc.stdout.read()
        if proc.returncode or not rss:
            raise RuntimeError(output)
    count = int(re.search(r'(\d+)\s+(?:ops|[\d.]+ ns/op)', output)[1])
    cpu = usage.ru_utime + usage.ru_stime
    return cpu * 1e6 / count, cpu * 100 / elapsed, rss, private


print("case        CPU us/op  CPU %  sampled peak RSS KiB  private KiB")
results = {name: [] for name in cases}
for _ in range(5):
    for name, cmd in cases.items():
        row = measure(cmd)
        results[name].append(row)
        print(f"{name:10} {row[0]:9.2f} {row[1]:6.1f} {row[2]:16} {row[3]:12}", flush=True)
print("Medians")
for name, rows in results.items():
    print(name, [round(statistics.median(col), 2) for col in zip(*rows)])
