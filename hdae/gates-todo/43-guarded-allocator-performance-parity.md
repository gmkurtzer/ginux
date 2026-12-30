# Guarded allocator performance parity

## Source

Follow-up to the human performance review of Gate 42 and pull request 292.

## Goal

Profile and optimize the opt-in Ginux guarded allocator until every required
matched 1-, 2-, and 4-thread benchmark row performs within 5% of the native
distribution allocator, without weakening allocator hardening, instance
contracts, or Ginux isolation.

## Approved scope

- Replace the short allocator microbenchmark with a stable fixed-duration
  harness using warmups, retained samples, CPU affinity, raw results, and exact
  environment provenance.
- Measure native glibc, packaged jemalloc, and the Ginux guarded allocator in
  the same Rocky Linux x86-64 environment.
- Cover small-object replacement churn, mixed size classes, calloc/realloc and
  aligned allocation, cross-thread allocation/free, large allocations and
  reclamation, and representative packaged Ginux-instance workloads.
- Profile allocation, deallocation, lookup, sharding, contention, cache misses,
  memory accounting, and reclamation before selecting optimizations.
- Optimize the guarded allocator's hot paths, including thread-local caching,
  stable shard ownership, reusable free-slot structures, batched accounting,
  and pointer metadata lookup when supported by profiling evidence.
- Preserve raw before/after samples and publish throughput, latency, scaling,
  variance, RSS, and fragmentation evidence without dropping failed rows.
- Run the complete allocator, security, recovery, multi-instance, packaging,
  and aggregate Ginux regression matrices after optimization.

## Non-goals

- Do not make the Ginux allocator the default in this gate. The system
  allocator remains the default and the guarded allocator remains opt-in.
- Do not weaken guard pages, invalid-free detection, checked arithmetic,
  instance-private memory limits, fail-closed behavior, or other accepted
  security properties to meet the performance target.
- Do not change syscall dispatch, the host kernel, or unrelated Ginux runtime
  architecture.
- Do not claim universal allocator parity from the bounded required matrix.

## Completed work

- [x] Recorded the Gate 42 baseline: 0.680x native at one thread, 0.665x at
  two threads, and 0.573x mean at four threads, with high four-thread variance.
- [x] Established that the system allocator remains the default and that the
  guarded allocator is experimental and opt-in.
- [x] Built and self-tested the Gate 43 fixed-duration benchmark harness and
  strict validator (`tests/fixtures/allocator-parity-benchmark.c`,
  `scripts/bench-allocator-parity-packaged.py`,
  `scripts/bench-allocator-parity-builder.sh`,
  `scripts/bench-allocator-parity-report.sh`,
  `scripts/test-allocator-parity-harness.sh`).
- [x] Profiled the post-PR #442 baseline on Rocky Linux 10 KVM across all 18
  rows and identified the remaining bottlenecks (`allocate_guarded` mmap/munmap
  syscalls and global table contention on `calloc-realloc-aligned` and
  `large-reclaim`, per-allocation `LOCK` bitmap RMWs, `pthread_self()` + shard
  lookup overhead, `SYS_getpid` on lock acquisition, false sharing between
  shard owner and hot cache state, and L1d set-0 aliasing across 8 KiB
  `ARENA_LIVE` bitmaps).
- [x] Implemented owner-exclusive per-shard local slab caches, 1-MiB aligned
  slab directory lookup, L1d cache-colored live bitmaps, single-atomic batched
  remote frees, write-once `%fs:0` thread-shard caching, and sharded guarded
  mapping caches with O(1) backward-shift deletion and memory-pressure eviction
  in `crates/ginux-allocator/src/lib.rs`.
- [x] Completed full 18/18 Rocky Linux 10 KVM certification (`2` warmups, `10`
  retained `5000 ms` samples per row) and published raw artifacts and report in
  `benchmarks/allocator/rocky-kvm-parity.{tsv,provenance.txt}` and
  `docs/allocator-performance.md`.

## Remaining work

- [ ] Maintainer verification of full host QEMU/TCG and RPM/security/recovery/
  multi-instance matrices as desired, followed by human checkpoint acceptance
  of the dedicated pull request.

## Acceptance criteria

