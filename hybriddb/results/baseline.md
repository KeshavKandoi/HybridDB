# PostgreSQL 17.12 heap and B-tree baseline

The source was exported from `7b538b9f2c09b4da8785f3dbded9f6d8a141bde7`
and built with GNU Make in the ARM64 Debian Bookworm container.
`pg_config --configure` reported `'--prefix=/opt/pg'`. The MacBookPro18,3 host has
16 GiB of physical memory and eight CPUs. It reported 81 GiB available
on the workspace filesystem. The Docker VM reported eight
CPUs and 8,319,770,624 bytes of RAM. The service was limited to four CPUs,
4 GiB RAM and 512 MiB shared memory. PostgreSQL used 256 MiB shared buffers
with `fsync`, `synchronous_commit` and `full_page_writes` enabled.

All 229 upstream SQL regression tests passed. The project SQL smoke script
also passed, including INSERT, COPY, SELECT, UPDATE, DELETE, rollback and
commit. EXPLAIN ANALYZE reported native index scans on both `users_pkey`
and `users_email_idx`.

Each of four runs loaded 1,000,000 synthetic users from seed 1729 with all
three indexes already present. COPY took 4.768–5.298 seconds and generated
375,985,680–375,985,736 WAL bytes. After VACUUM ANALYZE, heap storage with
auxiliary forks was 128,057,344 bytes and indexes occupied 114,950,144 bytes
in each run.

| Workload | 1 client TPS | 1 client p99 (ms) | 4 clients TPS | 4 clients p99 (ms) |
| --- | ---: | ---: | ---: | ---: |
| Primary-key hit | 16,072–17,402 | 0.106–0.114 | 52,096–53,181 | 0.162–0.171 |
| Primary-key miss | 20,064–22,805 | 0.085–0.098 | 55,185–56,654 | 0.150–0.153 |
| 100-row ordered range | 10,036–10,745 | 0.161–0.174 | 34,761–36,639 | 0.225–0.354 |
| Email lookup with ID subquery | 14,704–16,153 | 0.112–0.137 | 43,468–51,644 | 0.152–0.291 |
| 90% reads / 10% updates | 19,508–21,737 | 0.202–0.266 | 41,125–41,200 | 0.449–0.455 |
| 50% reads / 50% updates | 9,630–10,394 | 0.243–0.315 | 19,280–20,129 | 0.544–0.625 |
| 10% reads / 90% updates | 6,158–7,539 | 0.289–0.472 | 13,300–13,388 | 0.664–0.709 |
| Update age | 6,898–6,993 | 0.294–0.296 | 11,609–12,317 | 0.825–1.200 |
| Delete and roll back | 7,470–7,946 | 0.231–0.241 | 19,758–20,042 | 0.365–0.384 |
| Sequential insert | 6,466–7,655 | 0.330–0.348 | 11,051–11,510 | 0.869–0.914 |
| Permuted-key insert | 5,892–6,636 | 0.350–0.369 | 10,989–12,284 | 0.652–1.146 |
| Committed delete | 5,271–6,157 | 0.497–0.818 | 8,657–9,211 | 1.773–1.870 |

Each cell gives the range of two runs, using three seconds per workload,
prepared statements, fixed pgbench seed 1729, and full per-transaction
latency logging. Runs used fresh databases. Workloads within a run executed
in the listed order on the same database. The range and mixed workloads
therefore reflect a changing cache and table state. The random-insert test
followed deletion of sequential inserts and a vacuum. The delete workload
measures a DELETE followed by ROLLBACK. This keeps keys available to both
clients and future invocations. The email test includes the primary-key
subquery needed to sample a known email.

Committed deletes ran in four additional fresh databases, using a
sequence to select distinct keys in permuted order. Use the workload
argument `delete` to reproduce these runs in isolation. Container CPU time
was 1.269–1.284 seconds at one client and
3.307–3.395 seconds at four clients. The container-wide
memory high-water readings since startup were 635,760,640–667,480,064 bytes.
These counters include pgbench and the PostgreSQL server.

These are short local measurements. Controlled cold-cache runs, per-process
peak RSS, write/read amplification, recovery timing and comparisons with
LSM-backed tables remain unmeasured. Raw local logs contain mean latency, p50/p95/p99, TPS,
WAL bytes and plans. See the project README for the reproduction commands.

Dataset SHA-256 checksums with Python 3.14 and the default seed:

| Rows | SHA-256 |
| ---: | --- |
| 10,000 | `ac0d7fb96abb910a66d15761cea541278d271a3bab7dd0892020139c6a8f1e90` |
| 100,000 | `959c929820cc6ee8b7904096e34fcafcaa855ed3ce43aa01d57890a8a72a4e4b` |
| 1,000,000 | `c607b7c2f902d21d61c71be031b85ceafb071087d60952dd1a60ecf7d5cd3ea8` |
