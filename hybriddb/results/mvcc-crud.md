# Native CRUD and row locking

Historical report source revision `7f1ab71446`.

Native LSM now WAL-logs UPDATE and DELETE in the LSM relation. Each
UPDATE allocates a distinct logical tuple version and maintains every
native B-tree index synchronously. The old version retains its inserting
XID and command ID and records the retiring XID, command ID and successor.
DELETE records a self-link. Successors carry their original logical row
ID for locking. Existing insert records are readable by the new code.
The catalog version requires a fresh cluster for binary comparisons.

The PostgreSQL lock manager provides four row-lock strengths, NOWAIT,
SKIP LOCKED, deadlock detection and subtransaction cleanup. Locks follow
row identity across versions; Read Committed rechecks committed successors
through EvalPlanQual. Repeatable Read rejects concurrent modifications.
Transactions with large write sets can exhaust shared lock memory since
locks are held through transaction end. VACUUM and exclusive manual
compaction reclaim versions after the snapshot horizon permits it.

## Benchmark setup

Each optimized ARM64 case used a fresh disposable cluster capped at four
CPUs and 4 GiB, with four clients, 256 MiB shared buffers, fsync,
synchronous commit and full-page writes enabled. The variants loaded the
same CSV and three native B-tree indexes. Both LSM builds used compact tail
inserts and a measured pre-workload compaction and checkpoint. The short
cases used one second of warm-up and three seconds of measurement per
workload. The sustained 50% primary-key read and 50% non-indexed UPDATE
cases used a three-second warm-up and 60 measured seconds, with three
fresh clusters per variant. WAL bytes are per transaction, including
read-only transactions in a mixed workload. The memory peak is the
container high-water mark, including PostgreSQL, pgbench and filesystem
cache. Timed workload throughput excludes initial load and compaction.
The measured Native CRUD build preceded the final compatibility fix for
FOR KEY SHARE on a historical version after a non-key update. The
benchmarked SQL uses no explicit SELECT FOR KEY SHARE.

## Sustained half-read, half-update at one million initial rows

| Variant | Repetition | TPS | P50 (ms) | P95 (ms) | P99 (ms) | WAL B/txn | Peak MiB | TPS including maintenance |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Heap | 1 | 17,348 | 0.210 | 0.475 | 0.780 | 95 | 1,195.3 | 17,198 |
| Heap | 2 | 18,673 | 0.202 | 0.435 | 0.679 | 94 | 1,191.9 | 18,552 |
| Heap | 3 | 20,265 | 0.192 | 0.394 | 0.525 | 94 | 1,211.9 | 20,122 |
| Native CRUD | 1 | 9,595 | 0.324 | 0.954 | 1.617 | 5,298 | 1,944.7 | 4,380 |
| Native CRUD | 2 | 9,948 | 0.328 | 0.931 | 1.324 | 5,318 | 1,951.7 | 4,574 |
| Native CRUD | 3 | 8,899 | 0.346 | 1.006 | 1.696 | 5,275 | 1,932.2 | 4,395 |

Maintenance throughput includes VACUUM for both variants, plus the
pre-workload and post-workload compactions and checkpoints for Native CRUD.
The write cost includes synchronous B-tree maintenance and full-page WAL
for retiring old tuple versions. All reported workload windows completed
with zero failed transactions.

| Variant | Rep | Table MiB initial / pre-maintenance / final | Index MiB initial / pre-maintenance / final | Estimated dead before VACUUM | Setup compaction and checkpoint s | VACUUM s | Compaction s | Checkpoint s |
| --- | ---: | --- | --- | ---: | ---: | ---: | ---: | ---: |
| Heap | 1 | 122.1 / 125.8 / 125.8 | 109.6 / 110.1 / 110.1 | 37,795 | — | 0.521 | — | — |
| Heap | 2 | 122.1 / 125.9 / 125.9 | 109.6 / 110.1 / 110.1 | 38,522 | — | 0.393 | — | — |
| Heap | 3 | 122.1 / 126.0 / 126.0 | 109.6 / 110.1 / 110.1 | 39,286 | — | 0.426 | — | — |
| Native CRUD | 1 | 193.2 / 286.0 / 195.9 | 109.6 / 134.5 / 134.5 | 304,549 | 2.388 | 66.612 | 2.224 | 0.228 |
| Native CRUD | 2 | 193.2 / 289.4 / 196.0 | 109.6 / 134.7 / 134.7 | 317,549 | 2.534 | 65.762 | 1.892 | 0.288 |
| Native CRUD | 3 | 193.2 / 279.7 / 195.7 | 109.6 / 134.2 / 134.2 | 285,027 | 2.255 | 57.481 | 1.374 | 0.371 |