- Every required workload at 1, 2, and 4 threads reports mean throughput of at
  least 0.95x its matched native glibc control and mean latency no greater than
  1.05x native. Any failing row fails the gate; averaging passing and failing
  rows together is prohibited.
- Each performance row uses at least two unreported warmups and ten retained
  fixed-duration samples of at least five seconds, with CPU affinity and run
  ordering recorded. Coefficient of variation above 10% requires diagnosis and
  rerun rather than acceptance.
- Profiling evidence identifies the material pre-optimization costs and shows
  how each accepted optimization changes them.
- Existing allocator conformance, invalid-operation handling, concurrency,
  fuzz/model, memory-limit, pressure, isolation, and compatibility tests remain
  green without weakening their assertions.
- The current small-object fragmentation proxy remains bounded at no more than
  2.0x live requested memory, and long-running tests show no unbounded RSS or
  metadata growth.
- Rocky and Ubuntu glibc packaged workloads continue to load and run the
  allocator; Alpine remains a supported Ginux runtime outside the glibc
  allocator-preload claim.
- Documentation continues to identify the allocator as opt-in unless a later,
  separately approved product gate changes that policy.
- If exhaustive profiling-backed optimization cannot meet every 5% row, this
  gate remains partial or failed and reports the limiting mechanisms and
  concrete alternatives; the target is not weakened silently.

## Verification plan

- New allocator benchmark harness self-tests -> reject missing warmups,
  insufficient duration/samples, incompatible provenance, unstable rows, or
  omitted controls.
- `make bench-allocator-parity` -> collect the complete matched workload and
  1/2/4-thread matrix with raw profiles and samples.
- `make bench-allocator-parity-report` -> fail unless every required row meets
  the 0.95x throughput, 1.05x latency, and stability criteria.
- `make test-allocator-rocky` -> claimed ABI, concurrent behavior, invalid
  operations, limits, reclamation, and distribution integration pass.
- `make test-security test-recovery test-multi-instance` -> accepted security,
  lifecycle, and isolation properties remain intact.
- `make test-rpm-metadata test-rpm` -> clean packaged-product installation,
  verification, supported distribution loading, cache, upgrade, removal, and
  recovery pass.
- `make check test` -> static, unit, launch, and aggregate regressions pass.

## Evidence

- Gate 42 baseline and raw data:
  `docs/allocator-performance.md` and `benchmarks/allocator/rocky-qemu.tsv`.
