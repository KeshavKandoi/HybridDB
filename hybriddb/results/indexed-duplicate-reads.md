# Indexed duplicate-key reads

This comparison isolates scan-local reuse of verified run-directory
pages. Each optimized ARM64 cluster loaded one million identical rows
and three native B-trees, with four clients, four CPUs, 4 GiB memory,
256 MiB shared buffers, fsync, synchronous commit, and full-page writes.
Both LSM variants used compact tail insertion and manual compaction
before measurement. Each case used two seconds of warm-up and five
seconds of timing per workload. Short windows characterize this
local comparison. Background flushing was unavailable.

`name` looks up an existing name via a seeded primary-key subquery
and returns all matching rows. `name-miss` probes a name absent from
the dataset. The cache is limited to one immutable directory page per
index scan. Mutable tuple contents still follow the existing MVCC
refresh rules.

Completed nine cases.

| Workload | Heap | Synchronous LSM | LSM directory cache |
| --- | ---: | ---: | ---: |
| name | 182 (19.152/45.824/52.397) | 23 (167.195/224.842/253.614) | 23 (171.073/229.986/271.190) |
| name-miss | 43,546 (0.080/0.162/0.217) | 45,146 (0.079/0.155/0.210) | 45,114 (0.080/0.154/0.200) |
| read | 42,794 (0.085/0.157/0.203) | 33,207 (0.101/0.210/0.334) | 36,075 (0.101/0.179/0.231) |
| range | 28,546 (0.130/0.216/0.277) | 22,978 (0.162/0.269/0.347) | 23,717 (0.157/0.255/0.323) |


Cells show median TPS and median P50/P95/P99 in milliseconds across
completed repetitions. Each listed workload completed with zero failed
transactions.

Both LSM builds chose a sequential scan for the name hit under default
planner settings. In a separate `EXPLAIN (ANALYZE, BUFFERS)` sample
with sequential scans disabled, both used `users_name_idx` and returned
52,926 rows. Shared buffer hits fell from 46,412 to 17,793, with 28
shared reads on each build. Execution time was 119.703 ms on the
reference and 85.028 ms with the cache. These are single diagnostic
samples for the name associated with ID 42.

## Reproduction

Build the pinned heap baseline, the synchronous reference, and the
current tree using the [development instructions](../DEVELOPMENT.md).
Use `HYBRIDDB_BENCH_SCRATCH=1`, `HYBRIDDB_INSERT_ONLY=1`,
`HYBRIDDB_WARMUP=2`, and `HYBRIDDB_REPORT_WAL_STATS=1`. Run
`hybriddb/scripts/benchmark baseline 1000000 5 4 name name-miss read range`.
For each LSM binary use `modified`, set
`HYBRIDDB_MODIFIED_IMAGE` to its image tag, and enable
`HYBRIDDB_COMPACT_INSERTS=1` and `HYBRIDDB_COMPACT_BEFORE_WORKLOAD=1`.
Repeat on freshly created clusters.

## Scope

The cache leaves the row and WAL formats unchanged. The stranded
replacement-file case remains reproducible. The benchmark does not
exercise active or frozen MemTables, flush workers, publication races,
or backpressure because those mechanisms remain pending.

The assertion-enabled build passed the seven HybridDB suites and
PostgreSQL `check-world`, including 229 core SQL and 131 isolation
tests. Upstream recovery TAP tests 013 and 021 passed all 28 assertions.
The duplicate-key regression test returned 1,290 heap-equivalent rows
through the native secondary B-tree with five directory-page probes.
The short runs do not establish sustained throughput or bulk-ingestion
improvements.
