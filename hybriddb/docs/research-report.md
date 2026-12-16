# HybridDB research report

HybridDB implements a native PostgreSQL 17 table access method for
log-structured row storage. The current prototype validates asynchronous
staging, bounded online compaction, native B-tree access, and adaptive
Bloom filtering. The working tree also implements durable buffered
integer secondary indexes and adaptive maintenance scheduling.
Resumable large-relation compaction remains open.

## Architecture

```mermaid
flowchart LR
    SQL[SQL executor] --> Stage[Bounded LSM staging]
    Stage --> Raw[WAL-managed staging pages]
    Stage --> Runs[Packed runs and directory]
    Raw --> Worker[Background materialization]
    Worker --> Runs
    SQL --> Index[Native B-tree]
    SQL --> Pending[WAL-managed pending index entries]
    Pending --> Index
    Pending --> Filter
    Index --> Filter[Optional Bloom equality check]
    Filter --> Fetch[Logical TID resolution and MVCC]
    Fetch --> Raw
    Fetch --> Runs
    Runs --> Compact[Background compaction]
    Compact --> Publish[Transactional locator publication]
```

Inserts allocate an increasing logical TID under the staging shard lock.
The synchronous path writes packed records. The asynchronous path WAL-logs
staging records before commit. An active tail can collect subsequent
transactions until capacity or the worker deadline closes it. The
worker converts a frozen page in place. Reads and mutations always use
the durable tuple headers and PostgreSQL visibility rules.

Compaction copies under ShareUpdateExclusiveLock. At cutover the worker
conditionally takes AccessExclusiveLock, reconciles up to 32 source
blocks of appended rows and replays mutations from a bounded 64-entry
hint ring. Logical TIDs are tagged in mutation WAL. If the hints
overflow or the cutover lock is busy, the attempt leaves the source
generation in place. Publication updates the relation locator
transactionally. The copy cursor and retention horizon are still
process-local, so a restart starts a new copy when work is scheduled
again. Physical locator reuse stays disabled.

COPY sorts eligible B-tree batches. Opt-in deferred maintenance
uses a single bounded WAL-backed pending page for eligible nonunique
single-column int4 and int8 B-trees. A committed entry is searchable
through an ordered merge with the native tree, which deduplicates by
logical TID before applying normal MVCC visibility. Unsupported merge
shapes drain through the native tree before scanning. Primary and
unique indexes remain synchronous.

The worker sorts each batch in native key and TID order. It can
reapply an interrupted batch by looking up the exact key and TID,
including TIDs inside posting lists. It retires pending entries only
after native application. Bloom key publication precedes the WAL
append, and AUTO samples outcomes from the merged lookup.

## Read and write costs

Let N be index entries, R be compacted run-directory pages, P be
physical blocks in the append suffix, B be records per data block, K be
Bloom probes, and M be the number of keys buffered in a COPY batch.

| Operation | Dominant algorithmic work |
| --- | --- |
| Indexed point lookup | O(log N) B-tree descent, then O(log R) directory or O(log P) suffix probes and O(log B) search inside the selected packed block |
| Indexed range lookup | One B-tree descent followed by matching index entries and logical TID resolution |
| Staged point lookup | Normal resolution plus a bounded page decode before the page is materialized |
| Sorted COPY index batch | O(M log M) comparisons followed by native B-tree inserts |
| Bloom probe and key publication | O(K) bit probes or sets per populated stage |
| Online compaction | Sequential source copy plus bounded append and mutation replay |

Suffix search can inspect additional pages when interrupted extensions
leave gaps. Real costs also depend on visibility, cache behavior, WAL
volume and the number of versions visited.

Bloom coverage is installed only for supported equality probes. Shared
rebuilding maintains an active and a building generation. AUTO evaluates
OFF, SINGLE and DUAL using exact sampled B-tree outcomes, the observed
joint false-positive rate, and measured costs. Hysteresis avoids switching
on a single sample window. Unsupported or uncertain coverage uses the
exact B-tree path. The maintenance policies use observed write spacing, staged
bytes, queue pressure, and background service time. Index drain
targets change within a page-sized bound. A two-threshold timing band
keeps the target stable between adjustments. Moderate compaction debt
can wait for one staging window during an active write burst. Severe
fragmentation remains eligible for immediate dispatch.

## Measurements

The optimized four-scale matrix ran three rounds per size with the same
indexes, four clients, four CPUs, 4 GiB of memory, and the same durability
settings. Each timed workload lasted one second with zero warm-up.
HybridDB used compact synchronous inserts and sorted COPY batches.
These results characterize this configuration and fixture.

