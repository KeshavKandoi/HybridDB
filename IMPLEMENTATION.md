# HybridDB implementation guide

HybridDB is an independent research project by Keshav Kandoi built on PostgreSQL 17.12. PostgreSQL supplies the parser, executor, transaction manager, WAL infrastructure, buffer manager and B-tree implementation. HybridDB adds an LSM table access method and integration with those systems. The repository retains the upstream history and attribution.

## Repository delta

The counts below compare committed `HEAD` at `2f2fd81d73` with the pinned PostgreSQL 17.12 ancestor `7b538b9f2c09b4da8785f3dbded9f6d8a141bde7`. They are Git line diffs, including tests and documentation in the repository-wide figure. They do not measure individual authorship of every line or upstream work present before the baseline.

| Scope | Files | Insertions | Deletions |
| --- | ---: | ---: | ---: |
| Entire committed delta | 109 added, 56 modified | 23,100 | 126 |
| LSM C implementation and LSM access headers | 15 added | 7,055 | 0 |
| Backend C, include headers and catalog data delta | 63 added or modified | 9,765 | 100 |

The narrow LSM count includes eight `src/backend/access/lsm/*.c` files and seven `src/include/access/lsm*.h` files. The broader core count includes modifications to inherited files and excludes benchmark output, generated files, documentation and test expected output. Git records 142 commits after the baseline, all with author identity `keshav kandoi <kandoikeshav2004@gmail.com>`. Commit author metadata identifies the recorded author, while the project ownership statement reflects the maintainer's description.

Reproduce the counts from the repository root.

```sh
base=7b538b9f2c09b4da8785f3dbded9f6d8a141bde7
git diff --shortstat "$base" HEAD
git diff --shortstat "$base" HEAD -- 'src/backend/access/lsm/*.c' 'src/include/access/lsm*.h'
git diff --shortstat "$base" HEAD -- 'src/backend/**/*.c' 'src/include/**/*.h' 'src/include/catalog/*.dat'
git shortlog -sne "$base"..HEAD
```

## Architecture

```mermaid
flowchart LR
    SQL[SQL executor and MVCC] --> AM[LSM table access method]
    SQL --> BT[PostgreSQL B-tree]
    BT --> Bloom[Optional Bloom coverage]
    Bloom --> TID[Logical TID resolution]
    TID --> Dir[Generation and append-run directory]
    Dir --> Run[WAL-managed LSM runs]
    AM --> Stage[Staging and writer coordination]
    Stage --> Run
    Run --> Compact[Capped compaction]
    WAL[PostgreSQL WAL] --> Stage
    WAL --> BT
```

## Component map

| Component | PostgreSQL functionality | HybridDB modification | Source files | Engineering purpose |
| --- | --- | --- | --- | --- |
| Table storage | Table access method API and MVCC snapshots | LSM table AM and logical TID resolution | [lsmam.c](src/backend/access/lsm/lsmam.c), [catalog registration](src/include/catalog/pg_am.dat) | Expose LSM row versions through native SQL and indexes |
| MemTables and runs | Shared memory, buffers and WAL | Staging generations, sorted blocks and background materialization | [lsm_memtable.c](src/backend/access/lsm/lsm_memtable.c), [lsm_stage.c](src/backend/access/lsm/lsm_stage.c), [lsm_run.c](src/backend/access/lsm/lsm_run.c), [lsm_block.c](src/backend/access/lsm/lsm_block.c) | Durable staged writes and ordered run storage |
| Indexes | Native B-tree access method | Eligible buffered nonunique secondary entries and merged scans | [nbtree.c](src/backend/access/nbtree/nbtree.c), [nbtsearch.c](src/backend/access/nbtree/nbtsearch.c) | Preserve native index semantics while batching eligible maintenance |
| Bloom filters | B-tree equality scans | Shared coverage, rebuild and adaptive filter modes | [lsm_bloom.c](src/backend/access/lsm/lsm_bloom.c), [lsm_bloom_scan.c](src/backend/access/lsm/lsm_bloom_scan.c) | Avoid eligible exact lookups when coverage proves absence |
| Lookup and bitmap scans | Index and bitmap executor | Append-run directory, logical range handling and pinned-block retrieval | [lsm_directory.c](src/backend/access/lsm/lsm_directory.c), [lsmam.c](src/backend/access/lsm/lsmam.c), [nodeBitmapHeapscan.c](src/backend/executor/nodeBitmapHeapscan.c), [tidbitmap.c](src/backend/nodes/tidbitmap.c) | Resolve index references and process matching versions |
| Concurrent publication | LWLocks and WAL insertion | Optional coordinator and adaptive writer selection | [lsm_stage.c](src/backend/access/lsm/lsm_stage.c), [guc_tables.c](src/backend/utils/misc/guc_tables.c) | Group eligible inserts while preserving ordered publication |
| Compaction | Relation rewrite and transactional storage | Concurrent copying with bounded reconciliation and transactional replacement | [lsmam.c](src/backend/access/lsm/lsmam.c), [storage.c](src/backend/catalog/storage.c) | Reduce run fragmentation while preserving logical TIDs |
| Recovery | Transaction WAL, two-phase transactions and physical backup | Rewrite ownership and recovery integration | [xact.c](src/backend/access/transam/xact.c), [twophase.c](src/backend/access/transam/twophase.c), [storage.c](src/backend/catalog/storage.c), [recovery tests](hybriddb/scripts/test-rewrite-pitr) | Reconcile storage lifecycle across commit, rollback and recovery |
| Benchmarking | pgbench and PostgreSQL statistics | Reproducible matched workloads, resumption and reports | [matrix.py](hybriddb/benchmarks/matrix.py), [run.sh](hybriddb/benchmarks/run.sh) | Compare performance under matching settings |

## Reading order

1. Start with [lsmam.c](src/backend/access/lsm/lsmam.c) for the table access method and read/write paths.
2. Follow [lsm_stage.c](src/backend/access/lsm/lsm_stage.c), [lsm_memtable.c](src/backend/access/lsm/lsm_memtable.c) and [lsm_run.c](src/backend/access/lsm/lsm_run.c) for publication and durable storage.
3. Read [lsm_directory.c](src/backend/access/lsm/lsm_directory.c), [lsm_block.c](src/backend/access/lsm/lsm_block.c) and the bitmap path in `lsmam.c` for indexed reads.
4. Review [nbtree.c](src/backend/access/nbtree/nbtree.c), [nbtsearch.c](src/backend/access/nbtree/nbtsearch.c) and [lsm_bloom_scan.c](src/backend/access/lsm/lsm_bloom_scan.c) for index maintenance and filter coverage.
5. Use [HybridDB tests](hybriddb/scripts/), the [research report](hybriddb/docs/research-report.md) and the [benchmark report](hybriddb/docs/benchmarks/v1/report.md) for validation and measured results.

The background compactor has a 4,096-block scheduling cap. Resumable compaction, independent physical publication and index-only scans remain future work. See [limitations](hybriddb/README.md#limitations-and-research) for the supported scope.

The [next-release notes](RELEASE_NOTES.md) record the staged-write publication experiment and its validation.
