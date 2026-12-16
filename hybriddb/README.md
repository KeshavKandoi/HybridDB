# HybridDB

HybridDB is an experimental PostgreSQL 17 storage engine for studying
log-structured row storage with PostgreSQL transactions and native
B-tree indexes. Its built-in `lsm` table access method stores row
versions in its own relation files and exposes ordinary SQL.

## Storage architecture

Rows pass through bounded staging into WAL-managed sorted runs or a
persistent append tail. Optional asynchronous staging records tuples
durably before a worker materializes them. Each version has a stable
logical TID. Native secondary indexes resolve it through the run
directory or append tail, then apply PostgreSQL snapshot visibility.

Background compaction copies under a writer-compatible lock, reconciles
bounded changes, and conditionally acquires the exclusive lock to publish
the replacement. With `lsm.buffered_btree=on`, eligible nonunique
`int4` and `int8` single-column indexes retain pending keys in a WAL-backed
fork. Ordinary ordered MVCC scans merge both sources. Primary and unique
indexes remain synchronous. Shared Bloom coverage includes pending keys
and supports OFF, SINGLE, DUAL and AUTO on eligible equality lookups.

`lsm.adaptive_writes=on` uses write spacing, queue pressure and measured
worker service time to choose write and drain policies. Under contention,
eligible adaptive writers can insert directly into the native B-tree
while a worker drains the pending page. Set
`lsm.async_runs=on` and `lsm.pending_worker=on` to enable the adaptive
staging path.

The engine supports INSERT, COPY, SELECT, UPDATE, DELETE, MERGE,
ON CONFLICT, native primary and secondary B-trees, PostgreSQL row-lock
strengths, Read Committed, Repeatable Read, VACUUM and ANALYZE.
See the [storage design](docs/storage.md),
[Bloom filters](docs/bloom-filters.md), and
[research report](docs/research-report.md).

## Build and run

Run these commands from the repository root on ARM64 with Docker,
Docker Compose, Git and Python 3. The baseline is pinned to upstream
PostgreSQL revision `7b538b9f2c09b4da8785f3dbded9f6d8a141bde7`.

```sh
hybriddb/scripts/build baseline
hybriddb/scripts/build modified
hybriddb/scripts/compose up -d --wait baseline modified
hybriddb/scripts/compose exec modified psql -X -d postgres
```

The services use separate clusters and bind on loopback ports 55471 and
55472. Use a fresh cluster for binaries with different catalog versions.
Use the Unix socket inside the service for local SQL access.

```sql
CREATE TABLE users (id bigint PRIMARY KEY, name text NOT NULL, email text UNIQUE)
USING lsm;
CREATE INDEX users_name ON users (name);
SET lsm.compact_inserts = on;
INSERT INTO users VALUES (101, 'Alice', 'alice@example.test');
UPDATE users SET name = 'Alice Shah' WHERE id = 101 RETURNING *;
SELECT * FROM users WHERE id = 101 FOR UPDATE;
VACUUM (VERBOSE, ANALYZE) users;
SELECT lsm_compact('users');
```

## Benchmarks

Run the existing four-scale comparison using the release images built
above. The harness defaults to three 60-second measurements per
workload with 10 seconds of warmup. It generates missing datasets and
records TPS, latency,
WAL, CPU, memory, storage, and maintenance-inclusive throughput.

```sh
hybriddb/scripts/benchmark-core 10000 100000 500000 1000000
```

The matrix uses the same age index on both engines to exercise buffered
integer indexes. Run the repeated one-million-user ablations separately
to avoid competing with the comparison for hardware resources.

```sh
HYBRIDDB_BENCH_SUITE=ablation hybriddb/scripts/benchmark-core 1000000
```

The validated kernel and million-row correctness results are available.
The full sustained comparison and repeated ablations are pending.
Check the [release checklist](DEVELOPMENT.md#research-release-checklist)
for the local run logs and completion status.

Each ablation changes one setting from the integrated configuration.
Disabling adaptive writes retains asynchronous staging, and the
batching control disables cross-transaction coalescing. The Bloom
variants compare OFF, SINGLE, and DUAL against the AUTO reference.

The one-million-user fixture loaded, indexed, updated, and recovered
all rows. The latest three-run smoke comparison measured median
maintenance-inclusive throughput of 27,356 TPS for PostgreSQL and
15,940 TPS for HybridDB at that scale. The results and workload
regressions are documented in the [research report](docs/research-report.md)
and [development report](DEVELOPMENT.md).

## Limitations and research

Buffered scans use the native path after draining for parallel,
mark/restore, scrollable, bitmap, index-only and unsupported scan-key
shapes. LSM table access limitations still apply. Resumable compaction is deferred for this
research release. Interrupted compaction restarts from the source,
and background scheduling retains its 4,096-block cap. Physical locator reuse remains disabled. Large write transactions consume shared
row-lock memory. Serializable isolation, standby reads, external
TOAST, index-only and bitmap scans, and cross-partition row moves
remain unsupported for LSM tables.

HybridDB builds on the PostgreSQL Global Development Group's work
and uses the [PostgreSQL License](../COPYRIGHT). The upstream
[README](../README.md) and copyright notices are retained.