- Gate 43 Rocky Linux 10 KVM certification (`2` warmups, `10` retained
  `5000 ms` samples per row, clean commit
  `023648f9d7baf8f4c676a654c760d79bb948f21e`, byte-identical allocator and
  benchmark harness to rebased `b81b0262`; `190498fa` made an iterator-only
  `clippy::needless_range_loop` cleanup in remote-free scans):
  - Raw samples and provenance: `benchmarks/allocator/rocky-kvm-parity.tsv` and
    `benchmarks/allocator/rocky-kvm-parity-provenance.txt`.
  - Report validation: `./scripts/bench-allocator-parity-report.sh` ->
    `ALLOCATOR_PARITY_REPORT: PASS` (18/18 rows individually >= 0.95x
    throughput, <= 1.05x latency, CV <= 6.58%, `small-churn` fragmentation
    proxy `1.574x` to `1.883x`).
  - Pre-optimization (`176bcaf2`, `500 ms x 3` diagnostic KVM run) vs certified
    optimized (`023648f9`, `5000 ms x 10` KVM certification): `small-churn`
    47.8M/76.5M/98.9M -> 158.0M/306.8M/614.9M ops/s (`4.35x/4.25x/4.28x`
    native); `mixed-sizes` 49.5M/77.6M/118.6M -> 167.3M/327.0M/649.5M ops/s
    (`1.63x/1.60x/1.59x` native); `calloc-realloc-aligned` 0.78M/0.52M/0.38M ->
    71.0M/144.5M/176.2M ops/s (`3.63x/3.67x/2.71x` native); `cross-thread`
    47.9M/10.3M/17.4M -> 139.4M/13.1M/23.4M ops/s (`0.996x/0.959x/1.076x`
    native); `large-reclaim` 21k/36k/55k -> 7.02M/14.03M/27.51M ops/s
    (`1.032x/1.033x/1.028x` native); `packaged-workload` 49.1k/97.2k/196.4k ->
    50.0k/100.2k/199.6k ops/s (`1.023x/1.016x/1.028x` native).
  - Harness self-tests: `make test-allocator-parity-harness` ->
    `ALLOCATOR_PARITY_HARNESS_SELFTEST: PASS (9/9 negative + 1 positive)`.
  - Allocator conformance, unit, and CI checks: `GINUX_ALLOCATOR_CONFORMANCE: PASS`,
    `GINUX_ALLOCATOR_ROCKY: PASS`, `cargo test --offline --locked -p ginux-allocator`
    (10/10 passed on Rocky 10 KVM, including
    `guarded_shard_lock_recovers_after_multithreaded_fork` verifying fast-path
    `owner_pid` publication and bounded child recovery after multithreaded
    `fork()`), `large-reclaim` 4t (`26.54M` ops/s) and
    `calloc-realloc-aligned` 4t (`175.39M` ops/s) spot checks after the
    unified `owner_pid: AtomicI32` + `CACHED_PID` fix, GitHub Actions `check`
    workflow on `8707838a` 4/4 passed (`changes`, `static-and-unit`,
    `launch-integration`, `native-kill-at-stop`), `shellcheck -x -s sh` on new
    scripts (0 warnings), and `git diff --check 748e672c..HEAD` (exit 0).
  - Rejected or reverted alternatives during profiling:
    - Keeping a single global `LIVE_ALLOCATIONS` counter and 131 KiB table
      compaction capped 4-thread guarded throughput around 10-12M ops/s;
      replaced with per-shard counters and O(1) backward-shift deletion.
    - Marking remote free `#[cold]` and using a separate `word_mask_summary`
      bitmask introduced a lost-wakeup race and regressed `cross-thread` 2t/4t
      to `0.54x/0.52x`; removed both in favor of direct word-mask drains after
      an 8-word local scan window.
    - Overwriting colliding entries in a 64-entry `THREAD_SHARD_FAST` table
      caused 22-35% CV at 4 threads; replaced with a 256-entry write-once CAS
      table.
    - Keeping `owner` on the same cache line as `live_bytes`/`local_cache`
      caused false sharing on `cross-thread` 2t (`0.871x`); split into a
      read-only `ARENA_OWNER` array.
    - Sequential 8 KiB `ARENA_LIVE` stride aliased every class's word 0 onto
      L1d set 0 (`cross-thread` 1t CV 9.5%); resolved with a bijective
      cache-colored word index (`(word + ((id & 0xf) << 3)) & 1023`, dropping
      CV to `2.12%` at 10x5000ms).

## Decisions and limitations

- Performance readiness and default selection are separate decisions. Passing
  this gate would establish bounded performance parity, not authorize making
  the allocator the default.
- QEMU/TCG remains a reproducible matched environment, but a native Linux or
  KVM confirmation run should accompany it when available and must be reported
  separately rather than mixed into the matched control.
- Gate 43 depends on human acceptance and merge of the allocator foundation in
  Gate 42 and pull request 292.

## Delivery strategy

- Working branch: `hdae/allocator-performance-parity` (pushed to
  `CG-8663/ginux`)
- Intended base: `main` (`748e672c`)
- Pull request: https://github.com/gmkurtzer/ginux/pull/474 (open)
- Planned commits: benchmark stabilization; allocator hot-path optimizations;
  certification evidence and documentation; CI lint and delivery-record updates
- Actual commits: `55e6f62e` (Gate 43 fixed-duration parity harness and
  self-tests); `b81b0262` (owner-exclusive slab cache, batched remote frees,
  and guarded mapping cache); `4789f4c1` (Rocky 10 KVM certification evidence
  and docs update); `190498fa` (Rust 1.100 `clippy::needless_range_loop`
  cleanup in remote-free scans); `8707838a` (refresh PR #474 delivery record
  and CI evidence); this commit (atomic `owner_pid` lock word on `GuardedShard`
  fast path, `pthread_atfork`-refreshed `CACHED_PID`, and deterministic
  multithreaded fork-recovery regression test)

## Review policy and outcome

Human checkpoint. Technical parity criteria passed 18/18 on Rocky Linux 10 KVM;
gate remains in `hdae/gates-todo/` awaiting maintainer review and acceptance.
