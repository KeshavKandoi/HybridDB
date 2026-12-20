#!/usr/bin/env bash
set -euo pipefail

am=$1 rows=$2 duration=$3 clients=$4
shift 4
workloads=("$@")
insert_only=${HYBRIDDB_INSERT_ONLY:-0}
warmup=${HYBRIDDB_WARMUP:-0}
report_wal=${HYBRIDDB_REPORT_WAL_STATS:-0}
if [ "${#workloads[@]}" -eq 0 ]; then
    if [ "$insert_only" = 1 ]; then
        workloads=(read miss range secondary insert insert-random)
    else
        workloads=(read miss range secondary mixed90 mixed50 mixed10 update delete-rollback insert insert-random)
        if [ "$rows" -eq 1000000 ]; then
            workloads+=(delete)
        fi
    fi
fi
if [ "${HYBRIDDB_COMPACT_INSERTS:-0}" = 1 ]; then
    if [ "$am" != lsm ]; then
        echo 'Compact inserts require the modified LSM service' >&2
        exit 2
    fi
    export PGOPTIONS="${PGOPTIONS:+$PGOPTIONS }-c lsm.compact_inserts=on"
fi
if [ "$am" = lsm ]; then
    export PGOPTIONS="${PGOPTIONS:+$PGOPTIONS }-c lsm.writer_lanes=${HYBRIDDB_WRITER_LANES:-off}"
    if [ "${HYBRIDDB_BUFFERED_BTREE:-0}" = 1 ]; then
        export PGOPTIONS="${PGOPTIONS:+$PGOPTIONS }-c lsm.buffered_btree=on"
    fi
    adaptive=${HYBRIDDB_ADAPTIVE_WRITES:-0}
    if [ "${HYBRIDDB_ASYNC_RUNS:-$adaptive}" = 1 ]; then
        export PGOPTIONS="${PGOPTIONS:+$PGOPTIONS }-c lsm.async_runs=on -c lsm.adaptive_writes=$adaptive -c lsm.stage_batching=${HYBRIDDB_STAGE_BATCHING:-1}"
    elif [ "$adaptive" = 1 ]; then
        export PGOPTIONS="${PGOPTIONS:+$PGOPTIONS }-c lsm.adaptive_writes=on"
    fi
fi
db="hybriddb_benchmark_$(date +%s)_$$"
if [[ -n ${BENCH_CREATE_TEMPLATE:-} ]]; then db=$BENCH_CREATE_TEMPLATE; fi
scratch=$(mktemp -d)
if [[ -n ${BENCH_TEMPLATE:-} ]]; then
    createdb --strategy=FILE_COPY --template="$BENCH_TEMPLATE" "$db"
else
    createdb "$db"
fi
cleanup_database() {
    local status=$?
    if [[ -z ${BENCH_CREATE_TEMPLATE:-} || $status != 0 ]]; then
        dropdb --if-exists "$db" || status=1
    fi
    rm -rf -- "$scratch"
    exit "$status"
}
trap cleanup_database EXIT
sql=(psql -X -v ON_ERROR_STOP=1 -d "$db")
base=/project/benchmarks

postgres --version
pg_config --configure
uname -m
"${sql[@]}" -c 'SHOW fsync' -c 'SHOW synchronous_commit' -c 'SHOW full_page_writes' -c 'SHOW shared_buffers' -c 'SHOW data_checksums'
if [ "${HYBRIDDB_COMPACT_INSERTS:-0}" = 1 ]; then
    "${sql[@]}" -c 'SHOW lsm.compact_inserts'
fi
if [[ -z ${BENCH_TEMPLATE:-} ]]; then
"${sql[@]}" -v am="$am" -f "$base/schema.sql"
if [ "${HYBRIDDB_AGE_INDEX:-0}" = 1 ]; then
    "${sql[@]}" -c 'CREATE INDEX users_age_idx ON users(age)'
fi
printf 'Features buffered=%s adaptive=%s bloom=%s age_index=%s stage_batching=%s async_runs=%s writer_lanes=%s\n' \
    "${HYBRIDDB_BUFFERED_BTREE:-0}" "${HYBRIDDB_ADAPTIVE_WRITES:-0}" \
    "${HYBRIDDB_BLOOM_MODE:-0}" "${HYBRIDDB_AGE_INDEX:-0}" "${HYBRIDDB_STAGE_BATCHING:-1}" \
    "${HYBRIDDB_ASYNC_RUNS:-${HYBRIDDB_ADAPTIVE_WRITES:-0}}" "${HYBRIDDB_WRITER_LANES:-off}"
