/*-------------------------------------------------------------------------
 *
 * lsm_stage.c
 *    Bounded shared staging for synchronous LSM publication.
 *
 * The locator selects a shard. A writer exclusively owns its shard until
 * publication completes. Each acquisition resets the arena, including
 * after a previous owner failed. Scans read only published runs, so no
 * pointer to the arena survives release and no reader can pin old memory.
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

struct LsmStage
{
	LWLockPadded mutex;
	char		arena[LSM_STAGE_KB * 1024];
};

static void
lsm_stage_init(void *ptr)
{
	LsmStage   *pool = ptr;
	int			tranche = LWLockNewTrancheId();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
		LWLockInitialize(&pool[i].mutex.lock, tranche);
}

LsmStage *
LsmStageAcquire(Relation rel)
{
	RelFileLocator locator = rel->rd_locator;
	uint32		hash = hash_combine(hash_uint32(locator.dbOid),
									hash_uint32(locator.spcOid));
	bool		found;
	LsmStage   *pool;
	LsmStage   *stage;

	hash = hash_combine(hash, hash_uint32(locator.relNumber));
	pool = GetNamedDSMSegment("HybridDB synchronous staging",
							  sizeof(*pool) * LSM_STAGE_SHARDS,
							  lsm_stage_init, &found);
	stage = &pool[hash % LSM_STAGE_SHARDS];
	LWLockRegisterTranche(stage->mutex.lock.tranche, "HybridDB MemTable");
	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	LsmMemTableInit(stage->arena, Min(work_mem, LSM_STAGE_KB) * 1024, hash);
	return stage;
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
	if (lsm_compact_inserts && entry && !LsmMemTableNext(table, entry))
	{
		uint64		key;
		uint32		len;
		const void *data = LsmMemTableEntryData(entry, &key, &len);

		if (LsmRunAppendTail(rel, tail, key, data, len))
			return;
	}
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
}

void
LsmStageRelease(LsmStage *stage)
{
	LWLockRelease(&stage->mutex.lock);
}
