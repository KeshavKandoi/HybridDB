# HybridDB

HybridDB is a PostgreSQL 17 research engine for measuring the tradeoffs
between log-structured row storage and native B-tree indexes. It keeps
PostgreSQL's SQL and transaction model while studying durable staging,
stable logical row identifiers, and workload-aware index maintenance.

```mermaid
flowchart LR
    SQL[PostgreSQL SQL and MVCC] --> Writer[Optional writer coordinator]
    Writer --> Staging[WAL-backed staging]
    Staging --> Runs[Sorted LSM runs]
    SQL --> Bloom[Optional equality Bloom filter]
    Bloom --> Tree[Native B-tree and eligible pending entries]
    Tree --> Resolve[Logical TID resolution and bitmap grouping]
    Resolve --> Directory[Generation and append-run directory]
    Directory --> Runs
    Resolve --> Staging
    Resolve --> Runs
    Runs --> Compact[Capped transactional compaction]
```

## Quick start

From the repository root on ARM64 with Docker and Python 3:

```sh
hybriddb/scripts/build modified
./hybriddb/scripts/demo-million
```

The demo starts a disposable local cluster and loads one million
synthetic users. It shows primary and secondary index plans, performs
inserts, updates and deletes, and runs concurrent reads and writes with
four clients by default. It prints measured TPS and latency, then checks
an indexed data signature after immediate shutdown and WAL recovery.
One million describes stored rows. Client concurrency is controlled
separately by `HYBRIDDB_DEMO_CLIENTS`.

For an interactive SQL session and details of the storage and index
settings, see the [HybridDB guide](hybriddb/README.md).

## Architecture and evidence

- The LSM table access method stores row versions in WAL-managed staging
  and sorted runs. Logical TIDs allow B-tree entries to refer to rows
  across transactional file replacement.
- Native B-tree scans traverse ordered leaf entries. Eligible
  nonunique integer secondary indexes can buffer entries durably.
  Primary and unique indexes use synchronous native insertion.
- Shared Bloom filters support OFF, SINGLE, DUAL and AUTO for eligible
  equality queries. Coverage checks preserve exact lookup when the filter
  cannot safely rule out a key.
- Adaptive write policies consider queue pressure and measured worker
  costs. The native insertion fallback avoids a contended pending-index
  page lock.

- Indexed bitmap scans resolve exact and lossy logical TID ranges. The
  run-oriented path reuses validated fences and pinned shared buffers.
- The optional writer coordinator groups concurrent publications. AUTO
  selects coordination for multi-row commands using sampled contention
  and publication costs. The default writer mode remains OFF.

The [four-scale comparison and seven-configuration ablation tables](hybriddb/docs/sustained-results.md)
report the earlier validated release measurements.

In the earlier retained matched million-row trial, PostgreSQL reached **27,513**
maintenance-inclusive TPS and HybridDB reached **19,359**. HybridDB
showed gains on primary-key misses, while common-name scans, bulk
inserts and indexed updates remained slower. The [timing audit and
detailed benchmarks](hybriddb/docs/sustained-results.md) identify
sleep-affected trials and explain the reduced sample sizes.

```sh
hybriddb/scripts/build baseline
hybriddb/scripts/build modified
HYBRIDDB_MODIFIED_IMAGE=hybriddb-modified:local caffeinate -is \
  hybriddb/scripts/benchmark-core 10000 100000 500000 1000000
```

The command uses macOS sleep inhibition. On Linux, use the local
equivalent or keep the host awake. See the [research report](hybriddb/docs/research-report.md)
for workload definitions and historical results. The [final benchmark commands](hybriddb/README.md#final-integrated-benchmark)
include the optional writer-mode comparison and expected runtime.

## Correctness and limitations

The final integrated assertion build passed 24 HybridDB fixtures, 229
PostgreSQL SQL regression tests, 131 isolation tests and 632 recovery
TAP assertions. The million-user fixture verified updates to all rows
and crash recovery with an unchanged indexed signature. The optimized
release demo processed 143,401 read and update transactions at
**14,343 TPS** with four clients over ten seconds and zero failures.
P95 and P99 latency were 0.542 ms and 0.780 ms. See
[DEVELOPMENT.md](hybriddb/DEVELOPMENT.md#final-integrated-release-validation)
for validation scope. The sustained comparison of the final kernel is
prepared for a separate run.

HybridDB is a research release. Native LSM bitmap scans are implemented.
Index-only scans, Serializable isolation, and standby reads remain unsupported.
Resumable compaction and independent physical publication are deferred, the background compactor retains its 4,096-block
cap, and physical locator reuse remains disabled. The
[architecture review](hybriddb/docs/architecture-review.md) distinguishes
measured bottlenecks from hypotheses.

Recent profiling found increasing MemTable lock waits as client
concurrency rose. The inline-tail experiment traded throughput between
four and eight clients and was discarded. Page traces also found that
the existing scan already reuses decoded blocks effectively for the
sampled age and high-match name queries. The
[development record](hybriddb/DEVELOPMENT.md#memtable-timing-and-locality-investigation)
contains the measurements.

## Contributing

Include a focused reproduction, before-and-after measurements with
matching settings, and tests for affected correctness paths. Storage or
WAL changes should cover restart and transaction behavior. Keep negative
measurements in the research record and label interrupted trials.

## PostgreSQL attribution

HybridDB builds on PostgreSQL 17 and is distributed under the
[PostgreSQL License](COPYRIGHT). The original PostgreSQL copyright
notices and documentation remain part of this distribution.

This directory contains the source code distribution of the PostgreSQL
database management system.

PostgreSQL is an advanced object-relational database management system
that supports an extended subset of the SQL standard, including
transactions, foreign keys, subqueries, triggers, user-defined types
and functions.  This distribution also contains C language bindings.

Copyright and license information can be found in the file COPYRIGHT.

General documentation about this version of PostgreSQL can be found at
<https://www.postgresql.org/docs/17/>.  In particular, information
about building PostgreSQL from the source code can be found at
<https://www.postgresql.org/docs/17/installation.html>.

The latest version of this software, and related software, may be
obtained at <https://www.postgresql.org/download/>.  For more information
look at our web site located at <https://www.postgresql.org/>.