| Input rows | PostgreSQL maintenance-inclusive TPS | HybridDB maintenance-inclusive TPS |
| ---: | ---: | ---: |
| 10,000 | 33,034 | 24,846 |
| 100,000 | 30,353 | 23,419 |
| 500,000 | 28,361 | 19,275 |
| 1,000,000 | 26,496 | 15,318 |

```mermaid
xychart-beta
    title "Maintenance-inclusive throughput"
    x-axis [10k, 100k, 500k, 1m]
    y-axis "Transactions per second" 0 --> 35000
    bar [33034, 30353, 28361, 26496]
    bar [24846, 23419, 19275, 15318]
```

The first series is original PostgreSQL and the second is HybridDB.
At one million rows, HybridDB was 42.2% behind on maintenance-inclusive
throughput. It led on primary-key misses at 59,294 TPS versus 57,230.
For the 50/50 mixed workload, HybridDB generated 12.18 MB of WAL versus
2.27 MB and reached 9,418 TPS versus 18,186. Its maintenance interval
was 3.959 seconds versus 1.078. These measurements place WAL and
maintenance costs ahead of further miss-path tuning for this workload.

The million-user correctness fixture loaded and indexed every row,
updated every status, then restarted after an immediate shutdown. It
verified the complete status count and the same indexed data signature
for the other columns. The latest four-scale results and focused
ablations are described in the [development report](../DEVELOPMENT.md).

## Focused release follow-up

Compact manifest WAL images reduced COPY WAL by 12.0% across three
paired 100,000-row trials. Median rows per second moved from 187,791
to 183,131. In a separate exploratory mixed trial the combined
manifest and probe changes reduced median WAL from 6.41 MB to
4.56 MB while mixed TPS fell from 14,041 to 12,106. The probe
change was removed from the final code.

The equal-memory Bloom comparison used 119,812 filter bytes in
SINGLE, DUAL and AUTO. Median lookup times were 451.6 ms OFF,
378.5 ms SINGLE, 376.4 ms DUAL and 383.5 ms AUTO. AUTO selected
SINGLE in all three trials. It now shares the fixed-mode total
budget across its two candidates. The smaller candidates increase
the measured false-positive rate and retain exact lookup on positives.

## Reproduction

Build the pinned PostgreSQL and HybridDB release images and run the
matrix from the repository root.

```sh
hybriddb/scripts/build baseline
hybriddb/scripts/build modified
HYBRIDDB_BENCH_SECONDS=60 HYBRIDDB_BENCH_ROUNDS=3 HYBRIDDB_WARMUP=10 \
  hybriddb/scripts/benchmark-core 10000 100000 500000 1000000
```

Run the integrated million-record recovery fixture on the optimized
build with the same Docker resource limits.

```sh
docker run --rm --network none --platform linux/arm64 --cpus 4 --memory 4g \
  --shm-size 512m -v "$PWD:/repo:ro" hybriddb-modified:local \
  /repo/hybriddb/scripts/test-lsm-million
```

Use `--init` for recovery TAP containers so the harness can reap the
postmaster killed by the shared-memory fixture. Installation commands
and supported SQL are in the [project README](../README.md).

## Current release correctness validation

The optimized build loaded, indexed, updated and recovered one million
rows with buffered indexing, adaptive writes and AUTO Bloom enabled.
The indexed data signature was unchanged after the crash, and an
eligible secondary age range returned the same count and ID sum.
The assertion build passed 20 HybridDB engine fixtures, 229 PostgreSQL
SQL tests and 131 isolation tests. The upstream recovery run covered
52 TAP files and 628 assertions. The shared-memory test passed on a
separate run with Docker's init process after a postmaster cleanup
error in the original container.

## Four-scale integrated smoke comparison

Three optimized runs per configuration used four clients, one second
per workload, identical durability settings, and the same primary key and
name, email, and age indexes. HybridDB used buffered indexing, adaptive
writes, and AUTO Bloom. These are screening measurements. The extra age
index and age-range workload differ from the historical comparison.

| Loaded users | PostgreSQL maintenance-inclusive TPS | HybridDB maintenance-inclusive TPS |
| ---: | ---: | ---: |
| 10,000 | 31,915 | 23,330 |
| 100,000 | 30,502 | 21,025 |
| 500,000 | 28,542 | 19,009 |
| 1,000,000 | 27,356 | 15,940 |

