/*-------------------------------------------------------------------------
 *
 * lsm_stage.h
 *    Scoped shared MemTable staging for synchronous LSM writes.
 *
 *-------------------------------------------------------------------------
 */
#ifndef LSM_STAGE_H
#define LSM_STAGE_H

#include "access/lsm_memtable.h"
#include "access/lsm_run.h"
#include "storage/relfilelocator.h"

typedef struct LsmStage LsmStage;

extern LsmStage *LsmStageAcquire(Relation rel, bool append_only, uint64 *wait_us);
extern LsmMemTableInsertResult LsmStageInsert(LsmStage *stage, uint64 key,
											 const void *data, uint32 len);
extern bool LsmStageInsertLane(Relation rel, void *data, uint32 len,
							   uint64 *key, void (*bind_key) (void *, uint64));
extern PGDLLIMPORT bool lsm_compact_inserts;
extern PGDLLIMPORT bool lsm_pending_runs;
extern PGDLLIMPORT bool lsm_async_runs;
extern PGDLLIMPORT bool lsm_stage_batching;
typedef enum LsmWriterMode
{
	LSM_WRITER_OFF,
	LSM_WRITER_ON,
	LSM_WRITER_AUTO
} LsmWriterMode;
extern PGDLLIMPORT int lsm_writer_lanes;
extern bool LsmStageChooseWriterLane(Relation rel, uint32 rows, bool *sample);
extern void LsmStageObserveWriter(LsmStage *stage, Relation rel,
								 uint64 wait_us, uint64 publish_us);
extern PGDLLIMPORT bool lsm_adaptive_writes;
extern PGDLLIMPORT int lsm_stage_flush_delay;
extern PGDLLIMPORT bool lsm_pending_worker;
extern PGDLLIMPORT bool lsm_background_compaction;
#define LSM_BACKGROUND_COMPACT_MAX_BLOCKS 4096
extern void LsmStageScheduleCompaction(Relation rel, bool urgent);
extern bool LsmStageScheduleIndexDrain(Relation rel, uint32 count, uint32 capacity);
extern bool LsmCompactRelationOnline(Relation rel);
typedef struct LsmCompactionState
{
	uint64		mutation_epoch;
	uint64		highwater;
	BlockNumber blocks;
	BlockNumber tail_start;
} LsmCompactionState;

#define LSM_COMPACTION_MAX_MUTATIONS 64
extern void LsmStageReadCompactionState(Relation rel, LsmCompactionState *state);
extern void LsmStageRecordMutation(LsmStage *stage, RelFileLocator locator, uint64 key);
extern int LsmStageCompactionMutations(Relation rel, uint64 since, uint64 *keys);
extern void LsmStageLaunchPendingWorker(void);
extern void LsmPendingLauncherRegister(void);
extern PGDLLEXPORT void LsmPendingLauncherMain(Datum arg);
extern PGDLLEXPORT void LsmPendingDiscoveryMain(Datum arg);
extern void LsmPendingWorkerMain(Datum arg);
extern PGDLLIMPORT bool lsm_shared_tail_cache;
extern void LsmStageInvalidate(RelFileLocator locator);
extern void LsmStageInvalidateDatabase(Oid dbid);
extern bool LsmStageRead(Relation rel, uint64 key, void *buffer, uint32 capacity,
						 uint32 *len);
extern void LsmStagePublish(LsmStage *stage, Relation rel, const LsmRun *tail);
extern void LsmStageRelease(LsmStage *stage);

#endif
