#!/bin/sh
set -eu

input=${1:-.artifacts/allocator-parity/results.tsv}
provenance=${2:-.artifacts/allocator-parity/provenance.txt}
markdown=${3:-.artifacts/allocator-parity/report.md}

test -r "$input" || {
    printf 'allocator parity report: missing results file: %s\n' "$input" >&2
    exit 2
}
test -r "$provenance" || {
    printf 'allocator parity report: missing provenance file: %s\n' "$provenance" >&2
    exit 2
}

prov_value() {
    key=$1
    awk -F= -v key="$key" '
        $1 == key { count++; value = substr($0, index($0, "=") + 1) }
        END { if (count != 1 || value == "") exit 1; print value }
    ' "$provenance"
}

required_keys='schema source_commit working_tree environment host_kernel host_arch host_vcpus allocator_sha256 benchmark_sha256 warmups samples duration_ms workloads threads cpu_affinity ordering'
for key in $required_keys; do
    if ! prov_value "$key" >/dev/null; then
        printf 'allocator parity provenance missing or duplicate key: %s\n' "$key" >&2
        exit 2
    fi
done

schema=$(prov_value schema)
test "$schema" = 1 || {
    printf 'allocator parity provenance invalid schema: %s\n' "$schema" >&2
    exit 2
}

warmups=$(prov_value warmups)
samples=$(prov_value samples)
duration_ms=$(prov_value duration_ms)
workloads=$(prov_value workloads)
threads_list=$(prov_value threads)
environment=$(prov_value environment)
cpu_affinity=$(prov_value cpu_affinity)
ordering=$(prov_value ordering)
source_commit=$(prov_value source_commit)

case "$warmups" in ''|*[!0-9]*) printf 'invalid warmups: %s\n' "$warmups" >&2; exit 2 ;; esac
case "$samples" in ''|*[!0-9]*) printf 'invalid samples: %s\n' "$samples" >&2; exit 2 ;; esac
case "$duration_ms" in ''|*[!0-9]*) printf 'invalid duration_ms: %s\n' "$duration_ms" >&2; exit 2 ;; esac

if test "$warmups" -lt 2; then
    printf 'allocator parity provenance requires warmups >= 2, got %s\n' "$warmups" >&2
    exit 2
fi
if test "$samples" -lt 10; then
    printf 'allocator parity provenance requires samples >= 10, got %s\n' "$samples" >&2
    exit 2
fi
if test "$duration_ms" -lt 5000; then
    printf 'allocator parity provenance requires duration_ms >= 5000, got %s\n' "$duration_ms" >&2
    exit 2
fi

required_workloads='small-churn mixed-sizes calloc-realloc-aligned cross-thread large-reclaim packaged-workload'
for req_w in $required_workloads; do
    case ",$workloads," in
        *,"$req_w",*) ;;
        *)
            printf 'allocator parity provenance omits required workload: %s\n' "$req_w" >&2
            exit 2
            ;;
    esac
done

for req_t in 1 2 4; do
    case ",$threads_list," in
        *,"$req_t",*) ;;
        *)
            printf 'allocator parity provenance omits required thread count: %s\n' "$req_t" >&2
            exit 2
            ;;
    esac
done

summary=$(mktemp "${TMPDIR:-/tmp}/ginux-allocator-parity-summary.XXXXXX")
failures=$(mktemp "${TMPDIR:-/tmp}/ginux-allocator-parity-failures.XXXXXX")
trap 'rm -f "$summary" "$failures"' 0 HUP INT TERM

awk -F '\t' \
    -v expected_samples="$samples" \
    -v min_duration_ms="$duration_ms" \
    -v workloads_csv="$workloads" \
    -v threads_csv="$threads_list" \
    -v failure_file="$failures" '
