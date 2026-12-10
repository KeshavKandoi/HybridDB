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

typedef struct LsmStage LsmStage;

extern LsmStage *LsmStageAcquire(Relation rel);
extern LsmMemTableInsertResult LsmStageInsert(LsmStage *stage, uint64 key,
											 const void *data, uint32 len);
extern PGDLLIMPORT bool lsm_compact_inserts;
extern void LsmStagePublish(LsmStage *stage, Relation rel, const LsmRun *tail);
extern void LsmStageRelease(LsmStage *stage);

#endif
