# HybridDB research report

HybridDB implements a native PostgreSQL 17 table access method for
log-structured row storage. The current prototype validates asynchronous
staging, bounded online compaction, native B-tree access, and adaptive
Bloom filtering. Durable deferred secondary-index maintenance, resumable
large-relation compaction, and a workload controller remain open.

## Architecture

```mermaid
flowchart LR
    SQL[SQL executor] --> Stage[Bounded LSM staging]
    Stage --> Raw[WAL-managed staging pages]
    Stage --> Runs[Packed runs and directory]
    Raw --> Worker[Background materialization]
    Worker --> Runs
    SQL --> Index[Native B-tree]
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

COPY sorts batches for supported simple nonunique secondary B-trees.
Primary and unique entries go through synchronous native checks. The
sorted batch uses native B-tree WAL and updates shared Bloom coverage
through the native insertion path. Committed entries are in the native
tree. An across-transaction pending store and merged index readers
remain open.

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
exact B-tree path. The current controller governs Bloom selection.
Staging uses bounded queue pressure and deadline policies.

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
HYBRIDDB_BENCH_SECONDS=1 HYBRIDDB_BENCH_ROUNDS=3 HYBRIDDB_WARMUP=0 \
  hybriddb/scripts/benchmark-core 10000 100000 500000 1000000
```

Run `test-lsm-million` in the release image with the repository mounted
at `/repo`. Installation commands and supported SQL are in the
[project README](../README.md).

## Completion status

The prototype demonstrates indexed LSM recovery at one million rows and
a benefit for some miss-heavy probes. The comparison also shows a
substantial mixed-workload and maintenance deficit. The completion
criteria still require durable deferred index entries and merged scans,
resumable compaction, and workload-wide policy selection before a final
integrated comparison.
