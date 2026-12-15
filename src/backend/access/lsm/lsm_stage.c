/*-------------------------------------------------------------------------
 *
 * lsm_stage.c
 *    Bounded shared MemTable generation ownership.
 *
 * A shard's writer lock serializes writes to its relations. A separate
 * publication lock pins the published generation while a reader copies
 * records. Writer and reader arenas cannot overlap.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/lsm_block.h"
#include "access/lsm_run.h"
#include "access/lsm_stage.h"
#include "common/hashfn.h"
#include "miscadmin.h"
#include "storage/dsm_registry.h"
#include "storage/lwlock.h"
#include "utils/guc.h"
#include "utils/injection_point.h"
#include "utils/rel.h"

#define LSM_STAGE_SHARDS 16
#define LSM_STAGE_KB 256

bool		lsm_compact_inserts = false;
bool		lsm_pending_runs = false;
bool		lsm_shared_tail_cache = false;

typedef enum LsmStageState
{
	LSM_STAGE_EMPTY,
	LSM_STAGE_ACTIVE,
	LSM_STAGE_FROZEN,
	LSM_STAGE_PUBLISHED
} LsmStageState;

typedef struct LsmStageGeneration
{
	RelFileLocator locator;
	Oid			relid;
	LsmStageState state;
	char		arena[LSM_STAGE_KB * 1024] pg_attribute_aligned(MAXIMUM_ALIGNOF);
} LsmStageGeneration;

struct LsmStage
{
	LWLockPadded mutex;
	LWLockPadded publication;
	int			published;
	LsmStageGeneration generations[2];
};

static void
lsm_stage_init(void *ptr)
{
	LsmStage   *pool = ptr;
	int			tranche = LWLockNewTrancheId();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
	{
		LWLockInitialize(&pool[i].mutex.lock, tranche);
		LWLockInitialize(&pool[i].publication.lock, tranche);
	}
}

static LsmStage *
lsm_stage_pool(void)
{
	bool		found;

	return GetNamedDSMSegment("HybridDB staging generations",
							  sizeof(LsmStage) * LSM_STAGE_SHARDS,
							  lsm_stage_init, &found);
}

static LsmStage *
lsm_stage_for_locator(RelFileLocator locator, uint32 *seed)
{
	uint32		hash = hash_combine(hash_uint32(locator.dbOid),
									hash_uint32(locator.spcOid));
	LsmStage   *pool;
	LsmStage   *stage;

	hash = hash_combine(hash, hash_uint32(locator.relNumber));
	pool = lsm_stage_pool();
	stage = &pool[hash % LSM_STAGE_SHARDS];
	LWLockRegisterTranche(stage->mutex.lock.tranche, "HybridDB MemTable");
	*seed = hash;
	return stage;
}

static LsmStageGeneration *
lsm_stage_active(LsmStage *stage)
{
	return &stage->generations[1 - stage->published];
}

LsmStage *
LsmStageAcquire(Relation rel, bool append_only)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	LsmStageGeneration *active;

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	if (!append_only)
	{
		LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
		stage->generations[stage->published].state = LSM_STAGE_EMPTY;
		LWLockRelease(&stage->publication.lock);
	}

	/* An aborted writer may have left an unpublished generation behind. */
	active = lsm_stage_active(stage);
	active->locator = rel->rd_locator;
	active->relid = RelationGetRelid(rel);
	active->state = LSM_STAGE_ACTIVE;
	LsmMemTableInit(active->arena, Min(work_mem, LSM_STAGE_KB) * 1024, seed);
	return stage;
}

void
LsmStageInvalidate(RelFileLocator locator)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(locator, &seed);
	LsmStageGeneration *published;

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
	published = &stage->generations[stage->published];
	if (RelFileLocatorEquals(published->locator, locator))
		published->state = LSM_STAGE_EMPTY;
	LWLockRelease(&stage->publication.lock);
	LWLockRelease(&stage->mutex.lock);
}

