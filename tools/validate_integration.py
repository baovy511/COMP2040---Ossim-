#!/usr/bin/env python3
"""Exercise all mixed-workload CPU/memory/disk combinations with small memory.

For sanitizer validation first compile:
cc -std=c99 -Wall -Wextra -Werror -O1 -g -Iinclude \
  -fsanitize=address,undefined -fno-omit-frame-pointer src/*.c \
  -o tmp/validation/ossim_sanitized
"""
import argparse
import itertools
from pathlib import Path
import shlex
import subprocess


ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="./ossim")
    parser.add_argument("--log", help="Save every command and its completion status")
    args = parser.parse_args()
    binary = str((ROOT / args.binary).resolve())
    lines = []
    combinations = itertools.product(
        ("fcfs", "rr", "sjf", "srtf", "prio", "mlfq"),
        ("fifo", "lru", "clock"),
        ("fcfs", "sstf", "scan", "clook"),
        (1, 3),
    )
    for scheduler, replacement, disk, frames in combinations:
        command = [binary, "workloads/mixed.txt", "--sched", scheduler,
                   "--quantum", "2", "--replace", replacement,
                   "--disk", disk, "--frames", str(frames)]
        result = subprocess.run(command, cwd=ROOT, text=True, capture_output=True, timeout=30)
        lines.append("$ " + shlex.join([args.binary] + command[1:]))
        if result.returncode or "finished=4/4" not in result.stdout or result.stderr:
            raise SystemExit("Failed: " + lines[-1] + "\n" + result.stdout + result.stderr)
        lines.append("PASS: finished=4/4; exit=0; no stderr diagnostics")
    message = "144 integration combinations passed."
    lines.append(message)
    if args.log:
        log = ROOT / args.log
        log.parent.mkdir(parents=True, exist_ok=True)
        log.write_text("\n".join(lines) + "\n")
    print(message)


if __name__ == "__main__":
    main()