At one million rows, HybridDB was 41.7% behind on median
maintenance-inclusive throughput. Primary-key misses were 1.7% faster,
and singleton inserts were 9.5% slower. The largest measured deficits
were existing-name reads and 32-row inserts, followed by age ranges and
mixed reads and updates. The tables report medians across the three runs.

| One-million-row workload | PostgreSQL TPS | HybridDB TPS | PostgreSQL P50/P95/P99 (ms) | HybridDB P50/P95/P99 (ms) |
| --- | ---: | ---: | --- | --- |
| Primary-key miss | 57,705 | 58,672 | 0.064 / 0.102 / 0.131 | 0.064 / 0.102 / 0.134 |
| Existing name | 221 | 26 | 16.516 / 36.775 / 42.180 | 146.373 / 195.886 / 195.930 |
| Age range with LIMIT | 44,927 | 8,880 | 0.091 / 0.124 / 0.154 | 0.410 / 0.752 / 0.830 |
| Singleton insert | 12,872 | 11,647 | 0.300 / 0.374 / 0.487 | 0.312 / 0.469 / 0.769 |
| 32-row insert | 4,582 | 869 | 0.734 / 1.122 / 1.980 | 4.511 / 5.148 / 6.743 |
| Mixed reads and updates | 17,546 | 9,320 | 0.205 / 0.419 / 0.511 | 0.394 / 0.803 / 1.294 |

| One-million-row resource measurement | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| COPY WAL bytes | 441,211,552 | 577,779,680 |
| Maintenance WAL bytes | 63,354,032 | 196,469,768 |
| Workload container CPU seconds | 32.405 | 37.364 |
| Peak container memory bytes | 1,429,008,384 | 1,715,609,600 |
| Pre-maintenance table bytes | 151,904,256 | 218,202,112 |
| Pre-maintenance index bytes | 144,900,096 | 126,967,808 |
| Maintenance wall seconds | 1.198 | 3.391 |

Maintenance included VACUUM and CHECKPOINT on both engines and manual
compaction on HybridDB. Workload-created row counts differed because
these were fixed-duration tests. The raw output is in
`results/core-matrix.6AKOjZ` and `results/core-matrix.gALxqd`.

### 10,000-row feature ablation

Each row changed one setting from the integrated HybridDB configuration
and ran the same workload sequence. These one-second samples screen for
large effects. The small differences do not establish a stable policy
ranking.

| Configuration | Maintenance-inclusive TPS |
| --- | ---: |
| Buffered indexes, adaptive writes, AUTO Bloom | 23,771 |
| Synchronous secondary indexes | 22,941 |
| Adaptive writes disabled | 23,104 |
| Bloom OFF | 23,086 |
| Bloom SINGLE | 22,283 |
| Bloom DUAL | 23,973 |

The baseline for this ablation is the first integrated 10,000-row run.
All five variants used the same integer age index and durability
settings. The raw logs are under `results/modified-10000-20261216T0601*`
and `results/modified-10000-20261216T060226Z.5z2JrG`.

At one million rows, a separate control kept AUTO Bloom and the same
four indexes while disabling both buffered indexing and adaptive writes.
It measured 15,200 maintenance-inclusive TPS, against a median of
15,940 with both features enabled. The integrated runs ranged from
15,935 to 16,150 TPS. The control suggests a modest combined benefit,
with one control run insufficient to isolate the gains or estimate their
variance. The log is in
`results/modified-1000000-20261216T060807Z.yV05Pd/benchmark.log`.

## Targeted release profiling

At one million rows, the diagnostic name lookup for user ID 42
returned 52,926 rows. PostgreSQL used a bitmap heap scan. HybridDB used
a sequential scan, filtering 947,074 rows. The only logical TID lookup
reported by HybridDB was the primary-key lookup in the subquery. It
examined 13 suffix probe pages, 13 manifests and one data block.
This profile puts the bulk of the work in the scan and filtering path
for this name frequency.

A scan-local cache for the insertion visibility of a committed XID
was tested on the same data, with eight warm executions per image.
The execution-time medians were 154.69 ms before and 153.79 ms with the
cache. The change was discarded because the 0.6% difference did not
justify a change to the visibility path.

In a single 32-row insert immediately after a checkpoint, PostgreSQL
logged 44,425 WAL bytes and HybridDB logged 57,474. PostgreSQL logged
six full-page images and HybridDB logged nine. The plans took 0.58 ms
and 2.34 ms respectively. The isolated sample shows higher page and WAL
cost with the existing indexes and does not identify how much time
concurrent clients spend waiting for locks.

