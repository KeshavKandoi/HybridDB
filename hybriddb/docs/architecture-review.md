# HybridDB architecture and performance review

The current scope is a native PostgreSQL 17 research engine, with a
production-oriented design objective. The implementation and validation
history runs from LSM row storage and WAL replay through stable logical
TIDs, staged writes, transactional generation replacement, durable
buffered B-trees, Bloom coverage, and adaptive scheduling. The release
audit and subsequent read experiments distinguish supported behavior
from measured performance.

## Component review

| Component | Implementation and observed effect |
| --- | --- |
| MemTable, staging and sorted runs | A sharded MemTable stages row versions. Durable staged pages can coalesce writes across transactions, and a worker materializes them. Synchronous packed runs remain available. In the one-million-row ablation, disabling coalescing reduced 32-row insert throughput from 1,291 to 315 TPS and raised WAL per insert transaction from about 25 KB to 282 KB. That toggle also changes the adaptive staging branch. |
| Native B-tree traversal | Native B-tree seeks and leaf traversal find stable logical TIDs using PostgreSQL comparison and ordering rules. Eligible buffered scans merge pending and native entries in order. Primary and unique enforcement remains synchronous. The existing name index is valid. For a sampled frequent name, forcing the index took 287 ms versus 161 ms for the LSM sequential plan. PostgreSQL could choose a bitmap heap scan. |
| Record resolution and locality | The indexed fetch resolves the logical TID through a generation directory or the append suffix. Each scan already retains a directory page, run metadata and a decoded data block. The relation cache keeps a locator-scoped suffix manifest hint. It cut probe pages from 26 to 13 in one email trace. A generalized exact record-location cache reduced some manifest reads but did not improve paired email throughput reliably and was removed. The prior 100-row primary-key range touched three data blocks. The age LIMIT sample touched 14 blocks for 20 rows and performed 71 suffix probes. |
| Secondary index maintenance | Eligible integer keys can wait in a WAL-backed page and remain searchable. Scan merging deduplicates logical TIDs. The worker applies sorted batches and retires entries after native insertion. A full or contended queue has a safe synchronous path. The lock-aware fallback raised 32-row insert throughput from 471 to 1,256 TPS in the matched 60-second trials. Disabling buffering was about 2.4% faster in the later maintenance-inclusive ablation, so buffering is not assumed to win across workloads. |
| Bloom and adaptation | Shared equality coverage recognizes eligible integer and text B-tree keys, validates index and collation identity, and publishes keys before they can become searchable. Concurrent builds track writers. A sampled missing text key was rejected and returned correctly after insertion. In the sustained equal-budget ablation, enabled modes reported 1,198,132 bytes for each prepared index. SINGLE and DUAL improved primary-key miss medians relative to OFF in those runs. AUTO performed well on name misses. Small differences and limited repeats do not establish a universal winner. |
| WAL, locking and mutation | Data and index changes reach WAL-managed storage before commit, and PostgreSQL snapshots control row visibility. Updates can allocate a new logical version and need index entries when an indexed key changes. This contributes work on top of the point lookup. The million-row sustained trial reported 24,992 WAL bytes per 32-row insert transaction on HybridDB versus 16,074 on PostgreSQL. Relation extension, index maintenance, WAL flushing, and staging are separate costs. |
| Compaction and maintenance | The capped compactor builds a replacement, reconciles bounded concurrent changes and publishes under an exclusive lock. Stable TIDs survive replacement. The retained million-row trial spent 17.66 seconds on HybridDB maintenance including compaction, versus 11.86 seconds on PostgreSQL VACUUM and checkpoint. The runs produced different row counts. No comparison independently isolated the benefit of compaction. Resumable ownership and physical locator reuse remain deferred. |

Implementation entry points include [the table AM](../../src/backend/access/lsm/lsmam.c),
[stage and worker policies](../../src/backend/access/lsm/lsm_stage.c),
[run I/O](../../src/backend/access/lsm/lsm_run.c),
[the generation directory](../../src/backend/access/lsm/lsm_directory.c),
[native and buffered B-tree access](../../src/backend/access/nbtree/nbtree.c),
[B-tree leaf reads](../../src/backend/access/nbtree/nbtsearch.c),
[COPY index batching](../../src/backend/commands/copyfrom.c),
[Bloom coverage](../../src/backend/access/lsm/lsm_bloom_scan.c), and
[rewrite ownership and recovery](../../src/backend/catalog/storage.c).

## Equal-budget Bloom evidence

The older read-only existence microbenchmark used 90,000 missing queries
per 100,000 probes and stopped after the first match. For names, SINGLE
avoided 89,125 exact probes and DUAL avoided 88,959. Those correspond
to about 0.97% and 1.16% of missing probes reaching exact search. For
email, the corresponding counts were 89,099 and 89,019. The test does
not measure fetching all duplicate rows. It predates the later
four-mode sustained ablation, which used a different fixture and
reported equal allocation for SINGLE, DUAL and AUTO. The disposition
of an individual Bloom positive is always determined by native lookup.
See the [Bloom benchmark notes](bloom-filters.md#equal-memory-sql-comparison-at-one-million-rows)
and [sustained ablation](sustained-results.md#one-million-user-ablation).

## Priorities and evidence gaps

1. **High-match reads.** The common-name query returned 52,926 rows.
   Tuple-slot reuse was flat across three matched trials. The forced
   index trace read 17,566 data blocks, equal to the distinct block
   count. The sequential plan remained faster. Bitmap retrieval would
   need bounded, generation-safe logical TID resolution and MVCC
   rechecks. Index-only retrieval would require a visibility proof and
   covering keys, including email for the sampled name projection.
2. **Sparse indexed reads.** Measure probes and data blocks per
   returned age-range row. Keep the already-effective block reuse
   for dense primary-key ranges. The secondary-email query resolves
   the same row from separate scans, so the measured suffix hint is
   useful. The later exact-location cache saved 512 manifest rereads
   in a 1,024-fetch email trace and still failed to improve email
   throughput across both matched pairs. The sampled age query already
   read each of its 398 data blocks once for 640 results.
3. **Bulk writes and indexed updates.** Attribute waits to the stage,
   queue, native index and relation extension before changing
   locking. In a fresh observer that registered the HybridDB tranches,
   a 12-second bulk insert profile observed 302 samples on the MemTable
   LWLock, three on the pending-batch lock and two on DataFileExtend. Separate heap and index WAL by operation. The sampled
   pending-index page lock disappeared after the native fallback.
   The later label LWLock/extension is PostgreSQL's fallback for an
   unnamed extension tranche and cannot establish relation-extension
   contention on its own. At four clients, publication accounted for
   8.79 µs of the 11.54 µs median lock hold. Generic WAL finalization
   accounted for 4.46 µs and excluded commit flushing. Splitting one
   relation over writer lanes would change logical key allocation,
   publication ordering and recovery.
4. **Adaptive routing.** Compare policies using both foreground and
   maintenance-inclusive measurements. Disabling adaptation lowered
   bulk insert TPS by 31.7% but raised mixed TPS by 13.1% in the
   screened ablation. It also disables the conditional B-tree
   fallback, so the result does not isolate a single decision.

The [sustained audit](sustained-results.md) contains the four-scale
results, all workload latency and WAL measurements, and timing
exclusions. The [development record](../DEVELOPMENT.md) documents
rejected prototypes and correctness tests. The validated research
release does not establish production readiness or an advantage
over PostgreSQL across workloads.