BEGIN {
    expected_header = "workload\tallocator\tthreads\trepetition\tduration_ms\toperations\telapsed_ns\tops_per_second\tlatency_ns\tpeak_rss_kib\tlive_requested_bytes\tlive_rss_delta_bytes\tfragmentation_ratio"
    n_workloads = split(workloads_csv, workload_arr, ",")
    n_threads = split(threads_csv, thread_arr, ",")
    alloc_arr[1] = "native"
    alloc_arr[2] = "jemalloc"
    alloc_arr[3] = "ginux-guarded"
    n_allocs = 3
    for (w = 1; w <= n_workloads; w++) {
        for (t = 1; t <= n_threads; t++) {
            for (a = 1; a <= n_allocs; a++) {
                for (r = 1; r <= expected_samples; r++) {
                    exp_key = workload_arr[w] SUBSEP alloc_arr[a] SUBSEP thread_arr[t] SUBSEP r
                    expected[exp_key] = 1
                }
            }
        }
    }
    min_elapsed_ns = min_duration_ms * 900000
}
NR == 1 {
    if ($0 != expected_header) {
        print "allocator parity results: invalid TSV header" > "/dev/stderr"
        exit 2
    }
    next
}
{
    if (NF != 13) {
        printf "allocator parity results: expected 13 columns at line %d, got %d\n", NR, NF > "/dev/stderr"
        exit 2
    }
    w = $1; a = $2; t = $3; rep = $4; dur = $5 + 0; ops = $6 + 0; elapsed = $7 + 0
    rate = $8 + 0; lat = $9 + 0; rss = $10 + 0; frag = $13 + 0
    row_key = w SUBSEP a SUBSEP t SUBSEP rep
    if (!(row_key in expected)) {
        printf "allocator parity results: unexpected row at line %d (%s/%s/%s/rep=%s)\n", NR, w, a, t, rep > "/dev/stderr"
        exit 2
    }
    if (seen[row_key]++) {
        printf "allocator parity results: duplicate row at line %d (%s/%s/%s/rep=%s)\n", NR, w, a, t, rep > "/dev/stderr"
        exit 2
    }
    if (dur < 5000 || elapsed < min_elapsed_ns) {
        printf "allocator parity results: insufficient duration at line %d (duration_ms=%s elapsed_ns=%s)\n", NR, $5, $7 > "/dev/stderr"
        exit 2
    }
    if (ops <= 0 || rate <= 0 || lat <= 0) {
        printf "allocator parity results: non-positive metric at line %d\n", NR > "/dev/stderr"
        exit 2
    }
    gkey = w SUBSEP t SUBSEP a
    cnt[gkey]++
    sum_rate[gkey] += rate
    sq_rate[gkey] += rate * rate
    sum_lat[gkey] += lat
    sum_rss[gkey] += rss
    sum_frag[gkey] += frag
}
END {
    if (NR <= 1) {
        print "allocator parity results: no data rows" > "/dev/stderr"
        exit 2
    }
    for (k in expected) {
        if (!seen[k]) {
            split(k, parts, SUBSEP)
            printf "allocator parity results: missing row (%s/%s/threads=%s/rep=%s)\n", parts[1], parts[2], parts[3], parts[4] > "/dev/stderr"
            exit 2
        }
    }
    for (w = 1; w <= n_workloads; w++) {
        wname = workload_arr[w]
        for (t = 1; t <= n_threads; t++) {
            tcnt = thread_arr[t]
            for (a = 1; a <= n_allocs; a++) {
                aname = alloc_arr[a]
                gkey = wname SUBSEP tcnt SUBSEP aname
                n = cnt[gkey]
                mean_r = sum_rate[gkey] / n
                var_r = n > 1 ? (sq_rate[gkey] - sum_rate[gkey] * sum_rate[gkey] / n) / (n - 1) : 0
                if (var_r < 0) var_r = 0
                sd_r = sqrt(var_r)
                cv_pct = mean_r > 0 ? (sd_r / mean_r) * 100.0 : 100.0
                mean_l = sum_lat[gkey] / n
                mean_rss = sum_rss[gkey] / n
                mean_f = sum_frag[gkey] / n

                m_rate[gkey] = mean_r
                m_cv[gkey] = cv_pct
                m_lat[gkey] = mean_l
                m_rss[gkey] = mean_rss
                m_frag[gkey] = mean_f
            }

            n_key = wname SUBSEP tcnt SUBSEP "native"
            j_key = wname SUBSEP tcnt SUBSEP "jemalloc"
            g_key = wname SUBSEP tcnt SUBSEP "ginux-guarded"

            j_thr = m_rate[j_key] / m_rate[n_key]
            g_thr = m_rate[g_key] / m_rate[n_key]
            g_lat_ratio = m_lat[g_key] / m_lat[n_key]

            status = "PASS"
            reasons = ""
            if (m_cv[n_key] > 10.0) {
                status = "FAIL"
                reasons = reasons " native_cv=" sprintf("%.2f%%", m_cv[n_key])
            }
            if (m_cv[j_key] > 10.0) {
                status = "FAIL"
                reasons = reasons " jemalloc_cv=" sprintf("%.2f%%", m_cv[j_key])
            }
            if (m_cv[g_key] > 10.0) {
                status = "FAIL"
                reasons = reasons " guarded_cv=" sprintf("%.2f%%", m_cv[g_key])
            }
            if (g_thr < 0.95) {
                status = "FAIL"
                reasons = reasons " throughput_ratio=" sprintf("%.3fx<0.95x", g_thr)
            }
            if (g_lat_ratio > 1.05) {
                status = "FAIL"
                reasons = reasons " latency_ratio=" sprintf("%.3fx>1.05x", g_lat_ratio)
            }
            if (wname == "small-churn" && m_frag[g_key] > 2.0) {
                status = "FAIL"
                reasons = reasons " fragmentation=" sprintf("%.3fx>2.000x", m_frag[g_key])
            }

            if (status != "PASS") {
                printf "%s threads=%s:%s\n", wname, tcnt, reasons >> failure_file
            }

            printf "%s\t%s\t%.0f\t%.2f\t%.1f\t%.0f\t%.3f\t%.0f\t%.2f\t%.1f\t%.0f\t%.3f\t%.3f\t%.3f\t%s\n", \
                wname, tcnt, \
                m_rate[n_key], m_cv[n_key], m_lat[n_key], m_rss[n_key], \
                j_thr, \
                m_rate[g_key], m_cv[g_key], m_lat[g_key], m_rss[g_key], \
                m_frag[g_key], g_thr, g_lat_ratio, status
        }
    }
}
' "$input" >"$summary"

