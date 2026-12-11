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

These primitives are opt-in at the call-site level and currently have
no SQL execution call site. Index coverage through DML, snapshots,
recovery and rebuild must be proven before a negative result can skip
a B-tree lookup. Persistent metadata, adaptive controller, and
integrated performance measurements remain pending.