void
LsmStageInvalidateDatabase(Oid dbid)
{
	LsmStage   *pool = lsm_stage_pool();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
	{
		LsmStage   *stage = &pool[i];
		LsmStageGeneration *published;

		LWLockRegisterTranche(stage->mutex.lock.tranche, "HybridDB MemTable");
		LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
		LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
		published = &stage->generations[stage->published];
		if (published->locator.dbOid == dbid)
			published->state = LSM_STAGE_EMPTY;
		LWLockRelease(&stage->publication.lock);
		LWLockRelease(&stage->mutex.lock);
	}
}

bool
LsmStageRead(Relation rel, uint64 key, void *buffer, uint32 capacity, uint32 *len)
{
	uint32		seed;
	LsmStage   *stage;
	LsmStageGeneration *published;
	const LsmMemTableEntry *entry = NULL;

	if (!lsm_shared_tail_cache)
		return false;
	stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	if (!LWLockConditionalAcquire(&stage->publication.lock, LW_SHARED))
		return false;
	published = &stage->generations[stage->published];
	if (published->state == LSM_STAGE_PUBLISHED &&
		published->relid == RelationGetRelid(rel) &&
		RelFileLocatorEquals(published->locator, rel->rd_locator))
		entry = LsmMemTableLookup((const LsmMemTable *) published->arena, key);
	if (entry)
	{
		uint64		found;
		const void *data = LsmMemTableEntryData(entry, &found, len);

		if (*len > capacity || found != key)
			elog(ERROR, "invalid LSM cached record");
		memcpy(buffer, data, *len);
	}
	LWLockRelease(&stage->publication.lock);
	return entry != NULL;
}

LsmMemTableInsertResult
LsmStageInsert(LsmStage *stage, uint64 key, const void *data, uint32 len)
{
	LsmStageGeneration *active = lsm_stage_active(stage);

	Assert(active->state == LSM_STAGE_ACTIVE);
	return LsmMemTableInsert((LsmMemTable *) active->arena, key, data, len);
}

void
LsmStagePublish(LsmStage *stage, Relation rel, const LsmRun *tail)
{
	LsmStageGeneration *active = lsm_stage_active(stage);
	LsmMemTable *table = (LsmMemTable *) active->arena;
	const LsmMemTableEntry *entry;
	char		bytes[LSM_RUN_MAX_BLOCKS][LSM_RUN_BLOCK_BYTES];
	const char *blocks[LSM_RUN_MAX_BLOCKS];

	Assert(active->state == LSM_STAGE_ACTIVE);
	LsmMemTableFreeze(table);
	active->state = LSM_STAGE_FROZEN;
	INJECTION_POINT("lsm-stage-frozen");
	entry = LsmMemTableLowerBound(table, 0);
	if (entry && (lsm_pending_runs || lsm_compact_inserts))
		entry = LsmRunAppendTail(rel, tail, table, entry, lsm_pending_runs);
	while (entry)
	{
		uint32		nblocks = 0;

		while (entry && nblocks < LSM_RUN_MAX_BLOCKS)
		{
			LsmBlockBuilder builder;

			LsmBlockBegin(&builder, bytes[nblocks], LSM_RUN_BLOCK_BYTES);
			while (entry)
			{
				uint64		key;
				uint32		len;
				const void *data = LsmMemTableEntryData(entry, &key, &len);

				if (LsmBlockAppend(&builder, key, data, len) != LSM_BLOCK_APPENDED)
				{
					if (builder.count == 0)
						elog(ERROR, "LSM record cannot fit in an empty block");
					break;
				}
				entry = LsmMemTableNext(table, entry);
			}
			LsmBlockSeal(&builder);
			blocks[nblocks] = bytes[nblocks];
			nblocks++;
		}
		LsmRunAppend(rel, blocks, nblocks, lsm_pending_runs);
	}

	/* All rows are already in WAL-managed buffers when readers can see them. */
	if (lsm_shared_tail_cache)
	{
		LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
		stage->generations[stage->published].state = LSM_STAGE_EMPTY;
		active->state = LSM_STAGE_PUBLISHED;
		stage->published = 1 - stage->published;
		LWLockRelease(&stage->publication.lock);
	}
}

void
LsmStageRelease(LsmStage *stage)
{
	LWLockRelease(&stage->mutex.lock);
}
