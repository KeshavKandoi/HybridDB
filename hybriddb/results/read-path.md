# LSM read-path and synchronous run performance

Historical report source revision `c4e199f215`.

The optimized ARM64 images used the same local Docker host, four CPUs,
4 GiB container memory, 256 MiB shared buffers, four pgbench clients,
and the same generated CSV and B-tree definitions. All runs used fsync,
synchronous commit and full-page writes. Heap used the pinned
PostgreSQL 17.12 baseline. Indexed LSM was the prior optimized image.
Cache only adds scan-local reuse and retains the explicit staging
flush. Cache + commit flush adds the change that relies on PostgreSQL's
normal commit and buffer WAL flushes.

Each variant ran three times at each scale in a fresh database. Each
run measured COPY, then used VACUUM ANALYZE with index cleanup off.
The 100-row ordered range and sequential insert workloads had a
one-second warm-up. Measured windows were three seconds at 10,000
and 100,000 rows and five seconds at one million rows. The ranges
below describe these short local runs. The throughput images precede
a final defensive cache reset for failed run searches. The range and
insert workloads used existing-key lookups and do not exercise that
failure path. This comparison did not repeat the
Indexed LSM point-read, secondary-read, or random-insert throughput matrix.

## Range profile

The 10,000-row trace used a native primary-key index scan over IDs
4100 through 4199. Timings and buffer hits came from EXPLAIN ANALYZE.
Probe counts came from a separate execution with diagnostic logging.

| Variant | Direction | Manifest consultations | Data-block reads | Shared buffer hits | Execution (ms) |
| --- | --- | ---: | ---: | ---: | ---: |
| Indexed LSM | Forward | 500 | 100 | 1,102 | 1.489 |
| Cache only | Forward | 5 | 2 | 14 | 0.116 |
| Indexed LSM | Backward | 500 | 100 | 1,103 | 2.163 |
| Cache only | Backward | 5 | 2 | 15 | 0.068 |

Per-tuple MVCC and tuple materialization still run for all 100 rows.
Reusing a validated image avoids repeated data copies and checksum
validation. The trace counts those avoided reads and probes.
Individual CRC and deserialization times were not isolated.

A separate single-insert EXPLAIN profile compared equally populated
LSM relations with and without a primary B-tree. The unindexed
statement emitted one WAL record, two full-page images and 16,446
bytes. The indexed statement emitted two records, two full-page
images and 16,510 bytes. Each statement extended its relation by two
pages. The two extension samples took 0.038 ms and 0.020 ms,
respectively. These statement counters exclude the commit record and
describe two particular statements. The benchmark windows below
include native index writes and transaction commit.

## COPY and footprint

| Rows | Variant | COPY (s) | COPY WAL (MiB) | Table (MiB) | Indexes (MiB) | Container peak (MiB) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 10,000 | Heap | 0.072–0.136 | 3.51 | 1.25 | 0.98 | 1,146.18 |
| 10,000 | Indexed LSM | 0.062–0.083 | 4.56 | 2.04 | 0.98 | 68.93–417.88 |
| 10,000 | Cache only | 0.057–0.092 | 4.56 | 2.04 | 0.98 | 73.91–350.12 |
| 10,000 | Cache + commit flush | 0.054–0.069 | 4.56 | 2.04 | 0.98 | 80.38–920.73 |
| 100,000 | Heap | 0.606–0.920 | 35.87 | 12.60 | 10.88 | 1,146.18 |
| 100,000 | Indexed LSM | 0.546–0.627 | 46.34 | 20.55 | 10.88 | 134.30–486.84 |
| 100,000 | Cache only | 0.535–0.593 | 46.34 | 20.55 | 10.88 | 139.22–516.11 |
| 100,000 | Cache + commit flush | 0.496–0.561 | 46.34 | 20.55 | 10.88 | 136.67–1,004.02 |
| 1,000,000 | Heap | 5.058–6.034 | 358.57 | 122.12 | 109.62 | 1,146.18 |
| 1,000,000 | Indexed LSM | 6.264–7.310 | 466.26 | 208.62 | 109.62 | 810.39–1,131.07 |
| 1,000,000 | Cache only | 6.113–7.046 | 466.26 | 208.62 | 109.62 | 761.42–1,084.13 |
| 1,000,000 | Cache + commit flush | 5.649–5.981 | 466.26 | 208.62 | 109.62 | 811.20–1,726.57 |

Container memory is the cumulative cgroup high-water mark and includes
PostgreSQL, pgbench and charged filesystem cache. This counter can
include prior workloads when the same service container is reused.

## Throughput and latency

