#!/bin/sh
set -eu

# shellcheck source=scripts/rocky-host-common.sh
. ./scripts/rocky-host-common.sh

warmups=${GINUX_ALLOCATOR_PARITY_WARMUPS:-2}
samples=${GINUX_ALLOCATOR_PARITY_SAMPLES:-10}
duration_ms=${GINUX_ALLOCATOR_PARITY_DURATION_MS:-5000}
workloads=${GINUX_ALLOCATOR_PARITY_WORKLOADS:-small-churn,mixed-sizes,calloc-realloc-aligned,cross-thread,large-reclaim,packaged-workload}
threads_csv=${GINUX_ALLOCATOR_PARITY_THREADS:-1,2,4}
out_dir=${GINUX_ALLOCATOR_PARITY_OUT_DIR:-.artifacts/allocator-parity}
accel_env=${ROCKY_QEMU_ACCEL:-tcg}

rocky_scp tests/fixtures/allocator-conformance.c \
    "$ROCKY_SSH_USER@127.0.0.1:/var/tmp/allocator-conformance.c"
rocky_scp tests/fixtures/allocator-parity-benchmark.c \
    "$ROCKY_SSH_USER@127.0.0.1:/var/tmp/allocator-parity-benchmark.c"
rocky_scp scripts/bench-allocator-parity-packaged.py \
    "$ROCKY_SSH_USER@127.0.0.1:/var/tmp/bench-allocator-parity-packaged.py"

rocky_ssh '
    set -eu
    rm -rf /var/tmp/ginux-allocator-source
    mkdir -p /var/tmp/ginux-allocator-source
    tar -xf /var/tmp/ginux-rpmbuild/SOURCES/ginux-0.1.0.tar.gz \
        -C /var/tmp/ginux-allocator-source --strip-components=1
    tar -xf /var/tmp/ginux-rpmbuild/SOURCES/ginux-0.1.0-vendor.tar.gz \
        -C /var/tmp/ginux-allocator-source
    cat >>/var/tmp/ginux-allocator-source/.cargo/config.toml <<"EOF"

[source.crates-io]
replace-with = "vendored-sources"

[source.vendored-sources]
directory = "vendor"
EOF
'

rocky_scp crates/ginux-allocator/src/lib.rs \
    "$ROCKY_SSH_USER@127.0.0.1:/var/tmp/ginux-allocator-source/crates/ginux-allocator/src/lib.rs"