mkdir -p "$(dirname "$markdown")"
{
    printf '%s\n\n' '# Ginux guarded allocator Gate 43 parity report'
    # shellcheck disable=SC2016
    printf -- '- Environment: `%s`\n' "$environment"
    # shellcheck disable=SC2016
    printf -- '- Source commit: `%s`\n' "$source_commit"
    # shellcheck disable=SC2016
    printf -- '- Warmups: `%s`, Retained samples: `%s`, Duration: `%s ms`\n' "$warmups" "$samples" "$duration_ms"
    # shellcheck disable=SC2016
    printf -- '- CPU affinity: `%s`\n' "$cpu_affinity"
    # shellcheck disable=SC2016
    printf -- '- Ordering: `%s`\n\n' "$ordering"
    printf '%s\n' '| Workload | Threads | Native ops/s (CV%) | Native ns/op | Native RSS KiB | jemalloc vs native | Guarded ops/s (CV%) | Guarded ns/op | Guarded RSS KiB | Frag | Throughput vs native | Latency vs native | Gate 43 |'
    printf '%s\n' '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|'
    while IFS="$(printf '\t')" read -r w t n_ops n_cv n_lat n_rss j_thr g_ops g_cv g_lat g_rss g_frag g_thr g_lat_r status; do
        printf '| %s | %s | %s (%s%%) | %s | %s | %sx | %s (%s%%) | %s | %s | %sx | %sx | %sx | %s |\n' \
            "$w" "$t" "$n_ops" "$n_cv" "$n_lat" "$n_rss" "$j_thr" \
            "$g_ops" "$g_cv" "$g_lat" "$g_rss" "$g_frag" "$g_thr" "$g_lat_r" "$status"
    done <"$summary"
} >"$markdown"

if test -s "$failures"; then
    printf 'ALLOCATOR_PARITY_REPORT: FAIL\n' >&2
    cat "$failures" >&2
    exit 1
fi

printf 'ALLOCATOR_PARITY_REPORT: PASS report=%s\n' "$markdown"
