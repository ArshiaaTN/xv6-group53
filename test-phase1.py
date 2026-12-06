#!/usr/bin/env python3
"""Boot xv6 and check the phase-one console evidence on a Linux build host."""

import argparse
import os
import re
import select
import subprocess
import time


class Console:
    def __init__(self, process):
        self.process = process
        self.pending = b""

    def read_until(self, marker, seconds=120):
        deadline = time.monotonic() + seconds
        while marker not in self.pending:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.process.stdout], [], [], left)[0]:
                raise RuntimeError(f"timed out waiting for {marker!r}")
            data = os.read(self.process.stdout.fileno(), 4096)
            if not data:
                raise RuntimeError(f"QEMU stopped before {marker!r}")
            self.pending += data
            print(data.decode(errors="replace"), end="", flush=True)
            if b"panic:" in self.pending:
                raise RuntimeError("kernel panic")
        end = self.pending.index(marker) + len(marker)
        result, self.pending = self.pending[:end], self.pending[end:]
        return result.decode(errors="replace").replace("\r", "")

    def send(self, data):
        self.process.stdin.write(data)
        self.process.stdin.flush()

    def command(self, name, expected, seconds=120):
        self.send(name.encode() + b"\n")
        output = self.read_until(b"$ ", seconds)
        if expected not in output or "FAIL" in output:
            raise RuntimeError(f"{name} did not report {expected}")
        return output


def verify_process_listing(console, scheduler):
    ps = console.command("ps", "PID PPID STATE SIZE NAME")
    # The prompt is printed just before sh blocks in console read.
    time.sleep(0.15)
    console.send(b"\x10")
    dump = console.read_until(b" sh", 15)
    dump += console.read_until(b"\n", 15)
    if scheduler == "CFS":
        if not re.search(r"sh nice=0 vruntime=\d+", dump):
            raise RuntimeError("CFS procdump is missing nice or vruntime")
    for pid, name in ((1, "init"), (2, "sh")):
        if not re.search(rf"^{pid} \d+ SLEEPING \d+ {name}\b", ps, re.M):
            raise RuntimeError(f"ps is missing sleeping {name}")
        if not re.search(rf"^{pid} sleep +{name}\b", dump, re.M):
            raise RuntimeError(f"Ctrl+P is missing sleeping {name}")
    print("host: ps and Ctrl+P agree on PID, state, and name of init and sh")


def verify_mlfq(trace):
    user_output = re.sub(r"mlfq: [^\n]*\n", "", trace)
    workers = re.findall(r"test workers queue=(\d) pids=(\d+),(\d+),(\d+)", user_output)
    if [row[0] for row in workers] != ["3", "2", "2", "1"]:
        raise RuntimeError("missing MLFQ worker identifiers")
    for queue, first, _, _ in (workers[0], workers[1], workers[3]):
        if not re.search(rf"^{first} \d+ RUNNING \d+ ps {queue} 0 7 100$", user_output, re.M):
            raise RuntimeError(f"ps did not show PID {first} in queue {queue}")
    rr = set(workers[-1][1:])
    for pid in rr:
        for parent_queue in (3, 2):
            before = f"pid={pid} queue={parent_queue} wait=799"
            after = f"pid={pid} promoted to queue={parent_queue - 1} after 800 ticks"
            if not re.search(re.escape(before) + r"[\s\S]*?" + re.escape(after), trace):
                raise RuntimeError(f"missing aging boundary for PID {pid}")
    expired = [(pid, int(ticks)) for pid, ticks in
               re.findall(r"pid=(\d+) RR quantum=(\d+)", trace) if pid in rr]
    ids = [pid for pid, _ in expired]
    if len(ids) < 6 or set(ids[:3]) != rr or ids[:3] != ids[3:6]:
        raise RuntimeError("RR did not complete two rotations across all workers")
    if any(ticks != 5 for _, ticks in expired):
        raise RuntimeError("unexpected RR quantum")
    if not any(pid in rr and int(wait) > 0 for pid, wait in
               re.findall(r"rr pick pid=(\d+) wait=(\d+)", trace)):
        raise RuntimeError("RR queue waiting time was not counted")

    mixed = trace.split("SJF (confidence 0, 50, 100)", 1)[1].split("RR (two", 1)[0]
    draws = re.findall(r"sjf pid=(\d+) burst=(\d+) confidence=(\d+) draw=(\d+)", mixed)
    if not {0, 50}.issubset({int(confidence) for _, _, confidence, _ in draws}):
        raise RuntimeError("missing mixed-confidence SJF draws")
    if not any(int(draw) > int(confidence) for _, _, confidence, draw in draws):
        raise RuntimeError("SJF did not reject any candidate")
    longest = workers[2][1]
    if f"sjf pick pid={longest} fallback=1" not in mixed:
        raise RuntimeError("SJF fallback was not observed")
    print("host: exact aging boundaries, RR rotation and quantum, SJF fallback, and ps verified")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scheduler", choices=("RR", "MLFQ", "CFS"))
    parser.add_argument("cpus", type=int, choices=range(1, 9))
    parser.add_argument("--fast-clock", action="store_true", help="use QEMU instruction counting")
    parser.add_argument("--regression", action="store_true", help="also run xv6 regression tests")
    args = parser.parse_args()
    scheduler, cpus = args.scheduler, args.cpus
    options = ["make", "-s", "qemu", f"SCHEDULER={scheduler}", f"CPUS={cpus}"]
    # Full tracing on SMP can interleave with per-character guest output.
    if scheduler == "MLFQ" and cpus == 1:
        options.append("MLFQ_TRACE=1")
    if args.fast_clock:
        options.append("QEMU_EXTRA=-icount shift=8,sleep=off")

    process = subprocess.Popen(options, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
    console = Console(process)
    try:
        console.read_until(b"$ ")
        verify_process_listing(console, scheduler)
        console.command("getprocstest", "getprocstest: PASS")
        if scheduler == "MLFQ":
            output = console.command(f"mlfqtest {cpus}", "mlfqtest: PASS", 470)
            if cpus == 1:
                verify_mlfq(output)
            if args.regression:
                for test in ("forkfork", "exitwait", "reparent", "twochildren", "sharedfd"):
                    console.command(f"usertests {test}", "ALL TESTS PASSED")
        elif cpus == 1:
            console.command("cfstest rr" if scheduler == "RR" else "cfstest", "cfstest: PASS")
        elif scheduler == "CFS":
            console.command(f"cfstest smp {cpus}", "cfstest smp: PASS")
        if args.regression and scheduler != "MLFQ":
            console.command("usertests -q", "ALL TESTS PASSED", 300)
        print(f"host: PASS {scheduler} CPUS={cpus}")
    finally:
        if process.poll() is None:
            try:
                console.send(b"\x01x")
                process.wait(timeout=5)
            except (BrokenPipeError, subprocess.TimeoutExpired):
                process.terminate()
                process.wait(timeout=5)


if __name__ == "__main__":
    main()