rocky_ssh "
    set -eu
    cd /var/tmp/ginux-allocator-source
    export CARGO_TARGET_DIR=/var/tmp/ginux-rpmbuild/CARGO_TARGET
    RUSTFLAGS='-C link-arg=-Wl,-z,relro -C link-arg=-Wl,-z,now' \
        cargo build --offline --locked --release -p ginux-allocator
    allocator=/var/tmp/ginux-rpmbuild/CARGO_TARGET/release/libginux_allocator.so
    jemalloc=/usr/lib64/libjemalloc.so.2
    test -r \"\$allocator\"
    test -r \"\$jemalloc\"

    cc -O2 -Wall -Wextra -Werror -pthread /var/tmp/allocator-conformance.c \
        -ldl -o /var/tmp/allocator-conformance
    cc -std=c11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -pthread \
        /var/tmp/allocator-parity-benchmark.c -o /var/tmp/allocator-parity-benchmark
    chmod +x /var/tmp/bench-allocator-parity-packaged.py

    LD_PRELOAD=\"\$allocator\" /var/tmp/allocator-conformance

    report=/var/tmp/allocator-parity-results.tsv
    provenance=/var/tmp/allocator-parity-provenance.txt
    printf '%s\n' 'workload	allocator	threads	repetition	duration_ms	operations	elapsed_ns	ops_per_second	latency_ns	peak_rss_kib	live_requested_bytes	live_rss_delta_bytes	fragmentation_ratio' >\"\$report\"

    run_one() {
        alloc_kind=\$1
        w_name=\$2
        t_cnt=\$3
        dur=\$4
        case \"\$alloc_kind\" in
            native) preload='' ;;
            jemalloc) preload=\"\$jemalloc\" ;;
            ginux-guarded) preload=\"\$allocator\" ;;
            *) printf 'unknown allocator: %s\n' \"\$alloc_kind\" >&2; return 2 ;;
        esac
        if test \"\$w_name\" = packaged-workload; then
            if test -n \"\$preload\"; then
                LD_PRELOAD=\"\$preload\" python3 /var/tmp/bench-allocator-parity-packaged.py \"\$t_cnt\" \"\$dur\" 1
            else
                python3 /var/tmp/bench-allocator-parity-packaged.py \"\$t_cnt\" \"\$dur\" 1
            fi
        else
            if test -n \"\$preload\"; then
                LD_PRELOAD=\"\$preload\" /var/tmp/allocator-parity-benchmark \"\$w_name\" \"\$t_cnt\" \"\$dur\" 1
            else
                /var/tmp/allocator-parity-benchmark \"\$w_name\" \"\$t_cnt\" \"\$dur\" 1
            fi
        fi
    }

    append_row() {
        w_name=\$1
        alloc_kind=\$2
        t_cnt=\$3
        rep_num=\$4
        values=\$5
        dur=\$(printf '%s\n' \"\$values\" | sed -n 's/.*duration_ms=\([0-9]*\).*/\1/p')
        ops=\$(printf '%s\n' \"\$values\" | sed -n 's/.*operations=\([0-9]*\).*/\1/p')
        elapsed=\$(printf '%s\n' \"\$values\" | sed -n 's/.*elapsed_ns=\([0-9]*\).*/\1/p')
        rate=\$(printf '%s\n' \"\$values\" | sed -n 's/.*ops_per_second=\([0-9.]*\).*/\1/p')
        lat=\$(printf '%s\n' \"\$values\" | sed -n 's/.*latency_ns=\([0-9.]*\).*/\1/p')
        peak=\$(printf '%s\n' \"\$values\" | sed -n 's/.*peak_rss_kib=\([0-9]*\).*/\1/p')
        req=\$(printf '%s\n' \"\$values\" | sed -n 's/.*live_requested_bytes=\([0-9]*\).*/\1/p')
        res=\$(printf '%s\n' \"\$values\" | sed -n 's/.*live_rss_delta_bytes=\([0-9]*\).*/\1/p')
        frag=\$(printf '%s\n' \"\$values\" | sed -n 's/.*fragmentation_ratio=\([0-9.]*\).*/\1/p')
        test -n \"\$dur\" && test -n \"\$ops\" && test -n \"\$elapsed\" && \
            test -n \"\$rate\" && test -n \"\$lat\" && test -n \"\$peak\" && \
            test -n \"\$req\" && test -n \"\$res\" && test -n \"\$frag\"
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
            \"\$w_name\" \"\$alloc_kind\" \"\$t_cnt\" \"\$rep_num\" \"\$dur\" \
            \"\$ops\" \"\$elapsed\" \"\$rate\" \"\$lat\" \"\$peak\" \
            \"\$req\" \"\$res\" \"\$frag\" >>\"\$report\"
    }

    workloads_spaced=\$(printf '%s' '$workloads' | tr ',' ' ')
    threads_spaced=\$(printf '%s' '$threads_csv' | tr ',' ' ')

    for w_name in \$workloads_spaced; do
        for t_cnt in \$threads_spaced; do
            warm=1
            while test \"\$warm\" -le '$warmups'; do
                for alloc_kind in native jemalloc ginux-guarded; do
                    run_one \"\$alloc_kind\" \"\$w_name\" \"\$t_cnt\" '$duration_ms' >/dev/null
                done
                warm=\$((warm + 1))
            done

            rep=1
            while test \"\$rep\" -le '$samples'; do
                phase=\$(( (rep - 1) % 3 ))
                case \"\$phase\" in
                    0) order='native jemalloc ginux-guarded' ;;
                    1) order='jemalloc ginux-guarded native' ;;
                    *) order='ginux-guarded native jemalloc' ;;
                esac
                for alloc_kind in \$order; do
                    out=\$(run_one \"\$alloc_kind\" \"\$w_name\" \"\$t_cnt\" '$duration_ms')
                    append_row \"\$w_name\" \"\$alloc_kind\" \"\$t_cnt\" \"\$rep\" \"\$out\"
                done
                rep=\$((rep + 1))
            done
        done
    done

    alloc_sha=\$(sha256sum \"\$allocator\" | awk '{ print \$1 }')
    bench_sha=\$(sha256sum /var/tmp/allocator-parity-benchmark | awk '{ print \$1 }')
    {
        printf 'schema=1\n'
        printf 'environment=Rocky Linux 10 QEMU (%s)\n' '$accel_env'
        printf 'host_kernel=%s\n' \"\$(uname -r)\"
        printf 'host_arch=%s\n' \"\$(uname -m)\"
        printf 'host_vcpus=%s\n' \"\$(nproc)\"
        printf 'rustc_version=%s\n' \"\$(rustc --version)\"
        printf 'cc_version=%s\n' \"\$(cc --version | sed -n '1p')\"
        printf 'jemalloc_version=%s\n' \"\$(rpm -q jemalloc)\"
        printf 'allocator_sha256=%s\n' \"\$alloc_sha\"
        printf 'benchmark_sha256=%s\n' \"\$bench_sha\"
        printf 'warmups=%s\n' '$warmups'
        printf 'samples=%s\n' '$samples'
        printf 'duration_ms=%s\n' '$duration_ms'
        printf 'workloads=%s\n' '$workloads'
        printf 'threads=%s\n' '$threads_csv'
        printf 'cpu_affinity=worker_idx mod online_cpus (0..threads-1)\n'
        printf 'ordering=rotating interleaved native/jemalloc/ginux-guarded per repetition\n'
    } >\"\$provenance\"
"

mkdir -p "$out_dir"
rocky_scp \
    "$ROCKY_SSH_USER@127.0.0.1:/var/tmp/allocator-parity-results.tsv" \
    "$out_dir/results.tsv"
rocky_scp \
    "$ROCKY_SSH_USER@127.0.0.1:/var/tmp/allocator-parity-provenance.txt" \
    "$out_dir/provenance.txt"

wt_state=clean
if ! git diff --quiet || ! git diff --cached --quiet; then
    wt_state=dirty
fi
{
    printf 'source_commit=%s\n' "$(git rev-parse HEAD)"
    printf 'working_tree=%s\n' "$wt_state"
} >>"$out_dir/provenance.txt"

printf 'ALLOCATOR_PARITY_BENCH: PASS out_dir=%s\n' "$out_dir"
