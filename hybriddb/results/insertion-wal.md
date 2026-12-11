# Compact insertion WAL

Historical report source revision `e66655fd9d`.

The heap comparison uses the original pinned PostgreSQL 17.12 image.
The Synchronous runs and compact-tail variants use optimized ARM64 binaries.
All three use the same CSV, primary key and two secondary indexes,
four-CPU container limits, 4 GiB of memory, and 256 MiB shared
buffers. PostgreSQL durability settings were identical, including
fsync, synchronous commit and full-page writes. Each run loaded a
fresh database and vacuumed and analyzed it with index cleanup off. All 57 measured workload
windows completed with zero failed transactions.

The sustained tests ran for 60 seconds after a three-second warm-up.
The short workloads ran for three seconds after a one-second warm-up.
Each case is a single matched run. Times and rates can vary on the
local Docker host. COPY and relation sizes describe the initial load.
Compact mode changes individual inserts while COPY keeps the existing
multi-record run publication path.

## Sustained sequential inserts, one million initial rows, four clients

| Variant | TPS | P50/P95/P99 (ms) | WAL bytes/insert | WAL records/insert | WAL syncs/1,000 inserts | CPU seconds | Container peak MiB |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| Heap | 11,174 | 0.312/0.489/0.944 | 471 | 5.06 | 503.4 | 68.01 | 1,591 |
| Synchronous runs | 3,192 | 0.634/3.526/7.841 | 16,812 | 5.06 | 582.4 | 52.53 | 3,655 |
| Compact tail | 10,127 | 0.320/0.583/1.772 | 835 | 5.06 | 527.2 | 76.46 | 1,253 |

WAL bytes use the measured cluster LSN delta. WAL records and syncs use
`pg_stat_wal` counters, so cluster activity can affect the totals.
Syncs count actual WAL synchronization operations, rather than calls
that find WAL already flushed. Memory is the container's high-water
mark, including file cache and pgbench. The sustained rate measures
committed foreground writes. There was no separate LSM worker, flush
queue, or outstanding MemTable debt. A final checkpoint was not timed.

## COPY and initial disk footprint

| Initial rows | Variant | COPY seconds | COPY WAL MiB | Table MiB | Indexes MiB |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10,000 | Heap | 0.057 | 3.51 | 1.25 | 0.98 |
| 10,000 | Synchronous runs | 0.062 | 4.56 | 2.04 | 0.98 |
| 10,000 | Compact tail | 0.058 | 4.56 | 2.04 | 0.98 |
| 100,000 | Heap | 0.489 | 35.87 | 12.60 | 10.88 |
| 100,000 | Synchronous runs | 0.587 | 46.34 | 20.55 | 10.88 |
| 100,000 | Compact tail | 0.583 | 46.34 | 20.55 | 10.88 |
| 1,000,000 | Heap | 5.167 | 358.57 | 122.12 | 109.62 |
| 1,000,000 | Synchronous runs | 6.665 | 466.26 | 208.62 | 109.62 |
| 1,000,000 | Compact tail | 6.333 | 466.26 | 208.62 | 109.62 |

## Four-client read and random-insert workloads

Each cell shows TPS and P50/P95/P99 milliseconds. The secondary lookup
includes the inner primary-key query from the existing benchmark script.

### 10,000 initial rows

| Workload | Heap | Synchronous runs | Compact tail |
| --- | --- | --- | --- |
| Primary-key hit | 56,514 (0.065/0.109/0.150) | 49,941 (0.080/0.109/0.130) | 53,705 (0.078/0.106/0.126) |
| Primary-key miss | 60,628 (0.063/0.096/0.116) | 58,891 (0.064/0.104/0.138) | 62,074 (0.062/0.095/0.119) |
| Email lookup | 57,594 (0.068/0.100/0.121) | 42,684 (0.097/0.136/0.195) | 45,579 (0.094/0.122/0.148) |
| Ordered 100-row range | 46,233 (0.084/0.118/0.151) | 29,867 (0.127/0.195/0.288) | 34,346 (0.116/0.152/0.220) |
| Permuted-key insert | 11,806 (0.306/0.483/0.804) | 4,722 (0.578/2.267/3.425) | 11,594 (0.309/0.516/0.643) |

Permuted-key insert WAL bytes per transaction were 502 for Heap, 16,840 for Synchronous runs, 879 for Compact tail.

### 100,000 initial rows