"${sql[@]}" -c 'CREATE SEQUENCE insert_ids' -c "CREATE SEQUENCE delete_ids MAXVALUE $rows"
wal_before=$("${sql[@]}" -Atc 'SELECT pg_current_wal_insert_lsn()')
time "${sql[@]}" -c "\\copy users FROM '/project/data/users-$rows.csv' WITH (FORMAT csv, HEADER)"
"${sql[@]}" -c "SELECT pg_wal_lsn_diff(pg_current_wal_insert_lsn(), '$wal_before') AS copy_wal_bytes"
if [ "${HYBRIDDB_COMPACT_BEFORE_WORKLOAD:-0}" = 1 ]; then
    before_compact=$("${sql[@]}" -Atc "SELECT pg_relation_size('users')")
    before_compact_wal=$("${sql[@]}" -Atc 'SELECT pg_current_wal_insert_lsn()')
    printf 'Compaction main bytes before %s\n' "$before_compact"
    printf 'Compaction time\n'
    time "${sql[@]}" -c "SELECT lsm_compact('users')"
    printf 'Compaction checkpoint time\n'
    time "${sql[@]}" -c 'CHECKPOINT'
    "${sql[@]}" -c "SELECT pg_relation_size('users') AS compact_main_bytes,
        pg_wal_lsn_diff(pg_current_wal_insert_lsn(), '$before_compact_wal') AS compact_wal_bytes"
fi
if [ "$insert_only" = 1 ]; then
    "${sql[@]}" -c 'VACUUM (ANALYZE, INDEX_CLEANUP OFF) users'
else
    "${sql[@]}" -c 'VACUUM (ANALYZE) users'
fi
fi
if [[ -n ${BENCH_CREATE_TEMPLATE:-} ]]; then
    test "$("${sql[@]}" -Atc 'SELECT count(*) FROM users')" = "$rows"
    "${sql[@]}" -c CHECKPOINT
    exit
fi
if [[ -n ${BENCH_TEMPLATE:-} ]]; then
    signature=$("${sql[@]}" -Atc "
        SELECT count(*),sum(id),sum(hashtextextended(ROW(users.*)::text,0)::numeric) FROM users;
        SELECT count(*),coalesce(sum(id),0) FROM users WHERE name=(SELECT name FROM users WHERE id=42);
        SELECT id FROM users WHERE email=(SELECT email FROM users WHERE id=42);
        SELECT count(*),coalesce(sum(id),0) FROM users WHERE age BETWEEN 30 AND 35;
        SELECT count(*),coalesce(sum(id),0) FROM users WHERE id BETWEEN 42 AND 141;
        SELECT count(*) FROM users WHERE id=-1 OR name='__benchmark_absent__';")
    signature=$(printf '%s\n' "$signature" | sha256sum)
    signature=${signature%% *}
    printf 'Fixture signature: %s\n' "$signature"
    if [[ -n ${BENCH_EXPECTED_SIGNATURE:-} && $signature != "$BENCH_EXPECTED_SIGNATURE" ]]; then
        echo "Fixture validation failed" >&2
        exit 1
    fi
fi
if [ "$am" = lsm ] && [ "${HYBRIDDB_BLOOM_MODE:-0}" != 0 ]; then
    printf 'Bloom build time and allocated bytes\n'
    time "${sql[@]}" -v bloom="$HYBRIDDB_BLOOM_MODE" -v rows="$rows" <<'SQL'
BEGIN READ ONLY;
SELECT lsm_bloom_prepare('users_pkey', :rows, :bloom),
       lsm_bloom_prepare('users_name_idx', :rows, :bloom),
       lsm_bloom_prepare('users_email_idx', :rows, :bloom);
COMMIT;
SQL
fi
test "$("${sql[@]}" -Atc 'SELECT count(*) FROM users')" = "$rows"
"${sql[@]}" -c "SELECT count(*), pg_table_size('users') AS table_bytes, pg_indexes_size('users') AS index_bytes FROM users"
"${sql[@]}" -c 'EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM users WHERE id = 42' \
    -c "EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM users WHERE email = 'nobody@example.test'"
if [ "$am" = lsm ]; then
    "${sql[@]}" -c 'SET client_min_messages = debug2' -c 'SELECT id FROM users WHERE id = 42'
fi
cd "$scratch"
# These cgroup v2 files describe the whole container, including pgbench.
cpu_usage() {
    if [ -r /sys/fs/cgroup/cpu.stat ]; then
        awk '$1 == "usage_usec" { print $2 }' /sys/fs/cgroup/cpu.stat
    fi
}

wal_stats() {
    "${sql[@]}" -Atc 'SELECT wal_records, wal_write, wal_sync, wal_sync_time FROM pg_stat_wal'
}

if [ "$report_wal" = 1 ]; then
    export PGOPTIONS="${PGOPTIONS:+$PGOPTIONS }-c track_wal_io_timing=on"
fi

validate_pgbench() {
    local log=$1 requested=$2 elapsed_ns=$3
    awk -v requested="$requested" -v elapsed_ns="$elapsed_ns" '
        /^duration:/ {duration=$2; durations++}
        /^number of transactions actually processed:/ {tx=$NF; transactions++}
        /^number of failed transactions:/ {failed=$5; failures++}
        /^tps = / {tps=$3; rates++}
        END {
            wall=elapsed_ns/1e9
            if (durations!=1 || duration!=requested || transactions!=1 || tx<=0 ||
                failures!=1 || failed!=0 || rates!=1 || tps<=0) exit 2
            implied=tx/tps
            printf "Validated window: requested=%ss implied=%.3fs wall=%.3fs transactions=%s\n", requested, implied, wall, tx
            if (implied<requested-1 || implied>requested+1 || wall<requested-1 ||
                wall>requested+2 || wall-implied>2 || implied-wall>2) exit 1
        }' "$log"
}

check_window() {
    local status=0
    validate_pgbench "$@" || status=$?
    case $status in
        0) ;;
        1) echo "Invalid benchmark window" >&2 ;;
        *) echo "Invalid transaction accounting" >&2 ;;
    esac
    return "$status"
}

