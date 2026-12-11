# Native B-tree indexing

Historical report source revision `d4806d2d7b`.

The pinned PostgreSQL 17.12 heap image and optimized HybridDB image used
the same ARM64 Docker host, four CPUs, 4 GiB of container memory, 256 MiB
of shared buffers, and four pgbench clients. Both used fsync, synchronous
commit and full-page writes. The schema and three B-tree definitions
were identical. Each run loaded the same generated CSV with indexes
already present. After COPY, both engines ran VACUUM ANALYZE with index
cleanup disabled. These VACUUM times are excluded from COPY times.

There were two repetitions per engine and scale. Each workload used a
one-second warm-up followed by five seconds of measured prepared
transactions. The tables show the range across repetitions. The
secondary test includes the primary-key subquery that supplies the
email. Permuted-key inserts use a disjoint key range so that no delete
is needed between insert workloads. The measurements are short local
runs and do not characterize sustained compaction or cache-cold behavior.

## COPY and relation size

| Users | Engine | COPY (s) | COPY WAL (MiB) | Table (MiB) | Indexes (MiB) | Container memory high-water (MiB) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 10,000 | Heap | 0.066–0.088 | 3.51–3.51 | 1.25–1.25 | 0.98–0.98 | 636.56–636.56 |
| 10,000 | LSM | 0.063–0.084 | 4.56–4.56 | 2.04–2.04 | 0.98–0.98 | 132.47–1,294.43 |
| 100,000 | Heap | 0.578–0.579 | 35.87–35.87 | 12.60–12.60 | 10.88–10.88 | 636.56–719.56 |
| 100,000 | LSM | 0.620–0.667 | 46.34–46.34 | 20.55–20.55 | 10.88–10.88 | 1,294.43–1,421.85 |
| 1,000,000 | Heap | 5.898–6.186 | 358.57–358.57 | 122.12–122.12 | 109.62–109.62 | 1,103.99–1,146.18 |
| 1,000,000 | LSM | 6.778–7.456 | 466.26–466.26 | 208.62–208.62 | 109.62–109.62 | 1,421.85–1,762.67 |

The memory counter is a cumulative high-water mark for each service
container. It includes pgbench and charged file cache. The baseline
container was already running before this comparison, so its peak can
include earlier activity. These figures represent container peaks across multiple workloads. Table and index
sizes were sampled after the initial load and vacuum.

## 10,000 users

| Workload | Engine | TPS | P50 (ms) | P95 (ms) | P99 (ms) | WAL (MiB per measured window) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Primary-key hit | Heap | 51,820–57,245 | 0.065–0.069 | 0.099–0.128 | 0.123–0.178 | 0.00–0.00 |
| Primary-key hit | LSM | 42,394–43,730 | 0.083–0.085 | 0.141–0.142 | 0.212–0.284 | 0.00–0.00 |
| Primary-key miss | Heap | 54,977–59,353 | 0.063–0.067 | 0.098–0.114 | 0.122–0.149 | 0.00–0.00 |
| Primary-key miss | LSM | 52,101–52,456 | 0.067–0.067 | 0.115–0.123 | 0.165–0.188 | 0.00–0.25 |
| Ordered 100-row range | Heap | 42,905–43,386 | 0.084–0.086 | 0.129–0.140 | 0.176–0.234 | 0.00–0.00 |
| Ordered 100-row range | LSM | 2,030–2,168 | 1.832–1.882 | 2.365–2.654 | 3.233–3.868 | 0.00–0.00 |
| Email lookup with ID subquery | Heap | 53,500–54,485 | 0.069–0.071 | 0.103–0.110 | 0.131–0.137 | 0.00–0.00 |
| Email lookup with ID subquery | LSM | 26,562–34,581 | 0.106–0.107 | 0.167–0.227 | 0.253–0.663 | 0.00–0.00 |
| Sequential-key insert | Heap | 12,041–12,398 | 0.300–0.312 | 0.449–0.451 | 0.560–0.635 | 27.09–27.83 |
| Sequential-key insert | LSM | 1,872–2,746 | 1.442–1.516 | 2.059–3.459 | 2.426–13.282 | 150.08–220.22 |
| Permuted-key insert | Heap | 11,614–11,836 | 0.310–0.319 | 0.479–0.483 | 0.667–0.686 | 27.32–27.83 |
| Permuted-key insert | LSM | 2,058–2,354 | 1.303–1.630 | 2.354–2.904 | 3.593–4.629 | 165.37–188.93 |

For LSM primary-key ID 42, the lookup reported 6 probe pages, 6 manifests, one data block, and one matching record.

## 100,000 users

