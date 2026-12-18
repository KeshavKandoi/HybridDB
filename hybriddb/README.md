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
directory, append-run directory or append tail, then apply PostgreSQL
snapshot visibility. Native exact and lossy bitmap scans group logical
TIDs by run and process records through validated pinned-buffer views.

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
staging path. `lsm.writer_lanes` accepts `off`, `on`, and `auto`. AUTO
requires adaptive writes and uses sampled publication contention in
multi-row commands. The default remains OFF because the mixed-workload
comparison did not establish a universal benefit.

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

The earlier scoped research release completed all 24 comparison trials and
21 ablation trials. The [research report](docs/research-report.md#sustained-release-results)
and [timing audit](docs/sustained-results.md) distinguish interrupted
measurements from the screened results. At one million users, the single
retained matched round measured 27,513 maintenance-inclusive TPS for
PostgreSQL and 19,359 for HybridDB.

Each ablation changes one setting from the integrated configuration.
Disabling adaptive writes retains asynchronous staging, and the
batching control disables cross-transaction coalescing. The Bloom
variants compare OFF, SINGLE, and DUAL against the AUTO reference.

### Final integrated benchmark

Run from the repository root after the final correctness validation.
The default research configuration enables durable asynchronous staging,
buffered secondary indexes, adaptive writes and AUTO Bloom filtering,
with writer coordination OFF. Both engines use the same checksums,
fsync, synchronous commit, full-page writes, indexes, 4 CPUs, 4 GiB
container limit and seeds. The comparison includes twelve workloads.

```sh
hybriddb/scripts/build baseline
HYBRIDDB_BUILD_IMAGE=hybriddb-modified:final-integrated hybriddb/scripts/build modified
HYBRIDDB_MODIFIED_IMAGE=hybriddb-modified:final-integrated \
  HYBRIDDB_BENCH_SECONDS=60 HYBRIDDB_BENCH_ROUNDS=3 HYBRIDDB_BENCH_CLIENTS=4 \
  HYBRIDDB_WARMUP=10 caffeinate -is \
  hybriddb/scripts/benchmark-core 10000 100000 500000 1000000
```

The 24 comparison cases require 5 hours 36 minutes of measured and
warmup windows alone. Allow approximately 6–8 hours including loading,
maintenance and container startup. Run the writer-mode comparisons
sequentially afterward. Each covers singleton, 32-row and mixed
read/update/insert workloads at one million initial records, with
three trials for OFF, ON and AUTO.

```sh
for clients in 8 16; do
  HYBRIDDB_MODIFIED_IMAGE=hybriddb-modified:final-integrated \
    HYBRIDDB_BENCH_SUITE=writer HYBRIDDB_BENCH_CLIENTS="$clients" \
    HYBRIDDB_BENCH_SECONDS=60 HYBRIDDB_BENCH_ROUNDS=3 HYBRIDDB_WARMUP=10 \
    caffeinate -is hybriddb/scripts/benchmark-core 1000000 || break
done
```

Each writer suite has 31 minutes 30 seconds of warmup and measured
windows. Allow approximately 40–60 minutes per concurrency. On Linux,
keep the host awake and omit `caffeinate -is`. The driver prints the
unique `hybriddb/results/core-matrix.*` path and records each case's
`hybriddb/results/{baseline,modified}-ROWS-TIMESTAMP.*/benchmark.log`.
A completed matrix ends with `Benchmark matrix finished successfully`.
Invalid timing, failed transactions, missing latency samples, or a
failed server shutdown stop the driver and preserve the logs. Do not
run the matrices simultaneously.

### One-million-user demonstration

```sh
hybriddb/scripts/build modified
./hybriddb/scripts/demo-million
```

The demo loads a disposable cluster, shows primary and secondary index
plans and a missing-key search, inserts, updates and deletes a sample
row, and runs concurrent reads and indexed updates. It prints measured
TPS, p50/p95/p99 latency and transaction failures. It checks the same
indexed data signature after immediate shutdown and WAL recovery.
Concurrent updates change the signature across runs.

For the deterministic bulk-update recovery fixture, run:

```sh
docker run --rm --network none --platform linux/arm64 --cpus 4 --memory 4g \
  --shm-size 512m -v "$PWD:/repo:ro" hybriddb-modified:local \
  /repo/hybriddb/scripts/test-lsm-million
```

The deterministic fixture verified
`1000000|500000500000|4807624670889271551867` and checks the updated
status separately. See the [architecture review](docs/architecture-review.md)
for component tradeoffs and profiling priorities.

## Limitations and research

Buffered scans use the native path after draining for parallel,
mark/restore, scrollable, bitmap, index-only and unsupported scan-key
shapes. Native LSM bitmap execution is supported after pending-index
draining. Independent physical publication and resumable compaction are deferred for this
research release. Interrupted compaction restarts from the source,
and background scheduling retains its 4,096-block cap. Physical locator reuse remains disabled. Large write transactions consume shared
row-lock memory. Serializable isolation, standby reads, external
TOAST, index-only scans, and cross-partition row moves
remain unsupported for LSM tables.

HybridDB builds on the PostgreSQL Global Development Group's work
and uses the [PostgreSQL License](../COPYRIGHT). The upstream
[README](../README.md) and copyright notices are retained.
