# Ginux allocator performance

This matched Rocky Linux 10 x86-64 QEMU/TCG run compares the native distribution allocator, Rocky packaged jemalloc, and the opt-in Ginux allocator. Each row contains five retained samples from the same guest. Results characterize this fixture only; they are not a universal allocator claim.

| Threads | Allocator | Samples | Mean ops/s | Stddev | Mean ns/op | Mean peak RSS KiB | Mean live RSS/requested | Versus native |
|---:|---|---:|---:|---:|---:|---:|---:|---:|
| 1 | native | 5 | 2062505 | 34889 | 485.0 | 2220 | 1.043x | 1.000x |
| 1 | jemalloc | 5 | 7925321 | 2371273 | 143.1 | 12338 | 8.507x | 3.843x |
| 1 | ginux-guarded | 5 | 1402030 | 25004 | 713.4 | 6469 | 1.786x | 0.680x |
| 2 | native | 5 | 3999126 | 34758 | 250.1 | 2866 | 1.080x | 1.000x |
| 2 | jemalloc | 5 | 16543941 | 1399531 | 60.8 | 16450 | 8.475x | 4.137x |
| 2 | ginux-guarded | 5 | 2658915 | 57578 | 376.2 | 11078 | 1.666x | 0.665x |
| 4 | native | 5 | 6982580 | 853561 | 145.3 | 4122 | 1.064x | 1.000x |
| 4 | jemalloc | 5 | 30972323 | 934879 | 32.3 | 25070 | 8.630x | 4.436x |
| 4 | ginux-guarded | 5 | 4002184 | 1316581 | 277.1 | 19107 | 1.580x | 0.573x |

Raw samples and exact environment provenance are retained under `benchmarks/allocator/`. The benchmark keeps a touched 16-4096 byte working set while replacing allocations, and reports throughput, latency, peak RSS, and live-set RSS/requested as a bounded fragmentation proxy. It does not represent every application allocation pattern.

## Gate 43 Rocky Linux 10 KVM parity certification

Reported separately from the Gate 42 QEMU/TCG baseline above, this matched Rocky Linux 10 x86-64 QEMU/KVM certification run (`4 vCPUs`, `4096 MiB`, kernel `6.12.0-211.16.1.el10_2.0.1.x86_64`, `rustc 1.97.1`, `GCC 14.4.1`, `jemalloc 5.3.0`) compares native glibc, packaged jemalloc, and the opt-in Ginux guarded allocator across all six Gate 43 workloads at 1, 2, and 4 threads (`2` unreported warmups, `10` retained `5000 ms` fixed-duration samples per row, CPU affinity `worker_idx mod online_cpus`, rotating interleaved `native`/`jemalloc`/`ginux-guarded` ordering). The run executed from clean pre-rebase commit `023648f9d7baf8f4c676a654c760d79bb948f21e` (byte-identical allocator and benchmark harness to rebased commit `b81b0262`; `190498fa` replaced two index loops with `.iter().enumerate().take(mask_words)` for Rust 1.100 clippy, and the follow-up fork-safety fix unified `GuardedShard` onto a single `owner_pid: AtomicI32` lock word using a `pthread_atfork`-refreshed `CACHED_PID`, verified at `26.5M` ops/s `large-reclaim` 4t and `175.4M` ops/s `calloc-realloc-aligned` 4t on Rocky 10 KVM).

The Ginux guarded allocator remains experimental and opt-in; the native system allocator remains the default. Passing this bounded matrix does not claim universal allocator parity or change default allocator policy.