total_transactions=0
workload_ns=0
for workload in "${workloads[@]}"; do
    case $workload in
        mixed90) scripts=(-f "$base/read.sql@9" -f "$base/update.sql@1") ;;
        mixed-write) scripts=(-f "$base/read.sql@1" -f "$base/update.sql@1" -f "$base/insert.sql@1")
            "${sql[@]}" -c "SELECT setval('insert_ids', GREATEST($rows, (SELECT max(id) FROM users)) + 1, false)" ;;
        mixed50) scripts=(-f "$base/read.sql@1" -f "$base/update.sql@1") ;;
        mixed10) scripts=(-f "$base/read.sql@1" -f "$base/update.sql@9") ;;
        read-insert|insert|insert-bulk)
            "${sql[@]}" -c "SELECT setval('insert_ids', GREATEST($rows, (SELECT max(id) FROM users)) + 1, false)"
            if [ "$workload" = read-insert ]; then
                scripts=(-f "$base/read.sql@9" -f "$base/insert.sql@1")
            else
                scripts=(-f "$base/$workload.sql")
            fi
            ;;
        insert-random|insert-random-disjoint)
            if [ "$insert_only" = 1 ] || [ "$workload" = insert-random-disjoint ]; then
                "${sql[@]}" -c 'ALTER SEQUENCE insert_ids RESTART WITH 1'
                scripts=(-f "$base/insert-random-disjoint.sql")
            else
                "${sql[@]}" -c "DELETE FROM users WHERE id > $rows" \
                    -c 'VACUUM (ANALYZE) users' -c 'ALTER SEQUENCE insert_ids RESTART WITH 1'
                scripts=(-f "$base/insert-random.sql")
            fi
            ;;
        *) scripts=(-f "$base/$workload.sql") ;;
    esac
    printf '\n--- %s ---\n' "$workload"
    if [ "$warmup" -gt 0 ]; then
        warmup_started=$(date +%s%N)
        pgbench -n -c "$clients" -j "$clients" -T "$warmup" -M prepared \
            --random-seed="${BENCH_SEED:-1729}" -D rows="$rows" "${scripts[@]}" "$db" > warmup.log 2>&1 ||
            { cat warmup.log >&2; exit 1; }
        warmup_finished=$(date +%s%N)
        check_window warmup.log "$warmup" "$((warmup_finished - warmup_started))" ||
            { cat warmup.log >&2; exit 1; }
    fi
    wal_before=$("${sql[@]}" -Atc 'SELECT pg_current_wal_insert_lsn()')
    if [ "$report_wal" = 1 ]; then
        wal_stats_before=$(wal_stats)
    fi
    cpu_before=$(cpu_usage)
    started=$(date +%s%N)
    pgbench -n -c "$clients" -j "$clients" -T "$duration" -M prepared \
        --random-seed="${BENCH_SEED:-1729}" -D rows="$rows" -l "${scripts[@]}" "$db" | tee pgbench.out
    finished=$(date +%s%N)
    check_window pgbench.out "$duration" "$((finished - started))"
    workload_ns=$((workload_ns + finished - started))
    cpu_after=$(cpu_usage)
    if [ "$report_wal" = 1 ]; then
        wal_stats_after=$(wal_stats)
        awk -v before="$wal_stats_before" -v after="$wal_stats_after" 'BEGIN {
            split(before, b, "|")
            split(after, a, "|")
            printf "WAL statistics: %.0f records, %.0f writes, %.0f syncs, %.3f ms sync time\n",
                a[1]-b[1], a[2]-b[2], a[3]-b[3], a[4]-b[4]
        }'
    fi
    if [ -n "$cpu_before" ] && [ -n "$cpu_after" ]; then
        printf 'Container CPU seconds '
        awk -v start="$cpu_before" -v end="$cpu_after" 'BEGIN { printf "%.3f\n", (end - start) / 1000000 }'
    fi
    if [ -r /sys/fs/cgroup/memory.peak ]; then
        printf 'Container memory peak since start (bytes) %s\n' "$(cat /sys/fs/cgroup/memory.peak)"
    fi
    "${sql[@]}" -c "SELECT pg_wal_lsn_diff(pg_current_wal_insert_lsn(), '$wal_before') AS wal_bytes"
    LC_ALL=C awk '$3 ~ /^[0-9]+$/ {count[$3]++} END {for (latency in count) printf "%.0f %.0f\n", latency, count[latency]}' pgbench_log.* | LC_ALL=C sort -n > latencies
    samples=$(awk '{n+=$2} END {print n+0}' latencies)
    expected=$(awk '/^number of transactions actually processed:/ {print $NF}' pgbench.out)
    [[ $samples = "$expected" ]]
    total_transactions=$((total_transactions + samples))
    awk -v n="$samples" '
        BEGIN {p[1]=50; p[2]=95; p[3]=99; i=1}
        {seen+=$2; while (i<=3 && seen>=int((n*p[i]+99)/100)) {
            printf "p%d %.3f ms\n", p[i], $1/1000; i++
        }}
    ' latencies
    rm pgbench_log.*
