/*-------------------------------------------------------------------------
 *
 * lsm_run.h
 *    Immutable runs in a WAL-managed LSM relation.
 *
 *-------------------------------------------------------------------------
 */
#ifndef LSM_RUN_H
#define LSM_RUN_H

#include "access/lsm_block.h"
#include "access/lsm_memtable.h"
#include "storage/buf.h"
#include "storage/bufpage.h"
#include "utils/relcache.h"

#define LSM_RUN_MAGIC 0x4C534D52U
#define LSM_RUN_MAX_BLOCKS 3
#define LSM_RUN_INLINE_MARKER PG_UINT64_MAX
#define LSM_RUN_BLOCK_BYTES (BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - 24)

typedef struct LsmRunFence
{
	uint64		first;
	uint64		last;
} LsmRunFence;

typedef struct LsmRun
{
	BlockNumber manifest;
	uint32		nblocks;
	LsmRunFence fences[LSM_RUN_MAX_BLOCKS];
} LsmRun;

/* A single-page run marks an otherwise unused fence. */
static inline bool
LsmRunIsInline(const LsmRun *run)
{
	return run->nblocks == 1 && run->fences[1].first == LSM_RUN_INLINE_MARKER;
}

static inline BlockNumber
LsmRunDataBlock(const LsmRun *run, uint32 ordinal)
{
	return run->manifest + ordinal + (LsmRunIsInline(run) ? 0 : 1);
}

extern const LsmMemTableEntry *LsmRunAppendStaged(Relation rel,
												const LsmMemTable *table,
												const LsmMemTableEntry *entry,
												BlockNumber candidate,
												BlockNumber *block, bool *active);
extern bool LsmRunFreezeStaged(Relation rel, BlockNumber block);
extern bool LsmRunTryMaterialize(Relation rel, BlockNumber block);

/*
 * The caller must hold a relation lock that prevents truncation/replacement.
 * MAIN must be dedicated to LSM storage. Appended records are physical
 * records; callers must apply transaction visibility independently.
 */
extern BlockNumber LsmRunAppend(Relation rel, const char *const *blocks,
							   uint32 nblocks, bool pending);
extern bool LsmRunTrySealPending(Relation rel, BlockNumber block);
extern uint64 LsmRunLastKey(Relation rel, LsmRun *run);
extern const LsmMemTableEntry *LsmRunAppendTail(Relation rel, const LsmRun *run,
											   const LsmMemTable *table,
											   const LsmMemTableEntry *entry, bool pending);
typedef struct LsmRunLookupStats
{
	uint32		probe_pages;
	uint32		manifests;
	uint32		append_hits;
} LsmRunLookupStats;

typedef struct LsmDirectoryLookup LsmDirectoryLookup;

extern bool LsmRunFind(Relation rel, uint64 key, LsmRun *run,
					  LsmRunLookupStats *stats, LsmDirectoryLookup *cache);
extern bool LsmRunNext(Relation rel, BlockNumber limit, BlockNumber *next,
					  LsmRun *run);
extern bool LsmRunNextLive(Relation rel, BlockNumber limit, BlockNumber *next,
						  LsmRun *run, bool *pending);
extern uint32 LsmRunReadBlock(Relation rel, const LsmRun *run, uint32 ordinal,
						   char *bytes);
extern Buffer LsmRunOpenBlockLocked(Relation rel, const LsmRun *run,
									uint32 ordinal, char *scratch,
									LsmBlockView *view);
extern uint32 LsmRunSampleBuffer(Relation rel, Buffer buffer, char *bytes);
extern void LsmRunRewriteBlock(Relation rel, const LsmRun *run,
							  uint32 ordinal, const char *bytes, uint64 mutation_key);
/* Returns the candidate data block or run->nblocks for a key in a gap. */
extern uint32 LsmRunFindBlock(const LsmRun *run, uint64 key);

#endif