| Rows | Workload | Variant | TPS | P50 (ms) | P95 (ms) | P99 (ms) | Container CPU (s) |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: |
| 10,000 | Range | Heap | 32,906–45,172 | 0.082–0.086 | 0.127–0.220 | 0.214–0.497 | 9.689–10.172 |
| 10,000 | Range | Indexed LSM | 1,877–2,298 | 1.781–1.900 | 2.023–3.326 | 2.307–7.380 | 11.763–11.908 |
| 10,000 | Range | Cache only | 30,094–32,350 | 0.121 | 0.156–0.207 | 0.188–0.359 | 10.440–10.708 |
| 10,000 | Range | Cache + commit flush | 14,190–33,722 | 0.118–0.138 | 0.153–0.628 | 0.182–2.822 | 8.670–10.703 |
| 10,000 | Insert | Heap | 8,721–11,180 | 0.311–0.380 | 0.601–0.838 | 0.904–1.497 | 3.215–3.458 |
| 10,000 | Insert | Indexed LSM | 1,882–2,226 | 1.691–1.937 | 2.956–3.416 | 3.905–5.574 | 1.829–1.962 |
| 10,000 | Insert | Cache only | 1,813–1,947 | 1.796–1.948 | 3.361–4.133 | 6.117–6.680 | 1.775–1.943 |
| 10,000 | Insert | Cache + commit flush | 4,122–6,658 | 0.492–0.706 | 1.004–2.259 | 1.394–4.714 | 3.601–4.168 |
| 100,000 | Range | Heap | 29,858–37,673 | 0.101–0.109 | 0.149–0.237 | 0.237–0.442 | 9.908–10.376 |
| 100,000 | Range | Indexed LSM | 1,318–1,594 | 2.552–2.662 | 2.851–4.614 | 3.362–8.883 | 11.790–11.933 |
| 100,000 | Range | Cache only | 25,182–25,576 | 0.151–0.154 | 0.199–0.220 | 0.231–0.340 | 10.897–10.913 |
| 100,000 | Range | Cache + commit flush | 26,466–27,238 | 0.147–0.150 | 0.196–0.203 | 0.234–0.252 | 10.958–11.041 |
| 100,000 | Insert | Heap | 10,106–12,234 | 0.297–0.336 | 0.467–0.694 | 0.708–1.224 | 3.300–3.415 |
| 100,000 | Insert | Indexed LSM | 2,587–2,761 | 1.411–1.453 | 2.170–2.424 | 2.715–3.218 | 1.632–1.726 |
| 100,000 | Insert | Cache only | 2,819–3,055 | 1.194–1.347 | 1.914–2.134 | 2.379–3.239 | 1.605–1.637 |
| 100,000 | Insert | Cache + commit flush | 6,664–8,026 | 0.460–0.492 | 0.833–0.932 | 1.330–1.440 | 4.044–4.364 |
| 1,000,000 | Range | Heap | 36,787–38,870 | 0.103–0.105 | 0.133–0.142 | 0.156–0.194 | 17.237–17.436 |
| 1,000,000 | Range | Indexed LSM | 1,150–1,202 | 3.348–3.384 | 3.723–4.452 | 4.226–6.642 | 19.900–19.953 |
| 1,000,000 | Range | Cache only | 22,254–23,575 | 0.167–0.175 | 0.232–0.245 | 0.294–0.321 | 18.499–18.659 |
| 1,000,000 | Range | Cache + commit flush | 23,267–24,208 | 0.164–0.168 | 0.225–0.243 | 0.275–0.339 | 18.500–18.686 |
| 1,000,000 | Insert | Heap | 11,966–12,444 | 0.293–0.301 | 0.419–0.438 | 0.638–0.782 | 5.656–5.771 |
| 1,000,000 | Insert | Indexed LSM | 937–1,768 | 0.992–3.849 | 6.930–13.169 | 8.917–26.553 | 1.007–4.223 |
| 1,000,000 | Insert | Cache only | 814–2,575 | 1.262–4.977 | 2.274–11.445 | 4.964–22.619 | 0.843–2.814 |
| 1,000,000 | Insert | Cache + commit flush | 3,803–5,422 | 0.529–0.700 | 1.472–3.684 | 2.669–5.525 | 3.577–5.639 |

## Sequential insert WAL

| Rows | Variant | WAL bytes/insert | WAL records/insert | Syncs/1,000 inserts | WAL sync time (ms per window) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10,000 | Heap | 471 | 5.06 | 502.0–504.4 | 2,566.3–2,571.0 |
| 10,000 | Indexed LSM | 16,809–16,810 | 5.05–5.06 | 1,990.8–1,993.3 | 2,283.8–2,379.3 |
| 10,000 | Cache only | 16,809–16,810 | 5.06 | 1,990.4–1,992.5 | 2,218.2–2,432.5 |
| 10,000 | Cache + commit flush | 16,810 | 5.06 | 561.1–629.2 | 2,095.2–2,596.8 |
| 100,000 | Heap | 471 | 5.06 | 501.5–503.9 | 2,533.2–2,639.4 |
| 100,000 | Indexed LSM | 16,809–16,810 | 5.06 | 1,991.5–1,995.2 | 2,601.0–2,620.2 |
| 100,000 | Cache only | 16,810 | 5.06 | 1,991.2–1,993.9 | 2,609.4–2,620.4 |
| 100,000 | Cache + commit flush | 16,812–16,816 | 5.06 | 587.4–597.0 | 2,389.8–2,642.1 |
| 1,000,000 | Heap | 471 | 5.06 | 500.9–501.2 | 4,450.3–4,468.7 |
| 1,000,000 | Indexed LSM | 16,809–16,812 | 5.05–5.06 | 1,990.6–1,992.0 | 1,891.1–4,787.5 |
| 1,000,000 | Cache only | 16,809–16,811 | 5.06 | 1,987.7–1,991.1 | 4,164.7–4,821.5 |
| 1,000,000 | Cache + commit flush | 16,811–16,813 | 5.06 | 549.4–697.2 | 3,050.7–4,612.1 |

WAL bytes use the cluster LSN delta. Records, syncs and sync time are
cluster-wide `pg_stat_wal` deltas with timing enabled on benchmark
sessions. Background activity and reporting lag can affect the window.
Syncs count actual WAL synchronization operations, including normal
transaction commits. They do not count calls that find WAL already
flushed. The optimization removes one explicit flush call per
published staging batch. The buffer manager and commit path still
perform flushes when required.

Full-page run publication, file extension, logical key allocation,
staging-lock hold time and B-tree updates remain on the insert path.
Lock contention and logical-ID allocation time were not isolated in
the throughput measurements. No active or frozen MemTable spans
transactions. There was no background flush or compaction load or
debt to measure. The original [heap baseline](baseline.md) and
[Indexed LSM report](native-indexing.md) are preserved.