## Short comparisons

Cells show TPS, p50/p95/p99 in milliseconds, and WAL bytes per transaction.
Workloads run in the order shown on the same cluster within each case.
The committed-delete workload runs on the two larger scales; the
10,000-row set uses rollback and reinsertion so it cannot exhaust the
seed keys. Generation directory runs the shared read and insert workloads.

### 10,000 initial rows

| Workload | Heap | Generation directory | Native CRUD |
| --- | --- | --- | --- |
| Primary-key hit | 54,799 (0.066/0.106/0.159) · 0 B | 42,727 (0.077/0.147/0.253) · 0 B | 50,537 (0.073/0.112/0.155) · 0 B |
| Primary-key miss | 55,276 (0.065/0.111/0.178) · 0 B | 44,189 (0.072/0.155/0.424) · 0 B | 53,300 (0.067/0.112/0.161) · 0 B |
| Email hit with primary-key subquery | 53,752 (0.070/0.112/0.165) · 0 B | 34,343 (0.090/0.217/0.429) · 0 B | 42,191 (0.084/0.143/0.228) · 0 B |
| Ordered 100-row range | 43,910 (0.084/0.120/0.168) · 0 B | 33,835 (0.106/0.178/0.288) · 0 B | 35,410 (0.103/0.151/0.244) · 0 B |
| Sequential insert | 12,282 (0.298/0.455/0.713) · 471 B | 10,586 (0.336/0.512/0.700) · 827 B | 11,285 (0.330/0.497/0.624) · 827 B |
| Permuted insert | 9,645 (0.327/0.695/1.438) · 504 B | 11,730 (0.314/0.463/0.577) · 878 B | 11,725 (0.314/0.469/0.605) · 879 B |
| 90% reads / 10% inserts | 40,537 (0.062/0.326/0.466) · 47 B | 39,193 (0.068/0.330/0.460) · 84 B | 38,895 (0.068/0.335/0.477) · 84 B |
| Non-indexed update | 13,230 (0.296/0.345/0.452) · 176 B | — | 4,523 (0.626/1.426/3.795) · 9,096 B |
| Indexed update | 12,439 (0.306/0.385/0.495) · 450 B | — | 4,234 (0.786/1.519/2.713) · 9,109 B |
| 90% reads / 10% updates | 45,777 (0.060/0.287/0.393) · 22 B | — | 15,314 (0.199/0.715/1.095) · 924 B |
| 50% reads / 50% updates | 21,469 (0.190/0.370/0.483) · 89 B | — | 5,882 (0.542/1.404/1.947) · 4,711 B |
| 10% reads / 90% updates | 11,425 (0.301/0.491/1.135) · 156 B | — | 3,243 (1.032/1.954/2.956) · 8,214 B |
| Delete and reinsert | 11,537 (0.307/0.480/0.757) · 497 B | — | 2,785 (1.275/2.498/3.683) · 9,072 B |
| Delete and roll back | 19,005 (0.198/0.313/0.496) · 96 B | — | 4,095 (0.779/2.007/4.069) · 8,312 B |

### 100,000 initial rows

| Workload | Heap | Generation directory | Native CRUD |
| --- | --- | --- | --- |
| Primary-key hit | 57,030 (0.066/0.102/0.133) · 0 B | 50,102 (0.075/0.112/0.149) · 0 B | 39,447 (0.076/0.146/0.431) · 0 B |
| Primary-key miss | 60,645 (0.063/0.096/0.116) · 0 B | 52,487 (0.067/0.121/0.199) · 0 B | 55,382 (0.065/0.109/0.155) · 0 B |
| Email hit with primary-key subquery | 51,832 (0.071/0.111/0.157) · 0 B | 41,327 (0.089/0.138/0.202) · 0 B | 41,903 (0.087/0.135/0.217) · 0 B |
| Ordered 100-row range | 37,494 (0.102/0.142/0.207) · 0 B | 28,247 (0.127/0.215/0.486) · 0 B | 32,014 (0.120/0.156/0.231) · 0 B |
| Sequential insert | 12,326 (0.296/0.410/0.610) · 471 B | 8,933 (0.354/0.757/1.728) · 834 B | 10,265 (0.346/0.583/1.092) · 835 B |
| Permuted insert | 12,715 (0.295/0.408/0.612) · 499 B | 11,238 (0.328/0.508/0.670) · 877 B | 11,931 (0.303/0.460/0.623) · 878 B |
| 90% reads / 10% inserts | 42,434 (0.062/0.310/0.435) · 47 B | 40,423 (0.069/0.309/0.429) · 84 B | 39,808 (0.070/0.313/0.432) · 83 B |
| Non-indexed update | 13,293 (0.292/0.355/0.460) · 185 B | — | 6,215 (0.504/0.939/2.311) · 9,150 B |
| Indexed update | 11,780 (0.313/0.469/0.662) · 444 B | — | 5,628 (0.629/0.940/1.424) · 9,613 B |
| 90% reads / 10% updates | 45,095 (0.061/0.291/0.400) · 18 B | — | 23,306 (0.097/0.541/0.867) · 921 B |
| 50% reads / 50% updates | 16,228 (0.216/0.529/1.156) · 90 B | — | 8,683 (0.352/0.971/1.293) · 4,578 B |
| 10% reads / 90% updates | 13,103 (0.301/0.417/0.676) · 160 B | — | 4,914 (0.756/1.227/1.644) · 8,186 B |
| Delete and reinsert | 10,149 (0.316/0.623/1.481) · 533 B | — | 3,775 (0.950/1.571/2.314) · 9,568 B |
| Delete and roll back | 20,294 (0.196/0.286/0.372) · 96 B | — | 9,697 (0.387/0.693/0.902) · 8,312 B |
| Committed delete | 12,184 (0.301/0.417/0.655) · 100 B | — | 7,150 (0.495/0.915/1.224) · 8,316 B |

