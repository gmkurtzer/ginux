#!/usr/bin/env python3
"""Fixed-duration packaged Python 3 allocator workload for Gate 43 parity."""

import json
import multiprocessing
import os
import resource
import sys
import time


def pin_cpu(worker_idx: int, pin_cpus: bool) -> None:
    if not pin_cpus or not hasattr(os, "sched_setaffinity"):
        return
    cpus = sorted(os.sched_getaffinity(0))
    if cpus:
        os.sched_setaffinity(0, {cpus[worker_idx % len(cpus)]})


def build_payload(seed: int) -> dict:
    return {
        "seed": seed,
        "items": [
            {
                "id": f"item-{seed}-{i}",
                "tags": [f"t{j}" for j in range(6)],
                "metrics": {"a": i * 3, "b": (i + seed) % 97, "c": f"v{i}"},
            }
            for i in range(24)
        ],
    }


def worker_loop(
    worker_idx: int,
    duration_ms: int,
    pin_cpus: bool,
    ready_barrier,
    start_barrier,
    stop_barrier,
    result_queue,
) -> None:
    pin_cpu(worker_idx, pin_cpus)
    seed_docs = [json.dumps(build_payload(worker_idx * 32 + i)) for i in range(8)]
    ready_barrier.wait()
    start_barrier.wait()

    deadline = time.monotonic_ns() + duration_ms * 1_000_000
    ops = 0
    checksum = 0
    while True:
        for step in range(16):
            raw = seed_docs[(ops + step) & 7]
            parsed = json.loads(raw)
            parsed["items"].reverse()
            encoded = json.dumps(parsed)
            checksum ^= len(encoded)
        ops += 16
        if time.monotonic_ns() >= deadline:
            break

    stop_barrier.wait()
    peak_kib = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    result_queue.put((ops, checksum, peak_kib))


def main() -> int:
    if len(sys.argv) < 3 or len(sys.argv) > 4:
        sys.stderr.write(
            "usage: bench-allocator-parity-packaged.py <threads> <duration_ms> [pin_cpus]\n"
        )
        return 2

    threads = int(sys.argv[1])
    duration_ms = int(sys.argv[2])
    pin_cpus = True if len(sys.argv) < 4 else (int(sys.argv[3]) != 0)
    if threads < 1 or threads > 16 or duration_ms < 100 or duration_ms > 300000:
        sys.stderr.write("invalid threads or duration_ms\n")
        return 2

    ctx = multiprocessing.get_context("fork")
    ready_barrier = ctx.Barrier(threads + 1)
    start_barrier = ctx.Barrier(threads + 1)
    stop_barrier = ctx.Barrier(threads + 1)
    result_queue = ctx.Queue()

    procs = [
        ctx.Process(
            target=worker_loop,
            args=(
                i,
                duration_ms,
                pin_cpus,
                ready_barrier,
                start_barrier,
                stop_barrier,
                result_queue,
            ),
        )
        for i in range(threads)
    ]
    for proc in procs:
        proc.start()

    ready_barrier.wait()
    start_ns = time.monotonic_ns()
    start_barrier.wait()
    stop_barrier.wait()
    end_ns = time.monotonic_ns()

    total_ops = 0
    total_checksum = 0
    peak_rss_kib = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    for _ in range(threads):
        ops, checksum, worker_rss = result_queue.get()
        total_ops += ops
        total_checksum ^= checksum
        if worker_rss > peak_rss_kib:
            peak_rss_kib = worker_rss

    for proc in procs:
        proc.join()
        if proc.exitcode != 0:
            sys.stderr.write(f"packaged worker failed with exitcode={proc.exitcode}\n")
            return 4

    elapsed_ns = max(1, end_ns - start_ns)
    ops_per_second = (total_ops * 1_000_000_000.0) / elapsed_ns
    latency_ns = elapsed_ns / total_ops if total_ops > 0 else 0.0
    print(
        f"workload=packaged-workload threads={threads} duration_ms={duration_ms} "
        f"operations={total_ops} elapsed_ns={elapsed_ns} "
        f"ops_per_second={ops_per_second:.2f} latency_ns={latency_ns:.2f} "
        f"peak_rss_kib={peak_rss_kib} live_requested_bytes=0 "
        f"live_rss_delta_bytes=0 fragmentation_ratio=0.0000 checksum={total_checksum}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
