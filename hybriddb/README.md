# HybridDB

HybridDB is an experimental PostgreSQL 17 storage engine for studying
log-structured row storage with PostgreSQL transactions and native
B-tree indexes. Its built-in `lsm` table access method stores row
versions in its own relation files and exposes ordinary SQL.

## Storage architecture

Rows pass through a bounded staging arena into WAL-managed sorted
runs or a compact persistent tail. Each tuple version has a stable
logical TID. Native B-tree scans resolve the TID against the run
directory or the append-ordered tail, then apply PostgreSQL snapshot
visibility. Compaction packs surviving versions into a replacement
relation file and publishes it through a transactional catalog
update under an exclusive table lock.

The engine supports INSERT, COPY, SELECT, UPDATE, DELETE, MERGE and
ON CONFLICT, native
primary and secondary B-trees, PostgreSQL row-lock strengths,
Read Committed and Repeatable Read, VACUUM, ANALYZE, and manual
compaction. See the [storage design](docs/storage.md) and
[mutation WAL notes](docs/mutation-wal.md). Manual compaction records a
[durable rewrite reservation](docs/storage-ownership.md) before creating
replacement storage. WAL can reconstruct the reservation during
physical restore. The [transaction-local Bloom path](docs/bloom-filters.md) supports
opt-in integer and deterministic text equality scans. The [shared tail cache](docs/shared-tail-cache.md)
can accelerate index fetches from the most recently published staging batch.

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

Generate the deterministic datasets and compare workloads in fresh,
resource-limited clusters. Logs include measured throughput, latency,
WAL, CPU, and memory.

```sh
hybriddb/scripts/generate_users.py hybriddb/data
HYBRIDDB_BENCH_SCRATCH=1 hybriddb/scripts/benchmark baseline 1000000 5 4 name name-miss
HYBRIDDB_BENCH_SCRATCH=1 HYBRIDDB_COMPACT_INSERTS=1 HYBRIDDB_COMPACT_BEFORE_WORKLOAD=1 \
  hybriddb/scripts/benchmark modified 1000000 5 4 name name-miss
```

In historical one-million-row matched 60-second trials of 50% reads
and 50% updates, median throughput was 17,062 TPS for heap and 12,020
TPS for compact-mutation LSM. The median WAL rates were 95 and 823
bytes per transaction. See [mutation performance](results/mutation-performance.md),
[compaction results](results/generation-compaction.md), and
[the upstream baseline](results/baseline.md) for methodology and maintenance
costs. The [duplicate-key read comparison](results/indexed-duplicate-reads.md)
measures indexed name hits and misses separately. See
[development commands](DEVELOPMENT.md) for testing and historical builds.

## Limitations and research

The durable tail remains authoritative. Writes publish synchronously
and maintain native B-trees before commit. Shared active and frozen
MemTables, background flush workers, online compaction, and automatic
crash-orphan cleanup remain research work. Compaction requires temporary
disk space and an exclusive lock. Large write transactions consume
shared row-lock memory. Serializable isolation, standby reads, external
TOAST, index-only and bitmap scans, and cross-partition row moves are unsupported.

Future work includes durable rewrite ownership, concurrent buffering,
batched secondary-index maintenance, adaptive Bloom filters, and
distributed coordination.

HybridDB builds on the PostgreSQL Global Development Group's work
and uses the [PostgreSQL License](../COPYRIGHT). The upstream
[README](../README.md) and copyright notices are retained.