### 1,000,000 initial rows

| Workload | Heap | Generation directory | Native CRUD |
| --- | --- | --- | --- |
| Primary-key hit | 49,498 (0.069/0.121/0.189) · 0 B | 47,179 (0.080/0.122/0.165) · 0 B | 48,558 (0.078/0.120/0.162) · 0 B |
| Primary-key miss | 56,619 (0.064/0.108/0.153) · 0 B | 50,524 (0.065/0.118/0.225) · 0 B | 56,214 (0.065/0.108/0.150) · 0 B |
| Email hit with primary-key subquery | 45,666 (0.076/0.133/0.207) · 0 B | 41,176 (0.094/0.140/0.204) · 0 B | 42,576 (0.092/0.135/0.184) · 0 B |
| Ordered 100-row range | 30,218 (0.112/0.222/0.470) · 0 B | 28,751 (0.132/0.184/0.284) · 0 B | 30,192 (0.130/0.179/0.248) · 0 B |
| Sequential insert | 12,761 (0.295/0.395/0.552) · 471 B | 10,530 (0.326/0.564/1.034) · 834 B | 10,152 (0.340/0.602/1.012) · 834 B |
| Permuted insert | 11,832 (0.304/0.436/0.642) · 501 B | 9,386 (0.345/0.702/1.455) · 877 B | 11,282 (0.326/0.507/0.632) · 881 B |
| 90% reads / 10% inserts | 40,563 (0.066/0.318/0.450) · 47 B | 27,168 (0.087/0.445/0.854) · 84 B | 37,487 (0.076/0.324/0.460) · 84 B |
| Non-indexed update | 12,775 (0.293/0.392/0.540) · 239 B | — | 5,782 (0.660/1.058/1.328) · 10,096 B |
| Indexed update | 12,877 (0.296/0.385/0.528) · 454 B | — | 5,045 (0.693/1.140/1.405) · 11,495 B |
| 90% reads / 10% updates | 40,339 (0.063/0.290/0.399) · 20 B | — | 26,698 (0.082/0.470/0.759) · 975 B |
| 50% reads / 50% updates | 19,212 (0.202/0.434/0.567) · 89 B | — | 8,617 (0.342/0.925/1.198) · 4,668 B |
| 10% reads / 90% updates | 12,010 (0.320/0.541/0.843) · 157 B | — | 4,005 (0.899/1.376/1.853) · 11,379 B |
| Delete and reinsert | 10,374 (0.353/0.585/0.859) · 519 B | — | 3,713 (1.009/1.565/2.241) · 9,629 B |
| Delete and roll back | 14,401 (0.217/0.528/1.246) · 107 B | — | 7,878 (0.406/0.853/2.502) · 8,312 B |
| Committed delete | 10,797 (0.341/0.531/0.869) · 145 B | — | 6,845 (0.517/0.939/1.362) · 8,328 B |

## Short-case resource and maintenance totals

Footprint and estimated dead versions are sampled after all timed
workloads in a case. Generation directory loads and runs the shared subset only.