| Workload | Engine | TPS | P50 (ms) | P95 (ms) | P99 (ms) | WAL (MiB per measured window) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Primary-key hit | Heap | 54,334–57,329 | 0.067–0.068 | 0.106–0.118 | 0.132–0.168 | 0.00–0.00 |
| Primary-key hit | LSM | 41,619–47,653 | 0.088–0.093 | 0.120–0.134 | 0.143–0.177 | 0.00–0.00 |
| Primary-key miss | Heap | 54,028–57,975 | 0.065–0.067 | 0.102–0.119 | 0.126–0.175 | 0.00–0.00 |
| Primary-key miss | LSM | 56,501–57,411 | 0.066–0.066 | 0.105–0.108 | 0.131–0.142 | 0.00–0.00 |
| Ordered 100-row range | Heap | 34,980–38,193 | 0.103–0.107 | 0.138–0.162 | 0.162–0.232 | 0.00–0.00 |
| Ordered 100-row range | LSM | 1,531–1,553 | 2.559–2.610 | 2.951–2.974 | 3.412–3.960 | 0.00–0.00 |
| Email lookup with ID subquery | Heap | 49,867–52,662 | 0.072–0.073 | 0.110–0.124 | 0.143–0.196 | 0.00–0.00 |
| Email lookup with ID subquery | LSM | 34,122–34,848 | 0.118–0.119 | 0.163–0.168 | 0.207–0.209 | 0.00–0.00 |
| Sequential-key insert | Heap | 11,872–12,136 | 0.312–0.313 | 0.441–0.455 | 0.541–0.632 | 26.66–27.25 |
| Sequential-key insert | LSM | 2,569–2,588 | 1.467–1.483 | 2.249–2.312 | 3.012–3.403 | 205.93–207.51 |
| Permuted-key insert | Heap | 10,820–11,363 | 0.320–0.329 | 0.492–0.556 | 0.724–0.863 | 25.41–26.73 |
| Permuted-key insert | LSM | 2,241–2,331 | 1.582–1.647 | 2.604–2.727 | 3.270–4.135 | 180.91–187.34 |

For LSM primary-key ID 42, the lookup reported 10 probe pages, 10 manifests, one data block, and one matching record.

## 1,000,000 users

| Workload | Engine | TPS | P50 (ms) | P95 (ms) | P99 (ms) | WAL (MiB per measured window) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Primary-key hit | Heap | 51,541–54,116 | 0.069–0.070 | 0.114–0.117 | 0.159–0.167 | 0.00–0.00 |
| Primary-key hit | LSM | 33,471–37,106 | 0.104–0.108 | 0.167–0.177 | 0.274–0.305 | 0.00–0.00 |
| Primary-key miss | Heap | 55,498–56,847 | 0.065–0.066 | 0.110–0.112 | 0.148–0.154 | 0.00–0.00 |
| Primary-key miss | LSM | 56,035–57,517 | 0.066–0.067 | 0.103–0.108 | 0.128–0.139 | 0.00–0.00 |
| Ordered 100-row range | Heap | 33,639–36,958 | 0.106–0.109 | 0.143–0.177 | 0.175–0.273 | 0.00–0.00 |
| Ordered 100-row range | LSM | 1,125–1,159 | 3.425–3.471 | 4.190–4.582 | 5.168–5.720 | 0.00–0.00 |
| Email lookup with ID subquery | Heap | 51,433–53,553 | 0.072–0.074 | 0.108–0.114 | 0.133–0.148 | 0.00–0.00 |
| Email lookup with ID subquery | LSM | 25,059–26,148 | 0.148–0.151 | 0.220–0.255 | 0.323–0.384 | 0.00–0.00 |
| Sequential-key insert | Heap | 10,985–11,132 | 0.320–0.322 | 0.487–0.500 | 0.837–0.978 | 24.68–25.01 |
| Sequential-key insert | LSM | 642–1,288 | 1.072–6.143 | 4.317–15.957 | 8.089–23.473 | 51.46–122.44 |
| Permuted-key insert | Heap | 11,233–11,643 | 0.313–0.323 | 0.480–0.492 | 0.774–0.807 | 26.42–27.44 |
| Permuted-key insert | LSM | 390–540 | 3.864–9.740 | 14.909–21.311 | 23.408–27.713 | 31.33–43.36 |

For LSM primary-key ID 42, the lookup reported 13 probe pages, 13 manifests, one data block, and one matching record.

## Verified B-tree plans

```text
Index Scan using users_pkey on users  (cost=0.29..8.30 rows=1 width=32) (actual time=0.140..0.141 rows=1 loops=1)
Index Cond: (id = 4200)
Index Scan using users_email_idx on users  (cost=0.29..8.30 rows=1 width=32) (actual time=0.108..0.109 rows=1 loops=1)
Index Cond: (email = '4200@example.test'::text)
->  Index Scan using users_name_idx on users  (cost=0.29..627.79 rows=513 width=32) (actual time=0.057..0.057 rows=1 loops=1)
Index Cond: (name = 'name-1'::text)
Index Scan Backward using users_pkey on users  (cost=0.29..11.36 rows=104 width=8) (actual time=0.074..1.772 rows=101 loops=1)
Index Cond: ((id >= 4100) AND (id <= 4200))
```

## Observed costs

The indexed 10,000-row SQL test used native primary-key, email, and name
B-tree scans and a backward primary-key range scan. A primary-key hit
consulted five manifests and read one candidate data block and one
record. The backward 101-row range used 1,117 shared buffer hits. Each
distinct returned TID currently performs its own manifest bisection.
That repeated work accounts for much of the ordered range cost.

A single-row LSM insert currently publishes a data block and manifest,
flushes run WAL before reusing staging memory, and then performs native
index writes and transaction commit. The fixed page overhead and extra
flush contribute to slower writes and higher WAL volume. COPY packs
multiple records per block. Vacuum reclaims records within blocks but
does not shrink the relation file.

The original PostgreSQL baseline report remains at [baseline.md](baseline.md).