Separate four-client wait sampling found no wait event in 707 of 717
active-backend samples for HybridDB name reads. For 32-row inserts,
392 of 712 active-backend samples were waiting on a heavyweight page
lock. WALWrite and WalSync accounted for 110 samples between them.
PostgreSQL's equivalent insert sample was dominated by WALWrite,
WalSync and BufferContent waits. The sampling run was separate from
the throughput trials.

Adaptive writers now use the synchronous native insertion path when
the pending-index page is locked, while the worker can continue
draining earlier pending entries. A matched 12-second test moved
32-row insert throughput from 720 to 1,344 TPS. Heavyweight page waits
fell from 392 samples to zero. Relation extension became the largest
recorded wait, with 255 samples. These are focused measurements under
sampling, so the sustained benchmark below records its build and
results separately. Fault injection held the pending lock in the
worker and verified visibility and crash recovery for a direct insert.
The fallback build passed 20 HybridDB fixtures, 229 PostgreSQL SQL
tests, 131 isolation tests, and 632 recovery TAP assertions. Its optimized
million-row fixture again loaded, indexed, updated, and crash-recovered
all rows with the same indexed data signature.

### Sustained million-row comparison

One matched trial on revision `62aa42cee7` before the contention fallback measured each targeted
workload for 60 seconds after 10 seconds of warmup. Both images used four
clients, the same indexes, seed, and durability settings. This trial
covers the two largest regressions from the smoke matrix.

| Workload | PostgreSQL TPS | HybridDB TPS | PostgreSQL P50/P95/P99 (ms) | HybridDB P50/P95/P99 (ms) |
| --- | ---: | ---: | --- | --- |
| Existing name | 189.95 | 20.71 | 18.335 / 41.947 / 53.362 | 183.553 / 233.136 / 359.765 |
| 32-row insert | 2,633.79 | 470.87 | 1.059 / 3.371 / 7.732 | 6.660 / 14.108 / 42.562 |

The insert workload generated 16,051 WAL bytes per PostgreSQL transaction
and 25,756 per HybridDB transaction. The two workloads plus maintenance
averaged 1,371 and 226 TPS respectively. Maintenance took 3.54 seconds
for PostgreSQL and 10.08 seconds for HybridDB, including the latter's
manual compaction. These fixed-duration runs created different numbers
of rows, so total storage, memory, and WAL should be read with the row
counts in the raw logs.

The fallback build repeated both workloads under the same conditions.

| Workload | HybridDB with fallback TPS | P50/P95/P99 (ms) |
| --- | ---: | --- |
| Existing name | 25.56 | 149.222 / 180.444 / 264.626 |
| 32-row insert | 1,256.20 | 2.907 / 4.758 / 7.685 |

Insert throughput increased 167% from the pre-change HybridDB run and
was 52% below PostgreSQL. WAL averaged about 25,005 bytes per insert
transaction. The two workloads plus maintenance averaged 568 TPS.
Maintenance took 15.17 seconds after the faster workload inserted
more rows. The fallback only changes writes, so the difference in
name-lookup scores is not attributed to the patch.

The raw results are in
`results/baseline-1000000-20261216T125844Z.T421RQ/benchmark.log`,
`results/modified-1000000-20261216T130118Z.vh26p5/benchmark.log`,
and `results/modified-1000000-20261216T131442Z.ygCYPP/benchmark.log`.
The full sustained four-scale matrix and repeated feature ablations
remain pending.

## Release benchmark figures

![Four-scale smoke medians and separate sustained 32-row insert throughput](benchmark-results.svg)

The upper panel uses the historical one-second smoke medians. The lower
panel uses the existing single 60-second trials at one million users.
Neither panel represents the full sustained comparison. The initial
comparison failed before the first trial's maintenance phase. Its
individual workload windows are preserved in
`results/core-matrix.CZG6tI` and excluded from comparison medians.
The replacement comparison runs before the ablations in the
[release checklist](../DEVELOPMENT.md#research-release-checklist).

## Completion status

The historical comparison shows a mixed-workload and maintenance
deficit. The current index and workload paths can be benchmarked with
the same age index on both engines. Those results use a different index
set from the historical comparison. Resumable compaction is deferred for this research release. The current
publication proof ties locator ownership to the transaction that can
also delete the replacement on abort. A resumable replacement needs an
independent durable publication record and an ownership lifetime that
recovery and reclamation can identify without relying on transaction
status alone. The capped compactor restarts interrupted copies from the
source. The 4,096-block scheduling cap and exclusion of physical locator
reuse remain in force.
