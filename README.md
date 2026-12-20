# HybridDB

HybridDB is a PostgreSQL 17 research engine combining log-structured row storage with native PostgreSQL indexes and transaction processing. It explores durable staging, logical row identifiers and adaptive maintenance on a single node.

## Key engineering achievements

- A WAL-managed LSM table access method with stable logical TIDs and MVCC visibility.
- Native B-tree integration, including durable buffered maintenance for eligible nonunique integer indexes.
- Generation-aware append-run lookup and native exact and lossy bitmap scans with run-oriented, pinned-buffer retrieval.
- Shared adaptive Bloom coverage and an optional concurrent writer coordinator.
- Crash recovery, physical backup and point-in-time recovery fixtures.

## Architecture

```mermaid
flowchart LR
    SQL[PostgreSQL SQL and MVCC] --> Index[Native B-tree]
    SQL --> Stage[WAL-managed staging]
    Index --> Bloom[Optional Bloom coverage]
    Bloom --> TID[Logical TID resolution]
    TID --> Dir[Generation and append-run directory]
    Dir --> Runs[Sorted LSM runs]
    Stage --> Runs
    Runs --> Compact[Capped transactional compaction]
    WAL[PostgreSQL WAL] --> Stage
    WAL --> Index
```

## LSM storage engine

The `lsm` table access method stores row versions in WAL-managed staging and sorted runs. Logical TIDs connect index entries to versions across transactional file replacement. The append-run directory and bitmap retrieval path reduce repeated run discovery for eligible reads.

## B-tree indexing

Primary and unique indexes use synchronous native B-tree insertion. Eligible single-column nonunique `int4` and `int8` indexes support durable pending entries and ordered merged scans. Unsupported pending scan shapes drain entries before using the native path. [Indexing details](hybriddb/results/native-indexing.md).

## Adaptive Bloom filters

Shared per-index filters support OFF, SINGLE, DUAL and AUTO modes for eligible equality lookups. Coverage validation falls back to exact lookup when a negative result cannot be established safely. [Bloom design](hybriddb/docs/bloom-filters.md).

## Concurrent writes

An optional writer coordinator groups concurrent inserts for ordered WAL publication. `lsm.writer_lanes` supports OFF, ON and AUTO. OFF is the default, and AUTO is opt-in. Earlier matched internal tests found higher bulk throughput with coordination alongside mixed-workload regressions. These are comparisons between HybridDB configurations. [Measurements](hybriddb/DEVELOPMENT.md#adaptive-writer-coordination).

## WAL durability and crash recovery

Staged rows and index changes use PostgreSQL WAL and transaction visibility. The integrated validation covered rollback, savepoints, crash recovery, physical backup and PITR. [Validation record](hybriddb/DEVELOPMENT.md#final-integrated-release-validation).

## One-million-record demonstration

The terminal demonstration loads one million users, exercises primary and email indexes, performs writes and concurrent reads, then checks a full-row indexed signature after immediate shutdown and recovery.

```sh
hybriddb/scripts/build modified
./hybriddb/scripts/demo-million
```

## Performance highlights

In a previous three-pair internal experiment at 16 clients, coordinated 32-row inserts improved median paired throughput by 67.77% over the original HybridDB path. AUTO improved it by 34.86%. Those results describe HybridDB configurations under the tested workload. [Experiment record](hybriddb/DEVELOPMENT.md#adaptive-writer-coordination).

## PostgreSQL benchmark comparison

The latest standard comparison used one million starting users, four clients, three matched rounds, five-second warmups and 15-second measured windows. All six trials and 72 measured windows completed with zero failed transactions. Both engines used the benchmark's matching durability and resource settings.

| Metric | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Median maintenance-inclusive TPS | 29,098 | 21,945 |
| Existing username lookup TPS | 201.3 | 65.0 |
| 32-row registration TPS | 4,145.8 | 1,372.6 |
| Primary-key range TPS | 37,527.4 | 22,719.6 |

Median paired throughput changes were −67.7% for username lookup, −66.9% for 32-row registration and −40.5% for primary-key ranges. Primary-key and username misses varied in direction across rounds. Median TPS ratios and median paired changes are distinct calculations.

[Full benchmark report](hybriddb/results/latest/report.md) · [Standalone HTML report](hybriddb/results/latest/report.html) · [CSV](hybriddb/results/latest/results.csv) · [JSON](hybriddb/results/latest/results.json) · [Historical timing audit](hybriddb/docs/sustained-results.md)

## Installation and quick start

On ARM64 with Docker and Python 3, build the pinned PostgreSQL baseline and HybridDB images from the repository root.

```sh
hybriddb/scripts/build baseline
HYBRIDDB_BUILD_IMAGE=hybriddb-modified:final-integrated hybriddb/scripts/build modified
./hybriddb/scripts/benchmark quick
```

[Installation and configuration guide](hybriddb/README.md).

## Testing and reproducibility

The integrated assertion build passed 24 HybridDB fixtures, 229 PostgreSQL SQL regression tests, 131 isolation tests and 632 recovery TAP assertions. The million-row fixture updated all rows and recovered its indexed signature. [Validation details](hybriddb/DEVELOPMENT.md#final-integrated-release-validation).

```sh
./hybriddb/scripts/benchmark standard
./hybriddb/scripts/benchmark report
```

The [benchmark guide](hybriddb/README.md#benchmarks) describes full runs, component experiments and resuming interrupted trials.

## Current limitations

HybridDB is a research prototype. Index-only scans, Serializable isolation, standby reads, external TOAST and cross-partition row moves remain unsupported for LSM tables. Background compaction retains a 4,096-block scheduling cap, and physical locator reuse remains disabled. [Detailed limitations](hybriddb/README.md#limitations-and-research).

## Future roadmap

Research opportunities include index-only visibility, resumable large-relation compaction and independently published physical runs. [Architecture review](hybriddb/docs/architecture-review.md).

## License

HybridDB builds on PostgreSQL and is distributed under the [PostgreSQL License](COPYRIGHT). PostgreSQL copyright notices and attribution remain in the source distribution.
