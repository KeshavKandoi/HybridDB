# Bloom filter primitives

The native primitives size a caller-owned bit array using the expected
distinct-key count and target false-positive probability. Requests that
exceed the supplied byte budget fail. The implementation rounds the
probe count to the nearest integer and bounds it to 1–32. Insertion
and probing use the same two seeded hashes over canonical key bytes.
Separate filter instances can use different seeds.

The expected-cost estimator evaluates no filtering, one stage, and two
stages in common cost units. It uses the observed probability that a
miss passes both filters directly. The second-stage probe cost is
charged only to keys that pass the first stage.

The storage test inserted 10,000 keys and queried 100,000 disjoint
keys per target on ARM64. Both seeded instances accepted every
inserted key.

| Per-filter target | First stage accepted | Both stages accepted |
| ---: | ---: | ---: |
| 10% | 10,033 | 976 |
| 1% | 1,006 | 13 |
| 0.1% | 91 | 0 |

Zero observed joint positives at the smallest target describes this
sample only. The test also checks the memory cap and validates the
cost estimator against exact expected values.

## Native SQL equality scans

A table owner can call `lsm_bloom_prepare(index, expected_distinct, mode)`
in a top-level read-only transaction. Mode 0 disables coverage, mode 1
builds one filter, and mode 2 builds two. Both modes share a total cap of 2 MiB. Dual mode divides the same
total bit budget between its two filters. Preparation takes a SHARE lock on the table and an ACCESS SHARE
lock on the index until transaction end. It scans physical B-tree
entries, including versions outside the current SQL snapshot. The table
lock prevents concurrent writers from changing that covered domain
while the filters are in use.

The optimization applies to native tuple scans on one valid nonpartial
single-key integer, bigint, or text LSM B-tree. Text uses canonical
varlena payload bytes and requires a deterministic collation matching
the index scan key. Row security, range scans,
cross-type operators, bitmap scans and parallel scans receive no Bloom
shortcut. Positive results use ordinary index and MVCC processing.
The backend invalidates coverage at transaction end and checks the
preparing user and index locator before using it. `lsm_bloom_stats()`
reports probe attempts and rejections by stage.

```sql
BEGIN READ ONLY;
SELECT lsm_bloom_prepare('users_pkey', 100000, 2);
SELECT * FROM users WHERE id = -42;
SELECT lsm_bloom_stats();
COMMIT;
```

This experimental path has no shared per-index registry or writable
coverage. Adaptive selection requires measuring sampled exact outcomes
and lookup costs without conflating SQL snapshot invisibility and
filter false positives. Reuse across writable transactions also needs
coverage publication, concurrent mutation tracking and invalidation.

## Initial integer SQL timings

On the ARM64 assertion build, each single-backend trial ran 100,000
parameterized primary-key queries against 100,000 initial rows. The
fixed workload was 90% misses and 10% hits. Each mode ran three times
in the same scratch cluster with warm caches. The build column is the
median preparation time, and the final column includes preparation.

| Mode | Median build ms | Median SQL loop ms | Median build plus loop ms | Exact probes avoided |
| --- | ---: | ---: | ---: | ---: |
| Off | 0.454 | 487.024 | 487.398 | 0 |
| Single | 4.735 | 434.146 | 438.881 | 89,106 |
| Dual | 7.019 | 431.104 | 438.265 | 89,989 |

The initial dual implementation used a full budget for each filter.
This comparison remains historical. It does not cover writer contention. Run `/repo/hybriddb/scripts/benchmark-bloom-sql`
in the assertion image to reproduce the workload.


## Equal-memory SQL comparison at one million rows

The assertion build ran one backend against one million synthetic
IDs, names and email addresses, with deterministic C collation for
text. Each trial ran 100,000 SQL existence probes with 90% misses
and 10% hits. Name values repeat across rows. The workload stops
after the first match. These timings do not measure retrieval of
all duplicate rows. Each mode ran three times for each key and
includes preparation before the timed SQL loop.

| Key | Mode | Median build ms | Median lookup ms | Median build plus lookup ms | Exact probes avoided |
| --- | --- | ---: | ---: | ---: | ---: |
| id | Off | 0.380 | 626.239 | 627.028 | 0 |
| id | Single | 55.742 | 594.353 | 646.581 | 89,089 |
| id | Dual | 161.340 | 610.898 | 776.434 | 88,994 |
| name | Off | 0.380 | 861.310 | 861.651 | 0 |
| name | Single | 38.458 | 660.505 | 696.934 | 89,125 |
| name | Dual | 50.580 | 679.692 | 730.272 | 88,959 |
| email | Off | 0.638 | 960.899 | 961.434 | 0 |
| email | Single | 109.154 | 740.482 | 847.369 | 89,099 |
| email | Dual | 168.425 | 854.191 | 1022.616 | 89,019 |

Use `BLOOM_BENCH_KEY=id`, `name`, or `email` with the benchmark
script. The benchmark ran before the follow-up speculative uniqueness
race fix. It uses a read-only transaction and never invokes that path.

## Shared AUTO memory budget

With shared coverage enabled, AUTO divides the same total filter byte
budget as SINGLE and DUAL across two candidate layouts. It maintains
both candidates online and samples exact outcomes before selecting a
mode. Each active or building generation has a 2 MiB payload cap.
The four-slot registry reserves 16 MiB of generation payload capacity.

In the equal-memory release email trial, SINGLE, DUAL and AUTO each
used 119,812 filter bytes. AUTO selected SINGLE in all three rounds.
The measured lookup times and joint false positives are recorded in
the [development report](../DEVELOPMENT.md).
