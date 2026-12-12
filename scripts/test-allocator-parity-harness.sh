#!/bin/sh
set -eu

test_dir=$(mktemp -d "${TMPDIR:-/tmp}/ginux-allocator-parity-test.XXXXXX")
cleanup() {
    rm -rf "$test_dir"
}
trap cleanup 0 HUP INT TERM

write_provenance() {
    dest=$1
    warmups=$2
    samples=$3
    duration_ms=$4
    workloads=$5
    threads=$6
    affinity=$7
    cat >"$dest" <<EOF
schema=1
source_commit=0123456789abcdef
working_tree=clean
environment=synthetic-test
host_kernel=6.12.0-test
host_arch=x86_64
host_vcpus=4
allocator_sha256=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
benchmark_sha256=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
warmups=$warmups
samples=$samples
duration_ms=$duration_ms
workloads=$workloads
threads=$threads
cpu_affinity=$affinity
ordering=rotating interleaved native/jemalloc/ginux-guarded per repetition
EOF
}

write_results() {
    dest=$1
    samples=$2
    duration_ms=$3
    guarded_factor=$4
    frag_val=$5
    printf 'workload\tallocator\tthreads\trepetition\tduration_ms\toperations\telapsed_ns\tops_per_second\tlatency_ns\tpeak_rss_kib\tlive_requested_bytes\tlive_rss_delta_bytes\tfragmentation_ratio\n' >"$dest"
    elapsed=$((duration_ms * 1000000))
    for w in small-churn mixed-sizes calloc-realloc-aligned cross-thread large-reclaim packaged-workload; do
        for t in 1 2 4; do
            rep=1
            while test "$rep" -le "$samples"; do
                base_ops=$((1000000 * t + rep * 1000))
                for alloc in native jemalloc ginux-guarded; do
                    case "$alloc" in
                        native) factor=1.00 ;;
                        jemalloc) factor=1.80 ;;
                        ginux-guarded) factor=$guarded_factor ;;
                    esac
                    rate=$(awk -v b="$base_ops" -v f="$factor" 'BEGIN { printf "%.2f", b * f }')
                    lat=$(awk -v r="$rate" 'BEGIN { printf "%.2f", 1000000000.0 / r }')
                    ops=$(awk -v r="$rate" -v d="$duration_ms" 'BEGIN { printf "%.0f", r * d / 1000.0 }')
                    frag=0.0000
                    if test "$w" = small-churn; then
                        frag=$frag_val
                    fi
                    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t4096\t500000\t800000\t%s\n' \
                        "$w" "$alloc" "$t" "$rep" "$duration_ms" "$ops" "$elapsed" \
                        "$rate" "$lat" "$frag" >>"$dest"
                done
                rep=$((rep + 1))
            done
        done
    done
}

all_workloads='small-churn,mixed-sizes,calloc-realloc-aligned,cross-thread,large-reclaim,packaged-workload'
write_provenance "$test_dir/prov-ok.txt" 2 10 5000 "$all_workloads" '1,2,4' '0..threads-1'
write_results "$test_dir/res-ok.tsv" 10 5000 1.02 1.6000

./scripts/bench-allocator-parity-report.sh \
    "$test_dir/res-ok.tsv" "$test_dir/prov-ok.txt" "$test_dir/report-ok.md" >/dev/null
grep -Fq '# Ginux guarded allocator Gate 43 parity report' "$test_dir/report-ok.md"
grep -Fq '| small-churn | 4 |' "$test_dir/report-ok.md"
grep -Fq '| PASS |' "$test_dir/report-ok.md"

expect_fail() {
    case_name=$1
    res_file=$2
    prov_file=$3
    expected_msg=$4
    if ./scripts/bench-allocator-parity-report.sh \
        "$res_file" "$prov_file" "$test_dir/report-$case_name.md" \
        >/dev/null 2>"$test_dir/err-$case_name.txt"; then
        printf 'allocator parity self-test FAILED: %s unexpectedly passed\n' "$case_name" >&2
        exit 1
    fi
    if ! grep -Fq "$expected_msg" "$test_dir/err-$case_name.txt"; then
        printf 'allocator parity self-test FAILED: %s missing message %s\n' "$case_name" "$expected_msg" >&2
        cat "$test_dir/err-$case_name.txt" >&2
        exit 1
    fi
}