| Workload | Heap | Synchronous runs | Compact tail |
| --- | --- | --- | --- |
| Primary-key hit | 58,945 (0.064/0.097/0.122) | 40,431 (0.092/0.155/0.237) | 41,923 (0.092/0.133/0.185) |
| Primary-key miss | 59,461 (0.063/0.102/0.134) | 59,256 (0.064/0.097/0.119) | 59,764 (0.064/0.097/0.119) |
| Email lookup | 53,379 (0.070/0.116/0.189) | 30,247 (0.123/0.174/0.271) | 35,617 (0.116/0.146/0.167) |
| Ordered 100-row range | 39,503 (0.100/0.128/0.151) | 25,951 (0.151/0.216/0.283) | 25,324 (0.153/0.204/0.268) |
| Permuted-key insert | 13,308 (0.284/0.407/0.478) | 5,723 (0.631/1.223/1.837) | 11,553 (0.307/0.519/0.702) |

Permuted-key insert WAL bytes per transaction were 498 for Heap, 16,839 for Synchronous runs, 880 for Compact tail.

### 1,000,000 initial rows

| Workload | Heap | Synchronous runs | Compact tail |
| --- | --- | --- | --- |
| Primary-key hit | 56,654 (0.066/0.102/0.132) | 33,467 (0.106/0.213/0.429) | 34,527 (0.108/0.181/0.299) |
| Primary-key miss | 60,380 (0.063/0.096/0.119) | 57,160 (0.065/0.112/0.166) | 48,723 (0.066/0.134/0.307) |
| Email lookup | 56,323 (0.070/0.102/0.129) | 27,585 (0.143/0.200/0.291) | 21,847 (0.161/0.326/0.501) |
| Ordered 100-row range | 38,874 (0.103/0.132/0.155) | 19,867 (0.184/0.307/0.503) | 20,619 (0.180/0.293/0.441) |
| Permuted-key insert | 8,456 (0.340/0.665/2.752) | 5,555 (0.456/0.769/1.828) | 9,475 (0.358/0.652/1.231) |

Permuted-key insert WAL bytes per transaction were 503 for Heap, 16,839 for Synchronous runs, 878 for Compact tail.

## Concurrency sweep at 100,000 initial rows

These runs supplement the four-client, million-row sustained benchmark.
The concurrency sweep uses short sequential-insert windows.

| Clients | Variant | TPS | P50/P95/P99 (ms) | WAL bytes/insert |
| ---: | --- | ---: | --- | ---: |
| 1 | Heap | 7,037 | 0.131/0.235/0.327 | 466 |
| 1 | Synchronous runs | 2,723 | 0.324/0.649/1.004 | 16,810 |
| 1 | Compact tail | 4,844 | 0.164/0.349/0.688 | 835 |
| 8 | Heap | 10,630 | 0.539/1.527/4.066 | 472 |
| 8 | Synchronous runs | 6,238 | 1.040/2.432/4.573 | 16,810 |
| 8 | Compact tail | 16,541 | 0.465/0.685/0.861 | 834 |
| 16 | Heap | 27,120 | 0.524/0.877/1.285 | 473 |
| 16 | Synchronous runs | 8,210 | 1.612/3.117/4.344 | 16,813 |
| 16 | Compact tail | 17,607 | 0.802/1.557/2.392 | 834 |

## Durability and limits

In the assertion-enabled tail fixture, the first post-checkpoint
insert emitted four full-page images and 16,744 WAL bytes. The next
small row emitted three records totaling 275 bytes with no full-page
images. A committed indexed row survived immediate restart after its
original WAL segment had been recycled or removed. The fixture also
checked rollback, interrupted append, checkpoint interruption,
truncation, and randomized savepoint rollbacks against heap.

In the fixture, 1,000 individually inserted ID/text rows occupied
16,384,000 bytes in the Synchronous runs main fork and 180,224 bytes in the
compact main fork. This comparison excludes indexes and uses the same
narrow tuples in both modes. WAL redo intervals in the small fixture
were 0–1 ms at server-log resolution. These intervals exclude server
startup. Recovery duration after the million-row workload was not timed.

Ordinary inserts still serialize through a relation's staging shard
and synchronously maintain B-tree entries. Lock wait time and recovery
duration at benchmark scale were not independently measured. A
long-lived skip list, background flush, and durable generation
publication are separate remaining work. The [Synchronous runs results](read-path.md)
and pinned [heap baseline](baseline.md) are unchanged.
