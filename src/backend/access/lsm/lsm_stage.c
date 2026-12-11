/*-------------------------------------------------------------------------
 *
 * lsm_stage.c
 *    Bounded shared staging for synchronous LSM publication.
 *
 * The locator selects a shard. A writer exclusively owns its shard until
 * publication completes. Readers can copy a record from the frozen arena
 * after publication, while holding the shard lock in shared mode.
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
#include "utils/rel.h"

#define LSM_STAGE_SHARDS 16
#define LSM_STAGE_KB 256

bool		lsm_compact_inserts = false;
bool		lsm_shared_tail_cache = false;

struct LsmStage
{
	LWLockPadded mutex;
	RelFileLocator locator;
	Oid			relid;
	bool		readable;
	char        arena[LSM_STAGE_KB * 1024] pg_attribute_aligned(MAXIMUM_ALIGNOF);
};

static void
lsm_stage_init(void *ptr)
{
	LsmStage   *pool = ptr;
	int			tranche = LWLockNewTrancheId();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
		LWLockInitialize(&pool[i].mutex.lock, tranche);
}

static LsmStage *
lsm_stage_pool(void)
{
	bool		found;

	return GetNamedDSMSegment("HybridDB synchronous staging",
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

LsmStage *
LsmStageAcquire(Relation rel)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	stage->readable = false;
	LsmMemTableInit(stage->arena, Min(work_mem, LSM_STAGE_KB) * 1024, seed);
	return stage;
}

void
LsmStageInvalidate(RelFileLocator locator)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(locator, &seed);

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	if (stage->readable && RelFileLocatorEquals(stage->locator, locator))
		stage->readable = false;
	LWLockRelease(&stage->mutex.lock);
}

void
LsmStageInvalidateDatabase(Oid dbid)
{
	LsmStage   *pool = lsm_stage_pool();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
	{
		LsmStage   *stage = &pool[i];

		LWLockRegisterTranche(stage->mutex.lock.tranche, "HybridDB MemTable");
		LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
		if (stage->readable && stage->locator.dbOid == dbid)
			stage->readable = false;
		LWLockRelease(&stage->mutex.lock);
	}
}

bool
LsmStageRead(Relation rel, uint64 key, void *buffer, uint32 capacity, uint32 *len)
{
	uint32		seed;
	LsmStage   *stage;
	const LsmMemTableEntry *entry = NULL;

	if (!lsm_shared_tail_cache)
		return false;
	stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	if (!LWLockConditionalAcquire(&stage->mutex.lock, LW_SHARED))
		return false;
	if (stage->readable && stage->relid == RelationGetRelid(rel) &&
		RelFileLocatorEquals(stage->locator, rel->rd_locator))
		entry = LsmMemTableLookup((const LsmMemTable *) stage->arena, key);
	if (entry)
	{
		uint64		found;
		const void *data = LsmMemTableEntryData(entry, &found, len);

		if (*len > capacity || found != key)
			elog(ERROR, "invalid LSM cached record");
		memcpy(buffer, data, *len);
	}
	LWLockRelease(&stage->mutex.lock);
	return entry != NULL;
}

LsmMemTableInsertResult
LsmStageInsert(LsmStage *stage, uint64 key, const void *data, uint32 len)
{
	return LsmMemTableInsert((LsmMemTable *) stage->arena, key, data, len);
}

void
LsmStagePublish(LsmStage *stage, Relation rel, const LsmRun *tail)
{
	LsmMemTable *table = (LsmMemTable *) stage->arena;
	const LsmMemTableEntry *entry;
	char		bytes[LSM_RUN_MAX_BLOCKS][LSM_RUN_BLOCK_BYTES];
	const char *blocks[LSM_RUN_MAX_BLOCKS];

	LsmMemTableFreeze(table);
	entry = LsmMemTableLowerBound(table, 0);
	if (lsm_compact_inserts && entry)
		entry = LsmRunAppendTail(rel, tail, table, entry);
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
		LsmRunAppend(rel, blocks, nblocks);
	}

	/* All rows are already in WAL-managed buffers when readers can see them. */
	if (lsm_shared_tail_cache)
	{
		stage->locator = rel->rd_locator;
		stage->relid = RelationGetRelid(rel);
		stage->readable = true;
	}
}

void
LsmStageRelease(LsmStage *stage)
{
	LWLockRelease(&stage->mutex.lock);
}
