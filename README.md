# HybridDB

HybridDB is a single-node database research project by **Keshav Kandoi**, built on PostgreSQL 17.12. It investigates how WAL-backed log-structured row storage, native PostgreSQL B-trees and adaptive policies interact under real SQL workloads.

[Implementation guide](IMPLEMENTATION.md) · [Benchmark report](hybriddb/docs/benchmarks/v1/report.md) · [HTML report](hybriddb/docs/benchmarks/v1/report.html) · [Quick start](hybriddb/README.md#build-and-run)

## Project ownership and upstream attribution

HybridDB is independently developed by Keshav Kandoi on top of PostgreSQL. This repository preserves PostgreSQL source, history, copyright notices and contributor attribution. Upstream contributors and historical commits appear in GitHub history because the project builds on that inherited repository. PostgreSQL's work is distinct from the HybridDB changes described below.

## What I built

- A custom [LSM table access method](src/backend/access/lsm/lsmam.c) with stable logical TIDs and PostgreSQL MVCC.
- [WAL-managed staging and writer coordination](src/backend/access/lsm/lsm_stage.c), [MemTables](src/backend/access/lsm/lsm_memtable.c) and [asynchronous run materialization](src/backend/access/lsm/lsm_run.c).
- [Adaptive Bloom coverage](src/backend/access/lsm/lsm_bloom_scan.c), [native B-tree integration](src/backend/access/nbtree/nbtree.c) and [buffered secondary-index scans](src/backend/access/nbtree/nbtsearch.c).
- A [generation-aware append-run directory](src/backend/access/lsm/lsm_directory.c), [bitmap retrieval and online compaction](src/backend/access/lsm/lsmam.c), and [transactional storage ownership](src/backend/catalog/storage.c).
- [Recovery and PITR tests](hybriddb/scripts/test-rewrite-pitr) and an [automated benchmark framework](hybriddb/benchmarks/matrix.py).

## Engineering highlights

The committed delta from the pinned PostgreSQL 17.12 ancestor contains **109 added files**, **56 modified files**, **23,100 inserted lines** and **126 deleted lines**. The eight LSM C files and seven LSM access headers contain **7,055 added lines**. Git records **142 post-baseline commits** under Keshav Kandoi's author identity. These counts are scoped and reproducible in the [implementation guide](IMPLEMENTATION.md#repository-delta).

## Architecture

```mermaid
flowchart LR
    SQL[SQL executor and MVCC] --> AM[LSM table access method]
    SQL --> BT[Native B-tree]
    BT --> Bloom[Optional Bloom coverage]
    Bloom --> TID[Logical TID resolution]
    TID --> Dir[Generation and append-run directory]
    Dir --> Runs[Sorted LSM runs]
    AM --> Stage[WAL-backed staging]
    Stage --> Runs
    WAL[PostgreSQL WAL] --> Stage
    Runs --> Compact[Capped transactional compaction]
```

## Original implementation and source code navigation

Start with the [implementation guide](IMPLEMENTATION.md#reading-order). The main storage code lives in [`src/backend/access/lsm/`](src/backend/access/lsm/), while the [access headers](src/include/access/), [HybridDB scripts and fixtures](hybriddb/scripts/), [benchmark framework](hybriddb/benchmarks/) and [research documentation](hybriddb/docs/) cover integration and evaluation. PostgreSQL core modifications include its B-tree, executor, transaction and storage lifecycle code.

## Storage engine internals

The LSM table AM stores row versions in WAL-managed staging and sorted runs. The directory maps logical key ranges to run metadata. Background compaction copies under a writer-compatible lock and reconciles bounded changes before transactional publication. The background scheduler retains a 4,096-block cap.

## Read and write execution flow

A B-tree supplies logical TIDs that the table AM resolves through the directory and runs before applying MVCC visibility. Native exact and lossy bitmap scans group matching TIDs by run and use validated pinned-buffer views. Writes enter the existing serialized publication path or the optional writer coordinator. Primary and unique indexes remain synchronous. Eligible nonunique integer secondary indexes can use durable buffered maintenance.

## Performance benchmarks

The published V1 standard comparison started each trial with one million users, used four clients and measured three matched rounds with 15-second windows. Six trials and 72 measured windows completed with zero failed transactions. Both engines used matching resource and durability settings.

| Metric | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Median maintenance-inclusive TPS | 29,098 | 21,945 |
| Existing username lookup TPS | 201.3 | 65.0 |
| 32-row registration TPS | 4,145.8 | 1,372.6 |
| Primary-key range TPS | 37,527.4 | 22,719.6 |

Median paired changes were −67.7%, −66.9% and −40.5% for those three workloads. Primary-key and username misses varied in direction across rounds. The [full report](hybriddb/docs/benchmarks/v1/report.md), [HTML charts](hybriddb/docs/benchmarks/v1/report.html), [CSV](hybriddb/docs/benchmarks/v1/results.csv) and [JSON](hybriddb/docs/benchmarks/v1/results.json) contain the measured results. Earlier HybridDB-only writer-coordination improvements are documented separately in [DEVELOPMENT.md](hybriddb/DEVELOPMENT.md#adaptive-writer-coordination).

See the [next-release notes](RELEASE_NOTES.md) for the staged-write publication experiment.

## One-million-record demonstration

```sh
hybriddb/scripts/build modified
./hybriddb/scripts/demo-million
```

The terminal demo loads users, exercises indexed reads and writes, runs concurrent transactions, and verifies an indexed full-row signature after immediate shutdown and recovery.

## Durability and crash recovery

PostgreSQL WAL and transaction visibility protect staged rows and indexes. The integrated validation covers concurrent CRUD, savepoints, recovery, physical backup and PITR. The one-million-row fixture updates every row and verifies its indexed signature after restart. [Validation record](hybriddb/DEVELOPMENT.md#final-integrated-release-validation).

## Installation and quick start

On ARM64 with Docker and Python 3, run from the repository root.

```sh
hybriddb/scripts/build baseline
HYBRIDDB_BUILD_IMAGE=hybriddb-modified:final-integrated hybriddb/scripts/build modified
./hybriddb/scripts/benchmark quick
```

See the [installation and configuration guide](hybriddb/README.md#build-and-run).

## Testing and reproducibility

The integrated assertion build passed 24 HybridDB fixtures, 229 PostgreSQL SQL regression tests, 131 isolation tests and 632 recovery TAP assertions. Commands, dataset configuration and resume behavior are in the [benchmark guide](hybriddb/README.md#benchmarks).

```sh
./hybriddb/scripts/benchmark standard
./hybriddb/scripts/benchmark report
```

## Known limitations

HybridDB is a research prototype. LSM index-only scans, Serializable isolation, standby reads, external TOAST and cross-partition row moves remain unsupported. Physical locator reuse remains disabled. Writer coordination AUTO is opt-in. [Detailed limitations](hybriddb/README.md#limitations-and-research).

## Roadmap

Future research includes index-only visibility, resumable large-relation compaction and independently published physical runs. [Architecture review](hybriddb/docs/architecture-review.md).

## License and acknowledgements

HybridDB is distributed under the [PostgreSQL License](COPYRIGHT). PostgreSQL source, contributor notices and upstream history remain part of this repository.