| Initial rows | Variant | Table MiB initial / pre-maintenance / final | Index MiB initial / pre-maintenance / final | Estimated dead | Peak MiB | VACUUM s | Compaction s | Checkpoint s |
| ---: | --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| 10,000 | Heap | 1.2 / 21.3 / 21.3 | 1.0 / 16.5 / 16.5 | 101,876 | 302.6 | 0.137 | — | — |
| 10,000 | Generation directory | 1.9 / — / — | 1.0 / — / — | — | 284.6 | — | — | — |
| 10,000 | Native CRUD | 1.9 / 56.2 / 22.7 | 1.0 / 16.4 / 16.4 | 77,405 | 1,136.9 | 17.240 | 0.483 | 0.161 |
| 100,000 | Heap | 12.6 / 32.5 / 32.5 | 10.9 / 29.3 / 29.3 | 141,893 | 403.2 | 0.166 | — | — |
| 100,000 | Generation directory | 19.3 / — / — | 10.9 / — / — | — | 355.1 | — | — | — |
| 100,000 | Native CRUD | 19.3 / 82.2 / 34.1 | 10.9 / 27.2 / 27.2 | 136,173 | 1,328.6 | 22.219 | 0.305 | 0.191 |
| 1,000,000 | Heap | 122.1 / 143.6 / 143.6 | 109.6 / 126.0 / 126.0 | 152,259 | 1,243.9 | 0.844 | — | — |
| 1,000,000 | Generation directory | 193.2 / — / — | 109.6 / — / — | — | 1,665.2 | — | — | — |
| 1,000,000 | Native CRUD | 193.2 / 252.8 / 208.1 | 109.6 / 123.4 / 123.4 | 126,740 | 1,805.5 | 52.548 | 2.025 | 0.276 |

## Validation

An initial CRUD run found that the executor rejected the newer TID
during a Read Committed recheck, and an initial benchmark warm-up reused
keys from an earlier workload. Both paths were corrected before the
reported tests and measurements.

The final assertion build passed storage primitives, physical run
recovery, SQL, B-tree, compact-tail, generation, and CRUD suites. The
CRUD suite compares native heap and LSM results, including randomized
mutations, rollback, savepoints, lock compatibility, NOWAIT, SKIP
LOCKED, deadlocks, concurrent update and delete outcomes, Repeatable
Read serialization, historical key-share locking, and concurrent
unique-key changes. It checks an older snapshot after VACUUM and
compaction and verifies stable surviving TIDs. An EXPLAIN ANALYZE run
used the native unique email B-tree.

Forced shutdowns tested successor creation, retirement marking, the
point after synchronous B-tree maintenance, DELETE, and acknowledged
commits. Generation recovery tests on the final build also interrupt
publication, VACUUM waiting behind compaction, checkpoint and TRUNCATE.
Tests restart after WAL recycling and compare visible rows against heap.
Configured assertion-enabled check-world passed, including 229 core SQL
and 131 core isolation cases. Upstream recovery TAP 013 and 021 passed
all 28 assertions.

## Remaining work

Native CRUD retains exclusive manual compaction. A crash before publication
commit can strand an unreachable replacement file. Safe cleanup needs
durable rewrite ownership and coordination with transaction recovery,
tablespaces, and checkpoints. The file is inaccessible through the
relation catalog. Automatic orphan cleanup and online compaction remain
unimplemented, so their tests and measurements were skipped.

MERGE, ON CONFLICT, partition-moving UPDATE, Serializable isolation,
logical decoding, standby reads, external TOAST, index-only scans and
parallel scans remain unsupported.

## Modified files

- `src/backend/access/lsm/lsmam.c` and `lsm_run.c` implement tuple
  versioning, visibility, locking, reclamation and WAL-managed mutation.
- `src/backend/executor/execMain.c` admits native LSM UPDATE and DELETE.
  `src/backend/executor/nodeModifyTable.c` adds an injection point after
  synchronous update index maintenance.
- `src/include/storage/lock.h`, `src/backend/storage/lmgr/lmgr.c`,
  `src/backend/utils/adt/lockfuncs.c`, and
  `src/backend/utils/activity/wait_event_names.txt` implement the
  lock tag and its observability. `doc/src/sgml/system-views.sgml`
  documents the new lock type.
- `src/include/catalog/catversion.h` advances the catalog version.
- `hybriddb/scripts/test-lsm-crud` and `test-lsm-sql` exercise the
  revised SQL path.
- `hybriddb/scripts/benchmark`, `hybriddb/benchmarks/run.sh`,
  `update-indexed.sql` and `delete-reinsert.sql` exercise Native CRUD and
  measure maintenance.
- `hybriddb/README.md`, `hybriddb/docs/storage.md` and
  `hybriddb/.gitignore` document the behavior and retain this report.
  See the [storage design](../docs/storage.md) for the on-disk details.
