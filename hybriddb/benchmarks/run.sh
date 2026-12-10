#!/usr/bin/env bash
set -euo pipefail

am=$1 rows=$2 duration=$3 clients=$4
shift 4
workloads=("$@")
if [ "${#workloads[@]}" -eq 0 ]; then
    workloads=(read miss range secondary mixed90 mixed50 mixed10 update delete-rollback insert insert-random)
    if [ "$rows" -eq 1000000 ]; then
        workloads+=(delete)
    fi
fi
db="hybriddb_benchmark_$(date +%s)_$$"
scratch=$(mktemp -d)
createdb "$db"
trap 'dropdb --if-exists "$db"; rm -rf -- "$scratch"' EXIT
sql=(psql -X -v ON_ERROR_STOP=1 -d "$db")
base=/project/benchmarks

postgres --version
pg_config --configure
uname -m
"${sql[@]}" -c 'SHOW fsync' -c 'SHOW synchronous_commit' -c 'SHOW full_page_writes' -c 'SHOW shared_buffers'
"${sql[@]}" -v am="$am" -f "$base/schema.sql"
"${sql[@]}" -c 'CREATE SEQUENCE insert_ids' -c "CREATE SEQUENCE delete_ids MAXVALUE $rows"
wal_before=$("${sql[@]}" -Atc 'SELECT pg_current_wal_insert_lsn()')
time "${sql[@]}" -c "\\copy users FROM '/project/data/users-$rows.csv' WITH (FORMAT csv, HEADER)"
"${sql[@]}" -c "SELECT pg_wal_lsn_diff(pg_current_wal_insert_lsn(), '$wal_before') AS copy_wal_bytes"
"${sql[@]}" -c 'VACUUM (ANALYZE) users'
"${sql[@]}" -c "SELECT count(*), pg_table_size('users') AS table_bytes, pg_indexes_size('users') AS index_bytes FROM users"
"${sql[@]}" -c 'EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM users WHERE id = 42' \
    -c "EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM users WHERE email = 'nobody@example.test'"
cd "$scratch"
# These cgroup v2 files describe the whole container, including pgbench.
cpu_usage() {
    if [ -r /sys/fs/cgroup/cpu.stat ]; then
        awk '$1 == "usage_usec" { print $2 }' /sys/fs/cgroup/cpu.stat
    fi
}

for workload in "${workloads[@]}"; do
    case $workload in
        mixed90) scripts=(-f "$base/read.sql@9" -f "$base/update.sql@1") ;;
        mixed50) scripts=(-f "$base/read.sql@1" -f "$base/update.sql@1") ;;
        mixed10) scripts=(-f "$base/read.sql@1" -f "$base/update.sql@9") ;;
        insert)
            "${sql[@]}" -c "ALTER SEQUENCE insert_ids RESTART WITH $((rows + 1))"
            scripts=(-f "$base/insert.sql")
            ;;
        insert-random)
            "${sql[@]}" -c "DELETE FROM users WHERE id > $rows" \
                -c 'VACUUM (ANALYZE) users' -c 'ALTER SEQUENCE insert_ids RESTART WITH 1'
            scripts=(-f "$base/insert-random.sql")
            ;;
        *) scripts=(-f "$base/$workload.sql") ;;
    esac
    printf '\n--- %s ---\n' "$workload"
    wal_before=$("${sql[@]}" -Atc 'SELECT pg_current_wal_insert_lsn()')
    cpu_before=$(cpu_usage)
    pgbench -n -c "$clients" -j "$clients" -T "$duration" -M prepared \
        --random-seed=1729 -D rows="$rows" -l "${scripts[@]}" "$db"
    cpu_after=$(cpu_usage)
    if [ -n "$cpu_before" ] && [ -n "$cpu_after" ]; then
        printf 'Container CPU seconds '
        awk -v start="$cpu_before" -v end="$cpu_after" 'BEGIN { printf "%.3f\n", (end - start) / 1000000 }'
    fi
    if [ -r /sys/fs/cgroup/memory.peak ]; then
        printf 'Container memory peak since start (bytes) %s\n' "$(cat /sys/fs/cgroup/memory.peak)"
    fi
    "${sql[@]}" -c "SELECT pg_wal_lsn_diff(pg_current_wal_insert_lsn(), '$wal_before') AS wal_bytes"
    awk '{print $3}' pgbench_log.* | sort -n > latencies
    samples=$(wc -l < latencies)
    awk -v n="$samples" '
        NR == int((n * 50 + 99) / 100) { printf "p50 %.3f ms\n", $1 / 1000 }
        NR == int((n * 95 + 99) / 100) { printf "p95 %.3f ms\n", $1 / 1000 }
        NR == int((n * 99 + 99) / 100) { printf "p99 %.3f ms\n", $1 / 1000 }
    ' latencies
    rm pgbench_log.*
done