done

if [ "${HYBRIDDB_MEASURE_MAINTENANCE:-0}" = 1 ]; then
    sample_maintenance() {
        "${sql[@]}" -Atc "SELECT pg_table_size('users'), pg_indexes_size('users'),
            n_live_tup, n_dead_tup FROM pg_stat_user_tables WHERE relid='users'::regclass"
    }
    printf 'Before maintenance table_bytes|index_bytes|estimated_live|estimated_dead\n'
    sample_maintenance
    maintenance_start=$(date +%s%N)
    maintenance_wal=$("${sql[@]}" -Atc 'SELECT pg_current_wal_insert_lsn()')
    printf 'VACUUM time\n'
    time "${sql[@]}" -c 'VACUUM (VERBOSE, ANALYZE) users'
    printf 'After VACUUM table_bytes|index_bytes|estimated_live|estimated_dead\n'
    sample_maintenance
    if [ "$am" = lsm ]; then
        printf 'Post-workload compaction time\n'
        time "${sql[@]}" -c "SELECT lsm_compact('users')"
        printf 'After compaction table_bytes|index_bytes|estimated_live|estimated_dead\n'
        sample_maintenance
    fi
    printf 'Post-workload checkpoint time\n'
    time "${sql[@]}" -c 'CHECKPOINT'
    maintenance_end=$(date +%s%N)
    "${sql[@]}" -c "SELECT pg_wal_lsn_diff(pg_current_wal_insert_lsn(), '$maintenance_wal') AS maintenance_wal_bytes"
    awk -v tx="$total_transactions" -v workloads="$workload_ns" \
        -v maintenance="$((maintenance_end - maintenance_start))" 'BEGIN {
            printf "Measured transactions: %.0f, workload seconds: %.3f, maintenance seconds: %.3f\n",
                tx, workloads / 1e9, maintenance / 1e9
            printf "Maintenance-inclusive TPS: %.3f\n", tx * 1e9 / (workloads + maintenance)
        }'
fi

if [[ -n ${BENCH_TEMPLATE:-} && $am = lsm && ${HYBRIDDB_BLOOM_MODE:-0} != 0 ]]; then
    printf 'Post-measurement Bloom statistics for users_pkey\n'
    "${sql[@]}" -c 'SET enable_seqscan=off' -c 'SET enable_bitmapscan=off' \
        -c 'SELECT id FROM users WHERE id=-1' -c 'SELECT lsm_bloom_stats()'
fi