# 1. Reject missing / insufficient warmups (< 2).
write_provenance "$test_dir/prov-warmups.txt" 1 10 5000 "$all_workloads" '1,2,4' '0..threads-1'
expect_fail warmups "$test_dir/res-ok.tsv" "$test_dir/prov-warmups.txt" 'requires warmups >= 2'

# 2. Reject insufficient sample count (< 10).
write_provenance "$test_dir/prov-samples.txt" 2 5 5000 "$all_workloads" '1,2,4' '0..threads-1'
write_results "$test_dir/res-samples.tsv" 5 5000 1.02 1.6000
expect_fail samples "$test_dir/res-samples.tsv" "$test_dir/prov-samples.txt" 'requires samples >= 10'

# 3. Reject insufficient duration (< 5000 ms).
write_provenance "$test_dir/prov-dur.txt" 2 10 1000 "$all_workloads" '1,2,4' '0..threads-1'
write_results "$test_dir/res-dur.tsv" 10 1000 1.02 1.6000
expect_fail duration "$test_dir/res-dur.tsv" "$test_dir/prov-dur.txt" 'requires duration_ms >= 5000'

# 4. Reject missing/incompatible provenance (empty cpu_affinity).
write_provenance "$test_dir/prov-aff.txt" 2 10 5000 "$all_workloads" '1,2,4' ''
expect_fail provenance "$test_dir/res-ok.tsv" "$test_dir/prov-aff.txt" 'missing or duplicate key: cpu_affinity'

# 5. Reject omitted workload control.
write_provenance "$test_dir/prov-omit.txt" 2 10 5000 'small-churn,mixed-sizes' '1,2,4' '0..threads-1'
expect_fail omit-workload "$test_dir/res-ok.tsv" "$test_dir/prov-omit.txt" 'omits required workload'

# 6. Reject omitted jemalloc control rows.
awk -F '\t' 'NR == 1 || $2 != "jemalloc"' "$test_dir/res-ok.tsv" >"$test_dir/res-no-jemalloc.tsv"
expect_fail omit-jemalloc "$test_dir/res-no-jemalloc.tsv" "$test_dir/prov-ok.txt" 'missing row'

# 7. Reject unstable row (CV > 10%).
awk -F '\t' -v OFS='\t' '
    $1 == "small-churn" && $2 == "ginux-guarded" && $3 == 4 {
        $8 = ($4 % 2 == 0) ? 5000000.00 : 2500000.00
    }
    { print }
' "$test_dir/res-ok.tsv" >"$test_dir/res-unstable.tsv"
expect_fail unstable "$test_dir/res-unstable.tsv" "$test_dir/prov-ok.txt" 'guarded_cv='

# 8. Reject single failing row even when mean across all other rows is > 1.50x (no averaging).
write_results "$test_dir/res-high.tsv" 10 5000 1.60 1.6000
awk -F '\t' -v OFS='\t' '
    $1 == "cross-thread" && $2 == "ginux-guarded" && $3 == 4 {
        $8 = $8 * 0.55
        $9 = $9 / 0.55
    }
    { print }
' "$test_dir/res-high.tsv" >"$test_dir/res-one-fail.tsv"
expect_fail single-row-fail "$test_dir/res-one-fail.tsv" "$test_dir/prov-ok.txt" 'cross-thread threads=4:'

# 9. Reject excessive fragmentation on small-churn (> 2.0x).
write_results "$test_dir/res-frag.tsv" 10 5000 1.05 2.2500
expect_fail fragmentation "$test_dir/res-frag.tsv" "$test_dir/prov-ok.txt" 'fragmentation='

printf 'ALLOCATOR_PARITY_HARNESS_SELFTEST: PASS (9/9 negative + 1 positive)\n'