| Workload | Threads | Native ops/s (CV%) | Native ns/op | Native RSS KiB | jemalloc vs native | Guarded ops/s (CV%) | Guarded ns/op | Guarded RSS KiB | Frag | Throughput vs native | Latency vs native | Gate 43 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| small-churn | 1 | 36310842 (0.93%) | 27.5 | 2386 | 4.781x | 158022572 (0.78%) | 6.3 | 4925 | 1.883x | 4.352x | 0.230x | PASS |
| small-churn | 2 | 72120227 (0.29%) | 13.9 | 3093 | 4.695x | 306768355 (1.92%) | 3.3 | 5784 | 1.676x | 4.254x | 0.235x | PASS |
| small-churn | 4 | 143655638 (0.35%) | 7.0 | 4368 | 4.711x | 614931969 (0.69%) | 1.6 | 7222 | 1.574x | 4.281x | 0.234x | PASS |
| mixed-sizes | 1 | 102888588 (1.89%) | 9.7 | 2065 | 0.981x | 167326348 (3.58%) | 6.0 | 4580 | 1.679x | 1.626x | 0.615x | PASS |
| mixed-sizes | 2 | 204248654 (0.94%) | 4.9 | 2405 | 0.968x | 326992330 (1.92%) | 3.1 | 5014 | 1.412x | 1.601x | 0.625x | PASS |
| mixed-sizes | 4 | 409878623 (0.97%) | 2.4 | 3317 | 0.967x | 649520917 (1.64%) | 1.5 | 5735 | 1.328x | 1.585x | 0.631x | PASS |
| calloc-realloc-aligned | 1 | 19523863 (0.21%) | 51.2 | 2195 | 3.967x | 70958275 (2.56%) | 14.1 | 4291 | 51.400x | 3.634x | 0.275x | PASS |
| calloc-realloc-aligned | 2 | 39378090 (0.26%) | 25.4 | 2360 | 4.043x | 144462875 (1.15%) | 6.9 | 4474 | 29.100x | 3.669x | 0.273x | PASS |
| calloc-realloc-aligned | 4 | 65024298 (2.77%) | 15.4 | 3135 | 3.103x | 176170665 (2.09%) | 5.7 | 4720 | 16.225x | 2.709x | 0.369x | PASS |
| cross-thread | 1 | 139939949 (2.40%) | 7.2 | 1697 | 0.895x | 139421636 (2.12%) | 7.2 | 4129 | 1.562x | 0.996x | 1.003x | PASS |
| cross-thread | 2 | 13661354 (9.23%) | 73.9 | 3256 | 1.556x | 13103873 (5.59%) | 76.5 | 14418 | 0.739x | 0.959x | 1.036x | PASS |
| cross-thread | 4 | 21746592 (1.39%) | 46.0 | 5517 | 1.992x | 23406638 (4.11%) | 42.8 | 24706 | 0.416x | 1.076x | 0.930x | PASS |
| large-reclaim | 1 | 6808512 (4.30%) | 147.1 | 5664 | 0.637x | 7023966 (6.58%) | 142.9 | 8194 | 1.055x | 1.032x | 0.972x | PASS |
| large-reclaim | 2 | 13578103 (4.19%) | 73.8 | 9661 | 0.630x | 14032478 (5.24%) | 71.4 | 12096 | 1.049x | 1.033x | 0.968x | PASS |
| large-reclaim | 4 | 26768363 (2.80%) | 37.4 | 17624 | 0.632x | 27507099 (2.62%) | 36.4 | 20106 | 1.034x | 1.028x | 0.973x | PASS |
| packaged-workload | 1 | 48881 (1.12%) | 20460.2 | 17208 | 1.004x | 50015 (0.57%) | 19994.8 | 21354 | 0.000x | 1.023x | 0.977x | PASS |
| packaged-workload | 2 | 98620 (0.41%) | 10140.1 | 17203 | 0.993x | 100237 (0.82%) | 9976.9 | 21369 | 0.000x | 1.016x | 0.984x | PASS |
| packaged-workload | 4 | 194126 (0.99%) | 5151.7 | 17210 | 1.003x | 199550 (0.50%) | 5011.4 | 21338 | 0.000x | 1.028x | 0.973x | PASS |

Raw samples and provenance are retained under `benchmarks/allocator/rocky-kvm-parity.tsv` and `benchmarks/allocator/rocky-kvm-parity-provenance.txt`, and validated directly by `./scripts/bench-allocator-parity-report.sh`.
