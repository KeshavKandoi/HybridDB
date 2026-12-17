/*-------------------------------------------------------------------------
 *
 * lsm_directory.h
 *    Persistent run directory for compacted LSM relation files.
 *
 *-------------------------------------------------------------------------
 */
#ifndef LSM_DIRECTORY_H
#define LSM_DIRECTORY_H

#include "access/lsm_run.h"

typedef struct LsmDirectory
{
	uint64		generation;
	uint64		retired_generation;
	uint64		highwater;
	BlockNumber data_end;		/* first directory page */
	BlockNumber suffix_start;	/* first ordinary append after directory */
	uint32		runs;
} LsmDirectory;

/* A directory covers a prefix. Later runs form an append-ordered suffix. */
extern const LsmDirectory *LsmDirectoryGet(Relation rel);
extern void LsmDirectoryForget(Relation rel);
extern bool LsmDirectoryFindAppend(Relation rel, uint64 key, LsmRun *run,
								   BlockNumber *lo, BlockNumber *hi, uint32 *position,
								   LsmRunLookupStats *stats);
extern void LsmDirectoryRecordAppend(Relation rel, const LsmRun *run, uint32 pos);
extern void LsmDirectoryReserve(Relation rel);
extern void LsmDirectoryPublish(Relation rel, uint64 previous, uint64 highwater);
extern LsmDirectoryLookup *LsmDirectoryCreateLookup(void);
extern void LsmDirectoryResetLookup(LsmDirectoryLookup *cache);
extern bool LsmDirectoryFind(Relation rel, const LsmDirectory *directory,
							 uint64 key, LsmRun *run, LsmRunLookupStats *stats,
							 LsmDirectoryLookup *cache);

#endif
