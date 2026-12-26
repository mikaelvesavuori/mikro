#!/usr/bin/env python3
"""
rss-bench external sampler — the OS half of the measurement.

    sampler.py <pid> <out.csv> [interval_s]

Appends one CSV row per interval until the pid exits:

    ts,rss_kb,hwm_kb,fds

Linux: reads /proc/<pid>/status (VmRSS, VmHWM) and counts /proc/<pid>/fd.
macOS: ps -o rss= for rss (hwm unavailable -> repeats rss) and
       lsof -p for the fd count.
"""
import csv
import os
import subprocess
import sys
import time


def sample_linux(pid):
    rss = hwm = None
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            if line.startswith("VmRSS:"):
                rss = int(line.split()[1])
            elif line.startswith("VmHWM:"):
                hwm = int(line.split()[1])
    fds = len(os.listdir(f"/proc/{pid}/fd"))
    return rss, hwm, fds


def sample_macos(pid):
    out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True)
    rss = int(out.strip())
    fds = int(subprocess.check_output(
        f"lsof -p {pid} 2>/dev/null | tail -n +2 | wc -l",
        shell=True, text=True).strip())
    return rss, rss, fds


def main():
    pid = int(sys.argv[1])
    out_path = sys.argv[2]
    interval = float(sys.argv[3]) if len(sys.argv) > 3 else 1.0
    linux = os.path.exists("/proc")
    with open(out_path, "a", newline="") as f:
        w = csv.writer(f)
        w.writerow(["ts", "rss_kb", "hwm_kb", "fds"])
        while True:
            try:
                rss, hwm, fds = (sample_linux(pid) if linux else sample_macos(pid))
            except (FileNotFoundError, PermissionError, subprocess.CalledProcessError):
                break  # process exited
            w.writerow([f"{time.time():.1f}", rss, hwm, fds])
            f.flush()
            time.sleep(interval)


if __name__ == "__main__":
    main()
