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

From the repository root, use the unified runner and the existing
`hybriddb-baseline:7b538b9f2c` and
`hybriddb-modified:final-integrated` ARM64 Docker images.

```sh
./hybriddb/scripts/benchmark quick
./hybriddb/scripts/benchmark standard
./hybriddb/scripts/benchmark full
./hybriddb/scripts/benchmark report
```

| Profile | Starting rows | Measured window | Rounds | Warmup |
| --- | --- | --- | --- | --- |
| Quick | 100,000 | 5 s | 1 | 2 s |
| Standard | 1,000,000 | 15 s | 3 | 5 s |
| Full | 10K, 100K, 500K, 1M | 60 s | 3 | 10 s |

Four clients are used by default. Standard schedules 24 minutes of
warmup and measured windows, plus fixture setup and maintenance. Full
schedules 5 hours 36 minutes before setup and maintenance. `--plan`
prints the schedule without starting Docker. Existing images are reused.
If an image is missing, build the baseline with `hybriddb/scripts/build baseline`
or the modified image with
`HYBRIDDB_BUILD_IMAGE=hybriddb-modified:final-integrated hybriddb/scripts/build modified`.

Use `--rows`, `--seconds`, `--clients`, `--rounds` and `--warmup` to
override the profile. `--run-dir` selects a new experiment directory
when changing the configuration. Rerun the same command to resume.
The driver fingerprints images, datasets and harness files, skips
completed validated trials, and preserves failed attempts alongside
successful ones. Timing failures retry from a fresh template clone
once by default. Set `--retries 0` to disable retries. On macOS the
runner inhibits idle sleep. Keep the Mac plugged in and the lid open.

```sh
./hybriddb/scripts/benchmark standard --experiment bloom
./hybriddb/scripts/benchmark standard --experiment writers --clients 8
```

Other experiments select `staging`, `buffered` or `adaptive`. The primary
comparison uses durable staging, buffered indexes, adaptive writes
and AUTO Bloom for HybridDB, with writer coordination OFF. Both engines
use matching datasets, indexes, seeds, resource limits and durability
settings. The `name` field is the synthetic, nonunique username/search
label. Initial row contents and representative lookup results are compared
by signature before accepting a trial.

Reports are written to `hybriddb/results/latest/` as Markdown,
standalone HTML, JSON and CSV. Raw trial and server logs remain in the
run directory. Storage is measured on the starting fixture. Measured
workloads within each trial run in fixed order, with writes accumulating
until final maintenance. CPU and memory describe the whole container.
The [historical research evidence](docs/sustained-results.md) remains
separate from results produced by the redesigned runner.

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

See the [archived V1 benchmark](docs/benchmarks/v1/report.md) and the [next-release notes](../RELEASE_NOTES.md) for the staged-write publication experiment.
